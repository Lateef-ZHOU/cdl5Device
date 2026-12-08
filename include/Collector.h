#pragma once
#include <array>
#include <cstddef>
#include <vector>
#include <cstring>
#include <memory>
#include <optional>
#include <span>
#include <tuple>
#include <utility>
#include <QString>
#include "DAQFamily/AcqSaver.h"
#include <DAQFamily/DAQCollector.h>
#include <DAQFamily/DAQFrames.h>
#include "Cdl5Protocol.h"
#include "Configuration.h"
#include "ObjectPolicy.h"

namespace Cdl5 {
// 500 MSPS、512 点 FFT，波长 1550 nm（λ/2 = 0.775 m/s/MHz）。频移向上取正，与交付上位机的径向风换算一致。
inline constexpr int SampleRateHz = 500000000;
inline constexpr int FftLength = 512;
inline constexpr double BinMHz = SampleRateHz / 1000000.0 / FftLength;
inline constexpr double WavelengthM = 1550e-9;
inline constexpr double WindPerMHz = WavelengthM * 1'000'000.0 / 2.0;
// PL 0x26111901 的起始 bin：频率轴第 i 列 = (FirstBin + i)·BinMHz；帧头起始 bin 不符即拒收该帧。
inline constexpr int FirstBin = 15;
inline constexpr int DenoisedDisplaySource = 1;

} // namespace Cdl5

static_assert(Cdl5::GateSpacingM == std::array{6, 15, 30, 60}, "通道名须与门宽一致");
// 四槽共用频率轴，距离轴按各槽门宽确定。
using Cdl5Frequency = LinearMapping<Cdl5::FirstBin * Cdl5::BinMHz, Cdl5::BinMHz, Cdl5::Columns>;
// 单站多普勒换算，沿用本机频移向上取正。两轴共用同一频率起点、步长和点数。
using Cdl5Wind = LinearMapping<(Cdl5Frequency::start - Cdl5::ZeroWindReferenceMHz) * Cdl5::WindPerMHz,
    Cdl5Frequency::step * Cdl5::WindPerMHz, Cdl5Frequency::count>;

template<int GateWidthM>
using Cdl5Range = LinearMapping<Cdl5::RangeStartM, static_cast<double>(GateWidthM), Cdl5::Rows>;
using Cdl5SixRange = Cdl5Range<Cdl5::GateSpacingM[0]>;
using Cdl5FifteenRange = Cdl5Range<Cdl5::GateSpacingM[1]>;
using Cdl5ThirtyRange = Cdl5Range<Cdl5::GateSpacingM[2]>;
using Cdl5SixtyRange = Cdl5Range<Cdl5::GateSpacingM[3]>;
using Cdl5SixFrame = PowerSpectrum<Cdl5SixRange, Cdl5Frequency, Cdl5Wind>;
using Cdl5FifteenFrame = PowerSpectrum<Cdl5FifteenRange, Cdl5Frequency, Cdl5Wind>;
using Cdl5ThirtyFrame = PowerSpectrum<Cdl5ThirtyRange, Cdl5Frequency, Cdl5Wind>;
using Cdl5SixtyFrame = PowerSpectrum<Cdl5SixtyRange, Cdl5Frequency, Cdl5Wind>;

template<MappingLike Range>
struct Cdl5Channel : AcqSaver::WindChannel<Range, Cdl5Frequency, Cdl5Wind>
{
    using Spectrum = PowerSpectrum<Range, Cdl5Frequency, Cdl5Wind>;
    std::array<std::shared_ptr<const Spectrum>, 3> smoothed; // 均值、均值 + Hann、均值 + 高斯
    // 共享原有 240 × 240 的去本底谱。混合图沿近、远两段分别借读。
    std::array<std::shared_ptr<const double[]>, 2> denoisedParts{};

    [[nodiscard]] std::span<const double> denoisedPart(std::size_t index) const
    {
        constexpr std::size_t points = Cdl5::Rows * Cdl5::Columns;
        const auto &part = denoisedParts[index];
        return part ? std::span<const double>{part.get(), points} : std::span<const double>{};
    }

    [[nodiscard]] const std::shared_ptr<const Spectrum> &displaySpectrum(int source) const
    {
        if (source > Cdl5::DenoisedDisplaySource) {
            const auto stage = static_cast<std::size_t>(source - Cdl5::DenoisedDisplaySource - 1);
            if (stage < smoothed.size()) return smoothed[stage];
        }
        return this->spectrum;
    }
};

using Cdl5SixChannel = Cdl5Channel<Cdl5SixRange>;
using Cdl5FifteenChannel = Cdl5Channel<Cdl5FifteenRange>;
using Cdl5ThirtyChannel = Cdl5Channel<Cdl5ThirtyRange>;
using Cdl5SixtyChannel = Cdl5Channel<Cdl5SixtyRange>;

// 四个 FP32 槽依次解成四路完整的均匀通道。
class Cdl5Collector final
    : public DAQCollector
{
public:
    using Frame = std::tuple<Cdl5SixChannel, Cdl5FifteenChannel, Cdl5ThirtyChannel, Cdl5SixtyChannel>;
    [[nodiscard]] const Frame &channels() const noexcept { return *frame_; }
    [[nodiscard]] bool settled() const override { return frame_.has_value(); }

    static constexpr qsizetype Points = Cdl5::Rows * Cdl5::Columns;
    static constexpr qsizetype FrameBytes = (Points + 1) * Cdl5::RecordBytes;
    // 原型只持配置；makeSelf 取得本次快照，首个有效包到达后才申请整帧缓冲。
    Cdl5Collector(const DAQParamsKey &, int seconds, Runtime timing = {})
        : DAQCollector(std::move(timing)), accumSec(seconds) {}
    const int accumSec;
    [[nodiscard]] std::shared_ptr<Cdl5Collector> makeSelf() const
    {
        return std::make_shared<Cdl5Collector>(static_cast<const DAQParamsKey &>(*this), accumSec, runtime);
    }

    int timeoutMs() const override { return (accumSec + 5) * 1000; }
    std::vector<std::vector<unsigned char>> buildStart() const override
    {
        const auto command = Cdl5::command(static_cast<quint32>(accumSec));
        return {{command.cbegin(), command.cend()}};
    }
    std::vector<std::vector<unsigned char>> buildStop() const override
    {
        const auto command = Cdl5::command(0);
        return {{command.cbegin(), command.cend()}};
    }

private:
    std::optional<Frame> frame_;
    void onFeed(const Feed &item, const RxTime at) override { frame_ = assemble(item, at); }

    std::optional<Frame> assemble(std::span<const unsigned char> bytes, RxTime at)
    {
        // DMA emits at most ChunkBytes; receive offload can coalesce several chunks.
        // Validate record alignment and remaining frame capacity, not the send chunk size.
        if (bytes.empty() || bytes.size() % Cdl5::RecordBytes != 0
            || bytes.size() > static_cast<std::size_t>(FrameBytes - received_))
            return std::nullopt;
        const bool first = received_ == 0;
        // One header per complete frame, not one per UDP datagram. The header record stays in the frame.
        if (first && (Cdl5::word(bytes.data()) != Cdl5::FrameMagic
                      || Cdl5::word(bytes.data() + 4) != Cdl5::FrameFormat
                      || Cdl5::word(bytes.data() + 8) != ((quint32(Cdl5::Rows) << 16) | Cdl5::Columns)
                      || ((Cdl5::word(bytes.data() + 16) >> 12) & 15) != quint32(Cdl5::Profile)
                      || (Cdl5::word(bytes.data() + 16) & 0x1ff) != quint32(Cdl5::FirstBin)))
            return std::nullopt;
        if (first)
            frameTime_ = at;
        if (!raw_) raw_ = std::make_unique_for_overwrite<char[]>(FrameBytes);
        std::memcpy(raw_.get() + received_, bytes.data(), bytes.size());
        received_ += static_cast<qsizetype>(bytes.size());
        if (received_ != FrameBytes)
            return std::nullopt;
        auto channels = decode();
        raw_.reset();
        return channels;
    }

    template<MappingLike Range>
    [[nodiscard]] static Cdl5Channel<Range> makeCdl5Channel(
        std::unique_ptr<PowerSpectrum<Range, Cdl5Frequency, Cdl5Wind>> values,
        std::unique_ptr<PowerSpectrum<Range, Cdl5Frequency, Cdl5Wind>> denoisedValues, const char *name)
    {
        std::shared_ptr<const PowerSpectrum<Range, Cdl5Frequency, Cdl5Wind>> denoised{std::move(denoisedValues)};
        auto fit = makeSmoothedRowFit(denoised, Cdl5::CoarseFitMaxIter);
        auto radial = RadialWindCalculation::Calc<Range, Cdl5Frequency, Cdl5Wind>(fit);
        const auto *samples = std::addressof((*denoised)[0]);
        return {{name ? name : "", std::move(values), std::move(radial.ws), std::move(radial.cnr)}, std::move(fit.spectra),
            {std::shared_ptr<const double[]>(std::move(denoised), samples), {}}};
    }

    // 从硬件帧直接填四路谱。
    // 原谱供保存和显示，去本底谱供平滑拟合和未平滑源显示。
    // 本底取各槽第一个距离门（镜面之前）。
    Frame decode() const
    {
        const char *const data = raw_.get();
        auto six = std::make_unique<Cdl5SixFrame>();
        auto sixDenoised = std::make_unique<Cdl5SixFrame>();
        auto thirty = std::make_unique<Cdl5ThirtyFrame>();
        auto thirtyDenoised = std::make_unique<Cdl5ThirtyFrame>();
        auto fifteen = std::make_unique<Cdl5FifteenFrame>();
        auto fifteenDenoised = std::make_unique<Cdl5FifteenFrame>();
        auto sixty = std::make_unique<Cdl5SixtyFrame>();
        auto sixtyDenoised = std::make_unique<Cdl5SixtyFrame>();
        const auto floorOf = [&](const int slot) {
            std::array<double, Cdl5::Columns> floor{};
            for (qsizetype c = 0; c < Cdl5::Columns; ++c)
                floor[c] = Cdl5::power(data + (c + 1) * Cdl5::RecordBytes + slot * 4);
            return floor;
        };
        const auto sixFloor = floorOf(0);
        const auto fifteenFloor = floorOf(1);
        const auto thirtyFloor = floorOf(2);
        const auto sixtyFloor = floorOf(3);
        for (qsizetype i = 0; i < Points; ++i) {
            const char *record = data + (i + 1) * Cdl5::RecordBytes;
            const qsizetype column = i % Cdl5::Columns;
            const auto denoisedValue = [&](const double value, const auto &floor) {
                return i < Cdl5::Columns ? 0.0 : value - floor[column]; // 本底门自身归零
            };
            const double p6 = Cdl5::power(record);
            const double p15 = Cdl5::power(record + 4);
            const double p30 = Cdl5::power(record + 8);
            const double p60 = Cdl5::power(record + 12);
            (*six)[i] = p6;
            (*sixDenoised)[i] = denoisedValue(p6, sixFloor);
            (*fifteen)[i] = p15;
            (*fifteenDenoised)[i] = denoisedValue(p15, fifteenFloor);
            (*thirty)[i] = p30;
            (*thirtyDenoised)[i] = denoisedValue(p30, thirtyFloor);
            (*sixty)[i] = p60;
            (*sixtyDenoised)[i] = denoisedValue(p60, sixtyFloor);
        }
        return {makeCdl5Channel(std::move(six), std::move(sixDenoised), "ADC0_6m"),
                makeCdl5Channel(std::move(fifteen), std::move(fifteenDenoised), "ADC0_15m"),
                makeCdl5Channel(std::move(thirty), std::move(thirtyDenoised), "ADC0_30m"),
                makeCdl5Channel(std::move(sixty), std::move(sixtyDenoised), "ADC0_60m")};
    }

    std::unique_ptr<char[]> raw_; // 原样帧（含帧头记录）；解析后释放
    qsizetype received_ = 0;                        // 已收字节，凑满 FrameBytes 即齐
};
static_assert(DAQCollectorLike<Cdl5Collector>);
