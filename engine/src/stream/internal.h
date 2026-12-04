#ifndef NX_STREAM_INTERNAL_H
#define NX_STREAM_INTERNAL_H

#include "encoder.h"
#include "stream.h"
#include "wire.h"

#include <pthread.h>
#include <time.h>

#define NX_INFLIGHT_SOFT 5
#define NX_INFLIGHT_HARD 12

#define NX_MIN_BITRATE 150000
#define NX_CLIENT_FRAME_MAX (1u << 20)
#define NX_BULK_QUEUE_BYTES (1u << 20)

typedef struct nx_buf {
    int refs;
    size_t size;
    uint8_t data[];
} nx_buf;

nx_buf* nx_buf_alloc(size_t size);
nx_buf* nx_buf_ref(nx_buf* buf);
void nx_buf_unref(nx_buf* buf);

static inline uint64_t nx_now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t) ts.tv_sec * 1000000u + (uint64_t) ts.tv_nsec / 1000u;
}

nx_buf* nx_msg_video(int monitor, unsigned flags, nx_codec codec, uint32_t frame_id, uint64_t capture_us,
                     const uint8_t* au, size_t size);
nx_buf* nx_msg_video_region(int monitor, unsigned flags, nx_codec codec, uint32_t frame_id, uint64_t capture_us,
                            int x, int y, int w, int h, const uint8_t* au, size_t size);
nx_buf* nx_msg_cursor_pos(int monitor, int x, int y, bool visible);
nx_buf* nx_msg_video_config(int monitor, nx_codec codec, const char* codec_string, int width, int height, const char* encoder);
nx_buf* nx_msg_cursor(const nx_cursor* cursor);
nx_buf* nx_msg_viewer_state(bool can_write, bool active, int viewers);
nx_buf* nx_msg_clock_reply(double client_time, double engine_time);
nx_buf* nx_msg_event(int kind, int code, const char* message);
nx_buf* nx_msg_browser_event(const char* json);
nx_buf* nx_msg_clipboard(const char* text, size_t length);
nx_buf* nx_msg_clipboard_ack(void);
nx_buf* nx_msg_monitors(int count, int max);
nx_buf* nx_msg_drive_request(uint32_t id, const nx_drive_request* request);

nx_buf* nx_msg_audio(uint32_t seq, uint64_t time, const uint8_t* packet, size_t size);

typedef struct nx_audio nx_audio;
typedef void (*nx_audio_sink)(void* user, const uint8_t* packet, size_t size, uint32_t seq, uint64_t time);

nx_audio* nx_audio_create(void);
void nx_audio_destroy(nx_audio* audio);
void nx_audio_write(nx_audio* audio, const int16_t* samples, size_t frames, int rate, int channels,
                    nx_audio_sink sink, void* user);

typedef struct nx_recorder nx_recorder;

#define NX_RECORD_KEY_INTERVAL_US 10000000u
#define NX_RECORD_POINTER_INTERVAL_US 33000u

nx_recorder* nx_recorder_open(const char* path);
void nx_recorder_write(nx_recorder* recorder, const nx_buf* message);
void nx_recorder_close(nx_recorder* recorder);

typedef struct nx_viewer nx_viewer;
struct nx_drive_call;

typedef struct nx_drive {
    pthread_mutex_t lock;
    struct nx_drive_call* calls;
    uint32_t next_id;
} nx_drive;

void nx_drive_init(nx_drive* drive);
void nx_drive_destroy(nx_drive* drive);
int nx_drive_request_viewer(nx_drive* drive, nx_viewer* viewer, const nx_drive_request* request, nx_drive_reply* reply);
void nx_drive_response(nx_drive* drive, const nx_viewer* viewer, const void* table);
void nx_drive_viewer_gone(nx_drive* drive, const nx_viewer* viewer);

typedef struct nx_qnode {
    nx_buf* buf;
    struct nx_qnode* next;
} nx_qnode;

typedef struct {
    nx_qnode* head;
    nx_qnode* tail;
} nx_queue;

struct nx_viewer {
    nx_stream* stream;
    nx_viewer_info info;
    int monitor;
    int fd;
    pthread_t writer;

    pthread_mutex_t lock;
    pthread_cond_t cond;
    nx_queue control;
    nx_queue video;
    nx_queue bulk;
    size_t bulk_bytes;
    pthread_cond_t bulk_cond;
    bool closing;

    bool hello;
    bool audio;
    bool patch;
    bool hidden;
    bool need_key;
    uint64_t key_asked_us;

    uint32_t sent, acked;
    struct { uint32_t frame_id, ordinal; uint64_t sent_us; } ring[256];
    struct { uint64_t sent_us, bytes; } order[256];
    uint64_t sent_bytes, acked_bytes;
    bool held;
    uint64_t arrived_us;
    uint64_t rate_from_us;
    double rtt_ms, min_rtt_ms;
    uint64_t min_rtt_since_us;

    int bitrate, max_bitrate;
    double rate_bytes, rate_seconds;
    uint64_t rate_us;
    uint64_t probe_us, probe_bytes;
    bool probe_sampled;
    bool rate_doubted;

    uint64_t key_us;
    bool input_since_report;
    uint16_t pointer_seq;
    bool pointer_seen;

    uint64_t progress_us;

    bool drive;
    int drive_calls;
};

void nx_queue_push(nx_queue* q, nx_buf* buf);
nx_buf* nx_queue_pop(nx_queue* q);
void nx_queue_clear(nx_queue* q);

nx_viewer* nx_viewer_start(nx_stream* stream, int fd, const nx_viewer_info* info);
void nx_viewer_send(nx_viewer* viewer, nx_buf* buf, bool ordered_with_video);
void nx_viewer_shutdown(nx_viewer* viewer);

bool nx_viewer_offer(nx_viewer* viewer, nx_buf* frame, uint32_t frame_id, bool key, bool droppable, uint64_t now);
bool nx_viewer_offer_patch(nx_viewer* viewer, nx_buf* frame, uint32_t frame_id, uint64_t now);
bool nx_viewer_takes_patches(nx_viewer* viewer);
bool nx_viewer_synced(nx_viewer* viewer);
bool nx_viewer_acks_stopped(nx_viewer* viewer, uint64_t now);
bool nx_viewer_ready(nx_viewer* viewer);
bool nx_viewer_needs_key(nx_viewer* viewer);
void nx_viewer_forget_inflight(nx_viewer* viewer);
bool nx_viewer_watching(nx_viewer* viewer);
bool nx_viewer_send_bulk(nx_viewer* viewer, nx_buf* buf, bool wait);
void nx_viewer_audio(nx_viewer* viewer, nx_buf* message);
int  nx_viewer_bitrate(nx_viewer* viewer, uint64_t now);
void nx_viewer_set_max_bitrate(nx_viewer* viewer, int max_bitrate);

void nx_stream_viewer_hello(nx_stream* stream, nx_viewer* viewer, int width, int height, int scale);
void nx_stream_viewer_input(nx_stream* stream, nx_viewer* viewer, const nx_input_event* input);
void nx_stream_viewer_resize(nx_stream* stream, nx_viewer* viewer, int monitor, int width, int height, int scale);
void nx_stream_viewer_select(nx_stream* stream, nx_viewer* viewer, int monitor);
void nx_stream_viewer_visible(nx_stream* stream, nx_viewer* viewer, bool visible);
void nx_stream_viewer_command(nx_stream* stream, nx_viewer* viewer, const char* command);
void nx_stream_viewer_clipboard(nx_stream* stream, nx_viewer* viewer, const char* text, size_t length);
void nx_stream_viewer_drive_response(nx_stream* stream, nx_viewer* viewer, const void* table);
void nx_stream_viewer_gone(nx_stream* stream, nx_viewer* viewer);
void nx_stream_request_key(nx_stream* stream, nx_viewer* viewer);
void nx_stream_wake(nx_stream* stream);

#endif
