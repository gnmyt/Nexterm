const wsAuth = require("../middlewares/wsAuth");
const streamHook = require("../hooks/stream");
const SessionManager = require("../lib/SessionManager");
const { TRUST_CLOSE_CODE, TRUST_CLOSE_REASON } = require("../utils/hostTrust");
const { holdMessages } = require("../utils/streamRelay");

module.exports = async (ws, req) => {
    const releaseHeld = holdMessages(ws);
    const context = await wsAuth(ws, req);
    if (!context) return;
    if (context.isShared) return streamHook(ws, { ...context, releaseHeld });

    const { serverSession } = context;
    if (!serverSession) return ws.close(4007, "Session required");

    SessionManager.resume(serverSession.sessionId);
    const session = SessionManager.get(serverSession.sessionId);
    if (!session) {
        const failedReason = SessionManager.consumeFailedReason(serverSession.sessionId);
        if (failedReason) return ws.close(4017, failedReason);
        return ws.close(4007, "Session not found");
    }
    if (session.trustChallenge) return ws.close(TRUST_CLOSE_CODE, TRUST_CLOSE_REASON);
    if (!session.displayReady) {
        try {
            await SessionManager.waitForDisplayReady(serverSession.sessionId);
        } catch {
            if (SessionManager.get(serverSession.sessionId)?.trustChallenge)
                return ws.close(TRUST_CLOSE_CODE, TRUST_CLOSE_REASON);
            const failedReason = SessionManager.consumeFailedReason(serverSession.sessionId);
            if (failedReason) return ws.close(4017, failedReason);
            return ws.close(4014, "Display not prepared");
        }
    }

    const monitor = Number.parseInt(req.query?.monitor, 10);
    const pinnedMonitor = Number.isInteger(monitor) && monitor >= 0 ? monitor : null;

    await streamHook(ws, { ...context, pinnedMonitor, releaseHeld });
};
