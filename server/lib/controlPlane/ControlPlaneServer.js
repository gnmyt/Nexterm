const net = require("node:net");
const fs = require("node:fs");
const path = require("node:path");
const { pipeline } = require("node:stream");
const tls = require("node:tls");
const { EventEmitter } = require("node:events");
const flatbuffers = require("flatbuffers");
const {
    MessageType,
    Envelope,
} = require("../generated/control_plane_generated");
const {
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
    buildDisplayCapture,
    buildInjectInput,
} = require("./messageBuilders");
const logger = require("../../utils/logger");
const packageJson = require("../../../package.json");
const { findByToken, updateLastConnected } = require("../../controllers/engine");
const { sendFrame, createFrameParser } = require("./frameProtocol");
const { RECORDINGS_DIR, ensureRecordingsDir, compressRecording, getRecordingPath } = require("../../utils/recordingService");
const AuditLog = require("../../models/AuditLog");
const { UntrustedHostError } = require("../../utils/hostTrust");

const readPeer = (peer) => peer ? {
    kind: peer.kind(),
    host: peer.host(),
    port: peer.port(),
    algorithm: peer.algorithm(),
    fingerprint: peer.fingerprint(),
    raw: peer.raw(),
    subject: peer.subject(),
    issuer: peer.issuer(),
} : null;

const SESSION_TIMEOUT = 30000;
const PORT_CHECK_RESPONSE_MARGIN = 15000;
const DATA_CONNECTION_TIMEOUT = 30000;
const STREAM_RECORDING_TYPE = "nxrec";

class ControlPlaneServer extends EventEmitter {
    constructor() {
        super();
        this.port = Number.parseInt(process.env.CONTROL_PLANE_PORT, 10) || 7800;
        this.host = process.env.CONTROL_PLANE_HOST || "127.0.0.1";
        this.requireTls = process.env.CONTROL_PLANE_REQUIRE_TLS === "true";
        this.server = null;
        this._engines = new Map();
        this._dataConnections = new Map();
        this._pending = new Map();
        this._sessionEngineMap = new Map();
        this._pingInterval = null;
        this._tlsContext = null;
        this._recordingMeta = new Map();
        this._trustFailures = new Map();
    }

    setTlsContext(tlsOptions) {
        this._tlsContext = tls.createSecureContext(tlsOptions);
    }

    start() {
        return new Promise((resolve, reject) => {
            this.server = net.createServer({ noDelay: true }, (rawSocket) => this._handleRawConnection(rawSocket));
            this.server.on("error", (err) => {
                logger.error("Control plane server error", { error: err.message });
                reject(err);
            });
            this.server.listen(this.port, this.host, () => {
                logger.system(`Control plane server listening on ${this.host}:${this.port}`);
                this._startPingLoop();
                resolve();
            });
        });
    }

    stop() {
        if (this._pingInterval) {
            clearInterval(this._pingInterval);
            this._pingInterval = null;
        }

        for (const [, sockets] of this._dataConnections) {
            for (const socket of sockets) socket.destroy();
        }
        this._dataConnections.clear();

        this._rejectAllPending("Server stopping");

        for (const [, engine] of this._engines) {
            engine.socket.destroy();
        }
        this._engines.clear();

        if (this.server) {
            this.server.close();
            this.server = null;
        }

        logger.system("Control plane server stopped");
    }

    openSession(sessionId, sessionType, host, port, params = {}, jumpHosts = [], engineId = null) {
        const engine = this._resolveEngine(engineId);
        if (!engine) return Promise.reject(new Error("No engine connected"));

        const resolvedEngineId = engineId ? String(engineId) : this._getDefaultEngineId();
        if (resolvedEngineId) this._sessionEngineMap.set(sessionId, resolvedEngineId);

        return this._createPendingRequest(sessionId, (result) => {
            if (!result.success) this._sessionEngineMap.delete(sessionId);
        }, () => {
            this._sendFrame(engine.socket, buildSessionOpen(sessionId, sessionType, host, port, params, jumpHosts));
        }, engine.engineId);
    }

    closeSession(sessionId, engineId = null) {
        const engine = this._resolveEngineForSession(sessionId, engineId);
        if (!engine) return;
        this._sendFrame(engine.socket, buildSessionClose(sessionId));
        this._sessionEngineMap.delete(sessionId);
    }

    closeSessionAndWait(sessionId, engineId = null, timeoutMs = 5000) {
        if (!engineId && !this._sessionEngineMap.has(sessionId)) return Promise.resolve(false);
        const engine = this._resolveEngineForSession(sessionId, engineId);
        if (!engine) return Promise.resolve(false);

        return new Promise((resolve) => {
            let timeout = null;
            const finish = (closed) => {
                this.off("sessionClosed", handleClosed);
                if (timeout) clearTimeout(timeout);
                resolve(closed);
            };
            const handleClosed = (event) => {
                if (event.sessionId === sessionId) finish(true);
            };

            this.on("sessionClosed", handleClosed);
            this._sendFrame(engine.socket, buildSessionClose(sessionId));
            this._sessionEngineMap.delete(sessionId);
            timeout = setTimeout(() => finish(false), timeoutMs);
        });
    }

    attachViewer(sessionId, viewer, engineId = null) {
        const engine = this._resolveEngineForSession(sessionId, engineId);
        if (!engine) return Promise.reject(new Error("No engine connected"));

        return this._createPendingRequest(`viewer:${viewer.viewerId}`, null, () => {
            this._sendFrame(engine.socket, buildViewerAttach(sessionId, viewer));
        }, engine.engineId);
    }

    updateViewer(sessionId, viewer, engineId = null) {
        const engine = this._resolveEngineForSession(sessionId, engineId);
        if (engine) this._sendFrame(engine.socket, buildViewerAttach(sessionId, viewer));
    }

    captureDisplay(sessionId, options = {}, engineId = null) {
        const engine = this._resolveEngineForSession(sessionId, engineId);
        if (!engine) return Promise.reject(new Error("No engine connected"));

        const requestId = `capture-${Date.now()}-${Math.random().toString(36).substring(2, 10)}`;
        return this._createPendingRequest(requestId, null, () => {
            this._sendFrame(engine.socket, buildDisplayCapture(sessionId, requestId, options));
        }, engine.engineId).then((result) => {
            if (result.error) throw new Error(result.error);
            return result;
        });
    }

    injectInput(sessionId, input, engineId = null) {
        const engine = this._resolveEngineForSession(sessionId, engineId);
        if (!engine) throw new Error("No engine connected");
        this._sendFrame(engine.socket, buildInjectInput(sessionId, input));
    }

    sendSessionResize(sessionId, cols, rows, engineId = null) {
        const engine = this._resolveEngineForSession(sessionId, engineId);
        if (!engine) return;
        this._sendFrame(engine.socket, buildSessionResize(sessionId, cols, rows));
    }

    execCommand(host, port, params, command, jumpHosts = [], engineId = null) {
        const engine = this._resolveEngine(engineId);
        if (!engine) return Promise.reject(new Error("No engine connected"));

        const requestId = `exec-${Date.now()}-${Math.random().toString(36).substring(2, 10)}`;
        return this._createPendingRequest(requestId, null, () => {
            this._sendFrame(engine.socket, buildExecCommand(requestId, host, port, params, command, jumpHosts));
        }, engine.engineId);
    }

    execCommandBatch(host, port, params, commands, jumpHosts = [], engineId = null) {
        const engine = this._resolveEngine(engineId);
        if (!engine) return Promise.reject(new Error("No engine connected"));
        if (!Array.isArray(commands) || commands.length === 0) {
            return Promise.resolve({ success: true, errorMessage: null, results: [] });
        }

        const requestId = `execbatch-${Date.now()}-${Math.random().toString(36).substring(2, 10)}`;
        return this._createPendingRequest(requestId, null, () => {
            this._sendFrame(engine.socket, buildExecBatch(requestId, host, port, params, commands, jumpHosts));
        }, engine.engineId);
    }

    portCheck(targets, timeoutMs = 2000, engineId = null) {
        const engine = this._resolveEngine(engineId);
        if (!engine) return Promise.reject(new Error("No engine connected"));

        const requestId = `portcheck-${Date.now()}-${Math.random().toString(36).substring(2, 10)}`;
        return this._createPendingRequest(requestId, null, () => {
            this._sendFrame(engine.socket, buildPortCheck(requestId, targets, timeoutMs));
        }, engine.engineId, timeoutMs + PORT_CHECK_RESPONSE_MARGIN);
    }

    httpFetch(method, url, headers = {}, body = null, timeoutMs = 30000, trust = null, engineId = null) {
        const engine = this._resolveEngine(engineId);
        if (!engine) return Promise.reject(new Error("No engine connected"));

        const requestId = `fetch-${Date.now()}-${Math.random().toString(36).substring(2, 10)}`;
        return this._createPendingRequest(requestId, null, () => {
            this._sendFrame(engine.socket, buildHttpFetch(requestId, method, url, headers, body, timeoutMs, trust));
        }, engine.engineId);
    }

    _markTrustFailure(sessionId) {
        clearTimeout(this._trustFailures.get(sessionId));
        const timeout = setTimeout(() => this._trustFailures.delete(sessionId), 10000);
        timeout.unref?.();
        this._trustFailures.set(sessionId, timeout);
    }

    isTrustFailure(sessionId) {
        return this._trustFailures.has(sessionId);
    }

    clearTrustFailure(sessionId) {
        clearTimeout(this._trustFailures.get(sessionId));
        this._trustFailures.delete(sessionId);
    }

    hasEngine() {
        return this._engines.size > 0;
    }

    registerRecordingSession(sessionId, auditLogId) {
        this._recordingMeta.set(sessionId, auditLogId);
    }

    waitForDataConnection(sessionId) {
        return new Promise((resolve, reject) => {
            const timeout = setTimeout(() => {
                this.removeListener("dataConnectionReady", handler);
                reject(new Error("Data connection timeout"));
            }, DATA_CONNECTION_TIMEOUT);

            const handler = ({ sessionId: sid, socket }) => {
                if (sid !== sessionId) return;
                clearTimeout(timeout);
                this.removeListener("dataConnectionReady", handler);
                resolve(socket);
            };
            this.on("dataConnectionReady", handler);
        });
    }

    getEngineInfo(engineId) {
        return this._engines.get(String(engineId)) || null;
    }

    disconnectEngine(engineId) {
        const key = String(engineId);
        const engine = this._engines.get(key);
        if (!engine) return false;
        engine.socket.destroy();
        this._engines.delete(key);
        return true;
    }

    _createPendingRequest(key, onResult, onSend, ownerEngineId = null, timeoutMs = SESSION_TIMEOUT) {
        return new Promise((resolve, reject) => {
            const timeout = setTimeout(() => {
                this._pending.delete(key);
                reject(new Error("Request timeout"));
            }, timeoutMs);

            this._pending.set(key, { resolve, reject, timeout, onResult, ownerEngineId });
            onSend();
        });
    }

    _pendingOwnedBy(entry, respondingEngineId) {
        if (!entry.ownerEngineId || respondingEngineId == null) return true;
        if (entry.ownerEngineId === respondingEngineId) return true;
        logger.warn(`Control plane: engine ${respondingEngineId} tried to answer a request owned by ${entry.ownerEngineId}`);
        return false;
    }

    _resolvePending(key, result, respondingEngineId) {
        const entry = this._pending.get(key);
        if (!entry) return false;
        if (!this._pendingOwnedBy(entry, respondingEngineId)) return false;
        clearTimeout(entry.timeout);
        this._pending.delete(key);
        entry.onResult?.(result);
        entry.resolve(result);
        return true;
    }

    _rejectPending(key, error, respondingEngineId) {
        const entry = this._pending.get(key);
        if (!entry) return false;
        if (!this._pendingOwnedBy(entry, respondingEngineId)) return false;
        clearTimeout(entry.timeout);
        this._pending.delete(key);
        entry.reject(error);
        return true;
    }

    _rejectAllPending(message) {
        const err = new Error(message);
        for (const [, entry] of this._pending) {
            clearTimeout(entry.timeout);
            entry.reject(err);
        }
        this._pending.clear();
    }

    _resolveEngine(engineId) {
        return engineId
            ? this._engines.get(String(engineId))
            : this._getDefaultEngine();
    }

    _resolveEngineForSession(sessionId, engineId) {
        const resolvedId = engineId ? String(engineId) : this._sessionEngineMap.get(sessionId);
        return resolvedId ? this._engines.get(resolvedId) : this._getDefaultEngine();
    }

    _handleRawConnection(rawSocket) {
        const remoteAddr = `${rawSocket.remoteAddress}:${rawSocket.remotePort}`;

        rawSocket.once("readable", () => {
            const chunk = rawSocket.read(1);
            if (!chunk || chunk.length === 0) {
                rawSocket.destroy();
                return;
            }

            rawSocket.unshift(chunk);

            if (chunk[0] === 0x16 && this._tlsContext) { // 0x16 = TLS handshake
                const tlsSocket = new tls.TLSSocket(rawSocket, {
                    secureContext: this._tlsContext,
                    isServer: true,
                });
                tlsSocket._encrypted = true;
                tlsSocket.on("secure", () => {
                    this._handleConnection(tlsSocket);
                });
                tlsSocket.on("error", (err) => {
                    logger.debug(`Control plane: TLS error from ${remoteAddr}: ${err.message}`);
                    tlsSocket.destroy();
                });
            } else {
                const isLoopback = rawSocket.remoteAddress === "127.0.0.1" ||
                    rawSocket.remoteAddress === "::1" ||
                    rawSocket.remoteAddress === "::ffff:127.0.0.1";
                if (this.requireTls || (this._tlsContext && !isLoopback)) {
                    logger.warn(`Control plane: rejecting plaintext connection from ${remoteAddr} (TLS required)`);
                    rawSocket.destroy();
                    return;
                }
                rawSocket._encrypted = false;
                this._handleConnection(rawSocket);
            }
        });

        rawSocket.on("error", (err) => {
            logger.debug(`Control plane: raw socket error from ${remoteAddr}: ${err.message}`);
        });
    }

    _handleConnection(socket) {
        const remoteAddr = `${socket.remoteAddress}:${socket.remotePort}`;
        let identified = false;

        const handshakeTimer = setTimeout(() => {
            if (!identified) {
                logger.warn(`Control plane: handshake timeout from ${remoteAddr}`);
                socket.destroy();
            }
        }, 15000);
        handshakeTimer.unref?.();

        const frameParser = createFrameParser(
            (payload) => {
                const bb = new flatbuffers.ByteBuffer(new Uint8Array(payload));
                const envelope = Envelope.getRootAsEnvelope(bb);
                const msgType = envelope.msgType();

                if (identified) {
                    this._handleControlMessage(socket, envelope, msgType);
                    return;
                }

                identified = true;
                clearTimeout(handshakeTimer);
                if (msgType === MessageType.EngineHello) {
                    this._handleEngineHello(socket, envelope, remoteAddr);
                } else if (msgType === MessageType.ConnectionReady) {
                    socket.removeListener("data", onData);
                    this._handleConnectionReady(socket, envelope, remoteAddr, frameParser.drain());
                } else if (msgType === MessageType.RecordingUpload) {
                    socket.removeListener("data", onData);
                    this._handleRecordingUpload(socket, envelope, remoteAddr, frameParser.drain());
                } else {
                    logger.warn(`Control plane: unexpected first message type ${msgType} from ${remoteAddr}`);
                    socket.removeListener("data", onData);
                    socket.destroy();
                }
            },
            (reason) => {
                logger.error(`Control plane: protocol error from ${remoteAddr}: ${reason}`);
                clearTimeout(handshakeTimer);
                socket.destroy();
            }
        );

        const onData = (data) => frameParser(data);

        socket.on("data", onData);
        socket.on("error", (err) => {
            logger.debug(`Control plane: socket error from ${remoteAddr}: ${err.message}`);
        });
        socket.on("close", () => this._handleDisconnect(socket));
    }

    async _handleEngineHello(socket, envelope, remoteAddr) {
        const hello = envelope.engineHello();
        if (!hello) {
            socket.destroy();
            return;
        }

        const version = hello.version();
        const registrationToken = hello.registrationToken();

        if (!registrationToken) {
            this._sendFrame(socket, buildEngineHelloAck(false, "Missing registration token"));
            socket.destroy();
            return;
        }

        if (version !== packageJson.version) {
            const reason = `Engine version ${version || "unknown"} does not match server version ${packageJson.version}`;
            logger.warn(`Control plane: rejected engine from ${remoteAddr}: ${reason}`);
            this._sendFrame(socket, buildEngineHelloAck(false, reason));
            socket.destroy();
            return;
        }

        const engineRecord = await findByToken(registrationToken);
        if (!engineRecord) {
            logger.warn(`Control plane: invalid registration token from ${remoteAddr}`);
            this._sendFrame(socket, buildEngineHelloAck(false, "Invalid registration token"));
            socket.destroy();
            return;
        }

        const dbEngineId = String(engineRecord.id);
        logger.system(`Engine connected: id=${dbEngineId} name=${engineRecord.name} version=${version} from ${remoteAddr}${socket._encrypted ? " (TLS)" : ""}`);

        this._engines.set(dbEngineId, {
            socket,
            engineId: dbEngineId,
            version,
            remoteAddr,
            remoteHost: socket.remoteAddress,
            connectedAt: Date.now(),
            lastPong: Date.now(),
            encrypted: !!socket._encrypted,
        });

        await updateLastConnected(engineRecord.id);
        this._sendFrame(socket, buildEngineHelloAck(true));
        this.emit("engineConnected", { engineId: dbEngineId, version, remoteAddr });
    }

    _handleConnectionReady(socket, envelope, remoteAddr, residualBuf) {
        const ready = envelope.connectionReady();
        if (!ready) {
            socket.destroy();
            return;
        }

        const sessionId = ready.sessionId();

        socket.pause();
        const resumeForConsumer = (event) => {
            if (event !== "data") return;
            socket.removeListener("newListener", resumeForConsumer);
            process.nextTick(() => socket.resume());
        };
        socket.on("newListener", resumeForConsumer);

        const ownerEngineId = this._sessionEngineMap.get(sessionId);
        const ownerEngine = ownerEngineId ? this._engines.get(ownerEngineId) : null;
        if (!ownerEngine || ownerEngine.remoteHost !== socket.remoteAddress) {
            logger.warn(`Control plane: rejecting data connection for session ${sessionId} from ${remoteAddr} (no matching owner engine)`);
            socket.destroy();
            return;
        }

        logger.info(`Data connection ready for session ${sessionId} from ${remoteAddr}`);

        if (!this._dataConnections.has(sessionId)) {
            this._dataConnections.set(sessionId, new Set());
        }
        const sockets = this._dataConnections.get(sessionId);
        sockets.add(socket);

        socket.on("close", () => {
            sockets.delete(socket);
            if (sockets.size === 0) this._dataConnections.delete(sessionId);
            this.emit("dataConnectionClosed", { sessionId });
        });

        const viewerId = ready.connectionId();
        if (!viewerId) {
            this.emit("dataConnectionReady", { sessionId, socket });
        } else if (!this._resolvePending(`viewer:${viewerId}`, socket)) {
            logger.warn(`Control plane: no viewer is waiting for data connection ${viewerId} of session ${sessionId}`);
            socket.destroy();
            return;
        }

        if (residualBuf && residualBuf.length > 0) {
            socket.unshift(residualBuf);
        }
    }

    _handleRecordingUpload(socket, envelope, remoteAddr, residualBuf) {
        const upload = envelope.recordingUpload();
        if (!upload) { socket.destroy(); return; }

        const sessionId = upload.sessionId();
        const fileSize = Number(upload.fileSize());
        const auditLogId = this._recordingMeta.get(sessionId);

        if (!auditLogId) {
            logger.warn(`Recording upload for unknown session ${sessionId}, discarding`);
            socket.destroy();
            return;
        }

        if (!Number.isInteger(auditLogId) || auditLogId <= 0) {
            logger.warn(`Recording upload for session ${sessionId} has invalid auditLogId, discarding`);
            socket.destroy();
            return;
        }

        if (!this._isKnownEngineAddress(socket.remoteAddress)) {
            logger.warn(`Recording upload for session ${sessionId} from untrusted ${remoteAddr}, discarding`);
            socket.destroy();
            return;
        }

        const MAX_RECORDING_BYTES = 512 * 1024 * 1024;
        const sizeLimit = Number.isFinite(fileSize) && fileSize > 0
            ? Math.min(fileSize, MAX_RECORDING_BYTES)
            : MAX_RECORDING_BYTES;

        logger.info(`Recording upload: session=${sessionId} auditLog=${auditLogId} size=${fileSize}`);
        ensureRecordingsDir();
        const rawPath = path.join(RECORDINGS_DIR, String(auditLogId));

        if (residualBuf?.length > 0) socket.unshift(residualBuf);

        let received = 0;
        socket.on("data", (chunk) => {
            received += chunk.length;
            if (received > sizeLimit) {
                logger.warn(`Recording upload for session ${sessionId} exceeded ${sizeLimit} bytes, aborting`);
                socket.destroy();
            }
        });

        pipeline(socket, fs.createWriteStream(rawPath), async (err) => {
            if (err) {
                logger.error("Recording upload failed", { sessionId, error: err.message });
                try { fs.unlinkSync(rawPath); } catch {}
                return;
            }

            try {
                await compressRecording(rawPath, getRecordingPath(auditLogId, STREAM_RECORDING_TYPE, true));
                const log = await AuditLog.findByPk(auditLogId);
                if (log) {
                    await AuditLog.update(
                        { details: { ...log.details, hasRecording: true, recordingType: STREAM_RECORDING_TYPE } },
                        { where: { id: auditLogId } }
                    );
                }
                this._recordingMeta.delete(sessionId);
                logger.info(`Recording finalized: session=${sessionId}`);
            } catch (finalizeErr) {
                logger.error("Failed to finalize recording", { sessionId, error: finalizeErr.message });
                try { fs.unlinkSync(rawPath); } catch {}
            }
        });
    }

    _handleControlMessage(socket, envelope, msgType) {
        const respondingEngineId = this._findEngineId(socket);
        switch (msgType) {
            case MessageType.Pong: {
                const engineId = this._findEngineId(socket);
                if (engineId) this._engines.get(engineId).lastPong = Date.now();
                break;
            }

            case MessageType.Ping: {
                const ping = envelope.ping();
                const ts = ping ? ping.timestamp() : BigInt(0);
                this._sendFrame(socket, buildPong(ts));
                break;
            }

            case MessageType.SessionOpenResult: {
                const result = envelope.sessionOpenResult();
                if (!result) break;

                const sessionId = result.sessionId();
                const payload = {
                    success: result.success(),
                    errorMessage: result.errorMessage(),
                    connectionId: result.connectionId(),
                    metadata: result.metadata(),
                    sessionId,
                };

                if (payload.success) {
                    this._resolvePending(sessionId, payload, respondingEngineId);
                } else {
                    const peer = readPeer(result.peer());
                    if (peer) this._markTrustFailure(sessionId);
                    this._rejectPending(sessionId, peer
                        ? new UntrustedHostError(peer)
                        : new Error(payload.errorMessage || "Session open failed"), respondingEngineId);
                }

                this.emit("sessionOpenResult", payload);
                break;
            }

            case MessageType.SessionClosed: {
                const closed = envelope.sessionClosed();
                if (!closed) break;
                const sessionId = closed.sessionId();
                this._sessionEngineMap.delete(sessionId);
                logger.info(`SessionClosed: session=${sessionId} reason=${closed.reason()}`);
                this.emit("sessionClosed", { sessionId, reason: closed.reason() });
                break;
            }

            case MessageType.SessionActivity: {
                const activity = envelope.sessionActivity();
                if (!activity) break;
                const viewers = [];
                for (let i = 0; i < activity.viewersLength(); i++) {
                    const viewer = activity.viewers(i);
                    viewers.push({ viewerId: viewer.viewerId(), typing: viewer.typing(), input: viewer.input(), active: viewer.active() });
                }
                this.emit("sessionActivity", { sessionId: activity.sessionId(), viewers });
                break;
            }

            case MessageType.DisplayCaptureResult: {
                const result = envelope.displayCaptureResult();
                if (!result) break;
                const data = result.dataArray();
                this._resolvePending(result.requestId(), {
                    error: result.error() || null,
                    format: [null, "bgra", "webp"][result.format()] || null,
                    width: result.width(),
                    height: result.height(),
                    data: data ? Buffer.from(data.buffer, data.byteOffset, data.byteLength) : null,
                    idleMs: result.idleMs(),
                    cursorVisible: result.cursorVisible(),
                    clipboard: result.clipboard(),
                }, respondingEngineId);
                break;
            }

            case MessageType.ExecCommandResult: {
                const result = envelope.execCommandResult();
                if (!result) break;

                this._resolvePending(result.requestId(), {
                    success: result.success(),
                    stdout: result.stdoutData() || "",
                    stderr: result.stderrData() || "",
                    exitCode: result.exitCode(),
                    errorMessage: result.errorMessage(),
                    untrustedPeer: readPeer(result.peer()),
                }, respondingEngineId);
                break;
            }

            case MessageType.ExecBatchResult: {
                const result = envelope.execBatchResult();
                if (!result) break;

                const resultsLen = result.resultsLength();
                const results = [];
                for (let i = 0; i < resultsLen; i++) {
                    const e = result.results(i);
                    results.push({
                        id: e.id(),
                        success: e.success(),
                        stdout: e.stdoutData() || "",
                        stderr: e.stderrData() || "",
                        exitCode: e.exitCode(),
                        errorMessage: e.errorMessage(),
                    });
                }

                this._resolvePending(result.requestId(), {
                    success: result.success(),
                    errorMessage: result.errorMessage(),
                    results,
                    untrustedPeer: readPeer(result.peer()),
                }, respondingEngineId);
                break;
            }

            case MessageType.PortCheckResult: {
                const result = envelope.portCheckResult();
                if (!result) break;

                const requestId = result.requestId();
                const resultsLen = result.resultsLength();
                const entries = [];
                for (let i = 0; i < resultsLen; i++) {
                    const entry = result.results(i);
                    entries.push({ id: entry.id(), online: entry.online() });
                }

                this._resolvePending(requestId, { entries }, respondingEngineId);
                break;
            }

            case MessageType.HttpFetchResult: {
                const result = envelope.httpFetchResult();
                if (!result) break;

                const requestId = result.requestId();
                const responseHeaders = {};
                const headersLen = result.headersLength();
                for (let i = 0; i < headersLen; i++) {
                    const h = result.headers(i);
                    const name = h.name();
                    if (name) responseHeaders[name.toLowerCase()] = h.value() || "";
                }

                const payload = {
                    success: result.success(),
                    statusCode: result.statusCode(),
                    headers: responseHeaders,
                    body: result.body() || "",
                    errorMessage: result.errorMessage(),
                };

                if (payload.success) {
                    this._resolvePending(requestId, payload, respondingEngineId);
                } else {
                    const peer = readPeer(result.peer());
                    this._rejectPending(requestId, peer
                        ? new UntrustedHostError(peer)
                        : Object.assign(new Error(payload.errorMessage || "HTTP fetch failed"), payload), respondingEngineId);
                }
                break;
            }

            case MessageType.ConnectionError: {
                const error = envelope.connectionError();
                if (!error) break;
                if (error.peer()) this._markTrustFailure(error.sessionId());
                this.emit("connectionError", {
                    sessionId: error.sessionId(),
                    errorMessage: error.errorMessage(),
                    untrustedPeer: readPeer(error.peer()),
                });
                break;
            }

            default:
                logger.warn(`Control plane: unhandled message type ${msgType}`);
        }
    }

    _handleDisconnect(socket) {
        for (const [engineId, engine] of this._engines) {
            if (engine.socket !== socket) continue;

            logger.system(`Engine disconnected: id=${engineId}`);
            this._engines.delete(engineId);

            const affectedSessions = [];
            for (const [sid, eid] of this._sessionEngineMap) {
                if (eid === engineId) {
                    affectedSessions.push(sid);
                    this._sessionEngineMap.delete(sid);
                }
            }

            this.emit("engineDisconnected", { engineId, sessionIds: affectedSessions });
            break;
        }
    }

    _sendFrame(socket, payload) {
        sendFrame(socket, payload);
    }

    _isKnownEngineAddress(addr) {
        for (const [, engine] of this._engines) {
            if (engine.remoteHost === addr) return true;
        }
        return false;
    }

    _findEngineId(socket) {
        for (const [engineId, engine] of this._engines) {
            if (engine.socket === socket) return engineId;
        }
        return null;
    }

    _getDefaultEngine() {
        const first = this._engines.entries().next();
        return first.done ? null : first.value[1];
    }

    _getDefaultEngineId() {
        const first = this._engines.keys().next();
        return first.done ? null : first.value;
    }

    _startPingLoop() {
        this._pingInterval = setInterval(() => {
            const pingBuf = buildPing();
            for (const [, engine] of this._engines) {
                this._sendFrame(engine.socket, pingBuf);
            }
        }, 15000);
    }
}

module.exports = new ControlPlaneServer();
