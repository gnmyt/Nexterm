#ifndef NX_DAMAGE_H
#define NX_DAMAGE_H

#include <stdbool.h>
#include <stdint.h>

#define NX_BLOCK 16

typedef struct {
    int width, height;
    int cols, rows, words;
    uint64_t* bits;
    int count;
} nx_damage;

int  nx_damage_init(nx_damage* d, int width, int height);
void nx_damage_free(nx_damage* d);
void nx_damage_clear(nx_damage* d);
void nx_damage_fill(nx_damage* d);
void nx_damage_add(nx_damage* d, int x, int y, int w, int h);
void nx_damage_union(nx_damage* dst, const nx_damage* src);
void nx_damage_take_rows(nx_damage* dst, nx_damage* src, int rows);
void nx_damage_take_blocks(nx_damage* dst, nx_damage* src, int blocks);
void nx_damage_remove(nx_damage* d, int x, int y, int w, int h);
int nx_damage_move(nx_damage* dst, nx_damage* src, int x, int y, int w, int h);
bool nx_damage_bounds(const nx_damage* d, uint16_t* x, uint16_t* y, uint16_t* w, uint16_t* h);
bool nx_damage_any(const nx_damage* d, int x, int y, int w, int h);
void nx_damage_split(const nx_damage* src, const nx_damage* mask, nx_damage* in, nx_damage* out);

static inline bool nx_damage_empty(const nx_damage* d) { return d->count == 0; }

bool nx_damage_next_band(const nx_damage* d, int* row, int* end, int* x0, int* x1);

#endif
