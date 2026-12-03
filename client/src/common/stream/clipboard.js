const SYNC_TIMEOUT = 1000;
const POLL_INTERVAL = 250;

const KEY_CTRL = 0xffe3;
const KEY_V = 0x0076;

const isMac = () => /Mac|iPhone|iPad/.test(navigator.platform || navigator.userAgent || "");

export const attachClipboard = ({ client, container, canWrite, isCtrlHeld, sendShortcut, onFiles, interceptPaste = true }) => {
    let sync = null;
    let pollTimer = null;
    let reading = false;
    let ctrlPressed = false;
    let detached = false;

    const send = (text) => {
        if (sync?.text === text) return sync;
        sync?.complete();

        let resolve;
        const current = { text, ready: false, pasteInFlight: false, promise: new Promise((done) => resolve = done) };
        current.complete = () => {
            if (current.ready) return;
            current.ready = true;
            clearTimeout(current.timeout);
            resolve();
        };
        current.timeout = setTimeout(current.complete, SYNC_TIMEOUT);
        sync = current;

        if (!text) current.complete();
        else if (!canWrite() || !client.sendClipboard(text)) {
            current.complete();
            sync = null;
        }
        return current;
    };

    client.callbacks.onClipboardAck = () => sync?.complete();
    client.callbacks.onClipboard = async (text) => {
        try {
            await navigator.clipboard.writeText(text);
        } catch (error) {
            console.warn("Clipboard write failed (requires HTTPS and browser permission):", error.message);
        }
    };

    const sendPasteShortcut = () => {
        if (ctrlPressed || isCtrlHeld?.()) {
            client.sendKey(1, KEY_V);
            client.sendKey(0, KEY_V);
            return;
        }
        sendShortcut([KEY_CTRL, KEY_V]);
    };

    const pasteText = (text) => {
        if (!text) return;
        const current = send(text);
        if (current.pasteInFlight) return;
        current.pasteInFlight = true;
        const paste = () => {
            if (sync === current && !detached) sendPasteShortcut();
            queueMicrotask(() => current.pasteInFlight = false);
        };
        if (current.ready) paste();
        else current.promise.then(paste);
    };

    const pasteFromLocalClipboard = async () => {
        let text = "";
        try {
            text = await navigator.clipboard.readText();
        } catch {
        }
        if (text) pasteText(text);
        else sendPasteShortcut();
    };

    const startPolling = (initial = "") => {
        if (detached) return;
        let cached = null;
        const offer = (text) => {
            if (send(text) === sync) cached = text;
        };
        offer(initial);
        pollTimer = setInterval(async () => {
            if (reading || document.hidden) return;
            reading = true;
            try {
                const text = await navigator.clipboard.readText();
                if (text !== cached) offer(text);
            } catch {
            } finally {
                reading = false;
            }
        }, POLL_INTERVAL);
    };

    (async () => {
        try {
            const status = await navigator.permissions.query({ name: "clipboard-read" });
            if (status.state === "denied") return;
        } catch {
        }
        try {
            startPolling(await navigator.clipboard.readText());
        } catch {
        }
    })();

    const isPasteKey = (event) => (event.ctrlKey || event.metaKey) && (event.key === "v" || event.key === "V");

    const onKeyDown = (event) => {
        if (event.key === "Control") ctrlPressed = true;
        if (!container.contains(event.target) || !interceptPaste || !isPasteKey(event)) return;
        event.stopImmediatePropagation();
        if (isMac() && event.ctrlKey && !event.metaKey) {
            event.preventDefault();
            if (!event.repeat) void pasteFromLocalClipboard();
        }
    };
    const onKeyUp = (event) => {
        if (event.key === "Control") ctrlPressed = false;
        if (container.contains(event.target) && interceptPaste && isPasteKey(event)) event.stopImmediatePropagation();
    };
    const onKeyPress = (event) => {
        if (container.contains(event.target) && interceptPaste && isPasteKey(event)) event.stopImmediatePropagation();
    };
    const onBlur = () => ctrlPressed = false;

    const onPaste = (event) => {
        if (!container.contains(event.target)) return;
        if (event.clipboardData?.files?.length > 0) {
            event.stopImmediatePropagation();
            event.preventDefault();
            onFiles?.(Array.from(event.clipboardData.files));
            return;
        }
        if (!interceptPaste) return;
        event.preventDefault();
        if (canWrite()) pasteText(event.clipboardData?.getData("text"));
    };

    document.addEventListener("keydown", onKeyDown, true);
    document.addEventListener("keyup", onKeyUp, true);
    document.addEventListener("keypress", onKeyPress, true);
    document.addEventListener("paste", onPaste, true);
    container.addEventListener("blur", onBlur, true);

    return () => {
        detached = true;
        document.removeEventListener("keydown", onKeyDown, true);
        document.removeEventListener("keyup", onKeyUp, true);
        document.removeEventListener("keypress", onKeyPress, true);
        document.removeEventListener("paste", onPaste, true);
        container.removeEventListener("blur", onBlur, true);
        clearInterval(pollTimer);
        sync?.complete();
        client.callbacks.onClipboard = client.callbacks.onClipboardAck = null;
    };
};
