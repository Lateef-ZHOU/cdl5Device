#pragma once
#include <filesystem>
#include <vector>
#include <string>
#include <format>
#include "DAQChartSpecification.h"
#include "WindBarbItem.h"
#include "SurfaceItem.h"
#include "Wind2DItem.h"
#include <limits>
#include <optional>
#include <array>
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

// Qt 只登记具体结果元组；各项仍指向算法生成的原帧。
using Cdl5Profiles = std::tuple<AcqSaver::ProfileChannel<Cdl5SixRange>,
    AcqSaver::ProfileChannel<Cdl5ThirtyRange>,
    AcqSaver::ProfileChannel<Cdl5MixedRange>>;
using Cdl5Channels = std::shared_ptr<const Cdl5Collector::Frame>;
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
    [[nodiscard]] std::optional<DAQParameters> paramsFor(int accumSec, std::optional<WorldModel> pose,
        std::optional<std::filesystem::path> saveRoot, std::string sessionDir, bool sync) const override
    {
        if (accumSec < 1 || accumSec > Cdl5::MaxAccumSeconds)
        {
            Q_EMIT logMessage(std::format("累积时间 {} 秒超出本型号范围（{}~{} 秒），未启动", accumSec, 1, Cdl5::MaxAccumSeconds));
            return std::nullopt;
        }
        return DAQParameters(*this, accumSec, std::move(pose), std::move(saveRoot), std::move(sessionDir), sync);
    }
    // 停采命令（累积 0 秒）与当前 run 无关：断开或停止时由 Device 无条件发出。
    std::vector<std::vector<unsigned char>> stopCommands() const override
    {
        const auto command = Cdl5::command(0);
        return {{command.cbegin(), command.cend()}};
    }
    Q_INVOKABLE QVariantMap chartParameters(int channel = 0) const
    {
        const auto specification = []<class Range, class Frequency>(QString name, int rangeMask) {
            auto result = DAQChartSpecification::make<Range, Frequency>(-90, 90, std::numeric_limits<float>::max(), rangeMask);
            result.insert("channels", static_cast<int>(std::tuple_size_v<Cdl5Collector::Frame>));
            result.insert("channelName", name);
            result.insert("cnrMin", -50);
            result.insert("cnrMax", 50);
            return result;
        };
        switch (channel)
        {
        case 0: return specification.template operator()<Cdl5SixRange, Cdl5Frequency>(QStringLiteral("6m"), Cdl5MirrorMask<Cdl5::GateSpacingM[0]>);
        case 1: return specification.template operator()<Cdl5ThirtyRange, Cdl5Frequency>(QStringLiteral("30m"), Cdl5MirrorMask<Cdl5::GateSpacingM[2]>);
        case 2: return specification.template operator()<Cdl5MixedRange, Cdl5Frequency>(QStringLiteral("15m"), Cdl5MirrorMask<Cdl5::GateSpacingM[1]>);
        default: return {};
        }
    }
Q_SIGNALS:
    void lockChanged(HandleCore::ResourcePhase phase) override;
    void channelsReady(const Cdl5Channels &channels);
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
                        this->objectName().toStdString() + "_" + AcqSaver::sessionDir(std::chrono::system_clock::now()));
    }
    void cancelTest() noexcept { Base::cancelTest(); }
private:
    void onConsume(const std::shared_ptr<const Cdl5Collector> &frame) override
    {
        Q_EMIT this->channelsReady(std::make_shared<const Cdl5Collector::Frame>(frame->channels()));
        const auto card = this->objectName().toStdString();
        std::apply([&](const auto &...ch) {
            AcqSaver::saveWind(frame->frameTime(), card, frame->parameters, ch...);
        }, frame->channels());
        beams_.push_back(frame);
        if (!frame->parameters.sync || !beams_.full()) return;
        const auto invert = [&](auto index) {
            using Channel = std::tuple_element_t<decltype(index)::value, Cdl5Collector::Frame>;
            using Range = typename Channel::RangeType;
            std::array<WindProfile::Input<Range>, WindProfile::kBeams> inputs;
            for (std::size_t beam = 0; beam < inputs.size(); ++beam)
                inputs[beam] = {beams_[beam]->parameters.pose,
                    std::get<decltype(index)::value>(beams_[beam]->channels()).radialWind};
            return AcqSaver::ProfileChannel<Range>{std::get<decltype(index)::value>(frame->channels()).name,
                WindProfile::Calc<Range>(inputs, frame->frameTime())};
        };
        Cdl5Profiles profiles{invert(std::integral_constant<std::size_t, 0>{}),
                              invert(std::integral_constant<std::size_t, 1>{}),
                              invert(std::integral_constant<std::size_t, 2>{})};
        Q_EMIT this->profilesReady(profiles);
        std::apply([&](const auto &...ch) {
            AcqSaver::saveProfile(frame->frameTime(), card, frame->parameters, ch...);
        }, profiles);
    }

    boost::circular_buffer<std::shared_ptr<const Cdl5Collector>> beams_{WindProfile::kBeams};

    void PreDestruction() noexcept final
    {
        static_assert(FinalDevice<Cdl5Device, decltype(&Cdl5Device::PreDestruction)>);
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
    Q_INVOKABLE bool setData(const Cdl5Channels &channels, double low, double high)
    {
        if (!channels) return false;
        return setSpectrum(std::get<0>(*channels).denoised, low, high);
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
    Q_INVOKABLE bool setData(const Cdl5Channels &channels, double low, double high)
    {
        if (!channels) return false;
        return setSpectrum(std::get<1>(*channels).denoised, low, high);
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
    Q_INVOKABLE bool setData(const Cdl5Channels &channels, double low, double high)
    {
        if (!channels) return false;
        return setSpectrum(std::get<2>(*channels).denoised, low, high);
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
