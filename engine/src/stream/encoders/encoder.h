#ifndef NX_ENCODER_H
#define NX_ENCODER_H

#include "damage.h"
#include "source.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define NX_ENCODE_KEY    0x1
#define NX_ENCODE_REFINE 0x2

typedef struct {
    int width, height;
    int fps;
    int bitrate;
    int temporal_layers;
} nx_encoder_config;

typedef struct {
    const uint8_t* data;
    size_t size;
    bool key;
    bool droppable;
} nx_packet;

typedef struct nx_encoder nx_encoder;

typedef struct nx_encoder_ops {
    const char* name;
    nx_encoder* (*init)(const nx_encoder_config*);
    void (*upload)(nx_encoder*, const uint8_t* bgra, int stride, const nx_damage* dirty);
    int  (*encode)(nx_encoder*, unsigned flags, nx_packet* out);
    void (*set_bitrate)(nx_encoder*, int bitrate);
    void (*close)(nx_encoder*);
} nx_encoder_ops;

struct nx_encoder {
    const nx_encoder_ops* ops;
    nx_codec codec;
    char codec_string[40];
    bool refines;
};

nx_encoder* nx_encoder_open(const nx_encoder_config* config, const char* preferred);

int nx_h264_level(int width, int height, int fps);

extern const nx_encoder_ops nx_encoder_openh264;

bool nx_openh264_decode(const uint8_t* au, size_t size, int width, int height, uint8_t* bgra);
#ifdef NX_HAVE_VAAPI
extern const nx_encoder_ops nx_encoder_vaapi;
#endif

#endif
