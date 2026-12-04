#include "platform.h"

#include "internal.h"
#include "nexterm_io.h"
#include "log.h"

#include "stream_reader.h"
#include "stream_verifier.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#undef ns
#define ns(x) FLATBUFFERS_WRAP_NAMESPACE(Nexterm_Stream, x)

#define SEND_BUFFER_BYTES (128 * 1024)

#define RTT_WINDOW_US 10000000u
#define RESYNC_INTERVAL_US 1000000u
#define ACKS_STOPPED_US 5000000u

#define RATE_HALF_LIFE_US 1500000.0
#define RATE_AHEAD_US 250000u
#define RATE_LARGE_BYTES 8192u
#define RATE_OUTAGE_US 1000000u
#define RATE_OUTAGE_SHARE 4
#define RATE_ROUND_TRIP_MAX_MS 1000.0
#define RATE_WINDOW_MIN_BYTES 32768u
#define RATE_PROBE_US 250000u
#define RATE_PROBE_GAIN 1.06

void nx_queue_push(nx_queue* q, nx_buf* buf) {
    nx_qnode* node = malloc(sizeof(*node));
    if (!node) {
        nx_buf_unref(buf);
        return;
    }
    node->buf = buf;
    node->next = NULL;
    if (q->tail) q->tail->next = node;
    else q->head = node;
    q->tail = node;
}

nx_buf* nx_queue_pop(nx_queue* q) {
    nx_qnode* node = q->head;
    if (!node) return NULL;
    q->head = node->next;
    if (!q->head) q->tail = NULL;
    nx_buf* buf = node->buf;
    free(node);
    return buf;
}

void nx_queue_clear(nx_queue* q) {
    nx_buf* buf;
    while ((buf = nx_queue_pop(q)) != NULL) nx_buf_unref(buf);
}

void nx_viewer_send(nx_viewer* v, nx_buf* buf, const bool ordered_with_video) {
    if (!buf) return;
    pthread_mutex_lock(&v->lock);
    if (!v->closing) {
        nx_queue_push(ordered_with_video ? &v->video : &v->control, nx_buf_ref(buf));
        pthread_cond_signal(&v->cond);
    }
    pthread_mutex_unlock(&v->lock);
}

bool nx_viewer_send_bulk(nx_viewer* v, nx_buf* buf, const bool wait) {
    if (!buf) return false;
    pthread_mutex_lock(&v->lock);
    while (wait && !v->closing && v->bulk_bytes > NX_BULK_QUEUE_BYTES) pthread_cond_wait(&v->bulk_cond, &v->lock);
    const bool alive = !v->closing;
    if (alive) {
        nx_queue_push(&v->bulk, nx_buf_ref(buf));
        v->bulk_bytes += buf->size;
        pthread_cond_signal(&v->cond);
    }
    pthread_mutex_unlock(&v->lock);
    return alive;
}

void nx_viewer_audio(nx_viewer* v, nx_buf* message) {
    pthread_mutex_lock(&v->lock);
    if (v->hello && v->audio && !v->closing) {
        nx_queue_push(&v->control, nx_buf_ref(message));
        pthread_cond_signal(&v->cond);
    }
    pthread_mutex_unlock(&v->lock);
}

void nx_viewer_shutdown(nx_viewer* v) {
    nx_sock_shutdown(v->fd);
}

static double rate_locked(const nx_viewer* v) {
    return v->rate_seconds > 0 ? v->rate_bytes / v->rate_seconds : 0;
}

static int bitrate_locked(const nx_viewer* v) {
    double bitrate = rate_locked(v) * 8;
    if (bitrate <= 0) bitrate = v->bitrate;
    if (bitrate > v->max_bitrate) bitrate = v->max_bitrate;
    return bitrate < NX_MIN_BITRATE ? NX_MIN_BITRATE : (int) bitrate;
}

static void rate_sample(nx_viewer* v, const uint64_t bytes, const uint64_t took_us, const uint64_t now) {
    const double keep = v->rate_us ? exp2(-(double) (now - v->rate_us) / RATE_HALF_LIFE_US) : 0;
    v->rate_bytes = v->rate_bytes * keep + (double) bytes;
    v->rate_seconds = v->rate_seconds * keep + (double) took_us / 1e6;
    v->rate_us = now;
    v->probe_sampled = true;
}

static bool watching_locked(const nx_viewer* v) {
    return v->hello && !v->hidden && !v->closing;
}

bool nx_viewer_watching(nx_viewer* v) {
    pthread_mutex_lock(&v->lock);
    const bool watching = watching_locked(v);
    pthread_mutex_unlock(&v->lock);
    return watching;
}

#define PATH_FRAME_MS (1000.0 / 60.0)
#define PATH_FRAMES_MAX 18

static uint32_t path_frames_locked(const nx_viewer* v) {
    const double frames = v->min_rtt_ms / PATH_FRAME_MS;
    return frames <= 0 ? 0 : frames > PATH_FRAMES_MAX ? PATH_FRAMES_MAX : (uint32_t) frames;
}

static uint32_t soft_limit_locked(const nx_viewer* v) { return NX_INFLIGHT_SOFT + path_frames_locked(v); }
static uint32_t hard_limit_locked(const nx_viewer* v) { return NX_INFLIGHT_HARD + path_frames_locked(v); }

static bool window_open_locked(const nx_viewer* v) {
    const uint64_t flying = v->sent_bytes - v->acked_bytes;
    const double round_trip = v->min_rtt_ms < RATE_ROUND_TRIP_MAX_MS ? v->min_rtt_ms : RATE_ROUND_TRIP_MAX_MS;
    double window = bitrate_locked(v) / 8.0 * (round_trip / 1e3 + RATE_AHEAD_US / 1e6);
    if (window < RATE_WINDOW_MIN_BYTES) window = RATE_WINDOW_MIN_BYTES;
    return (double) flying <= window;
}

static void forget_inflight_locked(nx_viewer* v) {
    v->acked = v->sent;
    v->acked_bytes = v->sent_bytes;
    v->rate_from_us = 0;
}

static uint32_t inflight_locked(const nx_viewer* v) {
    return v->sent - v->acked;
}

bool nx_viewer_acks_stopped(nx_viewer* v, const uint64_t now) {
    pthread_mutex_lock(&v->lock);
    const uint32_t forgotten = v->sent - v->acked;
    const bool stopped = watching_locked(v) && forgotten
        && now - v->progress_us > ACKS_STOPPED_US && now - v->key_asked_us > ACKS_STOPPED_US;
    if (stopped) {
        forget_inflight_locked(v);
        v->need_key = true;
        v->key_asked_us = now;
        v->progress_us = now;
    }
    pthread_mutex_unlock(&v->lock);
    if (stopped) LOG_DEBUG("Viewer %s acknowledged nothing for %u s: %u frames forgotten, starting over with a key frame",
                          v->info.id, ACKS_STOPPED_US / 1000000u, forgotten);
    return stopped;
}

void nx_viewer_forget_inflight(nx_viewer* v) {
    pthread_mutex_lock(&v->lock);
    forget_inflight_locked(v);
    v->need_key = true;
    pthread_mutex_unlock(&v->lock);
}

bool nx_viewer_needs_key(nx_viewer* v) {
    pthread_mutex_lock(&v->lock);
    const bool needs = watching_locked(v) && v->need_key && v->sent == v->acked;
    pthread_mutex_unlock(&v->lock);
    return needs;
}

bool nx_viewer_ready(nx_viewer* v) {
    pthread_mutex_lock(&v->lock);
    const bool watching = watching_locked(v);
    const bool ready = watching && inflight_locked(v) <= soft_limit_locked(v) && window_open_locked(v);
    if (watching && !ready) v->held = true;
    pthread_mutex_unlock(&v->lock);
    return ready;
}

int nx_viewer_bitrate(nx_viewer* v, const uint64_t now) {
    pthread_mutex_lock(&v->lock);
    if (now - v->probe_us >= RATE_PROBE_US) {
        const double used = (double) (v->sent_bytes - v->probe_bytes), allowed = rate_locked(v) * (double) (now - v->probe_us) / 1e6;
        if (v->probe_us && !v->probe_sampled && allowed > 0 && used * 2 >= allowed) v->rate_seconds /= RATE_PROBE_GAIN;
        v->probe_us = now;
        v->probe_bytes = v->sent_bytes;
        v->probe_sampled = false;
    }
    const int bitrate = bitrate_locked(v);
    pthread_mutex_unlock(&v->lock);
    return bitrate;
}

void nx_viewer_set_max_bitrate(nx_viewer* v, const int max_bitrate) {
    pthread_mutex_lock(&v->lock);
    if (v->max_bitrate != max_bitrate) {
        v->max_bitrate = max_bitrate;
        if (!v->bitrate || v->bitrate > max_bitrate) v->bitrate = v->bitrate ? max_bitrate : max_bitrate * 6 / 10;
    }
    pthread_mutex_unlock(&v->lock);
}

static bool offer(nx_viewer* v, nx_buf* frame, const uint32_t frame_id, const bool key, const bool droppable, const uint64_t now) {
    pthread_mutex_lock(&v->lock);
    bool take = watching_locked(v);

    const uint32_t inflight = inflight_locked(v);
    if (take && v->need_key && !key) take = false;
    if (take && !key && droppable && inflight > soft_limit_locked(v)) take = false;
    if (take && !key && inflight > hard_limit_locked(v)) {
        v->need_key = true;
        take = false;
    }

    if (take) {
        if (key) v->need_key = false;
        v->progress_us = now;
        v->sent++;
        v->ring[frame_id & 255].frame_id = frame_id;
        v->ring[frame_id & 255].ordinal = v->sent;
        v->ring[frame_id & 255].sent_us = now;
        v->sent_bytes += frame->size;
        v->order[v->sent & 255].sent_us = now;
        v->order[v->sent & 255].bytes = v->sent_bytes;
        nx_queue_push(&v->video, nx_buf_ref(frame));
        pthread_cond_signal(&v->cond);
    }
    pthread_mutex_unlock(&v->lock);
    return take;
}

bool nx_viewer_offer(nx_viewer* v, nx_buf* frame, const uint32_t frame_id, const bool key, const bool droppable, const uint64_t now) {
    return offer(v, frame, frame_id, key, droppable, now);
}

bool nx_viewer_offer_patch(nx_viewer* v, nx_buf* frame, const uint32_t frame_id, const uint64_t now) {
    return offer(v, frame, frame_id, false, false, now);
}

bool nx_viewer_takes_patches(nx_viewer* v) {
    pthread_mutex_lock(&v->lock);
    const bool takes = watching_locked(v) && v->patch && !v->need_key;
    pthread_mutex_unlock(&v->lock);
    return takes;
}

bool nx_viewer_synced(nx_viewer* v) {
    pthread_mutex_lock(&v->lock);
    const bool synced = v->sent == v->acked;
    pthread_mutex_unlock(&v->lock);
    return synced;
}

static void on_ack(nx_viewer* v, const uint32_t frame_id, const uint32_t client_delay_us) {
    const uint64_t now = nx_now_us();
    bool resync = false;

    pthread_mutex_lock(&v->lock);
    if (v->ring[frame_id & 255].frame_id == frame_id && v->ring[frame_id & 255].sent_us
            && v->ring[frame_id & 255].ordinal - v->acked <= v->sent - v->acked) {
        const uint32_t first = v->acked + 1, last = v->ring[frame_id & 255].ordinal;
        const uint64_t sent_us = v->ring[frame_id & 255].sent_us;
        v->acked = last;
        v->progress_us = now;

        const uint64_t held = client_delay_us < now - sent_us ? client_delay_us : now - sent_us, arrived = now - held;
        double rtt = (double) (arrived - sent_us) / 1000.0;
        v->rtt_ms = v->rtt_ms ? v->rtt_ms * 0.875 + rtt * 0.125 : rtt;
        if (!v->min_rtt_since_us || rtt < v->min_rtt_ms || now - v->min_rtt_since_us > RTT_WINDOW_US) {
            v->min_rtt_ms = rtt;
            v->min_rtt_since_us = now;
        }

        const uint64_t total = v->order[last & 255].bytes;
        if ((int32_t) (last - first) >= 0 && total > v->acked_bytes) {
            const uint64_t bytes = total - v->acked_bytes;
            uint64_t from = 0;
            if (v->held && v->rate_from_us) {
                from = v->rate_from_us;
            } else if (bytes >= RATE_LARGE_BYTES) {
                from = v->order[first & 255].sent_us + (uint64_t) (v->min_rtt_ms * 1000.0);
                if (from < v->arrived_us) from = v->arrived_us;
            }
            if (from && arrived > from + 1000) {
                const uint64_t took = arrived - from;
                const double known = rate_locked(v);
                const bool doubtful = known > 0 && took > RATE_OUTAGE_US && (double) bytes * 1e6 / (double) took < known / RATE_OUTAGE_SHARE;
                if (!doubtful || v->rate_doubted) rate_sample(v, bytes, took, now);
                v->rate_doubted = doubtful && !v->rate_doubted;
            }
            v->rate_from_us = v->held ? arrived : 0;
            v->arrived_us = arrived;
            v->held = false;
            v->acked_bytes = total;
        }
    }

    if (v->need_key && v->sent - v->acked <= 1 && now - v->key_asked_us > RESYNC_INTERVAL_US) {
        v->key_asked_us = now;
        resync = true;
    }
    pthread_mutex_unlock(&v->lock);

    if (resync) nx_stream_request_key(v->stream, v);
    else nx_stream_wake(v->stream);
}

static void on_pointer(nx_viewer* v, const uint8_t* p);

static void on_pointers(nx_viewer* v, const uint8_t* payload, const size_t size) {
    for (size_t i = size / NX_WIRE_POINTER_SIZE; i-- > 0;) {
        const uint8_t* p = payload + i * NX_WIRE_POINTER_SIZE;
        const uint16_t seq = nx_get16(p);
        pthread_mutex_lock(&v->lock);
        const bool fresh = !v->pointer_seen || (int16_t) (seq - v->pointer_seq) > 0;
        if (fresh) {
            v->pointer_seen = true;
            v->pointer_seq = seq;
        }
        pthread_mutex_unlock(&v->lock);
        if (fresh) on_pointer(v, p);
    }
}

static void on_pointer(nx_viewer* v, const uint8_t* p) {
    const bool relative = (p[11] & NX_POINTER_RELATIVE) != 0;
    nx_input_event event = {
        .type = NX_INPUT_POINTER,
        .relative = relative,
        .x = relative ? (int16_t) nx_get16(p + 2) : nx_get16(p + 2),
        .y = relative ? (int16_t) nx_get16(p + 4) : nx_get16(p + 4),
        .wheel_x = (int16_t) nx_get16(p + 6),
        .wheel_y = (int16_t) nx_get16(p + 8),
        .monitor = p[10],
        .time = nx_get32(p + 12),
    };
    nx_stream_viewer_input(v->stream, v, &event);
}

static void on_control(nx_viewer* v, const uint8_t* data, size_t size) {
    void* aligned = NULL;
    if (!(aligned = nx_aligned_alloc(16, size ? size : 1))) return;
    memcpy(aligned, data, size);

    if (ns(ClientMessage_verify_as_root(aligned, size)) != 0) {
        LOG_WARN("Viewer %s sent a malformed control message", v->info.id);
        nx_aligned_free(aligned);
        return;
    }

    ns(ClientMessage_table_t) msg = ns(ClientMessage_as_root(aligned));
    flatbuffers_generic_t payload = ns(ClientMessage_payload(msg));

    switch (ns(ClientMessage_payload_type(msg))) {
        case ns(ClientPayload_Hello): {
            ns(Hello_table_t) hello = (ns(Hello_table_t)) payload;
            pthread_mutex_lock(&v->lock);
            const bool first = !v->hello;
            if (first) {
                v->audio = ns(Hello_audio(hello));
                v->drive = ns(Hello_drive(hello));
                v->patch = ns(Hello_patch(hello));
            }
            pthread_mutex_unlock(&v->lock);
            if (first) nx_stream_viewer_hello(v->stream, v, ns(Hello_width(hello)), ns(Hello_height(hello)), ns(Hello_scale(hello)));
            break;
        }
        case ns(ClientPayload_Key): {
            ns(Key_table_t) key = (ns(Key_table_t)) payload;
            nx_input_event event = {
                .type = NX_INPUT_KEY,
                .keysym = ns(Key_keysym(key)),
                .scancode = ns(Key_scancode(key)),
                .pressed = ns(Key_pressed(key)),
                .time = ns(Key_time(key)),
            };
            nx_stream_viewer_input(v->stream, v, &event);
            break;
        }
        case ns(ClientPayload_Button): {
            ns(Button_table_t) button = (ns(Button_table_t)) payload;
            nx_input_event event = {
                .type = NX_INPUT_BUTTON,
                .monitor = ns(Button_monitor(button)),
                .button = ns(Button_button(button)),
                .pressed = ns(Button_pressed(button)),
                .x = ns(Button_x(button)),
                .y = ns(Button_y(button)),
                .time = ns(Button_time(button)),
            };
            if (event.button <= 2) nx_stream_viewer_input(v->stream, v, &event);
            break;
        }
        case ns(ClientPayload_Resize): {
            ns(Resize_table_t) resize = (ns(Resize_table_t)) payload;
            nx_stream_viewer_resize(v->stream, v, ns(Resize_monitor(resize)), ns(Resize_width(resize)),
                                    ns(Resize_height(resize)), ns(Resize_scale(resize)));
            break;
        }
        case ns(ClientPayload_ClockSync): {
            nx_buf* reply = nx_msg_clock_reply(ns(ClockSync_client_time((ns(ClockSync_table_t)) payload)),
                                               (double) nx_now_us() / 1000.0);
            nx_viewer_send(v, reply, false);
            nx_buf_unref(reply);
            break;
        }
        case ns(ClientPayload_KeyframeRequest): {
            const uint64_t now = nx_now_us();
            pthread_mutex_lock(&v->lock);
            const bool allowed = now - v->key_asked_us > RESYNC_INTERVAL_US;
            if (allowed) v->key_asked_us = now;
            pthread_mutex_unlock(&v->lock);
            if (allowed) {
                nx_viewer_forget_inflight(v);
                nx_stream_request_key(v->stream, v);
            }
            break;
        }
        case ns(ClientPayload_SelectMonitor):
            nx_stream_viewer_select(v->stream, v, ns(SelectMonitor_monitor((ns(SelectMonitor_table_t)) payload)));
            break;
        case ns(ClientPayload_Visibility):
            nx_stream_viewer_visible(v->stream, v, ns(Visibility_visible((ns(Visibility_table_t)) payload)));
            break;
        case ns(ClientPayload_Clipboard): {
            flatbuffers_uint8_vec_t data = ns(Clipboard_data((ns(Clipboard_table_t)) payload));
            nx_stream_viewer_clipboard(v->stream, v, (const char*) data, data ? flatbuffers_uint8_vec_len(data) : 0);
            break;
        }
        case ns(ClientPayload_DriveResponse):
            nx_stream_viewer_drive_response(v->stream, v, payload);
            break;
        case ns(ClientPayload_BrowserCommand): {
            const char* command = ns(BrowserCommand_command((ns(BrowserCommand_table_t)) payload));
            if (command) nx_stream_viewer_command(v->stream, v, command);
            break;
        }
        default:
            break;
    }
    nx_aligned_free(aligned);
}

static void dispatch(nx_viewer* v, const uint8_t type, const uint8_t* payload, const size_t size) {
    switch (type) {
        case NX_WIRE_ACK:
            if (size < NX_WIRE_ACK_SIZE) break;
            on_ack(v, nx_get32(payload), nx_get32(payload + 4));
            break;
        case NX_WIRE_POINTER:
            on_pointers(v, payload, size);
            break;
        case NX_WIRE_KEY: {
            if (size < NX_WIRE_KEY_SIZE) break;
            nx_input_event event = {
                .type = NX_INPUT_KEY,
                .keysym = nx_get32(payload),
                .scancode = nx_get16(payload + 4),
                .pressed = payload[6] != 0,
                .time = nx_get32(payload + 8),
            };
            nx_stream_viewer_input(v->stream, v, &event);
            break;
        }
        case NX_WIRE_CONTROL:
            on_control(v, payload, size);
            break;
        default:
            break;
    }
}

static void* writer_main(void* arg) {
    nx_viewer* v = arg;
    for (;;) {
        pthread_mutex_lock(&v->lock);
        while (!v->closing && !v->control.head && !v->video.head && !v->bulk.head) pthread_cond_wait(&v->cond, &v->lock);
        if (v->closing) {
            pthread_mutex_unlock(&v->lock);
            break;
        }
        nx_buf* buf = nx_queue_pop(&v->control);
        if (!buf) buf = nx_queue_pop(&v->video);
        if (!buf) {
            buf = nx_queue_pop(&v->bulk);
            v->bulk_bytes -= buf->size;
            pthread_cond_broadcast(&v->bulk_cond);
        }
        pthread_mutex_unlock(&v->lock);

        const int failed = nexterm_write_exact(v->fd, buf->data, buf->size);
        nx_buf_unref(buf);
        if (failed) {
            nx_sock_shutdown(v->fd);
            break;
        }
    }
    return NULL;
}

static void* reader_main(void* arg) {
    nx_viewer* v = arg;
    uint8_t* body = malloc(NX_CLIENT_FRAME_MAX);
    uint8_t prefix[4];

    while (body && nexterm_read_exact(v->fd, prefix, sizeof(prefix)) == 0) {
        const uint32_t length = nx_get32(prefix);
        if (length < 1 || length > NX_CLIENT_FRAME_MAX) {
            LOG_WARN("Viewer %s sent a frame of %u bytes; closing", v->info.id, length);
            break;
        }
        if (nexterm_read_exact(v->fd, body, length) != 0) break;

        dispatch(v, body[0], body + 1, length - 1);
    }
    free(body);

    pthread_mutex_lock(&v->lock);
    v->closing = true;
    pthread_cond_signal(&v->cond);
    pthread_cond_broadcast(&v->bulk_cond);
    pthread_mutex_unlock(&v->lock);

    nx_stream_viewer_gone(v->stream, v);
    nx_sock_shutdown(v->fd);
    pthread_join(v->writer, NULL);

    nx_sock_close(v->fd);
    nx_queue_clear(&v->control);
    nx_queue_clear(&v->video);
    nx_queue_clear(&v->bulk);
    pthread_mutex_destroy(&v->lock);
    pthread_cond_destroy(&v->cond);
    pthread_cond_destroy(&v->bulk_cond);
    free(v);
    return NULL;
}

nx_viewer* nx_viewer_start(nx_stream* stream, const int fd, const nx_viewer_info* info) {
    nx_viewer* v = calloc(1, sizeof(*v));
    if (!v) return NULL;
    v->stream = stream;
    v->info = *info;
    v->fd = fd;
    v->need_key = true;
    pthread_mutex_init(&v->lock, NULL);
    pthread_cond_init(&v->cond, NULL);
    pthread_cond_init(&v->bulk_cond, NULL);

    const int one = 1, sndbuf = SEND_BUFFER_BYTES;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, (const void*)&one, sizeof(one));
    setsockopt(fd, SOL_SOCKET, SO_SNDBUF, (const void*)&sndbuf, sizeof(sndbuf));

    pthread_t reader;
    if (pthread_create(&v->writer, NULL, writer_main, v) != 0) goto fail;
    if (pthread_create(&reader, NULL, reader_main, v) != 0) {
        pthread_mutex_lock(&v->lock);
        v->closing = true;
        pthread_cond_signal(&v->cond);
        pthread_mutex_unlock(&v->lock);
        pthread_join(v->writer, NULL);
        goto fail;
    }
    pthread_detach(reader);
    return v;

fail:
    pthread_mutex_destroy(&v->lock);
    pthread_cond_destroy(&v->cond);
    pthread_cond_destroy(&v->bulk_cond);
    free(v);
    return NULL;
}
