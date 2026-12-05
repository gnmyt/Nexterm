import { useEffect, useRef, useState, useContext, useCallback } from "react";
import { UserContext } from "@/common/contexts/UserContext.jsx";
import { IdentityContext } from "@/common/contexts/IdentityContext.jsx";
import { AIContext } from "@/common/contexts/AIContext.jsx";
import { useKeymaps, matchesKeybind, isMac } from "@/common/contexts/KeymapContext.jsx";
import { Terminal as Xterm } from "@xterm/xterm";
import { usePreferences } from "@/common/contexts/PreferencesContext.jsx";
import { FitAddon } from "@xterm/addon-fit";
import { SearchAddon } from "@xterm/addon-search";
import { ImageAddon } from "@xterm/addon-image";
import { WebLinksAddon } from "@xterm/addon-web-links";
import { WebglAddon } from "@xterm/addon-webgl";
import { UnicodeGraphemesAddon } from "@xterm/addon-unicode-graphemes";
import { ContextMenu, ContextMenuItem, ContextMenuSeparator, useContextMenu } from "@/common/components/ContextMenu";
import CommandSuggestion from "./components/CommandSuggestion";
import SnippetsMenu from "./components/SnippetsMenu";
import PasswordFillHint from "./components/PasswordFillHint";
import TypingIndicators from "./components/TypingIndicators";
import TerminalSearch from "./components/TerminalSearch";
import { useLiveSessions } from "@/common/contexts/LiveSessionContext.jsx";
import { createProgressParser } from "../utils/progressParser";
import { createInlineImageNormalizer, registerInlineImageCursor } from "../utils/inlineImages";
import { mdiContentCopy, mdiContentPaste, mdiCodeBrackets, mdiSelectAll, mdiDelete, mdiKeyboard, mdiKey, mdiFolderOpen, mdiRobotHappyOutline, mdiAutoFix, mdiTextSearch } from "@mdi/js";
import { useTranslation } from "react-i18next";
import ConnectionLoader from "./components/ConnectionLoader";
import ConnectionError from "./components/ConnectionError";
import { classifySessionClose, mapConnectionError } from "@/common/utils/ConnectionErrorUtil.js";
import { getWebSocketUrl } from "@/common/utils/ConnectionUtil.js";
import { openSocket } from "@/common/utils/socket.js";
import { postRequest } from "@/common/utils/RequestUtil.js";
import { openExternalUrl } from "@/common/utils/TauriUtil.js";
import "@xterm/xterm/css/xterm.css";
import "./styles/xterm.sass";
import "./styles/automated-session.sass";

const PASSWORD_PROMPT_REGEX = /^[^$#%>]*(password|passphrase)[^:\r\n]*:\s?$/i;
const ANSI_ESCAPE_REGEX = /\x1b(?:\[[0-9;?]*[a-zA-Z]|\][^\x07\x1b]*(?:\x07|\x1b\\)?|[()][0-9A-B]|[a-zA-Z=><])/g;
const CONTROL_CHAR_REGEX = /[\x00-\x08\x0b\x0c\x0e-\x1f\x7f]/g;

const MIN_ZOOM_FONT_SIZE = 6;
const MAX_ZOOM_FONT_SIZE = 40;

const openTerminalLink = (event, uri) => {
    if (!(isMac() ? event.metaKey : event.ctrlKey)) return;
    if (!/^https?:\/\//i.test(uri)) return;
    void openExternalUrl(uri);
};

const enableWebglRenderer = (term) => {
    const preserveDrawingBuffer = true;
    const webglAddon = new WebglAddon(preserveDrawingBuffer);
    webglAddon.onContextLoss(() => webglAddon.dispose());
    try {
        term.loadAddon(webglAddon);
    } catch {
        webglAddon.dispose();
    }
};

const clampFontSize = (size) => Math.min(MAX_ZOOM_FONT_SIZE, Math.max(MIN_ZOOM_FONT_SIZE, size));

const XtermRenderer = ({ session, disconnectFromServer, closeSession, reconnectSession, reconnectNow, markSessionConnected, reconnectInfo, markSessionErrored, getSessionError, registerTerminalRef, broadcastMode, terminalRefs, updateProgress, layoutMode, onBroadcastToggle, onFullscreenToggle, isShared = false, onOpenSftp }) => {
    const ref = useRef(null);
    const termRef = useRef(null);
    const wsRef = useRef(null);
    const broadcastModeRef = useRef(broadcastMode);
    const progressParserRef = useRef(null);
    const layoutModeRef = useRef(layoutMode);
    const onBroadcastToggleRef = useRef(onBroadcastToggle);
    const onFullscreenToggleRef = useRef(onFullscreenToggle);
    const connectionLoaderRef = useRef(null);
    const hasNotifiedConnectedRef = useRef(false);
    const copyPasteBehaviorRef = useRef("smart");
    const zoomOffsetRef = useRef(0);
    const searchAddonRef = useRef(null);

    const userContext = useContext(UserContext);
    const sessionToken = userContext?.sessionToken;
    const { theme, getCurrentTheme, selectedFont, fontSize, cursorStyle, cursorBlink, selectedTheme, copyPasteBehavior, passwordPromptDetection, sessionEndAction } = usePreferences();
    const sessionEndActionRef = useRef(sessionEndAction);
    sessionEndActionRef.current = sessionEndAction;

    copyPasteBehaviorRef.current = copyPasteBehavior;
    const effectiveFont = (isShared && session.fontFamily) ? session.fontFamily : selectedFont;
    const effectiveFontSize = (isShared && session.fontSize) ? session.fontSize : fontSize;
    const hintForeground = (theme === "light" && selectedTheme === "light") ? "#000000" : getCurrentTheme().foreground;

    useEffect(() => {
        zoomOffsetRef.current = 0;
    }, [effectiveFontSize]);
    const aiContext = useContext(AIContext);
    const isAIAvailable = aiContext?.isAIAvailable || (() => false);
    const isAutomated = session.automated;
    const aiAvailableRef = useRef(false);
    useEffect(() => {
        aiAvailableRef.current = isAIAvailable();
    });
    const { getParsedKeybind } = useKeymaps();
    const copyKeybindRef = useRef(null);
    const pasteKeybindRef = useRef(null);
    const clipboardTextRef = useRef("");
    const nativePasteRequestedRef = useRef(false);
    useEffect(() => {
        copyKeybindRef.current = getParsedKeybind("copy");
        pasteKeybindRef.current = getParsedKeybind("paste");
    }, [getParsedKeybind]);

    const { t } = useTranslation();
    const [suggestion, setSuggestion] = useState(null);
    const [suggestionAnchor, setSuggestionAnchor] = useState(null);
    const suggestionRef = useRef(null);
    const suggestionSeqRef = useRef(0);
    const rejectedCommandsRef = useRef([]);
    const computeAnchorRef = useRef(null);
    const contextMenu = useContextMenu();
    const { identities } = useContext(IdentityContext);
    const { getParticipants } = useLiveSessions();

    const typingParticipants = getParticipants(session.joinSessionId || session.id)
        .filter(participant => participant.typing && participant.accountId !== userContext?.user?.id);
    const [showSnippetsMenu, setShowSnippetsMenu] = useState(false);
    const [searchOpen, setSearchOpen] = useState(false);
    const [searchFocusToken, setSearchFocusToken] = useState(0);
    const [searchResults, setSearchResults] = useState(null);
    const searchOpenRef = useRef(false);
    useEffect(() => {
        searchOpenRef.current = searchOpen;
    }, [searchOpen]);
    const [connectionError, setConnectionError] = useState(() => getSessionError?.(session.id) || null);
    const canReconnect = !!(reconnectNow || reconnectSession) && !session.isJoined;
    const [passwordPrompt, setPasswordPrompt] = useState(null);
    const [passwordHintIndex, setPasswordHintIndex] = useState(-1);
    const [passwordIdentities, setPasswordIdentities] = useState([]);
    const [cursorAnchor, setCursorAnchor] = useState(null);
    const passwordPromptRef = useRef(null);
    const passwordHintIndexRef = useRef(-1);
    const passwordIdentitiesRef = useRef([]);
    const passwordDetectionRef = useRef(passwordPromptDetection);
    const promptLineRef = useRef("");

    const updatePasswordHintIndex = useCallback((index) => {
        passwordHintIndexRef.current = index;
        setPasswordHintIndex(index);
    }, []);

    const cyclePasswordHint = useCallback((offset) => {
        const count = passwordIdentitiesRef.current.length;
        if (count < 2) return;
        updatePasswordHintIndex((passwordHintIndexRef.current + offset + count) % count);
    }, [updatePasswordHintIndex]);

    const showPasswordHint = useCallback((anchor) => {
        passwordPromptRef.current = anchor;
        setPasswordPrompt(anchor);
        updatePasswordHintIndex(0);
    }, [updatePasswordHintIndex]);

    const movePasswordHint = useCallback((anchor) => {
        const current = passwordPromptRef.current;
        if (!current) return;
        if (current.left === anchor.left && current.top === anchor.top && current.height === anchor.height) return;
        passwordPromptRef.current = anchor;
        setPasswordPrompt(anchor);
    }, []);

    const hidePasswordHint = useCallback(() => {
        if (!passwordPromptRef.current) return;
        passwordPromptRef.current = null;
        setPasswordPrompt(null);
        updatePasswordHintIndex(-1);
    }, [updatePasswordHintIndex]);

    const fillIdentityPassword = useCallback(async (identityId) => {
        const shouldSubmit = Boolean(passwordPromptRef.current);
        hidePasswordHint();
        try {
            await postRequest(`connections/${session.id}/paste-password`, {
                ...(identityId ? { identityId } : {}),
                submit: shouldSubmit,
            });
        } catch (err) {
            console.error("Failed to fill identity password:", err);
        }
        termRef.current?.focus();
    }, [hidePasswordHint, session.id]);

    const fillIdentityPasswordRef = useRef(fillIdentityPassword);
    useEffect(() => {
        fillIdentityPasswordRef.current = fillIdentityPassword;
    }, [fillIdentityPassword]);

    const cyclePasswordHintRef = useRef(cyclePasswordHint);
    useEffect(() => {
        cyclePasswordHintRef.current = cyclePasswordHint;
    }, [cyclePasswordHint]);

    useEffect(() => {
        broadcastModeRef.current = broadcastMode;
    }, [broadcastMode]);

    useEffect(() => {
        copyPasteBehaviorRef.current = copyPasteBehavior;
    }, [copyPasteBehavior]);

    useEffect(() => {
        passwordDetectionRef.current = passwordPromptDetection;
        if (!passwordPromptDetection) {
            hidePasswordHint();
            promptLineRef.current = "";
        }
    }, [passwordPromptDetection, hidePasswordHint]);

    useEffect(() => {
        layoutModeRef.current = layoutMode;
    }, [layoutMode]);

    useEffect(() => {
        onBroadcastToggleRef.current = onBroadcastToggle;
    }, [onBroadcastToggle]);

    useEffect(() => {
        onFullscreenToggleRef.current = onFullscreenToggle;
    }, [onFullscreenToggle]);

    useEffect(() => {
        const serverIdentityIds = session.server?.identities?.length ? [...session.server.identities] : [];
        if (session.identity != null && !serverIdentityIds.includes(session.identity)) {
            serverIdentityIds.unshift(session.identity);
        }
        passwordIdentitiesRef.current = serverIdentityIds
            .map(id => identities?.find(i => i.id === id))
            .filter(i => i && ['password', 'both', 'password-only'].includes(i.type))
            .map(i => ({ id: i.id, username: i.username }));
        setPasswordIdentities(passwordIdentitiesRef.current);
    }, [identities, session.identity, session.server]);

    useEffect(() => {
        if (updateProgress) {
            progressParserRef.current = createProgressParser();

            return () => {
                if (progressParserRef.current) {
                    progressParserRef.current.destroy();
                    updateProgress(session.id, 0);
                }
            };
        }
    }, [session.id, updateProgress]);

    const handleOpenAIAssistant = () => {
        contextMenu.close();
        aiContext?.openAssistant?.();
    };

    const updateSuggestion = useCallback((value) => {
        suggestionRef.current = value;
        setSuggestion(value);
    }, []);

    const hideSuggestion = useCallback(() => {
        if (!suggestionRef.current) return;
        suggestionSeqRef.current += 1;
        rejectedCommandsRef.current = [];
        updateSuggestion(null);
    }, [updateSuggestion]);

    const openSuggestionPrompt = useCallback(() => {
        if (suggestionRef.current) return;

        suggestionSeqRef.current += 1;
        rejectedCommandsRef.current = [];
        const anchor = computeAnchorRef.current?.();
        if (anchor) setSuggestionAnchor(anchor);
        updateSuggestion({ query: "", commands: [], index: 0, loading: false, error: null });
    }, [updateSuggestion]);

    const editSuggestionQuery = useCallback((transform) => {
        const current = suggestionRef.current;
        if (!current) return;

        suggestionSeqRef.current += 1;
        rejectedCommandsRef.current = [];
        updateSuggestion({
            query: transform(current.query), commands: [], index: 0, loading: false, error: null,
        });
    }, [updateSuggestion]);

    const requestSuggestions = useCallback(async (query, rejected) => {
        const prompt = query.trim();
        if (!prompt) return;

        const seq = ++suggestionSeqRef.current;
        updateSuggestion({ query, commands: [], index: 0, loading: true, error: null });

        try {
            const response = await postRequest("ai/command", {
                sessionId: session.id,
                prompt,
                ...(rejected.length ? { rejected } : {}),
            });
            if (seq !== suggestionSeqRef.current) return;

            rejectedCommandsRef.current = [...rejected, ...response.commands].slice(-12);
            updateSuggestion({ query, commands: response.commands, index: 0, loading: false, error: null });
        } catch (err) {
            if (seq !== suggestionSeqRef.current) return;
            updateSuggestion({
                query, commands: [], index: 0, loading: false,
                error: err?.error || err?.message || t("servers.commandSuggestion.error"),
            });
        }
    }, [session.id, t, updateSuggestion]);

    const submitSuggestionQuery = useCallback(() => {
        const current = suggestionRef.current;
        if (!current || current.loading) return;

        requestSuggestions(current.query, current.commands.length ? rejectedCommandsRef.current : []);
    }, [requestSuggestions]);

    const acceptSuggestion = useCallback((command) => {
        hideSuggestion();

        if (wsRef.current?.readyState === WebSocket.OPEN) wsRef.current.send(command);
        termRef.current?.focus();
    }, [hideSuggestion]);

    const cycleSuggestion = useCallback((offset) => {
        const current = suggestionRef.current;
        if (!current || current.commands.length < 2) return;

        const count = current.commands.length;
        updateSuggestion({ ...current, index: (current.index + offset + count) % count });
    }, [updateSuggestion]);

    const handleGenerateCommand = () => {
        contextMenu.close();
        termRef.current?.focus();
        openSuggestionPrompt();
    };

    const suggestionActionsRef = useRef({});
    useEffect(() => {
        suggestionActionsRef.current = {
            openSuggestionPrompt, editSuggestionQuery, submitSuggestionQuery,
            acceptSuggestion, cycleSuggestion, hideSuggestion,
        };
    }, [openSuggestionPrompt, editSuggestionQuery, submitSuggestionQuery, acceptSuggestion, cycleSuggestion, hideSuggestion]);

    const handleMouseDown = (e) => {
        if (!["mouse", "mouseKeyboard"].includes(copyPasteBehaviorRef.current) || e.button !== 2 || e.ctrlKey) return;
        e.preventDefault();
        e.stopPropagation();
        void pasteFromClipboard();
        termRef.current?.focus();
    };

    const handleContextMenu = (e) => {
        if (["mouse", "mouseKeyboard"].includes(copyPasteBehaviorRef.current) && !e.ctrlKey) {
            e.preventDefault();
            e.stopPropagation();
            return;
        }
        if (isShared) return;
        e.preventDefault();
        e.stopPropagation();
        contextMenu.open(e, { x: e.clientX, y: e.clientY });
    };

    const copyToClipboard = (text) => {
        const fallbackCopy = () => {
            const textArea = document.createElement('textarea');
            textArea.value = text;
            textArea.style.cssText = 'position:fixed;left:-9999px;top:-9999px';
            document.body.appendChild(textArea);
            textArea.select();
            document.execCommand('copy');
            document.body.removeChild(textArea);
            termRef.current?.focus();
        };

        if (!navigator.clipboard?.writeText) {
            fallbackCopy();
            return;
        }
        navigator.clipboard.writeText(text).catch(fallbackCopy);
    };

    const handleCopy = () => {
        const selection = termRef.current?.getSelection();
        if (selection) copyToClipboard(selection);
        contextMenu.close();
        termRef.current?.focus();
    };

    const pasteText = (text) => {
        if (!text) return;
        clipboardTextRef.current = text;
        termRef.current?.paste(text);
    };

    const pasteFromClipboard = async () => {
        try {
            pasteText(await navigator.clipboard.readText());
        } catch {
            pasteText(clipboardTextRef.current);
        }
    };

    const handlePaste = async () => {
        await pasteFromClipboard();
        contextMenu.close();
        termRef.current?.focus();
    };

    const handlePasteIdentity = async () => {
        contextMenu.close();
        await fillIdentityPassword(null);
    };

    const handleSelectAll = () => {
        termRef.current?.selectAll();
        contextMenu.close();
        termRef.current?.focus();
    };

    const handleClearTerminal = () => {
        termRef.current?.clear();
        contextMenu.close();
        termRef.current?.focus();
    };

    const openSearch = useCallback(() => {
        setSearchOpen(true);
        setSearchFocusToken(token => token + 1);
    }, []);

    const closeSearch = useCallback(() => {
        setSearchOpen(false);
        setSearchResults(null);
        searchAddonRef.current?.clearDecorations();
        termRef.current?.focus();
    }, []);

    const handleOpenSearch = () => {
        contextMenu.close();
        openSearch();
    };

    const handleInsertSnippet = () => {
        contextMenu.close();
        setShowSnippetsMenu(true);
    };

    const handleSnippetSelect = (command) => {
        if (wsRef.current && wsRef.current.readyState === WebSocket.OPEN) {
            wsRef.current.send(command + '\r');
        }
        setShowSnippetsMenu(false);
        termRef.current?.focus();
    };

    const handleSendCtrlC = () => {
        if (wsRef.current && wsRef.current.readyState === WebSocket.OPEN) {
            wsRef.current.send('\x03');
        }
        contextMenu.close();
        termRef.current?.focus();
    };

    useEffect(() => {
        if (!sessionToken && !isShared) return;
        if (getSessionError?.(session.id)) return;

        let isCleaningUp = false;
        setConnectionError(null);

        const terminalTheme = getCurrentTheme();
        const isLightTerminalTheme = selectedTheme === "light";

        const term = new Xterm({
            allowProposedApi: true,
            linkHandler: { activate: openTerminalLink },
            cursorBlink: cursorBlink,
            cursorStyle: cursorStyle,
            fontSize: clampFontSize(effectiveFontSize + zoomOffsetRef.current),
            fontFamily: effectiveFont,
            theme: {
                background: (theme === "light" && isLightTerminalTheme) ? "#F3F3F3" : terminalTheme.background,
                foreground: (theme === "light" && isLightTerminalTheme) ? "#000000" : terminalTheme.foreground,
                black: terminalTheme.black,
                red: terminalTheme.red,
                green: terminalTheme.green,
                yellow: terminalTheme.yellow,
                blue: terminalTheme.blue,
                magenta: terminalTheme.magenta,
                cyan: terminalTheme.cyan,
                white: terminalTheme.white,
                brightBlack: terminalTheme.brightBlack,
                brightRed: terminalTheme.brightRed,
                brightGreen: terminalTheme.brightGreen,
                brightYellow: terminalTheme.brightYellow,
                brightBlue: terminalTheme.brightBlue,
                brightMagenta: terminalTheme.brightMagenta,
                brightCyan: terminalTheme.brightCyan,
                brightWhite: (theme === "light" && isLightTerminalTheme) ? "#464545" : terminalTheme.brightWhite,
                cursor: (theme === "light" && isLightTerminalTheme) ? "#000000" : terminalTheme.cursor
            },
        });

        termRef.current = term;

        const fitAddon = new FitAddon();
        term.loadAddon(fitAddon);

        const searchAddon = new SearchAddon();
        term.loadAddon(searchAddon);
        searchAddonRef.current = searchAddon;
        const searchResultsDisposable = searchAddon.onDidChangeResults(setSearchResults);

        term.loadAddon(new WebLinksAddon(openTerminalLink));
        term.loadAddon(new UnicodeGraphemesAddon());

        const imageAddon = new ImageAddon();
        term.loadAddon(imageAddon);
        registerInlineImageCursor(term, imageAddon);
        const normalizeInlineImages = createInlineImageNormalizer();
        term.open(ref.current);
        enableWebglRenderer(term);

        const computePasswordHintPosition = () => {
            const cell = term._core?._renderService?.dimensions?.css?.cell;
            const cellWidth = cell?.width || (ref.current?.clientWidth || 0) / (term.cols || 1);
            const cellHeight = cell?.height || (ref.current?.clientHeight || 0) / (term.rows || 1);

            return {
                left: term.buffer.active.cursorX * cellWidth,
                top: term.buffer.active.cursorY * cellHeight,
                width: cellWidth,
                height: cellHeight,
                spaceBelow: (term.rows - term.buffer.active.cursorY - 1) * cellHeight,
            };
        };

        computeAnchorRef.current = computePasswordHintPosition;

        const syncCursorAnchor = () => {
            const anchor = computePasswordHintPosition();
            setCursorAnchor(current => (current && current.left === anchor.left && current.top === anchor.top
                && current.width === anchor.width && current.height === anchor.height
                && current.spaceBelow === anchor.spaceBelow) ? current : anchor);
            if (suggestionRef.current) setSuggestionAnchor(anchor);
        };

        const handleResize = () => {
            fitAddon.fit();
            if (wsRef.current && wsRef.current.readyState === WebSocket.OPEN) {
                wsRef.current.send(`\x01${term.cols},${term.rows}`);
            }
            if (passwordPromptRef.current) movePasswordHint(computePasswordHintPosition());
            if (suggestionRef.current) setSuggestionAnchor(computePasswordHintPosition());
            syncCursorAnchor();
        };

        window.addEventListener("resize", handleResize);
        const resizeObserver = new ResizeObserver(() => {
            if (ws.readyState === ws.OPEN) handleResize();
        });
        resizeObserver.observe(ref.current);

        const applyFontSize = (size) => {
            const next = clampFontSize(size);
            if (next === term.options.fontSize) return;
            term.options.fontSize = next;
            zoomOffsetRef.current = next - effectiveFontSize;
            handleResize();
        };

        const zoomBy = (delta) => applyFontSize(term.options.fontSize + delta);
        const resetZoom = () => applyFontSize(effectiveFontSize);

        const handleWheelZoom = (event) => {
            if (!event.ctrlKey && !event.metaKey) return;
            event.preventDefault();
            event.stopPropagation();
            if (event.deltaY === 0) return;
            zoomBy(event.deltaY < 0 ? 1 : -1);
        };

        ref.current?.addEventListener("wheel", handleWheelZoom, { passive: false, capture: true });

        const handleNativePaste = (e) => {
            if (!nativePasteRequestedRef.current) return;
            nativePasteRequestedRef.current = false;
            const text = e.clipboardData?.getData('text');
            if (!text) return;
            e.preventDefault();
            e.stopImmediatePropagation();
            e.stopPropagation();
            pasteText(text);
        };
        ref.current?.addEventListener('paste', handleNativePaste, true);

        const handleCopyPasteKeydown = (event) => {
            if (!ref.current?.contains(document.activeElement)) return;

            const copyKeybind = copyKeybindRef.current;
            const pasteKeybind = pasteKeybindRef.current;
            const copyMatches = matchesKeybind(event, copyKeybind);
            const pasteMatches = matchesKeybind(event, pasteKeybind);
            if (!copyMatches && !pasteMatches) return;
            const supportsKeyboard = ["keyboard", "mouseKeyboard"].includes(copyPasteBehaviorRef.current);
            const supportsPasteKeymap = supportsKeyboard || copyPasteBehaviorRef.current === "smart";

            if (copyMatches) {
                event.preventDefault();
                event.stopImmediatePropagation();
                if (supportsKeyboard) {
                    const selection = term.getSelection();
                    if (selection) copyToClipboard(selection);
                }
                return;
            }

            if (!supportsPasteKeymap) {
                event.preventDefault();
                event.stopImmediatePropagation();
                return;
            }

            if (event.key.toLowerCase() === "v" && (event.ctrlKey || event.metaKey)) {
                nativePasteRequestedRef.current = true;
                event.stopImmediatePropagation();
                return;
            }

            event.preventDefault();
            event.stopImmediatePropagation();
            void pasteFromClipboard();
        };
        window.addEventListener("keydown", handleCopyPasteKeydown, true);

        let ws;

        const wsParams = session.joinSessionId
            ? { sessionToken, joinSessionId: session.joinSessionId }
            : isShared
                ? { shareId: session.shareId || session.id.split('/').pop() }
                : { sessionToken, sessionId: session.id };

        const wsUrl = getWebSocketUrl("/api/ws/term", wsParams);

        ws = openSocket(wsUrl);
        wsRef.current = ws;

        if (registerTerminalRef) {
            registerTerminalRef(session.id, { term, ws });
        }

        let interval = setInterval(() => {
            if (ws.readyState === ws.OPEN) handleResize();
        }, 300);

        ws.onopen = () => {
            ws.send(`\x01${term.cols},${term.rows}`);
        }

        const reportError = (message) => {
            connectionLoaderRef.current?.hide();
            markSessionErrored?.(session.id, message);
            setConnectionError({ message });
        };

        const reportEnded = () => {
            const message = t("common.errors.connection.endedDescription");
            connectionLoaderRef.current?.hide();
            markSessionErrored?.(session.id, message, { autoReconnect: false, ended: true });
            setConnectionError({ message, ended: true });
        };

        const cursorSyncDisposable = term.onCursorMove(syncCursorAnchor);

        const trackPasswordPrompt = (data) => {
            if (isShared || !passwordDetectionRef.current || passwordIdentitiesRef.current.length === 0) return;

            const cleaned = data.replace(ANSI_ESCAPE_REGEX, "").replace(CONTROL_CHAR_REGEX, "");
            promptLineRef.current = (promptLineRef.current + cleaned).split(/[\r\n]/).pop().slice(-256);

            if (PASSWORD_PROMPT_REGEX.test(promptLineRef.current)) {
                if (!passwordPromptRef.current) showPasswordHint(computePasswordHintPosition());
            } else {
                hidePasswordHint();
            }
        };

        ws.onclose = (event) => {
            clearInterval(interval);
            if (isCleaningUp) return;

            const closure = classifySessionClose(event.code, event.reason);
            if (!closure.ended) reportError(mapConnectionError(closure.reason, t));
            else if (closure.byRemote && sessionEndActionRef.current === "keep") reportEnded();
            else disconnectFromServer(session.id);
        };

        ws.onmessage = (event) => {
            const data = event.data;

            connectionLoaderRef.current?.hide();

            if (!hasNotifiedConnectedRef.current) {
                hasNotifiedConnectedRef.current = true;
                markSessionConnected?.(session.id);
            }

            if (data.startsWith("\x02")) {
                const prompt = data.substring(1);
                term.write(prompt);

                let totpCode = "";
                const onKey = term.onKey((key) => {
                    if (key.domEvent.key === "Enter") {
                        ws.send(`\x03${totpCode}`);
                        term.write("\r\n");
                        totpCode = "";
                        onKey.dispose();
                    } else if (key.domEvent.key === "Backspace" && totpCode.length > 0) {
                        totpCode = totpCode.slice(0, -1);
                        term.write("\b \b");
                    } else {
                        totpCode += key.key;
                        term.write(key.key);
                    }
                });
            } else {
                term.write(normalizeInlineImages(data), () => trackPasswordPrompt(data));

                if (progressParserRef.current && updateProgress) {
                    const progress = progressParserRef.current.parseData(data);
                    if (progress !== null) {
                        updateProgress(session.id, progress);
                    } else if (!progressParserRef.current.isTrackingProgress()) {
                        const currentProgress = progressParserRef.current.getProgress();
                        if (currentProgress === 0) {
                            updateProgress(session.id, 0);
                        }
                    }
                }
            }
        };

        term.onScroll(() => {
            hidePasswordHint();
            suggestionActionsRef.current.hideSuggestion?.();
        });
        const selectionDisposable = term.onSelectionChange(() => {
            if (!["mouse", "mouseKeyboard"].includes(copyPasteBehaviorRef.current) || searchOpenRef.current) return;
            const selection = term.getSelection();
            if (selection) copyToClipboard(selection);
        });


        term.onData((data) => {
            if (isAutomated) return;
            if (passwordPromptRef.current) hidePasswordHint();
            ws.send(data);

            if (broadcastModeRef.current && terminalRefs?.current) {
                Object.entries(terminalRefs.current).forEach(([sessionId, refs]) => {
                    if (sessionId !== session.id && refs.ws && refs.ws.readyState === WebSocket.OPEN) {
                        refs.ws.send(data);
                    }
                });
            }
        });

        term.attachCustomKeyEventHandler((event) => {
            if (event.type === "keydown") {
                if ((event.ctrlKey || event.metaKey) && !event.altKey) {
                    const zoomInKey = event.key === "+" || event.key === "=" || event.code === "NumpadAdd";
                    const zoomOutKey = event.key === "-" || event.code === "NumpadSubtract";
                    const zoomResetKey = event.key === "0" || event.code === "Numpad0";

                    if (zoomInKey || zoomOutKey || zoomResetKey) {
                        event.preventDefault();
                        event.stopPropagation();
                        if (zoomResetKey) resetZoom(); else zoomBy(zoomInKey ? 1 : -1);
                        return false;
                    }
                }

                if (passwordPromptRef.current) {
                    const hintItems = passwordIdentitiesRef.current;
                    const hintIndex = passwordHintIndexRef.current;

                    if (event.key === "Tab" || event.key === "Enter" || event.code === "NumpadEnter") {
                        event.preventDefault();
                        event.stopPropagation();
                        fillIdentityPasswordRef.current(hintItems[hintIndex]?.id);
                        return false;
                    }
                    if (event.key === "Escape") {
                        event.preventDefault();
                        event.stopPropagation();
                        hidePasswordHint();
                        return false;
                    }
                    if (hintItems.length > 1 && (event.key === "ArrowUp" || event.key === "ArrowDown")) {
                        event.preventDefault();
                        event.stopPropagation();
                        cyclePasswordHintRef.current(event.key === "ArrowUp" ? -1 : 1);
                        return false;
                    }
                }

                const activeSuggestion = suggestionRef.current;
                if (activeSuggestion) {
                    const actions = suggestionActionsRef.current;
                    const commands = activeSuggestion.commands;

                    event.preventDefault();
                    event.stopPropagation();

                    const retryKeybind = getParsedKeybind("ai-command");
                    if (retryKeybind && matchesKeybind(event, retryKeybind)) {
                        actions.submitSuggestionQuery?.();
                        return false;
                    }

                    if (event.key === "Escape") {
                        actions.hideSuggestion?.();
                    } else if (event.key === "Tab") {
                        if (commands.length) actions.acceptSuggestion?.(commands[activeSuggestion.index]);
                    } else if (event.key === "Enter") {
                        actions.submitSuggestionQuery?.();
                    } else if (event.key === "ArrowUp" || event.key === "ArrowDown") {
                        if (commands.length > 1) actions.cycleSuggestion?.(event.key === "ArrowUp" ? -1 : 1);
                    } else if (event.key === "Backspace") {
                        actions.editSuggestionQuery?.((query) => query.slice(0, -1));
                    } else if (event.key.length === 1 && !event.ctrlKey && !event.metaKey && !event.altKey) {
                        actions.editSuggestionQuery?.((query) => query + event.key);
                    }

                    return false;
                }



                if (copyPasteBehaviorRef.current === "smart" && event.key.toLowerCase() === "c"
                    && !event.shiftKey && !event.altKey
                    && (isMac() ? event.metaKey && !event.ctrlKey : event.ctrlKey && !event.metaKey)) {
                    const selection = term.getSelection();
                    if (selection) {
                        event.preventDefault();
                        event.stopPropagation();
                        copyToClipboard(selection);
                        term.clearSelection();
                        return false;
                    }
                }

                const aiKeybind = getParsedKeybind("ai-menu");
                if (aiKeybind && aiAvailableRef.current && matchesKeybind(event, aiKeybind)) return false;

                const aiCommandKeybind = getParsedKeybind("ai-command");
                if (aiCommandKeybind && aiAvailableRef.current && matchesKeybind(event, aiCommandKeybind)) {
                    event.preventDefault();
                    event.stopPropagation();
                    suggestionActionsRef.current.openSuggestionPrompt?.();
                    return false;
                }

                const searchKeybind = getParsedKeybind("terminal-search");
                if (searchKeybind && matchesKeybind(event, searchKeybind)) {
                    event.preventDefault();
                    event.stopPropagation();
                    openSearch();
                    return false;
                }

                const snippetsKeybind = getParsedKeybind("snippets");
                if (snippetsKeybind && matchesKeybind(event, snippetsKeybind)) {
                    event.preventDefault();
                    event.stopPropagation();
                    window.dispatchEvent(new CustomEvent('terminal-snippets-shortcut'));
                    return false;
                }

                const pasteIdentityKeybind = getParsedKeybind("paste-identity-password");
                if (pasteIdentityKeybind && passwordIdentitiesRef.current.length > 0 && matchesKeybind(event, pasteIdentityKeybind)) {
                    event.preventDefault();
                    event.stopPropagation();
                    fillIdentityPasswordRef.current(null);
                    return false;
                }

                const keyboardShortcutsKeybind = getParsedKeybind("keyboard-shortcuts");
                if (keyboardShortcutsKeybind && matchesKeybind(event, keyboardShortcutsKeybind)) {
                    event.preventDefault();
                    event.stopPropagation();
                    window.dispatchEvent(new CustomEvent('terminal-keyboard-shortcuts-shortcut'));
                    return false;
                }

                const currentLayoutMode = layoutModeRef.current;
                const currentOnBroadcastToggle = onBroadcastToggleRef.current;
                if (currentLayoutMode !== "single" && currentOnBroadcastToggle) {
                    const broadcastKeybind = getParsedKeybind("broadcast");
                    if (broadcastKeybind && matchesKeybind(event, broadcastKeybind)) {
                        event.preventDefault();
                        event.stopPropagation();
                        currentOnBroadcastToggle();
                        return false;
                    }
                }

                const currentOnFullscreenToggle = onFullscreenToggleRef.current;
                if (currentOnFullscreenToggle) {
                    const fullscreenKeybind = getParsedKeybind("fullscreen");
                    if (fullscreenKeybind && matchesKeybind(event, fullscreenKeybind)) {
                        event.preventDefault();
                        event.stopPropagation();
                        currentOnFullscreenToggle();
                        return false;
                    }
                }
            }
            return true;
        });

        return () => {
            isCleaningUp = true;
            passwordPromptRef.current = null;
            passwordHintIndexRef.current = -1;
            promptLineRef.current = "";
            if (registerTerminalRef) {
                registerTerminalRef(session.id, null);
            }
            window.removeEventListener("resize", handleResize);
            resizeObserver.disconnect();
            ref.current?.removeEventListener('paste', handleNativePaste, true);
            window.removeEventListener("keydown", handleCopyPasteKeydown, true);
            ref.current?.removeEventListener("wheel", handleWheelZoom, { capture: true });
            if (ws) {
                ws.onclose = null;
                ws.close();
            }
            cursorSyncDisposable.dispose();
            searchResultsDisposable.dispose();
            searchAddonRef.current = null;
            setSearchOpen(false);
            setSearchResults(null);
            selectionDisposable.dispose();
            term.dispose();
            clearInterval(interval);
            termRef.current = null;
            wsRef.current = null;
        };
    }, [sessionToken, effectiveFont, effectiveFontSize, cursorStyle, cursorBlink, selectedTheme, isShared]);

    return (
        <div className="xterm-container" onMouseDownCapture={handleMouseDown} onContextMenuCapture={handleContextMenu}>
            <ConnectionLoader sessionId={session.id} onReady={(loader) => { connectionLoaderRef.current = loader; }} />
            {connectionError && (
                <ConnectionError message={connectionError.message} ended={connectionError.ended}
                                 established={session.established}
                                 reconnectInfo={reconnectInfo}
                                 onClose={() => (closeSession || disconnectFromServer)(session.id)}
                                 onReconnect={canReconnect ? () => (reconnectNow || reconnectSession)(session.id) : undefined} />
            )}
            <div ref={ref} className="xterm-wrapper" />
            {searchOpen && (
                <TerminalSearch searchAddonRef={searchAddonRef} results={searchResults}
                                focusToken={searchFocusToken} onClose={closeSearch} />
            )}
            <TypingIndicators anchor={cursorAnchor} participants={typingParticipants} />
            {!isShared && passwordPrompt && passwordIdentities.length > 0 && (
                <PasswordFillHint
                    anchor={passwordPrompt}
                    items={passwordIdentities}
                    selectedIndex={passwordHintIndex}
                    onFill={fillIdentityPassword}
                    onCycle={cyclePasswordHint}
                    foreground={hintForeground}
                    fontFamily={effectiveFont}
                    fontSize={effectiveFontSize}
                />
            )}
            {isAutomated && <div className="automated-session-frame" aria-hidden="true" />}
            {!isShared && isAIAvailable() && suggestion && suggestionAnchor && (
                <CommandSuggestion
                    anchor={suggestionAnchor}
                    commands={suggestion.commands}
                    selectedIndex={suggestion.index}
                    query={suggestion.query}
                    loading={suggestion.loading}
                    error={suggestion.error}
                    onAccept={acceptSuggestion}
                    onCycle={cycleSuggestion}
                    foreground={hintForeground}
                    fontFamily={effectiveFont}
                    fontSize={effectiveFontSize}
                />
            )}
            {!isShared && (
                <ContextMenu
                    isOpen={contextMenu.isOpen}
                    position={contextMenu.position}
                    onClose={contextMenu.close}
                    trigger={contextMenu.triggerRef}
                >
                    <ContextMenuItem
                        icon={mdiContentCopy}
                        label={t('servers.fileManager.contextMenu.copy')}
                        onClick={handleCopy}
                        disabled={!termRef.current?.getSelection()}
                    />
                    <ContextMenuItem
                        icon={mdiContentPaste}
                        label={t('servers.fileManager.contextMenu.paste')}
                        onClick={handlePaste}
                    />
                    <ContextMenuItem
                        icon={mdiSelectAll}
                        label={t('servers.fileManager.contextMenu.selectAll')}
                        onClick={handleSelectAll}
                    />
                    <ContextMenuItem
                        icon={mdiTextSearch}
                        label={t('servers.terminalSearch.open')}
                        onClick={handleOpenSearch}
                    />
                    <ContextMenuSeparator />
                    <ContextMenuItem
                        icon={mdiCodeBrackets}
                        label={t('servers.fileManager.contextMenu.insertSnippet')}
                        onClick={handleInsertSnippet}
                    />
                    {isAIAvailable() && (
                        <ContextMenuItem
                            icon={mdiAutoFix}
                            label={t('servers.commandSuggestion.open')}
                            onClick={handleGenerateCommand}
                        />
                    )}
                    {isAIAvailable() && (
                        <ContextMenuItem
                            icon={mdiRobotHappyOutline}
                            label={t('servers.aiAssistant.open')}
                            onClick={handleOpenAIAssistant}
                        />
                    )}
                    {passwordIdentities.length > 0 && (
                        <ContextMenuItem
                            icon={mdiKey}
                            label={t('servers.contextMenu.pasteIdentityPassword')}
                            onClick={handlePasteIdentity}
                        />
                    )}
                    <ContextMenuSeparator />
                    <ContextMenuItem
                        icon={mdiKeyboard}
                        label={t('servers.fileManager.contextMenu.sendCtrlC')}
                        onClick={handleSendCtrlC}
                    />
                    <ContextMenuItem
                        icon={mdiDelete}
                        label={t('servers.fileManager.contextMenu.clearTerminal')}
                        onClick={handleClearTerminal}
                    />
                    {onOpenSftp && (
                        <>
                            <ContextMenuSeparator />
                            <ContextMenuItem
                                icon={mdiFolderOpen}
                                label={t('servers.tabs.contextMenu.openSftp')}
                                onClick={() => { contextMenu.close(); onOpenSftp(); }}
                            />
                        </>
                    )}
                </ContextMenu>
            )}
            {!isShared && (
                <SnippetsMenu
                    visible={showSnippetsMenu}
                    onSelect={handleSnippetSelect}
                    onClose={() => setShowSnippetsMenu(false)}
                    activeSession={session}
                />
            )}
        </div>
    );
};

export default XtermRenderer;
