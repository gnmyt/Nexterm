#ifndef NX_PATCH_H
#define NX_PATCH_H

#include "damage.h"

#include <stddef.h>
#include <stdint.h>

#define NX_PATCH_MAX_RECTS 512
#define NX_PATCH_RECT_HEADER 16
#define NX_PATCH_MAX_COPIES 64

typedef struct {
    uint16_t x, y, w, h;
} nx_patch_rect;

int nx_patch_rects(const nx_damage* damage, nx_patch_rect* out, int max);

bool nx_patch_enclose(const nx_patch_rect* rects, int count, nx_patch_rect* around);

size_t nx_patch_bound(size_t pixels);

typedef struct nx_patch_codec nx_patch_codec;
nx_patch_codec* nx_patch_codec_new(void);
void nx_patch_codec_free(nx_patch_codec* codec);
void nx_patch_codec_reset(nx_patch_codec* codec);
void nx_patch_codec_save(nx_patch_codec* codec);
void nx_patch_codec_restore(nx_patch_codec* codec);

uint8_t* nx_patch_put_number(uint8_t* out, uint32_t value);
const uint8_t* nx_patch_get_number(const uint8_t* at, const uint8_t* end, uint32_t* value);

#define NX_PATCH_COPY_MAX 11
size_t nx_patch_copy(uint8_t* out, uint32_t from_x, uint32_t from_y);

void nx_patch_pixels(uint32_t* to, const uint8_t* bgrx, size_t count);

size_t nx_patch_compress(nx_patch_codec* codec, const uint32_t* pixels, size_t history, int width, int height, uint8_t* out);

bool nx_patch_decompress(nx_patch_codec* codec, const uint8_t* data, size_t size, uint32_t* pixels, size_t history, int width, int height);

#endif
