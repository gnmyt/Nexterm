#include "convert.h"

#include <libyuv.h>

typedef struct { int x, y, w, h; } band_t;

static bool next_band(const nx_damage* dirty, int* row, band_t* band) {
    int end, x0, x1;
    if (!nx_damage_next_band(dirty, row, &end, &x0, &x1)) return false;

    const int width = dirty->width & ~1, height = dirty->height & ~1;
    band->x = x0;
    band->y = *row * NX_BLOCK;
    band->w = (x1 > width ? width : x1) - x0;
    band->h = (end * NX_BLOCK > height ? height : end * NX_BLOCK) - band->y;
    *row = end;
    return true;
}

void nx_convert_i420(const uint8_t* bgra, const int stride, const nx_damage* dirty,
                     uint8_t* y, const int y_stride, uint8_t* u, const int u_stride, uint8_t* v, const int v_stride) {
    band_t b;
    for (int row = 0; next_band(dirty, &row, &b);) {
        if (b.w <= 0 || b.h <= 0) continue;
        ARGBToI420(bgra + (size_t) b.y * stride + (size_t) b.x * 4, stride,
                   y + (size_t) b.y * y_stride + b.x, y_stride,
                   u + (size_t) (b.y / 2) * u_stride + b.x / 2, u_stride,
                   v + (size_t) (b.y / 2) * v_stride + b.x / 2, v_stride,
                   b.w, b.h);
    }
}

void nx_convert_nv12(const uint8_t* bgra, const int stride, const nx_damage* dirty,
                     uint8_t* y, const int y_stride, uint8_t* uv, const int uv_stride) {
    band_t b;
    for (int row = 0; next_band(dirty, &row, &b);) {
        if (b.w <= 0 || b.h <= 0) continue;
        ARGBToNV12(bgra + (size_t) b.y * stride + (size_t) b.x * 4, stride,
                   y + (size_t) b.y * y_stride + b.x, y_stride,
                   uv + (size_t) (b.y / 2) * uv_stride + b.x, uv_stride,
                   b.w, b.h);
    }
}
