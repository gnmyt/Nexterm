import "./styles.sass";
import { useKeymaps, keyFromEvent } from "@/common/contexts/KeymapContext.jsx";
import { useEffect, useState } from "react";
import Button from "@/common/components/Button";
import { mdiRestore, mdiMagnify, mdiRobotOutline, mdiCodeArray, mdiKeyboard, mdiBroadcast, mdiContentCopy, mdiContentPaste, mdiFullscreen, mdiFlash, mdiKey, mdiCheckCircleOutline, mdiAutoFix, mdiChartLine, mdiTextSearch } from "@mdi/js";
import Icon from "@mdi/react";
import { useTranslation } from "react-i18next";
import { useToast } from "@/common/contexts/ToastContext.jsx";
import { SettingsHeading } from "@/common/components/SettingsDialog/SettingsHeading.jsx";

const KEYMAP_ICONS = {
    "search": mdiMagnify,
    "quick-action": mdiFlash,
    "ai-menu": mdiRobotOutline,
    "ai-accept-tool": mdiCheckCircleOutline,
    "ai-command": mdiAutoFix,
    "snippets": mdiCodeArray,
    "keyboard-shortcuts": mdiKeyboard,
    "broadcast": mdiBroadcast,
    "copy": mdiContentCopy,
    "fullscreen": mdiFullscreen,
    "paste": mdiContentPaste,
    "paste-identity-password": mdiKey,
    "stream-stats": mdiChartLine,
    "terminal-search": mdiTextSearch,
};

const KeybindRecorder = ({ action, currentKey, enabled, onUpdate, onReset }) => {
    const [recording, setRecording] = useState(false);
    const [recordedKey, setRecordedKey] = useState("");
    const { formatKey } = useKeymaps();
    const { t } = useTranslation();

    useEffect(() => {
        if (!recording) return;

        const handleKeyDown = (e) => {
            e.preventDefault();
            e.stopImmediatePropagation();

            if (e.key === "Escape") {
                onUpdate(action, "", false);
                setRecording(false);
                setRecordedKey("");
                return;
            }

            const parts = [];
            if (e.ctrlKey) parts.push("ctrl");
            if (e.shiftKey) parts.push("shift");
            if (e.altKey) parts.push("alt");
            if (e.metaKey) parts.push("meta");

            const key = keyFromEvent(e);
            if (!["control", "shift", "alt", "meta", "dead"].includes(key)) {
                parts.push(key);
            }

            if (parts.length > 0 && parts[parts.length - 1] !== "ctrl" && parts[parts.length - 1] !== "shift" && parts[parts.length - 1] !== "alt" && parts[parts.length - 1] !== "meta") {
                const combination = parts.join("+");
                setRecordedKey(combination);
            }
        };

        document.addEventListener("keydown", handleKeyDown, true);
        return () => document.removeEventListener("keydown", handleKeyDown, true);
    }, [recording]);

    const startRecording = () => {
        setRecording(true);
        setRecordedKey("");
    };

    const cancelRecording = () => {
        setRecording(false);
        setRecordedKey("");
    };

    const saveRecording = () => {
        if (recordedKey) {
            onUpdate(action, recordedKey);
            setRecording(false);
            setRecordedKey("");
        }
    };

    return (
        <div className="keybind-recorder">
            <div className="keybind-display" onClick={recording ? undefined : startRecording}>
                {recording ? (
                    <span className="recording-text">{recordedKey ? formatKey(recordedKey) : t("settings.keymaps.recorder.pressKeys")}</span>
                ) : (
                    <span className="current-key">{enabled ? formatKey(currentKey) : t("settings.keymaps.recorder.disabled")}</span>
                )}
            </div>
            <div className="keybind-actions">
                {recording ? (
                    <>
                        <Button text={t("settings.keymaps.recorder.save")} onClick={saveRecording} disabled={!recordedKey} />
                        <Button text={t("settings.keymaps.recorder.cancel")} onClick={cancelRecording} />
                    </>
                ) : (
                    <Button text={t("settings.keymaps.recorder.reset")} icon={mdiRestore} onClick={() => onReset(action)} />
                )}
            </div>
        </div>
    );
};

export const Keymaps = () => {
    const { t } = useTranslation();
    const { keymaps, loading, updateKeymap, resetKeymap, resetAllKeymaps } = useKeymaps();
    const { sendToast } = useToast();

    const handleUpdate = async (action, key, enabled = true) => {
        try {
            await updateKeymap(action, { key, enabled });
            sendToast("Success", t("settings.keymaps.messages.updateSuccess"));
        } catch (error) {
            sendToast("Error", error.message || t("settings.keymaps.messages.updateFailed"));
        }
    };

    const handleReset = async (action) => {
        try {
            await resetKeymap(action);
            sendToast("Success", t("settings.keymaps.messages.resetSuccess"));
        } catch (error) {
            sendToast("Error", error.message || t("settings.keymaps.messages.resetFailed"));
        }
    };

    const handleResetAll = async () => {
        try {
            await resetAllKeymaps();
            sendToast("Success", t("settings.keymaps.messages.resetAllSuccess"));
        } catch (error) {
            sendToast("Error", error.message || t("settings.keymaps.messages.resetAllFailed"));
        }
    };

    if (loading) {
        return <div className="keymaps-page loading">{t("common.loading")}</div>;
    }

    return (
        <div className="keymaps-page">
            <div className="keymaps-header">
                <div className="header-text">
                    <SettingsHeading>{t("settings.keymaps.title")}</SettingsHeading>
                    <p>{t("settings.keymaps.description")}</p>
                </div>
                <Button text={t("settings.keymaps.resetAll")} icon={mdiRestore} onClick={handleResetAll} />
            </div>

            <div className="vertical-list">
                {keymaps.map((keymap) => {
                    const actionKey = keymap.action.replace(/-/g, "");
                    const icon = KEYMAP_ICONS[keymap.action] || mdiKeyboard;
                    return (
                        <div key={keymap.action} className="item">
                            <div className="left-section">
                                <div className="icon primary">
                                    <Icon path={icon} />
                                </div>
                                <div className="details">
                                    <h3>{t(`settings.keymaps.actions.${actionKey}.title`)}</h3>
                                    <p>{t(`settings.keymaps.actions.${actionKey}.description`)}</p>
                                </div>
                            </div>
                            <div className="right-section">
                                <KeybindRecorder
                                    action={keymap.action}
                                    currentKey={keymap.key}
                                    enabled={keymap.enabled}
                                    onUpdate={handleUpdate}
                                    onReset={handleReset}
                                />
                            </div>
                        </div>
                    );
                })}
            </div>
        </div>
    );
};
