const flatbuffers = require("flatbuffers");
const {
    MessageType,
    Envelope,
    EngineHelloAck,
    Ping,
    Pong,
    SessionOpen,
    SessionClose,
    SessionResize,
    ViewerAttach,
    ConnectionParam,
    ExecCommand,
    ExecBatch,
    ExecBatchCommand,
    PortCheck,
    PortCheckTarget,
    JumpHost,
    HttpFetch,
    HttpHeader,
    DisplayCapture,
    InjectInput,
    InputEvent,
    InputKind,
} = require("../generated/control_plane_generated");
const packageJson = require("../../../package.json");

const finishEnvelope = (builder, envOff) => {
    Envelope.finishEnvelopeBuffer(builder, envOff);
    return builder.asUint8Array();
};

const buildConnectionParams = (builder, params, vectorOwner = SessionOpen) => {
    const offsets = [];
    for (const [key, value] of Object.entries(params)) {
        if (value == null) continue;
        const kOff = builder.createString(key);
        const vOff = builder.createString(String(value));
        ConnectionParam.startConnectionParam(builder);
        ConnectionParam.addKey(builder, kOff);
        ConnectionParam.addValue(builder, vOff);
        offsets.push(ConnectionParam.endConnectionParam(builder));
    }
    return offsets.length > 0
        ? vectorOwner.createParamsVector(builder, offsets)
        : 0;
};

const buildJumpHostsVector = (builder, jumpHosts, vectorOwner = SessionOpen) => {
    if (!jumpHosts || jumpHosts.length === 0) return 0;
    const offsets = jumpHosts.map((jh) => {
        const hostOff = builder.createString(jh.host || "");
        const usernameOff = builder.createString(jh.username || "");
        const passwordOff = jh.password ? builder.createString(jh.password) : 0;
        const privateKeyOff = jh.privateKey ? builder.createString(jh.privateKey) : 0;
        const passphraseOff = jh.passphrase ? builder.createString(jh.passphrase) : 0;
        JumpHost.startJumpHost(builder);
        JumpHost.addHost(builder, hostOff);
        JumpHost.addPort(builder, jh.port || 22);
        JumpHost.addUsername(builder, usernameOff);
        if (passwordOff) JumpHost.addPassword(builder, passwordOff);
        if (privateKeyOff) JumpHost.addPrivateKey(builder, privateKeyOff);
        if (passphraseOff) JumpHost.addPassphrase(builder, passphraseOff);
        return JumpHost.endJumpHost(builder);
    });
    return vectorOwner.createJumpHostsVector(builder, offsets);
};

const buildEngineHelloAck = (accepted, reason) => {
    const builder = new flatbuffers.Builder(256);
    const versionOff = builder.createString(packageJson.version);
    const reasonOff = reason ? builder.createString(reason) : null;

    EngineHelloAck.startEngineHelloAck(builder);
    EngineHelloAck.addAccepted(builder, accepted);
    EngineHelloAck.addServerVersion(builder, versionOff);
    if (reasonOff !== null) EngineHelloAck.addReason(builder, reasonOff);
    const ackOff = EngineHelloAck.endEngineHelloAck(builder);

    Envelope.startEnvelope(builder);
    Envelope.addMsgType(builder, MessageType.EngineHelloAck);
    Envelope.addEngineHelloAck(builder, ackOff);
    return finishEnvelope(builder, Envelope.endEnvelope(builder));
};

const buildPong = (timestamp) => {
    const builder = new flatbuffers.Builder(64);
    const pongOff = Pong.createPong(builder, timestamp);

    Envelope.startEnvelope(builder);
    Envelope.addMsgType(builder, MessageType.Pong);
    Envelope.addPong(builder, pongOff);
    return finishEnvelope(builder, Envelope.endEnvelope(builder));
};

const buildPing = () => {
    const builder = new flatbuffers.Builder(64);
    Ping.startPing(builder);
    Ping.addTimestamp(builder, BigInt(Date.now()));
    const pingOff = Ping.endPing(builder);

    Envelope.startEnvelope(builder);
    Envelope.addMsgType(builder, MessageType.Ping);
    Envelope.addPing(builder, pingOff);
    return finishEnvelope(builder, Envelope.endEnvelope(builder));
};

const buildSessionOpen = (sessionId, sessionType, host, port, params, jumpHosts) => {
    const builder = new flatbuffers.Builder(512);
    const sidOff = builder.createString(sessionId);
    const hostOff = builder.createString(host);
    const paramsVecOff = buildConnectionParams(builder, params);
    const jumpHostsVecOff = buildJumpHostsVector(builder, jumpHosts);

    SessionOpen.startSessionOpen(builder);
    SessionOpen.addSessionId(builder, sidOff);
    SessionOpen.addSessionType(builder, sessionType);
    SessionOpen.addHost(builder, hostOff);
    SessionOpen.addPort(builder, port);
    if (paramsVecOff) SessionOpen.addParams(builder, paramsVecOff);
    if (jumpHostsVecOff) SessionOpen.addJumpHosts(builder, jumpHostsVecOff);
    const openOff = SessionOpen.endSessionOpen(builder);

    Envelope.startEnvelope(builder);
    Envelope.addMsgType(builder, MessageType.SessionOpen);
    Envelope.addSessionOpen(builder, openOff);
    return finishEnvelope(builder, Envelope.endEnvelope(builder));
};

const buildSessionClose = (sessionId) => {
    const builder = new flatbuffers.Builder(128);
    const sidOff = builder.createString(sessionId);

    SessionClose.startSessionClose(builder);
    SessionClose.addSessionId(builder, sidOff);
    const closeOff = SessionClose.endSessionClose(builder);

    Envelope.startEnvelope(builder);
    Envelope.addMsgType(builder, MessageType.SessionClose);
    Envelope.addSessionClose(builder, closeOff);
    return finishEnvelope(builder, Envelope.endEnvelope(builder));
};

const buildViewerAttach = (sessionId, { viewerId, canWrite, monitor = -1, isOwner = false }) => {
    const builder = new flatbuffers.Builder(192);
    const sidOff = builder.createString(sessionId);
    const viewerOff = builder.createString(viewerId);

    ViewerAttach.startViewerAttach(builder);
    ViewerAttach.addSessionId(builder, sidOff);
    ViewerAttach.addViewerId(builder, viewerOff);
    ViewerAttach.addCanWrite(builder, !!canWrite);
    ViewerAttach.addMonitor(builder, monitor);
    ViewerAttach.addIsOwner(builder, !!isOwner);
    const attachOff = ViewerAttach.endViewerAttach(builder);

    Envelope.startEnvelope(builder);
    Envelope.addMsgType(builder, MessageType.ViewerAttach);
    Envelope.addViewerAttach(builder, attachOff);
    return finishEnvelope(builder, Envelope.endEnvelope(builder));
};

const buildSessionResize = (sessionId, cols, rows) => {
    const builder = new flatbuffers.Builder(128);
    const sidOff = builder.createString(sessionId);

    SessionResize.startSessionResize(builder);
    SessionResize.addSessionId(builder, sidOff);
    SessionResize.addCols(builder, cols);
    SessionResize.addRows(builder, rows);
    const resizeOff = SessionResize.endSessionResize(builder);

    Envelope.startEnvelope(builder);
    Envelope.addMsgType(builder, MessageType.SessionResize);
    Envelope.addSessionResize(builder, resizeOff);
    return finishEnvelope(builder, Envelope.endEnvelope(builder));
};

const buildExecCommand = (requestId, host, port, params, command, jumpHosts) => {
    const builder = new flatbuffers.Builder(1024);
    const reqIdOff = builder.createString(requestId);
    const hostOff = builder.createString(host);
    const cmdOff = builder.createString(command);
    const paramsVecOff = buildConnectionParams(builder, params, ExecCommand);
    const jumpHostsVecOff = buildJumpHostsVector(builder, jumpHosts, ExecCommand);

    ExecCommand.startExecCommand(builder);
    ExecCommand.addRequestId(builder, reqIdOff);
    ExecCommand.addHost(builder, hostOff);
    ExecCommand.addPort(builder, port);
    if (paramsVecOff) ExecCommand.addParams(builder, paramsVecOff);
    ExecCommand.addCommand(builder, cmdOff);
    if (jumpHostsVecOff) ExecCommand.addJumpHosts(builder, jumpHostsVecOff);
    const execOff = ExecCommand.endExecCommand(builder);

    Envelope.startEnvelope(builder);
    Envelope.addMsgType(builder, MessageType.ExecCommand);
    Envelope.addExecCommand(builder, execOff);
    return finishEnvelope(builder, Envelope.endEnvelope(builder));
};

const buildExecBatch = (requestId, host, port, params, commands, jumpHosts) => {
    const builder = new flatbuffers.Builder(2048);
    const reqIdOff = builder.createString(requestId);
    const hostOff = builder.createString(host);

    const cmdOffsets = commands.map(({ id, command }) => {
        const idOff = builder.createString(String(id));
        const cmdOff = builder.createString(String(command));
        ExecBatchCommand.startExecBatchCommand(builder);
        ExecBatchCommand.addId(builder, idOff);
        ExecBatchCommand.addCommand(builder, cmdOff);
        return ExecBatchCommand.endExecBatchCommand(builder);
    });
    const cmdsVecOff = ExecBatch.createCommandsVector(builder, cmdOffsets);

    const paramsVecOff = buildConnectionParams(builder, params, ExecBatch);
    const jumpHostsVecOff = buildJumpHostsVector(builder, jumpHosts, ExecBatch);

    ExecBatch.startExecBatch(builder);
    ExecBatch.addRequestId(builder, reqIdOff);
    ExecBatch.addHost(builder, hostOff);
    ExecBatch.addPort(builder, port);
    if (paramsVecOff) ExecBatch.addParams(builder, paramsVecOff);
    ExecBatch.addCommands(builder, cmdsVecOff);
    if (jumpHostsVecOff) ExecBatch.addJumpHosts(builder, jumpHostsVecOff);
    const batchOff = ExecBatch.endExecBatch(builder);

    Envelope.startEnvelope(builder);
    Envelope.addMsgType(builder, MessageType.ExecBatch);
    Envelope.addExecBatch(builder, batchOff);
    return finishEnvelope(builder, Envelope.endEnvelope(builder));
};

const buildPortCheck = (requestId, targets, timeoutMs) => {
    const builder = new flatbuffers.Builder(512);
    const reqIdOff = builder.createString(requestId);

    const targetOffsets = targets.map(({ id, host, port }) => {
        const idOff = builder.createString(String(id));
        const hostOff = builder.createString(host);
        PortCheckTarget.startPortCheckTarget(builder);
        PortCheckTarget.addId(builder, idOff);
        PortCheckTarget.addHost(builder, hostOff);
        PortCheckTarget.addPort(builder, port);
        return PortCheckTarget.endPortCheckTarget(builder);
    });
    const targetsVecOff = PortCheck.createTargetsVector(builder, targetOffsets);

    PortCheck.startPortCheck(builder);
    PortCheck.addRequestId(builder, reqIdOff);
    PortCheck.addTargets(builder, targetsVecOff);
    PortCheck.addTimeoutMs(builder, timeoutMs);
    const pcOff = PortCheck.endPortCheck(builder);

    Envelope.startEnvelope(builder);
    Envelope.addMsgType(builder, MessageType.PortCheck);
    Envelope.addPortCheck(builder, pcOff);
    return finishEnvelope(builder, Envelope.endEnvelope(builder));
};

const buildHttpFetch = (requestId, method, url, headers = {}, body = null, timeoutMs = 30000, trust = null) => {
    const builder = new flatbuffers.Builder(1024);
    const reqIdOff = builder.createString(requestId);
    const methodOff = builder.createString(method);
    const urlOff = builder.createString(url);
    const bodyOff = body ? builder.createString(body) : 0;
    const trustModeOff = builder.createString(trust?.trust_mode || "pinned");
    const trustPinsOff = trust?.trust_pins ? builder.createString(trust.trust_pins) : 0;

    const headerEntries = Object.entries(headers);
    let headersVecOff = 0;
    if (headerEntries.length > 0) {
        const headerOffsets = headerEntries.map(([name, value]) => {
            const nameOff = builder.createString(name);
            const valueOff = builder.createString(String(value));
            return HttpHeader.createHttpHeader(builder, nameOff, valueOff);
        });
        headersVecOff = HttpFetch.createHeadersVector(builder, headerOffsets);
    }

    HttpFetch.startHttpFetch(builder);
    HttpFetch.addRequestId(builder, reqIdOff);
    HttpFetch.addMethod(builder, methodOff);
    HttpFetch.addUrl(builder, urlOff);
    if (headersVecOff) HttpFetch.addHeaders(builder, headersVecOff);
    if (bodyOff) HttpFetch.addBody(builder, bodyOff);
    HttpFetch.addTimeoutMs(builder, timeoutMs);
    HttpFetch.addTrustMode(builder, trustModeOff);
    if (trustPinsOff) HttpFetch.addTrustPins(builder, trustPinsOff);
    HttpFetch.addTrustCa(builder, trust?.trust_ca === "true");
    const fetchOff = HttpFetch.endHttpFetch(builder);

    Envelope.startEnvelope(builder);
    Envelope.addMsgType(builder, MessageType.HttpFetch);
    Envelope.addHttpFetch(builder, fetchOff);
    return finishEnvelope(builder, Envelope.endEnvelope(builder));
};

const buildDisplayCapture = (sessionId, requestId, { monitor = 0, pixels = true, cursor = true } = {}) => {
    const builder = new flatbuffers.Builder(192);
    const sidOff = builder.createString(sessionId);
    const requestOff = builder.createString(requestId);

    DisplayCapture.startDisplayCapture(builder);
    DisplayCapture.addSessionId(builder, sidOff);
    DisplayCapture.addRequestId(builder, requestOff);
    DisplayCapture.addMonitor(builder, monitor);
    DisplayCapture.addPixels(builder, !!pixels);
    DisplayCapture.addCursor(builder, !!cursor);
    const captureOff = DisplayCapture.endDisplayCapture(builder);

    Envelope.startEnvelope(builder);
    Envelope.addMsgType(builder, MessageType.DisplayCapture);
    Envelope.addDisplayCapture(builder, captureOff);
    return finishEnvelope(builder, Envelope.endEnvelope(builder));
};

const INPUT_KINDS = { key: InputKind.Key, pointer: InputKind.Pointer, button: InputKind.Button };

const buildInjectInput = (sessionId, { events = [], monitor = 0, clipboard = null, resize = null } = {}) => {
    const builder = new flatbuffers.Builder(256 + events.length * 48 + (clipboard ? clipboard.length * 3 : 0));
    const sidOff = builder.createString(sessionId);
    const clipboardOff = clipboard === null ? 0 : builder.createString(clipboard);
    const eventOffs = events.map((event) => InputEvent.createInputEvent(builder, INPUT_KINDS[event.kind], (event.keysym || 0) >>> 0,
        !!event.pressed, Math.round(event.x || 0), Math.round(event.y || 0), event.button || 0,
        Math.round(event.wheelX || 0), Math.round(event.wheelY || 0)));
    const eventsOff = InjectInput.createEventsVector(builder, eventOffs);

    InjectInput.startInjectInput(builder);
    InjectInput.addSessionId(builder, sidOff);
    InjectInput.addMonitor(builder, monitor);
    InjectInput.addEvents(builder, eventsOff);
    if (clipboardOff) InjectInput.addClipboard(builder, clipboardOff);
    if (resize) {
        InjectInput.addResizeWidth(builder, resize.width);
        InjectInput.addResizeHeight(builder, resize.height);
    }
    const injectOff = InjectInput.endInjectInput(builder);

    Envelope.startEnvelope(builder);
    Envelope.addMsgType(builder, MessageType.InjectInput);
    Envelope.addInjectInput(builder, injectOff);
    return finishEnvelope(builder, Envelope.endEnvelope(builder));
};

module.exports = {
    buildDisplayCapture,
    buildInjectInput,
    buildEngineHelloAck,
    buildPong,
    buildPing,
    buildSessionOpen,
    buildSessionClose,
    buildViewerAttach,
    buildSessionResize,
    buildExecCommand,
    buildExecBatch,
    buildPortCheck,
    buildHttpFetch,
};
