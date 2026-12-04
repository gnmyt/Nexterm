const { updateAuditLogWithSessionDuration } = require("../controllers/audit");
const SessionManager = require("../lib/SessionManager");
const { buildParticipant, createWriteGuard } = require("../utils/sessionParticipant");
const { createBackpressuredSender } = require("../utils/backpressure");

const handleShared = (ws, ctx) => {
    const { serverSession } = ctx;
    const sessionId = serverSession.sessionId;
    const { dataSocket } = SessionManager.getConnection(sessionId) || {};
    if (!dataSocket || dataSocket.destroyed) return ws.close(4014, "Session not connected");

    const logs = SessionManager.getReplayBuffer(sessionId);
    if (logs && ws.readyState === ws.OPEN) ws.send(logs);

    const canWrite = createWriteGuard(ctx, sessionId);

    SessionManager.addWebSocket(sessionId, ws, true, buildParticipant(ctx));
    if (canWrite()) SessionManager.setActiveWs(sessionId, ws);

    const send = createBackpressuredSender(ws, dataSocket);
    const onData = (text) => { if (text !== "OK") send(text); };
    const onClose = () => ws.readyState === ws.OPEN && ws.close(4014, "Session ended");
    const onErr = () => ws.readyState === ws.OPEN && ws.close(4014, "Session error");

    dataSocket.on("data", onData);
    dataSocket.on("close", onClose);
    dataSocket.on("error", onErr);

    ws.on("message", (data) => {
        if (!canWrite() || dataSocket.destroyed) return;
        data = data.toString();
        if (data.startsWith("\x01")) {
            const [w, h] = data.substring(1).split(",").map(Number);
            if (!isNaN(w) && !isNaN(h) && SessionManager.isActiveWs(sessionId, ws)) dataSocket.write(`1:${w}:${h}:`);
            return;
        }
        if (SessionManager.isForeignTerminalReply(sessionId, ws, data)) return;
        SessionManager.setActiveWs(sessionId, ws);
        SessionManager.markTyping(sessionId, ws);
        dataSocket.write(`0:${Buffer.byteLength(data, "utf8")}:${data}`);
    });

    ws.on("close", () => {
        dataSocket.removeListener("data", onData);
        dataSocket.removeListener("close", onClose);
        dataSocket.removeListener("error", onErr);
        SessionManager.removeWebSocket(sessionId, ws, true);
    });
};

const setupHandler = (ws, dataSocket, sessionId, canWrite = () => true) => {
    ws.on("message", (data) => {
        if (dataSocket.destroyed || !canWrite()) return;
        data = data.toString();
        if (data.startsWith("\x01")) {
            const [w, h] = data.substring(1).split(",").map(Number);
            if (!isNaN(w) && !isNaN(h) && (!sessionId || SessionManager.isActiveWs(sessionId, ws))) {
                dataSocket.write(`1:${w}:${h}:`);
                if (sessionId) SessionManager.recordResize(sessionId, w, h);
            }
            return;
        }
        if (sessionId) {
            if (SessionManager.isForeignTerminalReply(sessionId, ws, data)) return;
            SessionManager.setActiveWs(sessionId, ws);
            SessionManager.markTyping(sessionId, ws);
        }
        dataSocket.write(`0:${Buffer.byteLength(data, "utf8")}:${data}`);
    });
};

module.exports = async (ws, context) => {
    if (context.isShared) return handleShared(ws, context);

    const { serverSession } = context;
    if (!serverSession) return ws.close(4007, "Session required");

    const conn = SessionManager.getConnection(serverSession.sessionId);
    if (!conn?.dataSocket) return ws.close(4014, "Session not connected");

    const { dataSocket, auditLogId } = conn;
    const startTime = Date.now();

    const logs = SessionManager.getReplayBuffer(serverSession.sessionId);
    if (logs && ws.readyState === ws.OPEN) ws.send(logs);

    const canWrite = createWriteGuard(context, serverSession.sessionId);
    SessionManager.addWebSocket(serverSession.sessionId, ws, false, buildParticipant(context));
    if (canWrite()) SessionManager.setActiveWs(serverSession.sessionId, ws);
    setupHandler(ws, dataSocket, serverSession.sessionId, canWrite);

    const send = createBackpressuredSender(ws, dataSocket);
    const onData = (text) => { if (text !== "OK") send(text); };
    dataSocket.on("data", onData);

    const onFirstResize = (data) => {
        data = data.toString();
        if (canWrite() && data.startsWith("\x01")) {
            const [w, h] = data.substring(1).split(",").map(Number);
            if (!isNaN(w) && !isNaN(h)) {
                dataSocket.write(`1:${w}:${h - 1}:`);
                setTimeout(() => dataSocket.write(`1:${w}:${h}:`), 50);
                ws.removeListener("message", onFirstResize);
            }
        }
    };
    ws.on("message", onFirstResize);

    ws.on("close", async () => {
        dataSocket.removeListener("data", onData);
        ws.removeListener("message", onFirstResize);
        SessionManager.removeWebSocket(serverSession.sessionId, ws);
        await updateAuditLogWithSessionDuration(auditLogId, startTime);
    });
};
