import { useCallback, useEffect, useState } from "react";

export const useFullscreen = () => {
    const [enabled, setEnabled] = useState(false);

    useEffect(() => {
        const isActive = () => document.fullscreenElement === document.documentElement;
        const sync = () => {
            if (!isActive()) navigator.keyboard?.unlock();
            setEnabled(isActive());
        };
        document.addEventListener("fullscreenchange", sync);
        return () => {
            document.removeEventListener("fullscreenchange", sync);
            if (isActive()) document.exitFullscreen();
        };
    }, []);

    const toggle = useCallback(async () => {
        if (document.fullscreenElement) return document.exitFullscreen();
        if (!document.fullscreenEnabled) return setEnabled(previous => !previous);
        await document.documentElement.requestFullscreen({ keyboardLock: "browser" });
        navigator.keyboard?.lock();
    }, []);

    return { enabled, setEnabled, toggle };
};
