#ifndef NX_SOURCE_RDP_H
#define NX_SOURCE_RDP_H

#include "source.h"
#include "keyboard.h"
#include "keymap.h"

#include <freerdp/channels/rdpdr.h>
#include <freerdp/client/cliprdr.h>
#include <freerdp/client/disp.h>
#include <freerdp/freerdp.h>
#include <freerdp/gdi/gdi.h>

#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>

#define RDP_INPUT_QUEUE 1024

typedef struct rdp_source {
    nx_source* src;
    freerdp* instance;
    bool connected;
    pthread_t thread;
    bool thread_started;
    atomic_bool stop;

    char* host;
    uint16_t port;
    char* username;
    char* password;
    char* domain;
    char* security;
    char* cert_fingerprints;
    char* drive_name;
    bool ignore_cert, reconnect_to_resize, audio;
    bool wallpaper, theming, font_smoothing, full_window_drag, desktop_composition, menu_animations;
    int width, height, scale, max_monitors;
    const nx_rdp_keymap* keymap;
    bool cert_rejected;

    nx_rdp_keyboard* keyboard;
    nx_rect dirty[NX_MAX_DIRTY_RECTS];
    int dirty_count;
    bool dirty_all;
    bool in_frame;
    uint64_t frame_started_ms;
    uint64_t last_resize_ms;
    uint64_t painted_ms, unflushed_ms;
    int wheel_x, wheel_y;
    nx_monitor_layout applied;
    int shown_monitors;
    pScrBlt scr_blt;
    pMultiScrBlt multi_scr_blt;
    pcRdpgfxSurfaceToSurface surface_to_surface;
    pcRdpgfxSurfaceToCache surface_to_cache;
    pcRdpgfxCacheToSurface cache_to_surface;
    struct { uint16_t surface, x, y; bool filled; }* cache_origin;
    bool suppressed;
    bool refresh_due;
    uint64_t resumed_ms;

    pthread_mutex_t lock;
    HANDLE wake;
    atomic_bool unwatched;
    nx_input_event input_queue[RDP_INPUT_QUEUE];
    unsigned input_head, input_tail;
    nx_monitor_layout want;
    bool resize_needed;
    bool resize_repeat;
    int desktop_width, desktop_height;
    DispClientContext* disp;
    CliprdrClientContext* cliprdr;
    char* clip_text;
    size_t clip_length;
    bool clip_announce;
    uint32_t clip_requested;
} rdp_t;

typedef struct {
    rdpContext context;
    rdp_t* rdp;
} rdp_context;

PVIRTUALCHANNELENTRY rdp_addin_provider(LPCSTR name, LPCSTR subsystem, LPCSTR type, DWORD flags);
BOOL rdp_audio_configure(rdpSettings* settings);

UINT VCAPITYPE rdp_drive_entry(PDEVICE_SERVICE_ENTRY_POINTS entry_points);
BOOL rdp_drive_configure(rdpSettings* settings, const char* name);

void rdp_clipboard_connected(rdp_t* rdp, CliprdrClientContext* cliprdr);
void rdp_clipboard_disconnected(rdp_t* rdp);
void rdp_clipboard_set(nx_source* src, const char* text, size_t length);
void rdp_clipboard_announce(rdp_t* rdp);

#endif
