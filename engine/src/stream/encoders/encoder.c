#include "encoder.h"
#include "log.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const nx_encoder_ops* const g_encoders[] = {
#ifdef NX_HAVE_VAAPI
    &nx_encoder_vaapi,
#endif
    &nx_encoder_openh264,
};
static const int g_encoder_count = (sizeof(g_encoders) / sizeof(*g_encoders));

static nx_encoder* try_open(const nx_encoder_ops* ops, const nx_encoder_config* config) {
    nx_encoder* enc = ops->init(config);
    if (!enc) return NULL;
    enc->ops = ops;
    LOG_DEBUG("Encoder %s opened: %dx%d, %d fps, %d kbit/s, %d temporal layer(s), %s", ops->name,
             config->width, config->height, config->fps, config->bitrate / 1000,
             config->temporal_layers, enc->codec_string);
    return enc;
}

nx_encoder* nx_encoder_open(const nx_encoder_config* config, const char* preferred) {
    if (!preferred || !*preferred) preferred = getenv("NEXTERM_ENCODER");
    if (preferred && *preferred && strcmp(preferred, "auto") != 0) {
        for (int i = 0; i < g_encoder_count; i++) {
            if (strcmp(g_encoders[i]->name, preferred) != 0) continue;
            nx_encoder* enc = try_open(g_encoders[i], config);
            if (enc) return enc;
        }
        LOG_WARN("Encoder '%s' is not available, choosing automatically", preferred);
    }

    for (int i = 0; i < g_encoder_count; i++) {
        nx_encoder* enc = try_open(g_encoders[i], config);
        if (enc) return enc;
    }

    LOG_ERROR("No video encoder available for %dx%d", config->width, config->height);
    return NULL;
}

int nx_h264_level(const int width, const int height, const int fps) {
    static const struct { int level, mbps, fs; } levels[] = {
        { 31, 108000, 3600 }, { 32, 216000, 5120 }, { 40, 245760, 8192 }, { 42, 522240, 8704 },
        { 50, 589824, 22080 }, { 51, 983040, 36864 }, { 52, 2073600, 36864 },
    };
    const int mbs = ((width + 15) / 16) * ((height + 15) / 16);
    for (size_t i = 0; i < sizeof(levels) / sizeof(*levels); i++)
        if (mbs <= levels[i].fs && mbs * fps <= levels[i].mbps) return levels[i].level;
    return 52;
}
