export function spectrumPage({ createPage, channels, receive }, send) {
    const server = createPage(new URL(".", import.meta.url), {
        "/": "index.html",
        "/app.css": "app.css",
        "/main.js": "main.js",
        "/spectrum-frame.mjs": "spectrum-frame.mjs",
        "/worker.mjs": "worker.mjs",
        "/build/cdl5.mjs": "wasm/cdl5.mjs",
        "/build/cdl5.wasm": "wasm/cdl5.wasm",
    });
    let state = { type: "state", phase: "offline" };
    const bus = channels(server, {
        "/spectra": undefined,
        "/control": (client) => {
            client.send(JSON.stringify(state));
            receive(client, ({ type }) => {
                if (type !== "start" && type !== "stop") throw new Error("无法识别采集命令");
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
        frame(packet) { bus.broadcast("/spectra", packet); },
        close: bus.close,
    };
}
