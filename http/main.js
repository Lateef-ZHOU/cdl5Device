import { SpectrumPlot } from "./spectrum.js";
import { WindMesh } from "./wind-mesh.js";
import { RadialProfile } from "./radial-profile.js";
import { WindBarbPlot, profileFields } from "./wind-barbs.js";
import { rows, columns, spacings } from "./spectrum-frame.mjs";

const reset = document.querySelector("#reset");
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
    const drawing = document.querySelector("#drawing-controls");
    const spectrumOptions = document.querySelector("#spectrum-options");
    const barbOptions = document.querySelector("#barb-options");
    function select(panel) {
        for (const page of pages) {
            page.panel.hidden = page.panel !== panel;
            page.button.setAttribute("aria-pressed", String(!page.panel.hidden));
        }
        const spectrum = panel.id === "overview-page";
        const barbs = panel.id === "barb-page";
        spectrumOptions.hidden = !spectrum;
        reset.hidden = !spectrum && panel.id !== "wind-page";
        barbOptions.hidden = !barbs;
        drawing.hidden = reset.hidden && !barbs;
    }
    for (const { button, panel } of pages) {
        button.addEventListener("click", () => select(panel));
    }
    select(pages[0].panel);
    nav.hidden = false;
}

function connectPlotControls(spectrum, mesh, selectSpectrum, report) {
    reset.addEventListener("click", () => {
        mesh.reset();
        spectrum.reset();
    });
    source.addEventListener("change", () => selectSpectrum().catch(report));
    spectrumRange.addEventListener("input", () => rangeHigh.setCustomValidity(""));
    spectrumRange.addEventListener("submit", (event) => {
        event.preventDefault();
        if (spectrum.setRange(rangeLow.valueAsNumber, rangeHigh.valueAsNumber)) return;
        rangeHigh.setCustomValidity("请输入可用于显示且按升序排列的量程端点");
        rangeHigh.reportValidity();
    });
    for (const control of [reset, source, spectrumRange.querySelector("fieldset")])
        control.disabled = false;
}

function openSocket(path) {
    const scheme = location.protocol === "https:" ? "wss:" : "ws:";
    return new WebSocket(`${scheme}//${location.host}${path}`);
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
            if (message.type === "error") {
                output.textContent = message.message;
                return;
            }
            if (message.type !== "state") return;
            const text = message.failure ? `${labels[message.phase]} · ${message.failure}` : labels[message.phase];
            if (output.textContent !== text) output.textContent = text;
            start.disabled = message.phase !== "idle" && message.phase !== "fault";
            stop.disabled = message.phase !== "starting" && message.phase !== "capturing";
        });
        socket.addEventListener("close", () => {
            output.textContent = "控制连接断开，正在重连";
            start.disabled = stop.disabled = true;
            setTimeout(connect, 1000);
        });
    }

    const command = (type) => {
        if (socket?.readyState === WebSocket.OPEN) socket.send(JSON.stringify({ type }));
    };
    start.addEventListener("click", () => command("start"));
    stop.addEventListener("click", () => command("stop"));
    controls.hidden = false;
    output.hidden = false;
    connect();
}

function initializeStream() {
    const frequency = Array.from({ length: columns }, (_, index) => (15 + index) * 250 / 256);
    const historyCapacity = 300;
    const sections = [{ slot: 1, first: 0, count: rows }, { slot: 3, first: 60, count: rows - 60 }];
    const ranges = sections.flatMap(({ slot, first, count }) =>
        Array.from({ length: count }, (_, i) => (first + i) * spacings[slot]));

    document.querySelector("#capture-summary").textContent = "板端谱流 · 15/60 m 混合";
    connectCaptureControls();
    const timeOptions = { hour: "2-digit", minute: "2-digit", second: "2-digit", hourCycle: "h23" };
    const wholeTime = new Intl.DateTimeFormat("zh-CN", timeOptions);
    const fractionalTime = new Intl.DateTimeFormat("zh-CN", { ...timeOptions, fractionalSecondDigits: 3 });
    let firstTimeMs;
    const mesh = new WindMesh(document.querySelector("#wind"), ranges, historyCapacity, null, 1,
        (seconds, decimals) => firstTimeMs === undefined ? ""
            : (decimals ? fractionalTime : wholeTime).format(Number(firstTimeMs) + seconds * 1000));
    const radialPage = document.querySelector("#radial-page");
    const profile = new RadialProfile(radialPage, ranges, { wind: [-90, 90], cnr: [-50, 50] });
    const barbs = new WindBarbPlot(document.querySelector("#wind-barbs"),
        document.querySelector("#barb-status"), document.querySelector("#reset-barbs"),
        [ranges[0], ranges.at(-1)]);
    connectPlotPages();
    document.querySelector("#graphics-status").textContent = `WebGL 2 · ${mesh.adapter}`;
    status.textContent = `0 帧 × ${ranges.length} 门 · 等待谱流`;

    const worker = new Worker("./worker.mjs", { type: "module" });
    let socket;
    let retry;
    let streamStopped = false;
    let spectrum;
    let requestId = 0;
    const display = () => ({ source: Number(source.value), sections });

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
            worker.postMessage({ kind: "spectrum", id: ++requestId, frame, display: display() }, [frame]);
        });
        socket.addEventListener("close", () => {
            if (!streamStopped) retry = setTimeout(connectSpectrum, 1000);
        });
    }

    function updateWind({ header, values }) {
        const radial = new Float64Array(values);
        if (radial.length !== spacings.length * rows * 2) throw new Error("径向风和 CNR 缓冲区尺寸不符");
        const wind = new Float64Array(ranges.length);
        const cnr = new Float64Array(ranges.length);
        let offset = 0;
        for (const { slot, first, count } of sections) {
            const start = slot * 2 * rows + first;
            wind.set(radial.subarray(start, start + count), offset);
            cnr.set(radial.subarray(start + rows, start + rows + count), offset);
            offset += count;
        }
        firstTimeMs ??= header.frameTimeMs;
        mesh.append(wind, Number(header.frameTimeMs - firstTimeMs) / 1000);
        profile.setFrame({ header, wind, cnr });
        status.textContent = `${mesh.count} 帧 × ${ranges.length} 门 · 帧序 ${header.frameSeq}`;
    }

    function updateSpectrum(result) {
        if (result.source !== Number(source.value)) return;
        const z = new Float32Array(ranges.length * columns);
        if (result.parts.length !== sections.length) throw new Error("功率谱分段数不符");
        let offset = 0;
        for (const [i, part] of result.parts.entries()) {
            const section = new Float32Array(part);
            if (section.length !== sections[i].count * columns) throw new Error("功率谱门段尺寸不符");
            z.set(section, offset);
            offset += section.length;
        }
        if (!spectrum) {
            spectrum = new SpectrumPlot(document.querySelector("#spectrum"), ranges, frequency, [z]);
            connectPlotControls(spectrum, mesh, async () => {
                worker.postMessage({ kind: "display-spectrum", id: ++requestId, display: display() });
            }, report);
        }
        spectrum.setSpectrum(z);
    }

    function appendBarbs({ header, profile: values }) {
        const allLayers = new Float64Array(values);
        if (allLayers.length !== spacings.length * rows * profileFields) throw new Error("风廓线缓冲区尺寸不符");
        const layers = new Float64Array(ranges.length * profileFields);
        let offset = 0;
        for (const { slot, first, count } of sections) {
            const start = (slot * rows + first) * profileFields;
            const size = count * profileFields;
            layers.set(allLayers.subarray(start, start + size), offset);
            offset += size;
        }
        barbs.append(Number(header.frameTimeMs), layers);
    }

    worker.addEventListener("error", (event) => report(new Error(event.message || "谱流 Worker 启动失败")));
    worker.addEventListener("message", ({ data }) => {
        try {
            if (data.ready) {
                connectSpectrum();
                return;
            }
            if (data.error) throw new Error(data.error);
            if (data.values) updateWind(data);
            if (data.profile) appendBarbs(data);
            if (data.spectrum) updateSpectrum(data.spectrum);
        } catch (error) {
            report(error);
        }
    });
}

try {
    initializeStream();
} catch (error) {
    showError(error);
}
