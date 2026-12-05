import "./styles.sass";
import { usePreferences } from "@/common/contexts/PreferencesContext.jsx";
import { useTranslation } from "react-i18next";
import { useContext } from "react";
import Icon from "@mdi/react";
import {
    mdiViewGrid, mdiViewList, mdiViewSequential, mdiCloudSync, mdiCloudOffOutline,
    mdiEyeOutline, mdiGestureTap,
} from "@mdi/js";
import Button from "@/common/components/Button";
import SelectBox from "@/common/components/SelectBox";
import { UserContext } from "@/common/contexts/UserContext.jsx";
import { useToast } from "@/common/contexts/ToastContext.jsx";
import { SettingsHeading } from "@/common/components/SettingsDialog/SettingsHeading.jsx";

const Section = ({ icon, title, description, action, children }) => (
    <div className="file-manager-section settings-page-section">
        <div className="section-header">
            <SettingsHeading>
                <Icon path={icon} size={0.8} />
                {title}
            </SettingsHeading>
            {action}
        </div>
        <div className="section-inner">
            <p>{description}</p>
        </div>
        <div className="section-inner file-manager-fields">{children}</div>
    </div>
);

const Field = ({ label, children }) => (
    <div className="file-manager-field">
        <span className="file-manager-field__label">{label}</span>
        {children}
    </div>
);

export const FileManager = () => {
    const { t } = useTranslation();
    const { user } = useContext(UserContext);
    const { sendToast } = useToast();
    const {
        showThumbnails, setShowThumbnails,
        defaultViewMode, setDefaultViewMode,
        openOnSingleClick, setOpenOnSingleClick,
        showHiddenFiles, setShowHiddenFiles,
        confirmBeforeDelete, setConfirmBeforeDelete,
        dragDropAction, setDragDropAction,
        isGroupSynced, toggleGroupSync,
    } = usePreferences();

    const isFilesSynced = isGroupSynced("files");

    const handleSyncToggle = () => {
        if (!user) {
            sendToast(t("common.error"), t("settings.fileManager.syncLoginRequired"));
            return;
        }
        toggleGroupSync("files");
        sendToast(
            t("common.success"),
            isFilesSynced ? t("settings.fileManager.syncDisabled") : t("settings.fileManager.syncEnabled")
        );
    };

    const syncButton = (
        <Button icon={isFilesSynced ? mdiCloudSync : mdiCloudOffOutline} onClick={handleSyncToggle}
                type={isFilesSynced ? "primary" : undefined} />
    );

    const booleanOptions = (onLabel, offLabel) => [
        { value: "true", label: onLabel },
        { value: "false", label: offLabel },
    ];

    const viewOptions = [
        { value: "list", label: t("settings.fileManager.defaultView.list"), icon: mdiViewList },
        { value: "grid", label: t("settings.fileManager.defaultView.grid"), icon: mdiViewGrid },
        { value: "compact", label: t("settings.fileManager.defaultView.compact"), icon: mdiViewSequential },
    ];

    const dragDropOptions = [
        { value: "ask", label: t("settings.fileManager.dragDropAction.ask") },
        { value: "move", label: t("settings.fileManager.dragDropAction.move") },
        { value: "copy", label: t("settings.fileManager.dragDropAction.copy") },
    ];

    return (
        <div className="file-manager-settings">
            <Section icon={mdiEyeOutline} title={t("settings.fileManager.view.title")}
                     description={t("settings.fileManager.view.description")} action={syncButton}>
                <Field label={t("settings.fileManager.defaultView.label")}>
                    <SelectBox options={viewOptions} selected={defaultViewMode} setSelected={setDefaultViewMode} />
                </Field>
                <Field label={t("settings.fileManager.thumbnails.label")}>
                    <SelectBox options={booleanOptions(t("settings.fileManager.thumbnails.show"), t("settings.fileManager.thumbnails.hide"))}
                               selected={String(showThumbnails)} setSelected={(value) => setShowThumbnails(value === "true")} />
                </Field>
                <Field label={t("settings.fileManager.hiddenFiles.label")}>
                    <SelectBox options={booleanOptions(t("settings.fileManager.hiddenFiles.showShort"), t("settings.fileManager.hiddenFiles.hideShort"))}
                               selected={String(showHiddenFiles)} setSelected={(value) => setShowHiddenFiles(value === "true")} />
                </Field>
            </Section>

            <Section icon={mdiGestureTap} title={t("settings.fileManager.behavior.title")}
                     description={t("settings.fileManager.behavior.description")} action={syncButton}>
                <Field label={t("settings.fileManager.singleClickOpen.label")}>
                    <SelectBox options={booleanOptions(t("settings.fileManager.singleClickOpen.single"), t("settings.fileManager.singleClickOpen.double"))}
                               selected={String(openOnSingleClick)} setSelected={(value) => setOpenOnSingleClick(value === "true")} />
                </Field>
                <Field label={t("settings.fileManager.deleteConfirmation.label")}>
                    <SelectBox options={booleanOptions(t("settings.fileManager.deleteConfirmation.ask"), t("settings.fileManager.deleteConfirmation.immediately"))}
                               selected={String(confirmBeforeDelete)} setSelected={(value) => setConfirmBeforeDelete(value === "true")} />
                </Field>
                <Field label={t("settings.fileManager.dragDropAction.label")}>
                    <SelectBox options={dragDropOptions} selected={dragDropAction} setSelected={setDragDropAction} />
                </Field>
            </Section>

        </div>
    );
};
