export const rows = 240;
export const columns = 240;
export const spacings = Object.freeze([6, 15, 30, 60]);
export const channels = spacings.length;
export const points = rows * columns;
export const v5RecordBytes = 32;
export const v5Bytes = (points + 1) * v5RecordBytes;
export const headerBytes = 64;
export const payloadBytes = channels * points * Float32Array.BYTES_PER_ELEMENT;

// 板端与浏览器保存同一份未扣本底的原谱。会话和帧序避免不同轮次同名。
export function spectrumName({ frameTimeMs, sessionId, frameSeq, accumSec, pose, sync }) {
    return [frameTimeMs, sessionId, frameSeq, accumSec,
        pose?.azimuthDeg ?? "NA", pose?.elevationDeg ?? "NA", Number(sync)].join("_");
}

export function originalDoubles(payload) {
    if (new Uint8Array(new Uint16Array([1]).buffer)[0] !== 1) throw new Error("原谱保存需要小端运行环境");
    return new Float64Array(new Float32Array(payload.buffer, payload.byteOffset, channels * points));
}

const magic = 0x50534443; // ASCII CDSP, read as little endian
const version = 1;
const poseValid = 1;
const syncFlag = 2;

export function packV5(frame) {
    const source = new DataView(frame.buffer, frame.byteOffset, frame.byteLength);
    if (frame.byteLength !== v5Bytes || source.getUint32(0, true) !== 0x324c4443
        || source.getUint32(4, true) !== 0x0504060f || source.getUint32(8, true) !== ((rows << 16) | columns)
        || (source.getUint32(16, true) & 0xf1ff) !== 0x700f)
        throw new Error("Expected one complete four-slot Profile 7 V5 frame");

    const payload = new Uint8Array(payloadBytes);
    const destination = new DataView(payload.buffer);
    for (let slot = 0; slot < channels; ++slot) {
        for (let i = 0; i < points; ++i) {
            const bits = source.getUint32((i + 1) * v5RecordBytes + slot * 4, true);
            destination.setUint32((slot * points + i) * 4, bits, true);
        }
    }
    return payload;
}

export function encodeSpectrum({ sessionId, frameSeq, frameTimeMs, accumSec, pose, sync }, payload) {
    if (sessionId.byteLength !== 16 || payload.byteLength !== payloadBytes)
        throw new Error("CDSP requires a 16-byte session ID and four full channels");
    if (!Number.isInteger(accumSec) || accumSec < 1 || accumSec > 0xffff ||
        BigInt.asUintN(64, frameSeq) !== frameSeq || BigInt.asIntN(64, frameTimeMs) !== frameTimeMs)
        throw new Error("Frame metadata is out of range");
    if (pose && !(Number.isFinite(pose.azimuthDeg) && Number.isFinite(pose.elevationDeg)))
        throw new Error("CDSP world angles must be finite");

    const packet = new Uint8Array(headerBytes + payloadBytes);
    const header = new DataView(packet.buffer);
    header.setUint32(0, magic, true);
    header.setUint16(4, version, true);
    header.setUint16(6, headerBytes, true);
    packet.set(sessionId, 8);
    header.setBigUint64(24, frameSeq, true);
    header.setBigInt64(32, frameTimeMs, true);
    header.setFloat64(40, pose?.azimuthDeg ?? 0, true);
    header.setFloat64(48, pose?.elevationDeg ?? 0, true);
    header.setUint16(56, accumSec, true);
    header.setUint16(58, (pose ? poseValid : 0) | (sync ? syncFlag : 0), true);
    header.setUint32(60, payloadBytes, true);
    packet.set(payload, headerBytes);
    return packet;
}

export function decodeSpectrum(packet) {
    const header = new DataView(packet);
    if (packet.byteLength !== headerBytes + payloadBytes ||
        header.getUint32(0, true) !== magic ||
        header.getUint16(4, true) !== version ||
        header.getUint16(6, true) !== headerBytes ||
        header.getUint32(60, true) !== payloadBytes)
        throw new Error("Invalid CDSP v1 spectrum frame");

    const accumSec = header.getUint16(56, true);
    const flags = header.getUint16(58, true);
    if (!accumSec || (flags & ~(poseValid | syncFlag)))
        throw new Error("Invalid CDSP v1 metadata");
    const azimuthDeg = header.getFloat64(40, true);
    const elevationDeg = header.getFloat64(48, true);
    const pose = flags & poseValid ? { azimuthDeg, elevationDeg } : null;
    if (pose ? !(Number.isFinite(azimuthDeg) && Number.isFinite(elevationDeg)) : azimuthDeg !== 0 || elevationDeg !== 0)
        throw new Error("Invalid CDSP v1 pose");

    const sessionId = Array.from(new Uint8Array(packet, 8, 16), (byte) => byte.toString(16).padStart(2, "0")).join("");
    return {
        header: {
            sessionId, frameSeq: header.getBigUint64(24, true), frameTimeMs: header.getBigInt64(32, true),
            accumSec, pose, sync: Boolean(flags & syncFlag),
        },
        payload: new Uint8Array(packet, headerBytes, payloadBytes),
    };
}
