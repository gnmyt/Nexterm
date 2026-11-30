import { useEffect, useRef, useState } from "react";
import { useTranslation } from "react-i18next";
import Icon from "@mdi/react";
import { mdiClose } from "@mdi/js";
import "./styles.sass";

const SAMPLE_MS = 200;
const RATE_WINDOW_MS = 1000;
const HISTORY_MS = 30000;
const TEXT_REFRESH_MS = 500;
const THEME_REFRESH_MS = 1000;
const SERIES = ["video", "patches", "fps", "latency", "network"];

const rate = (kbps) => kbps >= 1000 ? [(kbps / 1000).toFixed(kbps >= 10000 ? 0 : 1), "mbps"] : [String(Math.round(kbps)), "kbps"];
const frameRate = (fps) => [String(Math.round(fps)), "fps"];
const milliseconds = (value) => value === null || value === undefined ? null : [value < 10 ? value.toFixed(1) : String(Math.round(value)), "ms"];

const CHARTS = {
    bitrate: { title: "bitrate", height: 64, floor: 500, stacked: true, series: ["video", "patches"], reading: rate },
    frames: { title: "frameRate", height: 40, floor: 10, series: ["fps"], reading: frameRate },
    latency: { title: "latencyChart", height: 56, floor: 20, series: ["latency", "network"], reading: milliseconds },
};

const average = (sum, samples) => (samples > 0 ? sum / samples : null);

const toPoint = (latest, earlier) => {
    const dt = latest.at - earlier.at;
    if (dt <= 0) return null;
    const delta = (key) => latest[key] - earlier[key];
    return {
        t: latest.at,
        video: delta("videoBytes") * 8 / dt,
        patches: delta("patchBytes") * 8 / dt,
        fps: (delta("videoFrames") + delta("patchFrames")) * 1000 / dt,
        latency: average(delta("latency"), delta("latencySamples")),
        network: average(delta("transit"), delta("transitSamples")),
        decode: average(delta("decode"), delta("decodeSamples")),
    };
};

const peakOf = (chart, point) => {
    const values = chart.series.map((key) => point[key] ?? 0);
    return chart.stacked ? values.reduce((sum, value) => sum + value, 0) : Math.max(...values);
};

const niceCeiling = (value) => {
    const magnitude = 10 ** Math.floor(Math.log10(value));
    return [1, 2, 2.5, 5, 10].find((step) => step * magnitude >= value) * magnitude;
};

const withAlpha = (hex, alpha) => {
    const value = parseInt(hex.replace("#", ""), 16);
    return `rgba(${(value >> 16) & 255}, ${(value >> 8) & 255}, ${value & 255}, ${alpha})`;
};

const readTheme = (canvas) => {
    const style = getComputedStyle(canvas);
    const read = (name) => style.getPropertyValue(name).trim();
    return {
        colors: Object.fromEntries(SERIES.map((key) => [key, read(`--stats-${key}`)])),
        grid: read("--stats-grid"),
        label: read("--stats-label"),
        font: `${style.fontWeight} ${style.fontSize} ${style.fontFamily}`,
    };
};

const drawChart = (canvas, chart, points, scale, now, theme, label) => {
    const ratio = window.devicePixelRatio || 1;
    const width = canvas.clientWidth, height = chart.height;
    if (canvas.width !== Math.round(width * ratio)) {
        canvas.width = Math.round(width * ratio);
        canvas.height = Math.round(height * ratio);
    }
    const ctx = canvas.getContext("2d");
    ctx.setTransform(ratio, 0, 0, ratio, 0, 0);
    ctx.clearRect(0, 0, width, height);

    const top = 14, bottom = height - 1;
    const x = (t) => width - (now - SAMPLE_MS - t) / HISTORY_MS * width;
    const y = (value) => bottom - Math.min(value / scale, 1) * (bottom - top);

    ctx.strokeStyle = theme.grid;
    ctx.lineWidth = 1;
    ctx.setLineDash([2, 4]);
    for (const level of [top, (top + bottom) / 2]) {
        ctx.beginPath();
        ctx.moveTo(0, Math.round(level) + 0.5);
        ctx.lineTo(width, Math.round(level) + 0.5);
        ctx.stroke();
    }
    ctx.setLineDash([]);

    ctx.fillStyle = theme.label;
    ctx.font = theme.font;
    ctx.textBaseline = "top";
    ctx.fillText(label, 0, 1);

    let base = points.map(() => 0);
    const dots = [];
    for (const key of chart.series) {
        const color = theme.colors[key];
        const tops = points.map((point, i) => point[key] === null ? null : base[i] + point[key]);
        const gradient = ctx.createLinearGradient(0, top, 0, bottom);
        gradient.addColorStop(0, withAlpha(color, 0.34));
        gradient.addColorStop(1, withAlpha(color, 0.04));

        for (let start = 0, end = 0; start < points.length; start = end + 1) {
            while (start < points.length && tops[start] === null) start++;
            for (end = start; end < points.length && tops[end] !== null; end++);
            if (end === start) continue;

            const line = new Path2D();
            for (let i = start; i < end; i++) line.lineTo(x(points[i].t), y(tops[i]));
            const area = new Path2D(line);
            for (let i = end - 1; i >= start; i--) area.lineTo(x(points[i].t), y(base[i]));
            area.closePath();

            ctx.fillStyle = gradient;
            ctx.fill(area);
            ctx.strokeStyle = color;
            ctx.lineWidth = 1.5;
            ctx.lineJoin = "round";
            ctx.stroke(line);
        }

        const last = tops[tops.length - 1];
        if (last !== null && last !== undefined) dots.push([color, last]);
        if (chart.stacked) base = tops.map((value, i) => value ?? base[i]);
    }

    for (const [color, value] of dots) {
        ctx.beginPath();
        ctx.arc(x(points[points.length - 1].t), y(value), 2.5, 0, Math.PI * 2);
        ctx.fillStyle = color;
        ctx.fill();
    }
};

const Metric = ({ label, reading, t }) => (
    <div className="stream-stats__metric">
        <span className="stream-stats__metric-label">{label}</span>
        <span className="stream-stats__metric-value">
            {reading ? <>{reading[0]}<small>{t(`servers.stream.stats.${reading[1]}`)}</small></> : "–"}
        </span>
    </div>
);

export const StreamStats = ({ clientRef, onClose }) => {
    const { t } = useTranslation();
    const canvases = useRef({});
    const [view, setView] = useState(null);

    useEffect(() => {
        const snapshots = [];
        const points = [];
        const scales = Object.fromEntries(Object.entries(CHARTS).map(([key, chart]) => [key, chart.floor]));
        let theme = null, themeAt = 0, lastText = 0, frame = 0;

        const sample = () => {
            const stats = clientRef.current?.getStats();
            if (!stats) return;
            snapshots.push(stats);
            while (snapshots.length > 2 && stats.at - snapshots[1].at >= RATE_WINDOW_MS) snapshots.shift();
            const point = snapshots.length > 1 ? toPoint(stats, snapshots[0]) : null;
            if (point) points.push(point);
            while (points.length && stats.at - points[0].t > HISTORY_MS + SAMPLE_MS * 2) points.shift();
            if (point && stats.at - lastText >= TEXT_REFRESH_MS) {
                lastText = stats.at;
                setView({ point, stats });
            }
        };
        sample();
        const timer = setInterval(sample, SAMPLE_MS);

        const render = () => {
            frame = requestAnimationFrame(render);
            const now = performance.now();
            for (const [key, chart] of Object.entries(CHARTS)) {
                const canvas = canvases.current[key];
                if (!canvas) continue;
                if (!theme || now - themeAt > THEME_REFRESH_MS) {
                    theme = readTheme(canvas);
                    themeAt = now;
                }
                const peak = points.reduce((max, point) => Math.max(max, peakOf(chart, point)), 0);
                scales[key] += (niceCeiling(Math.max(peak * 1.15, chart.floor)) - scales[key]) * 0.08;
                const [value, unit] = chart.reading(scales[key]);
                drawChart(canvas, chart, points, scales[key], now, theme, `${value} ${t(`servers.stream.stats.${unit}`)}`);
            }
        };
        frame = requestAnimationFrame(render);

        return () => {
            clearInterval(timer);
            cancelAnimationFrame(frame);
        };
    }, [clientRef, t]);

    const stop = (event) => event.stopPropagation();
    const point = view?.point;
    const stats = view?.stats;
    const mode = stats?.patching ? "patches" : "video";
    const decode = milliseconds(point?.decode);

    return (
        <section className="stream-stats" aria-label={t("servers.stream.stats.title")}
                 onMouseDown={stop} onMouseUp={stop} onWheel={stop} onContextMenu={stop} onDoubleClick={stop}>
            <button type="button" className="stream-stats__close" onClick={onClose} aria-label={t("common.close")}>
                <Icon path={mdiClose} />
            </button>

            <div className="stream-stats__metrics">
                <Metric t={t} label={t("servers.stream.stats.bitrate")} reading={point && rate(point.video + point.patches)} />
                <Metric t={t} label={t("servers.stream.stats.frameRate")} reading={point && frameRate(point.fps)} />
                <Metric t={t} label={t("servers.stream.stats.latencyChart")} reading={milliseconds(point?.latency)} />
                <Metric t={t} label={t("servers.stream.stats.roundTrip")} reading={milliseconds(stats?.rttMs)} />
            </div>

            {Object.entries(CHARTS).map(([key, chart]) => (
                <div className="stream-stats__chart" key={key}>
                    <div className="stream-stats__chart-head">
                        <span>{t(`servers.stream.stats.${chart.title}`)}</span>
                        {chart.series.length > 1 && (
                            <span className="stream-stats__legend">
                                {chart.series.map((series) => (
                                    <span key={series}><i style={{ background: `var(--stats-${series})` }} />{t(`servers.stream.stats.${series}`)}</span>
                                ))}
                            </span>
                        )}
                    </div>
                    <canvas ref={(element) => { canvases.current[key] = element; }} style={{ height: chart.height }} aria-hidden="true" />
                </div>
            ))}

            <footer className="stream-stats__footer">
                {stats && <span className={`stream-stats__mode ${mode}`}>{t(`servers.stream.stats.${mode}`)}</span>}
                <span>{stats?.width ? `${stats.width} × ${stats.height}` : "–"}</span>
                {stats?.transport && stats.transport !== "websocket" && <span>{t(`servers.stream.stats.${stats.transport}`)}</span>}
                <span>{stats?.codec || "–"}</span>
                <span>{stats?.encoder || "–"}</span>
                <span>{t("servers.stream.stats.decode", { value: decode ? `${decode[0]} ${t("servers.stream.stats.ms")}` : "–" })}</span>
            </footer>
        </section>
    );
};
