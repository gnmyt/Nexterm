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
const LOST = { code: 1006, reason: "Connection lost" };

const sockets = new Map();

const frame = (payload, text) => {
    const header = Buffer.alloc(HEADER);
    header.writeUInt32LE(payload.length, 0);
    header[4] = text ? TEXT : 0;
    return [header, payload];
};

class PollSocket extends EventEmitter {
    constructor(id) {
        super();
        this.id = id;
        this.readyState = this.OPEN;
        this.bufferedAmount = 0;
        this.queue = [];
        this.flushed = [];
        this.waiting = null;
        this.closeInfo = null;
        this.touch();
    }

    get OPEN() {
        return 1;
    }

    touch() {
        clearTimeout(this.idleTimer);
        this.idleTimer = setTimeout(() => this.close(1001, "Client stopped polling"), IDLE_LIMIT);
    }

    send(data, options, callback) {
        if (typeof options === "function") callback = options;
        if (this.readyState !== this.OPEN) return callback?.();
        const text = typeof data === "string" || options?.binary === false;
        const payload = Buffer.isBuffer(data) ? data : Buffer.from(data instanceof ArrayBuffer ? new Uint8Array(data) : data);
        this.queue.push(...frame(payload, text));
        this.bufferedAmount += payload.length + HEADER;
        if (callback) this.flushed.push(callback);
        if (this.waiting) setImmediate(() => this.flush());
    }

    ping() {
    }

    poll(res) {
        if (this.closeInfo) return res.status(410).json(this.closeInfo);
        if (this.waiting) this.answer(Buffer.alloc(0));
        this.waiting = res;
        this.touch();
        res.on("close", () => {
            if (this.waiting !== res) return;
            this.waiting = null;
            clearTimeout(this.waitTimer);
        });
        if (this.queue.length) return this.flush();
        this.waitTimer = setTimeout(() => this.answer(Buffer.alloc(0)), POLL_WAIT);
    }

    flush() {
        if (!this.waiting || !this.queue.length) return;
        const body = Buffer.concat(this.queue);
        const callbacks = this.flushed;
        this.queue = [];
        this.flushed = [];
        this.bufferedAmount = 0;
        this.answer(body);
        for (const callback of callbacks) callback();
    }

    answer(body) {
        const res = this.waiting;
        this.waiting = null;
        clearTimeout(this.waitTimer);
        res.set({ "Content-Type": "application/octet-stream", "Cache-Control": "no-store", "X-Accel-Buffering": "no" });
        res.end(body);
    }

    receive(body) {
        if (this.readyState !== this.OPEN) return false;
        this.touch();
        for (let at = 0; Buffer.isBuffer(body) && at + HEADER <= body.length;) {
            const length = body.readUInt32LE(at);
            const text = body[at + 4] === TEXT;
            const payload = body.subarray(at + HEADER, at + HEADER + length);
            at += HEADER + length;
            this.emit("message", text ? payload.toString() : payload, !text);
        }
        return true;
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
        for (const callback of this.flushed) callback();
        this.queue = this.flushed = [];
        this.bufferedAmount = 0;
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
    socket.poll(res);
});

app.post("/:route/:id", express.raw({ type: () => true, limit: MAX_UPLOAD }), (req, res) => {
    const socket = sockets.get(req.params.id);
    if (!socket?.receive(req.body)) return res.status(410).json(socket?.closeInfo || LOST);
    res.sendStatus(204);
});

app.delete("/:route/:id", (req, res) => {
    sockets.get(req.params.id)?.close(1000, "");
    res.sendStatus(204);
});

module.exports = app;
