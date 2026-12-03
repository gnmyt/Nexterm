const FLAG_HISTORY = 1, FLAG_STORED = 2, FLAG_SHIFT = 4, FLAG_RESET = 8, FLAG_COPY = 16;
const T1_BITS = 16, T2_BITS = 18, PALETTE_BITS = 10, PALETTE = 1 << PALETTE_BITS, PROB_BITS = 12, PROB_ONE = 1 << PROB_BITS, PROB_SHIFT = 4;
const OLD_RUN_AFTER = 4;
const P_OLD = 0, P_HIT = P_OLD + 8, P_NEAR = P_HIT + 8, P_FLAT = P_NEAR + 8, P_KNOWN = P_FLAT + 2, P_SLOT = P_KNOWN + 2, P_RAW = P_SLOT + PALETTE;
const P_NUMBER = P_RAW + 3 * 256, NUMBER_OLD = P_NUMBER, NUMBER_ROWS = P_NUMBER + 64, NUMBER_FLAT = P_NUMBER + 128, NUMBER_MORE = P_NUMBER + 192;
const PROBS = P_NUMBER + 4 * 64;
const BLACK = 0xff000000 | 0;

class PatchError extends Error {}

class PatchCodec {
    constructor() {
        this.t1 = new Int32Array(1 << T1_BITS);
        this.t2 = new Int32Array(1 << T2_BITS);
        this.palette = new Int32Array(PALETTE);
        this.probs = new Uint16Array(PROBS);
        this.reset();
    }

    reset() {
        this.t1.fill(0);
        this.t2.fill(0);
        this.palette.fill(0);
        this.probs.fill(PROB_ONE / 2);
    }
}

let src, at, end, range, code, probs, t1, t2, palette;
let w, n, nw, ne, ww, nn;
const tries = new Int32Array(6);

const nextByte = () => (at < end ? src[at++] : 0);

const normalize = () => {
    while (range < 0x1000000) {
        range = (range << 8) >>> 0;
        code = ((code << 8) | nextByte()) >>> 0;
    }
};

const getBit = (index) => {
    const prob = probs[index], bound = (range >>> PROB_BITS) * prob;
    let bit;
    if (code < bound) {
        range = bound;
        probs[index] = prob + ((PROB_ONE - prob) >> PROB_SHIFT);
        bit = 1;
    } else {
        code -= bound;
        range -= bound;
        probs[index] = prob - (prob >> PROB_SHIFT);
        bit = 0;
    }
    normalize();
    return bit;
};

const getPlain = (bits) => {
    let value = 0;
    while (bits--) {
        range >>>= 1;
        let bit = 0;
        if (code >= range) {
            code -= range;
            bit = 1;
        }
        value = (value << 1) | bit;
        normalize();
    }
    return value >>> 0;
};

const getNumber = (base) => {
    let bits = 0;
    while (bits < 31 && getBit(base + bits)) bits++;
    let value = 1;
    if (bits >= 1) value = (value << 1) | getBit(base + 32 + bits);
    if (bits >= 2) value = ((value << (bits - 1)) | getPlain(bits - 1)) >>> 0;
    return value - 1;
};

const getTree = (base, size) => {
    let node = 1;
    while (node < size) node = (node << 1) | getBit(base + node);
    return node & (size - 1);
};

const look = (p, i, x, y, width) => {
    n = y > 0 ? p[i - width] : x > 0 ? p[i - 1] : BLACK;
    w = x > 0 ? p[i - 1] : n;
    nw = x > 0 && y > 0 ? p[i - width - 1] : n;
    ne = y > 0 && x < width - 1 ? p[i - width + 1] : n;
    ww = x > 1 ? p[i - 2] : w;
    nn = y > 1 ? p[i - 2 * width] : n;
};

const expect = (shift) => {
    const a = (w >>> shift) & 255, b = (n >>> shift) & 255, c = (nw >>> shift) & 255;
    const low = a < b ? a : b, high = a < b ? b : a;
    return c <= low ? high : c >= high ? low : a + b - c;
};

const readPixel = (old, same, not, guess, other, trust) => {
    if (old && old !== not && getBit(P_OLD + (same < 3 ? same : 3) * 2 + (old === guess ? 1 : 0))) return old;
    tries[0] = guess;
    tries[1] = other;
    tries[2] = w;
    tries[3] = n;
    tries[4] = ne;
    tries[5] = nw;
    for (let t = 0, coded = 0; t < 6; t++) {
        const c = tries[t];
        if (!c || c === not || c === old) continue;
        let k = 0;
        while (k < t && tries[k] !== c) k++;
        if (k < t) continue;
        if (getBit(t === 0 ? P_HIT + trust : P_NEAR + coded)) return c;
        if (t) coded++;
    }
    if (getBit(P_KNOWN)) return palette[getTree(P_SLOT, PALETTE)] || BLACK;
    const green = getTree(P_RAW, 256);
    const red = (getTree(P_RAW + 256, 256) + expect(0) + green) & 255;
    const blue = (getTree(P_RAW + 512, 256) + expect(16) + green) & 255;
    const pixel = BLACK | (blue << 16) | (((green + expect(8)) & 255) << 8) | red;
    palette[Math.imul(pixel, 0x9e3779b1) >>> (32 - PALETTE_BITS)] = pixel;
    return pixel;
};

const getPixel = (old, same, not) => {
    const h1 = (Math.imul(w, 0x9e3779b1) + Math.imul(n, 0x85ebca77) + Math.imul(nw, 0xc2b2ae3d) + Math.imul(ne, 0x27d4eb2f)) | 0;
    let h2 = (h1 + Math.imul(ww, 0x165667b1) + Math.imul(nn, 0xd3a2646d)) | 0;
    h2 = Math.imul(h2 ^ (h2 >>> 15), 0x2c1b3c6d);
    const i1 = h1 >>> (32 - T1_BITS), i2 = h2 >>> (32 - T2_BITS), tag = (h2 >>> 6) & 63;
    const e1 = t1[i1], e2 = t2[i2], c1 = e1 | BLACK, c2 = e2 | BLACK;
    const tagged = (e2 >>> 26) === tag;

    const pixel = tagged && (e2 & 0x03ffffff)
        ? readPixel(old, same, not, c2, c1 !== c2 ? c1 : 0, 4 + ((e2 >>> 24) & 3))
        : readPixel(old, same, not, c1, 0, e1 >>> 24);

    const colour = pixel & 0x00ffffff;
    if ((e1 & 0x00ffffff) !== colour) t1[i1] = colour;
    else if ((e1 >>> 24) < 3) t1[i1] = e1 + 0x1000000;
    if (!tagged || (e2 & 0x00ffffff) !== colour) t2[i2] = colour | (tag << 26);
    else if (((e2 >>> 24) & 3) < 3) t2[i2] = e2 + 0x1000000;
    return pixel;
};

const decodeRect = (codec, bytes, from, to, p, history, width, height) => {
    const count = width * height, flags = bytes[from];
    if (flags & FLAG_RESET) codec.reset();
    if (flags & FLAG_STORED) {
        if (to - from !== 1 + count * 3) throw new PatchError("stored patch of the wrong size");
        for (let i = 0, b = from + 1; i < count; i++, b += 3) p[history + i] = BLACK | bytes[b] | (bytes[b + 1] << 8) | (bytes[b + 2] << 16);
        codec.reset();
        return;
    }
    src = bytes;
    at = from + 1;
    end = to;
    let shift = 0;
    if (flags & FLAG_SHIFT) {
        if (to - from < 3) throw new PatchError("patch ends early");
        const zigzag = bytes[at] | (bytes[at + 1] << 8);
        shift = zigzag & 1 ? -((zigzag + 1) >> 1) : zigzag >> 1;
        at += 2;
    }
    ({ probs, t1, t2, palette } = codec);
    range = 0xffffffff;
    code = 0;
    for (let i = 0; i < 4; i++) code = ((code << 8) | nextByte()) >>> 0;

    const hasOld = history > 0;
    const before = (y) => (y + shift >= 0 && y + shift < height ? y + shift : y) * width;
    let oldRun = hasOld, same = 0, x = 0, y = 0, check = 2166136261 | 0;
    while (y < height) {
        const row = history + y * width;
        let was = hasOld ? before(y) : 0, not = 0;
        if (oldRun) {
            let total = getNumber(NUMBER_OLD);
            if (total > count - (y * width + x)) throw new PatchError("patch run out of range");
            oldRun = false;
            same = 0;
            while (total) {
                const run = total < width - x ? total : width - x, source = before(y) + x;
                p.copyWithin(history + y * width + x, source, source + run);
                total -= run;
                x += run;
                if (x === width) {
                    x = 0;
                    y++;
                }
            }
            if (y >= height) break;
            was = before(y);
            not = p[was + x];
        } else if (x === 0 && y > 0) {
            const rows = getNumber(NUMBER_ROWS);
            if (rows > height - y) throw new PatchError("patch rows out of range");
            if (rows) {
                for (let r = 0; r < rows; r++) p.copyWithin(row + r * width, row - width, row);
                y += rows;
                same = 0;
                continue;
            }
        }
        let i = history + y * width + x;
        look(p, i, x, y, width);
        if (!not && w === n && n === nw && n === ne) {
            let run = 0;
            if (y === 0) run = width - x;
            else while (x + run < width && p[i - width + run] === w) run++;
            if (!getBit(P_FLAT)) {
                if (getBit(P_FLAT + 1)) run = getNumber(NUMBER_FLAT);
                else run += getNumber(NUMBER_MORE) + 1;
            }
            if (run > width - x) throw new PatchError("patch run out of range");
            if (run) {
                p.fill(w, i, i + run);
                same = 0;
            }
            x += run;
            if (x === width) {
                x = 0;
                y++;
                continue;
            }
            not = w;
            i += run;
            look(p, i, x, y, width);
        }
        const old = hasOld ? p[was + x] : 0;
        const pixel = getPixel(old, same, not);
        p[i] = pixel;
        check = Math.imul(check ^ pixel, 16777619);
        same = hasOld && pixel === old ? same + 1 : 0;
        if (same >= OLD_RUN_AFTER) oldRun = true;
        if (++x === width) {
            x = 0;
            y++;
        }
    }
    if (getPlain(8) !== check >>> 24) throw new PatchError("patch does not fit what this viewer has");
};

export class PatchPicture {
    constructor(width, height) {
        this.width = width;
        this.height = height;
        this.pixels = new Int32Array(width * height);
        this.codec = new PatchCodec();
    }

    rows(x, y, width, height, each) {
        const columns = Math.min(width, this.width - x);
        if (columns <= 0) return;
        for (let row = 0; row < height && y + row < this.height; row++) each(row * width, (y + row) * this.width + x, columns);
    }

    read(x, y, width, height, into) {
        this.rows(x, y, width, height, (at, from, columns) => into.set(this.pixels.subarray(from, from + columns), at));
    }

    write(x, y, width, height, pixels) {
        this.rows(x, y, width, height, (at, to, columns) => this.pixels.set(pixels.subarray(at, at + columns), to));
    }
}

const number = (body, cursor) => {
    let value = 0, shift = 0, byte;
    do {
        if (cursor.at >= body.length || shift > 28) throw new PatchError("patch header cut off");
        byte = body[cursor.at++];
        value |= (byte & 127) << shift;
        shift += 7;
    } while (byte & 128);
    return value >>> 0;
};

const rectangles = (body, each) => {
    const cursor = { at: 0 }, count = number(body, cursor);
    for (let i = 0; i < count; i++) {
        const x = number(body, cursor), y = number(body, cursor), width = number(body, cursor), height = number(body, cursor), size = number(body, cursor);
        if (!size || !width || !height || size > body.length - cursor.at) throw new PatchError("patch rectangle cut off");
        if (each(x, y, width, height, cursor.at, cursor.at + size) === false) return;
        cursor.at += size;
    }
};

export const patchTouches = (body, rect) => {
    if (!rect) return false;
    let touches = false;
    try {
        rectangles(body, (x, y, width, height) => {
            touches = x < rect.x + rect.w && rect.x < x + width && y < rect.y + rect.h && rect.y < y + height;
            return !touches;
        });
    } catch {
        return true;
    }
    return touches;
};

export const applyPatch = (context, picture, body) => {
    const paint = (x, y, width, height, pixels) => {
        picture.write(x, y, width, height, pixels);
        context.putImageData(new ImageData(new Uint8ClampedArray(pixels.buffer, pixels.byteOffset, pixels.byteLength), width, height), x, y);
    };

    const copies = [];
    rectangles(body, (x, y, width, height, from, to) => {
        if (!(body[from] & FLAG_COPY)) return false;
        const cursor = { at: from + 1 }, fromX = number(body, cursor), fromY = number(body, cursor);
        if (cursor.at > to || fromX + width > picture.width || fromY + height > picture.height || x + width > picture.width || y + height > picture.height)
            throw new PatchError("patch copy out of range");
        const pixels = new Int32Array(width * height);
        picture.read(fromX, fromY, width, height, pixels);
        copies.push({ x, y, width, height, pixels });
    });
    for (const copy of copies) paint(copy.x, copy.y, copy.width, copy.height, copy.pixels);

    rectangles(body, (x, y, width, height, from, to) => {
        const flags = body[from];
        if (flags & FLAG_COPY) return;
        const area = width * height;
        if (area > picture.width * picture.height) throw new PatchError("patch rectangle larger than the picture");
        const history = flags & FLAG_HISTORY ? area : 0;
        const buffer = new Int32Array(history + area);
        if (history) picture.read(x, y, width, height, buffer);
        decodeRect(picture.codec, body, from, to, buffer, history, width, height);
        paint(x, y, width, height, history ? buffer.subarray(history) : buffer);
    });
};
