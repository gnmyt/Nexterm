#include "copy.h"

#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#define MIN_DAMAGE 16
#define WORTH_BLOCKS 64
#define WORTH_SHARE 4
#define MIN_MOVED 8
#define SAMPLE_BLOCKS 64
#define SAMPLE_SHARE 8
#define PATTERN 32
#define ROW_STEP 8
#define TABLE_BITS 16
#define MAX_ANCHOR_BLOCKS 4096
#define MAX_ANCHORS_PER_BLOCK 8
#define VOTE_SLOTS 1024
#define MIN_VOTES 3
#define SEARCH_CANDIDATES 3
#define MAX_SKIP 32
#define HASH_BASE 0x9e3779b1u
#define MAX_SUM 16384
#define GENERATION_SHIFT 26
#define GENERATIONS 63u

typedef struct {
    const uint8_t* bgra;
    size_t stride;
    const uint32_t* shadow;
    int width, height;
    const nx_damage* damage;
    const nx_damage* lossy;
} look;

void nx_copy_free(nx_copy* c) {
    free(c->table);
    memset(c, 0, sizeof(*c));
}

void nx_copy_hint(nx_copy* c, const int dx, const int dy, const long pixels) {
    if ((!dx && !dy) || pixels <= 0) return;
    if (dx == c->frame_x && dy == c->frame_y) c->frame_pixels += pixels;
    else if (pixels > c->frame_pixels) {
        c->frame_x = dx;
        c->frame_y = dy;
        c->frame_pixels = pixels;
    }
}

void nx_copy_frame(nx_copy* c) {
    if (!c->frame_pixels) return;
    const int dx = c->frame_x, dy = c->frame_y;
    c->frame_pixels = 0;
    c->frame_x = c->frame_y = 0;
    c->sum_x += dx;
    c->sum_y += dy;
    if (abs(c->sum_x) > MAX_SUM || abs(c->sum_y) > MAX_SUM) c->sum_x = c->sum_y = 0;
    for (int i = 0; i < c->recent_count; i++)
        if (c->recent[i][0] == dx && c->recent[i][1] == dy) return;
    if (c->recent_count == NX_COPY_HINTS) {
        memmove(c->recent, c->recent + 1, sizeof(c->recent[0]) * (NX_COPY_HINTS - 1));
        c->recent_count--;
    }
    c->recent[c->recent_count][0] = (int16_t) dx;
    c->recent[c->recent_count++][1] = (int16_t) dy;
}

static inline bool same_pixels(const uint32_t* a, const uint32_t* b, const int count) {
    uint32_t differ = 0;
    int i = 0;
    for (; i + 8 <= count; i += 8) {
        uint32_t d = 0;
        for (int k = 0; k < 8; k++) d |= a[i + k] ^ b[i + k];
        if (d & 0xffffffu) return false;
    }
    for (; i < count; i++) differ |= a[i] ^ b[i];
    return !(differ & 0xffffffu);
}

static bool block_moved(const look* l, const int bx, const int by, const int dx, const int dy) {
    const int x = bx * NX_BLOCK, y = by * NX_BLOCK;
    const int w = l->width - x < NX_BLOCK ? l->width - x : NX_BLOCK, h = l->height - y < NX_BLOCK ? l->height - y : NX_BLOCK;
    const int sx = x - dx, sy = y - dy;
    if (sx < 0 || sy < 0 || sx + w > l->width || sy + h > l->height) return false;
    for (int row = 0; row < h; row++) {
        const uint32_t* now = (const uint32_t*) (const void*) (l->bgra + (size_t) (y + row) * l->stride) + x;
        const uint32_t* had = l->shadow + (size_t) (sy + row) * (size_t) l->width + sx;
        if (!same_pixels(now, had, w)) return false;
    }
    return !nx_damage_any(l->lossy, sx, sy, w, h);
}

static bool run_moved(const look* l, const int c0, const int c1, const int by, const int dx, const int dy) {
    const int x = c0 * NX_BLOCK, y = by * NX_BLOCK;
    const int w = (c1 * NX_BLOCK > l->width ? l->width : c1 * NX_BLOCK) - x, h = l->height - y < NX_BLOCK ? l->height - y : NX_BLOCK;
    const int sx = x - dx, sy = y - dy;
    if (sx < 0 || sy < 0 || sx + w > l->width || sy + h > l->height) return false;
    for (int row = 0; row < h; row++)
        if (!same_pixels((const uint32_t*) (const void*) (l->bgra + (size_t) (y + row) * l->stride) + x, l->shadow + (size_t) (sy + row) * (size_t) l->width + sx, w))
            return false;
    return !nx_damage_any(l->lossy, sx, sy, w, h);
}

static int try_vector(const look* l, const int dx, const int dy, const int step, nx_damage* moved, int* tried) {
    const nx_damage* d = l->damage;
    int found = 0, index = 0, seen = 0;
    for (int by = 0; by < d->rows; by++) {
        const uint64_t* words = d->bits + (size_t) by * d->words;
        for (int w = 0; w < d->words; w++) {
            for (uint64_t bits = words[w]; bits;) {
                const int first = __builtin_ctzll(bits);
                const uint64_t from = bits >> first;
                const int length = ~from ? __builtin_ctzll(~from) : 64 - first;
                bits &= length + first == 64 ? 0 : ~0ull << (first + length);
                const int c0 = w * 64 + first;
                if (step == 1 && length > 1 && run_moved(l, c0, c0 + length, by, dx, dy)) {
                    found += length;
                    seen += length;
                    if (moved) nx_damage_add(moved, c0 * NX_BLOCK, by * NX_BLOCK, length * NX_BLOCK, NX_BLOCK);
                    continue;
                }
                for (int bx = c0; bx < c0 + length; bx++) {
                    if (index++ % step) continue;
                    seen++;
                    if (!block_moved(l, bx, by, dx, dy)) continue;
                    found++;
                    if (moved) nx_damage_add(moved, bx * NX_BLOCK, by * NX_BLOCK, NX_BLOCK, NX_BLOCK);
                }
            }
        }
    }
    if (tried) *tried = seen;
    return found;
}

static inline uint32_t colour(const uint32_t pixel) {
    return pixel & 0xffffffu;
}

static void index_span(uint32_t* table, const uint32_t* row, const int y, const int xa, const int xb, const uint32_t leaving,
                       const uint32_t tag) {
    uint32_t hash = 0;
    int same = 0;
    for (int i = 0; i < PATTERN; i++) {
        hash = hash * HASH_BASE + colour(row[xa + i]);
        if (i && colour(row[xa + i]) == colour(row[xa + i - 1])) same++;
    }
    for (int x = xa;; x++) {
        if (same != PATTERN - 1) table[hash >> (32 - TABLE_BITS)] = tag | ((((uint32_t) y << 13) | (uint32_t) x) + 1);
        if (x + PATTERN >= xb) break;
        if (colour(row[x]) == colour(row[x + 1])) same--;
        if (colour(row[x + PATTERN]) == colour(row[x + PATTERN - 1])) same++;
        hash = (hash - colour(row[x]) * leaving) * HASH_BASE + colour(row[x + PATTERN]);
    }
}

static int search(nx_copy* c, const look* l, int16_t out[SEARCH_CANDIDATES][2]) {
    uint16_t x0, y0, bw, bh;
    if (!nx_damage_bounds(l->damage, &x0, &y0, &bw, &bh) || bw < PATTERN) return 0;
    if (!c->table) c->table = calloc((size_t) 1 << TABLE_BITS, sizeof(uint32_t));
    if (!c->table) return 0;
    if (++c->generation > GENERATIONS) {
        memset(c->table, 0, sizeof(uint32_t) << TABLE_BITS);
        c->generation = 1;
    }
    const uint32_t tag = c->generation << GENERATION_SHIFT;

    uint32_t leaving = 1;
    for (int i = 1; i < PATTERN; i++) leaving *= HASH_BASE;

    const nx_damage* d = l->damage;
    const int y1 = y0 + bh;
    for (int y = (y0 + ROW_STEP - 1) / ROW_STEP * ROW_STEP; y < y1; y += ROW_STEP) {
        const int by = y / NX_BLOCK;
        const uint64_t* above = d->bits + (size_t) (by > 0 ? by - 1 : by) * d->words;
        const uint64_t* here = d->bits + (size_t) by * d->words;
        const uint64_t* below = d->bits + (size_t) (by + 1 < d->rows ? by + 1 : by) * d->words;
        for (int col = 0; col < d->cols;) {
            const int w = col / 64, bit = col % 64;
            const uint64_t near = (above[w] | here[w] | below[w]) >> bit;
            if (!near) {
                col = (w + 1) * 64;
                continue;
            }
            const int first = col + __builtin_ctzll(near);
            int last = first;
            while (last + 1 < d->cols) {
                const int nw = (last + 1) / 64, nb = (last + 1) % 64;
                if (!(((above[nw] | here[nw] | below[nw]) >> nb) & 1)) break;
                last++;
            }
            col = last + 1;
            const int xa = (first > 0 ? first - 1 : 0) * NX_BLOCK;
            int xb = (last + 2) * NX_BLOCK;
            if (xb > l->width) xb = l->width;
            if (xb - xa < PATTERN) continue;
            index_span(c->table, l->shadow + (size_t) y * (size_t) l->width, y, xa, xb, leaving, tag);
        }
    }

    struct { uint32_t key; uint32_t votes; } slots[VOTE_SLOTS];
    memset(slots, 0, sizeof(slots));
    const int step = d->count > MAX_ANCHOR_BLOCKS ? (d->count + MAX_ANCHOR_BLOCKS - 1) / MAX_ANCHOR_BLOCKS : 1;
    int per_block = MAX_ANCHOR_BLOCKS / d->count;
    if (per_block < 1) per_block = 1;
    if (per_block > MAX_ANCHORS_PER_BLOCK) per_block = MAX_ANCHORS_PER_BLOCK;
    int index = 0;
    for (int by = 0; by < d->rows; by++) {
        const uint64_t* words = d->bits + (size_t) by * d->words;
        for (int w = 0; w < d->words; w++) {
            for (uint64_t bits = words[w]; bits; bits &= bits - 1) {
                if (index++ % step) continue;
                const int bx = w * 64 + __builtin_ctzll(bits);
                for (int k = 0; k < per_block; k++) {
                    const int ax = bx * NX_BLOCK + (k & 1) * (NX_BLOCK / 2), ay = by * NX_BLOCK + ((bx * 5 + by * 3 + k * 11) & (NX_BLOCK - 1));
                    if (ax + PATTERN > l->width || ay >= l->height) continue;
                    const uint32_t* now = (const uint32_t*) (const void*) (l->bgra + (size_t) ay * l->stride) + ax;
                    uint32_t hash = 0;
                    bool flat = true;
                    for (int i = 0; i < PATTERN; i++) {
                        hash = hash * HASH_BASE + colour(now[i]);
                        if (colour(now[i]) != colour(now[0])) flat = false;
                    }
                    if (flat) continue;
                    const uint32_t stored = c->table[hash >> (32 - TABLE_BITS)];
                    if ((stored >> GENERATION_SHIFT) != c->generation) continue;
                    const uint32_t entry = stored & ((1u << GENERATION_SHIFT) - 1);
                    const int dx = ax - (int) ((entry - 1) & 0x1fff), dy = ay - (int) ((entry - 1) >> 13);
                    if (!dx && !dy) continue;
                    const uint32_t key = ((uint32_t) (dx + 0x8000) << 16) | (uint32_t) (dy + 0x8000);
                    uint32_t slot = (key * HASH_BASE) >> 22;
                    for (int probe = 0; probe < 8; probe++, slot = (slot + 1) % VOTE_SLOTS) {
                        if (slots[slot].votes && slots[slot].key != key) continue;
                        slots[slot].key = key;
                        slots[slot].votes++;
                        break;
                    }
                }
            }
        }
    }

    int count = 0;
    uint32_t best[SEARCH_CANDIDATES] = { 0 };
    for (int i = 0; i < VOTE_SLOTS; i++) {
        if (slots[i].votes < MIN_VOTES) continue;
        int at = count < SEARCH_CANDIDATES ? count : SEARCH_CANDIDATES - 1;
        if (count == SEARCH_CANDIDATES && slots[i].votes <= best[at]) continue;
        while (at > 0 && best[at - 1] < slots[i].votes) {
            best[at] = best[at - 1];
            out[at][0] = out[at - 1][0];
            out[at][1] = out[at - 1][1];
            at--;
        }
        best[at] = slots[i].votes;
        out[at][0] = (int16_t) ((int) (slots[i].key >> 16) - 0x8000);
        out[at][1] = (int16_t) ((int) (slots[i].key & 0xffff) - 0x8000);
        if (count < SEARCH_CANDIDATES) count++;
    }
    return count;
}

#define ONE_RECT_SHARE 10

static bool one_rectangle(const look* l, nx_damage* moved, const int dx, const int dy, const int ca, const int cb, const int ra, const int rb) {
    if (ra >= rb || ca >= cb || (cb - ca) * (rb - ra) > moved->count * 3) return false;
    int best = 0, best_from = ra, run = 0;
    for (int by = ra; by < rb; by++) {
        bool whole = true;
        for (int bx = ca; whole && bx < cb; bx++)
            whole = nx_damage_any(moved, bx * NX_BLOCK, by * NX_BLOCK, 1, 1) || block_moved(l, bx, by, dx, dy);
        run = whole ? run + 1 : 0;
        if (run > best) {
            best = run;
            best_from = by - run + 1;
        }
    }
    int inside = 0;
    for (int by = best_from; by < best_from + best; by++)
        for (int bx = ca; bx < cb; bx++) inside += nx_damage_any(moved, bx * NX_BLOCK, by * NX_BLOCK, 1, 1);
    if (inside * ONE_RECT_SHARE < moved->count * (ONE_RECT_SHARE - 1)) return false;
    nx_damage_clear(moved);
    nx_damage_add(moved, ca * NX_BLOCK, best_from * NX_BLOCK, (cb - ca) * NX_BLOCK, best * NX_BLOCK);
    return true;
}

static void fill_bounds(const look* l, nx_damage* moved, const int dx, const int dy) {
    uint16_t x, y, w, h;
    if (!nx_damage_bounds(moved, &x, &y, &w, &h)) return;
    const int c0 = x / NX_BLOCK, c1 = (x + w + NX_BLOCK - 1) / NX_BLOCK, r0 = y / NX_BLOCK, r1 = (y + h + NX_BLOCK - 1) / NX_BLOCK;
    if (one_rectangle(l, moved, dx, dy, c0, c1, r0, r1)) return;
    int in_row[r1 - r0], in_col[c1 - c0], most_row = 0, most_col = 0;
    memset(in_row, 0, sizeof(in_row));
    memset(in_col, 0, sizeof(in_col));
    for (int by = r0; by < r1; by++) {
        for (int bx = c0; bx < c1; bx++) {
            if (!nx_damage_any(moved, bx * NX_BLOCK, by * NX_BLOCK, 1, 1)) continue;
            if (++in_row[by - r0] > most_row) most_row = in_row[by - r0];
            if (++in_col[bx - c0] > most_col) most_col = in_col[bx - c0];
        }
    }
    int ra = r0, rb = r1, ca = c0, cb = c1;
    while (ra < rb && in_row[ra - r0] * 2 < most_row) ra++;
    while (rb > ra && in_row[rb - 1 - r0] * 2 < most_row) rb--;
    while (ca < cb && in_col[ca - c0] * 2 < most_col) ca++;
    while (cb > ca && in_col[cb - 1 - c0] * 2 < most_col) cb--;
    if (ca != c0 || cb != c1 || ra != r0 || rb != r1) one_rectangle(l, moved, dx, dy, ca, cb, ra, rb);
}

static bool worth(const int moved, const int damaged) {
    return moved >= MIN_MOVED && (moved >= WORTH_BLOCKS || moved * WORTH_SHARE >= damaged);
}

static void consider(const look* l, const int dx, const int dy, nx_damage* moved, nx_damage* scratch, int* best, int* best_x, int* best_y) {
    const int step = l->damage->count / SAMPLE_BLOCKS;
    if (!dx && !dy) return;
    if (step > 1) {
        int tried = 0;
        if (try_vector(l, dx, dy, step, NULL, &tried) * SAMPLE_SHARE < tried) return;
    }
    nx_damage* into = *best ? scratch : moved;
    nx_damage_clear(into);
    const int found = try_vector(l, dx, dy, 1, into, NULL);
    if (found <= *best) return;
    if (into != moved) {
        nx_damage_clear(moved);
        nx_damage_union(moved, into);
    }
    *best = found;
    *best_x = dx;
    *best_y = dy;
}

static void remember(nx_copy* c, const int dx, const int dy) {
    int at = 0;
    while (at < c->found_count && (c->found[at][0] != dx || c->found[at][1] != dy)) at++;
    if (at == c->found_count && c->found_count < NX_COPY_FOUND) c->found_count++;
    if (at == NX_COPY_FOUND) at--;
    memmove(c->found + 1, c->found, sizeof(c->found[0]) * (size_t) at);
    c->found[0][0] = (int16_t) dx;
    c->found[0][1] = (int16_t) dy;
}

int nx_copy_find(nx_copy* c, const uint8_t* bgra, const size_t stride, const uint32_t* shadow, const int width, const int height,
                 const nx_damage* damage, const nx_damage* lossy, nx_damage* moved, nx_damage* scratch, int* dx, int* dy) {
    const look l = { bgra, stride, shadow, width, height, damage, lossy };
    int16_t candidates[NX_COPY_HINTS + NX_COPY_FOUND + 1][2], found[SEARCH_CANDIDATES][2];
    int count = 0;

    candidates[count][0] = (int16_t) c->sum_x;
    candidates[count++][1] = (int16_t) c->sum_y;
    for (int i = c->recent_count - 1; i >= 0; i--) {
        candidates[count][0] = c->recent[i][0];
        candidates[count++][1] = c->recent[i][1];
    }
    for (int i = 0; i < c->found_count; i++) {
        candidates[count][0] = c->found[i][0];
        candidates[count++][1] = c->found[i][1];
    }
    c->sum_x = c->sum_y = c->recent_count = 0;
    if (damage->count < MIN_DAMAGE || width > 8191 || height > 8191) return 0;

    int best = 0, best_x = 0, best_y = 0;
    for (int i = 0; i < count && best * 2 < damage->count; i++) {
        bool again = false;
        for (int j = 0; j < i; j++) again = again || (candidates[j][0] == candidates[i][0] && candidates[j][1] == candidates[i][1]);
        if (!again) consider(&l, candidates[i][0], candidates[i][1], moved, scratch, &best, &best_x, &best_y);
    }
    if (best * WORTH_SHARE < damage->count) {
        if (c->skip) c->skip--;
        else {
            const int more = search(c, &l, found);
            for (int i = 0; i < more && best * 2 < damage->count; i++) consider(&l, found[i][0], found[i][1], moved, scratch, &best, &best_x, &best_y);
            if (worth(best, damage->count)) c->failures = 0;
            else {
                c->failures = !c->failures ? 1 : c->failures * 2 > MAX_SKIP ? MAX_SKIP : c->failures * 2;
                c->skip = c->failures;
            }
        }
    }
    if (!worth(best, damage->count)) {
        nx_damage_clear(moved);
        return 0;
    }
    remember(c, best_x, best_y);
    fill_bounds(&l, moved, best_x, best_y);
    *dx = best_x;
    *dy = best_y;
    return moved->count;
}

static bool pixels_moved(const look* l, const int x, const int y, const int w, const int h, const int dx, const int dy) {
    const int sx = x - dx, sy = y - dy;
    if (x < 0 || y < 0 || x + w > l->width || y + h > l->height || sx < 0 || sy < 0 || sx + w > l->width || sy + h > l->height) return false;
    for (int row = 0; row < h; row++) {
        const uint32_t* now = (const uint32_t*) (const void*) (l->bgra + (size_t) (y + row) * l->stride) + x;
        const uint32_t* had = l->shadow + (size_t) (sy + row) * (size_t) l->width + sx;
        if (!same_pixels(now, had, w)) return false;
    }
    return !nx_damage_any(l->lossy, sx, sy, w, h);
}

void nx_copy_grow(const uint8_t* bgra, const size_t stride, const uint32_t* shadow, const int width, const int height, const nx_damage* lossy,
                  const int dx, const int dy, uint16_t* x, uint16_t* y, uint16_t* w, uint16_t* h) {
    const look l = { bgra, stride, shadow, width, height, NULL, lossy };
    int x0 = *x, y0 = *y, x1 = *x + *w, y1 = *y + *h;
    for (int i = 0; i < NX_BLOCK - 1 && pixels_moved(&l, x0, y0 - 1, x1 - x0, 1, dx, dy); i++) y0--;
    for (int i = 0; i < NX_BLOCK - 1 && pixels_moved(&l, x0, y1, x1 - x0, 1, dx, dy); i++) y1++;
    for (int i = 0; i < NX_BLOCK - 1 && pixels_moved(&l, x0 - 1, y0, 1, y1 - y0, dx, dy); i++) x0--;
    for (int i = 0; i < NX_BLOCK - 1 && pixels_moved(&l, x1, y0, 1, y1 - y0, dx, dy); i++) x1++;
    *x = (uint16_t) x0;
    *y = (uint16_t) y0;
    *w = (uint16_t) (x1 - x0);
    *h = (uint16_t) (y1 - y0);
}
