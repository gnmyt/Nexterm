import { AUDIO_HEADER, FRAME, VIDEO_HEADER, VIDEO_KEY } from "./wire.js";
import { decodeServerMessage } from "./proto.js";
import { AudioPlayer, isAudioSupported } from "./AudioPlayer.js";
import { COLOR_SPACE } from "./StreamClient.js";

const MAGIC = [0x4e, 0x58, 0x52, 0x45, 0x43, 1];
const HEADER = 8;
const MIN_BODY = { [FRAME.VIDEO]: VIDEO_HEADER, [FRAME.AUDIO]: AUDIO_HEADER, [FRAME.CURSOR_POS]: 5 };

export class RecordingPlayback {
    constructor(buffer) {
        this.records = [];
        this.duration = 0;
        this.monitor = 0;
        this.monitors = [];
        this.position = 0;
        this.playing = false;
        this.cursor = null;
        this.seeking = Promise.resolve();
        this.seeks = 0;
        this.generation = 0;

        this.element = document.createElement("div");
        this.canvas = document.createElement("canvas");
        this.pointer = document.createElement("canvas");
        Object.assign(this.element.style, { position: "relative", overflow: "hidden" });
        Object.assign(this.pointer.style, { position: "absolute", left: "0", top: "0", pointerEvents: "none", display: "none" });
        this.element.append(this.canvas, this.pointer);
        this.context = this.canvas.getContext("2d", { alpha: false });

        this.parse(new Uint8Array(buffer));
    }

    parse(bytes) {
        if (bytes.length < HEADER || MAGIC.some((value, index) => bytes[index] !== value)) throw new Error("Not a stream recording");
        const view = new DataView(bytes.buffer, bytes.byteOffset, bytes.byteLength);
        const monitors = new Set();

        for (let offset = HEADER; offset + 9 <= bytes.length;) {
            const time = view.getUint32(offset, true);
            const length = view.getUint32(offset + 4, true);
            if (length < 1 || offset + 8 + length > bytes.length) break;
            const type = bytes[offset + 8];
            const body = bytes.subarray(offset + 9, offset + 8 + length);
            const record = { time, type, body };
            offset += 8 + length;
            if (body.length < (MIN_BODY[type] || 0)) continue;

            if (type === FRAME.VIDEO) {
                record.monitor = body[0];
                record.key = (body[1] & VIDEO_KEY) !== 0;
                monitors.add(record.monitor);
            } else if (type === FRAME.CONTROL) {
                record.message = decodeServerMessage(body);
            }
            this.records.push(record);
        }
        const firstPicture = this.records.find((record) => record.key)?.time ?? 0;
        for (const record of this.records) record.time = Math.max(0, record.time - firstPicture);
        this.duration = this.records.length ? this.records[this.records.length - 1].time : 0;
        this.monitors = [...monitors].sort((a, b) => a - b);
        if (!this.monitors.includes(this.monitor)) this.monitor = this.monitors[0] ?? 0;
    }

    getDuration() {
        return this.duration;
    }

    getWidth() {
        return this.canvas.width;
    }

    getHeight() {
        return this.canvas.height;
    }

    resetDecoder(config) {
        this.config = config;
        this.closeDecoder();
        const generation = ++this.generation;
        const decoder = new VideoDecoder({
            output: (frame) => {
                if (generation === this.generation) this.draw(frame);
                frame.close();
            },
            error: (error) => {
                if (generation === this.generation) this.onerror?.(error);
            },
        });
        try {
            decoder.configure({ codec: config.codec, optimizeForLatency: true, colorSpace: COLOR_SPACE });
        } catch (error) {
            return void this.onerror?.(error);
        }
        this.decoder = decoder;
    }

    closeDecoder() {
        try {
            if (this.decoder && this.decoder.state !== "closed") this.decoder.close();
        } catch {
        }
        this.decoder = null;
    }

    draw(frame) {
        const canvas = this.canvas;
        const { width, height } = this.config;
        if (canvas.width !== width || canvas.height !== height) {
            canvas.width = width;
            canvas.height = height;
            Object.assign(this.element.style, { width: canvas.width + "px", height: canvas.height + "px" });
            this.onresize?.(canvas.width, canvas.height);
        }
        this.context.drawImage(frame, 0, 0);
    }

    apply(record, index, live) {
        if (record.type === FRAME.VIDEO) {
            if (record.monitor !== this.monitor || !this.decoder || this.decoder.state !== "configured") return;
            if (this.awaitingKey && !record.key) return;
            this.awaitingKey = false;
            this.decoder.decode(new EncodedVideoChunk({
                type: record.key ? "key" : "delta", timestamp: index, data: record.body.subarray(VIDEO_HEADER),
            }));
        } else if (record.type === FRAME.CONTROL) {
            const message = record.message;
            if (message.type === "config" && message.monitor === this.monitor) {
                this.resetDecoder(message);
                this.awaitingKey = true;
            } else if (message.type === "cursor") {
                this.setCursor(message);
            }
        } else if (record.type === FRAME.CURSOR_POS) {
            const view = new DataView(record.body.buffer, record.body.byteOffset, record.body.byteLength);
            if (record.body[4] === this.monitor) this.movePointer(view.getUint16(0, true), view.getUint16(2, true));
        } else if (record.type === FRAME.AUDIO && live && this.audio) {
            const view = new DataView(record.body.buffer, record.body.byteOffset, record.body.byteLength);
            this.audio.push(Number(view.getBigUint64(4, true)), record.body.subarray(AUDIO_HEADER));
        }
    }

    setCursor(cursor) {
        this.cursor = cursor;
        const pointer = this.pointer;
        if (!cursor.width || !cursor.height) return void (pointer.style.visibility = "hidden");
        pointer.width = cursor.width;
        pointer.height = cursor.height;
        pointer.getContext("2d").putImageData(new ImageData(new Uint8ClampedArray(cursor.rgba), cursor.width, cursor.height), 0, 0);
        pointer.style.visibility = "visible";
        if (this.pointerAt) this.movePointer(this.pointerAt.x, this.pointerAt.y);
    }

    movePointer(x, y) {
        this.pointerAt = { x, y };
        Object.assign(this.pointer.style, {
            display: "block",
            transform: `translate(${x - (this.cursor?.hotX || 0)}px, ${y - (this.cursor?.hotY || 0)}px)`,
        });
    }

    startIndex(ms) {
        let config = -1, start = -1;
        for (let i = 0; i < this.records.length && this.records[i].time <= ms; i++) {
            const record = this.records[i];
            if (record.type === FRAME.CONTROL && record.message.type === "config" && record.message.monitor === this.monitor) config = i;
            else if (record.type === FRAME.VIDEO && record.monitor === this.monitor && record.key && config >= 0) start = config;
        }
        return start >= 0 ? start : config;
    }

    seek(ms, callback) {
        const target = Math.max(0, Math.min(this.duration, ms));
        this.seeks++;
        this.seeking = this.seeking.then(async () => {
            const start = this.startIndex(target);
            this.closeDecoder();
            this.awaitingKey = true;
            this.pointerAt = null;
            this.pointer.style.display = "none";

            let lastKey = -1;
            for (let i = 0; i < this.records.length && this.records[i].time <= target; i++) {
                const record = this.records[i];
                if (record.type === FRAME.VIDEO && record.monitor === this.monitor && record.key && i > start) lastKey = i;
            }
            let index = 0;
            try {
                for (; index < this.records.length && this.records[index].time <= target; index++) {
                    const record = this.records[index];
                    if (record.type === FRAME.VIDEO && (start < 0 || index < Math.max(start, lastKey))) continue;
                    if (record.type === FRAME.CONTROL && record.message.type === "config" && index < start) continue;
                    this.apply(record, index, false);
                }
                await this.drained();
            } catch (error) {
                this.onerror?.(error);
            }
            this.next = index;
            this.position = target;
            this.origin = performance.now() - target;
            this.seeks--;
            this.onseek?.(target);
            callback?.();
        });
        return this.seeking;
    }

    drained() {
        const decoder = this.decoder;
        if (!decoder || decoder.state !== "configured" || decoder.decodeQueueSize === 0) return Promise.resolve();
        return new Promise((resolve) => {
            const check = () => {
                if (decoder.state === "configured" && decoder.decodeQueueSize > 0) return;
                decoder.removeEventListener("dequeue", check);
                clearInterval(timer);
                resolve();
            };
            const timer = setInterval(check, 100);
            decoder.addEventListener("dequeue", check);
        });
    }

    play() {
        if (this.playing || !this.records.length) return;
        if (this.position >= this.duration) this.seek(0);
        this.seeking.then(() => {
            this.playing = true;
            this.origin = performance.now() - this.position;
            if (isAudioSupported()) {
                this.audio = new AudioPlayer();
                try {
                    this.audio.start();
                    this.audio.resume();
                } catch {
                    this.audio.close();
                    this.audio = null;
                }
            }
            this.onplay?.();
            const step = () => {
                if (!this.playing) return;
                if (this.seeks) return void (this.timer = requestAnimationFrame(step));
                this.position = Math.min(this.duration, performance.now() - this.origin);
                for (; this.next < this.records.length && this.records[this.next].time <= this.position; this.next++)
                    this.apply(this.records[this.next], this.next, true);
                this.onseek?.(this.position);
                if (this.next >= this.records.length) return this.pause();
                this.timer = requestAnimationFrame(step);
            };
            this.timer = requestAnimationFrame(step);
        });
    }

    pause() {
        if (!this.playing) return;
        this.playing = false;
        cancelAnimationFrame(this.timer);
        this.audio?.close();
        this.audio = null;
        this.onpause?.();
    }

    selectMonitor(monitor) {
        if (!this.monitors.includes(monitor) || monitor === this.monitor) return;
        this.monitor = monitor;
        return this.seek(this.position);
    }

    dispose() {
        this.pause();
        this.generation++;
        this.closeDecoder();
        this.records = [];
    }
}
