const HIGH_WATER_MARK = 256 * 1024;
const LOW_WATER_MARK = 64 * 1024;
const STALL_TIMEOUT = 30000;

const congestedBySource = new WeakMap();

const congestedWebSockets = (source) => {
    let congested = congestedBySource.get(source);
    if (!congested) {
        congested = new Set();
        congestedBySource.set(source, congested);
    }
    return congested;
};

const createBackpressuredSender = (ws, source) => {
    const congested = congestedWebSockets(source);

    let stallTimer = null;

    const release = () => {
        clearTimeout(stallTimer);
        if (!congested.delete(ws)) return;
        if (congested.size === 0) source.resume();
    };

    const onFlushed = () => {
        if (ws.bufferedAmount <= LOW_WATER_MARK) release();
    };

    ws.once("close", release);

    return (data, options = {}) => {
        if (ws.readyState !== ws.OPEN) return;
        ws.send(data, options, onFlushed);
        if (ws.bufferedAmount > HIGH_WATER_MARK && !congested.has(ws)) {
            congested.add(ws);
            source.pause();
            stallTimer = setTimeout(() => ws.terminate(), STALL_TIMEOUT);
        }
    };
};

module.exports = { createBackpressuredSender };
