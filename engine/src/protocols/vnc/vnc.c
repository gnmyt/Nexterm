#include "platform.h"

#include "source.h"
#include "log.h"
#include "trust.h"
#ifdef NX_HAVE_XCAPTURE
#include "xcapture.h"
#endif

#include <rfb/rfbclient.h>

#include <ctype.h>
#include <openssl/evp.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define READ_TIMEOUT_SECONDS 30
#define CONNECT_TIMEOUT_SECONDS 15
#define POLL_INTERVAL_USEC 100000
#define PROBE_INTERVAL_SECONDS 10
#define SILENCE_LIMIT_SECONDS 30
#define X509_SKIP_VERIFY 0x80
#define UNTRUSTED_MARKER "untrusted-certificate\t"
#define WHEEL_NOTCH 120

#define MASK_WHEEL_UP 0x08
#define MASK_WHEEL_DOWN 0x10
#define MASK_WHEEL_LEFT 0x20
#define MASK_WHEEL_RIGHT 0x40

typedef struct {
    nx_source* src;
    rfbClient* rfb;
    pthread_t thread;
    bool thread_started;
    atomic_bool stop;

    char* username;
    char* password;
    char* trusted_certs;
    char certs_path[320];
    bool ignore_cert;
    bool auth_failed;

    pthread_mutex_t write_lock;
    int buttons;
    int wheel_x, wheel_y;
    int want_width, want_height;
    bool resize_wanted;
    int asked_width, asked_height;
    int refused_width, refused_height;
    bool unwatched;

    uint8_t* framebuffer;
    GotCopyRectProc copy_pixels;
    nx_rect dirty[NX_MAX_DIRTY_RECTS];
    int dirty_count;

    struct nx_xcapture* capture;
} vnc_t;

static char g_client_key;

static __thread vnc_t* t_opening;

static vnc_t* vnc_of(rfbClient* rfb) {
    return rfbClientGetClientData(rfb, &g_client_key);
}

static void report_untrusted(const vnc_t* v, char* fields) {
    char* parts[6] = { "", "", "", "", "", "" };
    for (int i = 0; i < 6 && fields; i++) {
        parts[i] = fields;
        fields = strchr(fields, '\t');
        if (fields) *fields++ = '\0';
    }
    for (char* c = parts[2]; *c; c++) *c = (char) toupper((unsigned char) *c);

    size_t encoded = strlen(parts[5]);
    unsigned char* der = encoded ? malloc(encoded) : NULL;
    int der_len = der ? EVP_DecodeBlock(der, (const unsigned char*) parts[5], (int) encoded) : 0;
    while (der_len > 0 && encoded > 0 && parts[5][--encoded] == '=') der_len--;

    nexterm_trust_reject(NEXTERM_TRUST_KIND_TLS, parts[0], (uint16_t) strtol(parts[1], NULL, 10), "", parts[2],
                         der_len > 0 ? der : NULL, der_len > 0 ? (size_t) der_len : 0);
    free(der);
    nx_emit_event(v->src, &(nx_event) { .type = NX_EVENT_ERROR, .message = "Certificate not trusted" });
}

static void vnc_log(const char* format, ...) {
    char message[8192];
    va_list args;
    va_start(args, format);
    vsnprintf(message, sizeof(message), format, args);
    va_end(args);
    message[strcspn(message, "\r\n")] = '\0';

    if (t_opening && strncmp(message, UNTRUSTED_MARKER, strlen(UNTRUSTED_MARKER)) == 0)
        report_untrusted(t_opening, message + strlen(UNTRUSTED_MARKER));
    else {
        if (t_opening && strstr(message, "uthentication fail")) t_opening->auth_failed = true;
        LOG_DEBUG("[vnc] %.1900s", message);
    }
}

static void install_log_handler(void) {
    rfbClientLog = vnc_log;
    rfbClientErr = vnc_log;
}

static rfbBool alloc_framebuffer(rfbClient* rfb) {
    vnc_t* v = vnc_of(rfb);
    const size_t pixels = (size_t) rfb->width * (size_t) rfb->height;
    free(v->framebuffer);
    const bool sane = rfb->width <= NX_SOURCE_MAX_SIDE && rfb->height <= NX_SOURCE_MAX_SIDE;
    v->framebuffer = sane ? calloc(pixels ? pixels : 1, 4) : NULL;
    rfb->frameBuffer = v->framebuffer;
    return v->framebuffer ? TRUE : FALSE;
}

static char* get_password(rfbClient* rfb) {
    const vnc_t* v = vnc_of(rfb);
    return strdup(v->password ? v->password : "");
}

static rfbCredential* get_credential(rfbClient* rfb, const int type) {
    vnc_t* v = vnc_of(rfb);
    rfbCredential* cred = calloc(1, sizeof(*cred));
    if (!cred) return NULL;

    if (type == rfbCredentialTypeUser) {
        cred->userCredential.username = strdup(v->username ? v->username : "");
        cred->userCredential.password = strdup(v->password ? v->password : "");
        return cred;
    }

    if (type == rfbCredentialTypeX509) {
        if (v->trusted_certs && *v->trusted_certs && !v->certs_path[0]) {
            snprintf(v->certs_path, sizeof(v->certs_path), "%s/nexterm-vnc-trusted-XXXXXX", nx_temp_dir());
            const int fd = mkstemp(v->certs_path);
            const size_t length = strlen(v->trusted_certs);
            const bool written = fd >= 0 && write(fd, v->trusted_certs, length) == (ssize_t) length;
            if (fd >= 0) close(fd);
            if (!written) {
                if (fd >= 0) unlink(v->certs_path);
                v->certs_path[0] = '\0';
            }
        }
        cred->x509Credential.x509CACertFile = v->certs_path[0] ? strdup(v->certs_path) : NULL;
        cred->x509Credential.x509CrlVerifyMode = v->ignore_cert ? X509_SKIP_VERIFY : rfbX509CrlVerifyNone;
        return cred;
    }

    free(cred);
    return NULL;
}

static void got_update(rfbClient* rfb, const int x, const int y, const int w, const int h) {
    vnc_t* v = vnc_of(rfb);
    if (v->capture) return;
    if (v->dirty_count < NX_MAX_DIRTY_RECTS) {
        v->dirty[v->dirty_count++] = (nx_rect) { x, y, w, h };
        return;
    }
    nx_rect* all = &v->dirty[0];
    for (int i = 1; i <= v->dirty_count; i++) {
        const nx_rect r = i < v->dirty_count ? v->dirty[i] : (nx_rect) { x, y, w, h };
        const int x1 = all->x + all->w > r.x + r.w ? all->x + all->w : r.x + r.w;
        const int y1 = all->y + all->h > r.y + r.h ? all->y + all->h : r.y + r.h;
        if (r.x < all->x) all->x = r.x;
        if (r.y < all->y) all->y = r.y;
        all->w = x1 - all->x;
        all->h = y1 - all->y;
    }
    v->dirty_count = 1;
}

static void got_copy(rfbClient* rfb, const int src_x, const int src_y, const int w, const int h, const int x, const int y) {
    vnc_t* v = vnc_of(rfb);
    v->copy_pixels(rfb, src_x, src_y, w, h, x, y);
    if (!v->capture) nx_emit_copy(v->src, 0, src_x, src_y, w, h, x, y);
}

static void finished_update(rfbClient* rfb) {
    vnc_t* v = vnc_of(rfb);
    if (v->capture) {
        rfb->updateRect.w = rfb->updateRect.h = 0;
        return;
    }
    if (!v->dirty_count || !rfb->frameBuffer) return;
    nx_emit_frame(v->src, 0, rfb->frameBuffer, (size_t) rfb->width * 4, rfb->width, rfb->height,
                  v->dirty, v->dirty_count);
    v->dirty_count = 0;
}

static void got_cursor(rfbClient* rfb, const int hot_x, const int hot_y, const int width, const int height, const int bpp) {
    vnc_t* v = vnc_of(rfb);
    uint8_t* rgba = (width > 0 && height > 0 && !v->capture) ? malloc((size_t) width * height * 4) : NULL;

    const uint8_t* pixel = rfb->rcSource;
    const uint8_t* mask = rfb->rcMask;
    for (int i = 0; rgba && pixel && mask && i < width * height; i++, pixel += bpp) {
        const uint32_t value = bpp == 4 ? *(const uint32_t*) pixel : bpp == 2 ? *(const uint16_t*) pixel : *pixel;
        rgba[i * 4 + 0] = (uint8_t) ((value >> rfb->format.redShift) * 0x100 / (rfb->format.redMax + 1));
        rgba[i * 4 + 1] = (uint8_t) ((value >> rfb->format.greenShift) * 0x100 / (rfb->format.greenMax + 1));
        rgba[i * 4 + 2] = (uint8_t) ((value >> rfb->format.blueShift) * 0x100 / (rfb->format.blueMax + 1));
        rgba[i * 4 + 3] = mask[i] ? 0xff : 0x00;
    }

    const nx_cursor cursor = { .width = rgba ? width : 0, .height = rgba ? height : 0, .hot_x = hot_x, .hot_y = hot_y, .rgba = rgba };
    if (!v->capture) nx_emit_cursor(v->src, &cursor);
    free(rgba);

    free(rfb->rcMask);
    rfb->rcMask = NULL;
}

static void got_cut_text(rfbClient* rfb, const char* text, const int length) {
    vnc_t* v = vnc_of(rfb);
    if (length <= 0 || length > NX_CLIPBOARD_MAX) return;
    char* utf8 = malloc((size_t) length * 2);
    if (!utf8) return;

    size_t n = 0;
    for (int i = 0; i < length; i++) {
        const unsigned char c = (unsigned char) text[i];
        if (c < 0x80) utf8[n++] = (char) c;
        else {
            utf8[n++] = (char) (0xC0 | (c >> 6));
            utf8[n++] = (char) (0x80 | (c & 0x3F));
        }
    }
    nx_emit_clipboard(v->src, utf8, n);
    free(utf8);
}

static void vnc_clipboard(nx_source* src, const char* text, const size_t length) {
    vnc_t* v = src->data;
    if (!v || !v->rfb || v->stop) return;
    char* latin = malloc(length + 1);
    if (!latin) return;

    size_t n = 0;
    for (size_t i = 0; i < length;) {
        const unsigned char c = (unsigned char) text[i];
        if (c < 0x80) { latin[n++] = (char) c; i++; }
        else if ((c & 0xE0) == 0xC0 && i + 1 < length) {
            const unsigned code = ((c & 0x1Fu) << 6) | ((unsigned char) text[i + 1] & 0x3Fu);
            latin[n++] = code < 0x100 ? (char) code : '?';
            i += 2;
        } else {
            latin[n++] = '?';
            i += (c & 0xF0) == 0xE0 ? 3 : (c & 0xF8) == 0xF0 ? 4 : 1;
        }
    }

    pthread_mutex_lock(&v->write_lock);
    SendClientCutText(v->rfb, latin, (int) n);
    pthread_mutex_unlock(&v->write_lock);
    free(latin);
}

static void send_desktop_size(vnc_t* v) {
    rfbClient* rfb = v->rfb;
    rfbClient* client = rfb;
    int width, height;

    if (v->asked_width && !rfb->requestedResize) {
        if (rfb->width != v->asked_width || rfb->height != v->asked_height) {
            v->refused_width = v->asked_width;
            v->refused_height = v->asked_height;
        }
        v->asked_width = v->asked_height = 0;
    }

    pthread_mutex_lock(&v->write_lock);
    width = v->want_width;
    height = v->want_height;
    if (v->resize_wanted && width == v->refused_width && height == v->refused_height) v->resize_wanted = false;
    if (!v->resize_wanted || rfb->screen.width == 0 || rfb->screen.height == 0) {
        pthread_mutex_unlock(&v->write_lock);
        return;
    }
    v->resize_wanted = false;

    if (rfb->screen.width != rfbClientSwap16IfLE(width) || rfb->screen.height != rfbClientSwap16IfLE(height)) {
        rfbSetDesktopSizeMsg size = { 0 };
        size.type = rfbSetDesktopSize;
        size.width = rfbClientSwap16IfLE(width);
        size.height = rfbClientSwap16IfLE(height);
        size.numberOfScreens = 1;

        rfbExtDesktopScreen screen = rfb->screen;
        screen.width = rfbClientSwap16IfLE(width);
        screen.height = rfbClientSwap16IfLE(height);

        if (WriteToRFBServer(rfb, (char*) &size, sz_rfbSetDesktopSizeMsg)
                && WriteToRFBServer(rfb, (char*) &screen, sz_rfbExtDesktopScreen)) {
            rfb->screen.width = screen.width;
            rfb->screen.height = screen.height;
            rfb->requestedResize = FALSE;
            SendFramebufferUpdateRequest(rfb, 0, 0, rfb->width, rfb->height, TRUE);
            rfb->requestedResize = TRUE;
            v->asked_width = width;
            v->asked_height = height;
            LOG_DEBUG("[vnc] requested desktop size %dx%d", width, height);
        }
    }
    pthread_mutex_unlock(&v->write_lock);
}

static time_t monotonic_seconds(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return now.tv_sec;
}

static void send_probe(vnc_t* v) {
    rfbClient* client = v->rfb;
    rfbFramebufferUpdateRequestMsg probe = {
        .type = rfbFramebufferUpdateRequest,
        .incremental = 0,
        .w = rfbClientSwap16IfLE(1),
        .h = rfbClientSwap16IfLE(1),
    };
    pthread_mutex_lock(&v->write_lock);
    WriteToRFBServer(client, (char*) &probe, sz_rfbFramebufferUpdateRequestMsg);
    pthread_mutex_unlock(&v->write_lock);
}

static void* vnc_thread(void* arg) {
    vnc_t* v = arg;
    rfbClient* rfb = v->rfb;
    const char* reason = NULL;
    time_t last_heard = monotonic_seconds();
    time_t last_probe = last_heard;

    while (!v->stop && !reason) {
        send_desktop_size(v);

        const int ready = rfb->buffered ? 1 : WaitForMessage(rfb, POLL_INTERVAL_USEC);
        const time_t now = monotonic_seconds();
        if (ready < 0) reason = "The connection to the VNC server was lost";
        else if (ready > 0) {
            last_heard = now;
            if (!HandleRFBServerMessage(rfb)) reason = "The VNC server closed the connection";
        } else if (now - last_heard > SILENCE_LIMIT_SECONDS) {
            reason = "The VNC server stopped responding";
        } else if (now - last_heard >= PROBE_INTERVAL_SECONDS && now - last_probe >= PROBE_INTERVAL_SECONDS) {
            last_probe = now;
            send_probe(v);
        }
    }

    if (reason && !v->stop) nx_emit_event(v->src, &(nx_event) { .type = NX_EVENT_CLOSED, .message = reason });
    return NULL;
}

static void choose_encodings(rfbClient* rfb, const char* host) {
    const bool loopback = host && (!strncmp(host, "127.", 4) || !strcmp(host, "::1") || !strcmp(host, "localhost"));
    rfb->appData.encodingsString = loopback ? "copyrect raw" : "tight zrle copyrect hextile zlib corre rre raw";
    rfb->appData.enableJPEG = FALSE;
    rfb->appData.compressLevel = 2;
}

static void vnc_free(vnc_t* v) {
    if (v->certs_path[0]) unlink(v->certs_path);
    pthread_mutex_destroy(&v->write_lock);
    free(v->framebuffer);
    free(v->username);
    free(v->password);
    free(v->trusted_certs);
    free(v);
}

static int vnc_open(nx_source* src, const nx_params* params) {
    vnc_t* v = calloc(1, sizeof(*v));
    if (!v) return -1;
    v->src = src;
    src->data = v;
    pthread_mutex_init(&v->write_lock, NULL);

    v->username = nx_param_dup(params, "username");
    v->password = nx_param_dup(params, "password");
    v->trusted_certs = nx_param_dup(params, "trusted-certs");
    const char* ignore = nx_param(params, "ignore-cert");
    v->ignore_cert = ignore && !strcmp(ignore, "true");

    rfbClient* rfb = rfbGetClient(8, 3, 4);
    if (!rfb) {
        nx_emit_event(src, &(nx_event) { .type = NX_EVENT_ERROR, .message = "Out of memory" });
        return -1;
    }
    rfbClientSetClientData(rfb, &g_client_key, v);

    rfb->format.trueColour = 1;
    rfb->format.depth = 24;
    rfb->format.bitsPerPixel = 32;
    rfb->format.redShift = 16;
    rfb->format.greenShift = 8;
    rfb->format.blueShift = 0;
    rfb->format.redMax = rfb->format.greenMax = rfb->format.blueMax = 0xff;

    rfb->readTimeout = READ_TIMEOUT_SECONDS;
    rfb->connectTimeout = CONNECT_TIMEOUT_SECONDS;
    rfb->canHandleNewFBSize = TRUE;
    rfb->appData.useRemoteCursor = TRUE;
    rfb->GotFrameBufferUpdate = got_update;
    v->copy_pixels = rfb->GotCopyRect;
    rfb->GotCopyRect = got_copy;
    rfb->FinishedFrameBufferUpdate = finished_update;
    rfb->GotCursorShape = got_cursor;
    rfb->GotXCutText = got_cut_text;
    rfb->GetPassword = get_password;
    rfb->GetCredential = get_credential;
    rfb->MallocFrameBuffer = alloc_framebuffer;
    rfb->serverHost = strdup(params->host ? params->host : "");
    rfb->serverPort = params->port;
    choose_encodings(rfb, params->host);

    install_log_handler();
    t_opening = v;
    const rfbBool connected = rfbInitClient(rfb, NULL, NULL);
    t_opening = NULL;
    if (v->certs_path[0]) {
        unlink(v->certs_path);
        v->certs_path[0] = '\0';
    }

    if (!connected) {
        nx_emit_event(src, &(nx_event) { .type = NX_EVENT_ERROR, .message = v->auth_failed
            ? "VNC authentication failed" : "Unable to connect to the VNC server" });
        return -1;
    }

    v->rfb = rfb;
    const int on = 1, idle = 60, interval = 20, probes = 6;
    setsockopt(rfb->sock, SOL_SOCKET, SO_KEEPALIVE, (const void*)&on, sizeof(on));
    setsockopt(rfb->sock, IPPROTO_TCP, TCP_KEEPIDLE, (const void*)&idle, sizeof(idle));
    setsockopt(rfb->sock, IPPROTO_TCP, TCP_KEEPINTVL, (const void*)&interval, sizeof(interval));
    setsockopt(rfb->sock, IPPROTO_TCP, TCP_KEEPCNT, (const void*)&probes, sizeof(probes));
    LOG_DEBUG("[vnc] connected to %s:%u (%s), %dx%d", params->host, params->port,
             rfb->desktopName ? rfb->desktopName : "", rfb->width, rfb->height);

#ifdef NX_HAVE_XCAPTURE
    const char* display = nx_param(params, "capture-display");
    if (display && *display) v->capture = nx_xcapture_start(src, display);
#endif

    if (pthread_create(&v->thread, NULL, vnc_thread, v) != 0) {
        nx_emit_event(src, &(nx_event) { .type = NX_EVENT_ERROR, .message = "Failed to start the VNC reader" });
        return -1;
    }
    v->thread_started = true;
    return 0;
}

static void vnc_close(nx_source* src) {
    vnc_t* v = src->data;
    if (!v) return;
    v->stop = true;
#ifdef NX_HAVE_XCAPTURE
    nx_xcapture_stop(v->capture);
#endif
    if (v->thread_started) pthread_join(v->thread, NULL);
    if (v->rfb) rfbClientCleanup(v->rfb);
    vnc_free(v);
    src->data = NULL;
}

static void click(const vnc_t* v, const int x, const int y, const int mask) {
    SendPointerEvent(v->rfb, x, y, v->buttons | mask);
    SendPointerEvent(v->rfb, x, y, v->buttons);
}

static void vnc_input(nx_source* src, const nx_input_event* event) {
    vnc_t* v = src->data;
    if (!v || !v->rfb || v->stop) return;

    pthread_mutex_lock(&v->write_lock);
    switch (event->type) {
        case NX_INPUT_KEY:
            if (!event->scancode || !SendExtendedKeyEvent(v->rfb, event->keysym, event->scancode, event->pressed))
                SendKeyEvent(v->rfb, event->keysym, event->pressed);
            break;

        case NX_INPUT_BUTTON:
            if (event->button < 0 || event->button > 2) break;
            if (event->pressed) v->buttons |= 1 << event->button;
            else v->buttons &= ~(1 << event->button);
            SendPointerEvent(v->rfb, event->x, event->y, v->buttons);
            break;

        case NX_INPUT_POINTER:
            SendPointerEvent(v->rfb, event->x, event->y, v->buttons);
            v->wheel_x += event->wheel_x;
            v->wheel_y += event->wheel_y;
            for (; v->wheel_y <= -WHEEL_NOTCH; v->wheel_y += WHEEL_NOTCH) click(v, event->x, event->y, MASK_WHEEL_UP);
            for (; v->wheel_y >= WHEEL_NOTCH; v->wheel_y -= WHEEL_NOTCH) click(v, event->x, event->y, MASK_WHEEL_DOWN);
            for (; v->wheel_x <= -WHEEL_NOTCH; v->wheel_x += WHEEL_NOTCH) click(v, event->x, event->y, MASK_WHEEL_LEFT);
            for (; v->wheel_x >= WHEEL_NOTCH; v->wheel_x -= WHEEL_NOTCH) click(v, event->x, event->y, MASK_WHEEL_RIGHT);
            break;
    }
    pthread_mutex_unlock(&v->write_lock);
}

static void vnc_resize(nx_source* src, const nx_monitor_layout* layout) {
    vnc_t* v = src->data;
    if (!v || layout->count < 1) return;
    pthread_mutex_lock(&v->write_lock);
    v->want_width = layout->monitors[0].width;
    v->want_height = layout->monitors[0].height;
    v->resize_wanted = true;
    pthread_mutex_unlock(&v->write_lock);
}

static void vnc_watch(nx_source* src, const bool watched) {
    vnc_t* v = src->data;
    if (!v || !v->rfb || v->stop) return;
    pthread_mutex_lock(&v->write_lock);
    v->unwatched = !watched;
    if (watched) {
        v->rfb->supportedMessages.client2server[rfbFramebufferUpdateRequest / 8] |= (uint8_t) (1 << (rfbFramebufferUpdateRequest % 8));
        if (!v->capture) SendFramebufferUpdateRequest(v->rfb, 0, 0, v->rfb->width, v->rfb->height, FALSE);
    } else {
        v->rfb->supportedMessages.client2server[rfbFramebufferUpdateRequest / 8] &= (uint8_t) ~(1 << (rfbFramebufferUpdateRequest % 8));
    }
    pthread_mutex_unlock(&v->write_lock);
#ifdef NX_HAVE_XCAPTURE
    nx_xcapture_watch(v->capture, watched);
#endif
}

const nx_source_ops nx_source_vnc = {
    .name = "vnc",
    .open = vnc_open,
    .close = vnc_close,
    .input = vnc_input,
    .resize = vnc_resize,
    .clipboard = vnc_clipboard,
    .watch = vnc_watch,
};
