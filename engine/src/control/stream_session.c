#include "platform.h"
#include "stream_session.h"
#include "control_plane.h"
#include "log.h"
#include "web.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

extern nexterm_session_manager_t g_session_manager;

#define ACTIVITY_INTERVAL_MS 1000
#define RECORDING_MIN_BYTES 1024

typedef struct {
    nexterm_session_t* session;
    nexterm_control_plane_t* cp;
    nx_stream* stream;
    pthread_mutex_t lock;
    pthread_cond_t cond;
    bool ended;
    char end_reason[256];
    int users;
    bool closing;
    char capture_display[16];
} stream_session_t;

static const char* session_param(void* user, const char* key) {
    return nexterm_session_get_param(user, key);
}

static const char* web_param(void* user, const char* key) {
    const stream_session_t* ctx = user;
    if (!strcmp(key, "capture-display")) return ctx->capture_display[0] ? ctx->capture_display : NULL;
    return nexterm_session_get_param(ctx->session, key);
}

static void on_end(void* user, const char* reason) {
    stream_session_t* ctx = user;
    pthread_mutex_lock(&ctx->lock);
    if (!ctx->ended) {
        ctx->ended = true;
        snprintf(ctx->end_reason, sizeof(ctx->end_reason), "%s", reason && *reason ? reason : "session ended");
    }
    pthread_cond_signal(&ctx->cond);
    pthread_mutex_unlock(&ctx->lock);
}

static void stream_release(stream_session_t* ctx) {
    pthread_mutex_lock(&ctx->lock);
    ctx->users--;
    pthread_cond_broadcast(&ctx->cond);
    pthread_mutex_unlock(&ctx->lock);
}

static void on_browser_command(void* user, const char* command) {
    stream_session_t* ctx = user;
    pthread_mutex_lock(&ctx->lock);
    const bool open = !ctx->closing;
    if (open) ctx->users++;
    pthread_mutex_unlock(&ctx->lock);
    if (!open) return;

    LOG_DEBUG("Stream session %s: browser command '%.60s'", ctx->session->session_id, command);
    if (nexterm_web_command(ctx->session, command) != 0)
        LOG_WARN("Stream session %s: browser command rejected", ctx->session->session_id);
    stream_release(ctx);
}

static void on_browser_event(void* user, const char* json, const int sticky_slot) {
    const stream_session_t* ctx = user;
    nx_stream_browser_event(ctx->stream, json, sticky_slot);
}

static void report_activity(const stream_session_t* ctx) {
    nx_viewer_activity viewers[NX_MAX_VIEWERS];
    const int count = nx_stream_activity(ctx->stream, viewers, NX_MAX_VIEWERS);
    if (count < 0) return;

    nexterm_cp_viewer_activity_t entries[NX_MAX_VIEWERS];
    for (int i = 0; i < count; i++)
        entries[i] = (nexterm_cp_viewer_activity_t) {
            .viewer_id = viewers[i].id, .typing = viewers[i].typing, .input = viewers[i].input, .active = viewers[i].active,
        };
    nexterm_cp_send_session_activity(ctx->cp, ctx->session->session_id, entries, (size_t) count);
}

static void* stream_session_thread(void* arg) {
    stream_session_t* ctx = arg;
    nexterm_session_t* session = ctx->session;
    nexterm_control_plane_t* cp = ctx->cp;
    char sid[MAX_SESSION_ID_LEN];
    snprintf(sid, sizeof(sid), "%s", session->session_id);

    nx_params params = { .host = session->host, .port = session->port, .get = session_param, .user = session };
    const nx_source_ops* ops = session->type == SESSION_TYPE_DEMO ? &nx_source_demo
        : session->type == SESSION_TYPE_RDP ? &nx_source_rdp
        : session->type == SESSION_TYPE_MOONLIGHT ? &nx_source_moonlight
        : session->type == SESSION_TYPE_RUSTDESK ? &nx_source_rustdesk
        : &nx_source_vnc;
    const bool web = session->type == SESSION_TYPE_WEB;

    if (web) {
        uint16_t vnc_port = 0;
        if (nexterm_web_prepare(session, cp, &vnc_port) != 0) goto finish;
        params.host = "127.0.0.1";
        params.port = vnc_port;
        snprintf(ctx->capture_display, sizeof(ctx->capture_display), ":%u", (unsigned) (vnc_port - 5900));
        params.get = web_param;
        params.user = ctx;
    }

    char record_path[512] = "";
    const char* recording = nexterm_session_get_param(session, "recording");
    if (recording && !strcmp(recording, "true")) {
        char dir[400];
        snprintf(dir, sizeof(dir), "%s/nexterm-recordings", nx_temp_dir());
        nx_mkdir_private(dir);
        snprintf(record_path, sizeof(record_path), "%s/%s.nxrec", dir, sid);
    }

    nx_stream_config config = {
        .name = sid,
        .record_path = record_path[0] ? record_path : NULL,
        .encoder = nexterm_session_get_param(session, "encoder"),
        .on_end = on_end,
        .on_browser_command = web ? on_browser_command : NULL,
        .user = ctx,
    };
    ctx->stream = nx_stream_create(&config);
    if (!ctx->stream || nx_stream_open(ctx->stream, ops, &params) != 0) {
        const char* error = ctx->stream ? nx_stream_error(ctx->stream) : "Out of memory";
        LOG_WARN("Stream session %s failed to open: %s", sid, error);
        nexterm_cp_send_session_result(cp, sid, false, error, NULL);
        nexterm_web_teardown(session);
        nx_stream_destroy(ctx->stream);
        if (record_path[0]) unlink(record_path);
        goto finish;
    }

    nexterm_sm_lock(&g_session_manager);
    session->stream_ctx = ctx;
    nexterm_session_advance(session, SESSION_STATE_CONNECTING, SESSION_STATE_ACTIVE);
    nexterm_sm_unlock(&g_session_manager);

    if (web) nexterm_web_attach_sink(session, on_browser_event, ctx);
    nexterm_cp_send_session_result(cp, sid, true, NULL, "stream");
    LOG_DEBUG("Stream session %s active (%s)", sid, ops->name);

    pthread_mutex_lock(&ctx->lock);
    while (!ctx->ended && session->state == SESSION_STATE_ACTIVE) {
        struct timespec deadline;
        clock_gettime(CLOCK_REALTIME, &deadline);
        deadline.tv_nsec += ACTIVITY_INTERVAL_MS * 1000000L;
        if (deadline.tv_nsec >= 1000000000L) { deadline.tv_nsec -= 1000000000L; deadline.tv_sec++; }
        pthread_cond_timedwait(&ctx->cond, &ctx->lock, &deadline);
        pthread_mutex_unlock(&ctx->lock);
        report_activity(ctx);
        pthread_mutex_lock(&ctx->lock);
    }
    const char* reason = ctx->ended ? ctx->end_reason : "session ended";
    pthread_mutex_unlock(&ctx->lock);

    LOG_DEBUG("Stream session %s ending: %s", sid, reason);

    nexterm_sm_lock(&g_session_manager);
    session->stream_ctx = NULL;
    nexterm_sm_unlock(&g_session_manager);

    pthread_mutex_lock(&ctx->lock);
    ctx->closing = true;
    while (ctx->users > 0) pthread_cond_wait(&ctx->cond, &ctx->lock);
    pthread_mutex_unlock(&ctx->lock);

    nx_stream_notify_closed(ctx->stream, reason);
    nexterm_web_teardown(session);
    nx_stream_destroy(ctx->stream);

    struct stat recorded;
    if (record_path[0] && stat(record_path, &recorded) == 0) {
        if (recorded.st_size < RECORDING_MIN_BYTES || nexterm_cp_upload_recording(cp, sid, record_path) != 0) unlink(record_path);
    }
    nexterm_cp_send_session_closed(cp, sid, reason);

finish:
    nexterm_sm_finish(&g_session_manager, sid);
    pthread_mutex_destroy(&ctx->lock);
    pthread_cond_destroy(&ctx->cond);
    free(ctx);
    return NULL;
}

int nexterm_stream_session_start(nexterm_session_t* session, nexterm_control_plane_t* cp) {
    stream_session_t* ctx = calloc(1, sizeof(*ctx));
    if (!ctx) return -1;
    ctx->session = session;
    ctx->cp = cp;
    pthread_mutex_init(&ctx->lock, NULL);
    pthread_cond_init(&ctx->cond, NULL);

    session->state = SESSION_STATE_CONNECTING;
    session->thread_active = true;
    if (pthread_create(&session->thread, NULL, stream_session_thread, ctx) != 0) {
        LOG_ERROR("Failed to create thread for stream session %s", session->session_id);
        pthread_mutex_destroy(&ctx->lock);
        pthread_cond_destroy(&ctx->cond);
        free(ctx);
        return -1;
    }
    pthread_detach(session->thread);
    return 0;
}

static nx_stream* stream_acquire(const char* session_id, stream_session_t** ctx_out) {
    nexterm_sm_lock(&g_session_manager);
    const nexterm_session_t* session = nexterm_sm_find_locked(&g_session_manager, session_id);
    stream_session_t* ctx = session ? session->stream_ctx : NULL;
    if (ctx) {
        pthread_mutex_lock(&ctx->lock);
        ctx->users++;
        pthread_mutex_unlock(&ctx->lock);
    }
    nexterm_sm_unlock(&g_session_manager);
    *ctx_out = ctx;
    return ctx ? ctx->stream : NULL;
}

bool nexterm_stream_session_capture(const char* session_id, const int monitor, const bool pixels, const bool cursor, nx_capture* out) {
    stream_session_t* ctx;
    nx_stream* stream = stream_acquire(session_id, &ctx);
    if (!stream) return false;
    const bool found = nx_stream_capture(stream, monitor, pixels, cursor, out);
    stream_release(ctx);
    return found;
}

bool nexterm_stream_session_inject(const char* session_id, const nx_input_event* events, const size_t count,
                                   const char* clipboard, const int resize_monitor, const int resize_width, const int resize_height) {
    stream_session_t* ctx;
    nx_stream* stream = stream_acquire(session_id, &ctx);
    if (!stream) return false;

    if (resize_width > 0 && resize_height > 0) nx_stream_inject_resize(stream, resize_monitor, resize_width, resize_height);
    if (clipboard) nx_stream_inject_clipboard(stream, clipboard, strlen(clipboard));
    for (size_t i = 0; i < count; i++) nx_stream_inject(stream, &events[i]);

    stream_release(ctx);
    return true;
}

void nexterm_stream_session_wake(const nexterm_session_t* session) {
    stream_session_t* ctx = session->stream_ctx;
    if (!ctx) return;
    pthread_mutex_lock(&ctx->lock);
    pthread_cond_signal(&ctx->cond);
    pthread_mutex_unlock(&ctx->lock);
}

int nexterm_stream_session_attach(const char* session_id, const nexterm_control_plane_t* cp,
                                  const char* viewer_id, const bool can_write, const int monitor, const bool is_owner) {
    nx_viewer_info info = { .can_write = can_write, .is_owner = is_owner, .monitor = monitor };
    snprintf(info.id, sizeof(info.id), "%s", viewer_id);

    nexterm_sm_lock(&g_session_manager);
    const nexterm_session_t* session = nexterm_sm_find_locked(&g_session_manager, session_id);
    stream_session_t* ctx = session ? session->stream_ctx : NULL;
    const bool known = ctx && nx_stream_update_viewer(ctx->stream, &info);
    nexterm_sm_unlock(&g_session_manager);

    if (!ctx) {
        LOG_WARN("ViewerAttach: no stream session %s", session_id);
        return -1;
    }
    if (known) return 0;

    const int fd = nexterm_cp_open_viewer_connection(cp, session_id, viewer_id);
    if (fd < 0) return -1;

    nexterm_sm_lock(&g_session_manager);
    session = nexterm_sm_find_locked(&g_session_manager, session_id);
    ctx = session ? session->stream_ctx : NULL;
    const int result = ctx ? nx_stream_attach(ctx->stream, fd, &info) : -1;
    nexterm_sm_unlock(&g_session_manager);

    if (!ctx) nx_sock_close(fd);
    return result;
}
