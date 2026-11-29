const LOST = { code: 1006, reason: "Connection lost" };

export const pollUrlFor = (webSocketUrl) => {
    const url = new URL(webSocketUrl);
    url.protocol = url.protocol === "wss:" ? "https:" : "http:";
    url.pathname = url.pathname.replace(/\/api\/ws\/stream$/, "/api/stream/poll");
    return url.toString();
};

export class PollSocket {
    constructor(url) {
        this.url = url;
        this.base = null;
        this.readyState = WebSocket.CONNECTING;
        this.outgoing = [];
        this.posting = false;
        this.receiving = new AbortController();
        this.onopen = this.onmessage = this.onclose = null;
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
        this.onopen?.();
        this.flush();
        this.receive();
    }

    async receive() {
        while (this.readyState === WebSocket.OPEN) {
            try {
                const response = await fetch(this.base, { cache: "no-store", signal: this.receiving.signal });
                if (response.status === 410) return this.finish(await response.json().catch(() => LOST));
                if (!response.ok) return this.finish(LOST);
                const data = await response.arrayBuffer();
                if (data.byteLength && this.readyState === WebSocket.OPEN) this.onmessage?.({ data });
            } catch {
                return this.finish(LOST);
            }
        }
    }

    send(bytes) {
        if (this.readyState !== WebSocket.OPEN) return;
        this.outgoing.push(bytes instanceof Uint8Array ? bytes : new Uint8Array(bytes));
        this.flush();
    }

    async flush() {
        if (this.posting || !this.outgoing.length || this.readyState !== WebSocket.OPEN) return;
        const chunks = this.outgoing;
        this.outgoing = [];
        const body = new Uint8Array(chunks.reduce((sum, chunk) => sum + chunk.length, 0));
        let at = 0;
        for (const chunk of chunks) {
            body.set(chunk, at);
            at += chunk.length;
        }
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
        this.onclose?.({ code, reason });
    }
}
