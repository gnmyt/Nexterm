import { useCallback, useEffect, useRef, useState } from "react";
import { openSocket } from "@/common/utils/socket.js";

export const useSocket = (url, options = {}, connect = true) => {
    const [readyState, setReadyState] = useState(WebSocket.CLOSED);
    const [lastMessage, setLastMessage] = useState(null);
    const socketRef = useRef(null);
    const optionsRef = useRef(options);

    useEffect(() => {
        optionsRef.current = options;
    });

    useEffect(() => {
        if (!url || !connect) return;
        let stopped = false, attempts = 0, timer = null;

        const open = () => {
            const socket = openSocket(url);
            socketRef.current = socket;
            setReadyState(WebSocket.CONNECTING);
            socket.onopen = (event) => {
                attempts = 0;
                setReadyState(WebSocket.OPEN);
                optionsRef.current.onOpen?.(event);
            };
            socket.onmessage = (event) => {
                setLastMessage(event);
                optionsRef.current.onMessage?.(event);
            };
            socket.onerror = (event) => optionsRef.current.onError?.(event);
            socket.onclose = (event) => {
                setReadyState(WebSocket.CLOSED);
                optionsRef.current.onClose?.(event);
                const { shouldReconnect, reconnectAttempts = 0, reconnectInterval = 3000 } = optionsRef.current;
                if (stopped || !shouldReconnect?.(event) || attempts++ >= reconnectAttempts) return;
                timer = setTimeout(open, reconnectInterval);
            };
        };

        open();
        return () => {
            stopped = true;
            clearTimeout(timer);
            const socket = socketRef.current;
            socketRef.current = null;
            if (!socket) return;
            socket.onclose = socket.onmessage = socket.onerror = socket.onopen = null;
            socket.close();
        };
    }, [url, connect]);

    const sendMessage = useCallback((data) => {
        if (socketRef.current?.readyState === WebSocket.OPEN) socketRef.current.send(data);
    }, []);

    return { sendMessage, lastMessage, readyState };
};
