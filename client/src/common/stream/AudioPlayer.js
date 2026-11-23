const SAMPLE_RATE = 48000;
const CHANNELS = 2;
const LEAD = 0.08;
const MAX_AHEAD = 0.5;

export const isAudioSupported = () => typeof window !== "undefined" && window.isSecureContext
    && typeof window.AudioDecoder === "function" && typeof (window.AudioContext || window.webkitAudioContext) === "function";

export class AudioPlayer {
    constructor() {
        this.context = null;
        this.decoder = null;
        this.nextAt = 0;
        this.closed = false;
    }

    start() {
        const Context = window.AudioContext || window.webkitAudioContext;
        this.context = new Context({ sampleRate: SAMPLE_RATE, latencyHint: "interactive" });
        this.decoder = new AudioDecoder({
            output: (data) => this.play(data),
            error: (error) => {
                console.warn("Stream audio decoder error:", error.message);
                this.decoder = null;
            },
        });
        this.decoder.configure({ codec: "opus", sampleRate: SAMPLE_RATE, numberOfChannels: CHANNELS });
    }

    push(time, packet) {
        if (this.closed) return;
        if (!this.context) {
            try {
                this.start();
            } catch (error) {
                console.warn("Stream audio cannot be played:", error.message);
                return this.close();
            }
        }
        if (!this.decoder || this.decoder.state !== "configured") return;
        this.decoder.decode(new EncodedAudioChunk({ type: "key", timestamp: Math.round(time * 1e6 / SAMPLE_RATE), data: packet }));
    }

    play(data) {
        const context = this.context;
        if (this.closed || !context || context.state !== "running") return data.close();

        const frames = data.numberOfFrames;
        const buffer = context.createBuffer(CHANNELS, frames, data.sampleRate);
        for (let channel = 0; channel < CHANNELS; channel++) {
            data.copyTo(buffer.getChannelData(channel), {
                planeIndex: Math.min(channel, data.numberOfChannels - 1), format: "f32-planar",
            });
        }
        data.close();

        const now = context.currentTime;
        if (this.nextAt < now || this.nextAt > now + MAX_AHEAD) this.nextAt = now + LEAD;
        const source = context.createBufferSource();
        source.buffer = buffer;
        source.connect(context.destination);
        source.start(this.nextAt);
        this.nextAt += buffer.duration;
    }

    resume() {
        if (this.context?.state === "suspended") this.context.resume().catch(() => {});
    }

    close() {
        this.closed = true;
        try {
            if (this.decoder && this.decoder.state !== "closed") this.decoder.close();
        } catch {
        }
        this.context?.close().catch(() => {});
        this.decoder = this.context = null;
    }
}
