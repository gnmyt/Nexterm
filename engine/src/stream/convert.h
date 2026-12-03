#ifndef NX_CONVERT_H
#define NX_CONVERT_H

#include "damage.h"

#include <stdint.h>

void nx_convert_i420(const uint8_t* bgra, int stride, const nx_damage* dirty,
                     uint8_t* y, int y_stride, uint8_t* u, int u_stride, uint8_t* v, int v_stride);

void nx_convert_nv12(const uint8_t* bgra, int stride, const nx_damage* dirty,
                     uint8_t* y, int y_stride, uint8_t* uv, int uv_stride);

#endif
