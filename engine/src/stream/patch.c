#include "patch.h"
#include "wire.h"

#include <stdlib.h>
#include <string.h>

#define ENCLOSE_SHARE 3

static bool next_run(const uint64_t* words, const int cols, const int from, int* c0, int* c1) {
    int c = from;
    for (; c < cols; c = (c / 64 + 1) * 64) {
        const uint64_t set = words[c / 64] >> (c % 64);
        if (!set) continue;
        c += __builtin_ctzll(set);
        break;
    }
    if (c >= cols) return false;
    *c0 = c;
    for (; c < cols; c = (c / 64 + 1) * 64) {
        const uint64_t clear = ~words[c / 64] >> (c % 64);
        if (!clear) continue;
        c += __builtin_ctzll(clear);
        break;
    }
    *c1 = c > cols ? cols : c;
    return true;
}

int nx_patch_rects(const nx_damage* d, nx_patch_rect* out, const int max) {
    int above[max > 0 ? max : 1], below[max > 0 ? max : 1];
    int count = 0, above_count = 0;
    for (int row = 0; row < d->rows && d->count; row++) {
        const uint64_t* words = d->bits + (size_t) row * d->words;
        int below_count = 0, c0, c1;
        const int y = row * NX_BLOCK, h = (y + NX_BLOCK > d->height ? d->height : y + NX_BLOCK) - y;
        for (int from = 0; next_run(words, d->cols, from, &c0, &c1); from = c1) {
            const int x = c0 * NX_BLOCK, w = (c1 * NX_BLOCK > d->width ? d->width : c1 * NX_BLOCK) - x;
            int joined = -1;
            for (int i = 0; i < above_count && joined < 0; i++)
                if (out[above[i]].x == x && out[above[i]].w == w) joined = above[i];
            if (joined >= 0) {
                out[joined].h = (uint16_t) (out[joined].h + h);
            } else {
                if (count == max) return -1;
                joined = count;
                out[count++] = (nx_patch_rect) { (uint16_t) x, (uint16_t) y, (uint16_t) w, (uint16_t) h };
            }
            below[below_count++] = joined;
        }
        memcpy(above, below, (size_t) below_count * sizeof(int));
        above_count = below_count;
    }
    return count;
}

bool nx_patch_enclose(const nx_patch_rect* rects, const int count, nx_patch_rect* around) {
    if (count < 2) return false;
    int x0 = rects[0].x, y0 = rects[0].y, x1 = x0 + rects[0].w, y1 = y0 + rects[0].h;
    size_t area = 0;
    for (int i = 0; i < count; i++) {
        if (rects[i].x < x0) x0 = rects[i].x;
        if (rects[i].y < y0) y0 = rects[i].y;
        if (rects[i].x + rects[i].w > x1) x1 = rects[i].x + rects[i].w;
        if (rects[i].y + rects[i].h > y1) y1 = rects[i].y + rects[i].h;
        area += (size_t) rects[i].w * rects[i].h;
    }
    if ((size_t) (x1 - x0) * (size_t) (y1 - y0) > area * ENCLOSE_SHARE) return false;
    *around = (nx_patch_rect) { (uint16_t) x0, (uint16_t) y0, (uint16_t) (x1 - x0), (uint16_t) (y1 - y0) };
    return true;
}

#define T1_BITS 16
#define T2_BITS 18
#define TAG_MASK 63u
#define PALETTE_BITS 10
#define PALETTE (1 << PALETTE_BITS)
#define PROB_BITS 12
#define PROB_ONE (1u << PROB_BITS)
#define PROB_SHIFT 4
#define OLD_RUN_AFTER 4

#define FLAG_HISTORY 1
#define FLAG_STORED 2
#define FLAG_SHIFT 4
#define FLAG_RESET 8
#define FLAG_COPY 16

enum { NUMBER_OLD, NUMBER_ROWS, NUMBER_FLAT, NUMBER_MORE, NUMBERS };
#define P_OLD 0
#define P_HIT (P_OLD + 8)
#define P_NEAR (P_HIT + 8)
#define P_FLAT (P_NEAR + 8)
#define P_KNOWN (P_FLAT + 2)
#define P_SLOT (P_KNOWN + 2)
#define P_RAW (P_SLOT + PALETTE)
#define P_NUMBER (P_RAW + 3 * 256)
#define PROBS (P_NUMBER + NUMBERS * 64)

typedef struct {
    uint32_t t1[1u << T1_BITS], t2[1u << T2_BITS], palette[PALETTE];
    uint16_t probs[PROBS];
} model;

struct nx_patch_codec {
    model now, saved;
    bool fresh, saved_fresh;
};

static void model_reset(model* m) {
    memset(m->t1, 0, sizeof(m->t1));
    memset(m->t2, 0, sizeof(m->t2));
    memset(m->palette, 0, sizeof(m->palette));
    for (int i = 0; i < PROBS; i++) m->probs[i] = PROB_ONE / 2;
}

nx_patch_codec* nx_patch_codec_new(void) {
    nx_patch_codec* codec = malloc(sizeof(*codec));
    if (codec) nx_patch_codec_reset(codec);
    return codec;
}

void nx_patch_codec_free(nx_patch_codec* codec) { free(codec); }

void nx_patch_codec_reset(nx_patch_codec* codec) {
    model_reset(&codec->now);
    codec->fresh = true;
}

void nx_patch_codec_save(nx_patch_codec* codec) {
    memcpy(&codec->saved, &codec->now, sizeof(model));
    codec->saved_fresh = codec->fresh;
}

void nx_patch_codec_restore(nx_patch_codec* codec) {
    memcpy(&codec->now, &codec->saved, sizeof(model));
    codec->fresh = codec->saved_fresh;
}

uint8_t* nx_patch_put_number(uint8_t* out, uint32_t value) {
    for (; value >= 128; value >>= 7) *out++ = (uint8_t) (value | 128);
    *out++ = (uint8_t) value;
    return out;
}

const uint8_t* nx_patch_get_number(const uint8_t* at, const uint8_t* end, uint32_t* value) {
    *value = 0;
    for (int shift = 0; shift <= 28; shift += 7) {
        if (at >= end) return NULL;
        const uint8_t byte = *at++;
        *value |= (uint32_t) (byte & 127) << shift;
        if (!(byte & 128)) return at;
    }
    return NULL;
}

#if defined(__GNUC__) && !defined(__clang__)
__attribute__((optimize("O3")))
#endif
void nx_patch_pixels(uint32_t* to, const uint8_t* bgrx, const size_t count) {
    for (size_t i = 0; i < count; i++) {
        uint32_t v;
        memcpy(&v, bgrx + i * 4, 4);
#if __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
        v = __builtin_bswap32(v);
#endif
        to[i] = 0xff000000u | (v & 0x0000ff00u) | ((v >> 16) & 0xffu) | ((v & 0xffu) << 16);
    }
}

size_t nx_patch_copy(uint8_t* out, const uint32_t from_x, const uint32_t from_y) {
    uint8_t* at = out;
    *at++ = FLAG_COPY;
    at = nx_patch_put_number(at, from_x);
    at = nx_patch_put_number(at, from_y);
    return (size_t) (at - out);
}

size_t nx_patch_bound(const size_t pixels) {
    return pixels * 3 + 16;
}

typedef struct {
    uint64_t low;
    uint32_t range;
    uint8_t cache;
    size_t pending;
    bool started, full;
    uint8_t* out;
    uint8_t* limit;
} encoder;

static inline void put_byte(encoder* e, const uint8_t byte) {
    if (e->out < e->limit) *e->out++ = byte;
    else e->full = true;
}

static void shift_low(encoder* e) {
    if ((uint32_t) e->low < 0xff000000u || (e->low >> 32)) {
        const uint8_t carry = (uint8_t) (e->low >> 32);
        if (e->started) put_byte(e, (uint8_t) (e->cache + carry));
        e->started = true;
        for (; e->pending; e->pending--) put_byte(e, (uint8_t) (0xff + carry));
        e->cache = (uint8_t) (e->low >> 24);
    } else {
        e->pending++;
    }
    e->low = (e->low & 0x00ffffffu) << 8;
}

static inline void put_bit(encoder* e, uint16_t* prob, const unsigned bit) {
    const uint32_t bound = (e->range >> PROB_BITS) * *prob;
    if (bit) {
        e->range = bound;
        *prob = (uint16_t) (*prob + ((PROB_ONE - *prob) >> PROB_SHIFT));
    } else {
        e->low += bound;
        e->range -= bound;
        *prob = (uint16_t) (*prob - (*prob >> PROB_SHIFT));
    }
    while (e->range < (1u << 24)) { e->range <<= 8; shift_low(e); }
}

static inline void put_plain(encoder* e, const uint32_t value, int bits) {
    while (bits--) {
        e->range >>= 1;
        if ((value >> bits) & 1) e->low += e->range;
        while (e->range < (1u << 24)) { e->range <<= 8; shift_low(e); }
    }
}

static void finish(encoder* e, const uint8_t* start) {
    for (int shift = 24; shift >= 8; shift -= 8) {
        const uint64_t mask = ((uint64_t) 1 << shift) - 1, rounded = (e->low + mask) & ~mask;
        if (rounded - e->low < e->range) { e->low = rounded; break; }
    }
    for (int i = 0; i < 5; i++) shift_low(e);
    while (e->out > start && e->out[-1] == 0) e->out--;
}

typedef struct {
    uint32_t range, code;
    const uint8_t* at;
    const uint8_t* end;
} decoder;

static inline uint32_t next_byte(decoder* d) { return d->at < d->end ? *d->at++ : 0; }

static inline unsigned get_bit(decoder* d, uint16_t* prob) {
    const uint32_t bound = (d->range >> PROB_BITS) * *prob;
    unsigned bit;
    if (d->code < bound) {
        d->range = bound;
        *prob = (uint16_t) (*prob + ((PROB_ONE - *prob) >> PROB_SHIFT));
        bit = 1;
    } else {
        d->code -= bound;
        d->range -= bound;
        *prob = (uint16_t) (*prob - (*prob >> PROB_SHIFT));
        bit = 0;
    }
    while (d->range < (1u << 24)) { d->range <<= 8; d->code = (d->code << 8) | next_byte(d); }
    return bit;
}

static inline uint32_t get_plain(decoder* d, int bits) {
    uint32_t value = 0;
    while (bits--) {
        d->range >>= 1;
        const unsigned bit = d->code >= d->range;
        if (bit) d->code -= d->range;
        value = (value << 1) | bit;
        while (d->range < (1u << 24)) { d->range <<= 8; d->code = (d->code << 8) | next_byte(d); }
    }
    return value;
}

static void put_number(encoder* e, uint16_t* probs, const uint32_t value) {
    const uint32_t v = value + 1;
    const int bits = 31 - __builtin_clz(v);
    for (int i = 0; i < bits; i++) put_bit(e, probs + i, 1);
    if (bits < 31) put_bit(e, probs + bits, 0);
    if (bits >= 1) put_bit(e, probs + 32 + bits, (v >> (bits - 1)) & 1);
    if (bits >= 2) put_plain(e, v & ((1u << (bits - 1)) - 1), bits - 1);
}

static uint32_t get_number(decoder* d, uint16_t* probs) {
    int bits = 0;
    while (bits < 31 && get_bit(d, probs + bits)) bits++;
    uint32_t v = 1;
    if (bits >= 1) v = (v << 1) | get_bit(d, probs + 32 + bits);
    if (bits >= 2) v = (v << (bits - 1)) | get_plain(d, bits - 1);
    return v - 1;
}

static void put_tree(encoder* e, uint16_t* probs, const unsigned byte, const int bits) {
    unsigned node = 1;
    for (int i = bits - 1; i >= 0; i--) {
        const unsigned bit = (byte >> i) & 1;
        put_bit(e, probs + node, bit);
        node = (node << 1) | bit;
    }
}

static unsigned get_tree(decoder* d, uint16_t* probs, const int bits) {
    unsigned node = 1;
    while (node < (1u << bits)) node = (node << 1) | get_bit(d, probs + node);
    return node & ((1u << bits) - 1);
}

typedef struct {
    uint32_t w, n, nw, ne, ww, nn;
} around;

static inline around look(const uint32_t* p, const size_t i, const int x, const int y, const int width) {
    around a;
    a.n = y > 0 ? p[i - (size_t) width] : x > 0 ? p[i - 1] : 0xff000000u;
    a.w = x > 0 ? p[i - 1] : a.n;
    a.nw = x > 0 && y > 0 ? p[i - (size_t) width - 1] : a.n;
    a.ne = y > 0 && x < width - 1 ? p[i - (size_t) width + 1] : a.n;
    a.ww = x > 1 ? p[i - 2] : a.w;
    a.nn = y > 1 ? p[i - 2 * (size_t) width] : a.n;
    return a;
}

typedef struct {
    uint32_t i1, i2, tag;
    uint32_t guess, other;
    unsigned trust;
} prediction;

static inline prediction predict(const model* m, const around* a) {
    prediction p;
    const uint32_t h1 = a->w * 0x9e3779b1u + a->n * 0x85ebca77u + a->nw * 0xc2b2ae3du + a->ne * 0x27d4eb2fu;
    uint32_t h2 = h1 + a->ww * 0x165667b1u + a->nn * 0xd3a2646du;
    h2 = (h2 ^ (h2 >> 15)) * 0x2c1b3c6du;
    p.i1 = h1 >> (32 - T1_BITS);
    p.i2 = h2 >> (32 - T2_BITS);
    p.tag = (h2 >> 6) & TAG_MASK;
    const uint32_t e1 = m->t1[p.i1], e2 = m->t2[p.i2];
    const uint32_t c1 = e1 | 0xff000000u, c2 = e2 | 0xff000000u;
    if ((e2 >> 26) == p.tag && (e2 & 0x03ffffffu)) {
        p.guess = c2;
        p.other = c1 != c2 ? c1 : 0;
        p.trust = 4 + ((e2 >> 24) & 3);
    } else {
        p.guess = c1;
        p.other = 0;
        p.trust = (e1 >> 24) & 3;
    }
    return p;
}

static inline void learn(model* m, const prediction* p, const uint32_t pixel) {
    const uint32_t colour = pixel & 0x00ffffffu, e1 = m->t1[p->i1], e2 = m->t2[p->i2];
    if ((e1 & 0x00ffffffu) == colour) { if ((e1 >> 24) < 3) m->t1[p->i1] = e1 + (1u << 24); }
    else m->t1[p->i1] = colour;
    if ((e2 >> 26) == p->tag && (e2 & 0x00ffffffu) == colour) { if (((e2 >> 24) & 3) < 3) m->t2[p->i2] = e2 + (1u << 24); }
    else m->t2[p->i2] = colour | (p->tag << 26);
}

static inline int median3(const int a, const int b, const int c) {
    const int low = a < b ? a : b, high = a < b ? b : a;
    return c <= low ? high : c >= high ? low : a + b - c;
}

static inline unsigned expect(const around* a, const int shift) {
    const int w = (a->w >> shift) & 255, n = (a->n >> shift) & 255, nw = (a->nw >> shift) & 255;
    return (unsigned) median3(w, n, nw);
}

static inline unsigned palette_slot(const uint32_t pixel) {
    return (pixel * 0x9e3779b1u) >> (32 - PALETTE_BITS);
}

static inline void put_pixel(encoder* e, model* m, const around* a, const uint32_t pixel, const uint32_t old, const unsigned same, const uint32_t not) {
    const prediction p = predict(m, a);
    uint32_t out[8];
    int outs = 0;
    if (not) out[outs++] = not;
    if (old && old != not) {
        const unsigned hit = pixel == old;
        put_bit(e, m->probs + P_OLD + (same < 3 ? same : 3) * 2 + (old == p.guess), hit);
        if (hit) goto done;
        out[outs++] = old;
    }
    const uint32_t tries[6] = { p.guess, p.other, a->w, a->n, a->ne, a->nw };
    for (int t = 0, coded = 0; t < 6; t++) {
        const uint32_t c = tries[t];
        if (!c) continue;
        int k = 0;
        while (k < outs && out[k] != c) k++;
        if (k < outs) continue;
        const unsigned hit = pixel == c;
        put_bit(e, m->probs + (t == 0 ? P_HIT + p.trust : P_NEAR + coded), hit);
        if (hit) goto done;
        out[outs++] = c;
        if (t) coded++;
    }
    {
        const unsigned slot = palette_slot(pixel), known = m->palette[slot] == pixel;
        put_bit(e, m->probs + P_KNOWN, known);
        if (known) {
            put_tree(e, m->probs + P_SLOT, slot, PALETTE_BITS);
        } else {
            const unsigned green = (((pixel >> 8) & 255) - expect(a, 8)) & 255;
            put_tree(e, m->probs + P_RAW, green, 8);
            put_tree(e, m->probs + P_RAW + 256, ((pixel & 255) - expect(a, 0) - green) & 255, 8);
            put_tree(e, m->probs + P_RAW + 512, (((pixel >> 16) & 255) - expect(a, 16) - green) & 255, 8);
            m->palette[slot] = pixel;
        }
    }
done:
    learn(m, &p, pixel);
}

static inline uint32_t get_pixel(decoder* d, model* m, const around* a, const uint32_t old, const unsigned same, const uint32_t not) {
    const prediction p = predict(m, a);
    uint32_t out[8], pixel;
    int outs = 0;
    if (not) out[outs++] = not;
    if (old && old != not) {
        if (get_bit(d, m->probs + P_OLD + (same < 3 ? same : 3) * 2 + (old == p.guess))) { pixel = old; goto done; }
        out[outs++] = old;
    }
    const uint32_t tries[6] = { p.guess, p.other, a->w, a->n, a->ne, a->nw };
    for (int t = 0, coded = 0; t < 6; t++) {
        const uint32_t c = tries[t];
        if (!c) continue;
        int k = 0;
        while (k < outs && out[k] != c) k++;
        if (k < outs) continue;
        if (get_bit(d, m->probs + (t == 0 ? P_HIT + p.trust : P_NEAR + coded))) { pixel = c; goto done; }
        out[outs++] = c;
        if (t) coded++;
    }
    if (get_bit(d, m->probs + P_KNOWN)) {
        pixel = m->palette[get_tree(d, m->probs + P_SLOT, PALETTE_BITS)];
        if (!pixel) pixel = 0xff000000u;
    } else {
        const unsigned green = get_tree(d, m->probs + P_RAW, 8);
        pixel = 0xff000000u | (((green + expect(a, 8)) & 255) << 8);
        pixel |= (get_tree(d, m->probs + P_RAW + 256, 8) + expect(a, 0) + green) & 255;
        pixel |= ((get_tree(d, m->probs + P_RAW + 512, 8) + expect(a, 16) + green) & 255) << 16;
        m->palette[palette_slot(pixel)] = pixel;
    }
done:
    learn(m, &p, pixel);
    return pixel;
}

static inline size_t same_run(const uint32_t* a, const uint32_t* b, const size_t max) {
    size_t n = 0;
    while (n + 8 <= max && memcmp(a + n, b + n, 32) == 0) n += 8;
    while (n < max && a[n] == b[n]) n++;
    return n;
}

static int find_shift(const uint32_t* old, const uint32_t* now, const int width, const int height) {
    enum { SLOTS = 4096, SAMPLES = 160 };
    if (height < 8 || height > 32767) return 0;
    uint32_t* hashes = malloc((size_t) height * 2 * sizeof(uint32_t));
    int16_t* where = malloc(SLOTS * sizeof(int16_t));
    int* votes = calloc((size_t) height * 2 + 1, sizeof(int));
    int best = 0;
    if (hashes && where && votes) {
        int moved = 0;
        const int step = width > 2 * SAMPLES ? width / SAMPLES : 1;
        for (int y = 0; y < height; y++) {
            const uint32_t* a = old + (size_t) y * width;
            const uint32_t* b = now + (size_t) y * width;
            uint32_t ha = 0, hb = 0;
            for (int x = 0; x < width; x += step) { ha = (ha + a[x]) * 0x9e3779b1u; hb = (hb + b[x]) * 0x9e3779b1u; }
            hashes[y] = ha;
            hashes[height + y] = hb;
            if (ha != hb) moved++;
        }
        if (moved >= 8) {
            memset(where, -1, SLOTS * sizeof(int16_t));
            for (int y = 1; y < height; y++)
                if (hashes[y] != hashes[y - 1]) where[hashes[y] >> 20] = (int16_t) y;
            for (int y = 1; y < height; y++) {
                const uint32_t h = hashes[height + y];
                if (h == hashes[y] || h == hashes[height + y - 1]) continue;
                const int from = where[h >> 20];
                if (from >= 0 && hashes[from] == h) votes[from - y + height]++;
            }
            for (int s = -height + 1; s < height; s++)
                if (votes[s + height] > votes[best + height]) best = s;
            if (votes[best + height] < 4) best = 0;
        }
    }
    free(hashes); free(where); free(votes);
    return best;
}

static inline int flat_above(const uint32_t* p, const size_t i, const int x, const int y, const int width, const uint32_t colour) {
    if (y == 0) return width - x;
    int n = 0;
    while (x + n < width && p[i - (size_t) width + (size_t) n] == colour) n++;
    return n;
}

static inline const uint32_t* row_before(const uint32_t* old, const int y, const int shift, const int width, const int height) {
    return old + (size_t) (y + shift >= 0 && y + shift < height ? y + shift : y) * (size_t) width;
}

size_t nx_patch_compress(nx_patch_codec* codec, const uint32_t* pixels, const size_t history, const int width, const int height, uint8_t* out) {
    model* m = &codec->now;
    const uint32_t* now = pixels + history;
    const size_t count = (size_t) width * (size_t) height;
    uint8_t* start = out;
    const int shift = history ? find_shift(pixels, now, width, height) : 0;
    const unsigned reset = codec->fresh ? FLAG_RESET : 0;
    codec->fresh = false;
    *out++ = (uint8_t) ((history ? FLAG_HISTORY : 0) | (shift ? FLAG_SHIFT : 0) | reset);
    if (shift) {
        const uint32_t zigzag = (uint32_t) (shift < 0 ? -2 * shift - 1 : 2 * shift);
        *out++ = (uint8_t) zigzag;
        *out++ = (uint8_t) (zigzag >> 8);
    }
    encoder e = { .range = 0xffffffffu, .out = out, .limit = start + 1 + count * 3 };
    bool old_run = history > 0;
    unsigned same = 0;
    uint32_t check = 2166136261u;
    int x = 0, y = 0;
    while (y < height && !e.full) {
        const size_t row = (size_t) y * (size_t) width;
        const uint32_t* was = history ? row_before(pixels, y, shift, width, height) : NULL;
        uint32_t not = 0;
        if (old_run) {
            size_t total = 0;
            int yy = y, xx = x;
            while (yy < height) {
                const size_t run = same_run(now + (size_t) yy * width + xx, row_before(pixels, yy, shift, width, height) + xx, (size_t) (width - xx));
                total += run;
                if (run < (size_t) (width - xx)) { xx += (int) run; break; }
                yy++;
                xx = 0;
            }
            put_number(&e, m->probs + P_NUMBER + NUMBER_OLD * 64, (uint32_t) total);
            old_run = false;
            same = 0;
            if (yy != y || xx != x) { y = yy; x = xx; if (y >= height) break; was = row_before(pixels, y, shift, width, height); }
            not = was[x];
        } else if (x == 0 && y > 0) {
            int rows = 0;
            while (y + rows < height && memcmp(now + row + (size_t) rows * width, now + row + (size_t) (rows - 1) * width, (size_t) width * 4) == 0) rows++;
            put_number(&e, m->probs + P_NUMBER + NUMBER_ROWS * 64, (uint32_t) rows);
            if (rows) { y += rows; same = 0; continue; }
        }
        size_t i = (size_t) y * (size_t) width + (size_t) x;
        around a = look(now, i, x, y, width);
        if (!not && a.w == a.n && a.n == a.nw && a.n == a.ne) {
            int run = 0;
            while (x + run < width && now[i + (size_t) run] == a.w) run++;
            const int above = flat_above(now, i, x, y, width, a.w);
            put_bit(&e, m->probs + P_FLAT, run == above);
            if (run != above) {
                put_bit(&e, m->probs + P_FLAT + 1, run < above);
                if (run < above) put_number(&e, m->probs + P_NUMBER + NUMBER_FLAT * 64, (uint32_t) run);
                else put_number(&e, m->probs + P_NUMBER + NUMBER_MORE * 64, (uint32_t) (run - above - 1));
            }
            if (run) same = 0;
            x += run;
            if (x == width) { x = 0; y++; continue; }
            not = a.w;
            i += (size_t) run;
            a = look(now, i, x, y, width);
        }
        const uint32_t pixel = now[i], old = was ? was[x] : 0;
        put_pixel(&e, m, &a, pixel, old, same, not);
        check = (check ^ pixel) * 16777619u;
        same = was && pixel == old ? same + 1 : 0;
        if (same >= OLD_RUN_AFTER) old_run = true;
        if (++x == width) { x = 0; y++; }
    }
    put_plain(&e, check >> 24, 8);
    if (!e.full) finish(&e, out);
    if (e.full) {
        model_reset(m);
        out = start;
        *out++ = (uint8_t) (FLAG_STORED | reset);
        for (size_t i = 0; i < count; i++) {
            *out++ = (uint8_t) now[i];
            *out++ = (uint8_t) (now[i] >> 8);
            *out++ = (uint8_t) (now[i] >> 16);
        }
        return (size_t) (out - start);
    }
    return (size_t) (e.out - start);
}

bool nx_patch_decompress(nx_patch_codec* codec, const uint8_t* data, const size_t size, uint32_t* pixels, const size_t history, const int width, const int height) {
    model* m = &codec->now;
    const size_t count = (size_t) width * (size_t) height;
    if (size < 1) return false;
    const unsigned flags = data[0];
    uint32_t* now = pixels + history;
    if (flags & FLAG_RESET) model_reset(m);
    if (flags & FLAG_STORED) {
        if (size != 1 + count * 3) return false;
        for (size_t i = 0; i < count; i++) now[i] = 0xff000000u | data[1 + i * 3] | ((uint32_t) data[2 + i * 3] << 8) | ((uint32_t) data[3 + i * 3] << 16);
        model_reset(m);
        return true;
    }
    if (history != (flags & FLAG_HISTORY ? count : 0)) return false;
    size_t at = 1;
    int shift = 0;
    if (flags & FLAG_SHIFT) {
        if (size < 3) return false;
        const uint32_t zigzag = data[1] | ((uint32_t) data[2] << 8);
        shift = zigzag & 1 ? -(int) ((zigzag + 1) / 2) : (int) (zigzag / 2);
        at = 3;
    }
    decoder d = { .range = 0xffffffffu, .at = data + at, .end = data + size };
    for (int i = 0; i < 4; i++) d.code = (d.code << 8) | next_byte(&d);
    const bool has_old = flags & FLAG_HISTORY;
    bool old_run = has_old;
    unsigned same = 0;
    uint32_t check = 2166136261u;
    int x = 0, y = 0;
    while (y < height) {
        const size_t row = (size_t) y * (size_t) width;
        const uint32_t* was = has_old ? row_before(pixels, y, shift, width, height) : NULL;
        uint32_t not = 0;
        if (old_run) {
            size_t total = get_number(&d, m->probs + P_NUMBER + NUMBER_OLD * 64);
            if (total > count - (row + (size_t) x)) return false;
            old_run = false;
            same = 0;
            while (total) {
                const size_t run = total < (size_t) (width - x) ? total : (size_t) (width - x);
                memcpy(now + (size_t) y * width + x, row_before(pixels, y, shift, width, height) + x, run * 4);
                total -= run;
                x += (int) run;
                if (x == width) { x = 0; y++; }
            }
            if (y >= height) break;
            was = row_before(pixels, y, shift, width, height);
            not = was[x];
        } else if (x == 0 && y > 0) {
            const uint32_t rows = get_number(&d, m->probs + P_NUMBER + NUMBER_ROWS * 64);
            if (rows > (uint32_t) (height - y)) return false;
            if (rows) {
                for (uint32_t r = 0; r < rows; r++) memcpy(now + row + (size_t) r * width, now + row + (size_t) r * width - (size_t) width, (size_t) width * 4);
                y += (int) rows;
                same = 0;
                continue;
            }
        }
        size_t i = (size_t) y * (size_t) width + (size_t) x;
        around a = look(now, i, x, y, width);
        if (!not && a.w == a.n && a.n == a.nw && a.n == a.ne) {
            uint32_t run = (uint32_t) flat_above(now, i, x, y, width, a.w);
            if (!get_bit(&d, m->probs + P_FLAT)) {
                if (get_bit(&d, m->probs + P_FLAT + 1)) run = get_number(&d, m->probs + P_NUMBER + NUMBER_FLAT * 64);
                else run += get_number(&d, m->probs + P_NUMBER + NUMBER_MORE * 64) + 1;
            }
            if (run > (uint32_t) (width - x)) return false;
            for (uint32_t r = 0; r < run; r++) now[i + r] = a.w;
            if (run) same = 0;
            x += (int) run;
            if (x == width) { x = 0; y++; continue; }
            not = a.w;
            i += run;
            a = look(now, i, x, y, width);
        }
        const uint32_t old = was ? was[x] : 0;
        const uint32_t pixel = get_pixel(&d, m, &a, old, same, not);
        now[i] = pixel;
        check = (check ^ pixel) * 16777619u;
        same = was && pixel == old ? same + 1 : 0;
        if (same >= OLD_RUN_AFTER) old_run = true;
        if (++x == width) { x = 0; y++; }
    }
    return get_plain(&d, 8) == check >> 24;
}
