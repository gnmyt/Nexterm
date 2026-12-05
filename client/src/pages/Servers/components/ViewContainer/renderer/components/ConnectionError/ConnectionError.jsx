import { memo, useEffect, useState } from "react";
import Icon from "@mdi/react";
import { mdiClose, mdiLanDisconnect, mdiPower, mdiRefresh } from "@mdi/js";
import { useTranslation } from "react-i18next";
import "./styles.sass";
import Button from "@/common/components/Button";

const secondsUntil = (timestamp) => (timestamp ? Math.max(0, Math.ceil((timestamp - Date.now()) / 1000)) : 0);

const useCountdown = (nextAttemptAt) => {
    const [seconds, setSeconds] = useState(() => secondsUntil(nextAttemptAt));

    useEffect(() => {
        if (!nextAttemptAt) return;
        setSeconds(secondsUntil(nextAttemptAt));
        const id = setInterval(() => setSeconds(secondsUntil(nextAttemptAt)), 1000);
        return () => clearInterval(id);
    }, [nextAttemptAt]);

    return seconds;
};

const titleKey = (ended, established) => {
    if (ended) return "common.errors.connection.endedTitle";
    return established ? "common.errors.connection.lostTitle" : "common.errors.connection.title";
};

export const ConnectionError = memo(({ message, ended, established, reconnectInfo, onClose, onReconnect }) => {
    const { t } = useTranslation();
    const reconnecting = !!reconnectInfo;
    const seconds = useCountdown(reconnectInfo?.nextAttemptAt);

    return (
        <div className={`connection-error${ended ? " connection-error--ended" : ""}`} role="alert">
            <div className="connection-error__card">
                <div className="connection-error__summary">
                    <div className="connection-error__icon">
                        <Icon path={ended ? mdiPower : mdiLanDisconnect} />
                    </div>
                    <div className="connection-error__text">
                        <h2>{t(titleKey(ended, established))}</h2>
                        <p>{message}</p>
                        {reconnecting && (
                            <p className="connection-error__status">
                                {seconds > 0
                                    ? t("common.errors.connection.reconnectingIn", { seconds })
                                    : t("common.errors.connection.reconnecting")}
                                {" · "}
                                {t("common.errors.connection.reconnectAttempt",
                                    { count: reconnectInfo.attempt, max: reconnectInfo.maxAttempts })}
                            </p>
                        )}
                    </div>
                </div>
                <div className="connection-error__footer">
                    <div className="connection-error__actions">
                        {onClose && <Button type="secondary" size="small" icon={mdiClose}
                                            text={t("common.errors.connection.close")} onClick={onClose} />}
                        {onReconnect && <Button size="small" icon={mdiRefresh} onClick={onReconnect}
                                                text={t(reconnecting ? "common.errors.connection.reconnectNow" : "common.errors.connection.reconnect")} />}
                    </div>
                </div>
            </div>
        </div>
    );
});
