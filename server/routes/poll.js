const crypto = require("node:crypto");
const { EventEmitter } = require("node:events");
const express = require("express");

const ROUTES = {
    stream: require("./stream"),
    state: require("./state"),
    term: require("./term"),
    sftp: require("./sftpWS"),
    ai: require("./aiWS"),
    tunnel: require("./tunnel"),
};

const POLL_WAIT = 25000;
const IDLE_LIMIT = 35000;
const CLOSED_KEPT = 30000;
const MAX_UPLOAD = "8mb";
const HEADER = 5;
const TEXT = 1;
const HEARTBEAT = 2;
const CLOSE = 3;
const HEARTBEAT_INTERVAL = 10000;
const MAX_BACKLOG = 32 * 1024 * 1024;
const STREAM_HEADERS = { "Content-Type": "application/octet-stream", "Cache-Control": "no-store", "X-Accel-Buffering": "no" };
const LOST = { code: 1006, reason: "Connection lost" };

const sockets = new Map();

const frame = (payload, type) => {
    const header = Buffer.alloc(HEADER);
    header.writeUInt32LE(payload.length, 0);
    header[4] = type;
    return [header, payload];
};

class PollSocket extends EventEmitter {
    constructor(id) {
        super();
        this.id = id;
        this.readyState = this.OPEN;
        this.backlog = [];
        this.backlogBytes = 0;
        this.base = 0;
        this.written = 0;
        this.unsent = 0;
        this.waiting = null;
        this.streaming = null;
        this.offered = null;
        this.closeInfo = null;
        this.expected = 0;
        this.early = new Map();
        this.touch();
    }

    get OPEN() {
        return 1;
    }

    get bufferedAmount() {
        return this.unsent + (this.streaming?.writableLength || 0);
    }

    touch() {
        clearTimeout(this.idleTimer);
        if (this.streaming) return;
        this.idleTimer = setTimeout(() => this.close(1001, "Client stopped polling"), IDLE_LIMIT);
    }

    send(data, options, callback) {
        if (typeof options === "function") callback = options;
        if (this.readyState !== this.OPEN) return callback?.();
        const text = typeof data === "string" || options?.binary === false;
        const payload = Buffer.isBuffer(data) ? data : Buffer.from(data instanceof ArrayBuffer ? new Uint8Array(data) : data);
        const bytes = Buffer.concat(frame(payload, text ? TEXT : 0));
        this.backlog.push({ bytes, callback });
        this.backlogBytes += bytes.length;
        this.unsent += bytes.length;
        if (this.backlogBytes > MAX_BACKLOG) return this.terminate();
        if (this.streaming) this.write(this.streaming);
        else if (this.waiting) setImmediate(() => this.flush());
    }

    ping() {
    }

    take() {
        const frames = this.backlog.slice(this.written - this.base);
        this.written = this.base + this.backlog.length;
        this.unsent = 0;
        const callbacks = frames.map((entry) => entry.callback).filter(Boolean);
        for (const entry of frames) entry.callback = null;
        return { bytes: Buffer.concat(frames.map((entry) => entry.bytes)), callbacks };
    }

    write(res) {
        const { bytes, callbacks } = this.take();
        if (bytes.length) res.write(bytes, () => callbacks.forEach((callback) => callback()));
    }

    ack(seq) {
        if (!Number.isInteger(seq) || seq > this.base + this.backlog.length) return false;
        if (seq <= this.base) return true;
        for (const entry of this.backlog.splice(0, seq - this.base)) this.backlogBytes -= entry.bytes.length;
        this.base = seq;
        this.written = Math.max(this.written, seq);
        return true;
    }

    resume(from) {
        if (from < this.base || !this.ack(from)) return false;
        this.written = from;
        this.unsent = this.backlogBytes;
        return true;
    }

    offer(res, from) {
        if (this.closeInfo) return res.status(410).json(this.closeInfo);
        this.release();
        if (!this.resume(from)) return res.status(410).json(LOST);
        this.offered = res;
        this.touch();
        res.set(STREAM_HEADERS);
        res.flushHeaders();
        const heartbeat = () => res.write(Buffer.concat(frame(Buffer.alloc(0), HEARTBEAT)));
        heartbeat();
        const timer = setInterval(heartbeat, HEARTBEAT_INTERVAL);
        res.on("close", () => {
            clearInterval(timer);
            if (this.offered === res) this.offered = null;
            if (this.streaming !== res) return;
            this.streaming = null;
            if (!this.closeInfo) this.touch();
        });
    }

    accept() {
        const res = this.offered;
        if (!res) return;
        this.offered = null;
        this.streaming = res;
        this.touch();
        this.write(res);
    }

    release() {
        if (this.waiting) this.answer(Buffer.alloc(0));
        this.streaming?.end();
        this.offered?.end();
        this.streaming = this.offered = null;
    }

    poll(res, from) {
        if (this.closeInfo) return res.status(410).json(this.closeInfo);
        this.release();
        if (!this.resume(from)) return res.status(410).json(LOST);
        this.waiting = res;
        this.touch();
        res.on("close", () => {
            if (this.waiting !== res) return;
            this.waiting = null;
            clearTimeout(this.waitTimer);
        });
        if (this.unsent) return this.flush();
        this.waitTimer = setTimeout(() => this.answer(Buffer.alloc(0)), POLL_WAIT);
    }

    flush() {
        if (!this.waiting || !this.unsent) return;
        const { bytes, callbacks } = this.take();
        this.answer(bytes);
        for (const callback of callbacks) callback();
    }

    answer(body) {
        const res = this.waiting;
        this.waiting = null;
        clearTimeout(this.waitTimer);
        res.set(STREAM_HEADERS);
        res.end(body);
    }

    receive(seq, body) {
        this.touch();
        this.early.set(seq, body);
        while (this.early.has(this.expected) && !this.closeInfo) {
            const next = this.early.get(this.expected);
            this.early.delete(this.expected++);
            this.dispatch(next);
        }
    }

    dispatch(body) {
        for (let at = 0; Buffer.isBuffer(body) && at + HEADER <= body.length;) {
            const length = body.readUInt32LE(at);
            const text = body[at + 4] === TEXT;
            const payload = body.subarray(at + HEADER, at + HEADER + length);
            at += HEADER + length;
            this.emit("message", text ? payload.toString() : payload, !text);
        }
    }

    close(code = 1000, reason = "") {
        if (this.closeInfo) return;
        this.closeInfo = { code, reason };
        this.readyState = 3;
        clearTimeout(this.idleTimer);
        if (this.waiting) {
            clearTimeout(this.waitTimer);
            this.waiting.status(410).json(this.closeInfo);
            this.waiting = null;
        }
        const { bytes, callbacks } = this.take();
        const ending = Buffer.concat([bytes, ...frame(Buffer.from(JSON.stringify(this.closeInfo)), CLOSE)]);
        for (const res of [this.streaming, this.offered]) res?.end(ending);
        this.streaming = this.offered = null;
        for (const callback of callbacks) callback();
        this.backlog = [];
        this.backlogBytes = 0;
        this.early.clear();
        this.emit("close", code, Buffer.from(reason));
        setTimeout(() => sockets.delete(this.id), CLOSED_KEPT);
    }

    terminate() {
        this.close(1006, "Connection lost");
    }
}

const app = express.Router();

app.post("/:route", (req, res) => {
    const handler = ROUTES[req.params.route];
    if (!handler) return res.sendStatus(404);
    const id = crypto.randomBytes(24).toString("base64url");
    const socket = new PollSocket(id);
    sockets.set(id, socket);
    res.set("Cache-Control", "no-store").json({ id });
    Promise.resolve(handler(socket, req)).catch(() => socket.close(1011, "Internal error"));
});

app.get("/:route/:id", (req, res) => {
    const socket = sockets.get(req.params.id);
    if (!socket) return res.status(410).json(LOST);
    const from = Number(req.query.from);
    if (req.query.stream !== undefined) return socket.offer(res, from);
    socket.poll(res, from);
});

app.post("/:route/:id", express.raw({ type: () => true, limit: MAX_UPLOAD }), (req, res) => {
    const socket = sockets.get(req.params.id);
    if (!socket || socket.closeInfo) return res.status(410).json(socket?.closeInfo || LOST);
    if (req.query.ack !== undefined && !socket.ack(Number(req.query.ack))) return res.sendStatus(400);
    if (req.query.stream !== undefined) socket.accept();
    else if (req.query.seq !== undefined) {
        const seq = Number(req.query.seq);
        if (!Number.isInteger(seq) || seq < socket.expected) return res.sendStatus(400);
        socket.receive(seq, req.body);
    } else socket.touch();
    res.sendStatus(204);
});

app.delete("/:route/:id", (req, res) => {
    sockets.get(req.params.id)?.close(1000, "");
    res.sendStatus(204);
});

module.exports = app;
