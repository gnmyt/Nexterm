#include "rdp.h"
#include "log.h"
#include "trust.h"

#include <freerdp/channels/cliprdr.h>
#include <freerdp/client/channels.h>
#include <freerdp/client/rdpgfx.h>
#include <freerdp/gdi/gfx.h>
#include <winpr/synch.h>
#include <winpr/sysinfo.h>
#include <winpr/wlog.h>

#include <openssl/pem.h>
#include <openssl/sha.h>
#include <openssl/x509.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define DEFAULT_WIDTH 1280
#define DEFAULT_HEIGHT 720
#define NATIVE_DPI 96
#define MIN_SCALE 100
#define MAX_SCALE 500
#define DISP_MIN_SIZE 200
#define DISP_MAX_SIZE 8192
#define DISP_UPDATE_INTERVAL_MS 500
#define WAIT_INTERVAL_MS 100
#define EVENT_DRAIN_LIMIT 64
#define FRAME_TIMEOUT_MS 100
#define PAINT_QUIET_MS 2
#define PAINT_LATEST_MS 25
#define WHEEL_NOTCH 120
#define MAX_HANDLES 64

static const char* param_or(const nx_params* params, const char* key, const char* fallback) {
    const char* value = nx_param(params, key);
    return value && *value ? value : fallback;
}

static bool param_bool(const nx_params* params, const char* key) {
    const char* value = nx_param(params, key);
    return value && !strcmp(value, "true");
}

static int param_int(const nx_params* params, const char* key, const int fallback) {
    const char* value = nx_param(params, key);
    return value && *value ? (int) strtol(value, NULL, 10) : fallback;
}

static int clamp(const int value, const int low, const int high) {
    return value < low ? low : value > high ? high : value;
}

static BOOL wlog_message(const wLogMessage* message) {
    LOG_DEBUG("[freerdp] %.1900s", message->TextString);
    return TRUE;
}

static pthread_once_t g_process_once = PTHREAD_ONCE_INIT;

static void process_init(void) {
    wLogCallbacks callbacks = { .message = wlog_message };
    wLog* root = WLog_GetRoot();
    WLog_SetLogAppenderType(root, WLOG_APPENDER_CALLBACK);
    WLog_ConfigureAppender(WLog_GetLogAppender(root), "callbacks", &callbacks);
}

static const char* connect_error(const freerdp* instance) {
    switch (freerdp_get_last_error(instance->context)) {
        case FREERDP_ERROR_NONE:
            return "Disconnected.";

        case FREERDP_ERROR_CONNECT_ACCOUNT_EXPIRED:
        case FREERDP_ERROR_CONNECT_PASSWORD_MUST_CHANGE:
        case FREERDP_ERROR_CONNECT_PASSWORD_CERTAINLY_EXPIRED:
        case FREERDP_ERROR_CONNECT_PASSWORD_EXPIRED:
        case FREERDP_ERROR_SERVER_FRESH_CREDENTIALS_REQUIRED:
            return "Credentials expired.";

        case FREERDP_ERROR_SECURITY_NEGO_CONNECT_FAILED:
            return "Security negotiation failed (wrong security type?)";

        case FREERDP_ERROR_CONNECT_ACCESS_DENIED:
        case FREERDP_ERROR_CONNECT_ACCOUNT_DISABLED:
        case FREERDP_ERROR_CONNECT_ACCOUNT_LOCKED_OUT:
        case FREERDP_ERROR_CONNECT_ACCOUNT_RESTRICTION:
        case FREERDP_ERROR_CONNECT_LOGON_TYPE_NOT_GRANTED:
        case FREERDP_ERROR_CONNECT_CLIENT_REVOKED:
        case FREERDP_ERROR_INSUFFICIENT_PRIVILEGES:
        case FREERDP_ERROR_SERVER_DENIED_CONNECTION:
        case FREERDP_ERROR_SERVER_INSUFFICIENT_PRIVILEGES:
            return "Access denied by server (account locked/disabled?)";

        case FREERDP_ERROR_CONNECT_NO_OR_MISSING_CREDENTIALS:
        case FREERDP_ERROR_CONNECT_LOGON_FAILURE:
        case FREERDP_ERROR_CONNECT_WRONG_PASSWORD:
        case FREERDP_ERROR_AUTHENTICATION_FAILED:
            return "Authentication failure (invalid credentials?)";

        case FREERDP_ERROR_TLS_CONNECT_FAILED:
            return "SSL/TLS connection failed (untrusted/self-signed certificate?)";

        case FREERDP_ERROR_DNS_ERROR:
        case FREERDP_ERROR_DNS_NAME_NOT_FOUND:
            return "DNS lookup failed (incorrect hostname?)";

        case FREERDP_ERROR_CONNECT_TRANSPORT_FAILED:
            return "Server refused connection (wrong security type?)";

        case FREERDP_ERROR_CONNECT_CANCELLED:
        case FREERDP_ERROR_CONNECT_FAILED:
        case FREERDP_ERROR_CONNECT_KDC_UNREACHABLE:
        case FREERDP_ERROR_MCS_CONNECT_INITIAL_ERROR:
            return "Connection failed (server unreachable?)";

        default:
            return "Upstream error.";
    }
}

static const char* disconnect_reason(freerdp* instance, int* code) {
    *code = NX_STATUS_SESSION_CLOSED;
    switch (freerdp_error_info(instance)) {
        case 0x0:
            *code = freerdp_get_last_error(instance->context) == FREERDP_ERROR_NONE ? NX_STATUS_SESSION_CLOSED : NX_STATUS_UPSTREAM_ERROR;
            return connect_error(instance);
        case 0x1: return "Forcibly disconnected.";
        case 0x2: return "Logged off.";
        case 0x3: *code = NX_STATUS_SESSION_TIMEOUT; return "Idle session time limit exceeded.";
        case 0x4: return "Active session time limit exceeded.";
        case 0x5: *code = NX_STATUS_SESSION_CONFLICT; return "Disconnected by other connection.";
        case 0x6:
        case 0x7: *code = NX_STATUS_UPSTREAM_UNAVAILABLE; return "Server refused connection.";
        case 0x9: *code = NX_STATUS_CLIENT_FORBIDDEN; return "Insufficient privileges.";
        case 0xA: *code = NX_STATUS_CLIENT_FORBIDDEN; return "Credentials expired.";
        case 0xB: return "Manually disconnected.";
        case 0xC: return "Manually logged off.";
        default:  *code = NX_STATUS_UPSTREAM_ERROR; return "Upstream error.";
    }
}

static bool fingerprint_is_trusted(const char* trusted, const char* fingerprint) {
    if (!trusted || !fingerprint || !*fingerprint) return false;
    const size_t length = strlen(fingerprint);

    for (const char* current = trusted; *current;) {
        const char* end = strchr(current, ',');
        const size_t entry_length = end ? (size_t) (end - current) : strlen(current);

        if (entry_length >= length
                && strncasecmp(current + entry_length - length, fingerprint, length) == 0
                && (entry_length == length || current[entry_length - length - 1] == ':'))
            return true;

        if (!end) break;
        current = end + 1;
    }
    return false;
}

static int verify_certificate(freerdp* instance, const BYTE* data, const size_t length,
                              const char* hostname, const UINT16 port, const DWORD flags) {
    rdp_t* rdp = ((rdp_context*) instance->context)->rdp;
    (void) flags;

    if (rdp->ignore_cert) return 2;

    BIO* bio = BIO_new_mem_buf(data, (int) length);
    X509* cert = bio ? PEM_read_bio_X509(bio, NULL, NULL, NULL) : NULL;
    unsigned char* der = NULL;
    const int der_len = cert ? i2d_X509(cert, &der) : 0;
    int result = 0;

    if (der_len > 0) {
        unsigned char digest[SHA256_DIGEST_LENGTH];
        char fingerprint[SHA256_DIGEST_LENGTH * 3 + 1];
        SHA256(der, (size_t) der_len, digest);
        for (size_t i = 0; i < sizeof(digest); i++)
            snprintf(fingerprint + i * 3, 4, i + 1 < sizeof(digest) ? "%02X:" : "%02X", digest[i]);

        if (fingerprint_is_trusted(rdp->cert_fingerprints, fingerprint)) {
            result = 2;
        } else {
            nexterm_trust_reject(NEXTERM_TRUST_KIND_TLS, hostname ? hostname : rdp->host,
                                 port ? port : rdp->port, "", fingerprint, der, (size_t) der_len);
            rdp->cert_rejected = true;
        }
    }

    OPENSSL_free(der);
    X509_free(cert);
    BIO_free(bio);
    return result;
}

static void add_dirty(rdp_t* rdp, const int x, const int y, const int w, const int h) {
    if (w > 0 && h > 0) {
        rdp->painted_ms = GetTickCount64();
        if (!rdp->unflushed_ms) rdp->unflushed_ms = rdp->painted_ms;
    }
    if (rdp->dirty_all || w <= 0 || h <= 0) return;
    if (rdp->dirty_count == NX_MAX_DIRTY_RECTS) {
        rdp->dirty_all = true;
        return;
    }
    rdp->dirty[rdp->dirty_count++] = (nx_rect) { x, y, w, h };
}

static int monitor_rects(const rdp_t* rdp, const rdpGdi* gdi, nx_rect* rects) {
    const nx_monitor_layout* layout = &rdp->applied;
    int left = 0, tallest = 0;
    for (int i = 0; i < layout->count; i++) {
        rects[i] = (nx_rect) { left, 0, layout->monitors[i].width, layout->monitors[i].height };
        left += layout->monitors[i].width;
        if (layout->monitors[i].height > tallest) tallest = layout->monitors[i].height;
    }
    if (layout->count > 1 && left == gdi->width && tallest == gdi->height) return layout->count;

    rects[0] = (nx_rect) { 0, 0, gdi->width, gdi->height };
    return 1;
}

static void flush_frame_locked(rdp_t* rdp) {
    rdpGdi* gdi = rdp->instance->context->gdi;
    if (!rdp->dirty_all && !rdp->dirty_count) return;
    if (!gdi || !gdi->primary_buffer || gdi->width <= 0 || gdi->height <= 0) return;

    nx_rect rects[NX_MAX_MONITORS];
    const int count = monitor_rects(rdp, gdi, rects);
    const bool all = rdp->dirty_all || count != rdp->shown_monitors;

    for (int i = 0; i < count; i++) {
        const nx_rect* m = &rects[i];
        const uint8_t* origin = gdi->primary_buffer + (size_t) m->y * gdi->stride + (size_t) m->x * 4;
        nx_rect dirty[NX_MAX_DIRTY_RECTS];
        int dirty_count = 0;

        for (int d = 0; !all && d < rdp->dirty_count; d++) {
            const nx_rect r = rdp->dirty[d];
            const int x0 = r.x > m->x ? r.x : m->x, y0 = r.y > m->y ? r.y : m->y;
            const int x1 = r.x + r.w < m->x + m->w ? r.x + r.w : m->x + m->w;
            const int y1 = r.y + r.h < m->y + m->h ? r.y + r.h : m->y + m->h;
            if (x1 > x0 && y1 > y0) dirty[dirty_count++] = (nx_rect) { x0 - m->x, y0 - m->y, x1 - x0, y1 - y0 };
        }
        if (all || dirty_count)
            nx_emit_frame(rdp->src, i, origin, gdi->stride, m->w, m->h, all ? NULL : dirty, dirty_count);
    }

    if (count != rdp->shown_monitors) {
        nx_emit_monitors(rdp->src, count);
        rdp->shown_monitors = count;
    }
    rdp->dirty_all = false;
    rdp->dirty_count = 0;
    rdp->unflushed_ms = 0;
}

static void flush_frame(rdp_t* rdp) {
    rdpUpdate* update = rdp->instance->context->update;
    rdp_update_lock(update);
    flush_frame_locked(rdp);
    rdp_update_unlock(update);
}

static BOOL begin_paint(rdpContext* context) {
    const HGDI_WND hwnd = context->gdi->primary->hdc->hwnd;
    hwnd->invalid->null = TRUE;
    hwnd->ninvalid = 0;
    return TRUE;
}

static BOOL end_paint(rdpContext* context) {
    rdp_t* rdp = ((rdp_context*) context)->rdp;
    const rdpGdi* gdi = context->gdi;
    const HGDI_WND hwnd = gdi->primary->hdc->hwnd;

    rdp_update_lock(context->update);
    if (!gdi->suppressOutput && hwnd->ninvalid > 0) {
        int x0 = INT32_MAX, y0 = INT32_MAX, x1 = INT32_MIN, y1 = INT32_MIN;
        for (INT32 i = 0; i < hwnd->ninvalid; i++) {
            const GDI_RGN* r = &hwnd->cinvalid[i];
            if (r->w <= 0 || r->h <= 0) continue;
            if (hwnd->ninvalid <= NX_MAX_DIRTY_RECTS / 2) add_dirty(rdp, r->x, r->y, r->w, r->h);
            if (r->x < x0) x0 = r->x;
            if (r->y < y0) y0 = r->y;
            if (r->x + r->w > x1) x1 = r->x + r->w;
            if (r->y + r->h > y1) y1 = r->y + r->h;
        }
        if (hwnd->ninvalid > NX_MAX_DIRTY_RECTS / 2 && x1 > x0 && y1 > y0) add_dirty(rdp, x0, y0, x1 - x0, y1 - y0);
    } else if (!gdi->suppressOutput && !hwnd->invalid->null) {
        add_dirty(rdp, hwnd->invalid->x, hwnd->invalid->y, hwnd->invalid->w, hwnd->invalid->h);
    }

    hwnd->invalid->null = TRUE;
    hwnd->ninvalid = 0;
    rdp_update_unlock(context->update);
    return TRUE;
}

static BOOL desktop_resize(rdpContext* context) {
    rdp_t* rdp = ((rdp_context*) context)->rdp;
    const rdpSettings* settings = context->settings;
    const UINT32 width = freerdp_settings_get_uint32(settings, FreeRDP_DesktopWidth);
    const UINT32 height = freerdp_settings_get_uint32(settings, FreeRDP_DesktopHeight);

    rdp_update_lock(context->update);
    const bool resized = gdi_resize(context->gdi, width, height) && context->gdi->primary_buffer
        && freerdp_client_codecs_reset(context->codecs, FREERDP_CODEC_PLANAR, width, height);
    if (resized) {
        rdp->dirty_all = true;
        rdp->dirty_count = 0;
    }
    rdp_update_unlock(context->update);
    if (!resized) {
        LOG_ERROR("[rdp] resizing the framebuffer to %ux%u failed", width, height);
        return FALSE;
    }
    LOG_DEBUG("[rdp] server resized the display to %ux%u", width, height);
    pthread_mutex_lock(&rdp->lock);
    rdp->desktop_width = (int) width;
    rdp->desktop_height = (int) height;
    pthread_mutex_unlock(&rdp->lock);
    return TRUE;
}

static void mark_frame(rdp_t* rdp, const bool starting) {
    rdp->in_frame = starting;
    rdp->frame_started_ms = GetTickCount64();
    if (!starting) flush_frame(rdp);
}

static BOOL frame_marker(rdpContext* context, const FRAME_MARKER_ORDER* marker) {
    mark_frame(((rdp_context*) context)->rdp, marker->action == FRAME_START);
    return TRUE;
}

static BOOL surface_frame_marker(rdpContext* context, const SURFACE_FRAME_MARKER* marker) {
    mark_frame(((rdp_context*) context)->rdp, marker->frameAction != SURFACECMD_FRAMEACTION_END);

    if (freerdp_settings_get_uint32(context->settings, FreeRDP_FrameAcknowledge) > 0)
        IFCALL(context->update->SurfaceFrameAcknowledge, context, marker->frameId);
    return TRUE;
}

typedef struct {
    rdpPointer pointer;
    uint8_t* rgba;
} rdp_pointer;

static const char* const DEFAULT_POINTER[] = {
    "X           ",
    "XX          ",
    "X.X         ",
    "X..X        ",
    "X...X       ",
    "X....X      ",
    "X.....X     ",
    "X......X    ",
    "X.......X   ",
    "X........X  ",
    "X.........X ",
    "X......XXXXX",
    "X...X..X    ",
    "X..X X..X   ",
    "X.X  X..X   ",
    "XX    X..X  ",
    "X     X..X  ",
    "       XX   ",
};

static void emit_default_pointer(const rdp_t* rdp) {
    enum { W = 12, H = sizeof(DEFAULT_POINTER) / sizeof(DEFAULT_POINTER[0]) };
    uint8_t rgba[W * H * 4];
    for (int y = 0; y < H; y++) {
        for (int x = 0; x < W; x++) {
            const char c = DEFAULT_POINTER[y][x];
            uint8_t* p = rgba + (y * W + x) * 4;
            p[0] = p[1] = p[2] = c == '.' ? 0xff : 0x00;
            p[3] = c == ' ' ? 0x00 : 0xff;
        }
    }
    nx_emit_cursor(rdp->src, &(nx_cursor) { .width = W, .height = H, .rgba = rgba });
}

static BOOL pointer_new(rdpContext* context, rdpPointer* pointer) {
    rdp_pointer* p = (rdp_pointer*) pointer;
    if (!pointer->width || !pointer->height || pointer->width > 512 || pointer->height > 512) return TRUE;

    p->rgba = calloc((size_t) pointer->width * pointer->height, 4);
    if (!p->rgba) return FALSE;

    if (!freerdp_image_copy_from_pointer_data(p->rgba, PIXEL_FORMAT_RGBA32, pointer->width * 4, 0, 0,
            pointer->width, pointer->height, pointer->xorMaskData, pointer->lengthXorMask,
            pointer->andMaskData, pointer->lengthAndMask, pointer->xorBpp, &context->gdi->palette)) {
        free(p->rgba);
        p->rgba = NULL;
    }
    return TRUE;
}

static void pointer_free(rdpContext* context, rdpPointer* pointer) {
    (void) context;
    rdp_pointer* p = (rdp_pointer*) pointer;
    free(p->rgba);
    p->rgba = NULL;
}

static BOOL pointer_set(rdpContext* context, rdpPointer* pointer) {
    rdp_t* rdp = ((rdp_context*) context)->rdp;
    const rdp_pointer* p = (const rdp_pointer*) pointer;
    if (!p->rgba) {
        emit_default_pointer(rdp);
        return TRUE;
    }
    nx_emit_cursor(rdp->src, &(nx_cursor) {
        .width = (int) pointer->width, .height = (int) pointer->height,
        .hot_x = (int) pointer->xPos, .hot_y = (int) pointer->yPos, .rgba = p->rgba,
    });
    return TRUE;
}

static BOOL pointer_set_null(rdpContext* context) {
    nx_emit_cursor(((rdp_context*) context)->rdp->src, &(nx_cursor) { 0 });
    return TRUE;
}

static BOOL pointer_set_default(rdpContext* context) {
    emit_default_pointer(((rdp_context*) context)->rdp);
    return TRUE;
}

static BOOL pointer_set_position(rdpContext* context, const UINT32 x, const UINT32 y) {
    (void) context; (void) x; (void) y;
    return TRUE;
}

static void send_key(void* data, const int scancode, const int flags, const int pressed) {
    const rdp_t* rdp = data;
    freerdp_input_send_keyboard_event(rdp->instance->context->input,
        (UINT16) (flags | (pressed ? KBD_FLAGS_DOWN : KBD_FLAGS_RELEASE)), (UINT8) scancode);
}

static void send_unicode(void* data, int codepoint) {
    const rdp_t* rdp = data;
    rdpInput* input = rdp->instance->context->input;
    if (codepoint > 0xFFFF) {
        codepoint -= 0x10000;
        freerdp_input_send_unicode_keyboard_event(input, 0, (UINT16) (0xD800 | (codepoint >> 10)));
        freerdp_input_send_unicode_keyboard_event(input, 0, (UINT16) (0xDC00 | (codepoint & 0x3FF)));
    } else {
        freerdp_input_send_unicode_keyboard_event(input, 0, (UINT16) codepoint);
    }
}

static void send_synchronize(void* data, const UINT32 flags) {
    const rdp_t* rdp = data;
    freerdp_input_send_synchronize_event(rdp->instance->context->input, flags);
}

static const nx_rdp_keyboard_sink KEYBOARD_SINK = {
    .key = send_key,
    .unicode = send_unicode,
    .synchronize = send_synchronize,
};

static BOOL set_keyboard_indicators(rdpContext* context, const UINT16 flags) {
    const rdp_t* rdp = ((rdp_context*) context)->rdp;
    if (rdp->keyboard) nx_rdp_keyboard_set_lock_flags(rdp->keyboard, flags);
    return TRUE;
}

static void send_wheel(const rdp_t* rdp, const UINT16 axis, int* pending, const int x, const int y, const bool positive_is_negative) {
    rdpInput* input = rdp->instance->context->input;
    for (; *pending <= -WHEEL_NOTCH || *pending >= WHEEL_NOTCH;) {
        const bool positive = *pending > 0;
        *pending += positive ? -WHEEL_NOTCH : WHEEL_NOTCH;
        const bool negative = positive == positive_is_negative;
        const UINT16 flags = axis | (negative ? (PTR_FLAGS_WHEEL_NEGATIVE | 0x88) : 0x78);
        freerdp_input_send_mouse_event(input, flags, (UINT16) x, (UINT16) y);
    }
}

static void handle_input(rdp_t* rdp, const nx_input_event* viewer_event) {
    static const UINT16 BUTTON_FLAGS[3] = { PTR_FLAGS_BUTTON1, PTR_FLAGS_BUTTON3, PTR_FLAGS_BUTTON2 };
    rdpInput* input = rdp->instance->context->input;

    nx_input_event translated = *viewer_event;
    const nx_input_event* event = &translated;
    const rdpGdi* gdi = rdp->instance->context->gdi;
    if (gdi && translated.type != NX_INPUT_KEY) {
        nx_rect rects[NX_MAX_MONITORS];
        rdp_update_lock(rdp->instance->context->update);
        const int count = monitor_rects(rdp, gdi, rects);
        rdp_update_unlock(rdp->instance->context->update);
        if (translated.monitor > 0 && translated.monitor < count) {
            translated.x += rects[translated.monitor].x;
            translated.y += rects[translated.monitor].y;
        }
    }

    switch (event->type) {
        case NX_INPUT_KEY:
            if (rdp->keyboard)
                nx_rdp_keyboard_update_keysym(rdp->keyboard, (int) event->keysym, event->pressed, NX_RDP_KEY_SOURCE_CLIENT);
            break;

        case NX_INPUT_BUTTON:
            if (event->button < 0 || event->button > 2) break;
            freerdp_input_send_mouse_event(input,
                (UINT16) (BUTTON_FLAGS[event->button] | (event->pressed ? PTR_FLAGS_DOWN : 0)),
                (UINT16) event->x, (UINT16) event->y);
            break;

        case NX_INPUT_POINTER:
            freerdp_input_send_mouse_event(input, PTR_FLAGS_MOVE, (UINT16) event->x, (UINT16) event->y);
            rdp->wheel_x += event->wheel_x;
            rdp->wheel_y += event->wheel_y;
            send_wheel(rdp, PTR_FLAGS_WHEEL, &rdp->wheel_y, event->x, event->y, true);
            send_wheel(rdp, PTR_FLAGS_HWHEEL, &rdp->wheel_x, event->x, event->y, false);
            break;
    }
}

static void handle_queued_input(rdp_t* rdp) {
    for (;;) {
        pthread_mutex_lock(&rdp->lock);
        const bool any = rdp->input_head != rdp->input_tail;
        nx_input_event event;
        if (any) {
            event = rdp->input_queue[rdp->input_head];
            rdp->input_head = (rdp->input_head + 1) % RDP_INPUT_QUEUE;
        }
        pthread_mutex_unlock(&rdp->lock);
        if (!any) return;
        handle_input(rdp, &event);
    }
}

static void rdp_input(nx_source* src, const nx_input_event* event) {
    rdp_t* rdp = src->data;
    if (!rdp || rdp->stop) return;

    pthread_mutex_lock(&rdp->lock);
    const unsigned next = (rdp->input_tail + 1) % RDP_INPUT_QUEUE;
    const unsigned last = (rdp->input_tail + RDP_INPUT_QUEUE - 1) % RDP_INPUT_QUEUE;
    nx_input_event* previous = rdp->input_head != rdp->input_tail ? &rdp->input_queue[last] : NULL;

    if (event->type == NX_INPUT_POINTER && previous && previous->type == NX_INPUT_POINTER) {
        const int wheel_x = previous->wheel_x + event->wheel_x, wheel_y = previous->wheel_y + event->wheel_y;
        *previous = *event;
        previous->wheel_x = wheel_x;
        previous->wheel_y = wheel_y;
    } else if (next != rdp->input_head) {
        rdp->input_queue[rdp->input_tail] = *event;
        rdp->input_tail = next;
    }
    pthread_mutex_unlock(&rdp->lock);
    SetEvent(rdp->wake);
}

static void rdp_resize(nx_source* src, const nx_monitor_layout* layout) {
    rdp_t* rdp = src->data;
    if (!rdp || layout->count < 1) return;

    nx_monitor_layout want = { .count = layout->count < rdp->max_monitors ? layout->count : rdp->max_monitors };
    for (int i = 0; i < want.count; i++) {
        want.monitors[i].width = clamp(layout->monitors[i].width, DISP_MIN_SIZE, DISP_MAX_SIZE) & ~1;
        want.monitors[i].height = clamp(layout->monitors[i].height, DISP_MIN_SIZE, DISP_MAX_SIZE);
        want.monitors[i].scale = clamp(layout->monitors[i].scale, MIN_SCALE, MAX_SCALE);
    }

    int width = 0, height = 0;
    for (int i = 0; i < want.count; i++) {
        width += want.monitors[i].width;
        if (want.monitors[i].height > height) height = want.monitors[i].height;
    }

    pthread_mutex_lock(&rdp->lock);
    const bool followed = rdp->desktop_width == width && rdp->desktop_height == height;
    if (memcmp(&want, &rdp->want, sizeof(want)) != 0 || !followed) {
        rdp->want = want;
        rdp->resize_needed = true;
        rdp->resize_repeat = !followed;
    }
    pthread_mutex_unlock(&rdp->lock);
    SetEvent(rdp->wake);
}

static bool update_size(rdp_t* rdp) {
    const UINT64 now = GetTickCount64();
    pthread_mutex_lock(&rdp->lock);
    bool wanted = rdp->resize_needed && now - rdp->last_resize_ms > DISP_UPDATE_INTERVAL_MS;
    nx_monitor_layout want = rdp->want;
    const bool repeat = rdp->resize_repeat;
    DispClientContext* disp = rdp->disp;
    if (wanted && (rdp->reconnect_to_resize || disp)) rdp->resize_needed = rdp->resize_repeat = false;
    else wanted = false;
    pthread_mutex_unlock(&rdp->lock);
    if (!wanted || (!repeat && memcmp(&want, &rdp->applied, sizeof(want)) == 0)) return false;
    if (repeat && rdp->reconnect_to_resize && memcmp(&want, &rdp->applied, sizeof(want)) == 0) return false;

    rdp->last_resize_ms = now;

    if (rdp->reconnect_to_resize) {
        want.count = 1;
        rdp->applied = want;
        rdp->width = want.monitors[0].width;
        rdp->height = want.monitors[0].height;
        rdp->scale = want.monitors[0].scale;
        return true;
    }
    rdp->applied = want;

    DISPLAY_CONTROL_MONITOR_LAYOUT monitors[NX_MAX_MONITORS] = { 0 };
    INT32 left = 0;
    for (int i = 0; i < want.count; i++) {
        monitors[i].Flags = i == 0 ? DISPLAY_CONTROL_MONITOR_PRIMARY : 0;
        monitors[i].Left = left;
        monitors[i].Width = (UINT32) want.monitors[i].width;
        monitors[i].Height = (UINT32) want.monitors[i].height;
        monitors[i].DesktopScaleFactor = (UINT32) want.monitors[i].scale;
        monitors[i].DeviceScaleFactor = 100;
        left += want.monitors[i].width;
        LOG_DEBUG("[rdp] requesting monitor %d: %dx%d at %d%%", i, want.monitors[i].width, want.monitors[i].height, want.monitors[i].scale);
    }
    disp->SendMonitorLayout(disp, (UINT32) want.count, monitors);
    return false;
}

static void report_move(rdp_t* rdp, const int src_x, const int src_y, const int w, const int h, const int x, const int y) {
    const rdpGdi* gdi = rdp->instance->context->gdi;
    nx_rect rects[NX_MAX_MONITORS];
    if (!gdi || w <= 0 || h <= 0 || (src_x == x && src_y == y)) return;
    const int count = monitor_rects(rdp, gdi, rects);
    for (int i = 0; i < count; i++) {
        const nx_rect* m = &rects[i];
        if (x + w / 2 < m->x || x + w / 2 >= m->x + m->w || y + h / 2 < m->y || y + h / 2 >= m->y + m->h) continue;
        nx_emit_copy(rdp->src, i, src_x - m->x, src_y - m->y, w, h, x - m->x, y - m->y);
        return;
    }
}

#define ROP_SRCCOPY 0xcc

static BOOL scr_blt(rdpContext* context, const SCRBLT_ORDER* order) {
    rdp_t* rdp = ((rdp_context*) context)->rdp;
    if ((order->bRop & 0xff) == ROP_SRCCOPY) {
        report_move(rdp, order->nXSrc, order->nYSrc, order->nWidth, order->nHeight, order->nLeftRect, order->nTopRect);
    }
    return rdp->scr_blt ? rdp->scr_blt(context, order) : TRUE;
}

static BOOL multi_scr_blt(rdpContext* context, const MULTI_SCRBLT_ORDER* order) {
    rdp_t* rdp = ((rdp_context*) context)->rdp;
    if ((order->bRop & 0xff) == ROP_SRCCOPY) {
        report_move(rdp, order->nXSrc, order->nYSrc, order->nWidth, order->nHeight, order->nLeftRect, order->nTopRect);
    }
    return rdp->multi_scr_blt ? rdp->multi_scr_blt(context, order) : TRUE;
}

static bool surface_origin(RdpgfxClientContext* gfx, const UINT16 id, int* x, int* y) {
    const gdiGfxSurface* surface = gfx->GetSurfaceData ? gfx->GetSurfaceData(gfx, id) : NULL;
    if (!surface || !surface->outputMapped) return false;
    *x = (int) surface->outputOriginX;
    *y = (int) surface->outputOriginY;
    return true;
}

static UINT surface_to_surface(RdpgfxClientContext* gfx, const RDPGFX_SURFACE_TO_SURFACE_PDU* pdu) {
    rdpGdi* gdi = gfx->custom;
    rdp_t* rdp = ((rdp_context*) gdi->context)->rdp;
    int from_x, from_y, to_x, to_y;
    if (surface_origin(gfx, pdu->surfaceIdSrc, &from_x, &from_y) && surface_origin(gfx, pdu->surfaceIdDest, &to_x, &to_y)) {
        const int w = pdu->rectSrc.right - pdu->rectSrc.left, h = pdu->rectSrc.bottom - pdu->rectSrc.top;
        for (UINT16 i = 0; i < pdu->destPtsCount; i++) {
            report_move(rdp, from_x + pdu->rectSrc.left, from_y + pdu->rectSrc.top, w, h, to_x + pdu->destPts[i].x, to_y + pdu->destPts[i].y);
        }
    }
    return rdp->surface_to_surface(gfx, pdu);
}

#define GFX_CACHE_SLOTS 25600

static UINT surface_to_cache(RdpgfxClientContext* gfx, const RDPGFX_SURFACE_TO_CACHE_PDU* pdu) {
    rdpGdi* gdi = gfx->custom;
    rdp_t* rdp = ((rdp_context*) gdi->context)->rdp;
    if (!rdp->cache_origin) rdp->cache_origin = calloc(GFX_CACHE_SLOTS + 1, sizeof(*rdp->cache_origin));
    if (rdp->cache_origin && pdu->cacheSlot <= GFX_CACHE_SLOTS) {
        rdp->cache_origin[pdu->cacheSlot].surface = pdu->surfaceId;
        rdp->cache_origin[pdu->cacheSlot].x = pdu->rectSrc.left;
        rdp->cache_origin[pdu->cacheSlot].y = pdu->rectSrc.top;
        rdp->cache_origin[pdu->cacheSlot].filled = true;
    }
    return rdp->surface_to_cache(gfx, pdu);
}

static UINT cache_to_surface(RdpgfxClientContext* gfx, const RDPGFX_CACHE_TO_SURFACE_PDU* pdu) {
    rdpGdi* gdi = gfx->custom;
    rdp_t* rdp = ((rdp_context*) gdi->context)->rdp;
    int from_x, from_y, to_x, to_y;
    const gdiGfxCacheEntry* entry = gfx->GetCacheSlotData ? gfx->GetCacheSlotData(gfx, pdu->cacheSlot) : NULL;
    if (entry && rdp->cache_origin && pdu->cacheSlot <= GFX_CACHE_SLOTS && rdp->cache_origin[pdu->cacheSlot].filled
            && surface_origin(gfx, rdp->cache_origin[pdu->cacheSlot].surface, &from_x, &from_y) && surface_origin(gfx, pdu->surfaceId, &to_x, &to_y)) {
        for (UINT16 i = 0; i < pdu->destPtsCount; i++) {
            report_move(rdp, from_x + rdp->cache_origin[pdu->cacheSlot].x, from_y + rdp->cache_origin[pdu->cacheSlot].y,
                        (int) entry->width, (int) entry->height, to_x + pdu->destPts[i].x, to_y + pdu->destPts[i].y);
        }
    }
    return rdp->cache_to_surface(gfx, pdu);
}

static void hook_pipeline_moves(rdp_t* rdp, RdpgfxClientContext* gfx) {
    if (!gfx->SurfaceToSurface || !gfx->SurfaceToCache || !gfx->CacheToSurface) return;
    rdp->surface_to_surface = gfx->SurfaceToSurface;
    rdp->surface_to_cache = gfx->SurfaceToCache;
    rdp->cache_to_surface = gfx->CacheToSurface;
    gfx->SurfaceToSurface = surface_to_surface;
    gfx->SurfaceToCache = surface_to_cache;
    gfx->CacheToSurface = cache_to_surface;
}

static void channel_connected(void* context, const ChannelConnectedEventArgs* args) {
    rdpContext* ctx = context;
    rdp_t* rdp = ((rdp_context*) ctx)->rdp;

    if (!strcmp(args->name, RDPGFX_DVC_CHANNEL_NAME)) {
        if (!gdi_graphics_pipeline_init(ctx->gdi, args->pInterface))
            LOG_WARN("[rdp] the graphics pipeline could not be initialised");
        else hook_pipeline_moves(rdp, args->pInterface);
    } else if (!strcmp(args->name, DISP_DVC_CHANNEL_NAME)) {
        pthread_mutex_lock(&rdp->lock);
        rdp->disp = (DispClientContext*) args->pInterface;
        pthread_mutex_unlock(&rdp->lock);
        LOG_DEBUG("[rdp] display control channel connected");
    } else if (!strcmp(args->name, CLIPRDR_SVC_CHANNEL_NAME)) {
        rdp_clipboard_connected(rdp, args->pInterface);
    }
}

static void channel_disconnected(void* context, const ChannelDisconnectedEventArgs* args) {
    rdpContext* ctx = context;
    rdp_t* rdp = ((rdp_context*) ctx)->rdp;

    if (!strcmp(args->name, RDPGFX_DVC_CHANNEL_NAME)) {
        if (ctx->gdi) gdi_graphics_pipeline_uninit(ctx->gdi, args->pInterface);
    } else if (!strcmp(args->name, DISP_DVC_CHANNEL_NAME)) {
        pthread_mutex_lock(&rdp->lock);
        rdp->disp = NULL;
        pthread_mutex_unlock(&rdp->lock);
    } else if (!strcmp(args->name, CLIPRDR_SVC_CHANNEL_NAME)) {
        rdp_clipboard_disconnected(rdp);
    }
}

static bool set_string(rdpSettings* settings, const FreeRDP_Settings_Keys_String id, const char* value) {
    return !value || freerdp_settings_set_string(settings, id, value);
}

static UINT32 performance_flags(const rdp_t* rdp) {
    UINT32 flags = PERF_FLAG_NONE;
    if (!rdp->wallpaper) flags |= PERF_DISABLE_WALLPAPER;
    if (!rdp->theming) flags |= PERF_DISABLE_THEMING;
    if (rdp->font_smoothing) flags |= PERF_ENABLE_FONT_SMOOTHING;
    if (!rdp->full_window_drag) flags |= PERF_DISABLE_FULLWINDOWDRAG;
    if (rdp->desktop_composition) flags |= PERF_ENABLE_DESKTOP_COMPOSITION;
    if (!rdp->menu_animations) flags |= PERF_DISABLE_MENUANIMATIONS;
    return flags;
}

static void push_security(rdpSettings* s, const char* mode) {
    bool rdp = false, tls = false, nla = false;

    if (!strcmp(mode, "rdp")) {
        rdp = true;
        freerdp_settings_set_bool(s, FreeRDP_UseRdpSecurityLayer, TRUE);
        freerdp_settings_set_uint32(s, FreeRDP_EncryptionLevel, ENCRYPTION_LEVEL_CLIENT_COMPATIBLE);
        freerdp_settings_set_uint32(s, FreeRDP_EncryptionMethods,
            ENCRYPTION_METHOD_40BIT | ENCRYPTION_METHOD_128BIT | ENCRYPTION_METHOD_FIPS);
    } else if (!strcmp(mode, "tls")) {
        tls = true;
    } else if (!strcmp(mode, "nla")) {
        nla = true;
    } else if (!strcmp(mode, "vmconnect")) {
        tls = nla = true;
        freerdp_settings_set_bool(s, FreeRDP_VmConnectMode, TRUE);
    } else {
        rdp = tls = nla = true;
    }

    freerdp_settings_set_bool(s, FreeRDP_RdpSecurity, rdp);
    freerdp_settings_set_bool(s, FreeRDP_TlsSecurity, tls);
    freerdp_settings_set_bool(s, FreeRDP_NlaSecurity, nla);
    freerdp_settings_set_bool(s, FreeRDP_ExtSecurity, FALSE);
}

static BOOL push_settings(const rdp_t* rdp, rdpSettings* s) {
    if (!set_string(s, FreeRDP_ServerHostname, rdp->host)
            || !set_string(s, FreeRDP_Username, rdp->username)
            || !set_string(s, FreeRDP_Password, rdp->password)
            || !set_string(s, FreeRDP_Domain, rdp->domain)
            || !set_string(s, FreeRDP_ClientHostname, "Nexterm"))
        return FALSE;
    freerdp_settings_set_uint32(s, FreeRDP_ServerPort, rdp->port);

    freerdp_settings_set_uint32(s, FreeRDP_DesktopWidth, (UINT32) rdp->width);
    freerdp_settings_set_uint32(s, FreeRDP_DesktopHeight, (UINT32) rdp->height);
    freerdp_settings_set_uint32(s, FreeRDP_DesktopScaleFactor, (UINT32) rdp->scale);
    freerdp_settings_set_uint32(s, FreeRDP_DeviceScaleFactor, 100);
    freerdp_settings_set_uint32(s, FreeRDP_KeyboardLayout, rdp->keymap->freerdp_keyboard_layout);

    freerdp_settings_set_uint32(s, FreeRDP_PerformanceFlags, performance_flags(rdp));
    freerdp_settings_set_uint32(s, FreeRDP_ConnectionType, CONNECTION_TYPE_LAN);
    freerdp_settings_set_bool(s, FreeRDP_FrameMarkerCommandEnabled, TRUE);
    freerdp_settings_set_bool(s, FreeRDP_SurfaceFrameMarkerEnabled, TRUE);
    freerdp_settings_set_bool(s, FreeRDP_FastPathInput, TRUE);
    freerdp_settings_set_bool(s, FreeRDP_FastPathOutput, TRUE);

    freerdp_settings_set_bool(s, FreeRDP_SupportGraphicsPipeline, TRUE);
    freerdp_settings_set_bool(s, FreeRDP_RemoteFxCodec, FALSE);
    freerdp_settings_set_bool(s, FreeRDP_GfxH264, FALSE);
    freerdp_settings_set_bool(s, FreeRDP_GfxAVC444, FALSE);
    freerdp_settings_set_bool(s, FreeRDP_GfxAVC444v2, FALSE);
    freerdp_settings_set_bool(s, FreeRDP_GfxThinClient, FALSE);
    freerdp_settings_set_bool(s, FreeRDP_NSCodec, FALSE);
    freerdp_settings_set_bool(s, FreeRDP_JpegCodec, FALSE);
    freerdp_settings_set_bool(s, FreeRDP_DrawAllowDynamicColorFidelity, FALSE);
    freerdp_settings_set_bool(s, FreeRDP_DrawAllowColorSubsampling, FALSE);
    freerdp_settings_set_uint32(s, FreeRDP_ColorDepth, 32);
    freerdp_settings_set_bool(s, FreeRDP_SoftwareGdi, TRUE);

    freerdp_settings_set_bool(s, FreeRDP_AllowFontSmoothing, rdp->font_smoothing);
    freerdp_settings_set_bool(s, FreeRDP_DisableWallpaper, !rdp->wallpaper);
    freerdp_settings_set_bool(s, FreeRDP_DisableFullWindowDrag, !rdp->full_window_drag);
    freerdp_settings_set_bool(s, FreeRDP_DisableMenuAnims, !rdp->menu_animations);
    freerdp_settings_set_bool(s, FreeRDP_DisableThemes, !rdp->theming);
    freerdp_settings_set_bool(s, FreeRDP_AllowDesktopComposition, rdp->desktop_composition);

    freerdp_settings_set_bool(s, FreeRDP_SupportDisplayControl, !rdp->reconnect_to_resize);
    freerdp_settings_set_bool(s, FreeRDP_DynamicResolutionUpdate, !rdp->reconnect_to_resize);

    if (rdp->audio) {
        if (!rdp_audio_configure(s)) return FALSE;
    } else {
        freerdp_settings_set_bool(s, FreeRDP_AudioPlayback, FALSE);
    }
    freerdp_settings_set_bool(s, FreeRDP_AudioCapture, FALSE);
    freerdp_settings_set_bool(s, FreeRDP_DeviceRedirection, FALSE);
    if (rdp->drive_name && !rdp_drive_configure(s, rdp->drive_name)) return FALSE;
    freerdp_settings_set_bool(s, FreeRDP_RedirectClipboard, TRUE);

    push_security(s, rdp->security);
    freerdp_settings_set_bool(s, FreeRDP_Authentication, TRUE);
    freerdp_settings_set_bool(s, FreeRDP_IgnoreCertificate, rdp->ignore_cert);
    freerdp_settings_set_bool(s, FreeRDP_AutoAcceptCertificate, FALSE);
    freerdp_settings_set_bool(s, FreeRDP_CertificateCallbackPreferPEM, TRUE);

    freerdp_settings_set_bool(s, FreeRDP_BitmapCacheEnabled, TRUE);
    freerdp_settings_set_uint32(s, FreeRDP_OffscreenSupportLevel, 1);
    freerdp_settings_set_uint32(s, FreeRDP_GlyphSupportLevel, GLYPH_SUPPORT_FULL);
    freerdp_settings_set_uint32(s, FreeRDP_OsMajorType, OSMAJORTYPE_UNSPECIFIED);
    freerdp_settings_set_uint32(s, FreeRDP_OsMinorType, OSMINORTYPE_UNSPECIFIED);
    freerdp_settings_set_bool(s, FreeRDP_DesktopResize, TRUE);
    freerdp_settings_set_bool(s, FreeRDP_UseMultimon, TRUE);
    freerdp_settings_set_bool(s, FreeRDP_AllowUnanouncedOrdersFromServer, TRUE);
    return TRUE;
}

static pthread_once_t g_addin_provider_once = PTHREAD_ONCE_INIT;

static void register_addin_provider(void) {
    freerdp_register_addin_provider(rdp_addin_provider, 0);
}

static BOOL pre_connect(freerdp* instance) {
    rdpContext* context = instance->context;
    rdp_t* rdp = ((rdp_context*) context)->rdp;

    pthread_once(&g_addin_provider_once, register_addin_provider);
    if (!push_settings(rdp, context->settings)) return FALSE;
    PubSub_SubscribeChannelConnected(context->pubSub, channel_connected);
    PubSub_SubscribeChannelDisconnected(context->pubSub, channel_disconnected);
    return TRUE;
}

static BOOL post_connect(freerdp* instance) {
    const rdpContext* context = instance->context;

    if (!gdi_init(instance, PIXEL_FORMAT_BGRX32)) return FALSE;

    rdpPointer pointer = { 0 };
    pointer.size = sizeof(rdp_pointer);
    pointer.New = pointer_new;
    pointer.Free = pointer_free;
    pointer.Set = pointer_set;
    pointer.SetNull = pointer_set_null;
    pointer.SetDefault = pointer_set_default;
    pointer.SetPosition = pointer_set_position;
    graphics_register_pointer(context->graphics, &pointer);

    context->update->SetKeyboardIndicators = set_keyboard_indicators;
    context->update->DesktopResize = desktop_resize;
    context->update->BeginPaint = begin_paint;
    context->update->EndPaint = end_paint;
    context->update->SurfaceFrameMarker = surface_frame_marker;
    context->update->altsec->FrameMarker = frame_marker;
    rdp_t* rdp = ((rdp_context*) context)->rdp;
    rdp->scr_blt = context->update->primary->ScrBlt;
    rdp->multi_scr_blt = context->update->primary->MultiScrBlt;
    context->update->primary->ScrBlt = scr_blt;
    context->update->primary->MultiScrBlt = multi_scr_blt;
    return TRUE;
}

static void post_disconnect(freerdp* instance) {
    const rdpContext* context = instance->context;
    PubSub_UnsubscribeChannelConnected(context->pubSub, channel_connected);
    PubSub_UnsubscribeChannelDisconnected(context->pubSub, channel_disconnected);
    if (context->gdi) gdi_free(instance);
}

static void free_instance(rdp_t* rdp) {
    freerdp* instance = rdp->instance;
    if (!instance) return;

    if (rdp->connected) freerdp_disconnect(instance);
    rdp->connected = false;
    pthread_mutex_lock(&rdp->lock);
    rdp->disp = NULL;
    rdp->cliprdr = NULL;
    pthread_mutex_unlock(&rdp->lock);

    if (instance->context) {
        if (instance->context->gdi) gdi_free(instance);
        freerdp_context_free(instance);
    }
    freerdp_free(instance);
    rdp->instance = NULL;

    nx_rdp_keyboard_free(rdp->keyboard);
    rdp->keyboard = NULL;
}

static const char* connect_instance(rdp_t* rdp) {
    freerdp* instance = freerdp_new();
    if (!instance) return "Out of memory";

    instance->LoadChannels = freerdp_client_load_channels;
    instance->PreConnect = pre_connect;
    instance->PostConnect = post_connect;
    instance->PostDisconnect = post_disconnect;
    instance->VerifyX509Certificate = verify_certificate;
    instance->ContextSize = sizeof(rdp_context);

    if (!freerdp_context_new(instance)) {
        freerdp_free(instance);
        return "FreeRDP initialization failed";
    }
    ((rdp_context*) instance->context)->rdp = rdp;
    rdp->instance = instance;
    rdp->keyboard = nx_rdp_keyboard_alloc(&KEYBOARD_SINK, rdp, rdp->keymap);
    rdp->cert_rejected = false;
    rdp->in_frame = false;
    rdp->suppressed = false;
    rdp->dirty_all = false;
    rdp->dirty_count = 0;
    rdp->shown_monitors = 1;

    if (!rdp->keyboard || !freerdp_connect(instance)) {
        const char* reason = rdp->cert_rejected ? "Certificate not trusted"
            : rdp->keyboard ? connect_error(instance) : "Out of memory";
        free_instance(rdp);
        return reason;
    }

    rdp->connected = true;
    rdp->last_resize_ms = GetTickCount64();
    pthread_mutex_lock(&rdp->lock);
    rdp->desktop_width = (int) freerdp_settings_get_uint32(instance->context->settings, FreeRDP_DesktopWidth);
    rdp->desktop_height = (int) freerdp_settings_get_uint32(instance->context->settings, FreeRDP_DesktopHeight);
    pthread_mutex_unlock(&rdp->lock);
    return NULL;
}

static int wait_for_events(const rdp_t* rdp, const DWORD timeout_ms) {
    HANDLE handles[MAX_HANDLES];
    DWORD count = 0;
    handles[count++] = rdp->wake;

    const DWORD added = freerdp_get_event_handles(rdp->instance->context, handles + count, MAX_HANDLES - count);
    if (added == 0) return -1;
    count += added;

    const DWORD result = WaitForMultipleObjects(count, handles, FALSE, timeout_ms);
    if (result == WAIT_FAILED) return -1;
    return result == WAIT_TIMEOUT ? 0 : 1;
}

#define REFRESH_WAIT_MS 500

static void apply_watch(rdp_t* rdp) {
    rdpContext* context = rdp->instance->context;
    const bool unwatched = rdp->unwatched;
    const UINT64 now = GetTickCount64();
    if (unwatched != rdp->suppressed && context->gdi) {
        rdp->suppressed = unwatched;
        gdi_send_suppress_output(context->gdi, unwatched);
        rdp->refresh_due = !unwatched;
        rdp->resumed_ms = now;
        LOG_DEBUG("[rdp] %s:%u: output %s", rdp->host, rdp->port, unwatched ? "suppressed" : "allowed");
    }
    if (rdp->refresh_due && !rdp->suppressed
            && (!freerdp_settings_get_bool(context->settings, FreeRDP_SuppressOutput) || now - rdp->resumed_ms >= REFRESH_WAIT_MS)) {
        rdp->refresh_due = false;
        rdp_update_lock(context->update);
        rdp->dirty_all = true;
        rdp_update_unlock(context->update);
    }
}

static void rdp_watch(nx_source* src, const bool watched) {
    rdp_t* rdp = src->data;
    if (!rdp || rdp->stop) return;
    rdp->unwatched = !watched;
    if (rdp->wake) SetEvent(rdp->wake);
}

static void* rdp_thread(void* arg) {
    rdp_t* rdp = arg;
    const char* reason = NULL;
    int code = NX_STATUS_UPSTREAM_ERROR;

    while (!rdp->stop && !reason) {
        if (update_size(rdp)) {
            LOG_DEBUG("[rdp] reconnecting to %s at %dx%d", rdp->host, rdp->width, rdp->height);
            free_instance(rdp);
            reason = connect_instance(rdp);
            continue;
        }

        int ready = wait_for_events(rdp, rdp->unflushed_ms && !rdp->in_frame ? PAINT_QUIET_MS : WAIT_INTERVAL_MS);
        ResetEvent(rdp->wake);

        bool closing = false;
        for (int drained = 0; ready > 0 && !closing && drained < EVENT_DRAIN_LIMIT; drained++) {
            if (!freerdp_check_event_handles(rdp->instance->context)) ready = -1;
            else {
                closing = freerdp_shall_disconnect_context(rdp->instance->context);
                if (!closing) ready = wait_for_events(rdp, 0);
            }
        }

        if (closing || ready < 0) {
            reason = disconnect_reason(rdp->instance, &code);
            break;
        }

        rdp_clipboard_announce(rdp);
        handle_queued_input(rdp);
        apply_watch(rdp);
        const uint64_t now = GetTickCount64();
        if (rdp->in_frame ? now - rdp->frame_started_ms > FRAME_TIMEOUT_MS
                          : !rdp->unflushed_ms || now - rdp->painted_ms >= PAINT_QUIET_MS || now - rdp->unflushed_ms >= PAINT_LATEST_MS)
            flush_frame(rdp);
    }

    if (reason && !rdp->stop) {
        LOG_DEBUG("[rdp] %s:%u: %s", rdp->host, rdp->port, reason);
        nx_emit_event(rdp->src, &(nx_event) { .type = NX_EVENT_CLOSED, .message = reason, .code = code });
    }
    return NULL;
}

static void rdp_free(rdp_t* rdp) {
    free_instance(rdp);
    if (rdp->wake) CloseHandle(rdp->wake);
    pthread_mutex_destroy(&rdp->lock);
    free(rdp->cache_origin);
    free(rdp->host);
    free(rdp->username);
    free(rdp->password);
    free(rdp->domain);
    free(rdp->security);
    free(rdp->cert_fingerprints);
    free(rdp->drive_name);
    free(rdp->clip_text);
    free(rdp);
}

static int rdp_open(nx_source* src, const nx_params* params) {
    rdp_t* rdp = calloc(1, sizeof(*rdp));
    if (!rdp) return -1;
    rdp->src = src;
    src->data = rdp;
    pthread_mutex_init(&rdp->lock, NULL);
    pthread_once(&g_process_once, process_init);

    rdp->host = strdup(params->host ? params->host : "");
    rdp->port = params->port ? params->port : 3389;
    rdp->username = nx_param_dup(params, "username");
    rdp->password = nx_param_dup(params, "password");
    rdp->domain = nx_param_dup(params, "domain");
    rdp->security = strdup(param_or(params, "security", "any"));
    rdp->cert_fingerprints = nx_param_dup(params, "cert-fingerprints");
    rdp->ignore_cert = param_bool(params, "ignore-cert");
    rdp->audio = param_bool(params, "enable-audio");
    if (param_bool(params, "enable-drive")) rdp->drive_name = strdup(param_or(params, "drive-name", "Shared"));

    rdp->width = clamp(param_int(params, "width", DEFAULT_WIDTH), DISP_MIN_SIZE, DISP_MAX_SIZE) & ~1;
    rdp->height = clamp(param_int(params, "height", DEFAULT_HEIGHT), DISP_MIN_SIZE, DISP_MAX_SIZE);
    rdp->scale = clamp(param_int(params, "dpi", NATIVE_DPI) * 100 / NATIVE_DPI, MIN_SCALE, MAX_SCALE);
    rdp->want.count = 1;
    rdp->want.monitors[0].width = rdp->width;
    rdp->want.monitors[0].height = rdp->height;
    rdp->want.monitors[0].scale = rdp->scale;
    rdp->applied = rdp->want;
    rdp->reconnect_to_resize = !strcmp(param_or(params, "resize-method", "display-update"), "reconnect");
    rdp->max_monitors = rdp->reconnect_to_resize ? 1 : clamp(param_int(params, "secondary-monitors", 0) + 1, 1, NX_MAX_MONITORS);
    src->max_monitors = rdp->max_monitors;

    rdp->wallpaper = param_bool(params, "enable-wallpaper");
    rdp->theming = param_bool(params, "enable-theming");
    rdp->font_smoothing = param_bool(params, "enable-font-smoothing");
    rdp->full_window_drag = param_bool(params, "enable-full-window-drag");
    rdp->desktop_composition = param_bool(params, "enable-desktop-composition");
    rdp->menu_animations = param_bool(params, "enable-menu-animations");

    const char* layout = param_or(params, "server-layout", NX_RDP_DEFAULT_KEYMAP);
    rdp->keymap = nx_rdp_keymap_find(layout);
    if (!rdp->keymap) {
        LOG_WARN("[rdp] unknown keyboard layout '%s', using %s", layout, NX_RDP_DEFAULT_KEYMAP);
        rdp->keymap = nx_rdp_keymap_find(NX_RDP_DEFAULT_KEYMAP);
    }

    rdp->wake = CreateEvent(NULL, TRUE, FALSE, NULL);
    if (!rdp->host || !rdp->security || !rdp->keymap || !rdp->wake) {
        nx_emit_event(src, &(nx_event) { .type = NX_EVENT_ERROR, .message = "Out of memory" });
        return -1;
    }

    const char* failure = connect_instance(rdp);
    if (failure) {
        LOG_DEBUG("[rdp] %s:%u: %s", rdp->host, rdp->port, failure);
        nx_emit_event(src, &(nx_event) { .type = NX_EVENT_ERROR, .message = failure });
        return -1;
    }

    const rdpSettings* settings = rdp->instance->context->settings;
    LOG_DEBUG("[rdp] connected to %s:%u, %ux%u, layout %s", rdp->host, rdp->port,
             freerdp_settings_get_uint32(settings, FreeRDP_DesktopWidth),
             freerdp_settings_get_uint32(settings, FreeRDP_DesktopHeight), rdp->keymap->name);

    if (pthread_create(&rdp->thread, NULL, rdp_thread, rdp) != 0) {
        nx_emit_event(src, &(nx_event) { .type = NX_EVENT_ERROR, .message = "Failed to start the RDP thread" });
        return -1;
    }
    rdp->thread_started = true;
    return 0;
}

static void rdp_close(nx_source* src) {
    rdp_t* rdp = src->data;
    if (!rdp) return;
    rdp->stop = true;
    if (rdp->wake) SetEvent(rdp->wake);
    if (rdp->thread_started) pthread_join(rdp->thread, NULL);
    rdp_free(rdp);
    src->data = NULL;
}

const nx_source_ops nx_source_rdp = {
    .name = "rdp",
    .open = rdp_open,
    .close = rdp_close,
    .input = rdp_input,
    .resize = rdp_resize,
    .clipboard = rdp_clipboard_set,
    .watch = rdp_watch,
};
