#include <optional>
#include <QGuiApplication>
#include <QQmlEngine>
#include <QQmlComponent>
#include <QQmlListReference>
#include <QtQml/QQmlExtensionPlugin>
#include <QDebug>
#include <memory>
#include <QPointer>
#include <QTimer>
#include <QStringList>
#include <Device.h>
#include <SurfaceItem.h>

Q_IMPORT_QML_PLUGIN(LidarUIPlugin)
Q_IMPORT_QML_PLUGIN(LidarChartsPlugin)
Q_IMPORT_QML_PLUGIN(LidarTaskUIPlugin)
Q_IMPORT_QML_PLUGIN(LidarCdl5Plugin)
template<class Channels, std::size_t... I>
Channels sampleChannels(std::index_sequence<I...>)
{
    const auto channel = []<class C>() {
        using S = std::remove_const_t<typename decltype(C::spectrum)::element_type>;
        auto spectrum = std::make_unique<S>();
        std::fill(spectrum->begin(), spectrum->end(), 1.0);
        std::shared_ptr<const S> shared = std::move(spectrum);
        auto radial = RadialWindCalculation::Calc(*shared);
        return C{{"probe", shared, std::move(radial.ws), std::move(radial.cnr)}, shared};
    };
    return std::make_shared<typename Channels::element_type>(channel.template operator()<std::tuple_element_t<I, typename Channels::element_type>>()...);
}
int main(int argc, char **argv)
{
    QGuiApplication app(argc, argv);
    using DeviceT = Cdl5Device;
    static_assert(std::derived_from<DeviceT, DAQFamily> && !std::is_abstract_v<DeviceT>);
    QQmlEngine engine;
    bool warned = false;
    QObject::connect(&engine, &QQmlEngine::warnings, &engine, [&](const auto &) { warned = true; });
    {
        QQmlComponent component(&engine);
        component.setData("import Lidar.Cdl5\nCdl5Module {}", QUrl());
        std::unique_ptr<QObject> page(component.create());
        if (!page) { qCritical() << component.errors(); return 1; }
        const QQmlListReference charts(page.get(), "mainPages");
        const QQmlListReference sections(page.get(), "sections");
        if (charts.count() != 12 || sections.count() < 1) return 2;
        if (page->property("name").toString().isEmpty()) return 3;
        QObject *backend = nullptr;
        int backends = 0;
        for (auto *child : page->children()) {
            if (qobject_cast<DeviceT *>(child) != nullptr) {
                backend = child;
                ++backends;
            }
        }
        if (backends != 1 || backend->parent() != page.get()) return 5;
        // 设备与采集卡族是同一个对象：family 即后端本身，可交叉转换到纯 C++ 族基。
        auto *card = dynamic_cast<DAQFamily *>(backend);
        if (!card || page->property("family").value<QObject *>() != backend) return 7;
        auto *cdl5 = qobject_cast<DeviceT *>(backend);
        std::array<Cdl5RadialWindHeatmap *, 3> heatmaps{};
        for (int channel = 0; channel < 3; ++channel) {
            {
                constexpr std::array steps{6, 15, 30};
                const bool mixed = channel == 1;
                constexpr std::array masks{80, 32, 16}; // 镜面 480 m：6/15/30 m 各遮蔽的门数
                const int rows = (mixed ? 420 : 240) - masks[channel];
                const int lastRange = mixed ? 13860 : (rows - 1) * steps[channel];
                const auto name = QStringLiteral("%1m").arg(steps[channel]);
                const int firstPage = channel * 4;
                const auto surface = charts.at(firstPage)->property("contentItem").value<QObject *>();
                const auto radial = charts.at(firstPage + 1)->property("contentItem").value<QObject *>();
                auto *heatmap = qobject_cast<Cdl5RadialWindHeatmap *>(
                    charts.at(firstPage + 2)->property("contentItem").value<QObject *>());
                const auto barbs = charts.at(firstPage + 3)->property("contentItem").value<QObject *>();
                if (!surface || !radial || !heatmap || !barbs) return 12;
                heatmap->setSize({800, 500});
                heatmaps[channel] = heatmap;
                const auto positions = radial->property("specification").toMap();
                const auto heights = barbs->property("configuration").toMap();
                if (positions["rows"].toInt() != rows || positions["rangeStop"].toInt() != lastRange
                    || !heights.contains("minHeight") || heights.value("minHeight").toDouble() != 0.0
                    || heights.value("maxHeight").toInt() != lastRange)
                    return 13;
                constexpr std::array gateEnds{960, 13920, 6720};
                const auto heatmapSpec = heatmap->configuration();
                if (heatmapSpec.value("rows").toInt() != rows || heatmapSpec.value("rangeMask").toInt() != masks[channel]
                    || !heatmapSpec.contains("rangeStart") || heatmapSpec.value("rangeStart").toDouble() != 0.0
                    || heatmapSpec.value("lastGateEnd").toInt() != gateEnds[channel])
                    return 16;
                if (mixed) {
                    const auto edges = positions["rangeEdges"].value<StaticRangeEdges>().values;
                    if (edges.size() != static_cast<std::size_t>(rows) || edges.front() != 0.0 || edges.back() != lastRange)
                        return 13;
                    if (heatmapSpec.value("rangeEdges").value<StaticRangeEdges>().values != edges)
                        return 16;
                } else if (positions["rangeStart"].toDouble() != 0 || positions["gateSpacing"].toDouble() != steps[channel])
                    return 13;
                const auto *surfaceItem = qobject_cast<SurfaceItem *>(surface->property("plot").value<QObject *>());
                if (!surfaceItem) return 14;
                // 功率谱按物理斜距标注，混合网格的顶点位置按实际门间距分布。
                const auto grid = surfaceItem->configuration();
                const SurfaceGrid axesGrid(grid["rows"].toInt(), grid["columns"].toInt(), grid["rowStart"].toDouble(),
                    grid["rowStep"].toDouble(), grid["columnStart"].toDouble(), grid["columnStep"].toDouble(),
                    grid["rowEdges"].value<StaticRangeEdges>().values);
                const SurfaceAxes::Projection projection(SurfaceCamera{}, QSizeF(800, 600));
                const auto axes = SurfaceAxes::makeScene(projection, axesGrid, 0, 1, app.font());
                if (axes.scales[1].title != QStringLiteral("斜距 (m)") || axes.scales[1].low != 0
                    || axes.scales[1].high != lastRange
                    || axes.scales[0].title != QStringLiteral("频率 (MHz)")
                    || axes.scales[0].low != 15 * Cdl5::BinMHz || axes.scales[0].high != 254 * Cdl5::BinMHz)
                    return 14;
                const int shift = masks[1]; // 混合通道遮蔽后，图上第 0 门对应模型第 shift 门
                if (mixed && (axesGrid.rowPosition(239 - shift) != 3105 || axesGrid.rowPosition(240 - shift) != 3120
                    || std::abs(axesGrid.rowFraction(240 - shift) - (3600.0 - 480) / (14340.0 - 480)) > 1e-12
                    || std::abs((axesGrid.rowFraction(241 - shift) - axesGrid.rowFraction(240 - shift))
                              - 4 * (axesGrid.rowFraction(240 - shift) - axesGrid.rowFraction(239 - shift))) > 1e-12))
                    return 14;
                const QStringList plotNames{QStringLiteral("功率谱"), QStringLiteral("径向风"),
                    QStringLiteral("径向风热度图"), QStringLiteral("风廓线")};
                for (int plot = 0; plot < plotNames.size(); ++plot)
                    if (charts.at(firstPage + plot)->property("title").toString() != name + u'·' + plotNames[plot])
                        return 15;
            }
            if (!page->findChild<QObject *>(QString("radialADC%1").arg(channel))
                || !page->findChild<QObject *>(QString("barbsADC%1").arg(channel))) return 10;
        }
        // 一次发布经真实 QML 接线更新三张热图，包括隐藏的图页。
        const auto channels = sampleChannels<Cdl5Channels>(std::make_index_sequence<std::tuple_size_v<Cdl5DisplayFrame>>{});
        const auto begin = RxTime{} + std::chrono::seconds(120);
        const auto end = begin + std::chrono::seconds(2);
        Q_EMIT cdl5->channelsReady(channels, begin, end);
        for (const auto *heatmap : heatmaps)
            if (heatmap->xAxis().lo != 120.0 || heatmap->xAxis().hi != 122.0)
                return 17;
        Cdl5Profiles profiles;
        std::apply([&](auto &...p) {
            ((p.profile = std::make_shared<typename decltype(p.profile)::element_type>(end, 30.0)), ...);
        }, profiles);
        Q_EMIT cdl5->profilesReady(profiles);
        const auto spec = cdl5->chartParameters();
        if (spec["rows"].toInt() != Cdl5::Rows - 80 || spec["columns"].toInt() != Cdl5::Columns
            || spec["channels"].toInt() != 3 || !cdl5->chartParameters(3).isEmpty()
            || cdl5->acquisitionParameters()["accumMax"].toInt() != Cdl5::MaxAccumSeconds) return 11;
        // 型号范围由 paramsFor 判定：越界造不出参数，也就到不了 begin。
        const auto prototype = card->paramsFor(1);
        if (card->paramsFor(Cdl5::MaxAccumSeconds + 1) || !prototype) return 12;
        if (card->begin(prototype, [](auto) {}, {})) return 9; // Offline admission must reject, without starting hardware.
        card->stop({});
        const QPointer<QObject> lifetime(backend);
        QTimer::singleShot(2500, &app, &QCoreApplication::quit);
        app.exec();
        page.reset();
        if (lifetime) return 6;
    }
    return warned ? 4 : 0;
}
