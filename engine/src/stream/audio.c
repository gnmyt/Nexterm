#include "internal.h"
#include "log.h"

#include <opus/opus.h>

#include <stdio.h>
#include <stdlib.h>

#define RATE 48000
#define CHANNELS 2
#define FRAME_SAMPLES 960
#define BITRATE 128000
#define MAX_PACKET 1500
#define GAP_US 200000u

struct nx_audio {
    OpusEncoder* encoder;
    int16_t frame[FRAME_SAMPLES * CHANNELS];
    int fill;
    uint32_t seq;
    uint64_t time;
    uint64_t due_us;
    double position;
    int16_t previous[CHANNELS];
    bool have_previous;
};

nx_audio* nx_audio_create(void) {
    nx_audio* a = calloc(1, sizeof(*a));
    if (!a) return NULL;

    int error = 0;
    a->encoder = opus_encoder_create(RATE, CHANNELS, OPUS_APPLICATION_AUDIO, &error);
    if (!a->encoder || error != OPUS_OK) {
        LOG_WARN("Opus encoder could not be created: %s", opus_strerror(error));
        free(a);
        return NULL;
    }
    opus_encoder_ctl(a->encoder, OPUS_SET_BITRATE(BITRATE));
    opus_encoder_ctl(a->encoder, OPUS_SET_COMPLEXITY(5));
    return a;
}

void nx_audio_destroy(nx_audio* a) {
    if (!a) return;
    opus_encoder_destroy(a->encoder);
    free(a);
}

static void push_sample(nx_audio* a, const int16_t left, const int16_t right, const nx_audio_sink sink, void* user) {
    a->frame[a->fill * 2] = left;
    a->frame[a->fill * 2 + 1] = right;
    if (++a->fill < FRAME_SAMPLES) return;
    a->fill = 0;

    uint8_t packet[MAX_PACKET];
    const opus_int32 size = opus_encode(a->encoder, a->frame, FRAME_SAMPLES, packet, sizeof(packet));
    if (size > 0) sink(user, packet, (size_t) size, a->seq++, a->time);
    a->time += FRAME_SAMPLES;
}

void nx_audio_write(nx_audio* a, const int16_t* samples, const size_t frames, const int rate, const int channels,
                    const nx_audio_sink sink, void* user) {
    if (rate < 8000 || rate > 192000 || channels < 1 || channels > 2 || !frames) return;

    const uint64_t now = nx_now_us();
    if (a->due_us && now > a->due_us + GAP_US) {
        a->time += (now - a->due_us) * RATE / 1000000u;
        a->fill = 0;
        a->have_previous = false;
        a->position = 0;
        opus_encoder_ctl(a->encoder, OPUS_RESET_STATE);
    }
    a->due_us = (a->due_us > now ? a->due_us : now) + (uint64_t) frames * 1000000u / (uint64_t) rate;

    #define LEFT(i) samples[(i) * (size_t) channels]
    #define RIGHT(i) samples[(i) * (size_t) channels + (channels == 2 ? 1 : 0)]

    if (rate == RATE) {
        for (size_t i = 0; i < frames; i++) push_sample(a, LEFT(i), RIGHT(i), sink, user);
        return;
    }

    const double step = (double) rate / RATE;
    double position = a->position;
    for (;;) {
        long index = (long) position;
        if (position < 0) index = -1;
        if (index + 1 >= (long) frames) break;
        const double fraction = position - (double) index;
        const int16_t l0 = (int16_t) (index < 0 ? (a->have_previous ? a->previous[0] : LEFT(0)) : LEFT(index));
        const int16_t r0 = (int16_t) (index < 0 ? (a->have_previous ? a->previous[1] : RIGHT(0)) : RIGHT(index));
        const int16_t l1 = LEFT(index + 1), r1 = RIGHT(index + 1);
        push_sample(a, (int16_t) (l0 + (l1 - l0) * fraction), (int16_t) (r0 + (r1 - r0) * fraction), sink, user);
        position += step;
    }
    a->position = position - (double) frames;
    a->previous[0] = LEFT(frames - 1);
    a->previous[1] = RIGHT(frames - 1);
    a->have_previous = true;

    #undef LEFT
    #undef RIGHT
}
