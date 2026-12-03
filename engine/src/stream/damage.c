#include "damage.h"

#include <stdlib.h>
#include <string.h>

int nx_damage_init(nx_damage* d, const int width, const int height) {
    memset(d, 0, sizeof(*d));
    d->width = width;
    d->height = height;
    d->cols = (width + NX_BLOCK - 1) / NX_BLOCK;
    d->rows = (height + NX_BLOCK - 1) / NX_BLOCK;
    d->words = (d->cols + 63) / 64;
    d->bits = calloc((size_t) d->rows * d->words, sizeof(uint64_t));
    return d->bits ? 0 : -1;
}

void nx_damage_free(nx_damage* d) {
    free(d->bits);
    memset(d, 0, sizeof(*d));
}

void nx_damage_clear(nx_damage* d) {
    if (d->count) memset(d->bits, 0, (size_t) d->rows * d->words * sizeof(uint64_t));
    d->count = 0;
}

static uint64_t column_mask(const int w, const int c0, const int c1) {
    const int lo = c0 > w * 64 ? c0 - w * 64 : 0;
    const int hi = c1 < (w + 1) * 64 ? c1 - w * 64 : 64;
    return (hi - lo == 64) ? ~0ull : (((1ull << (hi - lo)) - 1) << lo);
}

static void set_cols(nx_damage* d, const int row, const int c0, const int c1) {
    uint64_t* words = d->bits + (size_t) row * d->words;
    for (int w = c0 / 64; w <= (c1 - 1) / 64; w++) {
        const uint64_t mask = column_mask(w, c0, c1);
        d->count += __builtin_popcountll(mask & ~words[w]);
        words[w] |= mask;
    }
}

void nx_damage_add(nx_damage* d, int x, int y, int w, int h) {
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > d->width) w = d->width - x;
    if (y + h > d->height) h = d->height - y;
    if (w <= 0 || h <= 0) return;

    const int c0 = x / NX_BLOCK, c1 = (x + w + NX_BLOCK - 1) / NX_BLOCK;
    const int r0 = y / NX_BLOCK, r1 = (y + h + NX_BLOCK - 1) / NX_BLOCK;
    for (int r = r0; r < r1; r++) set_cols(d, r, c0, c1);
}

void nx_damage_fill(nx_damage* d) {
    nx_damage_add(d, 0, 0, d->width, d->height);
}

void nx_damage_union(nx_damage* dst, const nx_damage* src) {
    if (!src->count || dst->rows != src->rows || dst->cols != src->cols) return;
    const size_t n = (size_t) dst->rows * dst->words;
    int count = 0;
    for (size_t i = 0; i < n; i++) {
        dst->bits[i] |= src->bits[i];
        count += __builtin_popcountll(dst->bits[i]);
    }
    dst->count = count;
}

void nx_damage_take_rows(nx_damage* dst, nx_damage* src, const int rows) {
    if (dst->rows != src->rows || dst->cols != src->cols) return;
    for (int row = 0, taken = 0; row < src->rows && taken < rows && src->count; row++) {
        uint64_t* from = src->bits + (size_t) row * src->words;
        uint64_t* to = dst->bits + (size_t) row * dst->words;
        int count = 0;
        for (int w = 0; w < src->words; w++) {
            count += __builtin_popcountll(from[w]);
            to[w] = from[w];
            from[w] = 0;
        }
        if (!count) {
            if (taken) break;
            continue;
        }
        src->count -= count;
        dst->count += count;
        taken++;
    }
}

void nx_damage_take_blocks(nx_damage* dst, nx_damage* src, const int blocks) {
    if (dst->rows != src->rows || dst->cols != src->cols) return;
    for (int row = 0; row < src->rows && dst->count < blocks && src->count; row++) {
        uint64_t* from = src->bits + (size_t) row * src->words;
        uint64_t* to = dst->bits + (size_t) row * dst->words;
        int count = 0;
        for (int w = 0; w < src->words; w++) {
            count += __builtin_popcountll(from[w]);
            to[w] = from[w];
            from[w] = 0;
        }
        src->count -= count;
        dst->count += count;
    }
}

void nx_damage_remove(nx_damage* d, const int x, const int y, const int w, const int h) {
    if (!d->count || w <= 0 || h <= 0) return;
    int c0 = x / NX_BLOCK, c1 = (x + w + NX_BLOCK - 1) / NX_BLOCK, r1 = (y + h + NX_BLOCK - 1) / NX_BLOCK;
    if (c1 > d->cols) c1 = d->cols;
    if (c0 >= c1) return;
    for (int r = y / NX_BLOCK; r < r1 && r < d->rows; r++) {
        uint64_t* words = d->bits + (size_t) r * d->words;
        for (int i = c0 / 64; i <= (c1 - 1) / 64; i++) {
            const uint64_t mask = column_mask(i, c0, c1);
            d->count -= __builtin_popcountll(words[i] & mask);
            words[i] &= ~mask;
        }
    }
}

int nx_damage_move(nx_damage* dst, nx_damage* src, const int x, const int y, const int w, const int h) {
    if (!src->count || w <= 0 || h <= 0 || dst->rows != src->rows || dst->cols != src->cols) return 0;
    int c0 = x / NX_BLOCK, c1 = (x + w + NX_BLOCK - 1) / NX_BLOCK, r1 = (y + h + NX_BLOCK - 1) / NX_BLOCK, moved = 0;
    if (c1 > src->cols) c1 = src->cols;
    if (c0 >= c1) return 0;
    for (int r = y / NX_BLOCK; r < r1 && r < src->rows; r++) {
        uint64_t* from = src->bits + (size_t) r * src->words;
        uint64_t* to = dst->bits + (size_t) r * dst->words;
        for (int i = c0 / 64; i <= (c1 - 1) / 64; i++) {
            const uint64_t bits = from[i] & column_mask(i, c0, c1);
            moved += __builtin_popcountll(bits);
            dst->count += __builtin_popcountll(bits & ~to[i]);
            to[i] |= bits;
            from[i] &= ~bits;
        }
    }
    src->count -= moved;
    return moved;
}

bool nx_damage_bounds(const nx_damage* d, uint16_t* x, uint16_t* y, uint16_t* w, uint16_t* h) {
    int c0 = d->cols, c1 = -1, r0 = d->rows, r1 = -1;
    for (int r = 0; d->count && r < d->rows; r++) {
        const uint64_t* row = d->bits + (size_t) r * d->words;
        for (int i = 0; i < d->words; i++) {
            if (!row[i]) continue;
            const int low = i * 64 + __builtin_ctzll(row[i]), high = i * 64 + 63 - __builtin_clzll(row[i]);
            if (low < c0) c0 = low;
            if (high > c1) c1 = high;
            if (r < r0) r0 = r;
            r1 = r;
        }
    }
    if (c1 < 0) return false;
    const int right = (c1 + 1) * NX_BLOCK < d->width ? (c1 + 1) * NX_BLOCK : d->width;
    const int bottom = (r1 + 1) * NX_BLOCK < d->height ? (r1 + 1) * NX_BLOCK : d->height;
    *x = (uint16_t) (c0 * NX_BLOCK);
    *y = (uint16_t) (r0 * NX_BLOCK);
    *w = (uint16_t) (right - c0 * NX_BLOCK);
    *h = (uint16_t) (bottom - r0 * NX_BLOCK);
    return true;
}

bool nx_damage_any(const nx_damage* d, const int x, const int y, const int w, const int h) {
    if (!d->count || w <= 0 || h <= 0) return false;
    int c0 = x / NX_BLOCK, c1 = (x + w + NX_BLOCK - 1) / NX_BLOCK, r1 = (y + h + NX_BLOCK - 1) / NX_BLOCK;
    if (c1 > d->cols) c1 = d->cols;
    if (c0 >= c1) return false;
    for (int r = y / NX_BLOCK; r < r1 && r < d->rows; r++) {
        const uint64_t* words = d->bits + (size_t) r * d->words;
        for (int i = c0 / 64; i <= (c1 - 1) / 64; i++)
            if (words[i] & column_mask(i, c0, c1)) return true;
    }
    return false;
}

void nx_damage_split(const nx_damage* src, const nx_damage* mask, nx_damage* in, nx_damage* out) {
    const size_t n = (size_t) src->rows * src->words;
    in->count = out->count = 0;
    for (size_t i = 0; i < n; i++) {
        in->bits[i] = src->bits[i] & mask->bits[i];
        out->bits[i] = src->bits[i] & ~mask->bits[i];
        in->count += __builtin_popcountll(in->bits[i]);
        out->count += __builtin_popcountll(out->bits[i]);
    }
}

static bool row_span(const nx_damage* d, const int row, int* x0, int* x1) {
    const uint64_t* words = d->bits + (size_t) row * d->words;
    int first = -1, last = -1;
    for (int w = 0; w < d->words; w++) {
        if (!words[w]) continue;
        if (first < 0) first = w * 64 + __builtin_ctzll(words[w]);
        last = w * 64 + 63 - __builtin_clzll(words[w]);
    }
    if (first < 0) return false;
    *x0 = first * NX_BLOCK;
    *x1 = (last + 1) * NX_BLOCK;
    if (*x1 > d->width) *x1 = d->width;
    return true;
}

bool nx_damage_next_band(const nx_damage* d, int* row, int* end, int* x0, int* x1) {
    if (!d->count) return false;
    int r = *row;
    while (r < d->rows && !row_span(d, r, x0, x1)) r++;
    if (r >= d->rows) return false;

    int e = r + 1, nx0, nx1;
    while (e < d->rows && row_span(d, e, &nx0, &nx1) && nx0 == *x0 && nx1 == *x1) e++;
    *row = r;
    *end = e;
    return true;
}
