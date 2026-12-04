#include "source.h"
#include "keyboard.h"
#include "nexterm_io.h"
#include "platform.h"
#include "wire.h"

#include <freerdp/input.h>
#include <winpr/input.h>

#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>

#define HELPER "nexterm-moonlight"
#define MAX_MESSAGE (16u << 20)
#define FPS 60
#define BITS_PER_PIXEL_FRAME 0.16
#define MAX_SIDE 4096

enum { MSG_KEY, MSG_MOVE, MSG_POSITION, MSG_BUTTON, MSG_SCROLL, MSG_KEYFRAME, MSG_TEXT };
enum { MSG_VIDEO, MSG_AUDIO, MSG_ENDED };

typedef struct {
    nx_source* src;
    char request[16384];
    size_t request_size;
    int width, height;

    pthread_t thread;
    pthread_mutex_t lock;
    pthread_cond_t changed;
    int fd;
    bool open, ended, unwatched;
    atomic_bool stopping, restarting;
    bool pointer_locked;
    nx_rdp_keyboard* keyboard;
} moonlight_t;

static void add_param(moonlight_t* d, const char* key, const char* value) {
    if (!value || !*value) return;
    const int size = snprintf(d->request + d->request_size, sizeof(d->request) - d->request_size, "%s%c%s", key, 0, value) + 1;
    if (d->request_size + (size_t) size <= sizeof(d->request)) d->request_size += (size_t) size;
}

static void add_number(moonlight_t* d, const char* key, const int value) {
    char text[16];
    snprintf(text, sizeof(text), "%d", value);
    add_param(d, key, text);
}

static void send_locked(const moonlight_t* d, const uint8_t type, const int count, const int* numbers) {
    uint8_t body[9] = { type };
    for (int i = 0; i < count; i++) nx_put16(body + 1 + i * 2, (uint16_t) numbers[i]);
    if (d->fd >= 0) nexterm_send_frame(d->fd, body, 1 + (size_t) count * 2, NULL);
}

static void restart_locked(moonlight_t* d) {
    d->restarting = true;
    if (d->fd >= 0) nx_sock_shutdown(d->fd);
}

static intptr_t start_helper(moonlight_t* d, const int width, const int height, const int bitrate) {
    int pair[2];
    if (nx_socketpair(pair) != 0) return -1;

    const intptr_t helper = nx_helper_start(HELPER, pair[1]);
    nx_sock_close(pair[1]);

    const size_t base = d->request_size;
    add_number(d, "width", width);
    add_number(d, "height", height);
    add_number(d, "bitrate", bitrate / 1000);
    nexterm_send_frame(pair[0], (const uint8_t*) d->request, d->request_size, NULL);
    d->request_size = base;
    d->fd = pair[0];
    return helper;
}

static void* stream_main(void* arg) {
    moonlight_t* d = arg;
    do {
        pthread_mutex_lock(&d->lock);
        while (d->unwatched && !d->stopping) pthread_cond_wait(&d->changed, &d->lock);
        d->restarting = false;
        const int width = d->width, height = d->height, bitrate = (int) (width * height * FPS * BITS_PER_PIXEL_FRAME);
        const intptr_t helper = d->stopping ? -1 : start_helper(d, width, height, bitrate);
        const int fd = d->fd;
        pthread_mutex_unlock(&d->lock);

        uint32_t size = 0;
        uint8_t* body;
        while ((body = nexterm_read_frame(fd, MAX_MESSAGE, &size)) && body[0] != MSG_ENDED) {
            if (body[0] == MSG_AUDIO) nx_emit_audio_opus(d->src, body + 1, size - 1);
            if (body[0] == MSG_VIDEO && size > 2) {
                nx_emit_encoded(d->src, width, height, bitrate, body + 2, size - 2, body[1] != 0);
                pthread_mutex_lock(&d->lock);
                d->open = true;
                pthread_cond_broadcast(&d->changed);
                pthread_mutex_unlock(&d->lock);
            }
            free(body);
        }

        pthread_mutex_lock(&d->lock);
        d->fd = -1;
        pthread_mutex_unlock(&d->lock);
        if (fd >= 0) nx_sock_close(fd);
        if (helper > 0) nx_helper_wait(helper);
        const bool error = !body || body[1] != 0;
        if (!d->restarting && !d->stopping)
            nx_emit_event(d->src, &(nx_event) {
                .type = error ? NX_EVENT_ERROR : NX_EVENT_CLOSED, .message = body ? (const char*) body + 2 : HELPER " stopped unexpectedly",
                .code = error ? NX_STATUS_UPSTREAM_ERROR : NX_STATUS_SESSION_CLOSED,
            });
        free(body);
    } while (d->restarting && !d->stopping);

    pthread_mutex_lock(&d->lock);
    d->ended = true;
    pthread_cond_broadcast(&d->changed);
    pthread_mutex_unlock(&d->lock);
    return NULL;
}

static void moonlight_resize(nx_source* src, const nx_monitor_layout* layout) {
    moonlight_t* d = src->data;
    const int width = layout->monitors[0].width, height = layout->monitors[0].height;
    if (width * 9 != height * 16 || width > MAX_SIDE) return;
    pthread_mutex_lock(&d->lock);
    if (height != d->height) {
        d->width = width;
        d->height = height;
        restart_locked(d);
    }
    pthread_mutex_unlock(&d->lock);
}

static void moonlight_unwatched(nx_source* src) {
    moonlight_t* d = src->data;
    pthread_mutex_lock(&d->lock);
    d->unwatched = true;
    restart_locked(d);
    pthread_mutex_unlock(&d->lock);
}

static void moonlight_request_keyframe(nx_source* src) {
    moonlight_t* d = src->data;
    pthread_mutex_lock(&d->lock);
    d->unwatched = false;
    pthread_cond_broadcast(&d->changed);
    send_locked(d, MSG_KEYFRAME, 0, NULL);
    pthread_mutex_unlock(&d->lock);
}

static void send_key(void* data, const int scancode, const int flags, const int pressed) {
    const DWORD code = (DWORD) scancode | (flags & KBD_FLAGS_EXTENDED ? KBDEXT : 0);
    const int key = (int) GetVirtualKeyCodeFromVirtualScanCode(code, WINPR_KBD_TYPE_IBM_ENHANCED) & 0xff;
    if (key && key != VK_NONE) send_locked(data, MSG_KEY, 2, (int[]) { key, pressed });
}

static void send_text(void* data, const int codepoint) {
    send_locked(data, MSG_TEXT, 2, (int[]) { codepoint & 0xffff, codepoint >> 16 });
}

static void send_locks(void* data, const UINT32 flags) {
    (void) data;
    (void) flags;
}

static const nx_rdp_keyboard_sink KEYBOARD_SINK = { .key = send_key, .unicode = send_text, .synchronize = send_locks };

static void moonlight_input(nx_source* src, const nx_input_event* event) {
    moonlight_t* d = src->data;
    pthread_mutex_lock(&d->lock);
    if (event->type == NX_INPUT_KEY) {
        if (event->scancode) send_key(d, event->scancode & 0x7f, event->scancode & 0x80 ? KBD_FLAGS_EXTENDED : 0, event->pressed);
        else nx_rdp_keyboard_update_keysym(d->keyboard, (int) event->keysym, event->pressed, NX_RDP_KEY_SOURCE_CLIENT);
    } else {
        if (event->type == NX_INPUT_POINTER) d->pointer_locked = event->relative;
        if (event->relative) send_locked(d, MSG_MOVE, 2, (int[]) { event->x, event->y });
        else if (!d->pointer_locked) send_locked(d, MSG_POSITION, 4, (int[]) { event->x, event->y, d->width, d->height });
        if (event->wheel_x || event->wheel_y) send_locked(d, MSG_SCROLL, 2, (int[]) { -event->wheel_y, event->wheel_x });
        if (event->type == NX_INPUT_BUTTON) send_locked(d, MSG_BUTTON, 2, (int[]) { event->button + 1, event->pressed });
    }
    pthread_mutex_unlock(&d->lock);
}

static void moonlight_close(nx_source* src) {
    moonlight_t* d = src->data;
    if (!d) return;
    pthread_mutex_lock(&d->lock);
    d->stopping = true;
    if (d->fd >= 0) nx_sock_shutdown(d->fd);
    pthread_cond_broadcast(&d->changed);
    pthread_mutex_unlock(&d->lock);
    pthread_join(d->thread, NULL);
    pthread_mutex_destroy(&d->lock);
    pthread_cond_destroy(&d->changed);
    nx_rdp_keyboard_free(d->keyboard);
    free(d);
    src->data = NULL;
}

static int moonlight_open(nx_source* src, const nx_params* params) {
    moonlight_t* d = calloc(1, sizeof(*d));
    if (!d) return -1;
    d->src = src;
    d->fd = -1;
    d->width = 1920;
    d->height = 1080;
    pthread_mutex_init(&d->lock, NULL);
    pthread_cond_init(&d->changed, NULL);
    const char* layout = nx_param(params, "server-layout");
    const nx_rdp_keymap* keymap = nx_rdp_keymap_find(layout ? layout : NX_RDP_DEFAULT_KEYMAP);
    d->keyboard = nx_rdp_keyboard_alloc(&KEYBOARD_SINK, d, keymap ? keymap : nx_rdp_keymap_find(NX_RDP_DEFAULT_KEYMAP));

    add_param(d, "host", params->host);
    add_number(d, "port", params->port);
    for (const char** key = (const char*[]) { "client_cert", "client_key", "server_cert", "app", NULL }; *key; key++)
        add_param(d, *key, nx_param(params, *key));
    add_number(d, "fps", FPS);

    if (!d->keyboard || pthread_create(&d->thread, NULL, stream_main, d) != 0) {
        nx_rdp_keyboard_free(d->keyboard);
        free(d);
        return -1;
    }
    src->data = d;
    src->max_monitors = 1;
    src->passthrough = true;

    pthread_mutex_lock(&d->lock);
    while (!d->open && !d->ended) pthread_cond_wait(&d->changed, &d->lock);
    pthread_mutex_unlock(&d->lock);
    if (!d->open) return -1;
    nx_emit_monitors(src, 1);
    nx_emit_cursor(src, &(nx_cursor) { 0 });
    return 0;
}

const nx_source_ops nx_source_moonlight = {
    .name = "moonlight",
    .open = moonlight_open,
    .close = moonlight_close,
    .input = moonlight_input,
    .resize = moonlight_resize,
    .request_keyframe = moonlight_request_keyframe,
    .unwatched = moonlight_unwatched,
};
