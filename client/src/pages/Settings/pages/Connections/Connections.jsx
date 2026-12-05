import "./styles.sass";
import { useContext, useEffect, useState } from "react";
import { useTranslation } from "react-i18next";
import Icon from "@mdi/react";
import {
    mdiAlertOutline, mdiCancel, mdiCloudOffOutline, mdiCloudSync, mdiFolderOutline, mdiHarddisk,
    mdiLanConnect, mdiMonitor, mdiMonitorShare, mdiRobotOutline,
} from "@mdi/js";
import Button from "@/common/components/Button";
import SelectBox from "@/common/components/SelectBox";
import { usePreferences } from "@/common/contexts/PreferencesContext.jsx";
import { UserContext } from "@/common/contexts/UserContext.jsx";
import { useToast } from "@/common/contexts/ToastContext.jsx";
import { SettingsHeading } from "@/common/components/SettingsDialog/SettingsHeading.jsx";
import { patchRequest } from "@/common/utils/RequestUtil.js";
import { isTauri } from "@/common/utils/TauriUtil.js";
import { AUTO_SCALE, SCALE_STEPS } from "@/common/utils/displayScale.js";
import { getSharedDrive, saveSharedDrive, describeSharedFolder } from "@/common/utils/HostFsProvider.js";

const Section = ({ icon, title, action, children }) => (
    <div className="connections-section settings-page-section">
        <div className="section-header">
            <SettingsHeading>
                <Icon path={icon} size={0.8} />
                {title}
            </SettingsHeading>
            {action}
        </div>
        {children}
    </div>
);

const Row = ({ description, children }) => (
    <div className="section-inner">
        <p>{description}</p>
        {children}
    </div>
);

const SharedDriveSection = () => {
    const { t } = useTranslation();
    const { sendToast } = useToast();
    const [setting, setSetting] = useState(getSharedDrive);
    const [resolvedFolder, setResolvedFolder] = useState(null);

    useEffect(() => {
        if (setting.mode !== "folder") return;
        setResolvedFolder(null);
        describeSharedFolder(setting.folder)
            .then(setResolvedFolder)
            .catch((error) => sendToast(t("common.error"), error?.message || t("settings.connections.sharedDrive.folderError")));
    }, [setting.mode, setting.folder]);

    const update = (next) => {
        saveSharedDrive(next);
        setSetting(next);
    };

    const chooseFolder = async () => {
        const { open } = await import("@tauri-apps/plugin-dialog");
        const folder = await open({ directory: true, multiple: false, defaultPath: resolvedFolder || undefined });
        if (typeof folder === "string") update({ mode: "folder", folder });
    };

    const modeOptions = [
        { value: "folder", label: t("settings.connections.sharedDrive.mode.folder"), icon: mdiFolderOutline },
        { value: "disk", label: t("settings.connections.sharedDrive.mode.disk"), icon: mdiHarddisk },
        { value: "off", label: t("settings.connections.sharedDrive.mode.off"), icon: mdiCancel },
    ];

    return (
        <Section icon={mdiMonitorShare} title={t("settings.connections.sharedDrive.title")}>
            <Row description={t("settings.connections.sharedDrive.description")}>
                <SelectBox options={modeOptions} selected={setting.mode}
                           setSelected={(mode) => update({ ...setting, mode })} />
            </Row>

            {setting.mode === "folder" && (
                <Row description={t("settings.connections.sharedDrive.folder.title")}>
                    <div className="connections-folder">
                        <span className={`connections-folder__path${resolvedFolder ? "" : " connections-folder__path--placeholder"}`}>
                            {resolvedFolder || t("settings.connections.sharedDrive.folder.default")}
                        </span>
                        <Button type="secondary" text={t("settings.connections.sharedDrive.folder.choose")} onClick={chooseFolder} />
                        {setting.folder && (
                            <Button type="secondary" text={t("settings.connections.sharedDrive.folder.reset")}
                                    onClick={() => update({ mode: "folder", folder: null })} />
                        )}
                    </div>
                </Row>
            )}

            {setting.mode === "disk" && (
                <div className="connections-warning">
                    <Icon path={mdiAlertOutline} size={0.7} />
                    {t("settings.connections.sharedDrive.mode.diskWarning")}
                </div>
            )}
        </Section>
    );
};

export const Connections = () => {
    const { t } = useTranslation();
    const { user, login } = useContext(UserContext);
    const { sendToast } = useToast();
    const {
        autoReconnect, setAutoReconnect,
        sessionEndAction, setSessionEndAction,
        defaultDisplayScale, setDefaultDisplayScale,
        isGroupSynced, toggleGroupSync,
    } = usePreferences();

    const showAgentSessions = user?.preferences?.sessions?.showAgentSessions !== false;

    const changeShowAgentSessions = (enabled) => {
        patchRequest("accounts/me/preferences", { sessions: { showAgentSessions: enabled } })
            .then(() => login())
            .catch(err => console.error(err));
    };

    const syncButton = (group) => {
        const synced = isGroupSynced(group);
        const toggle = () => {
            if (!user) return sendToast(t("common.error"), t("settings.connections.syncLoginRequired"));
            toggleGroupSync(group);
            sendToast(t("common.success"), t(`settings.connections.${group}.${synced ? "syncDisabled" : "syncEnabled"}`));
        };
        return <Button icon={synced ? mdiCloudSync : mdiCloudOffOutline} onClick={toggle} type={synced ? "primary" : undefined} />;
    };

    const autoReconnectOptions = [
        { value: "true", label: t("settings.connections.autoReconnect.enabled") },
        { value: "false", label: t("settings.connections.autoReconnect.disabled") },
    ];

    const sessionEndOptions = [
        { value: "close", label: t("settings.connections.sessionEnd.close") },
        { value: "keep", label: t("settings.connections.sessionEnd.keep") },
    ];

    const agentSessionOptions = [
        { value: "true", label: t("settings.connections.agentSessions.show") },
        { value: "false", label: t("settings.connections.agentSessions.hide") },
    ];

    const displayScaleOptions = [
        { label: t("settings.connections.remoteDesktop.scaleAuto"), value: AUTO_SCALE },
        ...SCALE_STEPS.map(scale => ({ label: `${scale}%`, value: scale })),
    ];

    return (
        <div className="connections-settings">
            <Section icon={mdiLanConnect} title={t("settings.connections.connections.title")} action={syncButton("connections")}>
                <Row description={t("settings.connections.autoReconnect.description")}>
                    <SelectBox options={autoReconnectOptions} selected={String(autoReconnect)}
                               setSelected={(value) => setAutoReconnect(value === "true")} />
                </Row>
                <Row description={t("settings.connections.sessionEnd.description")}>
                    <SelectBox options={sessionEndOptions} selected={sessionEndAction} setSelected={setSessionEndAction} />
                </Row>
            </Section>

            <Section icon={mdiRobotOutline} title={t("settings.connections.agentSessions.title")}>
                <Row description={t("settings.connections.agentSessions.description")}>
                    <SelectBox options={agentSessionOptions} selected={String(showAgentSessions)}
                               setSelected={(value) => changeShowAgentSessions(value === "true")} />
                </Row>
            </Section>

            <Section icon={mdiMonitor} title={t("settings.connections.remoteDesktop.title")} action={syncButton("remoteDesktop")}>
                <Row description={t("settings.connections.remoteDesktop.description")}>
                    <SelectBox options={displayScaleOptions} selected={defaultDisplayScale} setSelected={setDefaultDisplayScale} />
                </Row>
            </Section>

            {isTauri() && <SharedDriveSection />}
        </div>
    );
};
