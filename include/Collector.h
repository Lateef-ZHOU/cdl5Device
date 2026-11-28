#pragma once
#include <array>
#include <vector>
#include <cstring>
#include <memory>
#include <optional>
#include <span>
#include <utility>
#include <QString>
#include "DAQFamily/AcqSaver.h"
#include <DAQFamily/DAQCollector.h>
#include <DAQFamily/DAQFrames.h>
#include "Cdl5Protocol.h"
#include "Configuration.h"

namespace Cdl5 {
// 500 MSPS、512 点 FFT，波长 1550 nm（λ/2 = 0.775 m/s/MHz）。频移向上取正，与交付上位机的径向风换算一致。
inline constexpr int SampleRateHz = 500000000;
inline constexpr int FftLength = 512;
inline constexpr double BinMHz = SampleRateHz / 1000000.0 / FftLength;
inline constexpr double WavelengthM = 1550e-9;
// PL 0x26111901 的起始 bin：频率轴第 i 列 = (FirstBin + i)·BinMHz；帧头起始 bin 不符即拒收该帧。
inline constexpr int FirstBin = 15;

// 第四个硬件槽只提供远段。近段覆盖 240 × 15 m，切换处正好是 60 m 槽的下标 60。
inline constexpr int NearGateWidth = GateSpacingM[1];
inline constexpr int FarGateWidth = GateSpacingM[3];
static_assert((Rows * NearGateWidth) % FarGateWidth == 0);
inline constexpr int FirstFarGate = Rows * NearGateWidth / FarGateWidth;
inline constexpr int MixedGateCount = Rows + (Rows - FirstFarGate);
// 混合通道的 421 点边界表：由 constexpr 函数生成，映射内部静态持有；类型签名只带函数符号。
constexpr std::array<double, MixedGateCount + 1> mixedRangeEdges()
{
    std::array<double, MixedGateCount + 1> edges{};
    for (int i = 0; i < Rows; ++i)
        edges[i] = RangeStartM + i * NearGateWidth;
    for (int i = FirstFarGate; i <= Rows; ++i)
        edges[Rows + i - FirstFarGate] = RangeStartM + i * FarGateWidth;
    return edges;
}
} // namespace Cdl5

static_assert(Cdl5::GateSpacingM == std::array{6, 15, 30, 60}, "通道名须与门宽一致");
// 频率轴三路共用；距离轴按门宽区分，混合通道用 421 点表。
using Cdl5Frequency = LinearMapping<Cdl5::FirstBin * Cdl5::BinMHz, Cdl5::BinMHz, Cdl5::Columns>;
// 频率 → 风速按验收口径分段：0–200 MHz 用 (f−80)/1.29，200–250 MHz 折回 (f−330)/1.29。
// 换到下标域后曲线在 f=200 处有跳变（约 bin 189.8），不是单调表；风速值是映射不是轴，
// 用 TableMapping 交给族基，轴仍用 NonLinearMapping 保证单调。
namespace Cdl5WindDetail
{
inline constexpr double Divisor = 1.29;
inline constexpr double UpperBandOffsetMHz = 330.0;

[[nodiscard]] constexpr double velocityAtBin(const double bin) noexcept
{
    const double f = (Cdl5::FirstBin + bin) * Cdl5::BinMHz;
    return (f <= 200.0 ? f - Cdl5::ZeroWindReferenceMHz : f - UpperBandOffsetMHz) / Divisor;
}
} // namespace Cdl5WindDetail

constexpr std::array<double, Cdl5::Columns + 1> cdl5WindTable()
{
    std::array<double, Cdl5::Columns + 1> table{};
    for (int i = 0; i < Cdl5::Columns; ++i)
        table[i] = Cdl5WindDetail::velocityAtBin(static_cast<double>(i));
    table[Cdl5::Columns] = table[Cdl5::Columns - 1]; // 表尾供插值取上界；落盘只写前 count 项
    return table;
}

using Cdl5Wind = TableMapping<cdl5WindTable>;

// 镜面在 480 m：绘图遮蔽镜面之前的门，各门宽对应 480/门宽 个门（只给图页配置用，不进帧类型）。
inline constexpr int Cdl5MirrorM = 480;
template<int GateWidthM>
inline constexpr int Cdl5MirrorMask = Cdl5MirrorM / GateWidthM;

template<int GateWidthM>
using Cdl5Range = LinearMapping<Cdl5::RangeStartM, static_cast<double>(GateWidthM), Cdl5::Rows>;
using Cdl5SixRange = Cdl5Range<Cdl5::GateSpacingM[0]>;
using Cdl5ThirtyRange = Cdl5Range<Cdl5::GateSpacingM[2]>;
using Cdl5MixedRange = NonLinearMapping<Cdl5::mixedRangeEdges>;
static_assert(Cdl5MixedRange::count == Cdl5::MixedGateCount);
using Cdl5SixFrame = Grid2D<Cdl5SixRange, Cdl5Frequency, Cdl5Wind>;
using Cdl5ThirtyFrame = Grid2D<Cdl5ThirtyRange, Cdl5Frequency, Cdl5Wind>;
using Cdl5MixedFrame = Grid2D<Cdl5MixedRange, Cdl5Frequency, Cdl5Wind>;

template<MappingLike Range>
struct Cdl5Channel : AcqSaver::WindChannel<Range, Cdl5Frequency, Cdl5Wind>
{
    std::shared_ptr<const Grid2D<Range, Cdl5Frequency, Cdl5Wind>> denoised;
};

template<MappingLike Range>
[[nodiscard]] Cdl5Channel<Range> makeCdl5Channel(std::unique_ptr<Grid2D<Range, Cdl5Frequency, Cdl5Wind>> values,
    std::unique_ptr<Grid2D<Range, Cdl5Frequency, Cdl5Wind>> denoisedValues, const char *name)
{
    auto radial = RadialWindCalculation::Calc(*denoisedValues);
    return {{name ? name : "", std::move(values), std::move(radial.ws), std::move(radial.cnr)}, std::move(denoisedValues)};
}

using Cdl5SixChannel = Cdl5Channel<Cdl5SixRange>;
using Cdl5ThirtyChannel = Cdl5Channel<Cdl5ThirtyRange>;
using Cdl5MixedChannel = Cdl5Channel<Cdl5MixedRange>;

// 线帧保持四个 FP32 槽。收齐后解出两个均匀通道和一个拼接通道。
class Cdl5Collector final
    : public DAQCollector
{
public:
    using Frame = std::tuple<Cdl5SixChannel, Cdl5ThirtyChannel, Cdl5MixedChannel>;
    [[nodiscard]] const Frame &channels() const noexcept { return *frame_; }
    [[nodiscard]] bool settled() const override { return frame_.has_value(); }

    static constexpr qsizetype Points = Cdl5::Rows * Cdl5::Columns;
    static constexpr qsizetype FrameBytes = (Points + 1) * Cdl5::RecordBytes;
    // 原型只持配置；makeSelf 取得本次快照，首个有效包到达后才申请整帧缓冲。
    Cdl5Collector(const DAQParamsKey &, int seconds, Runtime timing = {})
        : DAQCollector(std::move(timing)), accumSec(seconds) {}
    const int accumSec;
    template<class Storage = Cdl5Collector>
    [[nodiscard]] std::shared_ptr<Storage> makeSelf() const
    {
        return std::make_shared<Storage>(static_cast<const DAQParamsKey &>(*this), accumSec, runtime);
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

    // 从硬件帧直接填最终谱。混合谱近段取 15 m 槽，远段取 60 m 槽。
    // 原谱进 spectrum（落盘），去噪谱进 denoised（绘图与风速/CNR 拟合）。
    // 本底 = 各槽第一个距离门（镜面之前）；混合通道远段用 60 m 槽自己的首门。
    Frame decode() const
    {
        const char *const data = raw_.get();
        auto six = std::make_unique<Cdl5SixFrame>();
        auto sixDenoised = std::make_unique<Cdl5SixFrame>();
        auto thirty = std::make_unique<Cdl5ThirtyFrame>();
        auto thirtyDenoised = std::make_unique<Cdl5ThirtyFrame>();
        auto fifteen = std::make_unique<Cdl5MixedFrame>();
        auto fifteenDenoised = std::make_unique<Cdl5MixedFrame>();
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
            (*six)[i] = p6;
            (*sixDenoised)[i] = denoisedValue(p6, sixFloor);
            (*fifteen)[i] = p15;
            (*fifteenDenoised)[i] = denoisedValue(p15, fifteenFloor);
            (*thirty)[i] = p30;
            (*thirtyDenoised)[i] = denoisedValue(p30, thirtyFloor);
            if (i >= Cdl5::FirstFarGate * Cdl5::Columns) {
                const qsizetype farIndex = i + (Cdl5::Rows - Cdl5::FirstFarGate) * Cdl5::Columns;
                const double p60 = Cdl5::power(record + 12);
                (*fifteen)[farIndex] = p60;
                (*fifteenDenoised)[farIndex] = p60 - sixtyFloor[column];
            }
        }
        return {makeCdl5Channel(std::move(six), std::move(sixDenoised), "ADC0_6m"),
                makeCdl5Channel(std::move(thirty), std::move(thirtyDenoised), "ADC0_30m"),
                makeCdl5Channel(std::move(fifteen), std::move(fifteenDenoised), "ADC0_15m")};
    }

    std::unique_ptr<char[]> raw_; // 原样帧（含帧头记录）；解析后释放
    qsizetype received_ = 0;                        // 已收字节，凑满 FrameBytes 即齐
};
static_assert(DAQCollectorLike<Cdl5Collector>);
