#include "source.h"
#include "nexterm_io.h"
#include "platform.h"

#include <libyuv.h>
#include <vpx/vp8dx.h>
#include <vpx/vpx_decoder.h>

#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define HELPER "nexterm-rustdesk"
#define MAX_MESSAGE (64u << 20)

enum { MSG_INPUT, MSG_CLIPBOARD };
enum { MSG_READY, MSG_VIDEO, MSG_AUDIO, MSG_CURSOR, MSG_TEXT, MSG_ENDED };

typedef struct {
    nx_source* src;
    int fd;
    intptr_t helper;
    pthread_t thread;
    bool started;
    atomic_bool stopping;
    pthread_mutex_t lock;
    vpx_codec_ctx_t codec;
    uint8_t* bgra;
} rustdesk_t;

static void show_video(rustdesk_t* d, const uint8_t* data, const uint32_t size) {
    vpx_codec_iter_t iter = NULL;
    vpx_codec_decode(&d->codec, data, size, NULL, 0);
    for (vpx_image_t* image; (image = vpx_codec_get_frame(&d->codec, &iter));) {
        const int width = (int) image->d_w, height = (int) image->d_h;
        d->bgra = realloc(d->bgra, (size_t) width * height * 4);
        (image->fmt == VPX_IMG_FMT_I444 ? I444ToARGB : I420ToARGB)(
            image->planes[0], image->stride[0], image->planes[1], image->stride[1], image->planes[2], image->stride[2],
            d->bgra, width * 4, width, height);
        nx_emit_frame(d->src, 0, d->bgra, (size_t) width * 4, width, height, NULL, 0);
    }
}

static void show_cursor(rustdesk_t* d, const uint8_t* data, const uint32_t size) {
    int head[4];
    if (size < sizeof(head)) return;
    memcpy(head, data, sizeof(head));
    if ((size_t) head[0] * head[1] * 4 != size - sizeof(head)) return;
    nx_emit_cursor(d->src, &(nx_cursor) { .width = head[0], .height = head[1], .hot_x = head[2], .hot_y = head[3], .rgba = data + sizeof(head) });
}

static void end_session(rustdesk_t* d, const uint8_t* body) {
    if (!d->stopping)
        nx_emit_event(d->src, &(nx_event) { .type = NX_EVENT_ERROR, .code = NX_STATUS_UPSTREAM_ERROR,
                                            .message = body ? (const char*) body + 1 : HELPER " stopped unexpectedly" });
}

static void* stream_main(void* arg) {
    rustdesk_t* d = arg;
    uint32_t size = 0;
    uint8_t* body;
    for (; (body = nexterm_read_frame(d->fd, MAX_MESSAGE, &size)) && body[0] != MSG_ENDED; free(body)) {
        if (body[0] == MSG_VIDEO) show_video(d, body + 1, size - 1);
        if (body[0] == MSG_AUDIO) nx_emit_audio_opus(d->src, body + 1, size - 1);
        if (body[0] == MSG_CURSOR) show_cursor(d, body + 1, size - 1);
        if (body[0] == MSG_TEXT && size <= NX_CLIPBOARD_MAX) nx_emit_clipboard(d->src, (const char*) body + 1, size - 1);
    }
    end_session(d, body);
    free(body);
    return NULL;
}

static void send_message(rustdesk_t* d, const uint8_t type, const void* data, const size_t size) {
    uint8_t* body = malloc(size + 1);
    body[0] = type;
    memcpy(body + 1, data, size);
    nexterm_send_frame(d->fd, body, size + 1, &d->lock);
    free(body);
}

static int rustdesk_open(nx_source* src, const nx_params* params) {
    rustdesk_t* d = calloc(1, sizeof(*d));
    int pair[2];
    if (!d || nx_socketpair(pair) != 0) {
        free(d);
        return -1;
    }
    d->src = src;
    d->fd = pair[0];
    src->data = d;
    pthread_mutex_init(&d->lock, NULL);
    vpx_codec_dec_init(&d->codec, vpx_codec_vp9_dx(), &(vpx_codec_dec_cfg_t) { .threads = 4 }, 0);
    d->helper = nx_helper_start(HELPER, pair[1]);
    nx_sock_close(pair[1]);

    char request[2048];
    const int size = snprintf(request, sizeof(request), "%s%c%u%c%s%c%s%c%s", params->host, 0, params->port, 0,
                              nx_param(params, "id"), 0, nx_param(params, "key"), 0, nx_param(params, "password"));
    nexterm_send_frame(d->fd, (const uint8_t*) request, (size_t) size + 1, &d->lock);

    uint32_t length;
    uint8_t* body = nexterm_read_frame(d->fd, MAX_MESSAGE, &length);
    const bool ready = body && body[0] == MSG_READY;
    if (!ready) end_session(d, body);
    free(body);
    d->started = ready && pthread_create(&d->thread, NULL, stream_main, d) == 0;
    return d->started ? 0 : -1;
}

static void rustdesk_close(nx_source* src) {
    rustdesk_t* d = src->data;
    if (!d) return;
    d->stopping = true;
    nx_sock_shutdown(d->fd);
    if (d->started) pthread_join(d->thread, NULL);
    if (d->helper > 0) nx_helper_wait(d->helper);
    nx_sock_close(d->fd);
    vpx_codec_destroy(&d->codec);
    pthread_mutex_destroy(&d->lock);
    free(d->bgra);
    free(d);
    src->data = NULL;
}

static void rustdesk_input(nx_source* src, const nx_input_event* event) {
    send_message(src->data, MSG_INPUT, event, sizeof(*event));
}

static void rustdesk_clipboard(nx_source* src, const char* text, const size_t length) {
    send_message(src->data, MSG_CLIPBOARD, text, length);
}

const nx_source_ops nx_source_rustdesk = {
    .name = "rustdesk",
    .open = rustdesk_open,
    .close = rustdesk_close,
    .input = rustdesk_input,
    .clipboard = rustdesk_clipboard,
};
