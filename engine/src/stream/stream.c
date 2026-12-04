#include "platform.h"
#include "internal.h"
#include "copy.h"
#include "openh264_binary.h"
#include "patch.h"
#include "log.h"

#include <opus/opus.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define STREAM_FPS 60
#define REFINE_IDLE_US 150000u
#define REFINE_GAP_US 50000u
#define REFINE_PASSES 3
#define TYPING_WINDOW_US 1500000u
#define CURSOR_FORWARD_INTERVAL_US 16000u
#define CONGESTION_POLL_US 4000u

#define PASSTHROUGH_KEY_INTERVAL_US 500000u
#define PASSTHROUGH_UNWATCHED_US 60000000u

#define UNWATCHED_AFTER_US 3000000u
#define CAPTURE_WATCH_US 30000000u
#define CAPTURE_FRESH_US 1000000u
#define CAPTURE_KEY_US 5000000u
#define CAPTURE_KEY_RETRY_US 100000u

#define PATCH_IDLE_US 150000u
#define PATCH_CALM_US 500000u
#define PATCH_SYNC_US 120000u
#define PATCH_POLL_US 20000u
#define PATCH_RETRY_US 1000000u
#define PATCH_SMALL_BLOCKS 64
#define PATCH_PIECE_US 200000u
#define PATCH_BLOCK_BYTES 96
#define REGION_MATERIAL_SHARE 4
#define REGION_MATERIAL_PIXELS 16
#define REGION_MATERIAL_CHARGE 3
#define REGION_BURST_US 250000u
#define REGION_KEEP_SHARE 8
#define REGION_END_US 500000u
#define REGION_PATCH_SHARE 4
#define REGION_RATE_US 250000u
#define REGION_FULL_NUM 3
#define REGION_FULL_DEN 5
#define PATCH_HOLDOFF_US 2000000u
#define PATCH_HOLDOFF_STEPS 4
#define PATCH_SETTLED_US 10000000u
#define PATCH_OPTIONAL_SHARE 2
#define PATCH_UPGRADE_ROWS 4
#define PATCH_UPGRADE_WIDTH 320
#define PATCH_HARD_IDLE_US 1000000u

#define BITRATE_PER_PIXEL 5.8

typedef struct nx_mon {
    nx_stream* stream;
    int index;

    pthread_mutex_t fb_lock;
    pthread_cond_t wake;
    uint8_t* bgra;
    int width, height, stride;
    nx_damage damage;
    nx_damage refine_area;
    uint64_t first_damage_us, last_change_us, last_refine_us;
    uint64_t changed_us;
    uint64_t key_us;
    int refine_passes;
    bool key_requested;
    pthread_t encode_thread;
    bool encode_started;

    nx_buf* config_msg;

    nx_encoder* encoder;
    int enc_width, enc_height, enc_layers;
    int applied_bitrate;

    nx_damage stale;
    nx_damage lossy;
    nx_damage todo;
    nx_damage hard;
    nx_damage chunk;
    nx_damage part_exact, part_lossy;
    nx_copy copy;
    nx_damage moved;
    nx_damage rest;
    nx_patch_rect copy_rects[NX_PATCH_MAX_COPIES];
    nx_patch_rect copy_blocks[NX_PATCH_MAX_COPIES];
    int copy_count, copy_dx, copy_dy;
    uint8_t* copy_end;
    nx_damage later;
    double block_bytes;
    bool piece_recut;
    uint32_t* shadow;
    int shadow_w, shadow_h;
    bool patching;
    bool patch_first;
    bool patch_usable;
    bool patch_over;
    int patch_holdoff;
    uint64_t video_us;
    uint64_t sync_us;
    uint64_t patch_since_us, patch_retry_us, upgrade_us;
    nx_patch_rect patch_rects[NX_PATCH_MAX_RECTS];
    bool patch_history[NX_PATCH_MAX_RECTS];
    bool patch_sent[NX_PATCH_MAX_RECTS];
    uint32_t* patch_pixels;
    size_t patch_pixel_cap;
    uint8_t* patch_body;
    size_t patch_body_cap;
    uint8_t* patch_frame;
    nx_patch_codec* patch_codec;
    uint32_t patch_size[NX_PATCH_MAX_RECTS];

    nx_damage vdamage;
    bool region;
    nx_patch_rect region_rect;
    uint64_t region_active_us;
    double material_debt;
    uint64_t material_us;
    double region_rate;
    size_t region_window_bytes;
    uint64_t region_window_us;

    uint64_t key_asked_us, unwatched_us;
} nx_mon;

struct nx_stream {
    nx_stream_config config;
    char name[64];
    char encoder_name[32];
    char record_path[512];

    nx_source source;
    bool source_open;
    bool opening;
    bool ended;
    atomic_bool closing;
    char error[256];

    nx_mon mons[NX_MAX_MONITORS];
    uint32_t frame_id;

    pthread_mutex_t state_lock;
    pthread_cond_t viewers_changed;
    nx_viewer* viewers[NX_MAX_VIEWERS];
    int viewer_count;
    nx_viewer* active;
    bool activity_dirty;
    bool source_paused;
    uint64_t unwatched_since_us;
    uint64_t watch_until_us;
    bool refresh_wanted;
    nx_buf* still;
    size_t still_size;
    pthread_cond_t refreshed;
    int monitor_count;
    nx_monitor_layout layout;
    nx_buf* cursor_msg;
    nx_cursor cursor;
    int inject_x, inject_y;
    nx_buf* sticky[NX_STICKY_SLOTS];
    uint64_t cursor_forwarded_us;
    char* clipboard;

    nx_drive drive;
    pthread_cond_t drive_idle;

    nx_recorder* recorder;
    uint64_t pointer_recorded_us;

    pthread_mutex_t audio_lock;
    nx_audio* audio;
    bool audio_failed;
    uint32_t opus_seq;
    uint64_t opus_time;

    pthread_mutex_t stats_lock;
    nx_stream_stats stats, logged;
    uint64_t logged_us;
};

static void broadcast_locked(const nx_stream* s, nx_buf* msg, const bool ordered_with_video) {
    for (int i = 0; i < s->viewer_count; i++) {
        nx_viewer* v = s->viewers[i];
        if (v->hello) nx_viewer_send(v, msg, ordered_with_video);
    }
}

static void send_viewer_states_locked(const nx_stream* s) {
    for (int i = 0; i < s->viewer_count; i++) {
        nx_viewer* v = s->viewers[i];
        if (!v->hello) continue;
        nx_buf* msg = nx_msg_viewer_state(v->info.can_write, v == s->active, s->viewer_count);
        nx_viewer_send(v, msg, false);
        nx_buf_unref(msg);
    }
}

static int max_bitrate_for(const int width, const int height) {
    double bitrate = (double) width * height * BITRATE_PER_PIXEL;
    if (bitrate < 2000000) bitrate = 2000000;
    if (bitrate > 40000000) bitrate = 40000000;
    return (int) bitrate;
}

static int max_monitors(const nx_stream* s) {
    const int max = s->source.max_monitors;
    return max < 1 ? 1 : max > NX_MAX_MONITORS ? NX_MAX_MONITORS : max;
}

static void send_monitors_locked(nx_stream* s, nx_viewer* only) {
    nx_buf* msg = nx_msg_monitors(s->monitor_count < 1 ? 1 : s->monitor_count, max_monitors(s));
    if (only) nx_viewer_send(only, msg, false);
    else {
        broadcast_locked(s, msg, false);
        nx_recorder_write(s->recorder, msg);
    }
    nx_buf_unref(msg);
}

static void mon_wake(nx_mon* m) {
    pthread_mutex_lock(&m->fb_lock);
    pthread_cond_signal(&m->wake);
    pthread_mutex_unlock(&m->fb_lock);
}

static void mon_request_key(nx_mon* m) {
    nx_source* source = &m->stream->source;
    const uint64_t now = nx_now_us();
    pthread_mutex_lock(&m->fb_lock);
    const bool ask_source = source->passthrough && now - m->key_asked_us > PASSTHROUGH_KEY_INTERVAL_US;
    if (ask_source) m->key_asked_us = now;
    m->key_requested = true;
    pthread_cond_signal(&m->wake);
    pthread_mutex_unlock(&m->fb_lock);
    if (ask_source) source->ops->request_keyframe(source);
}

void nx_stream_wake(nx_stream* s) {
    for (int i = 0; i < NX_MAX_MONITORS; i++) mon_wake(&s->mons[i]);
}

void nx_stream_request_key(nx_stream* s, nx_viewer* v) {
    pthread_mutex_lock(&s->state_lock);
    const int monitor = v->monitor;
    pthread_mutex_unlock(&s->state_lock);
    mon_request_key(&s->mons[monitor]);
}

static void watch_locked(nx_stream* s, const uint64_t now) {
    if (!s->source_open || s->ended || !s->source.ops->watch || s->recorder) return;
    bool looking = now < s->watch_until_us;
    for (int i = 0; i < s->viewer_count && !looking; i++) {
        nx_viewer* v = s->viewers[i];
        pthread_mutex_lock(&v->lock);
        looking = !v->hidden;
        pthread_mutex_unlock(&v->lock);
    }
    if (looking) {
        s->unwatched_since_us = 0;
        if (!s->source_paused) return;
        s->source_paused = false;
        s->refresh_wanted = true;
        s->source.ops->watch(&s->source, true);
        LOG_DEBUG("[stream %s] somebody looks again; the source fetches the picture", s->name);
    } else if (!s->unwatched_since_us) {
        s->unwatched_since_us = now;
    } else if (!s->source_paused && now - s->unwatched_since_us >= UNWATCHED_AFTER_US) {
        s->source_paused = true;
        s->source.ops->watch(&s->source, false);
        LOG_DEBUG("[stream %s] nobody looks; the source stops fetching the picture", s->name);
    }
}

static void watch_for_engine(nx_stream* s, const bool fresh) {
    const uint64_t now = nx_now_us();
    pthread_mutex_lock(&s->state_lock);
    s->watch_until_us = now + CAPTURE_WATCH_US;
    watch_locked(s, now);
    if (fresh && s->refresh_wanted) {
        const uint64_t deadline = now + CAPTURE_FRESH_US;
        struct timespec ts = { .tv_sec = (time_t) (deadline / 1000000u), .tv_nsec = (long) (deadline % 1000000u) * 1000 };
        while (s->refresh_wanted && !s->ended && nx_cond_timedwait_monotonic(&s->refreshed, &s->state_lock, &ts) == 0) {}
        s->refresh_wanted = false;
    }
    pthread_mutex_unlock(&s->state_lock);
}

static void free_framebuffer(nx_mon* m) {
    free(m->bgra);
    m->bgra = NULL;
    nx_damage_free(&m->damage);
    nx_damage_free(&m->refine_area);
    nx_damage_free(&m->stale);
    nx_damage_free(&m->lossy);
    nx_damage_free(&m->todo);
    nx_damage_free(&m->hard);
    nx_damage_free(&m->chunk);
    nx_damage_free(&m->part_exact);
    nx_damage_free(&m->part_lossy);
    nx_damage_free(&m->later);
    nx_damage_free(&m->vdamage);
    nx_damage_free(&m->moved);
    nx_damage_free(&m->rest);
    m->region = false;
}

static int resize_framebuffer(nx_mon* m, const int width, const int height) {
    uint8_t* bgra = calloc((size_t) width * height, 4);
    nx_damage maps[13];
    int made = 0;
    while (bgra && made < 13 && nx_damage_init(&maps[made], width, height) == 0) made++;
    if (made < 13) {
        while (made > 0) nx_damage_free(&maps[--made]);
        free(bgra);
        return -1;
    }
    free_framebuffer(m);
    m->bgra = bgra;
    m->damage = maps[0];
    m->refine_area = maps[1];
    m->stale = maps[2];
    m->lossy = maps[3];
    m->todo = maps[4];
    m->chunk = maps[5];
    m->part_exact = maps[6];
    m->part_lossy = maps[7];
    m->hard = maps[8];
    m->vdamage = maps[9];
    m->moved = maps[10];
    m->rest = maps[11];
    m->later = maps[12];
    m->width = width;
    m->height = height;
    m->stride = width * 4;
    LOG_DEBUG("[stream %s] monitor %d is %dx%d", m->stream->name, m->index, width, height);
    return 0;
}

#define COMPARE_COLUMN (4 * NX_BLOCK)

static bool copy_rect(nx_mon* m, const uint8_t* src, const size_t src_stride, nx_rect r) {
    if (r.x < 0) { r.w += r.x; r.x = 0; }
    if (r.y < 0) { r.h += r.y; r.y = 0; }
    if (r.x + r.w > m->width) r.w = m->width - r.x;
    if (r.y + r.h > m->height) r.h = m->height - r.y;
    if (r.w <= 0 || r.h <= 0) return false;
    bool any = false;

    int first = r.x / COMPARE_COLUMN, last = (r.x + r.w - 1) / COMPARE_COLUMN;
    bool changed[NX_MAX_WIDTH / COMPARE_COLUMN + 2];
    if (last - first >= (int) (sizeof(changed) / sizeof(*changed))) last = first;
    const bool one = last == first;

    for (int band = r.y / NX_BLOCK; band * NX_BLOCK < r.y + r.h; band++) {
        const int y0 = band * NX_BLOCK < r.y ? r.y : band * NX_BLOCK;
        const int y1 = (band + 1) * NX_BLOCK > r.y + r.h ? r.y + r.h : (band + 1) * NX_BLOCK;
        memset(changed, 0, (size_t) (last - first + 1) * sizeof(*changed));
        for (int y = y0; y < y1; y++) {
            const uint8_t* from = src + (size_t) y * src_stride;
            uint8_t* to = m->bgra + (size_t) y * m->stride;
            for (int column = first; column <= last; column++) {
                const int x0 = one || column * COMPARE_COLUMN < r.x ? r.x : column * COMPARE_COLUMN;
                const int x1 = one || (column + 1) * COMPARE_COLUMN > r.x + r.w ? r.x + r.w : (column + 1) * COMPARE_COLUMN;
                const size_t offset = (size_t) x0 * 4, bytes = (size_t) (x1 - x0) * 4;
                if (memcmp(to + offset, from + offset, bytes) == 0) continue;
                memcpy(to + offset, from + offset, bytes);
                changed[column - first] = true;
            }
        }
        for (int column = first; column <= last; column++) {
            if (!changed[column - first]) continue;
            int run = column;
            while (run < last && changed[run + 1 - first]) run++;
            const int x0 = one || column * COMPARE_COLUMN < r.x ? r.x : column * COMPARE_COLUMN;
            const int x1 = one || (run + 1) * COMPARE_COLUMN > r.x + r.w ? r.x + r.w : (run + 1) * COMPARE_COLUMN;
            nx_damage_add(&m->damage, x0, y0, x1 - x0, y1 - y0);
            any = true;
            column = run;
        }
    }
    return any;
}

static void set_monitor_count(nx_stream* s, const int count) {
    for (int i = count; i < NX_MAX_MONITORS; i++) {
        nx_mon* m = &s->mons[i];
        pthread_mutex_lock(&m->fb_lock);
        if (m->bgra) {
            free_framebuffer(m);
            m->width = m->height = 0;
            pthread_cond_signal(&m->wake);
        }
        pthread_mutex_unlock(&m->fb_lock);
    }

    bool moved = false;
    pthread_mutex_lock(&s->state_lock);
    if (s->monitor_count != count) {
        s->monitor_count = count;
        for (int i = 0; i < s->viewer_count; i++) {
            nx_viewer* v = s->viewers[i];
            if (v->monitor < count || v->info.monitor >= 0) continue;
            v->monitor = 0;
            pthread_mutex_lock(&v->lock);
            v->need_key = true;
            pthread_mutex_unlock(&v->lock);
            if (v->hello) nx_viewer_send(v, s->mons[0].config_msg, true);
            moved = true;
        }
        send_monitors_locked(s, NULL);
    }
    pthread_mutex_unlock(&s->state_lock);
    if (moved) mon_request_key(&s->mons[0]);
}

void nx_emit_monitors(nx_source* src, int count) {
    if (count < 1) count = 1;
    if (count > NX_MAX_MONITORS) count = NX_MAX_MONITORS;
    set_monitor_count(src->stream, count);
}

void nx_emit_frame(nx_source* src, const int monitor, const uint8_t* bgra, const size_t stride,
                   const int width, const int height, const nx_rect* dirty, const int dirty_count) {
    nx_stream* s = src->stream;
    if (monitor < 0 || monitor >= NX_MAX_MONITORS || width <= 0 || height <= 0) return;
    if (width > NX_SOURCE_MAX_SIDE || height > NX_SOURCE_MAX_SIDE) return;
    nx_mon* m = &s->mons[monitor];

    pthread_mutex_lock(&m->fb_lock);
    if (width != m->width || height != m->height) {
        if (resize_framebuffer(m, width, height) != 0) {
            pthread_mutex_unlock(&m->fb_lock);
            return;
        }
        dirty = NULL;
        nx_damage_fill(&m->damage);
    }

    bool changed = false;
    if (!dirty) changed = copy_rect(m, bgra, stride, (nx_rect) { 0, 0, width, height });
    else for (int i = 0; i < dirty_count; i++) changed = copy_rect(m, bgra, stride, dirty[i]) || changed;
    if (changed) m->changed_us = nx_now_us();
    nx_copy_frame(&m->copy);

    if (!nx_damage_empty(&m->damage)) {
        if (!m->first_damage_us) m->first_damage_us = nx_now_us();
        pthread_cond_signal(&m->wake);
    }
    pthread_mutex_unlock(&m->fb_lock);

    pthread_mutex_lock(&s->state_lock);
    const bool grew = monitor >= s->monitor_count;
    if (s->refresh_wanted) {
        s->refresh_wanted = false;
        pthread_cond_broadcast(&s->refreshed);
    }
    pthread_mutex_unlock(&s->state_lock);
    if (grew) set_monitor_count(s, monitor + 1);
}

void nx_emit_copy(nx_source* src, const int monitor, const int src_x, const int src_y, const int w, const int h, const int x, const int y) {
    if (monitor < 0 || monitor >= NX_MAX_MONITORS || w <= 0 || h <= 0) return;
    nx_mon* m = &src->stream->mons[monitor];
    pthread_mutex_lock(&m->fb_lock);
    nx_copy_hint(&m->copy, x - src_x, y - src_y, (long) w * h);
    pthread_mutex_unlock(&m->fb_lock);
}

void nx_emit_cursor(nx_source* src, const nx_cursor* cursor) {
    nx_stream* s = src->stream;
    if (cursor->width < 0 || cursor->height < 0 || cursor->width > 512 || cursor->height > 512) return;

    nx_buf* msg = nx_msg_cursor(cursor);
    if (!msg) return;
    const size_t bytes = (size_t) cursor->width * cursor->height * 4;
    uint8_t* rgba = bytes && cursor->rgba ? malloc(bytes) : NULL;
    if (rgba) memcpy(rgba, cursor->rgba, bytes);

    pthread_mutex_lock(&s->state_lock);
    free((void*) s->cursor.rgba);
    s->cursor = *cursor;
    s->cursor.rgba = rgba;
    if (!rgba) s->cursor.width = s->cursor.height = 0;
    nx_buf_unref(s->cursor_msg);
    s->cursor_msg = msg;
    broadcast_locked(s, msg, false);
    nx_recorder_write(s->recorder, msg);
    pthread_mutex_unlock(&s->state_lock);
}

void nx_emit_clipboard(nx_source* src, const char* text, size_t length) {
    nx_stream* s = src->stream;
    if (length > NX_CLIPBOARD_MAX) length = NX_CLIPBOARD_MAX;
    nx_buf* msg = nx_msg_clipboard(text, length);
    if (!msg) return;

    pthread_mutex_lock(&s->state_lock);
    free(s->clipboard);
    s->clipboard = malloc(length + 1);
    if (s->clipboard) {
        memcpy(s->clipboard, text, length);
        s->clipboard[length] = '\0';
    }
    for (int i = 0; i < s->viewer_count; i++) {
        nx_viewer* v = s->viewers[i];
        if (v->hello && v->info.can_write) nx_viewer_send_bulk(v, msg, false);
    }
    pthread_mutex_unlock(&s->state_lock);
    nx_buf_unref(msg);
}

static void audio_packet(void* user, const uint8_t* packet, const size_t size, const uint32_t seq, const uint64_t time) {
    nx_stream* s = user;
    nx_buf* msg = nx_msg_audio(seq, time, packet, size);
    if (!msg) return;
    pthread_mutex_lock(&s->state_lock);
    for (int i = 0; i < s->viewer_count; i++) nx_viewer_audio(s->viewers[i], msg);
    pthread_mutex_unlock(&s->state_lock);
    nx_recorder_write(s->recorder, msg);
    nx_buf_unref(msg);
}

void nx_emit_audio_pcm(nx_source* src, const int16_t* samples, const size_t frames, const int rate, const int channels) {
    nx_stream* s = src->stream;
    pthread_mutex_lock(&s->audio_lock);
    if (!s->audio && !s->audio_failed) {
        s->audio = nx_audio_create();
        s->audio_failed = !s->audio;
    }
    if (s->audio) nx_audio_write(s->audio, samples, frames, rate, channels, audio_packet, s);
    pthread_mutex_unlock(&s->audio_lock);
}

void nx_emit_audio_opus(nx_source* src, const uint8_t* packet, const size_t size) {
    nx_stream* s = src->stream;
    audio_packet(s, packet, size, s->opus_seq++, s->opus_time);
    s->opus_time += (uint64_t) opus_packet_get_nb_samples(packet, (opus_int32) size, 48000);
}

int nx_drive_call(nx_source* src, const nx_drive_request* request, nx_drive_reply* reply) {
    nx_stream* s = src->stream;
    nx_viewer* viewer = NULL;

    pthread_mutex_lock(&s->state_lock);
    for (int i = 0; i < s->viewer_count && !viewer; i++) {
        nx_viewer* v = s->viewers[i];
        if (v->hello && v->drive && v->info.is_owner && v->info.can_write && v->info.monitor < 0) viewer = v;
    }
    if (viewer) viewer->drive_calls++;
    pthread_mutex_unlock(&s->state_lock);

    const int status = nx_drive_request_viewer(&s->drive, viewer, request, reply);

    if (viewer) {
        pthread_mutex_lock(&s->state_lock);
        viewer->drive_calls--;
        pthread_cond_broadcast(&s->drive_idle);
        pthread_mutex_unlock(&s->state_lock);
    }
    return status;
}

void nx_stream_viewer_drive_response(nx_stream* s, nx_viewer* v, const void* table) {
    nx_drive_response(&s->drive, v, table);
}

int nx_source_lag_ms(nx_source* src) {
    nx_stream* s = src->stream;
    double lag = -1;
    pthread_mutex_lock(&s->state_lock);
    for (int i = 0; i < s->viewer_count; i++) {
        nx_viewer* v = s->viewers[i];
        pthread_mutex_lock(&v->lock);
        if (v->rtt_ms > 0 && (lag < 0 || v == s->active)) lag = v->rtt_ms;
        pthread_mutex_unlock(&v->lock);
    }
    pthread_mutex_unlock(&s->state_lock);
    return lag < 0 ? -1 : (int) (lag + 0.5);
}

void nx_emit_event(nx_source* src, const nx_event* event) {
    nx_stream* s = src->stream;
    const char* message = event->message ? event->message : "";

    pthread_mutex_lock(&s->state_lock);
    if (s->opening || s->ended) {
        if (s->opening && !s->error[0]) snprintf(s->error, sizeof(s->error), "%s", message);
        pthread_mutex_unlock(&s->state_lock);
        return;
    }
    s->ended = true;
    nx_buf* msg = nx_msg_event(event->type == NX_EVENT_ERROR ? 0 : 1, event->code, message);
    broadcast_locked(s, msg, true);
    nx_buf_unref(msg);
    pthread_mutex_unlock(&s->state_lock);

    LOG_DEBUG("[stream %s] source ended: %s", s->name, message);
    if (s->config.on_end) s->config.on_end(s->config.user, message);
}

static void wait_until(nx_mon* m, const uint64_t deadline_us) {
    struct timespec ts;
    ts.tv_sec = (time_t) (deadline_us / 1000000u);
    ts.tv_nsec = (long) (deadline_us % 1000000u) * 1000;
    nx_cond_timedwait_monotonic(&m->wake, &m->fb_lock, &ts);
}

static bool any_viewer_ready(nx_mon* m, const uint64_t now, int* viewers, int* bitrate, bool* patchable, bool* synced) {
    nx_stream* s = m->stream;
    bool ready = false;
    int best = 0;
    pthread_mutex_lock(&s->state_lock);
    *viewers = 0;
    *patchable = !s->recorder;
    *synced = true;
    for (int i = 0; i < s->viewer_count; i++) {
        nx_viewer* v = s->viewers[i];
        if (v->monitor != m->index || !nx_viewer_watching(v)) continue;
        (*viewers)++;
        if (!nx_viewer_takes_patches(v)) *patchable = false;
        if (!nx_viewer_synced(v)) *synced = false;
        nx_viewer_set_max_bitrate(v, max_bitrate_for(m->width, m->height));
        if (nx_viewer_acks_stopped(v, now)) m->key_requested = true;
        if (nx_viewer_ready(v)) ready = true;

        const int rate = nx_viewer_bitrate(v, now);
        if (v == s->active) best = -rate;
        else if (best >= 0 && rate > best) best = rate;
    }
    pthread_mutex_unlock(&s->state_lock);
    if (!*viewers) *patchable = false;
    *bitrate = best < 0 ? -best : best;
    return ready;
}

static void send_to_watchers_locked(const nx_mon* m, nx_buf* msg) {
    nx_stream* s = m->stream;
    for (int i = 0; i < s->viewer_count; i++) {
        nx_viewer* v = s->viewers[i];
        if (v->monitor == m->index && v->hello) nx_viewer_send(v, msg, true);
    }
}

static bool encoder_fits(const nx_mon* m, const int viewers) {
    return m->encoder && m->enc_width == m->width && m->enc_height == m->height && m->enc_layers == (viewers > 1 ? 2 : 1);
}

static bool ensure_encoder(nx_mon* m, const int viewers, const int bitrate) {
    nx_stream* s = m->stream;
    const int layers = viewers > 1 ? 2 : 1;
    if (encoder_fits(m, viewers)) return false;

    if (m->encoder) m->encoder->ops->close(m->encoder);
    nx_encoder_config config = {
        .width = m->width,
        .height = m->height,
        .fps = STREAM_FPS,
        .bitrate = bitrate > 0 ? bitrate : max_bitrate_for(m->width, m->height) * 6 / 10,
        .temporal_layers = layers,
    };
    if (bitrate <= 0 && m->applied_bitrate > 0) config.bitrate = m->applied_bitrate;
    m->encoder = nx_encoder_open(&config, s->encoder_name);
    m->enc_width = m->width;
    m->enc_height = m->height;
    m->enc_layers = layers;
    m->applied_bitrate = config.bitrate;
    if (!m->encoder) return true;

    nx_damage all;
    if (nx_damage_init(&all, m->width, m->height) == 0) {
        nx_damage_fill(&all);
        m->encoder->ops->upload(m->encoder, m->bgra, m->stride, &all);
        nx_damage_free(&all);
    }

    nx_buf* msg = nx_msg_video_config(m->index, m->encoder->codec, m->encoder->codec_string, m->width & ~1, m->height & ~1,
                                      m->encoder->ops->name);
    pthread_mutex_lock(&s->state_lock);
    nx_buf_unref(m->config_msg);
    m->config_msg = msg;
    send_to_watchers_locked(m, msg);
    pthread_mutex_unlock(&s->state_lock);
    nx_recorder_write(s->recorder, msg);
    return true;
}

static void log_stats(nx_stream* s, const uint64_t now) {
    if (now - s->logged_us < 5000000u) return;
    const double seconds = (double) (now - s->logged_us) / 1e6;
    const nx_stream_stats t = s->stats, *l = &s->logged;
    const uint64_t frames = t.frames - l->frames;
    if (frames || t.held_back != l->held_back)
        LOG_DEBUG("[stream %s] %.1f fps, %.0f kbit/s (target %d), encode %.1f ms, %lu held back, %lu refine, %lu patches, "
                  "%lu with copies (%.1f Mpixel moved, %.1f Mpixel as pixels, %.1f ms looking)",
                  s->name, frames / seconds, (t.bytes - l->bytes) * 8 / seconds / 1000, t.bitrate / 1000,
                  frames ? (t.encode_ms - l->encode_ms) / frames : 0,
                  (unsigned long) (t.held_back - l->held_back), (unsigned long) (t.refined - l->refined),
                  (unsigned long) (t.patches - l->patches), (unsigned long) (t.copies - l->copies),
                  (double) (t.copied_pixels - l->copied_pixels) / 1e6, (double) (t.patch_pixels - l->patch_pixels) / 1e6, t.copy_ms - l->copy_ms);
    s->logged = t;
    s->logged_us = now;
}

void nx_emit_encoded(nx_source* src, const int width, const int height, const int bitrate, const uint8_t* au, const size_t size,
                     const bool key) {
    nx_stream* s = src->stream;
    nx_mon* m = &s->mons[0];
    const uint64_t now = nx_now_us();
    nx_buf* config = NULL;

    if (!m->config_msg || m->width != width || m->height != height) {
        if (!key) return mon_request_key(m);
        char codec[16];
        snprintf(codec, sizeof(codec), "avc1.6400%02x", nx_h264_level(width, height, STREAM_FPS));
        pthread_mutex_lock(&m->fb_lock);
        m->width = width;
        m->height = height;
        pthread_mutex_unlock(&m->fb_lock);
        config = nx_msg_video_config(0, NX_CODEC_H264, codec, width, height, src->ops->name);
        LOG_DEBUG("[stream %s] %dx%d, %s passed through", s->name, width, height, codec);
    }
    m->changed_us = now;
    bool ask = s->recorder && now - m->key_us > NX_RECORD_KEY_INTERVAL_US;
    if (key) m->key_us = now;

    const uint32_t id = __atomic_add_fetch(&s->frame_id, 1, __ATOMIC_RELAXED);
    nx_buf* frame = nx_msg_video(0, key ? NX_VIDEO_KEY : 0, NX_CODEC_H264, id, now, au, size);

    pthread_mutex_lock(&s->state_lock);
    if (config) {
        nx_buf_unref(m->config_msg);
        m->config_msg = config;
        send_to_watchers_locked(m, config);
    }
    const bool attached = s->viewer_count > 0 || now < s->watch_until_us;
    if (key && frame && s->refresh_wanted) {
        nx_buf_unref(s->still);
        s->still = nx_buf_ref(frame);
        s->still_size = size;
        s->refresh_wanted = false;
        pthread_cond_broadcast(&s->refreshed);
    }
    for (int i = 0; frame && i < s->viewer_count; i++) {
        nx_viewer* v = s->viewers[i];
        ask = nx_viewer_acks_stopped(v, now) || nx_viewer_needs_key(v) || ask;
        nx_viewer_offer(v, frame, id, key, false, now);
    }
    pthread_mutex_unlock(&s->state_lock);
    nx_recorder_write(s->recorder, config);
    nx_recorder_write(s->recorder, frame);
    nx_buf_unref(frame);
    if (ask && !key) mon_request_key(m);

    pthread_mutex_lock(&s->stats_lock);
    s->stats.frames++;
    s->stats.bytes += size;
    s->stats.bitrate = bitrate;
    s->stats.keys += key;
    snprintf(s->stats.encoder, sizeof(s->stats.encoder), "%s", src->ops->name);
    log_stats(s, now);
    pthread_mutex_unlock(&s->stats_lock);

    if (attached || !m->unwatched_us) m->unwatched_us = now;
    if (now - m->unwatched_us > PASSTHROUGH_UNWATCHED_US) {
        m->unwatched_us = now;
        src->ops->unwatched(src);
    }
}

void nx_stream_get_stats(nx_stream* s, nx_stream_stats* out) {
    pthread_mutex_lock(&s->stats_lock);
    *out = s->stats;
    pthread_mutex_unlock(&s->stats_lock);
}

static double patch_rate(const nx_mon* m, const int bitrate) {
    return (bitrate > 0 ? bitrate : m->applied_bitrate) / 8.0;
}

static bool patch_shadow(nx_mon* m) {
    if (!m->patch_codec && !(m->patch_codec = nx_patch_codec_new())) return false;
    if (m->shadow && m->shadow_w == m->width && m->shadow_h == m->height) return true;
    uint32_t* grown = realloc(m->shadow, (size_t) m->width * (size_t) m->height * sizeof(uint32_t));
    if (!grown) return false;
    m->shadow = grown;
    m->shadow_w = m->width;
    m->shadow_h = m->height;
    return true;
}

static const nx_damage* copy_plan(nx_mon* m) {
    nx_stream* s = m->stream;
    const uint64_t started = nx_now_us();
    nx_damage_clear(&m->moved);
    const int blocks = nx_copy_find(&m->copy, m->bgra, (size_t) m->stride, m->shadow, m->width, m->height, &m->damage, &m->lossy,
                                    &m->moved, &m->rest, &m->copy_dx, &m->copy_dy);
    int count = blocks ? nx_patch_rects(&m->moved, m->copy_rects, NX_PATCH_MAX_COPIES) : 0;
    if (count < 0) count = 0;
    m->copy_count = count;
    pthread_mutex_lock(&s->stats_lock);
    s->stats.copy_ms += (double) (nx_now_us() - started) / 1000.0;
    pthread_mutex_unlock(&s->stats_lock);
    if (!count) return &m->damage;
    nx_damage_clear(&m->rest);
    nx_damage_union(&m->rest, &m->damage);
    for (int i = 0; i < count; i++) {
        nx_patch_rect* r = &m->copy_rects[i];
        m->copy_blocks[i] = *r;
        nx_damage_remove(&m->rest, r->x, r->y, r->w, r->h);
        nx_copy_grow(m->bgra, (size_t) m->stride, m->shadow, m->width, m->height, &m->lossy, m->copy_dx, m->copy_dy, &r->x, &r->y, &r->w, &r->h);
    }
    return &m->rest;
}

static size_t copy_apply(nx_mon* m) {
    size_t pixels = 0;
    for (int i = 0; i < m->copy_count; i++) {
        const nx_patch_rect r = m->copy_rects[i];
        for (int y = 0; y < r.h; y++)
            memcpy(m->shadow + (size_t) (r.y + y) * m->shadow_w + r.x, m->bgra + (size_t) (r.y + y) * m->stride + (size_t) r.x * 4, (size_t) r.w * 4);
        const nx_patch_rect b = m->copy_blocks[i];
        nx_damage_remove(&m->lossy, b.x, b.y, b.w, b.h);
        nx_damage_remove(&m->todo, b.x, b.y, b.w, b.h);
        nx_damage_remove(&m->hard, b.x, b.y, b.w, b.h);
        pixels += (size_t) r.w * r.h;
    }
    return pixels;
}

static int patch_plan(nx_mon* m, const bool all_known) {
    const nx_damage* exact = all_known ? &m->damage : &m->part_exact;
    nx_patch_rect around;
    int count = 0, max = NX_PATCH_MAX_RECTS / 2;
    m->copy_count = 0;
    if (!all_known) nx_damage_split(copy_plan(m), &m->lossy, &m->part_lossy, &m->part_exact);

    if (!nx_damage_empty(exact)) {
        count = nx_patch_rects(exact, m->patch_rects, max);
        if (count < 0) return -1;
        if (nx_patch_enclose(m->patch_rects, count, &around)
                && (all_known || !nx_damage_any(&m->lossy, around.x, around.y, around.w, around.h))) {
            m->patch_rects[0] = around;
            count = 1;
        }
        for (int i = 0; i < count; i++) m->patch_history[i] = true;
    }
    if (!all_known && !nx_damage_empty(&m->part_lossy)) {
        int more = nx_patch_rects(&m->part_lossy, m->patch_rects + count, max - count);
        if (more < 0) return -1;
        if (!count && nx_patch_enclose(m->patch_rects, more, &around)) {
            m->patch_rects[0] = around;
            more = 1;
        }
        for (int i = count; i < count + more; i++) m->patch_history[i] = false;
        count += more;
    }
    return count;
}

static bool patch_gather(nx_mon* m, const int from, const int to, size_t* used) {
    size_t need = *used, at = *used;
    for (int i = from; i < to; i++) need += (size_t) m->patch_rects[i].w * m->patch_rects[i].h * (m->patch_history[i] ? 2 : 1);
    if (need > m->patch_pixel_cap) {
        uint32_t* grown = realloc(m->patch_pixels, need * sizeof(uint32_t));
        if (!grown) return false;
        m->patch_pixels = grown;
        m->patch_pixel_cap = need;
    }
    for (int i = from; i < to; i++) {
        const nx_patch_rect r = m->patch_rects[i];
        if (m->patch_history[i]) at += (size_t) r.w * r.h;
        for (int y = 0; y < r.h; y++, at += r.w)
            nx_patch_pixels(m->patch_pixels + at, m->bgra + (size_t) (r.y + y) * m->stride + (size_t) r.x * 4, r.w);
    }
    *used = need;
    return true;
}

static void patch_recall(const nx_mon* m, const int count) {
    size_t at = 0;
    for (int i = 0; i < count; i++) {
        const nx_patch_rect r = m->patch_rects[i];
        const size_t pixels = (size_t) r.w * r.h;
        for (int y = 0; m->patch_history[i] && y < r.h; y++)
            nx_patch_pixels(m->patch_pixels + at + (size_t) y * r.w, (const uint8_t*) (m->shadow + (size_t) (r.y + y) * m->shadow_w + r.x), r.w);
        at += pixels * (m->patch_history[i] ? 2 : 1);
    }
}

static void patch_remember(const nx_mon* m, const int count) {
    size_t at = 0;
    for (int i = 0; i < count; i++) {
        const nx_patch_rect r = m->patch_rects[i];
        if (m->patch_history[i]) at += (size_t) r.w * r.h;
        for (int y = 0; m->patch_sent[i] && y < r.h; y++)
            nx_patch_pixels(m->shadow + (size_t) (r.y + y) * m->shadow_w + r.x, (const uint8_t*) (m->patch_pixels + at + (size_t) y * r.w), r.w);
        at += (size_t) r.w * r.h;
    }
}

static size_t patch_pack(nx_mon* m, const int count, const int optional, size_t* changed, size_t* optional_pixels) {
    size_t need = 3 + (size_t) m->copy_count * (NX_PATCH_RECT_HEADER + NX_PATCH_COPY_MAX);
    for (int i = 0; i < count; i++) need += NX_PATCH_RECT_HEADER + nx_patch_bound((size_t) m->patch_rects[i].w * m->patch_rects[i].h);
    *changed = *optional_pixels = 0;
    if (need > m->patch_body_cap) {
        uint8_t* grown = realloc(m->patch_body, need);
        if (!grown) return 0;
        m->patch_body = grown;
        m->patch_body_cap = need;
    }
    uint8_t* out = m->patch_body + 3;
    const uint32_t* from = m->patch_pixels;
    int written = 0;
    for (int i = 0; i < m->copy_count; i++, written++) {
        const nx_patch_rect r = m->copy_rects[i];
        uint8_t from_where[NX_PATCH_COPY_MAX];
        const size_t size = nx_patch_copy(from_where, (uint32_t) (r.x - m->copy_dx), (uint32_t) (r.y - m->copy_dy));
        const uint8_t* start = out;
        out = nx_patch_put_number(out, r.x);
        out = nx_patch_put_number(out, r.y);
        out = nx_patch_put_number(out, r.w);
        out = nx_patch_put_number(out, r.h);
        out = nx_patch_put_number(out, (uint32_t) size);
        memcpy(out, from_where, size);
        out += size;
        *changed += (size_t) (out - start);
    }
    m->copy_end = out;
    for (int i = 0; i < count; i++) {
        const nx_patch_rect r = m->patch_rects[i];
        const size_t area = (size_t) r.w * r.h, history = m->patch_history[i] ? area : 0;
        uint8_t* packed = out + NX_PATCH_RECT_HEADER;
        if (i >= optional) nx_patch_codec_save(m->patch_codec);
        const size_t size = nx_patch_compress(m->patch_codec, from, history, r.w, r.h, packed);
        from += history + area;
        m->patch_size[i] = (uint32_t) size;
        m->patch_sent[i] = i < optional || size <= area / PATCH_OPTIONAL_SHARE;
        if (!m->patch_sent[i]) {
            nx_patch_codec_restore(m->patch_codec);
            continue;
        }
        if (i < optional) *changed += NX_PATCH_RECT_HEADER + size;
        else *optional_pixels += area;
        out = nx_patch_put_number(out, r.x);
        out = nx_patch_put_number(out, r.y);
        out = nx_patch_put_number(out, r.w);
        out = nx_patch_put_number(out, r.h);
        out = nx_patch_put_number(out, (uint32_t) size);
        memmove(out, packed, size);
        out += size;
        written++;
    }
    uint8_t number[5];
    const size_t digits = (size_t) (nx_patch_put_number(number, (uint32_t) written) - number);
    m->patch_frame = m->patch_body + 3 - digits;
    memcpy(m->patch_frame, number, digits);
    return written ? (size_t) (out - m->patch_frame) : 0;
}

static int patch_upgrade_rects(nx_mon* m, nx_damage* from, const int rows, int count) {
    nx_patch_rect pieces[NX_PATCH_MAX_RECTS / 4];
    nx_damage_clear(&m->chunk);
    nx_damage_take_rows(&m->chunk, from, rows);
    const int found = nx_patch_rects(&m->chunk, pieces, NX_PATCH_MAX_RECTS / 4);
    for (int i = 0; i < found; i++) {
        for (int x = 0; x < pieces[i].w && count < NX_PATCH_MAX_RECTS; x += PATCH_UPGRADE_WIDTH) {
            const int w = pieces[i].w - x < PATCH_UPGRADE_WIDTH ? pieces[i].w - x : PATCH_UPGRADE_WIDTH;
            m->patch_history[count] = false;
            m->patch_rects[count++] = (nx_patch_rect) { (uint16_t) (pieces[i].x + x), pieces[i].y, (uint16_t) w, pieces[i].h };
        }
    }
    return count;
}

static bool region_block_noisy(const uint32_t* pixels, const size_t stride, const int w, const int h) {
    uint32_t seen[(NX_BLOCK / 2) * (NX_BLOCK / 2)];
    int distinct = 0, looked = 0;
    for (int y = 0; y < h; y += 2) {
        for (int x = 0; x < w; x += 2, looked++) {
            const uint32_t colour = pixels[(size_t) y * stride + (size_t) x] & 0x00ffffffu;
            int i = 0;
            while (i < distinct && seen[i] != colour) i++;
            if (i == distinct) seen[distinct++] = colour;
        }
    }
    return looked >= 16 && distinct * 8 > looked * 5;
}

static bool region_find(nx_mon* m, const int count, const double rate, const uint64_t now, nx_patch_rect* box) {
    int x0 = INT32_MAX, y0 = INT32_MAX, x1 = -1, y1 = -1;
    size_t material = 0;
    for (int i = 0; i < count; i++)
        if ((uint64_t) m->patch_size[i] * REGION_MATERIAL_PIXELS > (uint64_t) m->patch_rects[i].w * m->patch_rects[i].h)
            material += (size_t) m->patch_rects[i].w * m->patch_rects[i].h * REGION_MATERIAL_CHARGE;
    if (!material) return false;
    m->material_debt -= rate / REGION_MATERIAL_SHARE * (double) (now - m->material_us) / 1e6;
    if (m->material_debt < 0) m->material_debt = 0;
    m->material_us = now;
    if (m->material_debt + (double) material <= rate * REGION_BURST_US / 1e6) {
        m->material_debt += (double) material;
        return false;
    }

    size_t at = 0;
    for (int i = 0; i < count; i++) {
        const nx_patch_rect r = m->patch_rects[i];
        const size_t area = (size_t) r.w * r.h;
        const uint32_t* pixels = m->patch_pixels + at + (m->patch_history[i] ? area : 0);
        at += area * (m->patch_history[i] ? 2 : 1);
        if ((uint64_t) m->patch_size[i] * REGION_MATERIAL_PIXELS <= (uint64_t) area) continue;
        int noisy = 0, bx0 = INT32_MAX, by0 = INT32_MAX, bx1 = -1, by1 = -1;
        for (int y = 0; y < r.h; y += NX_BLOCK) {
            for (int x = 0; x < r.w; x += NX_BLOCK) {
                const int w = r.w - x < NX_BLOCK ? r.w - x : NX_BLOCK, h = r.h - y < NX_BLOCK ? r.h - y : NX_BLOCK;
                if (!region_block_noisy(pixels + (size_t) y * r.w + (size_t) x, r.w, w, h)) continue;
                noisy++;
                if (x < bx0) bx0 = x;
                if (y < by0) by0 = y;
                if (x + w > bx1) bx1 = x + w;
                if (y + h > by1) by1 = y + h;
            }
        }
        if (!noisy) continue;
        if (r.x + bx0 < x0) x0 = r.x + bx0;
        if (r.y + by0 < y0) y0 = r.y + by0;
        if (r.x + bx1 > x1) x1 = r.x + bx1;
        if (r.y + by1 > y1) y1 = r.y + by1;
    }
    if (x1 < 0) {
        m->material_debt += (double) material;
        return false;
    }
    *box = (nx_patch_rect) { (uint16_t) x0, (uint16_t) y0, (uint16_t) (x1 - x0), (uint16_t) (y1 - y0) };
    return true;
}

static bool region_ahead(const nx_mon* m, const int count, const double rate, const uint64_t now, nx_patch_rect* box) {
    int x0 = INT32_MAX, y0 = INT32_MAX, x1 = -1, y1 = -1;
    size_t at = 0, noisy = 0;
    for (int i = 0; i < count; i++) {
        const nx_patch_rect r = m->patch_rects[i];
        const size_t area = (size_t) r.w * r.h;
        const uint32_t* pixels = m->patch_pixels + at + (m->patch_history[i] ? area : 0);
        at += area * (m->patch_history[i] ? 2 : 1);
        for (int y = 0; y < r.h; y += NX_BLOCK) {
            for (int x = 0; x < r.w; x += NX_BLOCK) {
                const int w = r.w - x < NX_BLOCK ? r.w - x : NX_BLOCK, h = r.h - y < NX_BLOCK ? r.h - y : NX_BLOCK;
                if (!region_block_noisy(pixels + (size_t) y * r.w + (size_t) x, r.w, w, h)) continue;
                noisy += (size_t) w * h;
                if (r.x + x < x0) x0 = r.x + x;
                if (r.y + y < y0) y0 = r.y + y;
                if (r.x + x + w > x1) x1 = r.x + x + w;
                if (r.y + y + h > y1) y1 = r.y + y + h;
            }
        }
    }
    if (x1 < 0) return false;
    double debt = m->material_debt - rate / REGION_MATERIAL_SHARE * (double) (now - m->material_us) / 1e6;
    if (debt < 0) debt = 0;
    if (debt + (double) noisy * REGION_MATERIAL_CHARGE <= rate * REGION_BURST_US / 1e6) return false;
    *box = (nx_patch_rect) { (uint16_t) x0, (uint16_t) y0, (uint16_t) (x1 - x0), (uint16_t) (y1 - y0) };
    return true;
}

static void region_end(nx_mon* m, const uint64_t now, const char* why) {
    if (!m->region) return;
    const nx_patch_rect r = m->region_rect;
    m->region = false;
    nx_damage_union(&m->damage, &m->vdamage);
    nx_damage_clear(&m->vdamage);
    if (m->todo.bits && r.x + r.w <= m->todo.width && r.y + r.h <= m->todo.height) nx_damage_add(&m->todo, r.x, r.y, r.w, r.h);
    m->video_us = now;
    LOG_DEBUG("[stream %s] monitor %d: the video region ended (%s)", m->stream->name, m->index, why);
}

static bool region_grow(nx_mon* m, nx_patch_rect box, const uint64_t now) {
    if (m->region) {
        const nx_patch_rect r = m->region_rect;
        const int x0 = r.x < box.x ? r.x : box.x, y0 = r.y < box.y ? r.y : box.y;
        const int x1 = r.x + r.w > box.x + box.w ? r.x + r.w : box.x + box.w, y1 = r.y + r.h > box.y + box.h ? r.y + r.h : box.y + box.h;
        box = (nx_patch_rect) { (uint16_t) x0, (uint16_t) y0, (uint16_t) (x1 - x0), (uint16_t) (y1 - y0) };
    }
    if ((uint64_t) box.w * box.h * REGION_FULL_DEN > (uint64_t) m->width * m->height * REGION_FULL_NUM) {
        region_end(m, now, "it would cover most of the monitor");
        return true;
    }
    if (!m->region || memcmp(&box, &m->region_rect, sizeof(box)) != 0)
        LOG_DEBUG("[stream %s] monitor %d: video region %dx%d at %d,%d", m->stream->name, m->index, box.w, box.h, box.x, box.y);
    m->region = true;
    m->region_rect = box;
    m->region_active_us = now;
    nx_damage_move(&m->vdamage, &m->damage, box.x, box.y, box.w, box.h);
    return false;
}

static double region_patch_rate(nx_mon* m, const int bitrate, const uint64_t now) {
    if (now - m->region_window_us >= REGION_RATE_US) {
        m->region_rate = now - m->region_window_us >= 2 * REGION_RATE_US ? 0 : (double) m->region_window_bytes * (1e6 / REGION_RATE_US);
        m->region_window_bytes = 0;
        m->region_window_us = now;
    }
    const double rate = patch_rate(m, bitrate), left = rate - m->region_rate;
    return left > rate / REGION_PATCH_SHARE ? left : rate / REGION_PATCH_SHARE;
}

static void patch_log(const nx_mon* m, const uint64_t now, const bool patches, const char* why, const int bitrate) {
    if (patches)
        LOG_DEBUG("[stream %s] monitor %d: patches (%s), %d kbit/s", m->stream->name, m->index, why, bitrate / 1000);
    else
        LOG_DEBUG("[stream %s] monitor %d: video after %.1f s of patches (%s), %d kbit/s", m->stream->name, m->index,
                  (double) (now - m->patch_since_us) / 1e6, why, bitrate / 1000);
}

static void patch_leave(nx_mon* m, const uint64_t now, const char* why, const int bitrate) {
    region_end(m, now, "all of the monitor is video");
    m->patching = false;
    m->patch_retry_us = now + PATCH_CALM_US;
    if (m->patch_over) {
        if (now - m->patch_since_us > PATCH_SETTLED_US) m->patch_holdoff = 0;
        m->patch_retry_us = now + ((uint64_t) PATCH_HOLDOFF_US << m->patch_holdoff);
        if (m->patch_holdoff < PATCH_HOLDOFF_STEPS) m->patch_holdoff++;
    }
    m->patch_over = false;
    patch_log(m, now, false, why, bitrate);
}

static void* encode_main(void* arg) {
    nx_mon* m = arg;
    nx_stream* s = m->stream;
    uint64_t interval = 1000000u / STREAM_FPS, next_frame_us = 0;
    bool held_back = false;

    pthread_mutex_lock(&m->fb_lock);
    while (!s->closing) {
        uint64_t now = nx_now_us();
        if (m->region && (!m->bgra || now - m->region_active_us > REGION_END_US)) region_end(m, now, "nothing large changes in it any more");
        if (m->region) {
            const nx_patch_rect r = m->region_rect;
            const int moved = nx_damage_move(&m->vdamage, &m->damage, r.x, r.y, r.w, r.h);
            if (moved * REGION_KEEP_SHARE >= ((r.w + NX_BLOCK - 1) / NX_BLOCK) * ((r.h + NX_BLOCK - 1) / NX_BLOCK)) m->region_active_us = now;
        }
        bool vdamaged = m->bgra && !nx_damage_empty(&m->vdamage);
        bool damaged = m->bgra && !nx_damage_empty(&m->damage);
        bool patch_wanted = !s->recorder && m->bgra && m->encoder;
        bool refinable = m->bgra && m->encoder && m->encoder->refines && m->refine_passes > 0 && !damaged
            && !(patch_wanted && m->patch_usable);
        uint64_t refine_at = m->refine_passes == REFINE_PASSES ? m->last_change_us + REFINE_IDLE_US
                                                               : m->last_refine_us + REFINE_GAP_US;
        bool refine = refinable && now >= refine_at;
        bool hard_only = m->bgra && nx_damage_empty(&m->todo) && !nx_damage_empty(&m->hard);
        bool upgradable = patch_wanted && !damaged && (!nx_damage_empty(&m->todo) || hard_only);
        uint64_t upgrade_at = m->video_us + PATCH_IDLE_US > m->upgrade_us ? m->video_us + PATCH_IDLE_US : m->upgrade_us;
        if (hard_only && m->last_change_us + PATCH_HARD_IDLE_US > upgrade_at) upgrade_at = m->last_change_us + PATCH_HARD_IDLE_US;
        bool upgrade = upgradable && now >= upgrade_at;

        if (!m->bgra && m->encoder) {
            m->encoder->ops->close(m->encoder);
            m->encoder = NULL;
            m->patching = false;
        }
        if (!m->bgra || (!damaged && !vdamaged && !m->key_requested && !refine && !upgrade)) {
            uint64_t until = 0;
            if (refinable || upgradable) until = !upgradable || (refinable && refine_at < upgrade_at) ? refine_at : upgrade_at;
            if (m->region && m->bgra && (!until || m->region_active_us + REGION_END_US + 1000 < until))
                until = m->region_active_us + REGION_END_US + 1000;
            if (until) wait_until(m, until);
            else pthread_cond_wait(&m->wake, &m->fb_lock);
            continue;
        }
        if (now < next_frame_us) {
            wait_until(m, next_frame_us);
            continue;
        }

        int viewers = 0, bitrate = 0;
        bool patchable = false, synced = false;
        if (!any_viewer_ready(m, now, &viewers, &bitrate, &patchable, &synced)
                && !(viewers == 0 && s->recorder)) {
            if (viewers == 0) {
                m->key_requested = false;
                pthread_cond_wait(&m->wake, &m->fb_lock);
                continue;
            }
            if (!held_back) {
                pthread_mutex_lock(&s->stats_lock);
                s->stats.held_back++;
                pthread_mutex_unlock(&s->stats_lock);
            }
            held_back = true;
            wait_until(m, now + CONGESTION_POLL_US);
            continue;
        }
        held_back = false;

        m->patch_usable = patchable && !m->key_requested && encoder_fits(m, viewers) && patch_shadow(m);
        int rects = 0;
        bool partial = false;
        m->copy_count = 0;
        if (m->patching) {
            if (m->patch_usable && !m->patch_over) {
                if (damaged) {
                    const double rate = region_patch_rate(m, bitrate, now);
                    const double blocks = rate * PATCH_PIECE_US / 1e6 / (m->block_bytes > 0 ? m->block_bytes : PATCH_BLOCK_BYTES);
                    if (m->damage.count > PATCH_SMALL_BLOCKS && (double) m->damage.count > blocks) {
                        nx_damage_take_blocks(&m->later, &m->damage, blocks < 1 ? 1 : (int) blocks);
                        const nx_damage rest = m->damage;
                        m->damage = m->later;
                        m->later = rest;
                        partial = true;
                    }
                    rects = patch_plan(m, false);
                }
            }
            if (!m->patch_usable || m->patch_over || rects < 0)
                patch_leave(m, now, !m->patch_usable ? "a viewer needs video" : m->patch_over ? "no room for a video region" : "too scattered", bitrate);
            if (!m->patching && !nx_damage_empty(&m->later)) {
                nx_damage_union(&m->damage, &m->later);
                nx_damage_clear(&m->later);
            }
        } else if (m->patch_usable) {
            bool moving = damaged || vdamaged;
            bool enter = !moving || m->sync_us || now >= m->patch_retry_us;
            if (enter && !synced && moving) {
                if (!m->sync_us) m->sync_us = now;
                if (now - m->sync_us < PATCH_SYNC_US) {
                    wait_until(m, now + CONGESTION_POLL_US);
                    continue;
                }
                m->patch_retry_us = now + PATCH_RETRY_US;
                enter = false;
            }
            if (enter && synced && (rects = damaged ? patch_plan(m, false) : 0) >= 0) {
                m->patching = m->patch_first = true;
                m->patch_since_us = now;
                pthread_mutex_lock(&s->stats_lock);
                s->stats.patch_runs++;
                pthread_mutex_unlock(&s->stats_lock);
                patch_log(m, now, true, damaged ? "little changes" : "still", bitrate);
            }
        }
        m->sync_us = 0;

        if (!m->patching && !damaged && !vdamaged && !m->key_requested && !refine) {
            m->upgrade_us = now + (m->patch_usable ? PATCH_POLL_US : PATCH_RETRY_US);
            continue;
        }

        if (m->patching) {
            size_t used = 0;
            bool taken = damaged;
            int count = taken ? rects : 0;
            if (!patch_gather(m, 0, count, &used)) {
                count = 0;
                m->key_requested = true;
            }
            const int taken_blocks = taken ? m->damage.count : 0;
            if (!taken || m->key_requested) m->copy_count = 0;
            const int copies = m->copy_count;
            const size_t copied_pixels = copy_apply(m);
            if (taken) {
                nx_damage_union(&m->stale, &m->damage);
                nx_damage_clear(&m->damage);
                m->last_change_us = now;
            }
            if (!nx_damage_empty(&m->later)) {
                nx_damage_union(&m->damage, &m->later);
                nx_damage_clear(&m->later);
            }
            size_t changed_pixels = 0;
            for (int i = 0; i < count; i++) {
                nx_patch_rect r = m->patch_rects[i];
                nx_damage_remove(&m->lossy, r.x, r.y, r.w, r.h);
                nx_damage_remove(&m->todo, r.x, r.y, r.w, r.h);
                nx_damage_remove(&m->hard, r.x, r.y, r.w, r.h);
                changed_pixels += (size_t) r.w * r.h;
            }

            double rate = region_patch_rate(m, bitrate, now);
            int total = count, optional = count;
            if (now - m->video_us >= PATCH_IDLE_US && now >= m->upgrade_us && !partial) {
                if (!nx_damage_empty(&m->todo)) {
                    total = patch_upgrade_rects(m, &m->todo, PATCH_UPGRADE_ROWS, count);
                } else if (!damaged && !vdamaged && !nx_damage_empty(&m->hard) && now - m->last_change_us >= PATCH_HARD_IDLE_US) {
                    total = optional = patch_upgrade_rects(m, &m->hard, 1, count);
                }
                if (!patch_gather(m, count, total, &used)) total = optional = count;
            }

            uint64_t capture_us = m->first_damage_us ? m->first_damage_us : now;
            m->first_damage_us = 0;
            pthread_mutex_unlock(&m->fb_lock);

            size_t changed = 0, upgraded = 0;
            patch_recall(m, total);
            if (m->patch_first) nx_patch_codec_reset(m->patch_codec);
            nx_patch_rect material;
            const bool ahead = count > 0 && !copies && region_ahead(m, count, rate, nx_now_us(), &material);
            size_t size = ahead ? 0 : patch_pack(m, total, optional, &changed, &upgraded);
            uint64_t done = nx_now_us();
            const bool is_material = ahead || (count > 0 && region_find(m, count, rate, done, &material));
            const bool too_large = !is_material && !m->piece_recut && taken_blocks > PATCH_SMALL_BLOCKS
                && (double) changed > 2 * rate * PATCH_PIECE_US / 1e6;
            if (too_large) m->block_bytes = (double) changed / taken_blocks;
            m->piece_recut = too_large;
            const bool held = is_material || too_large;
            const size_t packed = size;
            if (held) {
                size = 0;
                if (copies) {
                    m->patch_frame = m->patch_body + 2;
                    *m->patch_frame = (uint8_t) copies;
                    size = (size_t) (m->copy_end - m->patch_frame);
                }
                for (int i = 0; i < total; i++) m->patch_sent[i] = false;
            }
            bool refused = false, sent = false;
            size_t bytes = 0;
            int frames = 0;
            if (size) {
                uint32_t id = __atomic_add_fetch(&s->frame_id, 1, __ATOMIC_RELAXED);
                nx_buf* frame = nx_msg_video(m->index, m->patch_first ? NX_VIDEO_PATCH_FIRST : 0, (nx_codec) NX_CODEC_PATCH, id,
                                             capture_us, m->patch_frame, size);
                if (frame) {
                    pthread_mutex_lock(&s->state_lock);
                    for (int i = 0; i < s->viewer_count; i++) {
                        nx_viewer* v = s->viewers[i];
                        if (v->monitor != m->index) continue;
                        if (!nx_viewer_offer_patch(v, frame, id, done) && nx_viewer_watching(v)) refused = true;
                    }
                    pthread_mutex_unlock(&s->state_lock);
                    nx_buf_unref(frame);
                    m->patch_first = false;
                    patch_remember(m, total);
                    sent = true;
                    bytes += size;
                    frames++;
                }
            }
            if (packed && (held || !sent)) nx_patch_codec_reset(m->patch_codec);

            if (frames) {
                pthread_mutex_lock(&s->stats_lock);
                s->stats.frames += (uint64_t) frames;
                s->stats.patches += sent ? 1 : 0;
                s->stats.bytes += bytes;
                s->stats.patch_bytes += sent ? size : 0;
                s->stats.copies += sent && copies ? 1 : 0;
                s->stats.copied_pixels += sent ? copied_pixels : 0;
                s->stats.patch_pixels += sent && !held ? changed_pixels : 0;
                s->stats.upgraded_pixels += sent ? upgraded : 0;
                s->stats.encode_ms += (double) (done - now) / 1000.0;
                if (bitrate > 0) s->stats.bitrate = bitrate;
                log_stats(s, done);
                pthread_mutex_unlock(&s->stats_lock);
            }

            if (sent && taken_blocks > PATCH_SMALL_BLOCKS) {
                const double took = (double) changed / taken_blocks;
                m->block_bytes = m->block_bytes > 0 ? m->block_bytes * 0.5 + took * 0.5 : took;
            }
            next_frame_us = now + interval;
            pthread_mutex_lock(&m->fb_lock);
            if (partial && !m->first_damage_us) m->first_damage_us = capture_us;
            if (refused || ((size || copies || (count && !held)) && !sent)) m->key_requested = true;
            if (held) {
                for (int i = 0; i < total; i++) {
                    const nx_patch_rect r = m->patch_rects[i];
                    if (i < count) nx_damage_add(&m->damage, r.x, r.y, r.w, r.h);
                    if (i < count && m->patch_history[i]) continue;
                    nx_damage_add(&m->lossy, r.x, r.y, r.w, r.h);
                    nx_damage_add(&m->todo, r.x, r.y, r.w, r.h);
                }
                if (is_material && region_grow(m, material, done)) m->patch_over = true;
                total = count;
                if (is_material && m->region && !nx_damage_empty(&m->damage)) {
                    next_frame_us = now;
                    continue;
                }
            }
            for (int i = count; i < total; i++) {
                nx_patch_rect r = m->patch_rects[i];
                if (!m->patch_sent[i]) nx_damage_add(&m->hard, r.x, r.y, r.w, r.h);
                else if (sent) nx_damage_remove(&m->lossy, r.x, r.y, r.w, r.h);
            }

            if (m->region && m->bgra && m->encoder && !m->key_requested && !nx_damage_empty(&m->vdamage)) {
                const nx_patch_rect r = m->region_rect;
                nx_damage_move(&m->vdamage, &m->stale, r.x, r.y, r.w, r.h);
                m->encoder->ops->upload(m->encoder, m->bgra, m->stride, &m->vdamage);
                nx_damage_clear(&m->vdamage);
                pthread_mutex_unlock(&m->fb_lock);

                const int limit = max_bitrate_for(r.w, r.h), share = (int) (patch_rate(m, bitrate) * 8) / REGION_PATCH_SHARE * (REGION_PATCH_SHARE - 1);
                const int wanted = share < limit ? share : limit;
                if (abs(wanted - m->applied_bitrate) > m->applied_bitrate / 20) {
                    m->encoder->ops->set_bitrate(m->encoder, wanted);
                    m->applied_bitrate = wanted;
                }
                nx_packet packet;
                bool broken = m->encoder->ops->encode(m->encoder, 0, &packet) != 0;
                uint64_t coded = nx_now_us();
                if (!broken && packet.size) {
                    uint32_t id = __atomic_add_fetch(&s->frame_id, 1, __ATOMIC_RELAXED);
                    unsigned wire_flags = (packet.key ? NX_VIDEO_KEY : 0) | (packet.droppable ? NX_VIDEO_DROPPABLE : 0);
                    nx_buf* frame = nx_msg_video_region(m->index, wire_flags, m->encoder->codec, id, capture_us, r.x, r.y, r.w, r.h,
                                                        packet.data, packet.size);
                    pthread_mutex_lock(&s->state_lock);
                    for (int i = 0; frame && i < s->viewer_count; i++) {
                        nx_viewer* v = s->viewers[i];
                        if (v->monitor == m->index) nx_viewer_offer(v, frame, id, packet.key, packet.droppable, coded);
                    }
                    pthread_mutex_unlock(&s->state_lock);
                    if (!frame) broken = true;
                    nx_buf_unref(frame);
                    m->region_window_bytes += packet.size;
                    pthread_mutex_lock(&s->stats_lock);
                    s->stats.frames++;
                    s->stats.bytes += packet.size;
                    s->stats.encode_ms += (double) (coded - done) / 1000.0;
                    s->stats.bitrate = m->applied_bitrate;
                    pthread_mutex_unlock(&s->stats_lock);
                }
                pthread_mutex_lock(&m->fb_lock);
                if (broken) m->key_requested = true;
                if (!broken && packet.size) {
                    if (m->lossy.bits && r.x + r.w <= m->lossy.width && r.y + r.h <= m->lossy.height) {
                        nx_damage_add(&m->lossy, r.x, r.y, r.w, r.h);
                        nx_damage_remove(&m->todo, r.x, r.y, r.w, r.h);
                        nx_damage_remove(&m->hard, r.x, r.y, r.w, r.h);
                    }
                }
            }
            continue;
        }

        bool fresh = ensure_encoder(m, viewers, bitrate);
        if (!m->encoder) {
            pthread_mutex_unlock(&m->fb_lock);
            const char* problem = nx_openh264_problem();
            nx_emit_event(&s->source, &(nx_event) { .type = NX_EVENT_ERROR,
                .message = *problem ? problem : "No video encoder is available on the engine" });
            pthread_mutex_lock(&m->fb_lock);
            break;
        }

        if (!nx_damage_empty(&m->vdamage)) {
            nx_damage_union(&m->damage, &m->vdamage);
            nx_damage_clear(&m->vdamage);
            damaged = true;
        }
        int caught_up = 0, blocks = m->damage.cols * m->damage.rows;
        if (!fresh && !nx_damage_empty(&m->stale)) {
            nx_damage_union(&m->damage, &m->stale);
            caught_up = m->damage.count;
            damaged = true;
        }
        nx_damage_clear(&m->stale);

        unsigned flags = 0;
        if (fresh || m->key_requested) flags |= NX_ENCODE_KEY;
        if (s->recorder && now - m->key_us > NX_RECORD_KEY_INTERVAL_US) flags |= NX_ENCODE_KEY;
        if (damaged) {
            m->encoder->ops->upload(m->encoder, m->bgra, m->stride, &m->damage);
            nx_damage_union(&m->refine_area, &m->damage);
            nx_damage_clear(&m->damage);
            m->last_change_us = now;
            m->refine_passes = REFINE_PASSES;
        } else if (refine && !(flags & NX_ENCODE_KEY)) {
            flags |= NX_ENCODE_REFINE;
            m->last_refine_us = now;
            if (--m->refine_passes == 0) nx_damage_clear(&m->refine_area);
        }
        uint64_t capture_us = m->first_damage_us ? m->first_damage_us : now;
        m->first_damage_us = 0;
        m->key_requested = false;
        pthread_mutex_unlock(&m->fb_lock);

        if (bitrate > 0 && abs(bitrate - m->applied_bitrate) > m->applied_bitrate / 20) {
            m->encoder->ops->set_bitrate(m->encoder, bitrate);
            m->applied_bitrate = bitrate;
        }

        nx_packet packet;
        int failed = m->encoder->ops->encode(m->encoder, flags, &packet);
        uint64_t done = nx_now_us();

        if (!failed && packet.size) {
            uint32_t id = __atomic_add_fetch(&s->frame_id, 1, __ATOMIC_RELAXED);
            unsigned wire_flags = (packet.key ? NX_VIDEO_KEY : 0) | (packet.droppable ? NX_VIDEO_DROPPABLE : 0)
                | ((flags & NX_ENCODE_REFINE) ? NX_VIDEO_REFINE : 0);
            nx_buf* frame = nx_msg_video(m->index, wire_flags, m->encoder->codec, id, capture_us, packet.data, packet.size);
            if (frame) {
                pthread_mutex_lock(&s->state_lock);
                for (int i = 0; i < s->viewer_count; i++)
                    if (s->viewers[i]->monitor == m->index)
                        nx_viewer_offer(s->viewers[i], frame, id, packet.key, packet.droppable, done);
                pthread_mutex_unlock(&s->state_lock);
                nx_recorder_write(s->recorder, frame);
                nx_buf_unref(frame);
            }
            if (packet.key) m->key_us = now;
            if (caught_up)
                LOG_DEBUG("[stream %s] monitor %d: the encoder caught up on %d %% of the picture in %zu bytes, %.1f ms", s->name, m->index,
                          caught_up * 100 / (blocks > 0 ? blocks : 1), packet.size,
                          (double) (done - now) / 1000.0);
        } else if (failed) {
            LOG_WARN("[stream %s] encoder %s failed; requesting a key frame", s->name, m->encoder->ops->name);
        }

        pthread_mutex_lock(&s->stats_lock);
        if (!failed && packet.size) {
            s->stats.frames++;
            s->stats.bytes += packet.size;
            s->stats.encode_ms += (double) (done - now) / 1000.0;
            s->stats.bitrate = m->applied_bitrate;
            if (packet.key) s->stats.keys++;
            if (flags & NX_ENCODE_REFINE) s->stats.refined++;
            snprintf(s->stats.encoder, sizeof(s->stats.encoder), "%s", m->encoder->ops->name);
        }
        log_stats(s, done);
        pthread_mutex_unlock(&s->stats_lock);

        next_frame_us = now + interval;
        pthread_mutex_lock(&m->fb_lock);
        if (failed) m->key_requested = true;
        if (!failed && packet.size) {
            m->video_us = done;
            nx_damage_fill(&m->lossy);
            nx_damage_fill(&m->todo);
            nx_damage_clear(&m->hard);
        }
    }
    if (m->encoder) m->encoder->ops->close(m->encoder);
    m->encoder = NULL;
    free(m->patch_pixels);
    free(m->patch_body);
    free(m->shadow);
    nx_patch_codec_free(m->patch_codec);
    m->patch_codec = NULL;
    nx_copy_free(&m->copy);
    m->patch_pixels = NULL;
    m->patch_body = NULL;
    m->shadow = NULL;
    m->patch_pixel_cap = m->patch_body_cap = 0;
    pthread_mutex_unlock(&m->fb_lock);
    return NULL;
}

static void set_active_locked(nx_stream* s, nx_viewer* v) {
    if (s->active == v) return;
    s->active = v;
    s->activity_dirty = true;
    send_viewer_states_locked(s);
}

void nx_stream_viewer_hello(nx_stream* s, nx_viewer* v, const int width, const int height, const int scale) {
    pthread_mutex_lock(&s->state_lock);
    pthread_mutex_lock(&v->lock);
    const bool first = !v->hello;
    v->hello = true;
    pthread_mutex_unlock(&v->lock);
    const int monitor = v->monitor;

    if (first) {
        nx_viewer_send(v, s->mons[monitor].config_msg, true);
        nx_viewer_send(v, s->cursor_msg, false);
        for (int i = 0; i < NX_STICKY_SLOTS; i++) nx_viewer_send(v, s->sticky[i], false);
        send_viewer_states_locked(s);
        send_monitors_locked(s, v);
        LOG_DEBUG("[stream %s] viewer %s attached (%s%s, monitor %d, %d viewer(s))", s->name, v->info.id,
                 v->info.can_write ? "read-write" : "read-only", v->info.is_owner ? ", owner" : "", monitor, s->viewer_count);
    }
    pthread_mutex_unlock(&s->state_lock);

    if (first && width > 0 && height > 0) nx_stream_viewer_resize(s, v, monitor, width, height, scale);
    if (first) mon_request_key(&s->mons[monitor]);
}

void nx_stream_viewer_input(nx_stream* s, nx_viewer* v, const nx_input_event* input) {
    const uint64_t now = nx_now_us();
    nx_buf* cursor = NULL;
    nx_input_event event = *input;

    pthread_mutex_lock(&s->state_lock);
    if (!v->info.can_write || s->ended || !s->source_open || (input->relative && !s->source.passthrough)) {
        pthread_mutex_unlock(&s->state_lock);
        return;
    }
    event.monitor = v->monitor;
    const bool positioned = !event.relative && (event.type == NX_INPUT_POINTER || event.type == NX_INPUT_BUTTON);

    pthread_mutex_lock(&v->lock);
    v->input_since_report = true;
    if (event.type == NX_INPUT_KEY) v->key_us = now;
    pthread_mutex_unlock(&v->lock);
    s->activity_dirty = true;

    if (event.type == NX_INPUT_KEY || (event.type == NX_INPUT_BUTTON && event.pressed)) set_active_locked(s, v);

    if (positioned && s->viewer_count > 1
            && (event.type == NX_INPUT_BUTTON || now - s->cursor_forwarded_us >= CURSOR_FORWARD_INTERVAL_US)) {
        s->cursor_forwarded_us = now;
        cursor = nx_msg_cursor_pos(event.monitor, event.x, event.y, true);
        for (int i = 0; i < s->viewer_count; i++) {
            nx_viewer* other = s->viewers[i];
            if (other != v && other->hello && other->monitor == event.monitor) nx_viewer_send(other, cursor, false);
        }
    }
    if (s->recorder && positioned && now - s->pointer_recorded_us >= NX_RECORD_POINTER_INTERVAL_US) {
        s->pointer_recorded_us = now;
        nx_buf* position = cursor ? nx_buf_ref(cursor) : nx_msg_cursor_pos(event.monitor, event.x, event.y, true);
        nx_recorder_write(s->recorder, position);
        nx_buf_unref(position);
    }
    pthread_mutex_unlock(&s->state_lock);
    nx_buf_unref(cursor);

    if (s->source.ops->input) s->source.ops->input(&s->source, &event);
}

void nx_stream_viewer_resize(nx_stream* s, nx_viewer* v, const int monitor, int width, int height, const int scale) {
    nx_monitor_layout layout;

    pthread_mutex_lock(&s->state_lock);
    const bool pinned = v->info.monitor >= 0;
    bool allowed = v->info.can_write && !s->ended && s->source_open && monitor >= 0 && monitor < max_monitors(s)
        && monitor <= s->layout.count;
    if (allowed && pinned) allowed = monitor == v->info.monitor;
    if (allowed && !pinned) {
        if (!s->active) set_active_locked(s, v);
        allowed = s->active == v;
        for (int i = 0; allowed && i < s->viewer_count; i++)
            if (s->viewers[i] != v && s->viewers[i]->info.monitor == monitor) allowed = false;
    }

    if (allowed && width == 0 && height == 0) {
        allowed = monitor > 0 && monitor < s->layout.count;
        if (allowed) {
            for (int i = monitor; i + 1 < s->layout.count; i++) s->layout.monitors[i] = s->layout.monitors[i + 1];
            s->layout.count--;
        }
    } else if (allowed) {
        if (width < NX_MIN_WIDTH) width = NX_MIN_WIDTH;
        if (height < NX_MIN_HEIGHT) height = NX_MIN_HEIGHT;
        if (width > NX_MAX_WIDTH) width = NX_MAX_WIDTH;
        if (height > NX_MAX_HEIGHT) height = NX_MAX_HEIGHT;
        s->layout.monitors[monitor].width = width & ~1;
        s->layout.monitors[monitor].height = height & ~1;
        s->layout.monitors[monitor].scale = scale > 0 ? scale : 100;
        if (monitor == s->layout.count) s->layout.count++;
    }
    layout = s->layout;
    pthread_mutex_unlock(&s->state_lock);

    if (allowed && s->source.ops->resize) s->source.ops->resize(&s->source, &layout);
}

void nx_stream_viewer_select(nx_stream* s, nx_viewer* v, const int monitor) {
    pthread_mutex_lock(&s->state_lock);
    const int previous = v->monitor;
    const bool allowed = v->info.monitor < 0 && monitor >= 0 && monitor < s->monitor_count && monitor != previous;
    if (allowed) {
        v->monitor = monitor;
        pthread_mutex_lock(&v->lock);
        v->need_key = true;
        pthread_mutex_unlock(&v->lock);
        nx_viewer_send(v, s->mons[monitor].config_msg, true);
    }
    pthread_mutex_unlock(&s->state_lock);
    if (!allowed) return;

    LOG_DEBUG("[stream %s] viewer %s watches monitor %d", s->name, v->info.id, monitor);
    mon_request_key(&s->mons[monitor]);
    mon_wake(&s->mons[previous]);
}

void nx_stream_viewer_visible(nx_stream* s, nx_viewer* v, const bool visible) {
    pthread_mutex_lock(&s->state_lock);
    pthread_mutex_lock(&v->lock);
    const bool changed = v->hidden == visible;
    v->hidden = !visible;
    if (changed) v->need_key = true;
    pthread_mutex_unlock(&v->lock);
    if (changed) watch_locked(s, nx_now_us());
    pthread_mutex_unlock(&s->state_lock);
    if (!changed) return;

    LOG_DEBUG("[stream %s] viewer %s is %s", s->name, v->info.id, visible ? "visible" : "hidden");
    if (visible) nx_stream_request_key(s, v);
    else nx_stream_wake(s);
}

void nx_stream_viewer_clipboard(nx_stream* s, nx_viewer* v, const char* text, const size_t length) {
    pthread_mutex_lock(&s->state_lock);
    const bool allowed = v->info.can_write && !s->ended && s->source_open;
    pthread_mutex_unlock(&s->state_lock);
    if (!allowed || length > NX_CLIPBOARD_MAX) return;

    if (s->source.ops->clipboard) s->source.ops->clipboard(&s->source, text ? text : "", length);
    nx_buf* ack = nx_msg_clipboard_ack();
    nx_viewer_send_bulk(v, ack, false);
    nx_buf_unref(ack);
}

void nx_stream_viewer_command(nx_stream* s, nx_viewer* v, const char* command) {
    pthread_mutex_lock(&s->state_lock);
    const bool allowed = v->info.can_write && !s->ended;
    pthread_mutex_unlock(&s->state_lock);
    if (allowed && s->config.on_browser_command) s->config.on_browser_command(s->config.user, command);
}

void nx_stream_viewer_gone(nx_stream* s, nx_viewer* v) {
    pthread_mutex_lock(&s->state_lock);
    nx_drive_viewer_gone(&s->drive, v);
    while (v->drive_calls > 0) pthread_cond_wait(&s->drive_idle, &s->state_lock);
    for (int i = 0; i < s->viewer_count; i++) {
        if (s->viewers[i] != v) continue;
        s->viewers[i] = s->viewers[--s->viewer_count];
        break;
    }
    if (s->active == v) s->active = NULL;
    s->activity_dirty = true;
    send_viewer_states_locked(s);
    watch_locked(s, nx_now_us());
    LOG_DEBUG("[stream %s] viewer %s detached (%d left)", s->name, v->info.id, s->viewer_count);
    pthread_cond_broadcast(&s->viewers_changed);
    pthread_mutex_unlock(&s->state_lock);
}

int nx_stream_attach(nx_stream* s, const int fd, const nx_viewer_info* info) {
    pthread_mutex_lock(&s->state_lock);
    nx_viewer* v = (s->closing || s->viewer_count >= NX_MAX_VIEWERS) ? NULL : nx_viewer_start(s, fd, info);
    if (v) {
        v->monitor = info->monitor >= 0 && info->monitor < NX_MAX_MONITORS ? info->monitor : 0;
        s->viewers[s->viewer_count++] = v;
        watch_locked(s, nx_now_us());
    }
    pthread_mutex_unlock(&s->state_lock);

    if (!v) {
        LOG_WARN("[stream %s] could not attach viewer %s", s->name, info->id);
        nx_sock_close(fd);
        return -1;
    }
    return 0;
}

bool nx_stream_update_viewer(nx_stream* s, const nx_viewer_info* info) {
    bool found = false;
    pthread_mutex_lock(&s->state_lock);
    for (int i = 0; i < s->viewer_count && !found; i++) {
        nx_viewer* v = s->viewers[i];
        if (strcmp(v->info.id, info->id) != 0) continue;
        found = true;
        v->info = *info;
        if (info->monitor >= 0 && info->monitor < NX_MAX_MONITORS) v->monitor = info->monitor;
        if (!info->can_write && s->active == v) s->active = NULL;
        send_viewer_states_locked(s);
    }
    pthread_mutex_unlock(&s->state_lock);
    return found;
}

void nx_stream_browser_event(nx_stream* s, const char* json, const int sticky_slot) {
    nx_buf* msg = nx_msg_browser_event(json);
    if (!msg) return;
    pthread_mutex_lock(&s->state_lock);
    if (sticky_slot >= 0 && sticky_slot < NX_STICKY_SLOTS) {
        nx_buf_unref(s->sticky[sticky_slot]);
        s->sticky[sticky_slot] = nx_buf_ref(msg);
    }
    broadcast_locked(s, msg, false);
    pthread_mutex_unlock(&s->state_lock);
    nx_buf_unref(msg);
}

int nx_stream_activity(nx_stream* s, nx_viewer_activity* out, const int max) {
    const uint64_t now = nx_now_us();
    int count = 0;
    bool typing_any = false;

    pthread_mutex_lock(&s->state_lock);
    for (int i = 0; i < s->viewer_count && count < max; i++) {
        nx_viewer* v = s->viewers[i];
        pthread_mutex_lock(&v->lock);
        nx_viewer_activity* a = &out[count++];
        snprintf(a->id, sizeof(a->id), "%s", v->info.id);
        a->typing = v->key_us && now - v->key_us < TYPING_WINDOW_US;
        a->input = v->input_since_report;
        a->active = v == s->active;
        v->input_since_report = false;
        typing_any = typing_any || a->typing;
        pthread_mutex_unlock(&v->lock);
    }
    watch_locked(s, now);
    const bool dirty = s->activity_dirty;
    s->activity_dirty = typing_any;
    pthread_mutex_unlock(&s->state_lock);
    return dirty ? count : -1;
}

void nx_stream_notify_closed(nx_stream* s, const char* reason) {
    nx_buf* msg = nx_msg_event(1, 0, reason);
    pthread_mutex_lock(&s->state_lock);
    broadcast_locked(s, msg, true);
    pthread_mutex_unlock(&s->state_lock);
    nx_buf_unref(msg);
}

static void draw_cursor(uint8_t* bgra, const int width, const int height, const nx_cursor* cursor, const int at_x, const int at_y) {
    for (int cy = 0; cy < cursor->height; cy++) {
        const int y = at_y - cursor->hot_y + cy;
        if (y < 0 || y >= height) continue;
        for (int cx = 0; cx < cursor->width; cx++) {
            const int x = at_x - cursor->hot_x + cx;
            if (x < 0 || x >= width) continue;
            const uint8_t* from = cursor->rgba + ((size_t) cy * cursor->width + cx) * 4;
            uint8_t* to = bgra + ((size_t) y * width + x) * 4;
            const unsigned alpha = from[3];
            to[0] = (uint8_t) ((from[2] * alpha + to[0] * (255 - alpha)) / 255);
            to[1] = (uint8_t) ((from[1] * alpha + to[1] * (255 - alpha)) / 255);
            to[2] = (uint8_t) ((from[0] * alpha + to[2] * (255 - alpha)) / 255);
        }
    }
}

static void capture_passthrough(nx_stream* s, nx_mon* m, const bool pixels, nx_capture* out) {
    const uint64_t start = nx_now_us();
    if (!pixels && start - m->changed_us < CAPTURE_FRESH_US) return;

    pthread_mutex_lock(&s->state_lock);
    s->refresh_wanted = true;
    for (uint64_t now = start; s->refresh_wanted && !s->ended && now < start + CAPTURE_KEY_US; now = nx_now_us()) {
        pthread_mutex_unlock(&s->state_lock);
        mon_request_key(m);
        pthread_mutex_lock(&s->state_lock);
        const uint64_t retry = now + CAPTURE_KEY_RETRY_US;
        const struct timespec ts = { .tv_sec = (time_t) (retry / 1000000u), .tv_nsec = (long) (retry % 1000000u) * 1000 };
        if (s->refresh_wanted) nx_cond_timedwait_monotonic(&s->refreshed, &s->state_lock, &ts);
    }
    nx_buf* still = s->refresh_wanted || !pixels ? NULL : nx_buf_ref(s->still);
    const size_t size = s->still_size;
    pthread_mutex_unlock(&s->state_lock);
    if (!still) return;

    out->bgra = malloc((size_t) out->width * out->height * 4);
    if (out->bgra && !nx_openh264_decode(still->data + still->size - size, size, out->width, out->height, out->bgra)) {
        free(out->bgra);
        out->bgra = NULL;
        out->error = *nx_openh264_problem() ? nx_openh264_problem() : "The picture cannot be decoded";
    }
    nx_buf_unref(still);
}

bool nx_stream_capture(nx_stream* s, const int monitor, const bool pixels, const bool cursor, nx_capture* out) {
    memset(out, 0, sizeof(*out));
    if (monitor < 0 || monitor >= NX_MAX_MONITORS) return false;
    nx_mon* m = &s->mons[monitor];
    watch_for_engine(s, !s->source.passthrough);
    const uint64_t now = nx_now_us();

    pthread_mutex_lock(&m->fb_lock);
    out->width = m->width;
    out->height = m->height;
    out->idle_ms = m->changed_us && now > m->changed_us ? (uint32_t) ((now - m->changed_us) / 1000) : 0;
    if (pixels && m->bgra) {
        out->bgra = malloc((size_t) m->width * m->height * 4);
        if (out->bgra) memcpy(out->bgra, m->bgra, (size_t) m->width * m->height * 4);
    }
    pthread_mutex_unlock(&m->fb_lock);
    if (s->source.passthrough) capture_passthrough(s, m, pixels, out);

    pthread_mutex_lock(&s->state_lock);
    out->cursor_visible = s->cursor.width > 0 && s->cursor.height > 0;
    out->clipboard = s->clipboard ? strdup(s->clipboard) : NULL;
    if (out->bgra && cursor && out->cursor_visible)
        draw_cursor(out->bgra, out->width, out->height, &s->cursor, s->inject_x, s->inject_y);
    pthread_mutex_unlock(&s->state_lock);
    return out->width > 0 || !pixels;
}

void nx_stream_inject(nx_stream* s, const nx_input_event* event) {
    nx_buf* cursor = NULL;
    watch_for_engine(s, false);

    pthread_mutex_lock(&s->state_lock);
    const bool open = !s->ended && s->source_open
        && (event->type != NX_INPUT_BUTTON || event->button <= 2);
    if (open && event->type != NX_INPUT_KEY) {
        s->inject_x = event->x;
        s->inject_y = event->y;
        cursor = nx_msg_cursor_pos(event->monitor, event->x, event->y, true);
        for (int i = 0; i < s->viewer_count; i++) {
            nx_viewer* v = s->viewers[i];
            if (v->hello && v->monitor == event->monitor) nx_viewer_send(v, cursor, false);
        }
        nx_recorder_write(s->recorder, cursor);
    }
    pthread_mutex_unlock(&s->state_lock);
    nx_buf_unref(cursor);

    if (open && s->source.ops->input) s->source.ops->input(&s->source, event);
}

void nx_stream_inject_clipboard(nx_stream* s, const char* text, const size_t length) {
    pthread_mutex_lock(&s->state_lock);
    const bool open = !s->ended && s->source_open;
    pthread_mutex_unlock(&s->state_lock);
    if (open && length <= NX_CLIPBOARD_MAX && s->source.ops->clipboard) s->source.ops->clipboard(&s->source, text, length);
}

void nx_stream_inject_resize(nx_stream* s, const int monitor, int width, int height) {
    nx_monitor_layout layout;

    pthread_mutex_lock(&s->state_lock);
    const bool allowed = !s->ended && s->source_open && monitor >= 0 && monitor < max_monitors(s) && monitor <= s->layout.count;
    if (allowed) {
        if (width < NX_MIN_WIDTH) width = NX_MIN_WIDTH;
        if (height < NX_MIN_HEIGHT) height = NX_MIN_HEIGHT;
        if (width > NX_MAX_WIDTH) width = NX_MAX_WIDTH;
        if (height > NX_MAX_HEIGHT) height = NX_MAX_HEIGHT;
        s->layout.monitors[monitor].width = width & ~1;
        s->layout.monitors[monitor].height = height & ~1;
        if (s->layout.monitors[monitor].scale <= 0) s->layout.monitors[monitor].scale = 100;
        if (monitor == s->layout.count) s->layout.count++;
    }
    layout = s->layout;
    pthread_mutex_unlock(&s->state_lock);

    if (allowed && s->source.ops->resize) s->source.ops->resize(&s->source, &layout);
}

nx_stream* nx_stream_create(const nx_stream_config* config) {
    nx_stream* s = calloc(1, sizeof(*s));
    if (!s) return NULL;
    s->config = *config;
    snprintf(s->name, sizeof(s->name), "%s", config->name ? config->name : "?");
    snprintf(s->encoder_name, sizeof(s->encoder_name), "%s", config->encoder ? config->encoder : "");
    snprintf(s->record_path, sizeof(s->record_path), "%s", config->record_path ? config->record_path : "");
    s->config.record_path = s->record_path[0] ? s->record_path : NULL;
    s->config.name = s->name;
    s->config.encoder = s->encoder_name;
    s->logged_us = nx_now_us();
    pthread_mutex_init(&s->stats_lock, NULL);
    pthread_mutex_init(&s->audio_lock, NULL);
    nx_drive_init(&s->drive);
    pthread_cond_init(&s->drive_idle, NULL);

    for (int i = 0; i < NX_MAX_MONITORS; i++) {
        s->mons[i].stream = s;
        s->mons[i].index = i;
        pthread_mutex_init(&s->mons[i].fb_lock, NULL);
        nx_cond_init_monotonic(&s->mons[i].wake);
    }
    pthread_mutex_init(&s->state_lock, NULL);
    pthread_cond_init(&s->viewers_changed, NULL);
    nx_cond_init_monotonic(&s->refreshed);
    return s;
}

int nx_stream_open(nx_stream* s, const nx_source_ops* ops, const nx_params* params) {
    s->source.ops = ops;
    s->source.stream = s;
    s->opening = true;

    const int result = ops->open(&s->source, params);

    pthread_mutex_lock(&s->state_lock);
    s->opening = false;
    if (result != 0 && !s->error[0]) snprintf(s->error, sizeof(s->error), "Connection failed");
    s->source_open = result == 0;
    pthread_mutex_unlock(&s->state_lock);

    if (result != 0) {
        ops->close(&s->source);
        return -1;
    }

    if (s->config.record_path) {
        nx_recorder* recorder = nx_recorder_open(s->config.record_path);
        pthread_mutex_lock(&s->state_lock);
        s->recorder = recorder;
        nx_recorder_write(recorder, s->cursor_msg);
        nx_recorder_write(recorder, s->mons[0].config_msg);
        pthread_mutex_unlock(&s->state_lock);
        if (s->source.passthrough) mon_request_key(&s->mons[0]);
    }

    for (int i = 0; i < NX_MAX_MONITORS; i++) {
        if (pthread_create(&s->mons[i].encode_thread, NULL, encode_main, &s->mons[i]) != 0) {
            snprintf(s->error, sizeof(s->error), "Failed to start the encoder thread");
            return -1;
        }
        s->mons[i].encode_started = true;
    }
    return 0;
}

const char* nx_stream_error(const nx_stream* s) {
    return s->error;
}

void nx_stream_destroy(nx_stream* s) {
    if (!s) return;

    pthread_mutex_lock(&s->state_lock);
    s->closing = true;
    s->ended = true;
    for (int i = 0; i < s->viewer_count; i++) nx_viewer_shutdown(s->viewers[i]);
    while (s->viewer_count > 0) pthread_cond_wait(&s->viewers_changed, &s->state_lock);
    pthread_mutex_unlock(&s->state_lock);

    nx_stream_wake(s);
    for (int i = 0; i < NX_MAX_MONITORS; i++)
        if (s->mons[i].encode_started) pthread_join(s->mons[i].encode_thread, NULL);
    if (s->source_open) s->source.ops->close(&s->source);

    nx_buf_unref(s->cursor_msg);
    nx_buf_unref(s->still);
    free((void*) s->cursor.rgba);
    for (int i = 0; i < NX_STICKY_SLOTS; i++) nx_buf_unref(s->sticky[i]);
    for (int i = 0; i < NX_MAX_MONITORS; i++) {
        nx_mon* m = &s->mons[i];
        nx_buf_unref(m->config_msg);
        free_framebuffer(m);
        pthread_mutex_destroy(&m->fb_lock);
        pthread_cond_destroy(&m->wake);
    }
    free(s->clipboard);
    nx_audio_destroy(s->audio);
    nx_recorder_close(s->recorder);
    nx_drive_destroy(&s->drive);
    pthread_cond_destroy(&s->drive_idle);
    pthread_mutex_destroy(&s->audio_lock);
    pthread_mutex_destroy(&s->stats_lock);
    pthread_mutex_destroy(&s->state_lock);
    pthread_cond_destroy(&s->viewers_changed);
    pthread_cond_destroy(&s->refreshed);
    free(s);
}
