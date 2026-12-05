import { useEffect, useRef, useContext, useState } from "react";
import Icon from "@mdi/react";
import { mdiCloudUpload } from "@mdi/js";
import { UserContext } from "@/common/contexts/UserContext.jsx";
import { useKeymaps, matchesKeybind } from "@/common/contexts/KeymapContext.jsx";
import { usePreferences } from "@/common/contexts/PreferencesContext.jsx";
import { useToast } from "@/common/contexts/ToastContext.jsx";
import { useTranslation } from "react-i18next";
import ConnectionLoader from "./components/ConnectionLoader";
import ConnectionError from "./components/ConnectionError";
import { classifyConnectionError, classifySessionClose } from "@/common/utils/ConnectionErrorUtil.js";
import { getWebSocketUrl } from "@/common/utils/ConnectionUtil.js";
import { openPopout, onPopoutClosed } from "@/common/utils/PopoutUtil.js";
import {
    AUTO_SCALE, getDeviceScale, getDeviceScaleOverride, rememberViewInset, resolveScale, resolveScaleSetting,
    setDeviceScaleOverride, toDisplayHeight, toDisplayWidth, watchDeviceScale,
} from "@/common/utils/displayScale.js";
import { StreamClient, isStreamSupported } from "@/common/stream/StreamClient.js";
import Keyboard from "@/common/stream/Keyboard.js";
import { attachClipboard } from "@/common/stream/clipboard.js";
import { attachDrive, writeFileToDrive } from "@/common/stream/drive.js";
import { createHostFsProvider } from "@/common/utils/HostFsProvider.js";
import { createBrowserFsProvider } from "@/common/utils/BrowserFsProvider.js";
import StreamStats from "./components/StreamStats";
import "./styles/stream.sass";
import "./styles/automated-session.sass";

const SIZE_RESEND_INTERVAL = 5000;
const SIZE_CONFIRM_INTERVAL = 500;
const SIZE_CONFIRM_ATTEMPTS = 6;
const SHORTCUT_HOLD = 50;
const ZOOM_MIN = 1;
const ZOOM_MAX = 4;
const ZOOM_STEP = 0.25;
const NATIVE_SNAP_TOLERANCE = 1.02;
const CURSOR_MAX_SIZE = 128;
const REMOTE_POINTER_TIMEOUT = 3000;
const TRUST_REQUIRED_REASON = "Certificate verification required";
const WHEEL_PIXELS_TO_NOTCH = 1.2;
const WHEEL_LINES_TO_NOTCH = 40;

const BUTTONS = [0, 1, 2];

const layoutSettled = async (element) => {
    let last = null;
    for (let frame = 0; frame < 8 && element; frame++) {
        const size = `${element.clientWidth}x${element.clientHeight}`;
        if (size === last) return;
        last = size;
        await new Promise((resolve) => {
            const timer = setTimeout(resolve, 50);
            requestAnimationFrame(() => { clearTimeout(timer); resolve(); });
        });
    }
};

const lockPointer = (container) =>
    container.requestPointerLock({ unadjustedMovement: true })?.catch(() => container.requestPointerLock());

const StreamRenderer = ({
                            session,
                            disconnectFromServer,
                            closeSession,
                            reconnectSession,
                            reconnectNow,
                            markSessionConnected,
                            reconnectInfo,
                            markSessionErrored,
                            getSessionError,
                            registerDisplayRef,
                            onFullscreenToggle,
                            onControlsChange = null,
                            isShared = false,
                            pinnedMonitor = null,
                            sendScancodes = true,
                            interceptPaste = true,
                            remoteClipboard = true,
                            onClientReady = null,
                        }) => {
    const ref = useRef(null);
    const canvasRef = useRef(null);
    const pointerRef = useRef(null);
    const { sessionToken } = useContext(UserContext);
    const clientRef = useRef(null);
    const scaleRef = useRef(1);
    const offsetRef = useRef({ x: 0, y: 0 });

    const isAutomated = session.automated;
    const ownsSession = !isShared && !isAutomated && pinnedMonitor === null;
    const [ready, setReady] = useState(false);
    const [monitorCount, setMonitorCount] = useState(1);
    const [activeMonitor, setActiveMonitor] = useState(pinnedMonitor ?? 0);
    const [maxMonitors, setMaxMonitors] = useState(1);
    const [poppedOutMonitors, setPoppedOutMonitors] = useState(() => new Set());
    const poppedOutMonitorsRef = useRef(poppedOutMonitors);
    const monitorCountRef = useRef(1);
    const activeMonitorRef = useRef(pinnedMonitor ?? 0);
    const maxMonitorsRef = useRef(1);
    const pendingMonitorRef = useRef(null);
    const entryId = session.server?.id;
    const protocol = session.server?.config?.protocol || session.server?.protocol || session.server?.type;
    const isRdp = protocol === "rdp";
    const isMoonlight = protocol === "moonlight";
    const [pointerLocked, setPointerLocked] = useState(false);
    const pointerLockedRef = useRef(false);
    const [streamHeight, setStreamHeight] = useState(0);
    const autoLockRef = useRef(isMoonlight && (session.server?.relativeMouse || session.server?.config?.relativeMouse));
    const { defaultDisplayScale, sessionEndAction } = usePreferences();
    const sessionEndActionRef = useRef(sessionEndAction);
    sessionEndActionRef.current = sessionEndAction;
    const [scaleSetting, setScaleSetting] = useState(() =>
        resolveScaleSetting(entryId, session.server?.displayScale, defaultDisplayScale));
    const scaleSettingRef = useRef(scaleSetting);
    const [deviceScale, setDeviceScale] = useState(getDeviceScale);
    const [statsVisible, setStatsVisible] = useState(false);
    const [heldModifiers, setHeldModifiers] = useState(() => new Set());
    const heldModifiersRef = useRef(heldModifiers);
    const [zoom, setZoom] = useState(ZOOM_MIN);
    const zoomRef = useRef(ZOOM_MIN);
    const panRef = useRef({ x: 0, y: 0 });
    const panDragRef = useRef(null);
    const lastSentRef = useRef({ w: 0, h: 0, monitor: -1, scale: 0, at: 0 });
    const confirmAttemptsRef = useRef(0);
    const cursorRef = useRef(null);
    const canWriteRef = useRef(!isShared && !isAutomated);
    const pointerTimerRef = useRef(null);
    const { getParsedKeybind } = useKeymaps();
    const getParsedKeybindRef = useRef(getParsedKeybind);
    const { sendToast } = useToast();
    const { t } = useTranslation();
    const [isDragOver, setIsDragOver] = useState(false);
    const driveRef = useRef(null);
    const onFullscreenToggleRef = useRef(onFullscreenToggle);
    const connectionLoaderRef = useRef(null);
    const streamErrorRef = useRef(null);
    const [connectionError, setConnectionError] = useState(() => getSessionError?.(session.id) || null);
    const errorShownRef = useRef(!!connectionError);
    const canReconnect = !!(reconnectNow || reconnectSession) && !session.isJoined;

    const reportError = (rawMessage, statusCode = null) => {
        if (errorShownRef.current) return;
        errorShownRef.current = true;
        if (pointerLockedRef.current) document.exitPointerLock();
        if (rawMessage === TRUST_REQUIRED_REASON) return;
        connectionLoaderRef.current?.hide();
        const failure = classifyConnectionError({ rawMessage, statusCode, protocol, t });
        if (failure.endedByUser) return reportEnded();
        markSessionErrored?.(session.id, failure.message, { autoReconnect: failure.autoReconnect });
        setConnectionError({ message: failure.message });
    };

    const reportEnded = () => {
        errorShownRef.current = true;
        if (pointerLockedRef.current) document.exitPointerLock();
        if (sessionEndActionRef.current !== "keep") return (closeSession || disconnectFromServer)(session.id);
        const message = t("common.errors.connection.endedDescription");
        connectionLoaderRef.current?.hide();
        markSessionErrored?.(session.id, message, { autoReconnect: false, ended: true });
        setConnectionError({ message, ended: true });
    };

    useEffect(() => {
        onFullscreenToggleRef.current = onFullscreenToggle;
    }, [onFullscreenToggle]);

    useEffect(() => {
        getParsedKeybindRef.current = getParsedKeybind;
    }, [getParsedKeybind]);

    const snapToDevicePixel = (value) => {
        const density = window.devicePixelRatio || 1;
        return Math.round(value * density) / density;
    };

    const clampPan = (pan, visible, scaled) => {
        const limit = Math.max((scaled - visible) / 2, 0);
        return Math.min(Math.max(pan, -limit), limit);
    };

    const applyCursor = () => {
        const container = ref.current;
        if (!container) return;
        const cursor = cursorRef.current;
        if (!canWriteRef.current || !cursor) return void (container.style.cursor = "default");
        if (!cursor.width || !cursor.height) return void (container.style.cursor = "none");

        const scale = scaleRef.current || 1;
        const width = Math.max(1, Math.round(cursor.width * scale));
        const height = Math.max(1, Math.round(cursor.height * scale));
        if (width > CURSOR_MAX_SIZE || height > CURSOR_MAX_SIZE) return void (container.style.cursor = "default");

        const source = document.createElement("canvas");
        source.width = cursor.width;
        source.height = cursor.height;
        source.getContext("2d").putImageData(
            new ImageData(new Uint8ClampedArray(cursor.rgba), cursor.width, cursor.height), 0, 0);

        const scaled = document.createElement("canvas");
        scaled.width = width;
        scaled.height = height;
        const context = scaled.getContext("2d");
        context.imageSmoothingEnabled = scale < 1;
        context.drawImage(source, 0, 0, width, height);

        const hotX = Math.min(width - 1, Math.round(cursor.hotX * scale));
        const hotY = Math.min(height - 1, Math.round(cursor.hotY * scale));
        container.style.cursor = `url(${scaled.toDataURL()}) ${hotX} ${hotY}, default`;
    };

    const applyViewport = () => {
        const canvas = canvasRef.current;
        if (!canvas || !ref.current) return;
        const [cw, ch] = [ref.current.clientWidth, ref.current.clientHeight];
        const [dw, dh] = [canvas.width, canvas.height];
        if (!cw || !ch || !dw || !dh) return;

        const density = window.devicePixelRatio || 1;
        const fit = Math.min(cw / dw, ch / dh);
        const fitsNatively = dw / density <= cw && dh / density <= ch && fit * density < NATIVE_SNAP_TOLERANCE;
        const scale = (fitsNatively ? 1 / density : fit) * zoomRef.current;
        const scaleChanged = scale !== scaleRef.current;
        scaleRef.current = scale;

        panRef.current = {
            x: clampPan(panRef.current.x, cw, dw * scale),
            y: clampPan(panRef.current.y, ch, dh * scale),
        };
        offsetRef.current = {
            x: snapToDevicePixel((cw - dw * scale) / 2 + panRef.current.x),
            y: snapToDevicePixel((ch - dh * scale) / 2 + panRef.current.y),
        };

        const placement = {
            position: "absolute", width: dw + "px", height: dh + "px",
            transform: `translate(${offsetRef.current.x}px, ${offsetRef.current.y}px) scale(${scale})`,
            transformOrigin: "0 0",
            imageRendering: Math.abs(scale * density - 1) < 0.001 ? "pixelated" : "auto",
        };
        Object.assign(canvas.style, placement);
        if (scaleChanged) applyCursor();
    };

    const applyZoom = (level) => {
        const next = Math.min(Math.max(level, ZOOM_MIN), ZOOM_MAX);
        if (next === zoomRef.current) return;
        if (next === ZOOM_MIN) panRef.current = { x: 0, y: 0 };
        zoomRef.current = next;
        setZoom(next);
        applyViewport();
    };

    const zoomIn = () => applyZoom(zoomRef.current + ZOOM_STEP);
    const zoomOut = () => applyZoom(zoomRef.current - ZOOM_STEP);
    const resetZoom = () => applyZoom(ZOOM_MIN);

    const resizeHandler = () => {
        const client = clientRef.current;
        const canvas = canvasRef.current;
        if (!client || !ref.current || !canvas) return;
        const [cw, ch] = [ref.current.clientWidth, ref.current.clientHeight];

        if (cw > 0 && ch > 0 && canWriteRef.current && !isMoonlight) {
            const density = window.devicePixelRatio || 1;
            const dw = toDisplayWidth(Math.round(cw * density));
            const dh = toDisplayHeight(Math.round(ch * density));
            const monitor = activeMonitorRef.current;
            const scale = resolveScale(scaleSettingRef.current);
            const last = lastSentRef.current;
            const changed = last.w !== dw || last.h !== dh || last.monitor !== monitor || last.scale !== scale;
            const applied = canvas.width === dw && canvas.height === dh;
            const retrying = !applied && confirmAttemptsRef.current < SIZE_CONFIRM_ATTEMPTS;
            const elapsed = Date.now() - last.at;

            if (changed || (!applied && elapsed >= (retrying ? SIZE_CONFIRM_INTERVAL : SIZE_RESEND_INTERVAL))) {
                client.sendResize(dw, dh, scale, monitor);
                lastSentRef.current = { w: dw, h: dh, monitor, scale, at: Date.now() };
                confirmAttemptsRef.current = changed ? 0 : confirmAttemptsRef.current + 1;
            }
        }
        applyViewport();
    };

    const changeDisplayScale = (setting) => {
        setDeviceScaleOverride(entryId, setting);
        applyScaleSetting(resolveScaleSetting(entryId, session.server?.displayScale, defaultDisplayScale));
    };

    const applyScaleSetting = (next) => {
        scaleSettingRef.current = next;
        setScaleSetting(next);
        resizeHandler();
    };

    const selectMonitor = (index) => {
        if (pinnedMonitor !== null || index === activeMonitorRef.current) return;
        activeMonitorRef.current = index;
        setActiveMonitor(index);
        panRef.current = { x: 0, y: 0 };
        clientRef.current?.selectMonitor(index);
        applyViewport();
    };

    const addMonitor = () => {
        const client = clientRef.current;
        if (!ownsSession || !client || !ref.current) return;
        const count = monitorCountRef.current;
        if (count >= maxMonitorsRef.current) return;

        const density = window.devicePixelRatio || 1;
        pendingMonitorRef.current = count;
        client.sendResize(toDisplayWidth(Math.round(ref.current.clientWidth * density)),
            toDisplayHeight(Math.round(ref.current.clientHeight * density)), resolveScale(scaleSettingRef.current), count);
    };

    const removeMonitor = () => {
        const count = monitorCountRef.current;
        if (!ownsSession || !clientRef.current || count <= 1) return;
        clientRef.current.sendResize(0, 0, 100, count - 1);
    };

    const updatePoppedOutMonitors = (monitors) => {
        poppedOutMonitorsRef.current = monitors;
        setPoppedOutMonitors(monitors);
    };

    const popOutMonitor = (index) => {
        if (!ownsSession || index < 0 || index >= monitorCountRef.current) return;
        const poppedOut = new Set(poppedOutMonitorsRef.current).add(index);
        updatePoppedOutMonitors(poppedOut);

        if (activeMonitorRef.current === index) {
            const remaining = Array.from({ length: monitorCountRef.current }, (_, i) => i).find((i) => !poppedOut.has(i));
            selectMonitor(remaining ?? 0);
        }
        openPopout(session.id, index);
    };

    const handleMonitors = ({ count, max }) => {
        monitorCountRef.current = count;
        maxMonitorsRef.current = max;
        setMonitorCount(count);
        setMaxMonitors(max);

        if (pinnedMonitor !== null) {
            if (pinnedMonitor >= count) disconnectFromServer(session.id);
            return;
        }
        const pending = pendingMonitorRef.current;
        if (pending !== null && pending < count) {
            pendingMonitorRef.current = null;
            selectMonitor(pending);
        } else if (activeMonitorRef.current > count - 1) {
            activeMonitorRef.current = 0;
            setActiveMonitor(0);
            panRef.current = { x: 0, y: 0 };
        }
        const poppedOut = new Set([...poppedOutMonitorsRef.current].filter((index) => index < count));
        if (poppedOut.size !== poppedOutMonitorsRef.current.size) updatePoppedOutMonitors(poppedOut);
    };

    useEffect(() => {
        if (!ownsSession) return;
        return onPopoutClosed((sessionId, monitor) => {
            if (sessionId !== session.id || monitor === null) return;
            const poppedOut = new Set(poppedOutMonitorsRef.current);
            if (poppedOut.delete(monitor)) updatePoppedOutMonitors(poppedOut);
        });
    }, [session.id, ownsSession]);

    const uploadFiles = async (files) => {
        const drive = driveRef.current;
        if (!files?.length || !drive) return;

        let failed = 0;
        if (drive.browser) drive.browser.addFiles(files);
        else {
            for (const file of files) {
                try {
                    await writeFileToDrive(drive.provider, file);
                } catch (error) {
                    failed++;
                    console.error("File upload error:", error);
                }
            }
        }

        const succeeded = files.length - failed;
        if (!failed) {
            sendToast(t("common.success"), succeeded === 1
                ? t("servers.remoteDesktop.toast.uploadedSingle", { name: files[0].name })
                : t("servers.remoteDesktop.toast.uploadedMultiple", { count: succeeded }));
        } else {
            sendToast(t("common.error"), succeeded > 0
                ? t("servers.remoteDesktop.toast.uploadPartial", { failed, succeeded })
                : t("servers.remoteDesktop.toast.uploadFailed", { count: failed }));
        }
    };

    const handleDragOver = (event) => {
        if (!driveRef.current) return;
        event.preventDefault();
        event.stopPropagation();
        if (event.dataTransfer.types.includes("Files")) setIsDragOver(true);
    };

    const handleDragLeave = (event) => {
        event.preventDefault();
        event.stopPropagation();
        if (!event.currentTarget.contains(event.relatedTarget)) setIsDragOver(false);
    };

    const handleDrop = (event) => {
        if (!driveRef.current) return;
        event.preventDefault();
        event.stopPropagation();
        setIsDragOver(false);
        void uploadFiles(Array.from(event.dataTransfer.files));
    };

    const toggleModifier = (keysym) => {
        if (!clientRef.current) return;
        const held = new Set(heldModifiersRef.current);
        if (held.has(keysym)) {
            clientRef.current.sendKey(0, keysym);
            held.delete(keysym);
        } else {
            clientRef.current.sendKey(1, keysym);
            held.add(keysym);
        }
        heldModifiersRef.current = held;
        setHeldModifiers(held);
    };

    const releaseModifiers = () => {
        if (!heldModifiersRef.current.size) return;
        heldModifiersRef.current.forEach((keysym) => clientRef.current?.sendKey(0, keysym));
        heldModifiersRef.current = new Set();
        setHeldModifiers(new Set());
    };

    const sendShortcut = (keys) => {
        if (!clientRef.current) return;
        keys.forEach((key) => clientRef.current.sendKey(1, key));
        setTimeout(() => {
            [...keys].reverse().forEach((key) => clientRef.current?.sendKey(0, key));
        }, SHORTCUT_HOLD);
    };

    const togglePointerLock = () => {
        const container = ref.current;
        if (!container) return;
        if (document.pointerLockElement === container) {
            document.exitPointerLock();
            return;
        }
        autoLockRef.current = false;
        container.focus();
        lockPointer(container);
    };

    useEffect(() => {
        if (!pointerLocked) return;
        const confirmClose = (event) => event.preventDefault();
        window.addEventListener("beforeunload", confirmClose);
        return () => window.removeEventListener("beforeunload", confirmClose);
    }, [pointerLocked]);

    const showRemotePointer = (x, y, visible) => {
        const marker = pointerRef.current;
        if (!marker) return;
        clearTimeout(pointerTimerRef.current);
        if (!visible) return void (marker.style.display = "none");
        Object.assign(marker.style, {
            display: "block",
            transform: `translate(${offsetRef.current.x + x * scaleRef.current}px, ${offsetRef.current.y + y * scaleRef.current}px)`,
        });
        pointerTimerRef.current = setTimeout(() => marker.style.display = "none", REMOTE_POINTER_TIMEOUT);
    };

    const connect = () => {
        if (getSessionError?.(session.id)) return;
        if (clientRef.current) return;
        if (session.joinSessionId) {
            if (!sessionToken) return;
        } else if (isShared) {
            if (!session.shareId) return;
        } else if (!sessionToken) return;

        if (!isStreamSupported()) {
            reportError(t("servers.stream.unsupported"));
            return;
        }

        let isCleaningUp = false;
        const container = ref.current;
        const canvas = canvasRef.current;

        const params = session.joinSessionId
            ? { sessionToken, joinSessionId: session.joinSessionId }
            : isShared ? { shareId: session.shareId } : { sessionToken, sessionId: session.id };
        if (!isShared && pinnedMonitor !== null) params.monitor = pinnedMonitor;

        if (isRdp && ownsSession) {
            const host = createHostFsProvider();
            const browser = host ? null : createBrowserFsProvider();
            driveRef.current = { provider: host || browser, browser };
        }

        const density = isMoonlight ? 0 : window.devicePixelRatio || 1;
        const client = new StreamClient({
            url: getWebSocketUrl("/api/ws/stream", params),
            canvas,
            audio: !isAutomated,
            hello: {
                width: toDisplayWidth(Math.round(container.clientWidth * density)),
                height: toDisplayHeight(Math.round(container.clientHeight * density)),
                scale: resolveScale(scaleSettingRef.current),
                drive: !!driveRef.current,
            },
            onMonitors: handleMonitors,
            onFirstFrame: () => {
                connectionLoaderRef.current?.hide();
                setReady(true);
                rememberViewInset();
                markSessionConnected?.(session.id);
            },
            onResize: () => {
                setStreamHeight(canvas.height);
                resizeHandler();
            },
            onCursor: (cursor) => {
                cursorRef.current = cursor;
                applyCursor();
            },
            onCursorPosition: showRemotePointer,
            onState: (state) => {
                const couldWrite = canWriteRef.current;
                canWriteRef.current = state.canWrite && !isAutomated;
                if (!couldWrite && canWriteRef.current) resizeHandler();
                applyCursor();
                if (state.viewers < 2) showRemotePointer(0, 0, false);
            },
            onEvent: (event) => {
                streamErrorRef.current = { message: event.message || t("common.errors.connection.error"), code: event.code || null };
            },
            onError: (message) => {
                if (!isCleaningUp) reportError(message);
            },
            onClose: (code, reason) => {
                if (isCleaningUp || errorShownRef.current) return;
                if (reason === TRUST_REQUIRED_REASON) return void (errorShownRef.current = true);
                if (streamErrorRef.current) return reportError(streamErrorRef.current.message, streamErrorRef.current.code);
                const closure = classifySessionClose(code, reason);
                if (closure.ended && closure.byRemote) return reportEnded();
                if (closure.ended) return disconnectFromServer(session.id);
                reportError(closure.reason);
            },
        });
        clientRef.current = client;
        lastSentRef.current = {
            w: client.hello.width, h: client.hello.height, monitor: pinnedMonitor ?? 0, scale: client.hello.scale, at: Date.now(),
        };
        confirmAttemptsRef.current = 0;
        onClientReady?.(client);
        registerDisplayRef?.(session.id, { sendKey: (pressed, keysym) => client.sendKey(pressed, keysym) });

        const pane = container.closest(".session-renderer");
        const updateVisibility = () => client.setVisible(!document.hidden && !pane?.classList.contains("hidden"));
        const paneObserver = pane ? new MutationObserver(updateVisibility) : null;
        paneObserver?.observe(pane, { attributes: true, attributeFilter: ["class"] });
        document.addEventListener("visibilitychange", updateVisibility);
        updateVisibility();
        client.connect();

        const toDisplay = (event) => {
            const bounds = container.getBoundingClientRect();
            return {
                x: (event.clientX - bounds.left - offsetRef.current.x) / scaleRef.current,
                y: (event.clientY - bounds.top - offsetRef.current.y) / scaleRef.current,
            };
        };

        const panWith = (event) => {
            const previous = panDragRef.current;
            panDragRef.current = { x: event.clientX, y: event.clientY };
            if (!previous) return;
            panRef.current = {
                x: panRef.current.x + event.clientX - previous.x,
                y: panRef.current.y + event.clientY - previous.y,
            };
            applyViewport();
        };

        const onMouseMove = (event) => {
            if (pointerLockedRef.current) {
                if (canWriteRef.current && (event.movementX || event.movementY)) client.sendPointerRelative(event.movementX, event.movementY);
                return;
            }
            if (zoomRef.current > ZOOM_MIN && (event.buttons & 4)) return panWith(event);
            panDragRef.current = null;
            if (!canWriteRef.current) return;
            const { x, y } = toDisplay(event);
            client.sendPointer(x, y);
        };

        const heldButtons = new Set();
        const onMouseButton = (pressed) => (event) => {
            if (!BUTTONS.includes(event.button)) return;
            if (!pressed && !heldButtons.delete(event.button)) return;
            if (pressed) {
                container.focus();
                client.resumeAudio();
            }
            if (pressed && autoLockRef.current && canWriteRef.current && !pointerLockedRef.current && event.target === canvas) {
                event.preventDefault();
                return void lockPointer(container);
            }
            if (zoomRef.current > ZOOM_MIN && event.button === 1) {
                event.preventDefault();
                return;
            }
            if (!canWriteRef.current) return;
            event.preventDefault();
            if (pressed) heldButtons.add(event.button);
            const { x, y } = toDisplay(event);
            client.sendButton(event.button, pressed, x, y);
        };
        const onMouseDown = onMouseButton(true);
        const onMouseUp = onMouseButton(false);

        const onWheel = (event) => {
            event.preventDefault();
            if (!canWriteRef.current) return;
            const factor = event.deltaMode === WheelEvent.DOM_DELTA_PIXEL ? WHEEL_PIXELS_TO_NOTCH : WHEEL_LINES_TO_NOTCH;
            const clamp = (value) => Math.max(-32768, Math.min(32767, Math.round(value * factor)));
            if (pointerLockedRef.current) return client.sendPointerRelative(0, 0, clamp(event.deltaX), clamp(event.deltaY));
            const { x, y } = toDisplay(event);
            client.sendPointer(x, y, clamp(event.deltaX), clamp(event.deltaY));
        };

        const onPointerLockChange = () => {
            const locked = document.pointerLockElement === container;
            pointerLockedRef.current = locked;
            setPointerLocked(locked);
        };
        document.addEventListener("pointerlockchange", onPointerLockChange);

        const onContextMenu = (event) => event.preventDefault();

        container.addEventListener("mousemove", onMouseMove);
        container.addEventListener("mousedown", onMouseDown);
        window.addEventListener("mouseup", onMouseUp);
        container.addEventListener("wheel", onWheel, { passive: false });
        container.addEventListener("contextmenu", onContextMenu);
        container.focus();

        const handleKeyDown = (event) => {
            if (!container.contains(event.target)) return;
            const matches = (action) => {
                const keybind = getParsedKeybindRef.current(action);
                if (!keybind || !matchesKeybind(event, keybind)) return false;
                event.preventDefault();
                event.stopPropagation();
                return true;
            };
            if (matches("fullscreen")) onFullscreenToggleRef.current?.();
            else if (matches("stream-stats")) setStatsVisible((visible) => !visible);
        };
        document.addEventListener("keydown", handleKeyDown, true);

        const keyboard = new Keyboard(container);
        keyboard.onkeydown = (keysym, scancode) => {
            client.resumeAudio();
            if (canWriteRef.current) client.sendKey(1, keysym, sendScancodes ? scancode : 0);
        };
        keyboard.onkeyup = (keysym, scancode) => {
            if (canWriteRef.current) client.sendKey(0, keysym, sendScancodes ? scancode : 0);
        };

        const detachClipboard = remoteClipboard ? attachClipboard({
            client, container, interceptPaste,
            canWrite: () => canWriteRef.current,
            isCtrlHeld: () => heldModifiersRef.current.has(0xffe3),
            sendShortcut,
            onFiles: uploadFiles,
        }) : null;
        const detachDrive = driveRef.current ? attachDrive(client, driveRef.current.provider) : null;

        return () => {
            isCleaningUp = true;
            detachClipboard?.();
            detachDrive?.();
            driveRef.current = null;
            errorShownRef.current = false;
            streamErrorRef.current = null;
            container.removeEventListener("mousemove", onMouseMove);
            container.removeEventListener("mousedown", onMouseDown);
            window.removeEventListener("mouseup", onMouseUp);
            container.removeEventListener("wheel", onWheel);
            container.removeEventListener("contextmenu", onContextMenu);
            document.removeEventListener("pointerlockchange", onPointerLockChange);
            if (document.pointerLockElement === container) document.exitPointerLock();
            pointerLockedRef.current = false;
            setPointerLocked(false);
            document.removeEventListener("keydown", handleKeyDown, true);
            document.removeEventListener("visibilitychange", updateVisibility);
            paneObserver?.disconnect();
            keyboard.onkeydown = keyboard.onkeyup = null;
            keyboard.reset();
            clearTimeout(pointerTimerRef.current);
            registerDisplayRef?.(session.id, null);
            client.close();
            clientRef.current = null;

            cursorRef.current = null;
            lastSentRef.current = { w: 0, h: 0, monitor: -1, scale: 0, at: 0 };
            confirmAttemptsRef.current = 0;
            monitorCountRef.current = 1;
            maxMonitorsRef.current = 1;
            activeMonitorRef.current = pinnedMonitor ?? 0;
            pendingMonitorRef.current = null;
            setMonitorCount(1);
            setMaxMonitors(1);
            setActiveMonitor(pinnedMonitor ?? 0);
            heldModifiersRef.current = new Set();
            zoomRef.current = ZOOM_MIN;
            panRef.current = { x: 0, y: 0 };
            panDragRef.current = null;
            setReady(false);
            setHeldModifiers(new Set());
            setZoom(ZOOM_MIN);
        };
    };

    useEffect(() => {
        let cleanup, cancelled = false;
        const connectTimer = window.setTimeout(async () => {
            await layoutSettled(ref.current);
            if (!cancelled) cleanup = connect();
        });
        return () => {
            cancelled = true;
            window.clearTimeout(connectTimer);
            cleanup?.();
        };
    }, [sessionToken, session.id, isShared]);

    useEffect(() => {
        window.addEventListener("blur", releaseModifiers);
        return () => window.removeEventListener("blur", releaseModifiers);
    }, []);

    useEffect(() => {
        if (!onControlsChange) return;
        onControlsChange(ready ? {
            monitorCount,
            activeMonitor,
            maxMonitors,
            heldModifiers,
            poppedOutMonitors,
            zoom,
            minZoom: ZOOM_MIN,
            maxZoom: ZOOM_MAX,
            readOnly: isShared || isAutomated,
            allowMonitors: pinnedMonitor === null,
            selectMonitor,
            addMonitor,
            removeMonitor,
            popOutMonitor,
            toggleModifier,
            sendShortcut,
            zoomIn,
            zoomOut,
            resetZoom,
            streamHeight: isMoonlight && !isShared ? { value: streamHeight, set: (height) => clientRef.current?.sendResize(height * 16 / 9, height) } : null,
            pointerLock: isMoonlight && !isShared && !isAutomated ? { locked: pointerLocked, toggle: togglePointerLock } : null,
            displayScale: isRdp && !isShared ? {
                setting: scaleSetting,
                deviceScale,
                effective: scaleSetting === AUTO_SCALE ? deviceScale : scaleSetting,
                overridden: getDeviceScaleOverride(entryId) !== null,
                set: changeDisplayScale,
            } : null,
            focus: () => ref.current?.focus(),
        } : null);
    }, [ready, monitorCount, activeMonitor, maxMonitors, heldModifiers, poppedOutMonitors, zoom, isShared, pinnedMonitor,
        scaleSetting, deviceScale, pointerLocked, streamHeight]);

    useEffect(() => {
        const next = resolveScaleSetting(entryId, session.server?.displayScale, defaultDisplayScale);
        if (next !== scaleSettingRef.current) applyScaleSetting(next);
    }, [defaultDisplayScale, session.server?.displayScale]);

    useEffect(() => watchDeviceScale((scale) => {
        setDeviceScale(scale);
        resizeHandler();
    }), []);

    useEffect(() => () => onControlsChange?.(null), []);

    useEffect(() => {
        window.addEventListener("resize", resizeHandler);
        const observer = ref.current && new ResizeObserver(resizeHandler);
        observer?.observe(ref.current);
        const interval = setInterval(() => clientRef.current && resizeHandler(), 500);
        return () => {
            window.removeEventListener("resize", resizeHandler);
            observer?.disconnect();
            clearInterval(interval);
        };
    }, []);

    return (
        <div className="stream-container" ref={ref} tabIndex="0" onClick={() => ref.current.focus()}
             onDragOver={handleDragOver} onDragLeave={handleDragLeave} onDrop={handleDrop}
             style={{
                 position: "relative",
                 width: "100%",
                 height: "100%",
                 outline: "none",
                 overflow: "hidden",
                 backgroundColor: "#000",
             }}>
            <div className={`stream-drop-overlay ${isDragOver ? "active" : ""}`}>
                <div className="stream-drop-overlay__content">
                    <div className="stream-drop-overlay__icon">
                        <Icon path={mdiCloudUpload} />
                    </div>
                    <h2>{t("servers.remoteDesktop.dropOverlay")}</h2>
                </div>
            </div>
            <canvas ref={canvasRef} width="0" height="0" />
            {statsVisible && (
                <StreamStats clientRef={clientRef}
                             onClose={() => {
                                 setStatsVisible(false);
                                 ref.current?.focus();
                             }} />
            )}
            <div ref={pointerRef} className="stream-remote-pointer" aria-hidden="true" />
            {isAutomated && <div className="automated-session-frame" aria-hidden="true" />}
            <ConnectionLoader sessionId={session.id} onReady={(loader) => {
                connectionLoaderRef.current = loader;
            }} />
            {connectionError && (
                <ConnectionError message={connectionError.message} ended={connectionError.ended}
                                 established={session.established}
                                 reconnectInfo={reconnectInfo}
                                 onClose={() => (closeSession || disconnectFromServer)(session.id)}
                                 onReconnect={canReconnect ? () => (reconnectNow || reconnectSession)(session.id) : undefined} />
            )}
        </div>
    );
};

export default StreamRenderer;
