const { createCanvas, loadImage, ImageData } = require("@napi-rs/canvas");
const SessionManager = require("../SessionManager");
const controlPlane = require("../controlPlane/ControlPlaneServer");
const { sleep } = require("./context");

const MOUSE_BUTTONS = { left: 1, middle: 2, right: 4, up: 8, down: 16 };
const BUTTON_INDEX = { 1: 0, 2: 1, 4: 2 };
const WHEEL_NOTCH = 120;
const QUIET_MS = 120;
const SETTLE_POLL_MS = 60;

class StreamDisplay {
    constructor(sessionId) {
        this.sessionId = sessionId;
        this.width = 0;
        this.height = 0;
        this.mouse = { x: 0, y: 0, mask: 0 };
        this.clipboard = null;
        this.cursorVisible = false;
        this.error = null;
        this.stats = { captures: 0, inputEvents: 0 };
    }

    get connected() {
        return SessionManager.getConnection(this.sessionId)?.type === "stream";
    }

    absorb(state) {
        if (state.width && state.height) {
            this.width = state.width;
            this.height = state.height;
        }
        this.cursorVisible = state.cursorVisible;
        if (typeof state.clipboard === "string") this.clipboard = { text: state.clipboard, mimetype: "text/plain" };
        return state;
    }

    async refresh() {
        try {
            this.absorb(await controlPlane.captureDisplay(this.sessionId, { pixels: false }));
            this.error = null;
        } catch (error) {
            this.error = error.message;
        }
        return this;
    }

    async settle(delayMs = 250, timeoutMs = 1500) {
        if (delayMs > 0) await sleep(delayMs);
        const deadline = Date.now() + timeoutMs;
        for (;;) {
            const state = await controlPlane.captureDisplay(this.sessionId, { pixels: false }).catch(() => null);
            if (!state) return;
            this.absorb(state);
            if (state.idleMs >= QUIET_MS || Date.now() >= deadline) return;
            await sleep(SETTLE_POLL_MS);
        }
    }

    send(events) {
        this.stats.inputEvents += events.length;
        controlPlane.injectInput(this.sessionId, { events });
    }

    sendMouse(x, y, mask = this.mouse.mask) {
        const px = Math.round(x);
        const py = Math.round(y);
        const previous = this.mouse.mask;
        const events = [{ kind: "pointer", x: px, y: py }];

        for (const [bit, button] of Object.entries(BUTTON_INDEX)) {
            const was = previous & bit, is = mask & bit;
            if (was !== is) events.push({ kind: "button", x: px, y: py, button, pressed: !!is });
        }
        if (mask & MOUSE_BUTTONS.up && !(previous & MOUSE_BUTTONS.up)) events.push({ kind: "pointer", x: px, y: py, wheelY: -WHEEL_NOTCH });
        if (mask & MOUSE_BUTTONS.down && !(previous & MOUSE_BUTTONS.down)) events.push({ kind: "pointer", x: px, y: py, wheelY: WHEEL_NOTCH });

        this.mouse = { x: px, y: py, mask };
        this.send(events);
    }

    sendKey(keysym, pressed) {
        this.send([{ kind: "key", keysym, pressed }]);
    }

    sendSize(width, height) {
        controlPlane.injectInput(this.sessionId, { resize: { width, height } });
    }

    sendClipboard(text) {
        controlPlane.injectInput(this.sessionId, { clipboard: text });
    }

    async screenshot({ format = "jpeg", quality = 85, maxWidth = null, includeCursor = true } = {}) {
        const capture = this.absorb(await controlPlane.captureDisplay(this.sessionId, { pixels: true, cursor: includeCursor }));
        this.stats.captures++;

        const width = Math.max(1, capture.width);
        const height = Math.max(1, capture.height);
        let canvas = createCanvas(width, height);
        const context = canvas.getContext("2d");
        if (capture.format === "webp") {
            context.drawImage(await loadImage(capture.data), 0, 0);
        } else if (capture.format === "bgra") {
            const rgba = new Uint8ClampedArray(capture.data.length);
            for (let i = 0; i < rgba.length; i += 4) {
                rgba[i] = capture.data[i + 2];
                rgba[i + 1] = capture.data[i + 1];
                rgba[i + 2] = capture.data[i];
                rgba[i + 3] = 255;
            }
            context.putImageData(new ImageData(rgba, width, height), 0, 0);
        }

        let scale = 1;
        if (maxWidth && canvas.width > maxWidth) {
            scale = maxWidth / canvas.width;
            const scaled = createCanvas(Math.round(canvas.width * scale), Math.round(canvas.height * scale));
            const scaledContext = scaled.getContext("2d");
            scaledContext.imageSmoothingEnabled = true;
            scaledContext.drawImage(canvas, 0, 0, scaled.width, scaled.height);
            canvas = scaled;
        }

        return {
            buffer: format === "png" ? await canvas.encode("png") : await canvas.encode("jpeg", quality),
            mimeType: format === "png" ? "image/png" : "image/jpeg",
            width: canvas.width,
            height: canvas.height,
            displayWidth: this.width,
            displayHeight: this.height,
            hasFrame: capture.format !== null,
            scale,
        };
    }
}

const getStreamDisplay = async (sessionId) => {
    const session = SessionManager.get(sessionId);
    if (!session) throw new Error("Session not found");
    const conn = SessionManager.getConnection(sessionId);
    if (conn?.type !== "stream") throw new Error("Session has no remote display");
    if (!conn.agentDisplay) conn.agentDisplay = new StreamDisplay(sessionId);
    return conn.agentDisplay.refresh();
};

module.exports = { StreamDisplay, MOUSE_BUTTONS, getStreamDisplay };
