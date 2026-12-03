#include "source.h"
#include "demo_font.h"
#include "demo_logo_png.h"
#include "log.h"

#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <zlib.h>

#define BAR_BITS 48
#define BAR_CELL 16
#define BACKGROUND 0xff1c1f26u
#define FOREGROUND 0xffd1d6e0u
#define LINE_HEIGHT 20
#define HUD_LINES 4
#define HUD_X 24
#define HUD_Y 40
#define HUD_COLS 48

#define DEMO_BACKGROUND 0xff181d2cu
#define PANEL_W 260
#define PANEL_H 104
#define PANEL_ROWS 5
#define PANEL_COLS ((PANEL_W - 10) / NX_FONT_W)
#define PANEL_TEXT_X 10
#define PANEL_TEXT_Y 4
#define PANEL_ROW_HEIGHT 18
#define PANEL_MIN_INTERVAL_MS 100
#define LOGO_SCREEN_RATIO 0.28
#define LOGO_VELOCITY_X 220.0
#define LOGO_VELOCITY_Y 165.0
#define LOGO_GRAVITY 2600.0
#define LOGO_RESTITUTION 0.45
#define LOGO_FLOOR_FRICTION 0.8
#define LOGO_REST_VELOCITY 90.0
#define LOGO_MAX_THROW_VELOCITY 4000.0
#define LOGO_REST_DURATION 1.5
#define LOGO_MAX_FALL_DURATION 8.0
#define MOD_SHIFT 1
#define MOD_CTRL 2
#define MOD_ALT 4
#define MOD_SUPER 8

typedef enum { SCENE_LOGO, SCENE_STATIC, SCENE_TYPING, SCENE_SCROLL, SCENE_VIDEO, SCENE_MIXED, SCENE_PHOTO } scene_t;

#define MIXED_TYPING 120
#define MIXED_SCROLL 60
#define MIXED_PAUSE 60
#define MIXED_VIDEO 60
typedef enum { LOGO_BOUNCING, LOGO_HELD, LOGO_FALLING } logo_mode;

typedef struct {
    logo_mode mode;
    double grab_x, grab_y;
    double direction_x;
    double rest_time, fall_time;
    double x, y, vx, vy;
    int width, height;
    uint32_t* pixels;
    uint32_t* on_background;
} logo_t;

typedef struct {
    nx_source* src;
    pthread_t thread;
    bool thread_started;
    atomic_bool stop;

    pthread_mutex_t lock;
    int pending_w, pending_h;
    int pointer_x, pointer_y, buttons;
    uint32_t keysym;
    bool key_pressed;
    bool input_changed;
    int modifiers, presses, press_x, press_y;
    char last_key[64];
    int pending_dpi;

    scene_t scene;
    bool stamp;
    bool tone;
    uint64_t tone_position;
    int fps;
    long freeze;
    int pause;

    int width, height;
    uint32_t* fb;
    uint32_t* page;
    uint32_t* noise;
    uint32_t rng;
    long frame;
    int type_col, type_row;

    logo_t logo;
    uint32_t* logo_source;
    int logo_source_w, logo_source_h;
    int handled_presses;
    int shown_fps, lag_ms;
    long frames_at_sample, shown_frames;
    uint64_t sampled_ms, panel_ms;
    char panel[PANEL_ROWS][PANEL_COLS + 1];

    nx_rect dirty[8];
    int dirty_count;
} demo_t;

static const char* const WORDS[] = {
    "const", "session", "return", "engine", "await", "function", "buffer", "socket", "stream", "if", "else",
    "for", "while", "frame", "encode", "packet", "=>", "{", "}", "();", "nexterm", "control", "plane",
    "latency", "0x7f", "null", "true", "render", "display", "import", "static", "void",
};

static const uint32_t TEXT_COLORS[] = { 0xffd1d6e0u, 0xff8cbffau, 0xffcc99f2u, 0xff99d999u, 0xfff2bf73u };

static uint32_t rnd(demo_t* d) {
    d->rng ^= d->rng << 13;
    d->rng ^= d->rng >> 17;
    d->rng ^= d->rng << 5;
    return d->rng;
}

static uint32_t blend(const uint32_t dst, const uint32_t src, const unsigned alpha) {
    const unsigned inv = 255 - alpha;
    const unsigned r = (((src >> 16) & 255) * alpha + ((dst >> 16) & 255) * inv) / 255;
    const unsigned g = (((src >> 8) & 255) * alpha + ((dst >> 8) & 255) * inv) / 255;
    const unsigned b = ((src & 255) * alpha + (dst & 255) * inv) / 255;
    return 0xff000000u | (r << 16) | (g << 8) | b;
}

static void fill_rect(uint32_t* px, const int pw, const int ph, int x, int y, int w, int h, const uint32_t color) {
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > pw) w = pw - x;
    if (y + h > ph) h = ph - y;
    for (int row = y; row < y + h; row++)
        for (int col = x; col < x + w; col++) px[(size_t) row * pw + col] = color;
}

static void draw_char(uint32_t* px, const int pw, const int ph, const int x, const int y, const char ch, const uint32_t color) {
    if (ch < 32 || ch > 126) return;
    const unsigned char* glyph = nx_font[ch - 32];
    for (int gy = 0; gy < NX_FONT_H; gy++) {
        const int py = y + gy;
        if (py < 0 || py >= ph) continue;
        for (int gx = 0; gx < NX_FONT_W; gx++) {
            const int ppx = x + gx;
            const unsigned alpha = glyph[gy * NX_FONT_W + gx];
            if (!alpha || ppx < 0 || ppx >= pw) continue;
            uint32_t* p = &px[(size_t) py * pw + ppx];
            *p = blend(*p, color, alpha);
        }
    }
}

static int draw_text(uint32_t* px, const int pw, const int ph, int x, const int y, const char* text, const uint32_t color) {
    for (; *text; text++, x += NX_FONT_W) draw_char(px, pw, ph, x, y, *text, color);
    return x;
}

static void draw_code_line(demo_t* d, uint32_t* px, const int pw, const int ph, int x, const int y) {
    x += (int) (rnd(d) % 5) * 32;
    const int count = 4 + (int) (rnd(d) % 12);
    for (int i = 0; i < count && x < pw - 200; i++) {
        const char* word = WORDS[rnd(d) % (sizeof(WORDS) / sizeof(*WORDS))];
        const uint32_t color = TEXT_COLORS[rnd(d) % 5];
        x = draw_text(px, pw, ph, x, y, word, color) + NX_FONT_W;
    }
}

static void draw_background_line(demo_t* d, uint32_t* px, const int pw, const int ph, const int line, const int y) {
    d->rng = 4242u + (uint32_t) line * 2654435761u;
    if (!d->rng) d->rng = 1;
    draw_code_line(d, px, pw, ph, 24, y);
}

static void mark(demo_t* d, const int x, const int y, const int w, const int h) {
    if (d->dirty_count == (int) (sizeof(d->dirty) / sizeof(*d->dirty))) {
        d->dirty[0] = (nx_rect) { 0, 0, d->width, d->height };
        d->dirty_count = 1;
        return;
    }
    d->dirty[d->dirty_count++] = (nx_rect) { x, y, w, h };
}

static void build_page(demo_t* d) {
    const int w = d->width, h = d->height;
    d->page = malloc((size_t) w * h * 3 * sizeof(uint32_t));
    if (!d->page) return;
    fill_rect(d->page, w, h * 3, 0, 0, w, h * 3, BACKGROUND);
    for (int pass = 0; pass < 2; pass++) {
        d->rng = 777;
        for (int y = 0; y < h * 2; y += LINE_HEIGHT) {
            if (pass == 1 && y > h) break;
            draw_code_line(d, d->page, w, h * 3, 24, y + (pass ? h * 2 : 0));
        }
    }
}

static void build_noise(demo_t* d) {
    const int cell = 12;
    const int w = d->width, h = d->height, sw = w / cell + 2, sh = h / cell + 2;
    uint32_t* coarse = malloc((size_t) sw * sh * sizeof(uint32_t));
    d->noise = malloc((size_t) w * h * sizeof(uint32_t));
    if (!coarse || !d->noise) {
        free(coarse);
        free(d->noise);
        d->noise = NULL;
        return;
    }
    for (int i = 0; i < sw * sh; i++) coarse[i] = rnd(d) & 0xffffff;

    for (int y = 0; y < h; y++) {
        const int cy = y / cell, fy = y % cell;
        for (int x = 0; x < w; x++) {
            const int cx = x / cell, fx = x % cell;
            uint32_t out = 0xff000000u;
            const int grain = (int) (rnd(d) % 17) - 8;
            for (int shift = 0; shift <= 16; shift += 8) {
                const int a = (int) ((coarse[cy * sw + cx] >> shift) & 255), b = (int) ((coarse[cy * sw + cx + 1] >> shift) & 255);
                const int c = (int) ((coarse[(cy + 1) * sw + cx] >> shift) & 255), e = (int) ((coarse[(cy + 1) * sw + cx + 1] >> shift) & 255);
                const int top = a * (cell - fx) + b * fx, bottom = c * (cell - fx) + e * fx;
                const int v = (top * (cell - fy) + bottom * fy) / (cell * cell) + grain;
                out |= (uint32_t) (v < 0 ? 0 : v > 255 ? 255 : v) << shift;
            }
            d->noise[(size_t) y * w + x] = out;
        }
    }
    free(coarse);
}

static void video_window(const demo_t* d, int* x, int* y, int* w, int* h) {
    *w = (d->width * 2 / 3) & ~15;
    *h = (d->height * 2 / 3) & ~15;
    *x = ((d->width - *w) / 2) & ~15;
    *y = ((d->height - *h) / 2) & ~3;
}

static uint32_t be32(const unsigned char* p) {
    return (uint32_t) p[0] << 24 | (uint32_t) p[1] << 16 | (uint32_t) p[2] << 8 | (uint32_t) p[3];
}

static bool decode_logo(demo_t* d) {
    const unsigned char* png = nx_demo_logo_png;
    size_t size = sizeof(nx_demo_logo_png), at = 8, packed_size = 0;
    if (size < 33 || memcmp(png, "\x89PNG\r\n\x1a\n", 8) != 0) return false;
    const int w = (int) be32(png + 16), h = (int) be32(png + 20);
    if (w <= 0 || h <= 0 || w > 4096 || h > 4096 || png[24] != 8 || png[25] != 6 || png[28] != 0) return false;

    unsigned char* packed = malloc(size);
    const size_t stride = (size_t) w * 4, raw_size = (stride + 1) * (size_t) h;
    unsigned char* raw = malloc(raw_size);
    uint32_t* out = malloc((size_t) w * (size_t) h * sizeof(uint32_t));
    bool ok = packed && raw && out;
    while (ok && at + 12 <= size) {
        const size_t length = be32(png + at);
        if (at + 12 + length > size) break;
        if (memcmp(png + at + 4, "IDAT", 4) == 0) {
            memcpy(packed + packed_size, png + at + 8, length);
            packed_size += length;
        }
        at += 12 + length;
    }
    uLongf got = (uLongf) raw_size;
    ok = ok && uncompress(raw, &got, packed, (uLong) packed_size) == Z_OK && got == raw_size;

    for (int y = 0; ok && y < h; y++) {
        unsigned char* line = raw + (size_t) y * (stride + 1) + 1;
        const unsigned char* above = y ? line - stride - 1 : NULL;
        const int filter = line[-1];
        for (size_t i = 0; i < stride; i++) {
            int a = i >= 4 ? line[i - 4] : 0, b = above ? above[i] : 0, c = above && i >= 4 ? above[i - 4] : 0, add = 0;
            if (filter == 1) add = a;
            else if (filter == 2) add = b;
            else if (filter == 3) add = (a + b) / 2;
            else if (filter == 4) {
                const int p = a + b - c, pa = abs(p - a), pb = abs(p - b), pc = abs(p - c);
                add = pa <= pb && pa <= pc ? a : pb <= pc ? b : c;
            } else if (filter != 0) ok = false;
            line[i] = (unsigned char) (line[i] + add);
        }
        for (int x = 0; ok && x < w; x++) {
            const unsigned char* p = line + (size_t) x * 4;
            const unsigned alpha = p[3];
            out[(size_t) y * (size_t) w + (size_t) x] = alpha << 24 | (p[0] * alpha / 255) << 16
                | (p[1] * alpha / 255) << 8 | (p[2] * alpha / 255);
        }
    }
    free(packed);
    free(raw);
    if (!ok) { free(out); return false; }
    d->logo_source = out;
    d->logo_source_w = w;
    d->logo_source_h = h;
    return true;
}

static uint32_t logo_sample(const demo_t* d, double x0, double y0, double x1, double y1) {
    const int sw = d->logo_source_w, sh = d->logo_source_h;
    if (x1 - x0 < 1) { const double mid = (x0 + x1) / 2; x0 = mid - 0.5; x1 = mid + 0.5; }
    if (y1 - y0 < 1) { const double mid = (y0 + y1) / 2; y0 = mid - 0.5; y1 = mid + 0.5; }
    double sum[4] = { 0, 0, 0, 0 }, area = 0;
    for (int y = (int) floor(y0); y < (int) ceil(y1); y++) {
        const double hy = fmin(y1, y + 1.0) - fmax(y0, y);
        const int cy = y < 0 ? 0 : y >= sh ? sh - 1 : y;
        for (int x = (int) floor(x0); x < (int) ceil(x1); x++) {
            const double weight = hy * (fmin(x1, x + 1.0) - fmax(x0, x));
            const int cx = x < 0 ? 0 : x >= sw ? sw - 1 : x;
            const uint32_t p = d->logo_source[(size_t) cy * (size_t) sw + (size_t) cx];
            for (int i = 0; i < 4; i++) sum[i] += weight * ((p >> (i * 8)) & 255);
            area += weight;
        }
    }
    uint32_t out = 0;
    for (int i = 0; i < 4 && area > 0; i++) out |= (uint32_t) (sum[i] / area + 0.5) << (i * 8);
    return out;
}

static uint32_t blend_logo(const uint32_t under, const uint32_t p) {
    const unsigned alpha = p >> 24;
    uint32_t out = 0xff000000u;
    for (int shift = 0; shift < 24; shift += 8) {
        const unsigned value = ((under >> shift) & 255) * (255 - alpha) / 255 + ((p >> shift) & 255);
        out |= (value > 255 ? 255u : value) << shift;
    }
    return out;
}

static void logo_rescale(demo_t* d) {
    logo_t* logo = &d->logo;
    free(logo->pixels);
    free(logo->on_background);
    logo->pixels = logo->on_background = NULL;
    const double scale = d->logo_source ? d->width * LOGO_SCREEN_RATIO / d->logo_source_w : 0;
    logo->width = d->logo_source ? (int) ceil(d->logo_source_w * scale) : (int) (d->width * LOGO_SCREEN_RATIO);
    logo->height = d->logo_source ? (int) ceil(d->logo_source_h * scale) : logo->width / 6;
    if (logo->width < 1) logo->width = 1;
    if (logo->height < 1) logo->height = 1;
    if (d->logo_source) logo->pixels = malloc((size_t) logo->width * (size_t) logo->height * sizeof(uint32_t));
    for (int y = 0; logo->pixels && y < logo->height; y++)
        for (int x = 0; x < logo->width; x++)
            logo->pixels[(size_t) y * (size_t) logo->width + (size_t) x] =
                logo_sample(d, x / scale, y / scale, (x + 1) / scale, (y + 1) / scale);
    if (logo->pixels) logo->on_background = malloc((size_t) logo->width * (size_t) logo->height * sizeof(uint32_t));
    for (size_t i = 0; logo->on_background && i < (size_t) logo->width * (size_t) logo->height; i++)
        logo->on_background[i] = logo->pixels[i] >> 24 ? blend_logo(DEMO_BACKGROUND, logo->pixels[i]) : DEMO_BACKGROUND;

    if (logo->x < 0) {
        logo->x = (d->width - logo->width) / 2.0;
        logo->y = (d->height - logo->height) / 2.0;
    }
    const double max_x = d->width - logo->width, max_y = d->height - logo->height;
    if (logo->x > max_x) logo->x = max_x;
    if (logo->y > max_y) logo->y = max_y;
    if (logo->x < 0) logo->x = 0;
    if (logo->y < 0) logo->y = 0;
}

static double clampd(const double value, const double min, const double max) {
    return value > max ? max : value < min ? min : value;
}

static void logo_advance(logo_t* logo, const int width, const int height, const double elapsed) {
    const double max_x = width - logo->width, max_y = height - logo->height;
    logo->x += logo->vx * elapsed;
    logo->y += logo->vy * elapsed;
    if (logo->x <= 0) { logo->x = 0; logo->vx = fabs(logo->vx); }
    else if (logo->x >= max_x) { logo->x = max_x; logo->vx = -fabs(logo->vx); }
    if (logo->y <= 0) { logo->y = 0; logo->vy = fabs(logo->vy); }
    else if (logo->y >= max_y) { logo->y = max_y; logo->vy = -fabs(logo->vy); }
}

static void logo_hold(logo_t* logo, const int width, const int height, const int mouse_x, const int mouse_y, const double elapsed) {
    const double x = clampd(mouse_x - logo->grab_x, 0, width - logo->width);
    const double y = clampd(mouse_y - logo->grab_y, 0, height - logo->height);
    logo->vx = clampd((logo->vx + (x - logo->x) / elapsed) / 2, -LOGO_MAX_THROW_VELOCITY, LOGO_MAX_THROW_VELOCITY);
    logo->vy = clampd((logo->vy + (y - logo->y) / elapsed) / 2, -LOGO_MAX_THROW_VELOCITY, LOGO_MAX_THROW_VELOCITY);
    logo->x = x;
    logo->y = y;
}

static void logo_fall(logo_t* logo, const int width, const int height, const double elapsed) {
    const double max_x = width - logo->width, max_y = height - logo->height;
    logo->vy += LOGO_GRAVITY * elapsed;
    logo->x += logo->vx * elapsed;
    logo->y += logo->vy * elapsed;
    logo->fall_time += elapsed;

    if (logo->x <= 0) { logo->x = 0; logo->vx = fabs(logo->vx) * LOGO_RESTITUTION; }
    else if (logo->x >= max_x) { logo->x = max_x; logo->vx = -fabs(logo->vx) * LOGO_RESTITUTION; }
    if (logo->y <= 0) { logo->y = 0; logo->vy = fabs(logo->vy) * LOGO_RESTITUTION; }
    else if (logo->y >= max_y) {
        logo->y = max_y;
        logo->vy = -fabs(logo->vy) * LOGO_RESTITUTION;
        logo->vx *= LOGO_FLOOR_FRICTION;
        if (fabs(logo->vy) < LOGO_REST_VELOCITY) {
            logo->vy = 0;
            logo->rest_time += elapsed;
        }
    }
    if (fabs(logo->vx) > 1) logo->direction_x = logo->vx < 0 ? -1 : 1;

    if (logo->rest_time >= LOGO_REST_DURATION || logo->fall_time >= LOGO_MAX_FALL_DURATION) {
        logo->mode = LOGO_BOUNCING;
        logo->vx = logo->direction_x * LOGO_VELOCITY_X;
        logo->vy = -LOGO_VELOCITY_Y;
    }
}

static int modifier_of(const uint32_t keysym) {
    switch (keysym) {
        case 0xffe1: case 0xffe2: return MOD_SHIFT;
        case 0xffe3: case 0xffe4: return MOD_CTRL;
        case 0xffe9: case 0xffea: return MOD_ALT;
        case 0xffeb: case 0xffec: return MOD_SUPER;
        default: return 0;
    }
}

static void key_name(const uint32_t keysym, char* buffer, const size_t size) {
    static const struct { uint32_t keysym; const char* name; } named[] = {
        { 0x0020, "Space" }, { 0xff08, "Backspace" }, { 0xff09, "Tab" }, { 0xff0d, "Enter" }, { 0xff13, "Pause" },
        { 0xff14, "ScrollLock" }, { 0xff1b, "Escape" }, { 0xff50, "Home" }, { 0xff51, "Left" }, { 0xff52, "Up" },
        { 0xff53, "Right" }, { 0xff54, "Down" }, { 0xff55, "PageUp" }, { 0xff56, "PageDown" }, { 0xff57, "End" },
        { 0xff63, "Insert" }, { 0xff7f, "NumLock" }, { 0xffe5, "CapsLock" }, { 0xffff, "Delete" },
    };
    for (size_t i = 0; i < sizeof(named) / sizeof(*named); i++)
        if (named[i].keysym == keysym) { snprintf(buffer, size, "%s", named[i].name); return; }
    if (keysym >= 0xffbe && keysym <= 0xffc9) snprintf(buffer, size, "F%u", (unsigned) (keysym - 0xffbe + 1));
    else if (keysym > 0x20 && keysym <= 0x7e) snprintf(buffer, size, "%c", (char) keysym);
    else snprintf(buffer, size, "0x%04X", (unsigned) keysym);
}

static bool overlaps(const int ax, const int ay, const int aw, const int ah, const int bx, const int by, const int bw, const int bh) {
    return ax < bx + bw && bx < ax + aw && ay < by + bh && by < ay + ah;
}

static uint64_t monotonic_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t) ts.tv_sec * 1000 + (uint64_t) ts.tv_nsec / 1000000;
}

static void render_logo(demo_t* d, const bool fresh) {
    logo_t* logo = &d->logo;
    const int w = d->width, h = d->height, panel_y = d->stamp ? BAR_CELL : 0;
    const uint64_t now = monotonic_ms();

    pthread_mutex_lock(&d->lock);
    const int mouse_x = d->pointer_x, mouse_y = d->pointer_y, buttons = d->buttons;
    const int presses = d->presses, press_x = d->press_x, press_y = d->press_y, dpi = d->pending_dpi;
    char key[sizeof(d->last_key)];
    snprintf(key, sizeof(key), "%s", d->last_key);
    pthread_mutex_unlock(&d->lock);

    if (now - d->sampled_ms >= 1000) {
        if (d->sampled_ms) d->shown_fps = (int) ((uint64_t) (d->shown_frames - d->frames_at_sample) * 1000 / (now - d->sampled_ms));
        d->frames_at_sample = d->shown_frames;
        d->sampled_ms = now;
        d->lag_ms = nx_source_lag_ms(d->src);
    }

    const int old_x = (int) floor(logo->x), old_y = (int) floor(logo->y);
    const double elapsed = 1.0 / d->fps;
    if (presses != d->handled_presses) {
        d->handled_presses = presses;
        if ((buttons & 1) && press_x >= logo->x && press_x < logo->x + logo->width
            && press_y >= logo->y && press_y < logo->y + logo->height) {
            if (logo->vx != 0) logo->direction_x = logo->vx < 0 ? -1 : 1;
            logo->mode = LOGO_HELD;
            logo->grab_x = press_x - logo->x;
            logo->grab_y = press_y - logo->y;
            logo->vx = logo->vy = 0;
        }
    }
    if (logo->mode == LOGO_HELD && !(buttons & 1)) {
        logo->mode = LOGO_FALLING;
        logo->rest_time = logo->fall_time = 0;
    }
    if (logo->mode == LOGO_HELD) logo_hold(logo, w, h, mouse_x, mouse_y, elapsed);
    else if (logo->mode == LOGO_FALLING) logo_fall(logo, w, h, elapsed);
    else logo_advance(logo, w, h, elapsed);
    const int x = (int) floor(logo->x), y = (int) floor(logo->y);
    const bool moved = fresh || x != old_x || y != old_y;

    if (moved) {
        fill_rect(d->fb, w, h, old_x, old_y, logo->width, logo->height, DEMO_BACKGROUND);
        for (int ly = 0; logo->pixels && ly < logo->height; ly++) {
            if (y + ly < 0 || y + ly >= h) continue;
            for (int lx = 0; lx < logo->width; lx++) {
                if (x + lx < 0 || x + lx >= w) continue;
                const size_t at = (size_t) ly * (size_t) logo->width + (size_t) lx;
                uint32_t* dst = &d->fb[(size_t) (y + ly) * (size_t) w + (size_t) (x + lx)];
                if (*dst == DEMO_BACKGROUND && logo->on_background) *dst = logo->on_background[at];
                else if (logo->pixels[at] >> 24) *dst = blend_logo(*dst, logo->pixels[at]);
            }
        }
        const int ux = old_x < x ? old_x : x, uy = old_y < y ? old_y : y;
        mark(d, ux, uy, logo->width + abs(x - old_x), logo->height + abs(y - old_y));
    }

    char rows[PANEL_ROWS][PANEL_COLS + 1];
    memset(rows, 0, sizeof(rows));
    d->shown_frames++;
    snprintf(rows[0], sizeof(rows[0]), "%dx%d %ddpi", w, h, dpi);
    snprintf(rows[1], sizeof(rows[1]), "%d fps  %ld frames", d->shown_fps, d->shown_frames);
    if (d->lag_ms >= 0) snprintf(rows[2], sizeof(rows[2]), "%d ms lag", d->lag_ms);
    else snprintf(rows[2], sizeof(rows[2]), "- ms lag");
    snprintf(rows[3], sizeof(rows[3]), "mouse %d,%d %c%c%c", mouse_x, mouse_y,
             buttons & 1 ? 'L' : '-', buttons & 2 ? 'M' : '-', buttons & 4 ? 'R' : '-');
    snprintf(rows[4], sizeof(rows[4]), "key %s", key[0] ? key : "-");

    const bool changed = memcmp(rows, d->panel, sizeof(rows)) != 0 && now - d->panel_ms >= PANEL_MIN_INTERVAL_MS;
    bool covered = moved && (overlaps(old_x, old_y, logo->width, logo->height, 0, panel_y, PANEL_W, PANEL_H)
                             || overlaps(x, y, logo->width, logo->height, 0, panel_y, PANEL_W, PANEL_H));
    if (!changed && !covered && !fresh) return;
    if (changed || fresh) {
        memcpy(d->panel, rows, sizeof(rows));
        d->panel_ms = now;
    }
    fill_rect(d->fb, w, h, 0, panel_y, PANEL_W, PANEL_H, 0xff000000u);
    for (int i = 0; i < PANEL_ROWS; i++)
        draw_text(d->fb, w, h, PANEL_TEXT_X, panel_y + PANEL_TEXT_Y + i * PANEL_ROW_HEIGHT, d->panel[i], 0xffffffffu);
    mark(d, 0, panel_y, PANEL_W, PANEL_H);
}

static void init_scene(demo_t* d) {
    const int w = d->width, h = d->height;
    free(d->page);
    free(d->noise);
    d->page = d->noise = NULL;
    d->frame = 0;
    d->rng = 12345;
    fill_rect(d->fb, w, h, 0, 0, w, h, BACKGROUND);

    switch (d->scene) {
        case SCENE_MIXED:
            build_page(d);
            build_noise(d);
            /* fall through */
        case SCENE_TYPING:
            d->rng = 99;
            for (int y = 60; y < h / 2; y += LINE_HEIGHT) draw_code_line(d, d->fb, w, h, 24, y);
            d->type_row = h / 2 / LINE_HEIGHT + 1;
            d->type_col = 0;
            break;
        case SCENE_SCROLL:
            build_page(d);
            break;
        case SCENE_PHOTO:
            build_noise(d);
            if (d->noise) memcpy(d->fb, d->noise, (size_t) w * h * sizeof(uint32_t));
            break;
        case SCENE_VIDEO: {
            int vx, vy, vw, vh;
            build_page(d);
            build_noise(d);
            if (d->page) memcpy(d->fb, d->page, (size_t) w * h * sizeof(uint32_t));
            video_window(d, &vx, &vy, &vw, &vh);
            fill_rect(d->fb, w, h, vx - 4, vy - 32, vw + 8, vh + 36, 0xff333845u);
            break;
        }
        case SCENE_LOGO:
            fill_rect(d->fb, w, h, 0, 0, w, h, DEMO_BACKGROUND);
            logo_rescale(d);
            break;
        case SCENE_STATIC:
            for (int y = HUD_Y + (HUD_LINES + 2) * LINE_HEIGHT; y < h - LINE_HEIGHT; y += LINE_HEIGHT)
                draw_background_line(d, d->fb, w, h, y, y);
            break;
    }
    mark(d, 0, 0, w, h);
}

static void render_typing(demo_t* d) {
    if (d->frame % 6 != 0) return;
    char ch = (char) ('a' + rnd(d) % 26);
    if (rnd(d) % 6 == 0) ch = ' ';
    const int x = 24 + d->type_col * NX_FONT_W, y = d->type_row * LINE_HEIGHT;
    draw_char(d->fb, d->width, d->height, x, y, ch, FOREGROUND);
    mark(d, x, y, NX_FONT_W, NX_FONT_H);

    if (++d->type_col <= (d->width - 60) / NX_FONT_W) return;
    d->type_col = 0;
    if (++d->type_row <= d->height / LINE_HEIGHT - 2) return;
    d->type_row = 4;
    fill_rect(d->fb, d->width, d->height, 0, 0, d->width, d->height, BACKGROUND);
    mark(d, 0, 0, d->width, d->height);
}

static void render_scroll(demo_t* d) {
    if (!d->page) return;
    const int offset = (int) ((d->frame * 6) % (d->height * 2));
    memcpy(d->fb, d->page + (size_t) offset * d->width, (size_t) d->width * d->height * sizeof(uint32_t));
    mark(d, 0, 0, d->width, d->height);
}

static void render_video(demo_t* d);

static void render_mixed(demo_t* d) {
    const long period = MIXED_TYPING + MIXED_SCROLL + d->pause + MIXED_VIDEO, phase = d->frame % period;
    if (phase < MIXED_TYPING) {
        if (phase == 0 && d->frame) {
            const uint32_t rng = d->rng;
            fill_rect(d->fb, d->width, d->height, 0, 0, d->width, d->height, BACKGROUND);
            d->rng = 99 + (uint32_t) (d->frame / period);
            for (int y = 60; y < d->height / 2; y += LINE_HEIGHT) draw_code_line(d, d->fb, d->width, d->height, 24, y);
            d->rng = rng;
            mark(d, 0, 0, d->width, d->height);
        }
        render_typing(d);
    } else if (phase < MIXED_TYPING + MIXED_SCROLL) {
        render_scroll(d);
    } else if (phase < MIXED_TYPING + MIXED_SCROLL + d->pause) {
        render_typing(d);
    } else {
        render_video(d);
    }
}

static void render_video(demo_t* d) {
    if (!d->noise) return;
    int vx, vy, vw, vh;
    video_window(d, &vx, &vy, &vw, &vh);

    const double t = (double) d->frame / d->fps;
    const int range_x = (d->width - vw) / 2, range_y = (d->height - vh) / 2;
    const int ox = (int) (range_x + (range_x - 20) * sin(t * 0.9));
    const int oy = (int) (range_y + (range_y - 20) * cos(t * 0.7));
    for (int y = 0; y < vh; y++)
        memcpy(d->fb + (size_t) (vy + y) * d->width + vx, d->noise + (size_t) (oy + y) * d->width + ox,
               (size_t) vw * sizeof(uint32_t));

    for (int i = 0; i < 4; i++) {
        const int cx = (int) (vx + vw / 2 + (vw / 2 - 90) * sin(t * (0.8 + i * 0.37) + i));
        const int cy = (int) (vy + vh / 2 + (vh / 2 - 90) * cos(t * (1.1 + i * 0.23) + i * 2));
        const uint32_t color = 0xff000000u | ((uint32_t) (230 - i * 51) << 16) | ((uint32_t) (77 + i * 51) << 8)
            | (uint32_t) (51 + i * 38);
        for (int y = cy - 70; y <= cy + 70; y++) {
            if (y < vy || y >= vy + vh) continue;
            for (int x = cx - 70; x <= cx + 70; x++) {
                if (x < vx || x >= vx + vw || (x - cx) * (x - cx) + (y - cy) * (y - cy) > 70 * 70) continue;
                uint32_t* p = &d->fb[(size_t) y * d->width + x];
                *p = blend(*p, color, 217);
            }
        }
    }
    mark(d, vx, vy, vw, vh);
}

static void draw_hud(demo_t* d, const bool force) {
    pthread_mutex_lock(&d->lock);
    const bool changed = d->input_changed;
    const int px = d->pointer_x, py = d->pointer_y, buttons = d->buttons;
    const uint32_t keysym = d->keysym;
    const bool pressed = d->key_pressed;
    d->input_changed = false;
    pthread_mutex_unlock(&d->lock);
    if (!changed && !force) return;

    char lines[HUD_LINES][HUD_COLS + 1];
    snprintf(lines[0], sizeof(lines[0]), "Nexterm stream demo");
    snprintf(lines[1], sizeof(lines[1]), "display  %dx%d at %d fps", d->width, d->height, d->fps);
    snprintf(lines[2], sizeof(lines[2]), "pointer  %d, %d  buttons %c%c%c", px, py,
             buttons & 1 ? 'L' : '-', buttons & 2 ? 'M' : '-', buttons & 4 ? 'R' : '-');
    if (keysym) snprintf(lines[3], sizeof(lines[3]), "key      0x%04x %s", keysym, pressed ? "down" : "up");
    else snprintf(lines[3], sizeof(lines[3]), "key      none");

    const int w = HUD_COLS * NX_FONT_W, h = HUD_LINES * LINE_HEIGHT;
    fill_rect(d->fb, d->width, d->height, HUD_X, HUD_Y, w, h, BACKGROUND);
    for (int i = 0; i < HUD_LINES; i++)
        draw_text(d->fb, d->width, d->height, HUD_X, HUD_Y + i * LINE_HEIGHT, lines[i], i ? FOREGROUND : 0xff8cbffau);
    mark(d, HUD_X, HUD_Y, w, h);
}

static void draw_barcode(demo_t* d) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    const uint64_t ms = (uint64_t) ts.tv_sec * 1000 + (uint64_t) ts.tv_nsec / 1000000;

    pthread_mutex_lock(&d->lock);
    const unsigned seq = (unsigned) ((d->pointer_y << 10) | (d->pointer_x & 0x3ff)) & 0xffff;
    pthread_mutex_unlock(&d->lock);

    const uint64_t value = ((ms & 0xffffffffu) << 16) | seq;
    for (int bit = 0; bit < BAR_BITS; bit++) {
        const uint32_t color = ((value >> (BAR_BITS - 1 - bit)) & 1) ? 0xffffffffu : 0xff000000u;
        fill_rect(d->fb, d->width, d->height, bit * BAR_CELL, 0, BAR_CELL, BAR_CELL, color);
    }
    mark(d, 0, 0, BAR_BITS * BAR_CELL, BAR_CELL);
}

static bool apply_resize(demo_t* d) {
    pthread_mutex_lock(&d->lock);
    const int w = d->pending_w, h = d->pending_h;
    pthread_mutex_unlock(&d->lock);
    if (w == d->width && h == d->height && d->fb) return false;

    uint32_t* fb = malloc((size_t) w * h * sizeof(uint32_t));
    if (!fb) return false;
    free(d->fb);
    d->fb = fb;
    d->width = w;
    d->height = h;
    d->dirty_count = 0;
    init_scene(d);
    return true;
}

static void emit_tone(demo_t* d) {
    enum { RATE = 48000 };
    int16_t samples[RATE / 20 * 2];
    int count = RATE / d->fps;
    if (count > RATE / 20) count = RATE / 20;
    const bool audible = (d->tone_position / (RATE / 2)) % 2 == 0;
    for (int i = 0; i < count; i++, d->tone_position++) {
        const double phase = (double) (d->tone_position % RATE) * 440.0 * 2.0 * 3.14159265358979 / RATE;
        samples[i * 2] = samples[i * 2 + 1] = (int16_t) (sin(phase) * 8000);
    }
    if (audible) nx_emit_audio_pcm(d->src, samples, (size_t) count, RATE, 2);
}

static void* demo_thread(void* arg) {
    demo_t* d = arg;
    struct timespec next;
    clock_gettime(CLOCK_MONOTONIC, &next);

    while (!d->stop) {
        d->dirty_count = 0;
        const bool fresh = apply_resize(d);
        if (!d->fb) break;

        const bool frozen = d->freeze > 0 && d->frame >= d->freeze && !fresh;
        switch (frozen ? SCENE_STATIC : d->scene) {
            case SCENE_TYPING: if (!fresh) render_typing(d); break;
            case SCENE_MIXED:  if (!fresh) render_mixed(d); break;
            case SCENE_PHOTO:  break;
            case SCENE_SCROLL: render_scroll(d); break;
            case SCENE_VIDEO:  render_video(d); break;
            case SCENE_LOGO:   render_logo(d, fresh); break;
            case SCENE_STATIC: if (!frozen) draw_hud(d, fresh); break;
        }
        if (d->stamp && !frozen) draw_barcode(d);

        if (d->tone) emit_tone(d);
        if (d->dirty_count)
            nx_emit_frame(d->src, 0, (const uint8_t*) d->fb, (size_t) d->width * 4, d->width, d->height,
                          d->dirty, d->dirty_count);
        d->frame++;

        next.tv_nsec += 1000000000L / d->fps;
        if (next.tv_nsec >= 1000000000L) { next.tv_nsec -= 1000000000L; next.tv_sec++; }
        clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next, NULL);
    }
    return NULL;
}

static int clamp(const int v, const int lo, const int hi) { return v < lo ? lo : v > hi ? hi : v; }

static int param_int(const nx_params* params, const char* key, const int fallback) {
    const char* value = nx_param(params, key);
    return value && *value ? (int) strtol(value, NULL, 10) : fallback;
}

static int demo_open(nx_source* src, const nx_params* params) {
    demo_t* d = calloc(1, sizeof(*d));
    if (!d) return -1;
    d->src = src;
    src->data = d;
    pthread_mutex_init(&d->lock, NULL);

    const char* scene = nx_param(params, "scene");
    if (scene && !strcmp(scene, "typing")) d->scene = SCENE_TYPING;
    else if (scene && !strcmp(scene, "scroll")) d->scene = SCENE_SCROLL;
    else if (scene && !strcmp(scene, "video")) d->scene = SCENE_VIDEO;
    else if (scene && !strcmp(scene, "mixed")) d->scene = SCENE_MIXED;
    else if (scene && !strcmp(scene, "photo")) d->scene = SCENE_PHOTO;
    else if (scene && !strcmp(scene, "static")) d->scene = SCENE_STATIC;
    else d->scene = SCENE_LOGO;
    d->pending_dpi = 96;
    d->logo = (logo_t) { .direction_x = 1, .vx = LOGO_VELOCITY_X, .vy = LOGO_VELOCITY_Y, .x = -1 };
    if (d->scene == SCENE_LOGO && !decode_logo(d)) LOG_WARN("[demo] the logo could not be decoded and is not drawn");

    d->stamp = param_int(params, "stamp", 0) != 0;
    d->tone = param_int(params, "tone", 0) != 0;
    d->fps = clamp(param_int(params, "fps", 60), 1, 1000);
    d->freeze = param_int(params, "freeze", 0);
    d->pause = clamp(param_int(params, "pause", MIXED_PAUSE), 0, 6000);
    d->pending_w = clamp(param_int(params, "width", 1280), NX_MIN_WIDTH, NX_MAX_WIDTH);
    d->pending_h = clamp(param_int(params, "height", 720), NX_MIN_HEIGHT, NX_MAX_HEIGHT);

    if (pthread_create(&d->thread, NULL, demo_thread, d) != 0) {
        nx_emit_event(src, &(nx_event) { .type = NX_EVENT_ERROR, .message = "Failed to start the demo renderer" });
        return -1;
    }
    d->thread_started = true;
    return 0;
}

static void demo_close(nx_source* src) {
    demo_t* d = src->data;
    if (!d) return;
    d->stop = true;
    if (d->thread_started) pthread_join(d->thread, NULL);
    pthread_mutex_destroy(&d->lock);
    free(d->fb);
    free(d->page);
    free(d->noise);
    free(d->logo.pixels);
    free(d->logo.on_background);
    free(d->logo_source);
    free(d);
    src->data = NULL;
}

static void demo_input(nx_source* src, const nx_input_event* event) {
    demo_t* d = src->data;
    pthread_mutex_lock(&d->lock);
    switch (event->type) {
        case NX_INPUT_POINTER:
            d->pointer_x = event->x;
            d->pointer_y = event->y;
            break;
        case NX_INPUT_BUTTON:
            d->pointer_x = event->x;
            d->pointer_y = event->y;
            if (event->button < 0 || event->button > 4) break;
            if (event->pressed && event->button == 0 && !(d->buttons & 1)) {
                d->presses++;
                d->press_x = event->x;
                d->press_y = event->y;
            }
            if (event->pressed) d->buttons |= 1 << event->button;
            else d->buttons &= ~(1 << event->button);
            break;
        case NX_INPUT_KEY: {
            d->keysym = event->keysym;
            d->key_pressed = event->pressed;
            const int modifier = modifier_of(event->keysym);
            if (modifier) d->modifiers = event->pressed ? d->modifiers | modifier : d->modifiers & ~modifier;
            else if (event->pressed) {
                char name[32];
                key_name(event->keysym, name, sizeof(name));
                snprintf(d->last_key, sizeof(d->last_key), "%s%s%s%s%s", d->modifiers & MOD_CTRL ? "Ctrl+" : "",
                         d->modifiers & MOD_ALT ? "Alt+" : "", d->modifiers & MOD_SHIFT ? "Shift+" : "",
                         d->modifiers & MOD_SUPER ? "Super+" : "", name);
            }
            break;
        }
    }
    d->input_changed = true;
    pthread_mutex_unlock(&d->lock);
}

static void demo_resize(nx_source* src, const nx_monitor_layout* layout) {
    demo_t* d = src->data;
    if (layout->count < 1) return;
    pthread_mutex_lock(&d->lock);
    d->pending_w = clamp(layout->monitors[0].width, NX_MIN_WIDTH, NX_MAX_WIDTH);
    d->pending_h = clamp(layout->monitors[0].height, NX_MIN_HEIGHT, NX_MAX_HEIGHT);
    d->pending_dpi = 96 * (layout->monitors[0].scale > 0 ? layout->monitors[0].scale : 100) / 100;
    pthread_mutex_unlock(&d->lock);
}

const nx_source_ops nx_source_demo = {
    .name = "demo",
    .open = demo_open,
    .close = demo_close,
    .input = demo_input,
    .resize = demo_resize,
};
