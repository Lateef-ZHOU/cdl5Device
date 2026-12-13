#include <Device.h>
#include <DAQFamily/DAQFrames.h>
#include <GaussianFit.h>
#include <GridSmoothing.h>
#include <QFile>

#include <cmath>
#include <tuple>
#include <array>
#include <numbers>
#include <cstdlib>
#include <new>
#include <QByteArray>
#include <iostream>
#include <type_traits>
// 只计入本线程与实机整帧等大的数组分配，测试报文由 QByteArray 持有。
static thread_local std::size_t frameAllocations;
void *operator new[](std::size_t size)
{
    if (size == Cdl5Collector::FrameBytes) ++frameAllocations;
    if (auto *p = std::malloc(size ? size : 1)) return p;
    throw std::bad_alloc{};
}
void operator delete[](void *p) noexcept { std::free(p); }
void operator delete[](void *p, std::size_t) noexcept { std::free(p); }

static constexpr std::array channelNames{"ADC0_6m", "ADC0_15m", "ADC0_30m", "ADC0_60m"};
static std::span<const unsigned char> rxBytes(const QByteArray &bytes)
{
    return {reinterpret_cast<const unsigned char *>(bytes.constData()), static_cast<std::size_t>(bytes.size())};
}
void check(bool value, const char *reason)
{ if (!value) { std::cerr << reason << '\n'; std::exit(1); } }
struct TestKey : DAQParamsKey { TestKey() {} };

// 一门 × 128 频点的测试规格：起始 bin 15、门宽 6 m，零风速参考由模板实参给出。
using PeakRange = LinearMapping<Cdl5::RangeStartM, static_cast<double>(Cdl5::GateSpacingM[0]), 1>;
using PeakFrequency = LinearMapping<Cdl5::FirstBin * Cdl5::BinMHz, Cdl5::BinMHz, 128>;
template <double Zero>
using PeakWind = LinearMapping<(Cdl5::FirstBin * Cdl5::BinMHz - Zero) * Cdl5::WindPerMHz,
    Cdl5::BinMHz * Cdl5::WindPerMHz, 128>;
template <double Zero>
using PeakSpectrum = PowerSpectrum<PeakRange, PeakFrequency, PeakWind<Zero>>;
template <double Zero>
using PeakChannel = AcqSaver::WindChannel<PeakRange, PeakFrequency, PeakWind<Zero>>;

template <double Zero>
[[nodiscard]] PeakChannel<Zero> makePeakChannel(std::unique_ptr<PeakSpectrum<Zero>> values)
{
    std::shared_ptr<const PeakSpectrum<Zero>> spectrum = std::move(values);
    auto radial = RadialWindCalculation::Calc(*spectrum);
    return {"peak", std::move(spectrum), std::move(radial.ws), std::move(radial.cnr)};
}
// 测试只借用数值区做逐字节解码对照，不创建动态传输帧。
struct ChannelView {
    std::span<const double> spectrum, radialWind, cnr;
};
std::array<ChannelView, std::tuple_size_v<Cdl5Collector::Frame>> view(const Cdl5Collector &collector)
{
    return std::apply([](const auto &...channel) {
        return std::array<ChannelView, std::tuple_size_v<Cdl5Collector::Frame>>{ChannelView{
            {channel.spectrum->begin(), channel.spectrum->size()},
            {channel.radialWind->begin(), channel.radialWind->size()},
            {channel.cnr->begin(), channel.cnr->size()}}...};
    }, collector.channels());
}
template<MonotonicMappingLike Range>
std::optional<LinAlg::ColumnVector<3>> sampleProfile(const TimedArray1D<Range> &frame, const double height)
{
    const double index = frame.axis.indexAt(height / frame.scale);
    if (index <= 0.0 || frame.size() == 1) return frame.front();
    if (index >= static_cast<double>(frame.size() - 1)) return frame.back();
    const auto low = static_cast<std::size_t>(index);
    if (index == static_cast<double>(low)) return frame[low];
    const double fraction = index - static_cast<double>(low);
    if (!frame[low] || !frame[low + 1]) return std::nullopt;
    return *frame[low] * (1.0 - fraction) + *frame[low + 1] * fraction;
}

void verify()
{
    using C = Cdl5Collector;
    const auto before = frameAllocations;
    const auto prototype = std::make_shared<C>(TestKey{}, 2);
    check(!prototype->settled(), "no channels before a full frame");
    const auto result = prototype->makeSelf();
    const auto retry = result->makeSelf();
    const RxTime stamp = RxTime{} + std::chrono::seconds(123);
    QByteArray frame((C::Points + 1) * 32, char(-1));
    qToLittleEndian(Cdl5::FrameMagic, frame.data());
    static_assert(Cdl5::FrameFormat == 0x0504060f && C::FrameBytes == 1843232);
    qToLittleEndian(quint32(0x0504060f), frame.data() + 4);
    qToLittleEndian(quint32((Cdl5::Rows << 16) | Cdl5::Columns), frame.data() + 8);
    qToLittleEndian(quint32(25000), frame.data() + 12);
    qToLittleEndian(quint32((10000 << 16) | (Cdl5::Profile << 12) | 15), frame.data() + 16);
    for (qsizetype i = 0; i < C::Points; ++i)
        for (int c = 0; c < Cdl5::Channels; ++c)
            qToLittleEndian(std::bit_cast<quint32>(float(i) + 0.25f * (c + 1)), frame.data() + (i + 1) * 32 + c * 4);
    check(!result->feed(rxBytes(QByteArray(31, 0)), stamp), "unaligned packet ignored");
    auto wrong = frame.first(1024);
    qToLittleEndian(quint32(0), wrong.data() + 8);
    check(!result->feed(rxBytes(wrong), stamp), "wrong dimensions rejected");
    wrong = frame.first(1024);
    qToLittleEndian(quint32(0x0504070f), wrong.data() + 4);
    check(!result->feed(rxBytes(wrong), stamp), "wrong lane format rejected");
    wrong = frame.first(1024);
    qToLittleEndian(quint32(0x05040607), wrong.data() + 4);
    check(!result->feed(rxBytes(wrong), stamp), "old three-slot mask rejected");
    wrong = frame.first(1024);
    qToLittleEndian(quint32(0), wrong.data() + 16);
    check(!result->feed(rxBytes(wrong), stamp), "wrong profile rejected");
    check(frameAllocations == before, "prototype, attempts or rejected packets allocated a frame");
    int packets = 0;
    for (qsizetype offset = 0; offset < frame.size(); offset += 1024) {
        const auto packet = frame.mid(offset, 1024);
        const bool last = offset + packet.size() == frame.size();
        const auto arrival = offset == 0 ? stamp : stamp + std::chrono::milliseconds(50);
        check(result->feed(rxBytes(packet), arrival) == last, "complete only at exact full frame size");
        check(frameAllocations == before + 1, "first valid packet must allocate exactly one reusable frame");
        ++packets;
    }
    check(packets == 1801, "1024-byte chunks and 32-byte tail");
    const auto decoded = view(*result);
    for (std::size_t slot = 0; slot < decoded.size(); ++slot) {
        check(decoded[slot].spectrum.size() == C::Points, "each uniform slot retains the full spectrum");
        for (std::size_t i = 0; i < decoded[slot].spectrum.size(); ++i)
            check(decoded[slot].spectrum[i] == double(i) + 0.25 * double(slot + 1),
                  "the original gates and bins are preserved in each slot");
    }
    // 从独立重建的去本底谱出发，核对两段拟合的逐门结果与发布的谱。
    {
        auto denoisedSix = std::make_unique<Cdl5SixFrame>();
        for (qsizetype i = 0; i < C::Points; ++i) {
            const qsizetype column = i % Cdl5::Columns;
            (*denoisedSix)[i] = i < Cdl5::Columns ? 0.0
                : decoded[0].spectrum[i] - decoded[0].spectrum[column];
        }
        std::shared_ptr<const Cdl5SixFrame> shared = std::move(denoisedSix);
        check(std::ranges::equal(*shared, *std::get<0>(result->channels()).denoised),
              "display source uses the background-subtracted spectrum before smoothing");
        const auto averaged = smoothAverage<GridAxis::Row, 3>(shared);
        const auto hann = smoothHann<GridAxis::Column, 7>(averaged);
        const auto gaussian = smoothGaussian<GridAxis::Column, 3>(averaged);
        const auto &smoothed = std::get<0>(result->channels()).smoothed;
        check(std::ranges::equal(*smoothed[0], *averaged) && std::ranges::equal(*smoothed[1], *hann)
              && std::ranges::equal(*smoothed[2], *gaussian), "published spectra match the three fitting inputs");
        const auto expected = RadialWindCalculation::Calc<Cdl5SixRange, Cdl5Frequency, Cdl5Wind>(
            [&hann, &gaussian](std::size_t row) {
                const std::span<const double, Cdl5Frequency::count> coarse{hann->row(row)};
                const std::span<const double, Cdl5Frequency::count> fine{gaussian->row(row)};
                const auto initial = GaussFit(coarse, Cdl5::CoarseFitMaxIter).params;
                return GaussFit(fine, initial).params;
            });
        check(std::ranges::equal(*expected.ws, decoded[0].radialWind)
              && std::ranges::equal(*expected.cnr, decoded[0].cnr),
              "wind and CNR use the Hann fit as the initial parameters for the Gaussian spectrum");
    }
    static_assert(Cdl5FifteenRange::count == 240 && Cdl5FifteenRange{}.at(239) == 3585);
    static_assert(Cdl5SixtyRange::count == 240 && Cdl5SixtyRange{}.at(0) == 0
        && Cdl5SixtyRange{}.at(239) == 14340);
    check(result->frameTime() == stamp && retry->frameTime() == RxTime{}, "first packet stamp and fresh retry");
    static_assert(std::tuple_size_v<C::Frame> == Cdl5::Channels);
    // 各路风速、CNR 和原始功率谱使用同一份静态通道规格。
    std::size_t index = 0;
    std::apply([&](const auto &...channel) {
        const auto verifyChannel = [&](const auto &c) {
            using SpectrumT = std::remove_cvref_t<decltype(*c.spectrum)>;
            using WindT = std::remove_cvref_t<decltype(*c.radialWind)>;
            using CnrT = std::remove_cvref_t<decltype(*c.cnr)>;
            using RangeT = typename SpectrumT::RowAxisType;
            using FrequencyT = typename SpectrumT::ColumnAxisType;
            static_assert(LinearMappingLike<RangeT>);
            static_assert(std::same_as<RangeT, typename WindT::AxisType>
                && std::same_as<RangeT, typename CnrT::AxisType>);
            check(c.name == channelNames[index]
                && RangeT::count == Cdl5::Rows && FrequencyT::count == Cdl5::Columns
                && FrequencyT::start == 15 * Cdl5::BinMHz && FrequencyT::step == Cdl5::BinMHz
                && RangeT::start == 0 && RangeT::step == Cdl5::GateSpacingM[index], "static channel specification");
            check(c.cnr->size() == c.radialWind->size()
                  && c.cnr->size() == RangeT::count,
                  "processing ran for every published gate");
            ++index;
        };
        (verifyChannel(channel), ...);
    }, result->channels());
    check(!retry->settled() && !prototype->settled(), "independent receive areas");
    check(result->feed(rxBytes(QByteArray(1024, 0)), stamp) && view(*result)[0].spectrum[0] == .25, "settled cannot be rewritten");
    auto missing = prototype->makeSelf();
    for (qsizetype offset = 0; offset < frame.size() - 32; offset += 1024)
        missing->feed(rxBytes(frame.mid(offset, 1024)), stamp);
    check(!missing->settled(), "lost tail remains incomplete for watchdog retry");
    // 起始 bin 是通道规格常量：帧头不符即拒收该帧，后续数据包也凑不成帧。
    QByteArray wrongBin = frame;
    qToLittleEndian(quint32((10000 << 16) | (Cdl5::Profile << 12) | (Cdl5::FirstBin + 1)), wrongBin.data() + 16);
    auto mismatched = prototype->makeSelf();
    for (qsizetype offset = 0; offset < wrongBin.size(); offset += 1024)
        mismatched->feed(rxBytes(wrongBin.mid(offset, 1024)), stamp);
    check(!mismatched->settled(), "frame with a different first bin accepted");
    auto splitHeader = prototype->makeSelf();
    check(!splitHeader->feed(rxBytes(frame.first(32)), stamp), "header-only packet accepted");
    for (qsizetype offset = 32; offset < frame.size(); offset += 1024)
        splitHeader->feed(rxBytes(frame.mid(offset, 1024)), stamp);
    check(splitHeader->settled() && std::ranges::equal(view(*splitHeader)[0].spectrum, view(*result)[0].spectrum),
          "header-only packet not confused with no header");

    // Npcap can receive seven original 1024-byte chunks as one 7168-byte batch.
    auto coalesced = prototype->makeSelf();
    check(!coalesced->feed(rxBytes(frame.first(7169)), stamp) && !coalesced->settled(),
          "coalesced but unaligned input rejected without consuming header");
    for (qsizetype offset = 0; offset < frame.size() - 32; offset += 7168) {
        const auto batch = frame.mid(offset, std::min<qsizetype>(7168, frame.size() - 32 - offset));
        check(!coalesced->feed(rxBytes(batch), stamp), "coalesced batches still require final record");
    }
    check(!coalesced->feed(rxBytes(QByteArray(64, 0)), stamp), "oversized tail rejected without partial append");
    check(coalesced->feed(rxBytes(frame.last(32)), stamp), "coalesced frame completes on actual tail");
    check(std::ranges::equal(view(*coalesced), view(*result), [](const auto &l, const auto &r) { return std::ranges::equal(l.spectrum, r.spectrum); })
          && coalesced->frameTime() == stamp,
          "coalescing preserves every ADC value and first arrival time");
}
int main(int argc, char **argv)
{
    static_assert(std::is_constructible_v<Cdl5Collector, const TestKey &, int>);
    const auto unaligned = QByteArray::fromHex("780000a03f");
    check(Cdl5::power(unaligned.constData() + 1) == 1.25, "unaligned little-endian float bit interpretation");
    check(Cdl5::command(2).toHex() == "43444c3502000000", "command wire bytes");
    check(Cdl5::decodeCommand(Cdl5::command(Cdl5::MaxAccumSeconds)) && !Cdl5::decodeCommand(Cdl5::command(Cdl5::MaxAccumSeconds + 1)),
          "duration beyond the 16-bit accumulation register rejected");
    verify();
    static_assert(Cdl5::ZeroWindReferenceMHz == 80.0, "zero-wind reference is a fixed model constant");
    const auto verifyProfile = []<class Range>() {
        std::array<WindProfile::Input<Range>, 4> grid;
        for (int i = 0; i < 4; ++i) {
            auto speeds = std::make_shared<Array1D<Range>>();
            std::fill(speeds->begin(), speeds->end(), 1.0);
            grid[i] = {WorldModel(i * 90.0, 30.0), std::move(speeds)};
        }
        const auto profile = WindProfile::Calc<Range>(grid, RxTime{});
        check(profile && profile->size() == Range::count,
              "wind profile has one vector per gate");
        for (std::size_t gate = 0; gate < Range::count; ++gate)
            check(std::abs(profile->position(gate) - Range{}.at(gate) / 2.0) < 1e-9
                    && (*profile)[gate] && std::abs((*profile)[gate]->operator()(2, 0) - 2.0) < 1e-9,
                  "every slant range is projected to height and inverted");
    };
    verifyProfile.operator()<Cdl5SixRange>();
    verifyProfile.operator()<Cdl5FifteenRange>();
    verifyProfile.operator()<Cdl5ThirtyRange>();
    verifyProfile.operator()<Cdl5SixtyRange>();
    WindProfileFrame<Cdl5SixtyRange> profile({}, 0.5);
    profile[60] = LinAlg::ColumnVector<3>{2, 0, 0};
    profile[61] = LinAlg::ColumnVector<3>{4, 0, 0};
    const auto interpolated = sampleProfile(profile, (profile.position(60) + profile.position(61)) / 2.0);
    const auto exact = sampleProfile(profile, profile.position(61));
    check(interpolated && std::abs(interpolated->operator()(0, 0) - 3.0) < 1e-9
            && exact && exact->operator()(0, 0) == 4.0
            && !sampleProfile(profile, (profile.position(61) + profile.position(62)) / 2.0),
          "the 60 m profile interpolates neighboring gates and preserves missing neighbors");
    const auto peak = []<double Zero>() {
        auto values = std::make_unique<PeakSpectrum<Zero>>();
        for (int i = 0; i < 128; ++i) (*values)[i] = 2 + 30 * std::exp(-0.5 * std::pow((i - 68) / 3.0, 2));
        return makePeakChannel<Zero>(std::move(values));
    };
    const auto wind = peak.operator()<Cdl5::ZeroWindReferenceMHz>();
    const auto outside = peak.operator()<1.0>();
    check(std::abs((*wind.radialWind)[0] - 0.775 * (83 * 500.0 / 512 - 80)) < 0.02
          && std::abs((*outside.radialWind)[0] - 0.775 * (83 * 500.0 / 512 - 1)) < 0.02 && (*wind.cnr)[0] == (*outside.cnr)[0]
          && std::abs((*wind.cnr)[0] - 10 * std::log10(std::sqrt(2 * std::numbers::pi) * 90 / 256)) < 0.02,
          "known peak, real bin offset, out-of-band reference still converts wind");
    static_assert(LinearMappingLike<Cdl5Wind> && Cdl5Wind::count == Cdl5Frequency::count);
    // 覆盖零点和原折返点两侧，含跨原折返点那一格内的分数峰位。
    for (const double frequency : {28.0, 80.0, 132.0, 184.0, 199.70703125, 200.0, 200.1953125, 226.0}) {
        const double bin = frequency / Cdl5::BinMHz - Cdl5::FirstBin;
        check(std::abs(Cdl5Wind{}.interpolate(bin) - 0.775 * (frequency - 80.0)) < 1e-9,
              "frequency maps to wind with one linear Doppler conversion");
    }
    std::cout << "PASS four uniform ADC0 channels, FP32, retry, chunks and coalesced batches\n";
    // 参数为整帧文件路径。逐个回放并检查四路 CNR。
    for (int i = 1; i < argc; ++i) {
        QFile file(QString::fromLocal8Bit(argv[i]));
        check(file.open(QIODevice::ReadOnly), "open captured frame");
        const auto collector = std::make_shared<Cdl5Collector>(TestKey{}, 1);
        while (!file.atEnd()) collector->feed(rxBytes(file.read(7168)), {});
        check(collector->settled() && Cdl5Frequency::start == 15 * Cdl5::BinMHz,
              "complete captured spectrum and ADC0 header metadata");
        const auto replayed = view(*collector);
        for (std::size_t channel = 0; channel < replayed.size(); ++channel) {
            const auto &measured = replayed[channel];
            check(measured.cnr.size() == Cdl5::Rows
                  && std::ranges::any_of(measured.cnr, [](double v) { return std::isfinite(v); }),
                  "replayed spectrum produces CNR on completion");
            std::cout << "Replay " << channelNames[channel]
                      << ": " << measured.cnr.size() << " gates, first bin " << Cdl5::FirstBin << '\n';
        }
    }
}
