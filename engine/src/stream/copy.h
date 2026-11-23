#ifndef NX_COPY_H
#define NX_COPY_H

#include "damage.h"

#include <stddef.h>
#include <stdint.h>

#define NX_COPY_HINTS 6
#define NX_COPY_FOUND 4

typedef struct {
    int sum_x, sum_y;
    int frame_x, frame_y;
    long frame_pixels;
    int16_t recent[NX_COPY_HINTS][2];
    int recent_count;

    int16_t found[NX_COPY_FOUND][2];
    int found_count;
    unsigned failures, skip;
    uint32_t* table;
    uint32_t generation;
} nx_copy;

void nx_copy_free(nx_copy* c);

void nx_copy_hint(nx_copy* c, int dx, int dy, long pixels);
void nx_copy_frame(nx_copy* c);

int nx_copy_find(nx_copy* c, const uint8_t* bgra, size_t stride, const uint32_t* shadow, int width, int height,
                 const nx_damage* damage, const nx_damage* lossy, nx_damage* moved, nx_damage* scratch, int* dx, int* dy);

void nx_copy_grow(const uint8_t* bgra, size_t stride, const uint32_t* shadow, int width, int height, const nx_damage* lossy,
                  int dx, int dy, uint16_t* x, uint16_t* y, uint16_t* w, uint16_t* h);

#endif
