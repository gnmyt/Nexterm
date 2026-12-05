const HEADER = 5;
const TEXT = 1;
const HEARTBEAT = 2;
const CLOSE = 3;
const STREAM_FIRST_BYTE_TIMEOUT = 3000;
const STREAM_SILENCE_TIMEOUT = 25000;
const STREAM_MIN_LIFETIME = 60000;
const STREAM_CUT_LIMIT = 3;
const ACK_DELAY = 1000;
const LOST = { code: 1006, reason: "Connection lost" };
const WEBSOCKET_OPEN_TIMEOUT = 6000;
const CONNECTION_LIMIT = 6;
const MULTIPLEXED_POSTS = 8;

let pollingPreferred = false;
let streamingFailed = false;
let multiplexed = false;
let posting = 0;
const sockets = new Set();

new PerformanceObserver((list) => {
    for (const entry of list.getEntries()) {
        if (entry.name.includes("/api/poll/") && entry.nextHopProtocol) multiplexed = /^h[23]/.test(entry.nextHopProtocol);
    }
}).observe({ type: "resource", buffered: true });

const pollUrlFor = (webSocketUrl) => {
    const url = new URL(webSocketUrl);
    url.protocol = url.protocol === "wss:" ? "https:" : "http:";
    url.pathname = url.pathname.replace(/\/api\/ws\/([^/]+)$/, "/api/poll/$1");
    return url.toString();
};

const concat = (first, second) => {
    const joined = new Uint8Array(first.length + second.length);
    joined.set(first);
    joined.set(second, first.length);
    return joined;
};

const encoder = new TextEncoder();
const decoder = new TextDecoder();

class PollSocket {
    constructor(url) {
        this.url = url;
        this.base = null;
        this.binaryType = "blob";
        this.mode = "polling";
        this.readyState = WebSocket.CONNECTING;
        this.outgoing = [];
        this.posts = 0;
        this.sequence = 0;
        this.received = 0;
        this.acked = 0;
        this.cuts = 0;
        this.ackTimer = null;
        this.receiving = new AbortController();
        this.onopen = this.onmessage = this.onclose = this.onerror = null;
        this.open();
    }

    async open() {
        try {
            const response = await fetch(this.url, { method: "POST", cache: "no-store", signal: this.receiving.signal });
            if (!response.ok) return this.finish(LOST);
            const { id } = await response.json();
            const url = new URL(this.url);
            url.pathname = `${url.pathname}/${id}`;
            url.search = "";
            this.base = url.toString();
        } catch {
            return this.finish(LOST);
        }
        if (this.readyState !== WebSocket.CONNECTING) return;
        this.readyState = WebSocket.OPEN;
        sockets.add(this);
        this.onopen?.({ type: "open" });
        this.flush();
        this.receive();
    }

    async receive() {
        while (this.readyState === WebSocket.OPEN && !streamingFailed) {
            if (!await this.stream()) return;
        }
        while (this.readyState === WebSocket.OPEN) {
            try {
                const response = await fetch(`${this.base}?from=${this.received}`, { cache: "no-store", signal: this.receiving.signal });
                if (response.status === 410) return this.finish(await response.json().catch(() => LOST));
                if (!response.ok) return this.finish(LOST);
                this.deliver(new Uint8Array(await response.arrayBuffer()));
            } catch {
                return this.finish(LOST);
            }
        }
    }

    async stream() {
        const request = new AbortController();
        const opened = performance.now();
        let answered = false, flowing = false, silence;
        const wait = (limit) => {
            clearTimeout(silence);
            silence = setTimeout(() => request.abort(), limit);
        };
        wait(STREAM_FIRST_BYTE_TIMEOUT);
        try {
            const response = await fetch(`${this.base}?stream&from=${this.received}`, {
                cache: "no-store", signal: AbortSignal.any([this.receiving.signal, request.signal]),
            });
            if (response.status === 410) return this.finish(await response.json().catch(() => LOST));
            if (!response.ok) return this.finish(LOST);
            answered = true;
            const reader = response.body.getReader();
            let pending = new Uint8Array(0);
            for (;;) {
                const { done, value } = await reader.read();
                if (done) break;
                if (!flowing) {
                    flowing = true;
                    this.mode = "streaming";
                    this.acceptStream();
                }
                wait(STREAM_SILENCE_TIMEOUT);
                const body = pending.length ? concat(pending, value) : value;
                pending = body.subarray(this.deliver(body));
            }
        } catch {
        }
        clearTimeout(silence);
        if (this.readyState !== WebSocket.OPEN) return false;
        if (!answered && !request.signal.aborted) return this.finish(LOST);
        this.cuts = performance.now() - opened < STREAM_MIN_LIFETIME ? this.cuts + 1 : 0;
        if (!flowing || this.cuts >= STREAM_CUT_LIMIT) {
            this.mode = "polling";
            streamingFailed = true;
        }
        return true;
    }

    async acceptStream() {
        try {
            const response = await fetch(`${this.base}?stream`, { method: "POST", cache: "no-store" });
            if (!response.ok && response.status !== 410) this.finish(LOST);
        } catch {
            this.finish(LOST);
        }
    }

    deliver(body) {
        const view = new DataView(body.buffer, body.byteOffset, body.byteLength);
        let at = 0;
        while (at + HEADER <= body.length && this.readyState === WebSocket.OPEN) {
            const length = view.getUint32(at, true);
            if (at + HEADER + length > body.length) break;
            const payload = body.slice(at + HEADER, at + HEADER + length);
            const type = body[at + 4];
            at += HEADER + length;
            if (type === HEARTBEAT) continue;
            if (type === CLOSE) {
                this.finish(JSON.parse(decoder.decode(payload)));
                break;
            }
            this.received++;
            const data = type === TEXT ? decoder.decode(payload) : this.binaryType === "arraybuffer" ? payload.buffer : new Blob([payload]);
            this.onmessage?.({ data });
        }
        this.scheduleAck();
        return at;
    }

    scheduleAck() {
        if (this.ackTimer || this.mode !== "streaming" || this.received === this.acked) return;
        this.ackTimer = setTimeout(() => {
            this.ackTimer = null;
            if (this.readyState !== WebSocket.OPEN || this.received === this.acked) return;
            this.acked = this.received;
            fetch(`${this.base}?ack=${this.acked}`, { method: "POST", cache: "no-store" }).catch(() => {});
        }, ACK_DELAY);
    }

    send(data) {
        if (this.readyState !== WebSocket.OPEN) return;
        const text = typeof data === "string";
        const payload = text ? encoder.encode(data)
            : data instanceof ArrayBuffer ? new Uint8Array(data)
                : new Uint8Array(data.buffer, data.byteOffset, data.byteLength);
        const header = new Uint8Array(HEADER);
        new DataView(header.buffer).setUint32(0, payload.length, true);
        header[4] = text ? TEXT : 0;
        this.outgoing.push(header, payload);
        this.flush();
    }

    canPost() {
        if (!this.posts) return true;
        if (multiplexed) return this.posts < MULTIPLEXED_POSTS;
        return sockets.size + posting < CONNECTION_LIMIT - 1;
    }

    async flush() {
        if (!this.outgoing.length || this.readyState !== WebSocket.OPEN || !this.canPost()) return;
        const body = new Blob(this.outgoing);
        this.outgoing = [];
        this.posts++;
        posting++;
        try {
            this.acked = this.received;
            const response = await fetch(`${this.base}?seq=${this.sequence++}&ack=${this.acked}`, {
                method: "POST", body, cache: "no-store", headers: { "Content-Type": "application/octet-stream" },
            });
            if (response.status === 410) return this.finish(await response.json().catch(() => LOST));
            if (!response.ok) return this.finish(LOST);
        } catch {
            return this.finish(LOST);
        } finally {
            this.posts--;
            posting--;
        }
        for (const socket of sockets) socket.flush();
    }

    close() {
        if (this.readyState >= WebSocket.CLOSING) return;
        if (this.base) fetch(this.base, { method: "DELETE", keepalive: true }).catch(() => {});
        this.finish({ code: 1000, reason: "" });
    }

    finish({ code, reason }) {
        if (this.readyState === WebSocket.CLOSED) return;
        this.readyState = WebSocket.CLOSED;
        sockets.delete(this);
        clearTimeout(this.ackTimer);
        this.receiving.abort();
        this.outgoing = [];
        this.onclose?.({ code, reason, wasClean: code === 1000 });
    }
}

class Socket {
    constructor(url) {
        this.url = url;
        this.type = "blob";
        this.closing = false;
        this.onopen = this.onmessage = this.onclose = this.onerror = null;
        this.attach(pollingPreferred ? new PollSocket(pollUrlFor(url)) : new WebSocket(url));
    }

    get binaryType() {
        return this.type;
    }

    set binaryType(type) {
        this.type = type;
        this.inner.binaryType = type;
    }

    get OPEN() {
        return WebSocket.OPEN;
    }

    get readyState() {
        return this.inner.readyState;
    }

    get transport() {
        return this.inner instanceof PollSocket ? this.inner.mode : "websocket";
    }

    attach(inner, fallback = false) {
        this.inner = inner;
        inner.binaryType = this.type;
        const polling = inner instanceof PollSocket;
        let opened = false;
        const fallBack = () => {
            if (opened || polling || this.closing || inner !== this.inner) return false;
            clearTimeout(this.openTimer);
            inner.onopen = inner.onmessage = inner.onclose = inner.onerror = null;
            inner.close();
            this.attach(new PollSocket(pollUrlFor(this.url)), true);
            return true;
        };
        this.openTimer = polling ? null : setTimeout(fallBack, WEBSOCKET_OPEN_TIMEOUT);
        inner.onopen = (event) => {
            opened = true;
            if (fallback) pollingPreferred = true;
            clearTimeout(this.openTimer);
            this.onopen?.(event);
        };
        inner.onmessage = (event) => this.onmessage?.(event);
        inner.onerror = (event) => {
            if (!opened && !polling) return;
            this.onerror?.(event);
        };
        inner.onclose = (event) => {
            clearTimeout(this.openTimer);
            if (fallBack()) return;
            this.onclose?.(event);
        };
    }

    send(data) {
        this.inner.send(data);
    }

    close(code, reason) {
        this.closing = true;
        clearTimeout(this.openTimer);
        this.inner.close(code, reason);
    }
}

export const openSocket = (url) => new Socket(url);
