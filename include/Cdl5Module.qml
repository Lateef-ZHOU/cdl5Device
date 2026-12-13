pragma ComponentBehavior: Bound
import QtQuick
import Lidar.UI
import Lidar.TaskUI
import Lidar.Charts
import QtQuick.Controls
import QtQuick.Layouts

// 末端页面独持具体型号后端，在这里连接业务、图窗与控制分区。
ModulePage {
    id: root
    readonly property string kind: "device"
    readonly property QtObject family: internals.device // 采集卡族基不是 QObject，交出设备对象本身
    property var acquisitionParameters
    property int accum: acquisitionParameters.accumDefault
    property url saveDir: acquisitionParameters.saveDirDefault
    property bool save: false
    property real mirrorDistance: adc0.spec.mirrorDistance
    property int spectrumSource: 0
    readonly property int profileHistorySeconds: 24 * 60 * 60
    sections: [connectionSection, acquisitionSection, plotSection].filter(item => item !== null)
    // 界面只选择本机网卡；其他连接参数固定在型号配置中。
    property int networkInterfaceIndex: internals.connectionParameters.networkInterfaceDefault
    function setMirrorDistance(distance) {
        if (distance === mirrorDistance)
            return true
        const groups = [adc0, adc1, adc2, adc3]
        const specifications = groups.map(group => internals.device.chartParameters(group.channel, distance))
        if (specifications.some(spec => !spec.rows))
            return false
        for (let i = 0; i < groups.length; ++i)
            groups[i].setDistanceRange(specifications[i])
        mirrorDistance = distance
        return true
    }
    component ChannelPlots: QtObject {
        id: adc
        required property int channel
        required property Cdl5Device backend
        required property SurfaceItem spectrumPlot
        required property Wind2DItem windPlot
        required property Wind2DItem cnrPlot
        required property WindBarbChart profilePlot
        readonly property var spectrumConfiguration: surface.plotConfiguration
        readonly property var windConfiguration: radial.windConfiguration
        readonly property var cnrConfiguration: radial.cnrConfiguration
        readonly property var profileConfiguration: ({heightBins: 1, capacity: root.profileHistorySeconds + 1,
            columnSeconds: 1, historySeconds: root.profileHistorySeconds,
            minHeight: adc.spec.rangeStart, maxHeight: adc.spec.rangeStop, rangeMask: adc.spec.rangeMask})
        required property var spec
        readonly property list<Page> pages: [
            Page {
                title: qsTr("%1·功率谱").arg(adc.spec.channelName)
                contentItem: SurfaceView {
                    id: surface
                    plot: adc.spectrumPlot
                    specification: adc.spec
                    spectrumSource: root.spectrumSource
                }
            },
            Page {
                title: qsTr("%1·径向风").arg(adc.spec.channelName)
                contentItem: Wind2DView {
                    id: radial
                    windPlot: adc.windPlot
                    cnrPlot: adc.cnrPlot
                    objectName: "radialADC" + adc.channel
                    specification: adc.spec
                }
            },
            Page {
                id: heatmapPage
                title: qsTr("%1·径向风热度图").arg(adc.spec.channelName)
                readonly property Cdl5RadialWindHeatmap plot: adc.backend.createRadialWindHeatmap(heatmapPage,
                    Object.assign({}, adc.spec, { capacity: 300, intervalSeconds: 1 }))
                contentItem: plot
            },
            Page {
                title: qsTr("%1·风廓线").arg(adc.spec.channelName)
                contentItem: adc.profilePlot
            }
        ]
        function setDistanceRange(specification) {
            surface.setDistanceRange(specification)
            windPlot.setDistanceRange(specification)
            cnrPlot.setDistanceRange(specification)
            heatmapPage.plot.setDistanceRange(specification)
            profilePlot.setDistanceRange(specification)
        }
        readonly property Connections updates: Connections {
            target: adc.backend
            function onChannelsReady(channels, begin, end) {
                surface.updateSpectrum(channels)
                radial.updateWS(channels)
                radial.updateCNR(channels)
                heatmapPage.plot.appendChannels(adc.channel, channels, begin, end)
            }

        }
    }
    readonly property ChannelPlots adc0: ChannelPlots {
        channel: 0
        spectrumPlot: Cdl5SixSpectrum { configuration: root.adc0.spectrumConfiguration }
        windPlot: Cdl5SixRadialWind { configuration: root.adc0.windConfiguration }
        cnrPlot: Cdl5SixCNR { configuration: root.adc0.cnrConfiguration }
        profilePlot: Cdl5SixWindBarb {
            id: barbs0
            objectName: "barbsADC0"
            configuration: root.adc0.profileConfiguration
            Connections {
                target: internals.device
                function onProfilesReady(profiles) { barbs0.appendProfiles(profiles) }
            }
        }
        backend: internals.device
        spec: backend.chartParameters(channel)
    }
    readonly property ChannelPlots adc1: ChannelPlots {
        channel: 1
        spectrumPlot: Cdl5FifteenSpectrum { configuration: root.adc1.spectrumConfiguration }
        windPlot: Cdl5FifteenRadialWind { configuration: root.adc1.windConfiguration }
        cnrPlot: Cdl5FifteenCNR { configuration: root.adc1.cnrConfiguration }
        profilePlot: Cdl5FifteenWindBarb {
            id: barbs1
            objectName: "barbsADC1"
            configuration: root.adc1.profileConfiguration
            Connections {
                target: internals.device
                function onProfilesReady(profiles) { barbs1.appendProfiles(profiles) }
            }
        }
        backend: internals.device
        spec: backend.chartParameters(channel)
    }
    readonly property ChannelPlots adc2: ChannelPlots {
        channel: 2
        spectrumPlot: Cdl5ThirtySpectrum { configuration: root.adc2.spectrumConfiguration }
        windPlot: Cdl5ThirtyRadialWind { configuration: root.adc2.windConfiguration }
        cnrPlot: Cdl5ThirtyCNR { configuration: root.adc2.cnrConfiguration }
        profilePlot: Cdl5ThirtyWindBarb {
            id: barbs2
            objectName: "barbsADC2"
            configuration: root.adc2.profileConfiguration
            Connections {
                target: internals.device
                function onProfilesReady(profiles) { barbs2.appendProfiles(profiles) }
            }
        }
        backend: internals.device
        spec: backend.chartParameters(channel)
    }
    readonly property ChannelPlots adc3: ChannelPlots {
        channel: 3
        spectrumPlot: Cdl5SixtySpectrum { configuration: root.adc3.spectrumConfiguration }
        windPlot: Cdl5SixtyRadialWind { configuration: root.adc3.windConfiguration }
        cnrPlot: Cdl5SixtyCNR { configuration: root.adc3.cnrConfiguration }
        profilePlot: Cdl5SixtyWindBarb {
            id: barbs3
            objectName: "barbsADC3"
            configuration: root.adc3.profileConfiguration
            Connections {
                target: internals.device
                function onProfilesReady(profiles) { barbs3.appendProfiles(profiles) }
            }
        }
        backend: internals.device
        spec: backend.chartParameters(channel)
    }
    mainPages: [...adc0.pages, ...adc1.pages, ...adc2.pages, ...adc3.pages]
    readonly property Section connectionSection: ConnectionSection {
        title: qsTr("设备连接")

        label: qsTr("网卡")
        ChoiceField {
            Layout.fillWidth: true
            model: internals.connectionParameters.networkInterfaceOptions
            tips: internals.connectionParameters.networkInterfaceTips
            value: root.networkInterfaceIndex
            onCommitted: i => root.networkInterfaceIndex = i
        }

        firstAction: Action {
            text: qsTr("连接")
            onTriggered: {
                if (internals.device.open(root.networkInterfaceIndex))
                    root.logMessage(qsTr("连接请求已提交"));
            }
        }
        secondAction: Action {
            text: qsTr("断开")
            onTriggered: internals.device.close()
        }
    }
    acquisitionParameters: internals.device.acquisitionParameters
    readonly property Section acquisitionSection: DAQControl {
        device: internals.device
        acquisition: root
    }
    readonly property Section plotSection: Section {
        title: qsTr("绘图")
        FieldRow {
            label: qsTr("镜面斜距 (m)")
            RealField {
                objectName: "cdl5MirrorDistance"
                Layout.fillWidth: true
                minimum: 0
                maximum: root.adc0.spec.mirrorLimit
                value: root.mirrorDistance
                onCommitted: distance => root.setMirrorDistance(distance)
            }
        }
        FieldRow {
            label: qsTr("功率谱显示源")
            ChoiceField {
                objectName: "cdl5SpectrumSource"
                Layout.fillWidth: true
                model: [qsTr("原始（扣本底前）"), qsTr("去本底（未平滑）"), qsTr("均值平滑"),
                    qsTr("均值 + Hann 平滑"), qsTr("均值 + 高斯平滑")]
                value: root.spectrumSource
                onCommitted: source => root.spectrumSource = source
            }
        }
    }
    objectName: "Cdl5Module"
    readonly property string name: String(internals.device.displayName)
    readonly property string subtitle: String(internals.device.subtitle)
    // 借用公共只读资源接口（即设备对象本身），不另存状态。
    readonly property var deviceState: internals.device

    QtObject {
        id: internals
        readonly property var connectionParameters: device.connectionParameters
        readonly property Cdl5Device device: root.Cdl5Device
    }
    Connections {
        target: internals.device
        function onLogMessage(text): void {
            root.logMessage(text);
        }
    }
}
