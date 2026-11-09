#include "internal.h"

#include "stream_builder.h"

#include <stdlib.h>
#include <string.h>

nx_buf* nx_buf_alloc(const size_t size) {
    nx_buf* buf = malloc(sizeof(nx_buf) + size);
    if (!buf) return NULL;
    buf->refs = 1;
    buf->size = size;
    return buf;
}

nx_buf* nx_buf_ref(nx_buf* buf) {
    __atomic_add_fetch(&buf->refs, 1, __ATOMIC_RELAXED);
    return buf;
}

void nx_buf_unref(nx_buf* buf) {
    if (buf && __atomic_sub_fetch(&buf->refs, 1, __ATOMIC_ACQ_REL) == 0) free(buf);
}

static nx_buf* frame_alloc(const uint8_t type, const size_t body) {
    nx_buf* buf = nx_buf_alloc(NX_WIRE_PREFIX + body);
    if (!buf) return NULL;
    nx_put32(buf->data, (uint32_t) (body + 1));
    buf->data[4] = type;
    return buf;
}

nx_buf* nx_msg_video_region(const int monitor, const unsigned flags, const nx_codec codec, const uint32_t frame_id,
                            const uint64_t capture_us, const int x, const int y, const int w, const int h,
                            const uint8_t* au, const size_t size) {
    nx_buf* buf = frame_alloc(NX_WIRE_VIDEO, NX_WIRE_VIDEO_HEADER + NX_WIRE_REGION_SIZE + size);
    if (!buf) return NULL;
    uint8_t* p = buf->data + NX_WIRE_PREFIX;
    p[0] = (uint8_t) monitor;
    p[1] = (uint8_t) (flags | NX_VIDEO_REGION);
    p[2] = (uint8_t) codec;
    p[3] = 0;
    nx_put32(p + 4, frame_id);
    nx_put64(p + 8, capture_us);
    nx_put16(p + 16, (uint16_t) x);
    nx_put16(p + 18, (uint16_t) y);
    nx_put16(p + 20, (uint16_t) w);
    nx_put16(p + 22, (uint16_t) h);
    memcpy(p + NX_WIRE_VIDEO_HEADER + NX_WIRE_REGION_SIZE, au, size);
    return buf;
}

nx_buf* nx_msg_video(const int monitor, const unsigned flags, const nx_codec codec, const uint32_t frame_id, const uint64_t capture_us,
                     const uint8_t* au, const size_t size) {
    nx_buf* buf = frame_alloc(NX_WIRE_VIDEO, NX_WIRE_VIDEO_HEADER + size);
    if (!buf) return NULL;
    uint8_t* p = buf->data + NX_WIRE_PREFIX;
    p[0] = (uint8_t) monitor;
    p[1] = (uint8_t) flags;
    p[2] = (uint8_t) codec;
    p[3] = 0;
    nx_put32(p + 4, frame_id);
    nx_put64(p + 8, capture_us);
    memcpy(p + NX_WIRE_VIDEO_HEADER, au, size);
    return buf;
}

nx_buf* nx_msg_audio(const uint32_t seq, const uint64_t time, const uint8_t* packet, const size_t size) {
    nx_buf* buf = frame_alloc(NX_WIRE_AUDIO, NX_WIRE_AUDIO_HEADER + size);
    if (!buf) return NULL;
    uint8_t* p = buf->data + NX_WIRE_PREFIX;
    nx_put32(p, seq);
    nx_put64(p + 4, time);
    memcpy(p + NX_WIRE_AUDIO_HEADER, packet, size);
    return buf;
}

nx_buf* nx_msg_cursor_pos(const int monitor, const int x, const int y, const bool visible) {
    nx_buf* buf = frame_alloc(NX_WIRE_CURSOR_POS, NX_WIRE_CURSOR_POS_SIZE);
    if (!buf) return NULL;
    uint8_t* p = buf->data + NX_WIRE_PREFIX;
    nx_put16(p, (uint16_t) x);
    nx_put16(p + 2, (uint16_t) y);
    p[4] = (uint8_t) monitor;
    p[5] = visible;
    nx_put16(p + 6, 0);
    return buf;
}

#undef ns
#define ns(x) FLATBUFFERS_WRAP_NAMESPACE(Nexterm_Stream, x)

static nx_buf* finish(flatcc_builder_t* b, ns(ServerPayload_union_ref_t) payload) {
    ns(ServerMessage_payload_add(b, payload));
    ns(ServerMessage_end_as_root(b));

    size_t size = flatcc_builder_get_buffer_size(b);
    nx_buf* buf = frame_alloc(NX_WIRE_CONTROL, size);
    if (buf) flatcc_builder_copy_buffer(b, buf->data + NX_WIRE_PREFIX, size);
    flatcc_builder_clear(b);
    return buf;
}

#define BEGIN() flatcc_builder_t builder, *b = &builder; flatcc_builder_init(b); ns(ServerMessage_start_as_root(b))

nx_buf* nx_msg_video_config(const int monitor, nx_codec codec, const char* codec_string, const int width, const int height, const char* encoder) {
    BEGIN();
    ns(VideoConfig_start(b));
    ns(VideoConfig_monitor_add(b, (uint8_t) monitor));
    ns(VideoConfig_codec_add(b, (ns(Codec_enum_t)) codec));
    ns(VideoConfig_codec_string_create_str(b, codec_string));
    ns(VideoConfig_width_add(b, (uint16_t) width));
    ns(VideoConfig_height_add(b, (uint16_t) height));
    ns(VideoConfig_encoder_create_str(b, encoder));
    return finish(b, ns(ServerPayload_as_VideoConfig(ns(VideoConfig_end(b)))));
}

nx_buf* nx_msg_cursor(const nx_cursor* cursor) {
    BEGIN();
    ns(CursorShape_start(b));
    ns(CursorShape_width_add(b, (uint16_t) cursor->width));
    ns(CursorShape_height_add(b, (uint16_t) cursor->height));
    ns(CursorShape_hot_x_add(b, (uint16_t) cursor->hot_x));
    ns(CursorShape_hot_y_add(b, (uint16_t) cursor->hot_y));
    ns(CursorShape_rgba_create(b, cursor->rgba, (size_t) cursor->width * cursor->height * 4));
    return finish(b, ns(ServerPayload_as_CursorShape(ns(CursorShape_end(b)))));
}

nx_buf* nx_msg_viewer_state(bool can_write, bool active, const int viewers) {
    BEGIN();
    ns(ViewerState_start(b));
    ns(ViewerState_can_write_add(b, can_write));
    ns(ViewerState_active_add(b, active));
    ns(ViewerState_viewers_add(b, (uint16_t) viewers));
    return finish(b, ns(ServerPayload_as_ViewerState(ns(ViewerState_end(b)))));
}

nx_buf* nx_msg_clock_reply(double client_time, double engine_time) {
    BEGIN();
    ns(ClockSyncReply_start(b));
    ns(ClockSyncReply_client_time_add(b, client_time));
    ns(ClockSyncReply_engine_time_add(b, engine_time));
    return finish(b, ns(ServerPayload_as_ClockSyncReply(ns(ClockSyncReply_end(b)))));
}

nx_buf* nx_msg_event(int kind, const int code, const char* message) {
    BEGIN();
    ns(StreamEvent_start(b));
    ns(StreamEvent_kind_add(b, (ns(EventKind_enum_t)) kind));
    ns(StreamEvent_code_add(b, (uint16_t) code));
    ns(StreamEvent_message_create_str(b, message ? message : ""));
    return finish(b, ns(ServerPayload_as_StreamEvent(ns(StreamEvent_end(b)))));
}

nx_buf* nx_msg_browser_event(const char* json) {
    BEGIN();
    ns(BrowserEvent_start(b));
    ns(BrowserEvent_json_create_str(b, json));
    return finish(b, ns(ServerPayload_as_BrowserEvent(ns(BrowserEvent_end(b)))));
}

nx_buf* nx_msg_clipboard(const char* text, size_t length) {
    BEGIN();
    ns(Clipboard_start(b));
    ns(Clipboard_mime_create_str(b, "text/plain"));
    ns(Clipboard_data_create(b, (const uint8_t*) text, length));
    return finish(b, ns(ServerPayload_as_Clipboard(ns(Clipboard_end(b)))));
}

nx_buf* nx_msg_clipboard_ack(void) {
    BEGIN();
    ns(ClipboardAck_start(b));
    return finish(b, ns(ServerPayload_as_ClipboardAck(ns(ClipboardAck_end(b)))));
}

nx_buf* nx_msg_drive_request(uint32_t id, const nx_drive_request* r) {
    BEGIN();
    ns(DriveRequest_start(b));
    ns(DriveRequest_id_add(b, id));
    ns(DriveRequest_op_add(b, (ns(DriveOp_enum_t)) r->op));
    if (r->path) ns(DriveRequest_path_create_str(b, r->path));
    ns(DriveRequest_handle_add(b, r->handle));
    ns(DriveRequest_offset_add(b, r->offset));
    ns(DriveRequest_length_add(b, r->length));
    ns(DriveRequest_flags_add(b, r->flags));
    if (r->disposition) ns(DriveRequest_disposition_create_str(b, r->disposition));
    ns(DriveRequest_directory_add(b, r->directory));
    if (r->data) ns(DriveRequest_data_create(b, r->data, r->data_length));
    return finish(b, ns(ServerPayload_as_DriveRequest(ns(DriveRequest_end(b)))));
}

nx_buf* nx_msg_monitors(const int count, const int max) {
    BEGIN();
    ns(Monitors_start(b));
    ns(Monitors_count_add(b, (uint8_t) count));
    ns(Monitors_max_add(b, (uint8_t) max));
    return finish(b, ns(ServerPayload_as_Monitors(ns(Monitors_end(b)))));
}
