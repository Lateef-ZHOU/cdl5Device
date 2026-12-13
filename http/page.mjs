import { capacity, listDirectories, saveDirectory, saveSpectrum } from "./spectrum-store.mjs";

export function spectrumPage({ createPage, channels, receive }, send) {
    const server = createPage(new URL(".", import.meta.url), {
        "/": "index.html",
        "/app.css": "app.css",
        "/main.js": "main.js",
        "/spectrum-frame.mjs": "spectrum-frame.mjs",
        "/worker.mjs": "worker.mjs",
        "/local-files.mjs": "local-files.mjs",
        "/local-save.mjs": "local-save.mjs",
        "/client-zip.js": "client-zip.js",
        "/build/cdl5.mjs": "wasm/cdl5.mjs",
        "/build/cdl5.wasm": "wasm/cdl5.wasm",
    });
    let state = { type: "state", phase: "offline" };
    let storage;
    function storageView() {
        if (!storage) return { type: "storageState", unavailable: true };
        try { return { ...storage, ...capacity(storage.directory) }; }
        catch (error) { return { ...storage, failure: storage.failure || error.message }; }
    }
    const bus = channels(server, {
        "/spectra": undefined,
        "/control": (client) => {
            client.send(JSON.stringify(state));
            if (storage) client.send(JSON.stringify(storageView()));
            receive(client, ({ type, directory }) => {
                if (type === "start" || type === "stop") {
                    send({ type: type === "start" ? "capture" : "stopCapture" });
                    return;
                }
                if (!storage) throw new Error("板端保存服务不可用");
                try {
                    switch (type) {
                    case "listDirectories": client.send(JSON.stringify(listDirectories(directory))); break;
                    case "storageStatus": client.send(JSON.stringify(storageView())); break;
                    case "saveDirectory": send({ type, directory: saveDirectory(directory) }); break;
                    case "startSaving":
                        if (storage.directory) {
                            const { available, frameBytes } = capacity(storage.directory);
                            if (available < frameBytes) throw new Error("板端剩余空间不足一帧");
                        }
                        send({ type });
                        break;
                    case "stopSaving": send({ type }); break;
                    default: throw new Error("无法识别保存命令");
                    }
                } catch (error) {
                    client.send(JSON.stringify({ type: "storageError", message: error.message }));
                }
                send({ type: type === "start" ? "capture" : "stopCapture" });
            });
        },
    });
    return {
        server,
        state(message) {
            state = { ...message, type: "state" };
            bus.broadcast("/control", state);
        },
        storageState(message) {
            storage = message;
            bus.broadcast("/control", storageView());
        },
        async frame(packet, saveRoot) {
            bus.broadcast("/spectra", packet);
            if (!saveRoot) return;
            try {
                await saveSpectrum(saveRoot, packet);
                bus.broadcast("/control", storageView());
            } catch (error) {
                send({ type: "saveFailed", directory: saveRoot, message: "原谱保存失败：" + error.message });
            }
        },
        close: bus.close,
    };
}
