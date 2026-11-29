const HEADER = 5;
const TEXT = 1;
const LOST = { code: 1006, reason: "Connection lost" };
const WEBSOCKET_OPEN_TIMEOUT = 6000;

let pollingPreferred = false;

const pollUrlFor = (webSocketUrl) => {
    const url = new URL(webSocketUrl);
    url.protocol = url.protocol === "wss:" ? "https:" : "http:";
    url.pathname = url.pathname.replace(/\/api\/ws\/([^/]+)$/, "/api/poll/$1");
    return url.toString();
};

const encoder = new TextEncoder();
const decoder = new TextDecoder();

class PollSocket {
    constructor(url) {
        this.url = url;
        this.base = null;
        this.binaryType = "blob";
        this.readyState = WebSocket.CONNECTING;
        this.outgoing = [];
        this.posting = false;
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
        this.onopen?.({ type: "open" });
        this.flush();
        this.receive();
    }

    async receive() {
        while (this.readyState === WebSocket.OPEN) {
            try {
                const response = await fetch(this.base, { cache: "no-store", signal: this.receiving.signal });
                if (response.status === 410) return this.finish(await response.json().catch(() => LOST));
                if (!response.ok) return this.finish(LOST);
                this.deliver(new Uint8Array(await response.arrayBuffer()));
            } catch {
                return this.finish(LOST);
            }
        }
    }

    deliver(body) {
        const view = new DataView(body.buffer, body.byteOffset, body.byteLength);
        for (let at = 0; at + HEADER <= body.length && this.readyState === WebSocket.OPEN;) {
            const length = view.getUint32(at, true);
            const payload = body.slice(at + HEADER, at + HEADER + length);
            const text = body[at + 4] === TEXT;
            at += HEADER + length;
            const data = text ? decoder.decode(payload) : this.binaryType === "arraybuffer" ? payload.buffer : new Blob([payload]);
            this.onmessage?.({ data });
        }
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

    async flush() {
        if (this.posting || !this.outgoing.length || this.readyState !== WebSocket.OPEN) return;
        const body = new Blob(this.outgoing);
        this.outgoing = [];
        this.posting = true;
        try {
            const response = await fetch(this.base, {
                method: "POST", body, cache: "no-store", headers: { "Content-Type": "application/octet-stream" },
            });
            if (response.status === 410) return this.finish(await response.json().catch(() => LOST));
            if (!response.ok) return this.finish(LOST);
        } catch {
            return this.finish(LOST);
        } finally {
            this.posting = false;
        }
        this.flush();
    }

    close() {
        if (this.readyState >= WebSocket.CLOSING) return;
        if (this.base) fetch(this.base, { method: "DELETE", keepalive: true }).catch(() => {});
        this.finish({ code: 1000, reason: "" });
    }

    finish({ code, reason }) {
        if (this.readyState === WebSocket.CLOSED) return;
        this.readyState = WebSocket.CLOSED;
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

    get readyState() {
        return this.inner.readyState;
    }

    get transport() {
        return this.inner instanceof PollSocket ? "polling" : "websocket";
    }

    attach(inner) {
        this.inner = inner;
        inner.binaryType = this.type;
        const polling = inner instanceof PollSocket;
        let opened = false;
        const fallBack = () => {
            if (opened || polling || this.closing || inner !== this.inner) return false;
            clearTimeout(this.openTimer);
            pollingPreferred = true;
            inner.onopen = inner.onmessage = inner.onclose = inner.onerror = null;
            inner.close();
            this.attach(new PollSocket(pollUrlFor(this.url)));
            return true;
        };
        this.openTimer = polling ? null : setTimeout(fallBack, WEBSOCKET_OPEN_TIMEOUT);
        inner.onopen = (event) => {
            opened = true;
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
