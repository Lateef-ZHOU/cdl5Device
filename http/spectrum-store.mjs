// 仅由板端 Node 服务导入，目录选择和文件写入使用同一个受限根目录。
import { accessSync, constants, existsSync, readdirSync, readFileSync, realpathSync, statfsSync, statSync } from "node:fs";
import { open, rename, unlink } from "node:fs/promises";
import { endianness } from "node:os";
import { dirname, isAbsolute, join, resolve, sep } from "node:path";
import { decodeSpectrum, payloadBytes } from "./spectrum-frame.mjs";

const frameBytes = payloadBytes / Float32Array.BYTES_PER_ELEMENT * Float64Array.BYTES_PER_ELEMENT;

function storageRoot() {
    const configured = process.env.LIDAR_SPECTRUM_ROOT;
    if (configured) {
        if (!isAbsolute(configured)) throw new Error("板端保存根目录必须为绝对路径");
        const root = realpathSync(configured);
        if (root === dirname(root)) throw new Error("请指定独立的数据目录");
        return root;
    }
    // PetaLinux 的根文件系统可能在内存中，SD 启动分区也不能当作数据盘。
    if (process.platform === "linux") {
        for (const line of readFileSync("/proc/self/mounts", "utf8").split("\n")) {
            const [device, mount, , options] = line.split(" ");
            const match = /^\/dev\/(mmcblk\d+)(?:p\d+)?$/.exec(device);
            if (!match || !/^\/(media|run\/media|mnt)\//.test(mount) || !options.split(",").includes("rw")) continue;
            if (readFileSync("/sys/block/" + match[1] + "/device/type", "utf8").trim() === "MMC")
                return realpathSync(mount.replace(/\\([0-7]{3})/g, (_, code) => String.fromCharCode(parseInt(code, 8))));
        }
    }
    throw new Error("未找到已挂载的可写 eMMC 数据分区");
}

export function saveDirectory(path, root = storageRoot()) {
    if (typeof path !== "string" || !isAbsolute(path) || path.includes("\0") || path.length > 512)
        throw new Error("板端目录无效");
    const directory = resolve(path);
    if ((directory !== root && !directory.startsWith(root + sep)) || realpathSync(directory) !== directory)
        throw new Error("请选择板端数据分区内的目录");
    const info = statSync(directory);
    if (!info.isDirectory() || info.dev !== statSync(root).dev) throw new Error("目录不在数据分区上");
    accessSync(directory, constants.W_OK | constants.X_OK);
    return directory;
}

export function listDirectories(path) {
    const root = storageRoot();
    const directory = saveDirectory(path ?? root, root);
    const directories = readdirSync(directory, { withFileTypes: true })
        .filter((item) => item.isDirectory() && !item.name.startsWith("."))
        .map(({ name }) => ({ name, path: join(directory, name) }));
    return { type: "directories", directory, parent: directory === root ? null : dirname(directory), directories };
}

function volume(directory) {
    const { bavail, blocks, bsize } = statfsSync(directory);
    return { available: bavail * bsize, total: blocks * bsize, frameBytes };
}

export function capacity(path) {
    return volume(path ? saveDirectory(path) : storageRoot());
}

export async function saveSpectrum(path, packet) {
    const directory = saveDirectory(path);
    if (volume(directory).available < frameBytes) throw new Error("板端剩余空间不足一帧");
    if (endianness() !== "LE") throw new Error("原谱保存需要小端运行环境");
    // 已经由 packV5 去掉记录头和填充。直接加宽四路原谱，保留每路首门。
    const { header, payload } = decodeSpectrum(packet.buffer);
    const { frameTimeMs, sessionId, frameSeq, accumSec, pose, sync } = header;
    const name = [frameTimeMs, sessionId, frameSeq, accumSec,
        pose?.azimuthDeg ?? "NA", pose?.elevationDeg ?? "NA", Number(sync)].join("_") + ".bin";
    const destination = join(directory, name);
    const partial = destination + ".part";
    if (existsSync(destination)) throw new Error("同一帧原谱文件已存在");
    const raw = new Float32Array(payload.buffer, payload.byteOffset, payload.byteLength / Float32Array.BYTES_PER_ELEMENT);
    const output = new Float64Array(raw);
    const file = await open(partial, "wx", 0o600);
    try {
        try { await file.writeFile(output); }
        finally { await file.close(); }
        await rename(partial, destination);
    } catch (error) {
        await unlink(partial).catch(() => {});
        throw error;
    }
}
