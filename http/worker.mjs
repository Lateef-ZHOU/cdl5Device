import createModule from "./build/cdl5.mjs";
import { channels, columns, decodeSpectrum, points, rows, v5Bytes } from "./spectrum-frame.mjs";

const wasm = await createModule();
const stageValues = 5 * points + 10 * rows;
const beamCount = 4;
const beamStride = 2 + channels * rows;
const now = () => performance.timeOrigin + performance.now();
const beams = [];
let previousHeader;
let latestSpectrum;

function output(pointer, length) {
    const first = pointer / Float64Array.BYTES_PER_ELEMENT;
    return wasm.HEAPF64.slice(first, first + length).buffer;
}

function displaySpectrum({ source, sections }) {
    if (!latestSpectrum || (source !== 0 && source !== 1))
        throw new Error("No spectrum for the requested display source");
    const parts = sections.map(({ slot, first, count }) => {
        if (!Number.isInteger(slot) || slot < 0 || slot >= channels
            || !Number.isInteger(first) || first < 0
            || !Number.isInteger(count) || count < 1 || count > rows - first)
            throw new Error("Invalid display spectrum section");
        const start = first * columns;
        const end = start + count * columns;
        if (source === 0) {
            const base = slot * points;
            return latestSpectrum.raw.slice(base + start, base + end).buffer;
        }
        const base = wasm._display_denoised(slot) / Float64Array.BYTES_PER_ELEMENT;
        return Float32Array.from(wasm.HEAPF64.subarray(base + start, base + end)).buffer;
    });
    return { source, parts };
}

function currentBeam(pose) {
    const radial = wasm._radial_output() / Float64Array.BYTES_PER_ELEMENT;
    const speeds = new Float64Array(channels * rows);
    for (let slot = 0; slot < channels; ++slot) {
        const start = radial + slot * 2 * rows;
        speeds.set(wasm.HEAPF64.subarray(start, start + rows), slot * rows);
    }
    return { pose, speeds };
}

function updateProfile(header) {
    if (!previousHeader || header.sessionId !== previousHeader.sessionId
        || header.frameSeq !== previousHeader.frameSeq + 1n)
        beams.length = 0;
    previousHeader = header;
    if (beams.length === beamCount) beams.shift();
    beams.push(header.pose ? currentBeam(header.pose) : null);
    if (!header.sync || beams.length !== beamCount || beams.some((beam) => beam === null)) return null;

    const input = wasm._profile_input() / Float64Array.BYTES_PER_ELEMENT;
    for (let i = 0; i < beams.length; ++i) {
        const offset = input + i * beamStride;
        const { pose, speeds } = beams[i];
        wasm.HEAPF64[offset] = pose.azimuthDeg;
        wasm.HEAPF64[offset + 1] = pose.elevationDeg;
        wasm.HEAPF64.set(speeds, offset + 2);
    }
    return wasm._process_profile() === 0 ? output(wasm._profile_output(), channels * rows * 4) : null;
}

self.onmessage = ({ data }) => {
    const clock = Number.isFinite(data.sent) ? now : null;
    const received = clock?.();
    try {
        if (data.kind === "display-spectrum") {
            const spectrum = displaySpectrum(data.display);
            self.postMessage({ id: data.id, header: latestSpectrum.header, spectrum }, spectrum.parts);
            return;
        }
        if (data.kind === "profile") {
            if (wasm._compute_profile() !== 0) throw new Error("WASM four-beam solver failed");
            const values = output(wasm._profile_output(), channels * rows * 4);
            self.postMessage({ id: data.id, values }, [values]);
            return;
        }

        const stream = data.kind === "spectrum" ? decodeSpectrum(data.frame) : null;
        const frame = stream ? stream.payload : new Uint8Array(data.frame);
        if (!stream && frame.byteLength !== v5Bytes) throw new Error("Expected one complete CDL5 V5 frame");
        wasm.HEAPU8.set(frame, wasm._frame_input());
        const loaded = clock?.();
        const process = stream ? wasm._process_spectra : wasm._process_frame;
        const keepDisplay = Boolean(stream && data.display);
        const code = process(frame.byteLength, data.capture ? 1 : 0, keepDisplay ? 1 : 0);
        if (code !== 0) throw new Error(`CDL5 WASM processing returned ${code}`);
        const processed = clock?.();
        const values = data.capture
            ? output(wasm._frame_snapshot(), channels * stageValues)
            : output(wasm._radial_output(), channels * rows * 2);
        const profile = stream ? updateProfile(stream.header) : null;
        let spectrum;
        if (keepDisplay) {
            latestSpectrum = {
                header: stream.header,
                raw: new Float32Array(frame.buffer, frame.byteOffset, channels * points),
            };
            spectrum = displaySpectrum(data.display);
        }
        const finished = clock?.();
        const transfers = [values];
        if (profile) transfers.push(profile);
        if (spectrum) transfers.push(...spectrum.parts);
        self.postMessage({
            id: data.id,
            values,
            ...(clock ? {
                queueMs: received - data.sent,
                ingressMs: loaded - received,
                computeMs: processed - loaded,
                resultCopyMs: finished - processed,
                workerMs: finished - received,
            } : {}),
            ...(stream ? { header: stream.header, profile } : {}),
            ...(spectrum ? { spectrum } : {}),
        }, transfers);
    } catch (error) {
        self.postMessage({ id: data.id, error: error.message });
    }
};
self.postMessage({ ready: true });
