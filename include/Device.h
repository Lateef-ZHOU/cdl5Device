#pragma once
#include "ObjectPolicy.h"
#include <algorithm>
#include <cstddef>
#include <filesystem>
#include <vector>
#include <string>
#include <format>
#include "DAQChartSpecification.h"
#include "WindBarbItem.h"
#include "SurfaceItem.h"
#include "Wind2DItem.h"
#include "RadialWindHeatmapItem.h"
#include <limits>
#include <memory>
#include <optional>
#include <array>
#include <tuple>
#include <utility>
#include <boost/circular_buffer.hpp>
#include "DAQFamily/AcqSaver.h"
#include "DAQFamily/DAQFrames.h"
#include <chrono>
#include <QDir>
#include <QtQml/qqmlregistration.h>
#include <QVariantMap>
#include <DAQFamily/DAQDevice.h>
#include <PcapForm.h>
#include "Collector.h"

namespace Cdl5 {
// 显示近段取 15 m 槽，远段从 60 m 槽的 3600 m 门开始。
inline constexpr int NearGateWidth = GateSpacingM[1];
inline constexpr int FarGateWidth = GateSpacingM[3];
static_assert((Rows * NearGateWidth) % FarGateWidth == 0);
inline constexpr int FirstFarGate = Rows * NearGateWidth / FarGateWidth;
inline constexpr int MixedGateCount = Rows + (Rows - FirstFarGate);

struct MixedRangeTable final
{
    static constexpr std::size_t size = MixedGateCount;
    [[nodiscard]] static consteval std::array<double, size> makeCoordinates() noexcept
    {
        std::array<double, size> coordinates{};
        for (int i = 0; i < Rows; ++i)
            coordinates[i] = RangeStartM + i * NearGateWidth;
        for (int i = FirstFarGate; i < Rows; ++i)
            coordinates[Rows + i - FirstFarGate] = RangeStartM + i * FarGateWidth;
        return coordinates;
    }
};
} // namespace Cdl5

// 默认镜面斜距。功率谱曲面要求最短通道至少保留两个顶点行。
inline constexpr int Cdl5MirrorM = 480;
inline constexpr double Cdl5MirrorLimitM = Cdl5::RangeStartM + (Cdl5::Rows - 2) * Cdl5::GateSpacingM[0];

using Cdl5MixedRange = MonotonicTableMapping<Cdl5::MixedRangeTable>;
using Cdl5MixedFrame = PowerSpectrum<Cdl5MixedRange, Cdl5Frequency, Cdl5Wind>;
using Cdl5MixedChannel = Cdl5Channel<Cdl5MixedRange>;
static_assert(Cdl5MixedRange::count == Cdl5::MixedGateCount);
static_assert(ValueObject<Cdl5::MixedRangeTable>);

// Qt 图页接收 6 m、30 m 和 15/60 m 拼接视图。
using Cdl5Profiles = std::tuple<AcqSaver::ProfileChannel<Cdl5SixRange>,
    AcqSaver::ProfileChannel<Cdl5ThirtyRange>,
    AcqSaver::ProfileChannel<Cdl5MixedRange>>;
using Cdl5DisplayFrame = std::tuple<Cdl5SixChannel, Cdl5ThirtyChannel, Cdl5MixedChannel>;
using Cdl5Channels = std::shared_ptr<const Cdl5DisplayFrame>;

class Cdl5RadialWindHeatmap final : public RadialWindHeatmapItem
{
    Q_OBJECT
    QML_ELEMENT
    QML_UNCREATABLE("由 CDL5 图页创建")
public:
    explicit Cdl5RadialWindHeatmap(const QVariantMap &configuration, QQuickItem *parent)
        : RadialWindHeatmapItem(configuration, parent)
    {
        xAxis_.title = QStringLiteral("采集时间（估算）");
    }

    Q_INVOKABLE bool appendChannels(int channel, const Cdl5Channels &channels, RxTime begin, RxTime end)
    {
        if (!channels) return false;
        switch (channel)
        {
        case 0: return appendColumn(begin, end, std::get<0>(*channels).radialWind);
        case 1: return appendColumn(begin, end, std::get<1>(*channels).radialWind);
        case 2: return appendColumn(begin, end, std::get<2>(*channels).radialWind);
        default: return false;
        }
    }
};

static_assert(StationaryObject<Cdl5RadialWindHeatmap>);
struct Cdl5ChannelsQml {
    Q_GADGET
    QML_FOREIGN(Cdl5Channels)
    QML_ANONYMOUS
};
struct Cdl5ProfilesQml
{
    Q_GADGET
    QML_FOREIGN(Cdl5Profiles)
    QML_ANONYMOUS
};

// 末端官邸同时是 Handle、Device 与采集卡族，唯一 QObject 来自 PcapHandle；
// 处理、显示、落盘与风廓线由本官邸按通道规格完成，族层只提供单卡测试与收包入口。
class Cdl5Device final
#ifdef Q_MOC_RUN
    : public PcapHandle // 元对象基类：唯一 QObject 来自 Handle，模板层不加 Q_OBJECT。
#else
    : public DAQDevice<PcapHandle, Cdl5Collector>
#endif
{
    Q_OBJECT
    QML_ELEMENT
    QML_ATTACHED(Cdl5Device)
    QML_UNCREATABLE("由 Cdl5Module 持有")
    Q_PROPERTY(std::string displayName MEMBER displayName CONSTANT)
    Q_PROPERTY(std::string subtitle MEMBER subtitle CONSTANT)
    Q_PROPERTY(bool isOpen READ isOpen)
    Q_PROPERTY(QVariant holder READ qmlHolder)
    Q_PROPERTY(QVariantMap connectionParameters READ connectionParameters CONSTANT)
    Q_PROPERTY(QVariantMap acquisitionParameters READ acquisitionParameters CONSTANT)
    using Base = DAQDevice<PcapHandle, Cdl5Collector>;
public:
    static Cdl5Device *qmlAttachedProperties(QObject *owner) { return new Cdl5Device(owner); }
    explicit Cdl5Device(QObject *parent)
        : Base("采集·国实CDL5", std::format("{} kHz", Cdl5::RateHz / 1000), parent)
    {
        setObjectName(QStringLiteral("Cdl5%1K").arg(Cdl5::RateHz / 1000));
    }
    ~Cdl5Device() override { PreDestruction(); }
    QVariantMap connectionParameters() const
    { return PcapForm::connectionParameters(); }
    QVariantMap acquisitionParameters() const
    {
        return {{"accumMin", 1}, {"accumMax", Cdl5::MaxAccumSeconds}, {"accumDefault", 1},
                {"saveDirDefault", QUrl::fromLocalFile(QDir::currentPath())}};
    }
    // 型号判据：累积时间须在 1~MaxAccumSeconds 秒内，越界记录原因并返回空；不造 Collector、不发令。
    [[nodiscard]] std::shared_ptr<DAQCollector> paramsFor(int accumSec) const override
    {
        if (accumSec < 1 || accumSec > Cdl5::MaxAccumSeconds)
        {
            Q_EMIT logMessage(std::format("累积时间 {} 秒超出本型号范围（{}~{} 秒），未启动", accumSec, 1, Cdl5::MaxAccumSeconds));
            return {};
        }
        return this->parametersForModel(accumSec);
    }
    Q_INVOKABLE QVariantMap chartParameters(int channel = 0, double mirrorM = Cdl5MirrorM) const
    {
        if (!(mirrorM >= Cdl5::RangeStartM && mirrorM <= Cdl5MirrorLimitM)) return {};
        const auto specification = [mirrorM]<class Range>(QString name, std::optional<double> lastGateEnd = std::nullopt) {
            const Range axis{};
            int rangeMask = 0;
            while (axis.at(rangeMask) < mirrorM) ++rangeMask;
            auto result = DAQChartSpecification::make<Range, Cdl5Frequency>(
                -90, 90, std::numeric_limits<float>::max(), rangeMask, lastGateEnd);
            result.insert("channels", static_cast<int>(std::tuple_size_v<Cdl5DisplayFrame>));
            result.insert("channelName", name);
            result.insert("mirrorDistance", mirrorM);
            result.insert("mirrorLimit", Cdl5MirrorLimitM);
            result.insert("cnrMin", -50);
            result.insert("cnrMax", 50);
            return result;
        };
        switch (channel)
        {
        case 0: return specification.template operator()<Cdl5SixRange>(QStringLiteral("6m"));
        case 1: return specification.template operator()<Cdl5ThirtyRange>(QStringLiteral("30m"));
        case 2: return specification.template operator()<Cdl5MixedRange>(QStringLiteral("15m"),
            Cdl5::RangeStartM + Cdl5::Rows * Cdl5::FarGateWidth);
        default: return {};
        }
    }
    Q_INVOKABLE static Cdl5RadialWindHeatmap *createRadialWindHeatmap(QQuickItem *parent,
        const QVariantMap &configuration)
    {
        return new Cdl5RadialWindHeatmap(configuration, parent);
    }
Q_SIGNALS:
    void lockChanged(HandleCore::ResourcePhase phase) override;
    void channelsReady(const Cdl5Channels &channels, RxTime begin, RxTime end);
    void profilesReady(const Cdl5Profiles &profiles);
public Q_SLOTS:
    bool open(int interfaceIndex)
    {
        const auto params = PcapForm::parseParameters(*this, interfaceIndex,
            "192.168.100.200", 55200, "192.168.100.100", 55200, std::nullopt,
            kPcapReadTimeout, kPcapKernelBufferBytes);
        // 末端的 open 槽按名遮住 Handle::open；连接参数交给 Handle 本身。
        return params && PcapHandle::open(*params);
    }
    void close() { PcapHandle::close(); }
    void startTest(int accumSec, bool save, const QUrl &folder)
    {
        Base::startTest(accumSec, save, QDir(folder.toLocalFile()).filesystemPath(),
                        AcqSaver::sessionDir(this->objectName().toStdString(), std::chrono::system_clock::now()));
    }
    void cancelTest() noexcept { Base::cancelTest(); }
private:
    template<class Mixed, class Near, class Far, class... Args>
    [[nodiscard]] static std::shared_ptr<Mixed> makeMixedDisplay(const std::shared_ptr<const Near> &nearSegment,
        const std::shared_ptr<const Far> &farSegment, Args &&...args)
    {
        if (!nearSegment && !farSegment) return {};
        auto result = std::make_shared<Mixed>(std::forward<Args>(args)...);
        const auto width = static_cast<std::ptrdiff_t>(result->size() / Cdl5::MixedGateCount);
        if (nearSegment)
            std::copy(nearSegment->begin(), nearSegment->end(), result->begin());
        if (farSegment)
            std::copy(farSegment->begin() + Cdl5::FirstFarGate * width, farSegment->end(),
                      result->begin() + Cdl5::Rows * width);
        return result;
    }

    void onConsume(const std::shared_ptr<const Cdl5Collector> &frame) override
    {
        const auto &[six, fifteen, thirty, sixty] = frame->channels();
        Cdl5MixedChannel display{{fifteen.name,
            makeMixedDisplay<Cdl5MixedFrame>(fifteen.spectrum, sixty.spectrum),
            makeMixedDisplay<Array1D<Cdl5MixedRange>>(fifteen.radialWind, sixty.radialWind),
            makeMixedDisplay<Array1D<Cdl5MixedRange>>(fifteen.cnr, sixty.cnr)}, {},
            {fifteen.denoisedParts[0], sixty.denoisedParts[0]}};
        for (std::size_t i = 0; i < display.smoothed.size(); ++i)
            display.smoothed[i] = makeMixedDisplay<Cdl5MixedFrame>(fifteen.smoothed[i], sixty.smoothed[i]);
        // 首个有效包的接收时刻和本次累积时长给出三路共用的估算区间。
        const auto end = frame->frameTime();
        Q_EMIT this->channelsReady(std::make_shared<const Cdl5DisplayFrame>(six, thirty, std::move(display)),
            end - std::chrono::seconds(frame->accumSec), end);
        const auto card = this->objectName().toStdString();
        std::apply([&](const auto &...ch) {
            AcqSaver::saveWind(frame->frameTime(), card, {frame->accumSec, frame->runtime}, ch...);
        }, frame->channels());
        beams_.push_back(frame);
        if (!frame->runtime.sync || !beams_.full()) return;
        const auto invert = [&](auto index) {
            using Channel = std::tuple_element_t<decltype(index)::value, Cdl5Collector::Frame>;
            using Range = typename Channel::RangeType;
            std::array<WindProfile::Input<Range>, WindProfile::kBeams> inputs;
            for (std::size_t beam = 0; beam < inputs.size(); ++beam)
                inputs[beam] = {beams_[beam]->runtime.pose,
                    std::get<decltype(index)::value>(beams_[beam]->channels()).radialWind};
            return AcqSaver::ProfileChannel<Range>{std::get<decltype(index)::value>(frame->channels()).name,
                WindProfile::Calc<Range>(inputs, frame->frameTime())};
        };
        const auto profiles = std::tuple{invert(std::integral_constant<std::size_t, 0>{}),
                                         invert(std::integral_constant<std::size_t, 1>{}),
                                         invert(std::integral_constant<std::size_t, 2>{}),
                                         invert(std::integral_constant<std::size_t, 3>{})};
        const auto &nearProfile = std::get<1>(profiles).profile;
        const auto &farProfile = std::get<3>(profiles).profile;
        const double scale = nearProfile ? nearProfile->scale : (farProfile ? farProfile->scale : 0.0);
        const Cdl5Profiles displayProfiles{std::get<0>(profiles), std::get<2>(profiles),
            AcqSaver::ProfileChannel<Cdl5MixedRange>{fifteen.name,
                makeMixedDisplay<WindProfileFrame<Cdl5MixedRange>>(nearProfile, farProfile, frame->frameTime(), scale)}};
        Q_EMIT this->profilesReady(displayProfiles);
        std::apply([&](const auto &...ch) {
            AcqSaver::saveProfile(frame->frameTime(), card, {frame->accumSec, frame->runtime}, ch...);
        }, profiles);
    }

    boost::circular_buffer<std::shared_ptr<const Cdl5Collector>> beams_{WindProfile::kBeams};

    void PreDestruction() noexcept final
    {
        static_assert(FinalLifecycleLayer<Cdl5Device, decltype(&Cdl5Device::PreDestruction),
                                          HandleBase, DeviceBase>);
        Base::PreDestruction();
    }
};

// 末端仅提供 Qt 入口；历史和绘制由 ChartCore 的模板实现。
class Cdl5SixWindBarb
#ifdef Q_MOC_RUN
    : public WindBarbChart
#else
    : public WindBarbItem<WindProfileFrame<Cdl5SixRange>>
#endif
{
    Q_OBJECT
    QML_ELEMENT
public:
    explicit Cdl5SixWindBarb(QQuickItem *parent = nullptr) : WindBarbItem(parent) {}
    Q_INVOKABLE void appendProfiles(const Cdl5Profiles &profiles)
    { appendColumn(std::get<0>(profiles).profile); }
};

// 末端仅提供 Qt 入口；历史和绘制由 ChartCore 的模板实现。
class Cdl5ThirtyWindBarb
#ifdef Q_MOC_RUN
    : public WindBarbChart
#else
    : public WindBarbItem<WindProfileFrame<Cdl5ThirtyRange>>
#endif
{
    Q_OBJECT
    QML_ELEMENT
public:
    explicit Cdl5ThirtyWindBarb(QQuickItem *parent = nullptr) : WindBarbItem(parent) {}
    Q_INVOKABLE void appendProfiles(const Cdl5Profiles &profiles)
    { appendColumn(std::get<1>(profiles).profile); }
};

// 末端仅提供 Qt 入口；历史和绘制由 ChartCore 的模板实现。
class Cdl5FifteenWindBarb
#ifdef Q_MOC_RUN
    : public WindBarbChart
#else
    : public WindBarbItem<WindProfileFrame<Cdl5MixedRange>>
#endif
{
    Q_OBJECT
    QML_ELEMENT
public:
    explicit Cdl5FifteenWindBarb(QQuickItem *parent = nullptr) : WindBarbItem(parent) {}
    Q_INVOKABLE void appendProfiles(const Cdl5Profiles &profiles)
    { appendColumn(std::get<2>(profiles).profile); }
};

// 仅适配 Qt 元对象；类型与只读份额直达绘图数值入口。
class Cdl5SixSpectrum : public SurfaceItem
{
    Q_OBJECT
    QML_ELEMENT
public:
    explicit Cdl5SixSpectrum(QQuickItem *parent = nullptr) : SurfaceItem(parent) {}
    Q_INVOKABLE bool setData(const Cdl5Channels &channels, double low, double high, int source = 0)
    {
        if (!channels) return false;
        const auto &channel = std::get<0>(*channels);
        if (source == Cdl5::DenoisedDisplaySource)
            return setSpectrum<Cdl5SixFrame>(channel.denoisedPart(0), {}, low, high);
        return setSpectrum(channel.displaySpectrum(source), low, high);
    }
};

// 仅适配 Qt 元对象；类型与只读份额直达绘图数值入口。
class Cdl5SixRadialWind : public Wind2DItem
{
    Q_OBJECT
    QML_ELEMENT
public:
    explicit Cdl5SixRadialWind(QQuickItem *parent = nullptr) : Wind2DItem(parent) {}
    Q_INVOKABLE void setData(const Cdl5Channels &channels)
    {
        if (!channels) return;
        setRadialWind(std::get<0>(*channels).radialWind);
    }
};

// 仅适配 Qt 元对象；类型与只读份额直达绘图数值入口。
class Cdl5SixCNR : public Wind2DItem
{
    Q_OBJECT
    QML_ELEMENT
public:
    explicit Cdl5SixCNR(QQuickItem *parent = nullptr) : Wind2DItem(parent) {}
    Q_INVOKABLE void setData(const Cdl5Channels &channels)
    {
        if (!channels) return;
        setCNR(std::get<0>(*channels).cnr);
    }
};

// 仅适配 Qt 元对象；类型与只读份额直达绘图数值入口。
class Cdl5ThirtySpectrum : public SurfaceItem
{
    Q_OBJECT
    QML_ELEMENT
public:
    explicit Cdl5ThirtySpectrum(QQuickItem *parent = nullptr) : SurfaceItem(parent) {}
    Q_INVOKABLE bool setData(const Cdl5Channels &channels, double low, double high, int source = 0)
    {
        if (!channels) return false;
        const auto &channel = std::get<1>(*channels);
        if (source == Cdl5::DenoisedDisplaySource)
            return setSpectrum<Cdl5ThirtyFrame>(channel.denoisedPart(0), {}, low, high);
        return setSpectrum(channel.displaySpectrum(source), low, high);
    }
};

// 仅适配 Qt 元对象；类型与只读份额直达绘图数值入口。
class Cdl5ThirtyRadialWind : public Wind2DItem
{
    Q_OBJECT
    QML_ELEMENT
public:
    explicit Cdl5ThirtyRadialWind(QQuickItem *parent = nullptr) : Wind2DItem(parent) {}
    Q_INVOKABLE void setData(const Cdl5Channels &channels)
    {
        if (!channels) return;
        setRadialWind(std::get<1>(*channels).radialWind);
    }
};

// 仅适配 Qt 元对象；类型与只读份额直达绘图数值入口。
class Cdl5ThirtyCNR : public Wind2DItem
{
    Q_OBJECT
    QML_ELEMENT
public:
    explicit Cdl5ThirtyCNR(QQuickItem *parent = nullptr) : Wind2DItem(parent) {}
    Q_INVOKABLE void setData(const Cdl5Channels &channels)
    {
        if (!channels) return;
        setCNR(std::get<1>(*channels).cnr);
    }
};

// 仅适配 Qt 元对象；类型与只读份额直达绘图数值入口。
class Cdl5FifteenSpectrum : public SurfaceItem
{
    Q_OBJECT
    QML_ELEMENT
public:
    explicit Cdl5FifteenSpectrum(QQuickItem *parent = nullptr) : SurfaceItem(parent) {}
    Q_INVOKABLE bool setData(const Cdl5Channels &channels, double low, double high, int source = 0)
    {
        if (!channels) return false;
        const auto &channel = std::get<2>(*channels);
        if (source == Cdl5::DenoisedDisplaySource) {
            const auto farPart = channel.denoisedPart(1);
            return !farPart.empty() && setSpectrum<Cdl5MixedFrame>(channel.denoisedPart(0),
                farPart.subspan(Cdl5::FirstFarGate * Cdl5::Columns), low, high);
        }
        return setSpectrum(channel.displaySpectrum(source), low, high);
    }
};

// 仅适配 Qt 元对象；类型与只读份额直达绘图数值入口。
class Cdl5FifteenRadialWind : public Wind2DItem
{
    Q_OBJECT
    QML_ELEMENT
public:
    explicit Cdl5FifteenRadialWind(QQuickItem *parent = nullptr) : Wind2DItem(parent) {}
    Q_INVOKABLE void setData(const Cdl5Channels &channels)
    {
        if (!channels) return;
        setRadialWind(std::get<2>(*channels).radialWind);
    }
};

// 仅适配 Qt 元对象；类型与只读份额直达绘图数值入口。
class Cdl5FifteenCNR : public Wind2DItem
{
    Q_OBJECT
    QML_ELEMENT
public:
    explicit Cdl5FifteenCNR(QQuickItem *parent = nullptr) : Wind2DItem(parent) {}
    Q_INVOKABLE void setData(const Cdl5Channels &channels)
    {
        if (!channels) return;
        setCNR(std::get<2>(*channels).cnr);
    }
};
