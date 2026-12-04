#ifndef NX_STREAM_H
#define NX_STREAM_H

#include "source.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define NX_VIEWER_ID_LEN 64
#define NX_MAX_VIEWERS 32
#define NX_STICKY_SLOTS 2

typedef struct {
    char id[NX_VIEWER_ID_LEN];
    bool can_write;
    bool is_owner;
    int monitor;
} nx_viewer_info;

typedef struct {
    char id[NX_VIEWER_ID_LEN];
    bool typing;
    bool input;
    bool active;
} nx_viewer_activity;

typedef struct {
    const char* name;
    const char* encoder;
    void (*on_end)(void* user, const char* reason);
    void (*on_browser_command)(void* user, const char* command);
    void* user;
    const char* record_path;
} nx_stream_config;

typedef struct {
    uint64_t frames, keys, refined;
    uint64_t held_back;
    uint64_t bytes;
    uint64_t patches, patch_bytes, patch_runs, upgraded_pixels;
    uint64_t copies, copied_pixels;
    uint64_t patch_pixels;
    double copy_ms;
    double encode_ms;
    int bitrate;
    char encoder[32];
} nx_stream_stats;

nx_stream* nx_stream_create(const nx_stream_config* config);

int nx_stream_open(nx_stream* stream, const nx_source_ops* ops, const nx_params* params);
const char* nx_stream_error(const nx_stream* stream);

int nx_stream_attach(nx_stream* stream, int fd, const nx_viewer_info* info);

bool nx_stream_update_viewer(nx_stream* stream, const nx_viewer_info* info);

void nx_stream_browser_event(nx_stream* stream, const char* json, int sticky_slot);

int nx_stream_activity(nx_stream* stream, nx_viewer_activity* out, int max);

void nx_stream_get_stats(nx_stream* stream, nx_stream_stats* out);

typedef struct {
    uint8_t* bgra;
    int width, height;
    uint32_t idle_ms;
    bool cursor_visible;
    char* clipboard;
    const char* error;
} nx_capture;

bool nx_stream_capture(nx_stream* stream, int monitor, bool pixels, bool cursor, nx_capture* out);

void nx_stream_inject(nx_stream* stream, const nx_input_event* event);
void nx_stream_inject_clipboard(nx_stream* stream, const char* text, size_t length);
void nx_stream_inject_resize(nx_stream* stream, int monitor, int width, int height);

void nx_stream_notify_closed(nx_stream* stream, const char* reason);

void nx_stream_destroy(nx_stream* stream);

#endif
