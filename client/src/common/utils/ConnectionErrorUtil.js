export const STREAM_STATUS = Object.freeze({
    UPSTREAM_TIMEOUT: 0x0202,
    UPSTREAM_NOT_FOUND: 0x0207,
    UPSTREAM_UNAVAILABLE: 0x0208,
    SESSION_CONFLICT: 0x0209,
    SESSION_TIMEOUT: 0x020A,
    SESSION_CLOSED: 0x020B,
});

const SESSION_ENDED_CODES = new Set([1000, 4016]);
const SESSION_GONE_CODES = new Set([4007, 4014]);
const CONNECTION_LOST = "Connection lost";
const REMOTE_END_REASON = "Session ended";

export const classifySessionClose = (code, reason) => {
    if (SESSION_ENDED_CODES.has(code)) return { ended: true, byRemote: reason === REMOTE_END_REASON, reason: null };
    const described = code >= 4000 && !SESSION_GONE_CODES.has(code) && reason;
    return { ended: false, reason: described ? reason : CONNECTION_LOST };
};

const RDP_TERMINAL_STATUSES = new Set([
    STREAM_STATUS.SESSION_CONFLICT,
    STREAM_STATUS.SESSION_TIMEOUT,
    STREAM_STATUS.SESSION_CLOSED,
]);

const normalizeStatusCode = (statusCode) => {
    if (typeof statusCode === "number") return Number.isFinite(statusCode) ? statusCode : null;
    if (typeof statusCode !== "string" || !statusCode.trim()) return null;
    const parsed = Number(statusCode);
    return Number.isFinite(parsed) ? parsed : null;
};

const normalizeProtocol = (protocol) => String(protocol || "").trim().toLowerCase();

const isRdpServerDisconnectMessage = (message) => [
    "disconnected by other connection",
    "forcibly disconnected",
    "logged off",
    "session time limit exceeded",
    "manually disconnected",
    "manually logged off",
].some(fragment => message.includes(fragment));

const isRdpUserEnd = ({ protocol, rawMessage }) => {
    const message = String(rawMessage || "").toLowerCase();
    return normalizeProtocol(protocol) === "rdp"
        && (message.includes("manually disconnected") || message.includes("manually logged off"));
};

export const shouldAutoReconnect = ({ protocol, statusCode, rawMessage }) => {
    if (normalizeProtocol(protocol) !== "rdp") return true;

    const code = normalizeStatusCode(statusCode);
    if (RDP_TERMINAL_STATUSES.has(code)) return false;

    return !isRdpServerDisconnectMessage(String(rawMessage || "").toLowerCase());
};

export const mapConnectionError = (rawMessage, t, statusCode = null, protocol = null) => {
    const cleaned = String(rawMessage || "").replace(/^error:\s*/i, "").trim();
    const msg = cleaned.toLowerCase();
    const code = normalizeStatusCode(statusCode);
    const isRdp = normalizeProtocol(protocol) === "rdp";

    if (isRdp && code === STREAM_STATUS.SESSION_CONFLICT) {
        return t("common.errors.connection.rdpSessionConflict");
    }
    if (isRdp && code === STREAM_STATUS.SESSION_TIMEOUT) {
        return t("common.errors.connection.rdpSessionTimeout");
    }
    if (isRdp && code === STREAM_STATUS.SESSION_CLOSED) {
        return t("common.errors.connection.rdpSessionClosed");
    }
    if (isRdp && msg.includes("disconnected by other connection")) {
        return t("common.errors.connection.rdpSessionConflict");
    }
    if (isRdp && (msg.includes("idle session time limit") || msg.includes("active session time limit"))) {
        return t("common.errors.connection.rdpSessionTimeout");
    }
    if (isRdp && isRdpServerDisconnectMessage(msg)) {
        return t("common.errors.connection.rdpSessionClosed");
    }
    if (!cleaned) return t("common.errors.connection.failed");
    if (msg === CONNECTION_LOST.toLowerCase()) return t("common.errors.connection.interrupted");
    if (msg.includes("connection not available") || msg.includes("not available")) {
        return t("common.errors.connection.hostUnreachable");
    }
    if (msg.includes("no route to host") || msg.includes("unreachable")) {
        return t("common.errors.connection.hostUnreachable");
    }
    if (msg.includes("connection refused") || msg.includes("refused")) {
        return t("common.errors.connection.refused");
    }
    if (msg.includes("timeout") || msg.includes("timed out")) {
        return t("common.errors.connection.timeout");
    }
    if (msg.includes("authentication") || msg.includes("auth")) {
        return t("common.errors.connection.authenticationFailed");
    }
    if (msg.includes("permission denied")) {
        return t("common.errors.connection.permissionDenied");
    }
    if (msg.includes("aborted") || msg.includes("see logs")) {
        return t("common.errors.connection.hostUnreachable");
    }

    return cleaned.replace(/\(see logs\)/gi, "").trim() || t("common.errors.connection.failed");
};

export const classifyConnectionError = ({ rawMessage, statusCode = null, protocol = null, t }) => ({
    message: mapConnectionError(rawMessage, t, statusCode, protocol),
    autoReconnect: shouldAutoReconnect({ protocol, statusCode, rawMessage }),
    endedByUser: isRdpUserEnd({ protocol, rawMessage }),
});
