const { createBackpressuredSender } = require("./backpressure");

const MAX_HELD_BYTES = 1024 * 1024;

const holdMessages = (ws) => {
    const held = [];
    let heldBytes = 0;
    const onMessage = (data, isBinary) => {
        heldBytes += Array.isArray(data) ? data.reduce((sum, part) => sum + part.length, 0) : data.length;
        if (heldBytes > MAX_HELD_BYTES) {
            held.length = 0;
            ws.close(1009, "Too much data before the session was attached");
            return;
        }
        held.push([data, isBinary]);
    };
    ws.on("message", onMessage);
    return () => {
        ws.off("message", onMessage);
        return held;
    };
};

const relayStream = (ws, socket, { onClose, releaseHeld } = {}) => {
    const send = createBackpressuredSender(ws, socket);
    let closed = false;

    const finish = (reason) => {
        if (closed) return;
        closed = true;
        socket.destroy();
        onClose?.(reason);
    };

    socket.on("data", (chunk) => send(chunk, { binary: true }));
    socket.on("close", () => finish("engine closed the stream"));
    socket.on("error", (error) => finish(error.message));

    const forward = (data, isBinary) => {
        if (typeof data === "string" || isBinary === false || socket.destroyed) return;
        if (Array.isArray(data)) data.forEach((part) => socket.write(part));
        else socket.write(data);
    };
    for (const [data, isBinary] of releaseHeld?.() ?? []) forward(data, isBinary);
    ws.on("message", forward);
    ws.on("close", () => finish("viewer disconnected"));
    ws.on("error", () => finish("viewer connection failed"));
};

module.exports = { relayStream, holdMessages };
