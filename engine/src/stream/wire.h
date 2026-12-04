#ifndef NX_WIRE_H
#define NX_WIRE_H

#include <stdint.h>

#define NX_WIRE_PREFIX 5
#define NX_WIRE_MAX_FRAME (16u << 20)

#define NX_WIRE_VIDEO      0x01
#define NX_WIRE_CONTROL    0x02
#define NX_WIRE_CURSOR_POS 0x03
#define NX_WIRE_AUDIO      0x04

#define NX_WIRE_ACK        0x10
#define NX_WIRE_POINTER    0x11
#define NX_WIRE_KEY        0x13

#define NX_WIRE_VIDEO_HEADER 16
#define NX_VIDEO_KEY       0x01
#define NX_VIDEO_REFINE    0x02
#define NX_VIDEO_DROPPABLE 0x04

#define NX_CODEC_PATCH 0xff
#define NX_VIDEO_PATCH_FIRST 0x08

#define NX_VIDEO_REGION 0x20
#define NX_WIRE_REGION_SIZE 8

#define NX_WIRE_AUDIO_HEADER 12

#define NX_WIRE_CURSOR_POS_SIZE 8

#define NX_WIRE_ACK_SIZE 8

#define NX_WIRE_POINTER_SIZE 16
#define NX_POINTER_RELATIVE 0x01

#define NX_WIRE_KEY_SIZE 12

static inline void nx_put16(uint8_t* p, const uint16_t v) { p[0] = (uint8_t) v; p[1] = (uint8_t) (v >> 8); }
static inline void nx_put32(uint8_t* p, const uint32_t v) { nx_put16(p, (uint16_t) v); nx_put16(p + 2, (uint16_t) (v >> 16)); }
static inline void nx_put64(uint8_t* p, const uint64_t v) { nx_put32(p, (uint32_t) v); nx_put32(p + 4, (uint32_t) (v >> 32)); }
static inline uint16_t nx_get16(const uint8_t* p) { return (uint16_t) (p[0] | (p[1] << 8)); }
static inline uint32_t nx_get32(const uint8_t* p) { return (uint32_t) nx_get16(p) | ((uint32_t) nx_get16(p + 2) << 16); }

#endif
