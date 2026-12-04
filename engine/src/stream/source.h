#ifndef NX_SOURCE_H
#define NX_SOURCE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define NX_MAX_MONITORS 4
#define NX_MAX_DIRTY_RECTS 64
#define NX_MIN_WIDTH 320
#define NX_MIN_HEIGHT 240
#define NX_MAX_WIDTH 3840
#define NX_MAX_HEIGHT 2160
#define NX_SOURCE_MAX_SIDE 8192
#define NX_CLIPBOARD_MAX (256 * 1024)

typedef struct nx_source nx_source;
typedef struct nx_stream nx_stream;

typedef struct { int x, y, w, h; } nx_rect;

typedef struct nx_params {
    const char* host;
    uint16_t port;
    const char* (*get)(void* user, const char* key);
    void* user;
} nx_params;

static inline const char* nx_param(const nx_params* params, const char* key) {
    return params->get ? params->get(params->user, key) : NULL;
}

static inline char* nx_param_dup(const nx_params* params, const char* key) {
    const char* value = nx_param(params, key);
    return value && *value ? strdup(value) : NULL;
}

typedef enum {
    NX_INPUT_KEY,
    NX_INPUT_POINTER,
    NX_INPUT_BUTTON,
} nx_input_type;

typedef struct {
    nx_input_type type;
    int monitor;
    int x, y;
    bool relative;
    int wheel_x, wheel_y;
    int button;
    bool pressed;
    uint32_t keysym;
    uint32_t scancode;
    uint32_t time;
} nx_input_event;

typedef enum {
    NX_CODEC_H264 = 0,
} nx_codec;

typedef struct {
    int count;
    struct { int width, height, scale; } monitors[NX_MAX_MONITORS];
} nx_monitor_layout;

typedef struct {
    int width, height;
    int hot_x, hot_y;
    const uint8_t* rgba;
} nx_cursor;

typedef enum {
    NX_EVENT_ERROR,
    NX_EVENT_CLOSED,
} nx_event_type;

enum {
    NX_STATUS_UPSTREAM_ERROR = 0x0203,
    NX_STATUS_UPSTREAM_UNAVAILABLE = 0x0208,
    NX_STATUS_SESSION_CONFLICT = 0x0209,
    NX_STATUS_SESSION_TIMEOUT = 0x020A,
    NX_STATUS_SESSION_CLOSED = 0x020B,
    NX_STATUS_CLIENT_FORBIDDEN = 0x0303,
};

typedef struct {
    nx_event_type type;
    const char* message;
    int code;
} nx_event;

typedef struct nx_source_ops {
    const char* name;
    int  (*open)(nx_source*, const nx_params*);
    void (*close)(nx_source*);
    void (*input)(nx_source*, const nx_input_event*);
    void (*resize)(nx_source*, const nx_monitor_layout*);
    void (*clipboard)(nx_source*, const char* text, size_t length);
    void (*watch)(nx_source*, bool watched);
    void (*request_keyframe)(nx_source*);
    void (*unwatched)(nx_source*);
} nx_source_ops;

struct nx_source {
    const nx_source_ops* ops;
    nx_stream* stream;
    void* data;
    int max_monitors;
    bool passthrough;
};

void nx_emit_frame(nx_source*, int monitor, const uint8_t* bgra, size_t stride,
                   int width, int height, const nx_rect* dirty, int dirty_count);
void nx_emit_copy(nx_source*, int monitor, int src_x, int src_y, int w, int h, int x, int y);
void nx_emit_encoded(nx_source*, int width, int height, int bitrate, const uint8_t* au, size_t size, bool key);
void nx_emit_audio_opus(nx_source*, const uint8_t* packet, size_t size);
void nx_emit_monitors(nx_source*, int count);
void nx_emit_cursor(nx_source*, const nx_cursor*);
void nx_emit_audio_pcm(nx_source*, const int16_t* samples, size_t frames, int rate, int channels);
void nx_emit_event(nx_source*, const nx_event*);
int nx_source_lag_ms(nx_source*);
void nx_emit_clipboard(nx_source*, const char* text, size_t length);

enum {
    NX_DRIVE_OPEN, NX_DRIVE_READ, NX_DRIVE_WRITE, NX_DRIVE_CLOSE, NX_DRIVE_STAT,
    NX_DRIVE_READDIR, NX_DRIVE_UNLINK, NX_DRIVE_RENAME, NX_DRIVE_TRUNCATE,
};

enum {
    NX_DRIVE_OK, NX_DRIVE_ENOENT, NX_DRIVE_EACCES, NX_DRIVE_EEXIST, NX_DRIVE_EISDIR, NX_DRIVE_ENOTDIR,
    NX_DRIVE_ENOSPC, NX_DRIVE_EINVAL, NX_DRIVE_ENOSYS, NX_DRIVE_EIO,
};

#define NX_DRIVE_CHUNK (256 * 1024)
#define NX_DRIVE_ATTR_DIRECTORY 0x10

typedef struct {
    char* name;
    uint64_t size;
    uint32_t attributes;
    uint64_t ctime, mtime, atime;
} nx_drive_entry;

typedef struct {
    int op;
    const char* path;
    uint32_t handle;
    uint64_t offset;
    uint32_t length;
    uint32_t flags;
    const char* disposition;
    bool directory;
    const uint8_t* data;
    size_t data_length;
} nx_drive_request;

typedef struct {
    uint32_t handle;
    nx_drive_entry entry;
    uint8_t* data;
    size_t data_length;
    uint32_t written;
    nx_drive_entry* entries;
    int entry_count;
} nx_drive_reply;

int nx_drive_call(nx_source*, const nx_drive_request*, nx_drive_reply*);
void nx_drive_reply_free(nx_drive_reply*);

extern const nx_source_ops nx_source_demo;
extern const nx_source_ops nx_source_vnc;
extern const nx_source_ops nx_source_rdp;
extern const nx_source_ops nx_source_moonlight;
extern const nx_source_ops nx_source_rustdesk;

#endif
