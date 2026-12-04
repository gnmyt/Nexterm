export const FRAME = {
    VIDEO: 0x01,
    CONTROL: 0x02,
    CURSOR_POS: 0x03,
    AUDIO: 0x04,
    ACK: 0x10,
    POINTER: 0x11,
    KEY: 0x13,
};

export const VIDEO_KEY = 0x01;
export const VIDEO_PATCH_FIRST = 0x08;
export const VIDEO_REGION = 0x20;
export const CODEC_PATCH = 0xff;
export const VIDEO_HEADER = 16;
export const REGION_HEADER = 8;
export const AUDIO_HEADER = 12;

const PREFIX = 5;
const MAX_FRAME = 16 << 20;

const allocate = (type, size) => {
    const out = new Uint8Array(PREFIX + size);
    const view = new DataView(out.buffer);
    view.setUint32(0, size + 1, true);
    out[4] = type;
    return { out, view };
};

export const frame = (type, body) => {
    const { out } = allocate(type, body.length);
    out.set(body, PREFIX);
    return out;
};

export const ackFrame = (frameId, clientDelayUs) => {
    const { out, view } = allocate(FRAME.ACK, 8);
    view.setUint32(5, frameId, true);
    view.setUint32(9, Math.max(0, Math.min(0xffffffff, Math.round(clientDelayUs))), true);
    return out;
};

export const keyFrame = (keysym, scancode, pressed, time) => {
    const { out, view } = allocate(FRAME.KEY, 12);
    view.setUint32(5, keysym >>> 0, true);
    view.setUint16(9, scancode & 0xffff, true);
    out[11] = pressed ? 1 : 0;
    view.setUint32(13, time >>> 0, true);
    return out;
};

export const pointerFrame = (seq, x, y, wheelX, wheelY, monitor, time, relative = false) => {
    const { out, view } = allocate(FRAME.POINTER, 16);
    view.setUint16(5, seq & 0xffff, true);
    view.setUint16(7, x, true);
    view.setUint16(9, y, true);
    view.setInt16(11, wheelX, true);
    view.setInt16(13, wheelY, true);
    out[15] = monitor;
    out[16] = relative ? 1 : 0;
    view.setUint32(17, time >>> 0, true);
    return out;
};

export class FrameReader {
    constructor(onFrame) {
        this.onFrame = onFrame;
        this.pending = null;
    }

    push(chunk) {
        let data = new Uint8Array(chunk);
        if (this.pending) {
            const joined = new Uint8Array(this.pending.length + data.length);
            joined.set(this.pending);
            joined.set(data, this.pending.length);
            data = joined;
            this.pending = null;
        }

        let offset = 0;
        while (data.length - offset >= 4) {
            const length = (data[offset] | (data[offset + 1] << 8) | (data[offset + 2] << 16) | (data[offset + 3] << 24)) >>> 0;
            if (length < 1 || length > MAX_FRAME) throw new Error(`Invalid stream frame length ${length}`);
            if (data.length - offset < 4 + length) break;
            this.onFrame(data[offset + 4], data.subarray(offset + PREFIX, offset + 4 + length));
            offset += 4 + length;
        }
        if (offset < data.length) this.pending = data.slice(offset);
    }
}
