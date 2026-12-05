import "./styles.sass";
import ServerList from "@/pages/Servers/components/ServerList";
import { useContext, useEffect, useState, useCallback, useRef, lazy, Suspense } from "react";
import { createPortal } from "react-dom";
import WelcomePanel from "@/pages/Servers/components/WelcomePanel";
import ViewContainer from "@/pages/Servers/components/ViewContainer";
import { lazyDialog } from "@/common/utils/lazyDialog.jsx";
import { useSessionLayout } from "@/pages/Servers/components/ViewContainer/hooks/useSessionLayout.js";
import { useActiveSessions } from "@/common/contexts/SessionContext.jsx";
import { useLiveSessions } from "@/common/contexts/LiveSessionContext.jsx";
import { usePreferences } from "@/common/contexts/PreferencesContext.jsx";
import { useAutoReconnect } from "@/common/hooks/useAutoReconnect.js";
import { useLocation, useNavigate } from "react-router-dom";
import { ServerContext } from "@/common/contexts/ServerContext.jsx";
import { StateStreamContext, STATE_TYPES } from "@/common/contexts/StateStreamContext.jsx";
import { isTauri } from "@/common/utils/TauriUtil.js";
import { getTabId, getBrowserId, requiresIdentity, canConnectWithoutPrompt } from "@/common/utils/ConnectionUtil.js";
import { postRequest, deleteRequest } from "@/common/utils/RequestUtil";
import { getExpectedDisplaySize, resolveScale, resolveScaleSetting, scaleToDpi } from "@/common/utils/displayScale.js";

const ServerDialog = lazyDialog(() => import("@/pages/Servers/components/ServerDialog"));
const SSHConfigImportDialog = lazyDialog(() => import("@/pages/Servers/components/SSHConfigImportDialog"));
const ConnectionReasonDialog = lazyDialog(() => import("@/pages/Servers/components/ConnectionReasonDialog"), (props) => props.isOpen);
const DirectConnectDialog = lazyDialog(() => import("@/pages/Servers/components/DirectConnectDialog"));
const FileEditorWindow = lazy(() => import("@/common/components/FileEditorWindow"));
const FilePreviewWindow = lazy(() => import("@/common/components/FilePreviewWindow"));

const makeReconnectKey = () => {
    const values = new Uint32Array(4);
    crypto.getRandomValues(values);
    return `rk-${Array.from(values, value => value.toString(36)).join("-")}`;
};

const getConnectionVersion = (session) => session?.connectionVersion ?? 0;

const MISSING_SESSION_GRACE = 2000;

const defaultIdentity = (server) => server.identities?.length ? { id: server.identities[0] } : null;

const isLocalSession = (session) => session.type === "notes" || session.isJoined;

const upsertSession = (sessions, session) => {
    const index = sessions.findIndex(current => current.id === session.id);
    if (index === -1) return [...sessions, session];

    const next = [...sessions];
    next[index] = { ...sessions[index], ...session };
    return next;
};

export const Servers = () => {

    const [serverDialogOpen, setServerDialogOpen] = useState(false);
    const [serverDialogProtocol, setServerDialogProtocol] = useState(null);
    const [sshConfigImportDialogOpen, setSSHConfigImportDialogOpen] = useState(false);
    const [connectionReasonDialogOpen, setConnectionReasonDialogOpen] = useState(false);
    const [directConnectDialogOpen, setDirectConnectDialogOpen] = useState(false);
    const [directConnectServer, setDirectConnectServer] = useState(null);
    const [directConnectPlacement, setDirectConnectPlacement] = useState(null);
    const [pendingConnection, setPendingConnection] = useState(null);
    const [openFileEditors, setOpenFileEditors] = useState([]);
    const [mobileServerListOpen, setMobileServerListOpen] = useState(false);
    const [leftPaneSlot, setLeftPaneSlot] = useState(null);

    const [currentFolderId, setCurrentFolderId] = useState(null);
    const [currentOrganizationId, setCurrentOrganizationId] = useState(null);
    const [editServerId, setEditServerId] = useState(null);
    const { activeSessions, setActiveSessions, activeSessionId, setActiveSessionId, poppedOutSessions } = useActiveSessions();
    const { liveSessions } = useLiveSessions();
    const { getServerById, servers } = useContext(ServerContext);
    const { registerHandler, isConnected } = useContext(StateStreamContext);
    const { autoReconnect, defaultDisplayScale } = usePreferences();
    const defaultDisplayScaleRef = useRef(defaultDisplayScale);
    useEffect(() => {
        defaultDisplayScaleRef.current = defaultDisplayScale;
    }, [defaultDisplayScale]);
    const sessionLayout = useSessionLayout();
    const location = useLocation();
    const navigate = useNavigate();

    const [hibernatedSessions, setHibernatedSessions] = useState([]);
    const dismissedSessionsRef = useRef(new Map());
    const removalRequestsRef = useRef(new Set());
    const missingSinceRef = useRef(new Map());
    const missingTimerRef = useRef(null);
    const latestConnectionsRef = useRef(null);
    const connectionsHandlerRef = useRef(null);
    const erroredSessionsRef = useRef(new Map());
    const autoReconnectRef = useRef(null);
    const activeSessionsRef = useRef(activeSessions);
    const reconnectingKeysRef = useRef(new Map());

    useEffect(() => {
        activeSessionsRef.current = activeSessions;
        for (const session of activeSessions) {
            const targetVersion = reconnectingKeysRef.current.get(session.reconnectKey);
            if (targetVersion !== undefined && getConnectionVersion(session) >= targetVersion) {
                reconnectingKeysRef.current.delete(session.reconnectKey);
            }
        }
    }, [activeSessions]);

    const markSessionErrored = useCallback((sessionId, message, {
        autoReconnect: shouldAutoReconnect = true,
        ended = false,
        connectionVersion = null,
    } = {}) => {
        const session = activeSessionsRef.current.find(current => current.id === sessionId);
        if (!session || session.trustChallenge) return;
        const currentVersion = getConnectionVersion(session);
        const reportedVersion = connectionVersion ?? currentVersion;
        const targetVersion = reconnectingKeysRef.current.get(session.reconnectKey);
        if (targetVersion !== undefined && reportedVersion < targetVersion) return;
        if (reportedVersion !== currentVersion) return;
        if (targetVersion !== undefined) reconnectingKeysRef.current.delete(session.reconnectKey);
        if (erroredSessionsRef.current.has(sessionId)) return;
        erroredSessionsRef.current.set(sessionId, {
            message,
            ended,
            autoReconnect: shouldAutoReconnect,
        });
        if (shouldAutoReconnect) autoReconnectRef.current?.handleSessionErrored(sessionId);
    }, []);

    const clearSessionError = useCallback((sessionId) => {
        erroredSessionsRef.current.delete(sessionId);
    }, []);

    const requestSessionRemoval = useCallback((sessionId) => {
        if (removalRequestsRef.current.has(sessionId)) return;
        removalRequestsRef.current.add(sessionId);
        deleteRequest(`/connections/${sessionId}`)
            .catch(error => console.debug("Session deletion request failed:", error))
            .finally(() => removalRequestsRef.current.delete(sessionId));
    }, []);

    const getSessionError = useCallback((sessionId) => {
        return erroredSessionsRef.current.get(sessionId) || null;
    }, []);

    const visibleSessions = activeSessions.filter(s => !poppedOutSessions.includes(s.id));

    useEffect(() => {
        const handleToggle = () => setMobileServerListOpen(prev => !prev);
        window.addEventListener('toggleServerList', handleToggle);
        return () => window.removeEventListener('toggleServerList', handleToggle);
    }, []);

    useEffect(() => {
        setLeftPaneSlot(document.getElementById("left-pane-slot"));
    }, []);

    const handleConnectionsUpdate = useCallback((sessions) => {
        if (!servers) return;
        const mappedSessions = sessions.map(session => {
            const server = getServerById(session.entryId);
            if (!server) return null;
            if (session.trustChallenge) clearSessionError(session.sessionId);
            return {
                id: session.sessionId,
                connectionGeneration: session.connectionGeneration ?? 0,
                server,
                identity: session.configuration.identityId,
                connectionReason: session.configuration.connectionReason || null,
                isHibernated: session.isHibernated,
                lastActivity: session.lastActivity,
                type: session.configuration.type || undefined,
                organizationId: session.organizationId,
                organizationName: session.organizationName,
                osName: session.osName || null,
                scriptId: session.configuration.scriptId || undefined,
                shareId: session.shareId || null,
                shareWritable: session.shareWritable || false,
                participants: session.participants || [],
                automated: session.automated === true,
                origin: session.origin || null,
                trustChallenge: session.trustChallenge || null,
                established: session.established === true,
            };
        }).filter(Boolean);

        latestConnectionsRef.current = sessions;
        const dismissedSessions = dismissedSessionsRef.current;
        const listedIds = new Set(sessions.map(s => s.sessionId));
        dismissedSessions.forEach((dismissal, id) => {
            if (!listedIds.has(id)) dismissedSessions.delete(id);
            else if (dismissal.remove) requestSessionRemoval(id);
        });

        const activeMapped = mappedSessions.filter(s => !s.isHibernated && !dismissedSessions.has(s.id));
        const hibernatedMapped = mappedSessions.filter(s => s.isHibernated);
        const hibernatedIds = new Set(hibernatedMapped.map(s => s.id));
        const now = Date.now();
        let mergedSessions = [];

        const reconnectedElsewhere = new Set(activeMapped.filter(update => {
            const existing = activeSessionsRef.current.find(current => current.id === update.id);
            return existing
                && erroredSessionsRef.current.has(update.id)
                && !reconnectingKeysRef.current.has(existing.reconnectKey)
                && update.connectionGeneration > (existing.connectionGeneration ?? 0);
        }).map(update => update.id));
        reconnectedElsewhere.forEach(clearSessionError);

        setActiveSessions(prev => {
            const listed = new Map(activeMapped.map(s => [s.id, s]));
            const merged = [];
            for (const existing of prev) {
                const update = listed.get(existing.id);
                if (update) {
                    listed.delete(existing.id);
                    missingSinceRef.current.delete(existing.id);
                    merged.push({
                        ...update,
                        reconnectKey: existing.reconnectKey,
                        connectionVersion: (existing.connectionVersion || 0) + (reconnectedElsewhere.has(existing.id) ? 1 : 0),
                        scriptId: existing.scriptId || update.scriptId,
                        scriptName: existing.scriptName,
                        osName: update.osName || existing.osName,
                        established: existing.established || update.established,
                    });
                    continue;
                }
                if (isLocalSession(existing) || erroredSessionsRef.current.has(existing.id)) {
                    merged.push(existing);
                    continue;
                }
                if (hibernatedIds.has(existing.id)) continue;
                const missingSince = missingSinceRef.current.get(existing.id) ?? now;
                missingSinceRef.current.set(existing.id, missingSince);
                if (now - missingSince >= MISSING_SESSION_GRACE) {
                    missingSinceRef.current.delete(existing.id);
                    continue;
                }
                merged.push(existing);
                missingTimerRef.current ??= setTimeout(() => {
                    missingTimerRef.current = null;
                    if (latestConnectionsRef.current) connectionsHandlerRef.current?.(latestConnectionsRef.current);
                }, MISSING_SESSION_GRACE);
            }
            for (const added of listed.values()) merged.push({ ...added, reconnectKey: makeReconnectKey() });
            mergedSessions = merged;
            return merged;
        });
        setHibernatedSessions(hibernatedMapped);

        setActiveSessionId(prev => {
            if (prev && mergedSessions.some(s => s.id === prev)) return prev;
            return mergedSessions.at(-1)?.id || null;
        });
    }, [servers, getServerById, setActiveSessions, setActiveSessionId, clearSessionError, requestSessionRemoval]);

    useEffect(() => {
        connectionsHandlerRef.current = handleConnectionsUpdate;
    }, [handleConnectionsUpdate]);

    useEffect(() => () => clearTimeout(missingTimerRef.current), []);

    useEffect(() => {
        if (servers) return registerHandler(STATE_TYPES.CONNECTIONS, handleConnectionsUpdate);
    }, [servers, registerHandler, handleConnectionsUpdate]);

    const findOrganizationForServer = (serverIdNum, entries, currentOrg = null) => {
        for (const entry of entries) {
            if ((entry.type === "server" || entry.type === "pve-server") && entry.id === serverIdNum) {
                return currentOrg;
            } else if (entry.type === "organization") {
                const found = findOrganizationForServer(serverIdNum, entry.entries, entry);
                if (found) return found;
            } else if (entry.type === "folder" && entry.entries) {
                const found = findOrganizationForServer(serverIdNum, entry.entries, currentOrg);
                if (found) return found;
            }
        }
        return null;
    };

    const checkConnectionReasonRequired = (serverId, servers) => {
        if (!servers || !serverId) return false;

        return findOrganizationForServer(parseInt(serverId), servers)?.requireConnectionReason || false;
    };

    const connectToServer = async (serverId, identity, overrideRenderer, placement = null) => {
        const server = getServerById(serverId);
        if (!server) return;
        identity ??= defaultIdentity(server);

        const hibernated = hibernatedSessions.find(s => s.server.id === serverId && s.identity === identity?.id);
        if (hibernated) {
            sessionLayout.placeSession(hibernated.id, placement);
            resumeConnection(hibernated.id);
            return;
        }

        if (server && !canConnectWithoutPrompt(server)) {
            openDirectConnect(server, placement);
            return;
        }

        initiateConnection({ server: { ...server, renderer: overrideRenderer || server.renderer }, identity, placement });
    };

    const connectFromDrop = (serverId, placement) => {
        const server = getServerById(serverId);
        if (!server) return;
        connectToServer(server.id, null, undefined, placement);
    };

    useEffect(() => {
        const liveIds = new Set(liveSessions.map(session => session.id));
        const staleIds = new Set(activeSessions
            .filter(s => s.isJoined && !liveIds.has(s.joinSessionId))
            .map(s => s.id));
        if (!staleIds.size) return;

        const remaining = activeSessions.filter(s => !staleIds.has(s.id));
        setActiveSessions(remaining);
        setActiveSessionId(current => staleIds.has(current) ? remaining.at(-1)?.id || null : current);
    }, [liveSessions, activeSessions, setActiveSessions, setActiveSessionId]);

    const joinLiveSession = (liveSession) => {
        const tabId = `join-${liveSession.id}`;

        setActiveSessions(prevSessions => {
            if (prevSessions.some(s => s.id === tabId)) return prevSessions;
            return [...prevSessions, {
                id: tabId,
                joinSessionId: liveSession.id,
                isJoined: true,
                writable: liveSession.writable,
                owner: liveSession.owner,
                server: {
                    id: liveSession.entryId,
                    name: liveSession.entryName,
                    icon: liveSession.icon,
                    type: liveSession.protocol,
                    renderer: liveSession.renderer,
                },
                type: liveSession.type || undefined,
                organizationId: liveSession.organizationId,
                organizationName: liveSession.organizationName,
            }];
        });
        setActiveSessionId(tabId);
    };

    const openSFTP = async (server, identity) => {
        initiateConnection({ server: getServerById(server), identity, type: "sftp" });
    };

    const openBrowser = async (server, identity) => {
        initiateConnection({ server: getServerById(server), identity, type: "web" });
    };

    const performConnection = async (options, connectionReason = null) => {
        const { server, identity = null, type = null, directIdentity = null, scriptId = null, scriptName = null, placement = null, reconnectSessionId = null, reconnectKey: existingReconnectKey = null, connectionGeneration = null } = options;
        try {
            const existingSession = activeSessionsRef.current.find(s => s.id === reconnectSessionId);
            const displaySize = getExpectedDisplaySize();
            const payload = {
                entryId: server.id,
                identityId: identity?.id,
                connectionReason,
                type,
                tabId: getTabId(),
                browserId: getBrowserId(),
                trustPrompt: true,
                displayDpi: scaleToDpi(resolveScale(resolveScaleSetting(server.id, server.displayScale, defaultDisplayScaleRef.current))),
                ...(displaySize && { displayWidth: displaySize.width, displayHeight: displaySize.height }),
                ...(reconnectSessionId && { connectionGeneration: connectionGeneration ?? existingSession?.connectionGeneration ?? 0 }),
            };

            if (directIdentity) payload.directIdentity = directIdentity;
            if (scriptId) payload.scriptId = scriptId;
            const endpoint = reconnectSessionId ? `/connections/${reconnectSessionId}/reconnect` : "/connections";
            const session = await postRequest(endpoint, payload);

            const organization = findOrganizationForServer(server.id, servers);
            const organizationId = organization ? parseInt(organization.id.split("-")[1]) : null;

            const reconnectKey = existingReconnectKey || existingSession?.reconnectKey || makeReconnectKey();

            const sessionData = {
                server,
                identity: identity?.id,
                connectionReason: connectionReason || null,
                id: session.sessionId,
                type: type || undefined,
                organizationId: organizationId,
                organizationName: organization?.name || null,
                scriptId: scriptId || undefined,
                scriptName: scriptName || undefined,
                reconnectKey,
                connectionGeneration: session.connectionGeneration ?? 0,
                connectionVersion: reconnectSessionId ? (existingSession?.connectionVersion || 0) + 1 : 0,
            };

            if (reconnectSessionId) {
                if (!activeSessionsRef.current.some(current => current.id === reconnectSessionId)) {
                    requestSessionRemoval(session.sessionId);
                    return false;
                }
                clearSessionError(reconnectSessionId);
                setActiveSessions(prevSessions => upsertSession(prevSessions, sessionData));
                return true;
            }

            sessionLayout.placeSession(session.sessionId, placement);
            setActiveSessions(prevSessions => upsertSession(prevSessions, sessionData));
            setActiveSessionId(session.sessionId);
            return true;
        } catch (error) {
            if (reconnectSessionId && error?.code === "SESSION_CLOSED") {
                disconnectFromServer(reconnectSessionId, { force: true });
                return false;
            }
            console.error("Failed to connect session", error);
            return false;
        }
    };

    const initiateConnection = async (options) => {
        if (!options.server) return { connected: false, deferred: true };

        const requiresReason = checkConnectionReasonRequired(options.server.id, servers);
        if (requiresReason && !options.connectionReason) {
            setPendingConnection(options);
            setConnectionReasonDialogOpen(true);
            return { connected: false, deferred: true };
        }

        const connected = await performConnection(options, options.connectionReason ?? null);
        return { connected, deferred: false };
    };

    const runScript = async (serverId, identityId, scriptId) => {
        const server = getServerById(serverId);
        if (!server) {
            console.error("Server not found");
            return;
        }

        initiateConnection({ server, identity: { id: identityId }, scriptId });
    };

    const resumeConnection = async (sessionId) => {
        dismissedSessionsRef.current.delete(sessionId);
        try {
            await postRequest(`/connections/${sessionId}/resume`, {
                tabId: getTabId(),
                browserId: getBrowserId(),
            });
            setActiveSessionId(sessionId);
        } catch (error) {
            console.error("Failed to resume session", error);
        }
    };

    const handleConnectionReasonProvided = (reason) => {
        if (pendingConnection) {
            const connection = pendingConnection;
            void performConnection(connection, reason).then((connected) => {
                if (!connected && connection.reconnectKey) {
                    reconnectingKeysRef.current.delete(connection.reconnectKey);
                }
            });
            setPendingConnection(null);
        }
        setConnectionReasonDialogOpen(false);
    };

    const handleConnectionReasonCanceled = () => {
        if (pendingConnection?.reconnectKey) {
            reconnectingKeysRef.current.delete(pendingConnection.reconnectKey);
        }
        setPendingConnection(null);
        setConnectionReasonDialogOpen(false);
    };

    const disconnectFromServer = useCallback((sessionId, { force = false, connectionVersion = null } = {}) => {
        const session = activeSessionsRef.current.find(current => current.id === sessionId);
        if (!force && session?.trustChallenge) return;
        if (!force && session) {
            const currentVersion = getConnectionVersion(session);
            const reportedVersion = connectionVersion ?? currentVersion;
            const targetVersion = reconnectingKeysRef.current.get(session.reconnectKey);
            if (targetVersion !== undefined && reportedVersion < targetVersion) return;
            if (reportedVersion !== currentVersion) return;
            if (targetVersion !== undefined) reconnectingKeysRef.current.delete(session.reconnectKey);
        }

        if (session && !isLocalSession(session) && !dismissedSessionsRef.current.has(sessionId)) {
            dismissedSessionsRef.current.set(sessionId, { remove: false });
        }
        missingSinceRef.current.delete(sessionId);
        clearSessionError(sessionId);
        setActiveSessions(prev => {
            const newSessions = prev.filter(session => session.id !== sessionId);
            setActiveSessionId(currentActiveId => {
                if (newSessions.length === 0) return null;
                if (sessionId === currentActiveId) return newSessions.at(-1)?.id || null;
                return currentActiveId;
            });
            return newSessions;
        });
    }, [setActiveSessions, setActiveSessionId, clearSessionError]);

    const closeSession = useCallback((sessionId) => {
        const session = activeSessionsRef.current.find(s => s.id === sessionId);
        if (session && !isLocalSession(session)) {
            dismissedSessionsRef.current.set(sessionId, { remove: true });
            requestSessionRemoval(sessionId);
        }
        disconnectFromServer(sessionId, { force: true });
    }, [disconnectFromServer, requestSessionRemoval]);

    const reconnectSession = async (sessionId) => {
        const session = activeSessionsRef.current.find(s => s.id === sessionId);
        if (!session || session.type === "notes" || session.isJoined || reconnectingKeysRef.current.has(session.reconnectKey)) {
            return { connected: false, deferred: true };
        }

        reconnectingKeysRef.current.set(session.reconnectKey, getConnectionVersion(session) + 1);
        const result = await initiateConnection({
            server: session.server,
            identity: session.identity ? { id: session.identity } : null,
            type: session.type ?? null,
            scriptId: session.scriptId ?? null,
            scriptName: session.scriptName ?? null,
            reconnectSessionId: sessionId,
            reconnectKey: session.reconnectKey,
            connectionReason: session.connectionReason,
            connectionGeneration: session.connectionGeneration ?? 0,
        });
        if (!result.connected && !result.deferred) {
            reconnectingKeysRef.current.delete(session.reconnectKey);
        }
        return result;
    };

    const markSessionConnected = useCallback((sessionId, connectionVersion = null) => {
        const session = activeSessionsRef.current.find(current => current.id === sessionId);
        if (!session) return;
        const currentVersion = getConnectionVersion(session);
        const reportedVersion = connectionVersion ?? currentVersion;
        if (reportedVersion !== currentVersion) return;
        const targetVersion = reconnectingKeysRef.current.get(session.reconnectKey);
        if (targetVersion !== undefined && reportedVersion >= targetVersion) {
            reconnectingKeysRef.current.delete(session.reconnectKey);
        }
        autoReconnectRef.current?.markSessionConnected(sessionId);
    }, []);

    const autoReconnectApi = useAutoReconnect({
        activeSessions,
        reconnectSession,
        getSessionErrorInfo: getSessionError,
        enabled: autoReconnect,
        serverConnected: isConnected,
    });
    useEffect(() => {
        autoReconnectRef.current = autoReconnectApi;
    });

    const openNotes = (serverId) => {
        const server = getServerById(serverId);
        if (!server) return;

        const notesId = `notes-${serverId}`;
        const existing = activeSessions.find(s => s.id === notesId);
        if (existing) {
            setActiveSessionId(notesId);
            return;
        }

        const organization = findOrganizationForServer(server.id, servers);
        const organizationId = organization ? parseInt(organization.id.split("-")[1]) : null;

        const sessionData = {
            server,
            id: notesId,
            type: "notes",
            organizationId,
            organizationName: organization?.name || null,
        };

        setActiveSessions(prev => [...prev, sessionData]);
        setActiveSessionId(notesId);
    };

    const hibernateSession = async (sessionId) => {
        try {
            await postRequest(`/connections/${sessionId}/hibernate`);
        } catch (error) {
            console.error("Failed to hibernate session", error);
        }
    };

    const duplicateSession = async (sessionId) => {
        try {
            const result = await postRequest(`/connections/${sessionId}/duplicate`, {
                tabId: getTabId(),
                browserId: getBrowserId(),
            });

            if (result?.sessionId) {
                const originalSession = activeSessions.find(s => s.id === sessionId);
                if (originalSession) {
                    const sessionData = {
                        ...originalSession,
                        id: result.sessionId,
                        shareId: null,
                        shareWritable: false,
                    };
                    setActiveSessions(prevSessions => upsertSession(prevSessions, sessionData));
                    setActiveSessionId(result.sessionId);
                }
            }
        } catch (error) {
            console.error("Failed to duplicate session", error);
        }
    };

    const openTerminalFromFileManager = async (sessionId, path) => {
        try {
            const originalSession = activeSessions.find(s => s.id === sessionId);
            if (!originalSession) {
                console.error("Original session not found");
                return;
            }

            const payload = {
                entryId: originalSession.server.id,
                identityId: originalSession.identity,
                type: "terminal",
                startPath: path,
                tabId: getTabId(),
                browserId: getBrowserId(),
                trustPrompt: true,
            };

            const session = await postRequest("/connections", payload);

            const sessionData = {
                server: { ...originalSession.server, renderer: "terminal" },
                identity: originalSession.identity,
                id: session.sessionId,
                type: "terminal",
                organizationId: originalSession.organizationId,
                organizationName: originalSession.organizationName,
            };

            setActiveSessions(prevSessions => upsertSession(prevSessions, sessionData));
            setActiveSessionId(session.sessionId);
        } catch (error) {
            console.error("Failed to open terminal from file manager", error);
        }
    };

    const closeDialog = () => {
        setServerDialogOpen(false);
        setServerDialogProtocol(null);
        setCurrentFolderId(null);
        setEditServerId(null);
    };

    const closeSSHConfigImportDialog = () => {
        setSSHConfigImportDialogOpen(false);
        setCurrentFolderId(null);
    };

    const openDirectConnect = (server, placement = null) => {
        if (!requiresIdentity(server)) {
            initiateConnection({ server, placement });
            return;
        }

        setDirectConnectServer(server);
        setDirectConnectPlacement(placement);
        setDirectConnectDialogOpen(true);
    };

    const openPortForward = async (server) => {
        if (!isTauri()) return;
        try {
            const { invoke } = await import("@tauri-apps/api/core");
            await invoke("open_tunnel_window", { 
                entryId: server.id,
                entryName: server.name 
            });
        } catch (error) {
            console.error("Failed to open port forward window", error);
        }
    };

    const closeDirectConnectDialog = () => {
        setDirectConnectDialogOpen(false);
        setDirectConnectServer(null);
        setDirectConnectPlacement(null);
    };

    const handleDirectConnect = (directIdentity) => {
        initiateConnection({ server: directConnectServer, directIdentity, placement: directConnectPlacement });
    };

    useEffect(() => {
        if (!servers) return;

        const params = new URLSearchParams(location.search);
        const connectId = params.get("connectId");

        if (connectId) {
            navigate("/servers", { replace: true });

            const handleAutoConnect = async () => {
                const server = getServerById(connectId);

                if (server && canConnectWithoutPrompt(server)) {
                    initiateConnection({ server, identity: defaultIdentity(server) });
                }
            };

            handleAutoConnect();
        }
    }, [servers, location.search]);

    return (
        <div className="server-page">
            <ServerDialog open={serverDialogOpen} onClose={closeDialog} currentFolderId={currentFolderId}
                          currentOrganizationId={currentOrganizationId} editServerId={editServerId}
                          initialProtocol={serverDialogProtocol} />
            <SSHConfigImportDialog open={sshConfigImportDialogOpen} onClose={closeSSHConfigImportDialog}
                                   currentFolderId={currentFolderId}
                                   currentOrganizationId={currentOrganizationId} />
            <DirectConnectDialog
                open={directConnectDialogOpen}
                onClose={closeDirectConnectDialog}
                server={directConnectServer}
                onConnect={handleDirectConnect}
            />
            <ConnectionReasonDialog
                isOpen={connectionReasonDialogOpen}
                onClose={handleConnectionReasonCanceled}
                onConnect={handleConnectionReasonProvided}
                serverName={pendingConnection?.server?.name || "Unknown Server"}
            />
            {leftPaneSlot && createPortal(
                <ServerList setServerDialogOpen={(protocol = null) => {
                    setServerDialogProtocol(protocol);
                    setServerDialogOpen(true);
                }}
                            connectToServer={connectToServer}
                            setSSHConfigImportDialogOpen={() => setSSHConfigImportDialogOpen(true)}
                            setCurrentFolderId={setCurrentFolderId} setCurrentOrganizationId={setCurrentOrganizationId}
                            setEditServerId={setEditServerId} openSFTP={openSFTP} openBrowser={openBrowser}
                            hibernatedSessions={hibernatedSessions} resumeSession={resumeConnection}
                            joinLiveSession={joinLiveSession}
                            openDirectConnect={openDirectConnect} runScript={runScript}
                            openNotes={openNotes}
                            openPortForward={isTauri() ? openPortForward : undefined}
                            mobileOpen={mobileServerListOpen} setMobileOpen={setMobileServerListOpen} />,
                leftPaneSlot
            )}
            {visibleSessions.length === 0 && 
                <WelcomePanel 
                    connectToServer={connectToServer} 
                    hibernatedSessions={hibernatedSessions} 
                    resumeSession={resumeConnection}
                    openSFTP={openSFTP}
                    openBrowser={openBrowser}
                    openDirectConnect={openDirectConnect}
                />
            }
            {visibleSessions.length > 0 &&
                <ViewContainer activeSessions={visibleSessions} disconnectFromServer={disconnectFromServer}
                               closeSession={closeSession} reconnectSession={reconnectSession}
                               activeSessionId={activeSessionId} setActiveSessionId={setActiveSessionId}
                               hibernateSession={hibernateSession} duplicateSession={duplicateSession}
                               openNotes={openNotes}
                               markSessionErrored={markSessionErrored}
                               getSessionError={getSessionError}
                               markSessionConnected={markSessionConnected}
                               reconnectNow={autoReconnectApi.reconnectNow}
                               reconnectStates={autoReconnectApi.reconnectStates}
                               setOpenFileEditors={setOpenFileEditors}
                               openTerminalFromFileManager={openTerminalFromFileManager}
                               sessionLayout={sessionLayout}
                               connectFromDrop={connectFromDrop} />}
            <Suspense fallback={null}>{openFileEditors.map((editor, index) => (
                editor.type === "preview" ? (
                    <FilePreviewWindow
                        key={editor.id}
                        file={editor.file}
                        session={editor.session}
                        onClose={() => setOpenFileEditors(prev => prev.filter(e => e.id !== editor.id))}
                    />
                ) : (
                    <FileEditorWindow
                        key={editor.id}
                        file={editor.file}
                        session={editor.session}
                        onClose={() => setOpenFileEditors(prev => prev.filter(e => e.id !== editor.id))}
                    />
                )
            ))}</Suspense>
        </div>
    );
};
