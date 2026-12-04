import {
    AUDIO_HEADER, CODEC_PATCH, FRAME, FrameReader, REGION_HEADER, VIDEO_HEADER, VIDEO_KEY, VIDEO_PATCH_FIRST,
    VIDEO_REGION, ackFrame, keyFrame, pointerFrame,
} from "./wire.js";
import { PatchPicture, applyPatch, patchTouches } from "./patch.js";
import {
    decodeServerMessage, encodeBrowserCommand, encodeButton, encodeClipboard, encodeClockSync, encodeDriveResponse,
    encodeHello, encodeKeyframeRequest, encodeResize, encodeSelectMonitor, encodeVisibility,
} from "./proto.js";
import { AudioPlayer, isAudioSupported } from "./AudioPlayer.js";
import { openSocket } from "@/common/utils/socket.js";
import { E_NOSYS } from "@/common/utils/FsError.js";

const CLOCK_SYNC_BURST = 5;
const CLOCK_SYNC_INTERVAL = 5000;
const ACK_HOLD_MS = 120;
const ACK_HOLD_BYTES = 1024;
const ACK_HOLD_INPUT_MS = 300;
const DECODE_QUEUE_LIMIT = 8;
const DECODER_RETRIES = 3;

export const COLOR_SPACE = { primaries: "bt709", transfer: "iec61966-2-1", matrix: "smpte170m", fullRange: false };

export const isStreamSupported = () =>
    typeof window !== "undefined" && window.isSecureContext && typeof window.VideoDecoder === "function";

export class StreamClient {
    constructor({ url, canvas, audio = true, hello = {}, ...callbacks }) {
        this.url = url;
        this.canvas = canvas;
        this.context = canvas.getContext("2d", { alpha: false, desynchronized: true });
        this.callbacks = callbacks;

        this.audio = !!audio && isAudioSupported();
        this.audioPlayer = this.audio ? new AudioPlayer() : null;
        this.hello = { ...hello, audio: this.audio, patch: true };
        this.patchOpen = false;
        this.patchPicture = null;
        this.regionSent = 0;
        this.regionDone = 0;
        this.regionArea = null;
        this.heldPatches = [];
        this.heldAck = null;
        this.heldAckTimer = null;
        this.inputAt = -Infinity;

        this.socket = null;
        this.decoder = null;
        this.config = null;
        this.awaitingKey = true;
        this.decoderFailures = 0;
        this.receivedAt = new Map();
        this.pointerSeq = 0;
        this.firstFrame = false;
        this.closed = false;
        this.visible = true;

        this.clock = { offset: null, bestRtt: Infinity, sent: 0, timer: null };
        this.counters = {
            videoFrames: 0, videoBytes: 0, patchFrames: 0, patchBytes: 0,
            latency: 0, latencySamples: 0, transit: 0, transitSamples: 0, decode: 0, decodeSamples: 0,
        };
        this.stats = { rttMs: null, encoder: null, codec: null, width: 0, height: 0 };
    }

    connect() {
        const socket = openSocket(this.url);
        socket.binaryType = "arraybuffer";
        this.socket = socket;
        const reader = new FrameReader((type, body) => this.handleFrame(type, body));

        socket.onopen = () => {
            this.send(encodeHello(this.hello));
            if (!this.visible) this.send(encodeVisibility(false));
            this.syncClock();
            this.callbacks.onOpen?.();
        };
        socket.onmessage = (event) => {
            if (this.closed) return;
            try {
                reader.push(event.data);
            } catch (error) {
                this.fail(error.message);
            }
        };
        socket.onclose = (event) => {
            if (this.closed) return;
            this.teardown();
            this.callbacks.onClose?.(event.code, event.reason);
        };
    }

    close() {
        if (this.closed) return;
        this.teardown();
        try {
            this.socket?.close();
        } catch {
        }
    }

    teardown() {
        this.closed = true;
        clearTimeout(this.clock.timer);
        clearTimeout(this.heldAckTimer);
        this.audioPlayer?.close();
        this.dropDecoder();
    }

    fail(message, code = null) {
        if (this.closed) return;
        this.callbacks.onError?.(message, code);
        this.close();
    }

    send(bytes) {
        if (this.socket?.readyState !== WebSocket.OPEN) return false;
        const held = this.takeHeldAck();
        if (held) {
            const both = new Uint8Array(held.length + bytes.length);
            both.set(held);
            both.set(bytes, held.length);
            bytes = both;
        }
        this.socket.send(bytes);
        return true;
    }

    holdAck(frameId, received) {
        const now = performance.now();
        if (this.heldAck || now - this.inputAt > ACK_HOLD_INPUT_MS) {
            this.takeHeldAck();
            return this.send(ackFrame(frameId, (now - received) * 1000));
        }
        this.heldAck = { frameId, received };
        this.heldAckTimer = setTimeout(() => {
            const held = this.takeHeldAck();
            if (held && this.socket?.readyState === WebSocket.OPEN) this.socket.send(held);
        }, ACK_HOLD_MS);
    }

    takeHeldAck() {
        if (!this.heldAck) return null;
        const { frameId, received } = this.heldAck;
        clearTimeout(this.heldAckTimer);
        this.heldAck = null;
        return ackFrame(frameId, (performance.now() - received) * 1000);
    }

    handlePatch(body, frameId, captureUs, held = false) {
        if (!held && (this.heldPatches.length || (this.regionDone < this.regionSent && patchTouches(body.subarray(VIDEO_HEADER), this.regionArea)))) {
            this.heldPatches.push({ body: body.slice(), frameId, captureUs, after: this.regionSent });
            return;
        }
        const received = performance.now();
        const done = () => this.send(ackFrame(frameId, (performance.now() - received) * 1000));
        if (body[1] & VIDEO_PATCH_FIRST) {
            if (!this.firstFrame || this.awaitingKey) {
                this.send(encodeKeyframeRequest());
                return done();
            }
            this.patchOpen = true;
            const { width, height } = this.canvas;
            if (this.patchPicture?.width !== width || this.patchPicture.height !== height) this.patchPicture = new PatchPicture(width, height);
        }
        if (!this.patchOpen) return done();
        try {
            applyPatch(this.context, this.patchPicture, body.subarray(VIDEO_HEADER));
        } catch (error) {
            console.warn("Stream patch cannot be painted, requesting a key frame:", error.message);
            this.patchOpen = false;
            this.send(encodeKeyframeRequest());
            return done();
        }
        if (body.length <= ACK_HOLD_BYTES) this.holdAck(frameId, received);
        else done();

        this.counters.patchFrames++;
        this.measure(captureUs, received, performance.now());
        this.callbacks.onFrame?.(frameId);
    }

    releasePatches() {
        if (this.regionDone >= this.regionSent) this.regionArea = null;
        while (this.heldPatches.length && this.heldPatches[0].after <= this.regionDone) {
            const patch = this.heldPatches.shift();
            this.handlePatch(patch.body, patch.frameId, patch.captureUs, true);
        }
    }

    resumeAudio() {
        this.audioPlayer?.resume();
    }

    handleFrame(type, body) {
        if (this.clock.due) this.syncClock();
        if (type === FRAME.VIDEO) return this.handleVideo(body);
        if (type === FRAME.AUDIO) {
            if (!this.audioPlayer || body.length <= AUDIO_HEADER) return;
            const time = Number(new DataView(body.buffer, body.byteOffset, body.byteLength).getBigUint64(4, true));
            return this.audioPlayer.push(time, body.subarray(AUDIO_HEADER));
        }
        if (type === FRAME.CURSOR_POS) {
            if (body.length < 6) return;
            const view = new DataView(body.buffer, body.byteOffset, body.byteLength);
            return this.callbacks.onCursorPosition?.(view.getUint16(0, true), view.getUint16(2, true), body[5] === 1);
        }
        if (type !== FRAME.CONTROL) return;

        const message = decodeServerMessage(body);
        switch (message.type) {
            case "config":
                this.configure(message);
                break;
            case "cursor":
                this.callbacks.onCursor?.(message);
                break;
            case "state":
                this.callbacks.onState?.(message);
                break;
            case "clock":
                this.handleClock(message);
                break;
            case "event":
                this.callbacks.onEvent?.(message);
                break;
            case "browser":
                this.callbacks.onBrowserEvent?.(message.json);
                break;
            case "monitors":
                this.callbacks.onMonitors?.(message);
                break;
            case "clipboard":
                if (message.mime === "text/plain") this.callbacks.onClipboard?.(message.text);
                break;
            case "driveRequest":
                if (this.callbacks.onDriveRequest) this.callbacks.onDriveRequest(message);
                else this.sendDriveResponse({ id: message.id, status: E_NOSYS });
                break;
            case "clipboardAck":
                this.callbacks.onClipboardAck?.();
                break;
        }
    }

    configure(config) {
        this.config = config;
        this.patchOpen = false;
        this.stats.encoder = config.encoder;
        this.stats.codec = config.codec;
        this.awaitingKey = true;
        this.decoderFailures = 0;
        this.resetDecoder();
        this.callbacks.onConfig?.(config);
    }

    dropDecoder() {
        if (this.decoder && this.decoder.state !== "closed") {
            try {
                this.decoder.close();
            } catch {
            }
        }
        this.decoder = null;
        for (const id of this.receivedAt.keys()) this.send(ackFrame(id, 0));
        this.receivedAt.clear();
        this.regionDone = this.regionSent;
        if (!this.closed) this.releasePatches();
    }

    resetDecoder() {
        this.dropDecoder();
        const decoder = new VideoDecoder({
            output: (frame) => this.present(frame),
            error: (error) => {
                if (this.decoder !== decoder || this.closed) return;
                this.awaitingKey = true;
                if (++this.decoderFailures > DECODER_RETRIES) {
                    console.warn("Stream decoder keeps failing, giving up on it:", error.message);
                    this.dropDecoder();
                    this.fail(`This browser cannot show ${this.config.codecName} video`, "codec");
                    return;
                }
                console.warn("Stream decoder error, requesting a key frame:", error.message);
                this.resetDecoder();
                this.send(encodeKeyframeRequest());
            },
        });
        try {
            decoder.configure({
                codec: this.config.codec,
                optimizeForLatency: true,
                colorSpace: COLOR_SPACE,
            });
        } catch (error) {
            console.warn("Stream decoder cannot be configured:", error.message);
        }
        this.decoder = decoder;
    }

    handleVideo(body) {
        if (body.length < VIDEO_HEADER) return;
        const view = new DataView(body.buffer, body.byteOffset, body.byteLength);
        const key = (body[1] & VIDEO_KEY) !== 0;
        const frameId = view.getUint32(4, true);
        const captureUs = Number(view.getBigUint64(8, true));
        if (body[2] === CODEC_PATCH) {
            this.counters.patchBytes += body.length;
            return this.handlePatch(body, frameId, captureUs);
        }
        this.counters.videoBytes += body.length;
        let region = null, header = VIDEO_HEADER;
        if (body[1] & VIDEO_REGION) {
            if (body.length < VIDEO_HEADER + REGION_HEADER) return;
            region = { x: view.getUint16(16, true), y: view.getUint16(18, true), w: view.getUint16(20, true), h: view.getUint16(22, true) };
            header += REGION_HEADER;
        }
        if (!region) this.patchOpen = false;

        if (!this.decoder || this.decoder.state !== "configured") {
            return this.send(ackFrame(frameId, 0));
        }
        if ((this.awaitingKey && !key) || this.decoder.decodeQueueSize > DECODE_QUEUE_LIMIT) {
            this.awaitingKey = true;
            this.send(ackFrame(frameId, 0));
            return this.send(encodeKeyframeRequest());
        }
        this.awaitingKey = false;

        this.receivedAt.set(frameId, { at: performance.now(), captureUs, region });
        if (region) {
            this.regionSent++;
            const a = this.regionArea;
            if (!a) this.regionArea = { ...region };
            else {
                const x = Math.min(a.x, region.x), y = Math.min(a.y, region.y);
                this.regionArea = { x, y, w: Math.max(a.x + a.w, region.x + region.w) - x, h: Math.max(a.y + a.h, region.y + region.h) - y };
            }
        }
        this.decoder.decode(new EncodedVideoChunk({
            type: key ? "key" : "delta",
            timestamp: frameId,
            data: body.subarray(header),
        }));
    }

    present(frame) {
        this.decoderFailures = 0;
        const frameId = frame.timestamp;
        const canvas = this.canvas;
        const received = this.receivedAt.get(frameId);
        this.receivedAt.delete(frameId);
        const region = received?.region;
        if (region) {
            this.context.drawImage(frame, region.x, region.y, region.w, region.h, region.x, region.y, region.w, region.h);
            this.regionDone = Math.min(this.regionSent, this.regionDone + 1);
        } else {
            const { width, height } = this.config;
            if (canvas.width !== width || canvas.height !== height) {
                canvas.width = width;
                canvas.height = height;
                this.stats.width = canvas.width;
                this.stats.height = canvas.height;
                this.callbacks.onResize?.(canvas.width, canvas.height);
            }
            this.context.drawImage(frame, 0, 0);
        }
        frame.close();

        const now = performance.now();
        this.send(ackFrame(frameId, received ? (now - received.at) * 1000 : 0));

        this.counters.videoFrames++;
        if (received) {
            this.counters.decode += now - received.at;
            this.counters.decodeSamples++;
            this.measure(received.captureUs, received.at, now);
        }

        this.callbacks.onFrame?.(frameId);
        if (!this.firstFrame) {
            this.firstFrame = true;
            this.callbacks.onFirstFrame?.();
        }
        if (region) this.releasePatches();
    }

    measure(captureUs, received, shown) {
        if (this.clock.offset === null) return;
        const captured = captureUs / 1000 - this.clock.offset;
        const c = this.counters;
        c.transit += received - captured;
        c.transitSamples++;
        c.latency += shown - captured;
        c.latencySamples++;
    }

    syncClock() {
        if (this.closed) return;
        this.clock.due = false;
        this.send(encodeClockSync(performance.now()));
        this.clock.sent++;
        const burst = this.clock.sent < CLOCK_SYNC_BURST;
        this.clock.timer = setTimeout(() => burst ? this.syncClock() : this.clock.due = true, burst ? 200 : CLOCK_SYNC_INTERVAL);
    }

    handleClock({ clientTime, engineTime }) {
        const now = performance.now();
        const rtt = now - clientTime;
        this.stats.rttMs = Math.round(rtt * 10) / 10;
        if (rtt > this.clock.bestRtt * 1.5 && this.clock.offset !== null) return;
        if (rtt < this.clock.bestRtt) this.clock.bestRtt = rtt;
        this.clock.offset = engineTime - (clientTime + rtt / 2);
    }

    sendKey(pressed, keysym, scancode = 0) {
        this.inputAt = performance.now();
        this.send(keyFrame(keysym, scancode, !!pressed, performance.now()));
    }

    sendPointer(x, y, wheelX = 0, wheelY = 0, monitor = 0) {
        this.inputAt = performance.now();
        this.send(pointerFrame(++this.pointerSeq, clamp16(x), clamp16(y), wheelX, wheelY, monitor, performance.now()));
    }

    sendPointerRelative(dx, dy, wheelX = 0, wheelY = 0, monitor = 0) {
        this.inputAt = performance.now();
        this.send(pointerFrame(++this.pointerSeq, dx, dy, wheelX, wheelY, monitor, performance.now(), true));
    }

    sendButton(button, pressed, x, y, monitor = 0) {
        this.inputAt = performance.now();
        this.send(encodeButton(button, !!pressed, clamp16(x), clamp16(y), monitor, performance.now()));
    }

    sendResize(width, height, scale = 100, monitor = 0) {
        this.send(encodeResize(width, height, scale, monitor));
    }

    selectMonitor(monitor) {
        this.send(encodeSelectMonitor(monitor));
    }

    setVisible(visible) {
        if (this.visible === !!visible) return;
        this.visible = !!visible;
        this.awaitingKey = true;
        this.send(encodeVisibility(this.visible));
    }

    sendBrowserCommand(command) {
        this.send(encodeBrowserCommand(command));
    }

    sendClipboard(text) {
        return this.send(encodeClipboard(text));
    }

    sendDriveResponse(response) {
        this.send(encodeDriveResponse(response));
    }

    getStats() {
        return { ...this.stats, ...this.counters, transport: this.socket?.transport, patching: this.patchOpen, at: performance.now() };
    }
}

const clamp16 = (value) => Math.max(0, Math.min(0xffff, Math.round(value)));
