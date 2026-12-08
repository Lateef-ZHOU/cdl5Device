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
            if (slot == 1 && gate >= Cdl5::Rows - 2) {
                const double offset = (bin - (gate == Cdl5::Rows - 1 ? 72.0 : 66.0)) / 4.0;
                value += static_cast<float>(7.0 + 80.0 * std::exp(-0.5 * offset * offset));
            } else if (slot == 3 && std::abs(gate - Cdl5::FirstFarGate) <= 1) {
                // The left neighbor of the first visible 60 m gate has a stronger, separate peak.
                const bool left = gate < Cdl5::FirstFarGate;
                const double offset = (bin - (left ? 36.0 : 121.0)) / 5.0;
                value += static_cast<float>(7.0 + (left ? 360.0 : 45.0) * std::exp(-0.5 * offset * offset));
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
          "seam wind and CNR use the native channel's three-gate window");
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
    });

    // 同一实采帧分别走四束。仰角错开但均值为 30°，避免同一仰角落到静风方向的不定点。
    constexpr std::array elevations{20.0, 25.0, 35.0, 40.0};
    std::shared_ptr<const CollectorT> completed;
    for (int beam = 0; beam < WindProfile::kBeams; ++beam) {
        const int accumSec = !replay && beam == 0 ? 2 : 1;
        const auto context = backend.paramsFor(accumSec);
        check(bool(context), "accumulation rejected");
        const auto sentBefore = FakePcap::sent().size();
        const bool sync = beam == WindProfile::kBeams - 1;
        context->runtime = {WorldModel(beam * 90.0, elevations[beam]),
            sync ? std::optional(output.filesystemPath()) : std::nullopt, "probe", sync};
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
    }

    const auto &mixed = std::get<2>(*latest);
    const auto &nativeFifteen = std::get<1>(completed->channels());
    const auto &nativeSixty = std::get<3>(completed->channels());
    check(mixed.denoisedPart(0).data() == nativeFifteen.denoisedPart(0).data()
          && mixed.denoisedPart(1).data() == nativeSixty.denoisedPart(0).data(),
          "mixed display shares both native background-subtracted arrays");
    const auto capturedAt = completed->frameTime();
    const auto &mixedProfile = std::get<2>(profiles).profile;
    check(std::get<2>(profiles).name == mixed.name, "mixed profile keeps its acquisition channel name");
    check(mixedProfile && mixedProfile->size() == Cdl5::MixedGateCount, "display has the stitched profile");
    const auto frameFile = QString::fromStdString(AcqSaver::fileName("wind", capturedAt));
    const auto profileFile = QString::fromStdString(AcqSaver::fileName("profile", capturedAt));
    const auto saved = savedJson(output.filePath("probe/" + frameFile));
    const auto savedProfile = savedJson(output.filePath("probe/" + profileFile));
    verifySaved(saved, savedProfile, frame);
    const auto nativeChannels = saved.value("channels").toArray();
    const auto nativeProfiles = savedProfile.value("channels").toArray();
    for (int gate : {Cdl5::Rows - 1, Cdl5::Rows, Cdl5::Rows + 1, Cdl5::MixedGateCount - 1}) {
        const bool farSegment = gate >= Cdl5::Rows;
        const int slot = farSegment ? 3 : 1;
        const int sourceGate = farSegment ? gate - Cdl5::Rows + Cdl5::FirstFarGate : gate;
        for (int bin = 0; bin < Cdl5::Columns; ++bin) {
            const double original = originalPower(frame, slot, sourceGate, bin);
            check(mixed.spectrum->row(gate)[bin] == original, "mixed raw spectrum uses the corresponding slot");
        }
        for (std::size_t stage = 0; stage < mixed.smoothed.size(); ++stage) {
            const auto nativeRow = farSegment ? nativeSixty.smoothed[stage]->row(sourceGate)
                                             : nativeFifteen.smoothed[stage]->row(sourceGate);
            check(std::ranges::equal(mixed.smoothed[stage]->row(gate), nativeRow),
                  "each smoothed display spectrum splices the native fitting input");
        }
        const auto native = nativeChannels[slot].toObject();
        check(matchesSavedNumber((*mixed.radialWind)[gate], native.value("radialWind").toArray()[sourceGate])
              && matchesSavedNumber((*mixed.cnr)[gate], native.value("cnr").toArray()[sourceGate]),
              "display winds and CNR match the saved uniform channels at the seam");
        const QJsonValue savedVertical = nativeProfiles[slot].toObject().value("verticalSpeed").toArray()[sourceGate];
        const auto &displayWind = (*mixedProfile)[gate];
        check(displayWind ? matchesSavedNumber((*displayWind)[2][0], savedVertical) : savedVertical.isNull(),
              "display profile is stitched from the uniform profiles");
    }
    if (!replay) {
        const auto nearGate = Cdl5::Rows - 1;
        const auto farGate = Cdl5::FirstFarGate;
        verifyGateMean(frame, 1, {nearGate - 1, nearGate, nearGate},
                       (*mixed.radialWind)[nearGate], (*mixed.cnr)[nearGate]);
        verifyGateMean(frame, 3, {farGate - 1, farGate, farGate + 1},
                       (*mixed.radialWind)[Cdl5::Rows], (*mixed.cnr)[Cdl5::Rows]);
    }
    backend.close();
    std::cout << "PASS UDP -> four saved uniform channels and profiles, three display channels\n";
}
