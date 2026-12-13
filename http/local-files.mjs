import { rows, spacings, originalDoubles, spectrumName } from "./spectrum-frame.mjs";

const freqStep = 250 / 256;
const startFreq = 15 * freqStep;
const windPerMHz = 0.775;
const name = (spacing) => "ADC0_" + spacing + "m";

function windChannels(buffer) {
    const values = new Float64Array(buffer);
    return spacings.map((spacing, slot) => {
        const base = 2 * slot * rows;
        return {
            name: name(spacing), startRange: 0, rangeStep: spacing,
            startFreq, freqStep, startWind: (startFreq - 80) * windPerMHz, windStep: freqStep * windPerMHz,
            radialWind: Array.from(values.subarray(base, base + rows)),
            cnr: Array.from(values.subarray(base + rows, base + 2 * rows)),
        };
    });
}

function profileChannels(buffer) {
    const values = new Float64Array(buffer);
    return spacings.map((spacing, slot) => {
        const base = 4 * slot * rows;
        const startHeight = values[base];
        const horizontalDirectionDeg = [], horizontalSpeed = [], verticalSpeed = [];
        for (let gate = 0; gate < rows; ++gate) {
            const i = base + gate * 4;
            const east = values[i + 1], north = values[i + 2];
            const from = Math.atan2(-east, -north) * 180 / Math.PI;
            horizontalDirectionDeg.push((from + 360) % 360);
            horizontalSpeed.push(Math.hypot(east, north));
            verticalSpeed.push(values[i + 3]);
        }
        return { name: name(spacing), startHeight, heightStep: values[base + 4] - startHeight,
            horizontalDirectionDeg, horizontalSpeed, verticalSpeed };
    });
}

// 在 Worker 转移结果缓冲区前取同一帧的数据，切换门宽或谱源不触发保存。
export function localFiles({ header, payload }, radial, profile) {
    const key = spectrumName(header);
    const date = new Date(Number(header.frameTimeMs));
    const frame = {
        session: header.sessionId, frameSeq: String(header.frameSeq), frameTimeMs: Number(header.frameTimeMs),
        frameTime: new Date(date.getTime() - date.getTimezoneOffset() * 60000).toISOString().replace("T", " ").slice(0, -1),
        azimuthDeg: header.pose?.azimuthDeg ?? null, elevationDeg: header.pose?.elevationDeg ?? null,
        sync: header.sync, accumSec: header.accumSec, card: "Cdl510K",
    };
    const json = (channels) => new Blob([JSON.stringify({ frame, channels })], { type: "application/json" });
    return {
        key, bin: new Blob([originalDoubles(payload)], { type: "application/octet-stream" }),
        wind: json(windChannels(radial)), profile: profile ? json(profileChannels(profile)) : null,
    };
}
