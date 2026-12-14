import { SpectrumPlot } from "./spectrum.js";
import { WindMesh } from "./wind-mesh.js";
import { RadialProfile } from "./radial-profile.js";
import { WindBarbPlot, profileFields } from "./wind-barbs.js";
import { rows, columns, spacings } from "./spectrum-frame.mjs";
import { localSave } from "./local-save.mjs";

const mirrorFields = document.querySelectorAll("[data-mirror]");
const source = document.querySelector("#source");
const spectrumRange = document.querySelector("#spectrum-range");
const rangeLow = spectrumRange.elements.namedItem("low");
const rangeHigh = spectrumRange.elements.namedItem("high");
const notice = document.querySelector("#notice");
const status = document.querySelector("#playback-status");

function showError(error) {
    notice.textContent = error.message;
    notice.hidden = false;
    console.error(error);
}

function connectPlotPages() {
    const nav = document.querySelector("#plot-pages");
    const pages = Array.from(nav.querySelectorAll("[aria-controls]"), (button) => ({
        button, panel: document.getElementById(button.getAttribute("aria-controls")),
    }));
    function select(panel) {
        for (const page of pages) {
            page.panel.hidden = page.panel !== panel;
            page.button.setAttribute("aria-pressed", String(!page.panel.hidden));
        }
    }
    for (const { button, panel } of pages) {
        button.addEventListener("click", () => select(panel));
    }
    select(pages[0].panel);
    nav.hidden = false;
}

function openSocket(path) {
    const scheme = location.protocol === "https:" ? "wss:" : "ws:";
    return new WebSocket(`${scheme}//${location.host}${path}`);
}

function storageControls(command) {
    const section = document.querySelector("#storage-controls");
    const saving = document.querySelector("#saving");
    const directory = document.querySelector("#save-directory");
    const capacity = document.querySelector("#capacity");
    const warning = document.querySelector("#storage-notice");
    const picker = document.querySelector("#directory-picker");
    const path = document.querySelector("#browse-path");
    const folders = document.querySelector("#folders");
    document.querySelector("#choose-directory").onclick = () => command("listDirectories");
    document.querySelector("#use-directory").onclick = () => {
        command("saveDirectory", path.textContent);
        picker.close();
    };
    document.querySelector("#cancel-directory").onclick = () => picker.close();
    document.querySelector("#save-start").onclick = () => command("startSaving");
    document.querySelector("#save-stop").onclick = () => command("stopSaving");
    document.querySelector("#refresh-storage").onclick = () => command("storageStatus");

    function folderButton(name, directory) {
        const button = document.createElement("button");
        button.type = "button";
        button.textContent = name;
        button.onclick = () => command("listDirectories", directory);
        folders.append(button);
    }
    return (message) => {
        if (message.type === "directories") {
            path.textContent = message.directory;
            folders.replaceChildren();
            if (message.parent) folderButton("↑ 上一级", message.parent);
            for (const item of message.directories) folderButton(item.name, item.path);
            if (!picker.open) picker.showModal();
            return;
        }
        if (message.type === "storageError") {
            picker.close();
            warning.textContent = message.message;
            warning.hidden = false;
            return;
        }
        section.hidden = !!message.unavailable;
        if (section.hidden) { picker.close(); return; }
        saving.textContent = message.saving ? "已开启" : "已关闭";
        saving.dataset.enabled = String(message.saving);
        directory.textContent = message.directory || "未选择";
        const gib = (bytes) => (bytes / 2 ** 30).toFixed(2);
        capacity.textContent = message.total > 0
            ? `可用 ${gib(message.available)} / ${gib(message.total)} GiB · 约 ${Math.floor(message.available / message.frameBytes)} 帧`
            : "可用空间未知";
        warning.textContent = message.failure || "";
        warning.hidden = !message.failure;
    };
}

function connectCaptureControls() {
    const controls = document.querySelector("#capture-controls");
    const output = document.querySelector("#capture-state");
    const start = document.querySelector("#capture-start");
    const stop = document.querySelector("#capture-stop");
    const labels = { idle: "空闲", starting: "启动中", capturing: "采集中", stopping: "停止中", fault: "采集异常" };
    let socket;

    function connect() {
        socket = openSocket("/control");
        socket.addEventListener("message", ({ data }) => {
            const message = JSON.parse(data);
            if (["storageState", "storageError", "directories"].includes(message.type)) {
                receiveStorage(message);
                return;
            }
            if (message.type === "error") {
                output.textContent = message.message;
                return;
            }
            if (message.type !== "state") return;
            const text = message.failure ? `${labels[message.phase]} · ${message.failure}` : labels[message.phase];
            if (output.textContent !== text) output.textContent = text;
        });
        socket.addEventListener("close", () => {
            receiveStorage({ unavailable: true });
            output.textContent = "控制连接断开，正在重连";
            setTimeout(connect, 1000);
        });
    }

    const command = (type, directory) => {
        if (socket?.readyState !== WebSocket.OPEN) {
            output.textContent = "控制连接已断开，命令未发送";
            return;
        }
        socket.send(JSON.stringify({ type, directory }));
    };
    const receiveStorage = storageControls(command);
    start.addEventListener("click", () => command("start"));
    stop.addEventListener("click", () => command("stop"));
    controls.hidden = false;
    output.hidden = false;
    connect();
}

function channelSlots() {
    const templates = ["spectrum", "wind", "radial", "wind-barbs"]
        .map((id) => document.getElementById(id));
    return spacings.map((spacing, slot) => {
        const plots = templates.map((template) => {
            if (slot === 0) return template;
            const clone = template.cloneNode(true);
            for (const node of [clone, ...clone.querySelectorAll("[id]")]) node.id += `-${slot}`;
            clone.hidden = true;
            template.parentElement.append(clone);
            return clone;
        });
        const mirrors = Object.fromEntries(Array.from(mirrorFields, (field) => [field.dataset.mirror, 480]));
        return { ranges: Array.from({ length: rows }, (_, index) => index * spacing),
            mirrors, firstGate: (key) => Math.ceil(mirrors[key] / spacing),
            plots, pendingWind: [], pendingProfiles: [] };
    });
}

function initializeStream() {
    const frequency = Array.from({ length: columns }, (_, index) => (15 + index) * 250 / 256);
    const historyCapacity = 300;
    const historyMs = 24 * 60 * 60 * 1000;
    const channels = channelSlots();
    const gateWidth = document.getElementById("gate-width");
    gateWidth.replaceChildren(...spacings.map((spacing, slot) => new Option(`${spacing} m`, slot)));
    document.querySelector("#capture-summary").textContent = "板端谱流 · 四路独立距离门";
    connectCaptureControls();
    const timeOptions = { hour: "2-digit", minute: "2-digit", second: "2-digit", hourCycle: "h23" };
    const wholeTime = new Intl.DateTimeFormat("zh-CN", timeOptions);
    const fractionalTime = new Intl.DateTimeFormat("zh-CN", { ...timeOptions, fractionalSecondDigits: 3 });
    let firstTimeMs;
    const formatTime = (seconds, decimals) => firstTimeMs === undefined ? ""
        : (decimals ? fractionalTime : wholeTime).format(Number(firstTimeMs) + seconds * 1000);

    const worker = new Worker("./worker.mjs", { type: "module" });
    const local = localSave();
    let activeSlot = 0;
    let powerRange = [0, 0];
    let socket;
    let retry;
    let streamStopped = false;
    let requestId = 0;
    const display = () => ({ source: Number(source.value), slot: activeSlot });
    const activeChannel = () => channels[activeSlot];

    // 每个图页与门宽独立设置。仅在提交时改变显示，既有帧和历史保留完整数据。
    for (const field of mirrorFields) {
        field.title = "隐藏斜距小于此值的门，首个可见门归零。输入 0 显示全部。";
        field.addEventListener("keydown", (event) => {
            if (event.key === "Enter") field.blur();
        });
        field.addEventListener("change", () => {
            const channel = activeChannel();
            const key = field.dataset.mirror;
            if (!field.reportValidity()) {
                field.value = channel.mirrors[key];
                return;
            }
            channel.mirrors[key] = field.valueAsNumber;
            channel[key]?.setFirstGate(channel.firstGate(key));
        });
    }

    function showStatus(channel) {
        status.textContent = channel.latest
            ? `${channel.mesh.count} 帧 × ${rows} 门 · 帧序 ${channel.latest.header.frameSeq}`
            : `0 帧 × ${rows} 门 · 等待谱流`;
    }

    function requestSpectrum() {
        if (activeChannel().latest)
            worker.postMessage({ kind: "display-spectrum", id: ++requestId, display: display() });
    }

    function selectChannel(slot) {
        for (const element of activeChannel().plots) element.hidden = true;
        activeSlot = slot;
        const channel = activeChannel();
        for (const field of mirrorFields) {
            field.max = channel.ranges.at(-2);
            field.value = channel.mirrors[field.dataset.mirror];
        }
        for (const element of channel.plots) element.hidden = false;
        if (!channel.mesh) {
            const [, wind, radial, barbs] = channel.plots;
            const { ranges } = channel;
            channel.mesh = new WindMesh(wind, ranges, historyCapacity, null, 1, formatTime);
            channel.radial = new RadialProfile(radial, ranges, { wind: [-90, 90], cnr: [-50, 50] });
            channel.barbs = new WindBarbPlot(barbs, ranges);
            for (const key of ["mesh", "radial", "barbs"])
                channel[key].setFirstGate(channel.firstGate(key));
            for (const [time, data] of channel.pendingProfiles) channel.barbs.append(time, data);
            channel.pendingProfiles.length = 0;
        }
        for (const [wind, time] of channel.pendingWind) channel.mesh.append(wind, time);
        channel.pendingWind.length = 0;
        if (channel.latest) channel.radial.setFrame(channel.latest);
        spectrumRange.querySelector("fieldset").disabled = !channel.spectrum;
        showStatus(channel);
        requestSpectrum();
    }

    gateWidth.addEventListener("change", () => selectChannel(Number(gateWidth.value)));
    source.addEventListener("change", requestSpectrum);
    spectrumRange.addEventListener("input", () => rangeHigh.setCustomValidity(""));
    spectrumRange.addEventListener("submit", (event) => {
        event.preventDefault();
        const range = [rangeLow.valueAsNumber, rangeHigh.valueAsNumber];
        if (activeChannel().spectrum?.setRange(...range)) {
            powerRange = range;
            for (const channel of channels) {
                if (channel !== activeChannel()) channel.spectrum?.setRange(...range);
            }
        } else {
            rangeHigh.setCustomValidity("请输入可用于显示且按升序排列的量程端点");
            rangeHigh.reportValidity();
        }
    });

    function report(error) {
        streamStopped = true;
        clearTimeout(retry);
        socket?.close();
        worker.terminate();
        showError(error);
    }

    function connectSpectrum() {
        socket = openSocket("/spectra");
        socket.binaryType = "arraybuffer";
        socket.addEventListener("message", ({ data: frame }) => {
            worker.postMessage({ kind: "spectrum", id: ++requestId, frame, display: display(),
                saveLocal: local.enabled }, [frame]);
        });
        socket.addEventListener("close", () => {
            if (!streamStopped) retry = setTimeout(connectSpectrum, 1000);
        });
    }

    function updateWind({ header, values }) {
        const radial = new Float64Array(values);
        if (radial.length !== spacings.length * rows * 2) throw new Error("径向风和 CNR 缓冲区尺寸不符");
        firstTimeMs ??= header.frameTimeMs;
        const time = Number(header.frameTimeMs - firstTimeMs) / 1000;
        for (const [slot, channel] of channels.entries()) {
            const start = slot * 2 * rows;
            const wind = radial.subarray(start, start + rows);
            channel.latest = { header, wind, cnr: radial.subarray(start + rows, start + 2 * rows) };
            if (slot === activeSlot) {
                channel.mesh.append(wind, time);
                channel.radial.setFrame(channel.latest);
            } else {
                channel.pendingWind.push([wind, time]);
                if (channel.pendingWind.length > historyCapacity) channel.pendingWind.shift();
            }
        }
        source.disabled = false;
        showStatus(activeChannel());
    }

    function updateSpectrum({ slot, source: shownSource, values }) {
        if (slot !== activeSlot || shownSource !== Number(source.value)) return;
        const z = new Float32Array(values);
        if (z.length !== rows * columns) throw new Error("功率谱尺寸不符");
        const channel = activeChannel();
        if (!channel.spectrum) {
            channel.spectrum = new SpectrumPlot(channel.plots[0], channel.ranges, frequency, [z]);
            channel.spectrum.setFirstGate(channel.firstGate("spectrum"));
            channel.spectrum.setRange(...powerRange);
            spectrumRange.querySelector("fieldset").disabled = false;
        } else {
            channel.spectrum.setSpectrum(z);
        }
    }

    function appendBarbs({ header, profile: values }) {
        const allLayers = new Float64Array(values);
        const size = rows * profileFields;
        if (allLayers.length !== spacings.length * size) throw new Error("风廓线缓冲区尺寸不符");
        const time = Number(header.frameTimeMs);
        for (const [slot, channel] of channels.entries()) {
            const layers = allLayers.subarray(slot * size, (slot + 1) * size);
            if (channel.barbs) {
                channel.barbs.append(time, layers);
            } else {
                const history = channel.pendingProfiles;
                history.push([time, layers]);
                while (history[0][0] < time - historyMs) history.shift();
            }
        }
    }

    worker.addEventListener("error", (event) => report(new Error(event.message || "谱流 Worker 启动失败")));
    worker.addEventListener("message", ({ data }) => {
        try {
            if (data.ready) {
                connectSpectrum();
                return;
            }
            if (data.error) throw new Error(data.error);
            if (data.files || data.saveError) local.accept(data);
            if (data.values) updateWind(data);
            if (data.profile) appendBarbs(data);
            if (data.spectrum) updateSpectrum(data.spectrum);
        } catch (error) {
            report(error);
        }
    });

    selectChannel(0);
    connectPlotPages();
    document.querySelector("#graphics-status").textContent = `WebGL 2 · ${activeChannel().mesh.adapter}`;
}

try {
    initializeStream();
} catch (error) {
    showError(error);
}
