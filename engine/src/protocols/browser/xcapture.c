#include "xcapture.h"
#include "log.h"

#include <xcb/damage.h>
#include <xcb/shm.h>
#include <xcb/xcb.h>
#include <xcb/xfixes.h>

#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/ipc.h>
#include <sys/shm.h>
#include <time.h>

#define SETTLE_US 1000
#define MIN_INTERVAL_US 4000
#define POLL_MS 100
#define UNWATCHED_POLL_MS 20

struct nx_xcapture {
    nx_source* src;
    xcb_connection_t* conn;
    xcb_window_t root;
    xcb_damage_damage_t damage;
    xcb_xfixes_region_t region;
    uint8_t damage_event, xfixes_event;

    xcb_shm_seg_t seg;
    uint8_t* pixels;
    int width, height;

    pthread_t thread;
    bool thread_started;
    atomic_bool stop;
    atomic_bool unwatched;
    atomic_bool refresh;
};

static uint64_t now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t) ts.tv_sec * 1000000u + (uint64_t) ts.tv_nsec / 1000u;
}

static void release_image(nx_xcapture* c) {
    if (!c->pixels) return;
    xcb_shm_detach(c->conn, c->seg);
    shmdt(c->pixels);
    c->pixels = NULL;
}

static bool create_image(nx_xcapture* c) {
    release_image(c);

    xcb_get_geometry_reply_t* geometry = xcb_get_geometry_reply(c->conn, xcb_get_geometry(c->conn, c->root), NULL);
    if (!geometry) return false;
    c->width = geometry->width;
    c->height = geometry->height;
    free(geometry);

    const int id = shmget(IPC_PRIVATE, (size_t) c->width * (size_t) c->height * 4, IPC_CREAT | 0600);
    if (id < 0) return false;
    uint8_t* pixels = shmat(id, NULL, 0);
    if (pixels == (void*) -1) {
        shmctl(id, IPC_RMID, NULL);
        return false;
    }

    c->seg = xcb_generate_id(c->conn);
    xcb_generic_error_t* error = xcb_request_check(c->conn, xcb_shm_attach_checked(c->conn, c->seg, (uint32_t) id, 0));
    shmctl(id, IPC_RMID, NULL);
    if (error) {
        free(error);
        shmdt(pixels);
        return false;
    }
    c->pixels = pixels;
    return true;
}

static bool grab_rows(const nx_xcapture* c, const int y, const int h) {
    xcb_shm_get_image_cookie_t cookie = xcb_shm_get_image(c->conn, c->root, 0, (int16_t) y, (uint16_t) c->width, (uint16_t) h,
                                                          ~0u, XCB_IMAGE_FORMAT_Z_PIXMAP, c->seg,
                                                          (uint32_t) y * (uint32_t) c->width * 4);
    xcb_shm_get_image_reply_t* reply = xcb_shm_get_image_reply(c->conn, cookie, NULL);
    if (!reply) return false;
    free(reply);
    return true;
}

static void emit_all(nx_xcapture* c) {
    if (!create_image(c) || !grab_rows(c, 0, c->height)) return;
    const nx_rect all = { 0, 0, c->width, c->height };
    nx_emit_frame(c->src, 0, c->pixels, (size_t) c->width * 4, c->width, c->height, &all, 1);
}

static void emit_damage(nx_xcapture* c) {
    xcb_damage_subtract(c->conn, c->damage, XCB_NONE, c->region);
    xcb_xfixes_fetch_region_reply_t* reply = xcb_xfixes_fetch_region_reply(c->conn, xcb_xfixes_fetch_region(c->conn, c->region), NULL);
    if (!reply) return;

    const xcb_rectangle_t* rects = xcb_xfixes_fetch_region_rectangles(reply);
    int count = xcb_xfixes_fetch_region_rectangles_length(reply);
    nx_rect dirty[NX_MAX_DIRTY_RECTS];
    int dirty_count = 0;
    bool ok = c->pixels != NULL;

    if (count > NX_MAX_DIRTY_RECTS) {
        rects = &reply->extents;
        count = 1;
    }
    for (int i = 0; ok && i < count; i++) {
        nx_rect r = { rects[i].x, rects[i].y, rects[i].width, rects[i].height };
        if (r.x < 0) { r.w += r.x; r.x = 0; }
        if (r.y < 0) { r.h += r.y; r.y = 0; }
        if (r.x + r.w > c->width) r.w = c->width - r.x;
        if (r.y + r.h > c->height) r.h = c->height - r.y;
        if (r.w <= 0 || r.h <= 0) continue;
        ok = grab_rows(c, r.y, r.h);
        dirty[dirty_count++] = r;
    }
    free(reply);

    if (!ok) emit_all(c);
    else if (dirty_count) nx_emit_frame(c->src, 0, c->pixels, (size_t) c->width * 4, c->width, c->height, dirty, dirty_count);
}

static void emit_cursor(const nx_xcapture* c) {
    xcb_xfixes_get_cursor_image_reply_t* image =
        xcb_xfixes_get_cursor_image_reply(c->conn, xcb_xfixes_get_cursor_image(c->conn), NULL);
    if (!image) return;

    const uint32_t* argb = xcb_xfixes_get_cursor_image_cursor_image(image);
    const int pixels = image->width * image->height;
    uint8_t* rgba = pixels > 0 ? malloc((size_t) pixels * 4) : NULL;
    for (int i = 0; rgba && i < pixels; i++) {
        const uint32_t p = argb[i], a = p >> 24;
        rgba[i * 4 + 0] = (uint8_t) (a ? ((p >> 16) & 0xff) * 255 / a : 0);
        rgba[i * 4 + 1] = (uint8_t) (a ? ((p >> 8) & 0xff) * 255 / a : 0);
        rgba[i * 4 + 2] = (uint8_t) (a ? (p & 0xff) * 255 / a : 0);
        rgba[i * 4 + 3] = (uint8_t) a;
    }
    nx_cursor cursor = { .width = rgba ? image->width : 0, .height = rgba ? image->height : 0,
                         .hot_x = image->xhot, .hot_y = image->yhot, .rgba = rgba };
    nx_emit_cursor(c->src, &cursor);
    free(rgba);
    free(image);
}

static void* capture_thread(void* arg) {
    nx_xcapture* c = arg;
    struct pollfd fd = { .fd = xcb_get_file_descriptor(c->conn), .events = POLLIN };
    uint64_t damaged_us = 0, captured_us = 0;

    emit_all(c);
    emit_cursor(c);

    while (!c->stop && !xcb_connection_has_error(c->conn)) {
        xcb_flush(c->conn);
        xcb_generic_event_t* event;
        bool resized = false, cursor = false;
        while ((event = xcb_poll_for_event(c->conn)) != NULL) {
            const uint8_t type = event->response_type & 0x7f;
            if (type == c->damage_event + XCB_DAMAGE_NOTIFY) {
                if (!damaged_us) damaged_us = now_us();
            } else if (type == c->xfixes_event + XCB_XFIXES_CURSOR_NOTIFY) {
                cursor = true;
            } else if (type == XCB_CONFIGURE_NOTIFY && ((xcb_configure_notify_event_t*) event)->window == c->root) {
                xcb_configure_notify_event_t* configure = (xcb_configure_notify_event_t*) event;
                resized = resized || configure->width != c->width || configure->height != c->height;
            }
            free(event);
        }

        if (cursor) emit_cursor(c);
        if (c->unwatched) {
            damaged_us = 0;
            poll(&fd, 1, UNWATCHED_POLL_MS);
            continue;
        }
        if (atomic_exchange(&c->refresh, false)) resized = true;
        if (resized) {
            xcb_damage_subtract(c->conn, c->damage, XCB_NONE, XCB_NONE);
            emit_all(c);
            damaged_us = 0;
            captured_us = now_us();
            continue;
        }

        int wait_ms = POLL_MS;
        if (damaged_us) {
            const uint64_t now = now_us();
            uint64_t due = damaged_us + SETTLE_US;
            if (captured_us + MIN_INTERVAL_US > due) due = captured_us + MIN_INTERVAL_US;
            if (now >= due) {
                damaged_us = 0;
                captured_us = now;
                emit_damage(c);
                continue;
            }
            wait_ms = (int) ((due - now + 999) / 1000);
        }
        poll(&fd, 1, wait_ms);
    }

    if (!c->stop) LOG_WARN("[xcapture] the connection to the X display was lost");
    return NULL;
}

nx_xcapture* nx_xcapture_start(nx_source* src, const char* display) {
    nx_xcapture* c = calloc(1, sizeof(*c));
    if (!c) return NULL;
    c->src = src;

    int screen_number = 0;
    c->conn = xcb_connect(display, &screen_number);
    const char* missing = NULL;
    if (xcb_connection_has_error(c->conn)) missing = "no connection";

    const xcb_query_extension_reply_t* damage = missing ? NULL : xcb_get_extension_data(c->conn, &xcb_damage_id);
    const xcb_query_extension_reply_t* xfixes = missing ? NULL : xcb_get_extension_data(c->conn, &xcb_xfixes_id);
    const xcb_query_extension_reply_t* shm = missing ? NULL : xcb_get_extension_data(c->conn, &xcb_shm_id);
    if (!missing && !(damage && damage->present)) missing = "no DAMAGE extension";
    if (!missing && !(xfixes && xfixes->present)) missing = "no XFIXES extension";
    if (!missing && !(shm && shm->present)) missing = "no MIT-SHM extension";

    if (!missing) {
        free(xcb_damage_query_version_reply(c->conn, xcb_damage_query_version(c->conn, 1, 1), NULL));
        free(xcb_xfixes_query_version_reply(c->conn, xcb_xfixes_query_version(c->conn, 4, 0), NULL));
        xcb_shm_query_version_reply_t* version = xcb_shm_query_version_reply(c->conn, xcb_shm_query_version(c->conn), NULL);
        if (!version) missing = "MIT-SHM does not answer";
        free(version);
    }

    xcb_screen_iterator_t screens = missing ? (xcb_screen_iterator_t) { 0 } : xcb_setup_roots_iterator(xcb_get_setup(c->conn));
    for (int i = 0; !missing && i < screen_number && screens.rem; i++) xcb_screen_next(&screens);
    if (!missing && (!screens.data || screens.data->root_depth != 24)) missing = "the screen is not 24 bits deep";

    if (!missing) {
        c->root = screens.data->root;
        c->damage_event = damage->first_event;
        c->xfixes_event = xfixes->first_event;
        if (!create_image(c)) missing = "shared memory cannot be attached";
    }
    if (missing) {
        LOG_WARN("[xcapture] display %s cannot be read directly: %s", display ? display : "", missing);
        nx_xcapture_stop(c);
        return NULL;
    }

    const uint32_t events = XCB_EVENT_MASK_STRUCTURE_NOTIFY;
    xcb_change_window_attributes(c->conn, c->root, XCB_CW_EVENT_MASK, &events);
    c->damage = xcb_generate_id(c->conn);
    xcb_damage_create(c->conn, c->damage, c->root, XCB_DAMAGE_REPORT_LEVEL_NON_EMPTY);
    c->region = xcb_generate_id(c->conn);
    xcb_xfixes_create_region(c->conn, c->region, 0, NULL);
    xcb_xfixes_select_cursor_input(c->conn, c->root, XCB_XFIXES_CURSOR_NOTIFY_MASK_DISPLAY_CURSOR);
    xcb_flush(c->conn);

    if (pthread_create(&c->thread, NULL, capture_thread, c) != 0) {
        nx_xcapture_stop(c);
        return NULL;
    }
    c->thread_started = true;
    LOG_DEBUG("[xcapture] reading display %s directly, %dx%d", display ? display : "", c->width, c->height);
    return c;
}

void nx_xcapture_watch(nx_xcapture* c, const bool watched) {
    if (!c) return;
    if (watched) c->refresh = true;
    c->unwatched = !watched;
}

void nx_xcapture_stop(nx_xcapture* c) {
    if (!c) return;
    c->stop = true;
    if (c->thread_started) pthread_join(c->thread, NULL);
    if (c->conn) {
        if (!xcb_connection_has_error(c->conn)) release_image(c);
        else if (c->pixels) shmdt(c->pixels);
        xcb_disconnect(c->conn);
    }
    free(c);
}
