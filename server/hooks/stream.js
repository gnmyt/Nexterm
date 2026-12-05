const crypto = require("node:crypto");
const SessionManager = require("../lib/SessionManager");
const controlPlane = require("../lib/controlPlane/ControlPlaneServer");
const logger = require("../utils/logger");
const { TRUST_CLOSE_CODE, TRUST_CLOSE_REASON } = require("../utils/hostTrust");
const { buildParticipant, createWriteGuard } = require("../utils/sessionParticipant");
const { relayStream } = require("../utils/streamRelay");

const PERMISSION_CHECK_INTERVAL = 1000;
const PING_INTERVAL = 15000;
const SESSION_VERDICT_GRACE = 1000;

const viewers = new Map();

controlPlane.on("sessionActivity", ({ sessionId, viewers: reports }) => {
    for (const report of reports) {
        const viewer = viewers.get(report.viewerId);
        if (!viewer || viewer.sessionId !== sessionId) continue;
        if (report.input) SessionManager.updateActivity(sessionId);
        if (report.typing) SessionManager.markTyping(sessionId, viewer.ws);
        if (report.active) SessionManager.setActiveWs(sessionId, viewer.ws);
    }
});

const attachViewer = async (ws, sessionId, ctx, pinnedMonitor = null) => {
    const isShared = !!ctx.isShared;
    const canWrite = createWriteGuard(ctx, sessionId);

    if (SessionManager.getConnection(sessionId)?.type !== "stream") {
        ws.close(4014, "Session has no stream");
        return;
    }
    if (!controlPlane.hasEngine()) {
        ws.close(4014, "No engine connected");
        return;
    }

    const viewer = {
        viewerId: crypto.randomUUID(),
        canWrite: canWrite(),
        monitor: pinnedMonitor ?? -1,
        isOwner: !isShared,
    };

    let socket;
    try {
        socket = await controlPlane.attachViewer(sessionId, viewer);
    } catch (error) {
        logger.error("Failed to attach stream viewer", { sessionId, error: error.message });
        ws.close(4014, "Failed to join session");
        return;
    }

    if (ws.readyState !== ws.OPEN) {
        socket.destroy();
        return;
    }

    viewers.set(viewer.viewerId, { sessionId, ws });
    SessionManager.addWebSocket(sessionId, ws, isShared, buildParticipant(ctx));

    const permissionTimer = setInterval(() => {
        if (canWrite() === viewer.canWrite) return;
        viewer.canWrite = !viewer.canWrite;
        controlPlane.updateViewer(sessionId, viewer);
    }, PERMISSION_CHECK_INTERVAL);

    const pingTimer = setInterval(() => {
        if (ws.readyState === ws.OPEN) ws.ping();
    }, PING_INTERVAL);

    relayStream(ws, socket, {
        releaseHeld: ctx.releaseHeld,
        onClose: (reason) => {
            clearInterval(permissionTimer);
            clearInterval(pingTimer);
            viewers.delete(viewer.viewerId);
            const release = () => {
                SessionManager.removeWebSocket(sessionId, ws, isShared);
                try {
                    if (ws.readyState > 1) return;
                    if (SessionManager.isTrustPending(sessionId)) ws.close(TRUST_CLOSE_CODE, TRUST_CLOSE_REASON);
                    else ws.close(4014, reason);
                } catch {
                }
            };
            if (ws.readyState > 1) release();
            else setTimeout(release, SESSION_VERDICT_GRACE);
        },
    });
};

module.exports = async (ws, context) => {
    const sessionId = context.serverSession?.sessionId;
    if (!sessionId || !SessionManager.get(sessionId)) return ws.close(4014, "Session not found");

    return attachViewer(ws, sessionId, context, context.pinnedMonitor ?? null);
};
