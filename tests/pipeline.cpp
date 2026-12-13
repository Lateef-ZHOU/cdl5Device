#include "PacketFixtures.h"
#include <Device.h>
#include <GaussianFit.h>
#include <GridSmoothing.h>
#include "FakePcap.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdlib>
#include <iostream>
#include <optional>

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryDir>

namespace {
using DeviceT = Cdl5Device;
using CollectorT = Cdl5Collector;
constexpr std::array channelNames{"ADC0_6m", "ADC0_15m", "ADC0_30m", "ADC0_60m"};

void check(bool condition, const char *message)
{
    if (condition) return;
    std::cerr << message << '\n';
    std::exit(1);
}

template<class F>
void until(F ready, const char *message)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (!ready() && std::chrono::steady_clock::now() < deadline) {
        QCoreApplication::processEvents();
        QThread::msleep(1);
    }
    check(ready(), message);
}

QByteArray fixtureFrame()
{
    QByteArray frame(CollectorT::FrameBytes, 0);
    qToLittleEndian(Cdl5::FrameMagic, frame.data());
    qToLittleEndian(Cdl5::FrameFormat, frame.data() + 4);
    qToLittleEndian(quint32((Cdl5::Rows << 16) | Cdl5::Columns), frame.data() + 8);
    qToLittleEndian(quint32((Cdl5::Profile << 12) | Cdl5::FirstBin), frame.data() + 16);
    for (qsizetype i = 0; i < CollectorT::Points; ++i) {
        const auto gate = i / Cdl5::Columns;
        const double bin = static_cast<double>(i % Cdl5::Columns);
        for (int slot = 0; slot < Cdl5::Channels; ++slot) {
            float value = float(slot) + 1.25f;
            if (gate == 1 || gate >= Cdl5::Rows - 2) {
                const double offset = (bin - (66.0 + slot * 10.0 + (gate == Cdl5::Rows - 1 ? 6.0 : 0.0))) / 4.0;
                value += static_cast<float>(7.0 + (80.0 + slot * 10.0) * std::exp(-0.5 * offset * offset));
            }
            qToLittleEndian(std::bit_cast<quint32>(value), frame.data() + (i + 1) * 32 + slot * 4);
        }
    }
    return frame;
}

double originalPower(const QByteArray &frame, int slot, int gate, int bin)
{
    return Cdl5::power(frame.constData() + ((gate * Cdl5::Columns + bin) + 1) * 32 + slot * 4);
}

QJsonObject savedJson(const QString &path)
{
    QJsonDocument document;
    until([&] {
        QFile file(path);
        if (!file.open(QIODevice::ReadOnly)) return false;
        document = QJsonDocument::fromJson(file.readAll());
        return document.isObject();
    }, qPrintable(QStringLiteral("no valid saved JSON at %1").arg(path)));
    return document.object();
}

void verifySaved(const QJsonObject &saved, const QJsonObject &profile, const QByteArray &frame)
{
    const auto channels = saved.value("channels").toArray();
    const auto profiles = profile.value("channels").toArray();
    check(channels.size() == Cdl5::Channels && profiles.size() == Cdl5::Channels,
          "four independent channels and profiles are saved");
    check(saved.value("frame").toObject().value("session").toString() == "probe"
          && profile.value("frame").toObject().value("session").toString() == "probe", "saved session");
    check(saved.value("frame").toObject().value("card").toString() == "Cdl510K"
          && profile.value("frame").toObject().value("card").toString() == "Cdl510K", "device name in both files");
    for (int channel = 0; channel < Cdl5::Channels; ++channel) {
        const auto data = channels[channel].toObject();
        const auto wind = profiles[channel].toObject();
        constexpr auto count = Cdl5::Rows;
        const auto name = QString::fromLatin1(channelNames[channel]);
        check(data.value("name").toString() == name && wind.value("name").toString() == name, "channel order");
        check(data.value("startWind").toDouble() == -50.6475 && data.value("windStep").toDouble() == 0.756836
              && !data.contains("winds"), "all saved wind axes use a linear start and step");
        const auto rows = data.value("spectrum").toArray();
        check(rows.size() == count && data.value("radialWind").toArray().size() == count
              && data.value("cnr").toArray().size() == count && wind.value("verticalSpeed").toArray().size() == count,
              "saved gate counts agree across the four outputs");
        for (int gate = 0; gate < count; ++gate) {
            const auto row = rows[gate].toArray();
            check(row.size() == Cdl5::Columns, "saved spectrum width");
            for (int bin = 0; bin < Cdl5::Columns; ++bin)
                check(row[bin].toDouble() == QByteArray::number(originalPower(frame, channel, gate, bin), 'g', 6).toDouble(),
                      "saved spectrum matches the input slot and gate");
        }
        const int step = Cdl5::GateSpacingM[channel];
        check(data.value("startRange").toDouble(-1) == 0 && data.value("rangeStep").toDouble() == step
              && wind.value("startHeight").toDouble(-1) == 0 && wind.value("heightStep").toDouble() == step / 2.0
              && !data.contains("ranges") && !wind.contains("heights"), "all four saved channels have uniform axes");
    }
}

void verifyGateMean(const QByteArray &frame, int slot, const std::array<int, 3> &gates, double ws, double cnr)
{
    using Gate = LinearMapping<0.0, 1.0, 1>;
    using Spectrum = PowerSpectrum<Gate, Cdl5Frequency, Cdl5Wind>;
    auto values = std::make_shared<Spectrum>();
    constexpr double weight = 1.0 / 3.0;
    for (int bin = 0; bin < Cdl5::Columns; ++bin) {
        const double floor = originalPower(frame, slot, 0, bin);
        (*values)[bin] = (originalPower(frame, slot, gates[0], bin) - floor) * weight
                       + (originalPower(frame, slot, gates[1], bin) - floor) * weight
                       + (originalPower(frame, slot, gates[2], bin) - floor) * weight;
    }
    const std::shared_ptr<const Spectrum> averaged = std::move(values);
    const auto hann = smoothHann<GridAxis::Column, 7>(averaged);
    const auto gaussian = smoothGaussian<GridAxis::Column, 3>(averaged);
    const std::span<const double, Cdl5Frequency::count> coarse{hann->row(0)};
    const std::span<const double, Cdl5Frequency::count> fine{gaussian->row(0)};
    const auto initial = GaussFit(coarse, Cdl5::CoarseFitMaxIter).params;
    const auto expected = RadialWindCalculation::Calc<Gate, Cdl5Frequency, Cdl5Wind>(
        [&](std::size_t) { return GaussFit(fine, initial).params; });
    check(std::abs(ws - (*expected.ws)[0]) < 1e-9 && std::abs(cnr - (*expected.cnr)[0]) < 1e-9,
          "edge wind and CNR use the native channel's three-gate window");
}

bool matchesSavedNumber(double value, const QJsonValue &saved)
{
    if (!std::isfinite(value)) return saved.isNull();
    return saved.isDouble()
        && std::abs(value - saved.toDouble()) <= 5e-6 * std::max(1.0, std::abs(value));
}
}

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    const auto arguments = app.arguments();
    check(arguments.size() == 1 || arguments.size() == 3, "usage: cdl5_pipeline_probe [raw-frame output-directory]");
    const bool replay = arguments.size() == 3;
    QByteArray frame;
    if (replay) {
        QFile file(arguments[1]);
        check(file.open(QIODevice::ReadOnly), "open captured frame");
        frame = file.readAll();
    } else {
        frame = fixtureFrame();
    }
    check(frame.size() == CollectorT::FrameBytes, "exact capture size");
    QTemporaryDir temporary;
    check(replay || temporary.isValid(), "temporary output directory");
    const QDir output(QDir(replay ? arguments[2] : temporary.path()).absolutePath());
    check(output.exists(), "output directory must exist");
    check(!QFile::exists(output.filePath("probe")), "use an output directory without a probe session");

    FakePcap::reset();
    PcapParams p;
    p.pcapDeviceName = "fake0";
    p.hostMAC = *PacketProtocol::EthernetHeader::MAC::fromString("02:00:00:00:00:01");
    p.deviceMAC = *PacketProtocol::EthernetHeader::MAC::fromString("02:00:00:00:00:02");
    p.hostIPv4 = *PacketProtocol::IPv4Header::Address::fromString("192.0.2.1");
    p.deviceIPv4 = *PacketProtocol::IPv4Header::Address::fromString("192.0.2.2");
    p.hostPort = 55200;
    p.devicePort = 55200;
    DeviceT backend(nullptr);
    check(backend.PcapHandle::open(p), "open UDP backend");
    until([&] { return backend.isOpen(); }, "UDP backend did not open");
    const auto session = FakePcap::last();

    Cdl5Channels latest;
    Cdl5Profiles profiles;
    int profileCount = 0;
    RxTime displayBegin, displayEnd;
    QObject::connect(&backend, &DeviceT::channelsReady, &app, [&](const Cdl5Channels &channels, RxTime begin, RxTime end) {
        check(QThread::currentThread() == app.thread(), "plot data delivered to main thread");
        displayBegin = begin;
        displayEnd = end;
        latest = channels;
    });
    QObject::connect(&backend, &DeviceT::profilesReady, &app, [&](const Cdl5Profiles &result) {
        check(QThread::currentThread() == app.thread(), "profiles delivered to main thread");
        profiles = result;
        ++profileCount;
    });

    // 同一实采帧分别走四束。仰角错开但均值为 30°，避免同一仰角落到静风方向的不定点。
    constexpr std::array elevations{20.0, 25.0, 35.0, 40.0};
    std::shared_ptr<const CollectorT> completed;
    const auto acquire = [&](int beam, const char *run, bool save) {
        const int accumSec = !replay && beam == 0 ? 2 : 1;
        const auto context = backend.paramsFor(accumSec);
        check(bool(context), "accumulation rejected");
        const auto sentBefore = FakePcap::sent().size();
        context->runtime = {WorldModel(beam * 90.0, elevations[beam]),
            save ? std::optional(output.filesystemPath()) : std::nullopt, run, true};
        completed.reset();
        latest.reset();
        check(backend.begin(context, [&](std::shared_ptr<const DAQCollector> result) {
            completed = std::dynamic_pointer_cast<const CollectorT>(std::move(result));
            check(bool(completed), "CDL5 collector did not complete");
        }, {}), "begin typed collection");
        const auto sent = FakePcap::sent();
        check(sent.size() == sentBefore + 1 && PacketTest::body(sent.back().bytes) == Cdl5::command(accumSec),
              "collector command through Pcap");
        for (qsizetype offset = 0; offset < frame.size(); offset += 1024)
            FakePcap::inject(session, PacketTest::udp(p.hostMAC, p.deviceMAC, p.deviceIPv4, p.hostIPv4,
                                                     p.devicePort, p.hostPort, frame.mid(offset, 1024)));
        until([&] { return completed && latest; }, "collector did not complete and publish");
        check(displayEnd == completed->frameTime() && displayBegin == displayEnd - std::chrono::seconds(accumSec),
              "all display channels share an interval estimated from their frame time and accumulation");
    };
    for (int beam = 0; beam < WindProfile::kBeams; ++beam) {
        const bool last = beam == WindProfile::kBeams - 1;
        acquire(beam, "probe", last);
        check(profileCount == (last ? 1 : 0), "the initial profile requires four beams despite sync on every frame");
    }

    check(latest.get() == &completed->channels(), "all plots borrow the four native channel arrays");
    const auto capturedAt = completed->frameTime();
    const auto frameFile = QString::fromStdString(AcqSaver::fileName("wind", capturedAt));
    const auto profileFile = QString::fromStdString(AcqSaver::fileName("profile", capturedAt));
    const auto saved = savedJson(output.filePath("probe/" + frameFile));
    const auto savedProfile = savedJson(output.filePath("probe/" + profileFile));
    verifySaved(saved, savedProfile, frame);
    const auto nativeChannels = saved.value("channels").toArray();
    const auto nativeProfiles = savedProfile.value("channels").toArray();
    const auto verifyDisplay = [&]<std::size_t Slot>() {
        const auto &display = std::get<Slot>(*latest);
        const auto &profile = std::get<Slot>(profiles);
        check(display.denoised && profile.name == display.name && profile.profile
              && profile.profile->size() == Cdl5::Rows, "display exposes its complete native spectrum and wind profile");
        const auto native = nativeChannels[Slot].toObject();
        const auto savedHeights = nativeProfiles[Slot].toObject();
        for (int gate : {0, 1, Cdl5::Rows - 1}) {
            for (int bin = 0; bin < Cdl5::Columns; ++bin)
                check(display.spectrum->row(gate)[bin] == originalPower(frame, Slot, gate, bin),
                      "display raw spectrum keeps its own slot and gate");
            check(matchesSavedNumber((*display.radialWind)[gate], native.value("radialWind").toArray()[gate])
                  && matchesSavedNumber((*display.cnr)[gate], native.value("cnr").toArray()[gate]),
                  "display wind and CNR match the saved native channel");
            const auto &wind = (*profile.profile)[gate];
            const auto savedVertical = savedHeights.value("verticalSpeed").toArray()[gate];
            check(wind ? matchesSavedNumber((*wind)[2][0], savedVertical) : savedVertical.isNull(),
                  "display wind profile matches the saved native channel");
        }
        if (!replay) {
            constexpr int last = Cdl5::Rows - 1;
            verifyGateMean(frame, Slot, {0, 0, 1}, (*display.radialWind)[0], (*display.cnr)[0]);
            verifyGateMean(frame, Slot, {last - 1, last, last}, (*display.radialWind)[last], (*display.cnr)[last]);
        }
    };
    [&]<std::size_t... Slots>(std::index_sequence<Slots...>) {
        (verifyDisplay.template operator()<Slots>(), ...);
    }(std::make_index_sequence<std::tuple_size_v<Cdl5Collector::Frame>>{});
    if (!replay) {
        acquire(0, "probe", false);
        check(profileCount == 2 && std::get<0>(profiles).profile
              && static_cast<const RxTime &>(*std::get<0>(profiles).profile) == displayEnd,
              "crossing the cycle boundary must append a profile at the latest beam time");
        for (int beam = 0; beam < WindProfile::kBeams; ++beam) {
            acquire(beam, "restarted", false);
            check(profileCount == (beam + 1 == WindProfile::kBeams ? 3 : 2),
                  "a restarted task must refill its own four-beam window");
        }
    }
    backend.close();
    std::cout << "PASS UDP -> four native channels for display, wind profiles and saving\n";
}
