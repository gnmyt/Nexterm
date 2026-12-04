#include "platform.h"
#include "control_plane.h"
#include "nexterm_io.h"
#include "session.h"
#include "connection.h"
#include "stream_session.h"
#include "stream.h"
#include "ssh.h"
#include "telnet.h"
#include "sftp.h"
#include "ftp.h"
#include "http_fetch.h"
#include "websocket.h"
#include "log.h"
#include "trust.h"

#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "control_plane_builder.h"
#include "control_plane_reader.h"
#include "peer_identity.h"

#ifdef HAVE_WEBP
#include <webp/encode.h>
#endif

#define CP_MAX_FRAME_SIZE (16 * 1024 * 1024)

extern nexterm_session_manager_t g_session_manager;

static int finalize_and_send(flatcc_builder_t* b, const int fd, SSL* ssl) {
    size_t size;
    uint8_t* buf = (uint8_t*)flatcc_builder_finalize_buffer(b, &size);
    const int ret = buf ? nexterm_send_frame_s(fd, ssl, buf, size, NULL) : -1;
    flatcc_builder_clear(b);
    free(buf);
    return ret;
}

Nexterm_ControlPlane_PeerIdentity_ref_t nexterm_cp_build_peer(flatcc_builder_t* b,
                                                              const nexterm_peer_t* peer) {
    Nexterm_ControlPlane_PeerIdentity_start(b);
    Nexterm_ControlPlane_PeerIdentity_kind_create_str(b, peer->kind);
    Nexterm_ControlPlane_PeerIdentity_host_create_str(b, peer->host);
    Nexterm_ControlPlane_PeerIdentity_port_add(b, peer->port);
    Nexterm_ControlPlane_PeerIdentity_algorithm_create_str(b, peer->algorithm);
    Nexterm_ControlPlane_PeerIdentity_fingerprint_create_str(b, peer->fingerprint);
    if (peer->raw)
        Nexterm_ControlPlane_PeerIdentity_raw_create_str(b, peer->raw);
    if (peer->subject[0] != '\0')
        Nexterm_ControlPlane_PeerIdentity_subject_create_str(b, peer->subject);
    if (peer->issuer[0] != '\0')
        Nexterm_ControlPlane_PeerIdentity_issuer_create_str(b, peer->issuer);
    return Nexterm_ControlPlane_PeerIdentity_end(b);
}

static int cp_send(nexterm_control_plane_t* cp, flatcc_builder_t* b) {
    pthread_mutex_lock(&cp->send_mutex);
    int ret = -1;
    if (cp->connected) ret = finalize_and_send(b, cp->sock_fd, cp->ssl);
    else flatcc_builder_clear(b);
    pthread_mutex_unlock(&cp->send_mutex);
    return ret;
}

static int send_engine_hello(const nexterm_control_plane_t* cp) {
    flatcc_builder_t builder;
    flatcc_builder_init(&builder);

    Nexterm_ControlPlane_Envelope_start_as_root(&builder);
    Nexterm_ControlPlane_Envelope_msg_type_add(&builder, Nexterm_ControlPlane_MessageType_EngineHello);
    Nexterm_ControlPlane_Envelope_engine_hello_start(&builder);
    Nexterm_ControlPlane_EngineHello_version_create_str(&builder, NEXTERM_ENGINE_VERSION);
    if (cp->registration_token && cp->registration_token[0] != '\0')
        Nexterm_ControlPlane_EngineHello_registration_token_create_str(&builder, cp->registration_token);
    Nexterm_ControlPlane_Envelope_engine_hello_end(&builder);
    Nexterm_ControlPlane_Envelope_end_as_root(&builder);

    return finalize_and_send(&builder, cp->sock_fd, cp->ssl);
}

static int send_pong(nexterm_control_plane_t* cp, const uint64_t timestamp) {
    flatcc_builder_t builder;
    flatcc_builder_init(&builder);

    Nexterm_ControlPlane_Envelope_start_as_root(&builder);
    Nexterm_ControlPlane_Envelope_msg_type_add(&builder, Nexterm_ControlPlane_MessageType_Pong);
    Nexterm_ControlPlane_Envelope_pong_start(&builder);
    Nexterm_ControlPlane_Pong_timestamp_add(&builder, timestamp);
    Nexterm_ControlPlane_Envelope_pong_end(&builder);
    Nexterm_ControlPlane_Envelope_end_as_root(&builder);

    return cp_send(cp, &builder);
}

static session_type_t map_session_type(const Nexterm_ControlPlane_SessionType_enum_t t) {
    switch (t) {
        case Nexterm_ControlPlane_SessionType_VNC:    return SESSION_TYPE_VNC;
        case Nexterm_ControlPlane_SessionType_RDP:    return SESSION_TYPE_RDP;
        case Nexterm_ControlPlane_SessionType_SSH:    return SESSION_TYPE_SSH;
        case Nexterm_ControlPlane_SessionType_SFTP:   return SESSION_TYPE_SFTP;
        case Nexterm_ControlPlane_SessionType_Telnet: return SESSION_TYPE_TELNET;
        case Nexterm_ControlPlane_SessionType_Tunnel: return SESSION_TYPE_TUNNEL;
        case Nexterm_ControlPlane_SessionType_WebSocket: return SESSION_TYPE_WEBSOCKET;
        case Nexterm_ControlPlane_SessionType_Demo:   return SESSION_TYPE_DEMO;
        case Nexterm_ControlPlane_SessionType_Web:    return SESSION_TYPE_WEB;
        case Nexterm_ControlPlane_SessionType_Moonlight: return SESSION_TYPE_MOONLIGHT;
        case Nexterm_ControlPlane_SessionType_RustDesk: return SESSION_TYPE_RUSTDESK;
        default: return SESSION_TYPE_UNKNOWN;
    }
}

static int start_session_connection(nexterm_session_t* session,
                                    nexterm_control_plane_t* cp) {
    switch (session->type) {
        case SESSION_TYPE_VNC:
        case SESSION_TYPE_DEMO:
        case SESSION_TYPE_WEB:
        case SESSION_TYPE_RDP:
        case SESSION_TYPE_MOONLIGHT:
        case SESSION_TYPE_RUSTDESK:
            return nexterm_stream_session_start(session, cp);
        case SESSION_TYPE_SSH:
            return nexterm_ssh_start(session, cp);
        case SESSION_TYPE_TELNET:
            return nexterm_telnet_start(session, cp);
        case SESSION_TYPE_SFTP:
            return nexterm_ftp_is_ftp_session(session)
                ? nexterm_ftp_start(session, cp)
                : nexterm_sftp_start(session, cp);
        case SESSION_TYPE_TUNNEL:
            return nexterm_tunnel_start(session, cp);
        case SESSION_TYPE_WEBSOCKET:
            return nexterm_websocket_start(session, cp);
        default:
            LOG_WARN("Unsupported session type: %d", session->type);
            return -1;
    }
}

static void handle_engine_hello_ack(nexterm_control_plane_t* cp,
                                    const Nexterm_ControlPlane_Envelope_table_t envelope) {
    Nexterm_ControlPlane_EngineHelloAck_table_t ack =
        Nexterm_ControlPlane_Envelope_engine_hello_ack(envelope);
    if (ack && Nexterm_ControlPlane_EngineHelloAck_accepted(ack)) {
        LOG_INFO("Server accepted engine (server version: %s)",
                 Nexterm_ControlPlane_EngineHelloAck_server_version(ack));
        cp->connected = true;
    } else {
        const char* reason = ack ? Nexterm_ControlPlane_EngineHelloAck_reason(ack) : NULL;
        LOG_ERROR("Server rejected engine connection: %s",
                  reason && *reason ? reason : "no reason given");
        cp->running = false;
    }
}

static void handle_ping(nexterm_control_plane_t* cp,
                        const Nexterm_ControlPlane_Envelope_table_t envelope) {
    const Nexterm_ControlPlane_Ping_table_t ping =
        Nexterm_ControlPlane_Envelope_ping(envelope);
    const uint64_t ts = ping ? Nexterm_ControlPlane_Ping_timestamp(ping) : 0;
    send_pong(cp, ts);
    LOG_TRACE("Ping/Pong (ts=%lu)", (unsigned long)ts);
}

static void store_jump_hosts_as_params(nexterm_session_t* session,
                                       Nexterm_ControlPlane_JumpHost_vec_t jump_hosts) {
    if (!jump_hosts) return;
    size_t count = Nexterm_ControlPlane_JumpHost_vec_len(jump_hosts);
    if (count == 0) return;
    if (count > MAX_JUMP_HOSTS) count = MAX_JUMP_HOSTS;

    char buf[32];
    snprintf(buf, sizeof(buf), "%zu", count);
    nexterm_session_add_param(session, "jumpHostCount", buf);

    for (size_t i = 0; i < count; i++) {
        const Nexterm_ControlPlane_JumpHost_table_t jh =
            Nexterm_ControlPlane_JumpHost_vec_at(jump_hosts, i);
        char key[64];

        const char* host = Nexterm_ControlPlane_JumpHost_host(jh);
        snprintf(key, sizeof(key), "jumpHost%zu_host", i);
        nexterm_session_add_param(session, key, host ? host : "");

        snprintf(key, sizeof(key), "jumpHost%zu_port", i);
        snprintf(buf, sizeof(buf), "%u", Nexterm_ControlPlane_JumpHost_port(jh));
        nexterm_session_add_param(session, key, buf);

        const char* username = Nexterm_ControlPlane_JumpHost_username(jh);
        snprintf(key, sizeof(key), "jumpHost%zu_username", i);
        nexterm_session_add_param(session, key, username ? username : "");

        const char* password = Nexterm_ControlPlane_JumpHost_password(jh);
        snprintf(key, sizeof(key), "jumpHost%zu_password", i);
        nexterm_session_add_param(session, key, password ? password : "");

        const char* private_key = Nexterm_ControlPlane_JumpHost_private_key(jh);
        snprintf(key, sizeof(key), "jumpHost%zu_privateKey", i);
        nexterm_session_add_param(session, key, private_key ? private_key : "");

        const char* passphrase = Nexterm_ControlPlane_JumpHost_passphrase(jh);
        snprintf(key, sizeof(key), "jumpHost%zu_passphrase", i);
        nexterm_session_add_param(session, key, passphrase ? passphrase : "");
    }
}

static void extract_jump_hosts_from_msg(Nexterm_ControlPlane_JumpHost_vec_t jh_vec,
                                        jump_host_t* jump_hosts, int* jump_count) {
    *jump_count = 0;
    if (!jh_vec) return;
    size_t count = Nexterm_ControlPlane_JumpHost_vec_len(jh_vec);
    if (count == 0) return;
    if (count > MAX_JUMP_HOSTS) count = MAX_JUMP_HOSTS;

    for (size_t i = 0; i < count; i++) {
        const Nexterm_ControlPlane_JumpHost_table_t jh =
            Nexterm_ControlPlane_JumpHost_vec_at(jh_vec, i);
        memset(&jump_hosts[i], 0, sizeof(jump_host_t));

        const char* host = Nexterm_ControlPlane_JumpHost_host(jh);
        if (host) snprintf(jump_hosts[i].host, sizeof(jump_hosts[i].host), "%s", host);
        jump_hosts[i].port = Nexterm_ControlPlane_JumpHost_port(jh);

        const char* username = Nexterm_ControlPlane_JumpHost_username(jh);
        if (username) snprintf(jump_hosts[i].username, sizeof(jump_hosts[i].username), "%s", username);

        jump_hosts[i].password = (char*)Nexterm_ControlPlane_JumpHost_password(jh);
        jump_hosts[i].private_key = (char*)Nexterm_ControlPlane_JumpHost_private_key(jh);
        jump_hosts[i].passphrase = (char*)Nexterm_ControlPlane_JumpHost_passphrase(jh);
    }
    *jump_count = (int)count;
}

static void handle_session_open(nexterm_control_plane_t* cp,
                                const Nexterm_ControlPlane_Envelope_table_t envelope) {
    const Nexterm_ControlPlane_SessionOpen_table_t open_msg =
        Nexterm_ControlPlane_Envelope_session_open(envelope);
    if (!open_msg) {
        LOG_WARN("Invalid SessionOpen message");
        return;
    }

    const char* sid = Nexterm_ControlPlane_SessionOpen_session_id(open_msg);
    const char* host = Nexterm_ControlPlane_SessionOpen_host(open_msg);
    const uint16_t port = Nexterm_ControlPlane_SessionOpen_port(open_msg);
    session_type_t stype = map_session_type(
        Nexterm_ControlPlane_SessionOpen_session_type(open_msg));

    if (!sid || !*sid || strlen(sid) >= MAX_SESSION_ID_LEN || strpbrk(sid, "/'") || !host) {
        LOG_WARN("SessionOpen: invalid session id or no host");
        if (sid) nexterm_cp_send_session_result(cp, sid, false, "Invalid session", NULL);
        return;
    }

    LOG_DEBUG("SessionOpen: id=%s type=%d host=%s port=%u", sid, stype, host, port);

    nexterm_session_t* session = nexterm_sm_create(
        &g_session_manager, sid, stype, host, port);

    if (!session) {
        nexterm_cp_send_session_result(cp, sid, false,
            "Failed to create session", NULL);
        return;
    }

    const Nexterm_ControlPlane_ConnectionParam_vec_t params =
        Nexterm_ControlPlane_SessionOpen_params(open_msg);
    if (params) {
        size_t n = Nexterm_ControlPlane_ConnectionParam_vec_len(params);
        for (size_t i = 0; i < n; i++) {
            const Nexterm_ControlPlane_ConnectionParam_table_t p =
                Nexterm_ControlPlane_ConnectionParam_vec_at(params, i);
            const char* key = Nexterm_ControlPlane_ConnectionParam_key(p);
            if (key) nexterm_session_add_param(session, key, Nexterm_ControlPlane_ConnectionParam_value(p));
        }
    }

    store_jump_hosts_as_params(session,
        Nexterm_ControlPlane_SessionOpen_jump_hosts(open_msg));

    if (start_session_connection(session, cp) != 0) {
        nexterm_cp_send_session_result(cp, sid, false,
            "Failed to start connection", NULL);
        nexterm_sm_remove(&g_session_manager, sid);
    }
}

static void handle_session_close(nexterm_control_plane_t* cp,
                                 const Nexterm_ControlPlane_Envelope_table_t envelope) {
    const Nexterm_ControlPlane_SessionClose_table_t close_msg =
        Nexterm_ControlPlane_Envelope_session_close(envelope);
    if (!close_msg) return;

    const char* sid = Nexterm_ControlPlane_SessionClose_session_id(close_msg);
    if (!sid) return;
    LOG_DEBUG("SessionClose: id=%s", sid);

    nexterm_sm_lock(&g_session_manager);
    nexterm_session_t* session = nexterm_sm_find_locked(&g_session_manager, sid);
    const bool found = session != NULL;
    bool thread_active = false;
    if (session) {
        nexterm_connection_close(session);
        thread_active = session->thread_active;
    }
    nexterm_sm_unlock(&g_session_manager);

    if (found && !thread_active) {
        nexterm_cp_send_session_closed(cp, sid, "closed by server");
        nexterm_sm_remove(&g_session_manager, sid);
    }
}

static void handle_session_resize(const Nexterm_ControlPlane_Envelope_table_t envelope) {
    const Nexterm_ControlPlane_SessionResize_table_t resize_msg =
        Nexterm_ControlPlane_Envelope_session_resize(envelope);
    if (!resize_msg) return;

    const char* sid = Nexterm_ControlPlane_SessionResize_session_id(resize_msg);
    if (!sid) return;
    const uint16_t cols = Nexterm_ControlPlane_SessionResize_cols(resize_msg);
    const uint16_t rows = Nexterm_ControlPlane_SessionResize_rows(resize_msg);

    LOG_DEBUG("SessionResize: id=%s cols=%u rows=%u", sid, cols, rows);

    nexterm_sm_request_resize(&g_session_manager, sid, cols, rows);
}

static void handle_viewer_attach(nexterm_control_plane_t* cp,
                                 const Nexterm_ControlPlane_Envelope_table_t envelope) {
    const Nexterm_ControlPlane_ViewerAttach_table_t attach =
        Nexterm_ControlPlane_Envelope_viewer_attach(envelope);
    if (!attach) return;

    const char* sid = Nexterm_ControlPlane_ViewerAttach_session_id(attach);
    const char* viewer_id = Nexterm_ControlPlane_ViewerAttach_viewer_id(attach);
    if (!sid || !viewer_id) return;

    LOG_DEBUG("ViewerAttach: session=%s viewer=%s", sid, viewer_id);
    if (nexterm_stream_session_attach(sid, cp, viewer_id,
            Nexterm_ControlPlane_ViewerAttach_can_write(attach),
            Nexterm_ControlPlane_ViewerAttach_monitor(attach),
            Nexterm_ControlPlane_ViewerAttach_is_owner(attach)) != 0)
        LOG_WARN("Failed to attach viewer %s to session %s", viewer_id, sid);
}

#define CAPTURE_RAW_MAX (CP_MAX_FRAME_SIZE - 64 * 1024)

static uint8_t* encode_webp(const uint8_t* bgra, const int width, const int height, size_t* size) {
#ifdef HAVE_WEBP
    WebPConfig config;
    WebPPicture picture;
    WebPMemoryWriter writer;
    if (!WebPConfigInit(&config) || !WebPConfigLosslessPreset(&config, 0) || !WebPPictureInit(&picture)) return NULL;
    config.exact = 0;
    picture.use_argb = 1;
    picture.width = width;
    picture.height = height;
    if (!WebPPictureImportBGRX(&picture, bgra, width * 4)) {
        WebPPictureFree(&picture);
        return NULL;
    }

    WebPMemoryWriterInit(&writer);
    picture.writer = WebPMemoryWrite;
    picture.custom_ptr = &writer;
    const int ok = WebPEncode(&config, &picture);
    WebPPictureFree(&picture);
    if (!ok) {
        WebPMemoryWriterClear(&writer);
        return NULL;
    }
    uint8_t* out = malloc(writer.size);
    if (out) {
        memcpy(out, writer.mem, writer.size);
        *size = writer.size;
    }
    WebPMemoryWriterClear(&writer);
    return out;
#else
    (void) bgra; (void) width; (void) height; (void) size;
    return NULL;
#endif
}

typedef struct {
    nexterm_control_plane_t* cp;
    char* session_id;
    char* request_id;
    int monitor;
    bool pixels, cursor;
} display_capture_t;

static void* display_capture_thread(void* arg) {
    display_capture_t* request = arg;
    nx_capture capture = { 0 };
    const char* error = NULL;
    uint8_t* encoded = NULL;
    size_t encoded_size = 0;
    Nexterm_ControlPlane_CaptureFormat_enum_t format = Nexterm_ControlPlane_CaptureFormat_None;

    if (!nexterm_stream_session_capture(request->session_id, request->monitor, request->pixels, request->cursor, &capture)) {
        error = "The session has no display";
    } else if (capture.error) {
        error = capture.error;
    } else if (capture.bgra) {
        const size_t raw_size = (size_t) capture.width * capture.height * 4;
        encoded = encode_webp(capture.bgra, capture.width, capture.height, &encoded_size);
        if (encoded) format = Nexterm_ControlPlane_CaptureFormat_WebP;
        else if (raw_size <= CAPTURE_RAW_MAX) format = Nexterm_ControlPlane_CaptureFormat_Bgra;
        else error = "The picture is too large to send uncompressed and this engine was built without WebP";
    }

    flatcc_builder_t builder;
    flatcc_builder_init(&builder);
    Nexterm_ControlPlane_Envelope_start_as_root(&builder);
    Nexterm_ControlPlane_Envelope_msg_type_add(&builder, Nexterm_ControlPlane_MessageType_DisplayCaptureResult);
    Nexterm_ControlPlane_Envelope_display_capture_result_start(&builder);
    Nexterm_ControlPlane_DisplayCaptureResult_request_id_create_str(&builder, request->request_id);
    if (error) Nexterm_ControlPlane_DisplayCaptureResult_error_create_str(&builder, error);
    Nexterm_ControlPlane_DisplayCaptureResult_format_add(&builder, format);
    Nexterm_ControlPlane_DisplayCaptureResult_width_add(&builder, (uint16_t) capture.width);
    Nexterm_ControlPlane_DisplayCaptureResult_height_add(&builder, (uint16_t) capture.height);
    if (format == Nexterm_ControlPlane_CaptureFormat_WebP)
        Nexterm_ControlPlane_DisplayCaptureResult_data_create(&builder, encoded, encoded_size);
    else if (format == Nexterm_ControlPlane_CaptureFormat_Bgra)
        Nexterm_ControlPlane_DisplayCaptureResult_data_create(&builder, capture.bgra, (size_t) capture.width * capture.height * 4);
    Nexterm_ControlPlane_DisplayCaptureResult_idle_ms_add(&builder, capture.idle_ms);
    Nexterm_ControlPlane_DisplayCaptureResult_cursor_visible_add(&builder, capture.cursor_visible);
    if (capture.clipboard) Nexterm_ControlPlane_DisplayCaptureResult_clipboard_create_str(&builder, capture.clipboard);
    Nexterm_ControlPlane_Envelope_display_capture_result_end(&builder);
    Nexterm_ControlPlane_Envelope_end_as_root(&builder);
    cp_send(request->cp, &builder);

    free(encoded);
    free(capture.bgra);
    free(capture.clipboard);
    free(request->session_id);
    free(request->request_id);
    free(request);
    return NULL;
}

static void handle_display_capture(nexterm_control_plane_t* cp,
                                   const Nexterm_ControlPlane_Envelope_table_t envelope) {
    const Nexterm_ControlPlane_DisplayCapture_table_t message = Nexterm_ControlPlane_Envelope_display_capture(envelope);
    const char* session_id = message ? Nexterm_ControlPlane_DisplayCapture_session_id(message) : NULL;
    const char* request_id = message ? Nexterm_ControlPlane_DisplayCapture_request_id(message) : NULL;
    if (!session_id || !request_id) return;

    display_capture_t* request = malloc(sizeof(*request));
    *request = (display_capture_t) {
        .cp = cp, .session_id = strdup(session_id), .request_id = strdup(request_id),
        .monitor = Nexterm_ControlPlane_DisplayCapture_monitor(message),
        .pixels = Nexterm_ControlPlane_DisplayCapture_pixels(message),
        .cursor = Nexterm_ControlPlane_DisplayCapture_cursor(message),
    };
    pthread_t thread;
    if (pthread_create(&thread, NULL, display_capture_thread, request) == 0) pthread_detach(thread);
}

#define INJECT_MAX_EVENTS 4096

static void handle_inject_input(const Nexterm_ControlPlane_Envelope_table_t envelope) {
    const Nexterm_ControlPlane_InjectInput_table_t request = Nexterm_ControlPlane_Envelope_inject_input(envelope);
    const char* sid = request ? Nexterm_ControlPlane_InjectInput_session_id(request) : NULL;
    if (!sid) return;

    int monitor = Nexterm_ControlPlane_InjectInput_monitor(request);
    Nexterm_ControlPlane_InputEvent_vec_t list = Nexterm_ControlPlane_InjectInput_events(request);
    size_t count = list ? Nexterm_ControlPlane_InputEvent_vec_len(list) : 0;
    if (count > INJECT_MAX_EVENTS) count = INJECT_MAX_EVENTS;

    nx_input_event* events = count ? calloc(count, sizeof(*events)) : NULL;
    if (count && !events) return;
    for (size_t i = 0; i < count; i++) {
        const Nexterm_ControlPlane_InputEvent_table_t from = Nexterm_ControlPlane_InputEvent_vec_at(list, i);
        nx_input_event* to = &events[i];
        switch (Nexterm_ControlPlane_InputEvent_kind(from)) {
            case Nexterm_ControlPlane_InputKind_Key:     to->type = NX_INPUT_KEY; break;
            case Nexterm_ControlPlane_InputKind_Button:  to->type = NX_INPUT_BUTTON; break;
            default:                                     to->type = NX_INPUT_POINTER; break;
        }
        to->monitor = monitor;
        to->keysym = Nexterm_ControlPlane_InputEvent_keysym(from);
        to->pressed = Nexterm_ControlPlane_InputEvent_pressed(from);
        to->x = Nexterm_ControlPlane_InputEvent_x(from);
        to->y = Nexterm_ControlPlane_InputEvent_y(from);
        to->button = Nexterm_ControlPlane_InputEvent_button(from);
        to->wheel_x = Nexterm_ControlPlane_InputEvent_wheel_x(from);
        to->wheel_y = Nexterm_ControlPlane_InputEvent_wheel_y(from);
    }

    if (!nexterm_stream_session_inject(sid, events, count, Nexterm_ControlPlane_InjectInput_clipboard(request), monitor,
            Nexterm_ControlPlane_InjectInput_resize_width(request), Nexterm_ControlPlane_InjectInput_resize_height(request)))
        LOG_WARN("InjectInput: no stream session %s", sid);
    free(events);
}

static void extract_ssh_credentials(Nexterm_ControlPlane_ConnectionParam_vec_t params,
                                    ssh_credentials_t* creds) {
    creds->username = NULL;
    creds->password = NULL;
    creds->private_key = NULL;
    creds->passphrase = NULL;
    creds->trust_mode = NULL;
    creds->trust_pins = NULL;
    if (!params) return;

    size_t n = Nexterm_ControlPlane_ConnectionParam_vec_len(params);
    for (size_t i = 0; i < n; i++) {
        const Nexterm_ControlPlane_ConnectionParam_table_t p =
            Nexterm_ControlPlane_ConnectionParam_vec_at(params, i);
        const char* key = Nexterm_ControlPlane_ConnectionParam_key(p);
        const char* val = Nexterm_ControlPlane_ConnectionParam_value(p);
        if (!key) continue;
        if (strcmp(key, "username") == 0) creds->username = val;
        else if (strcmp(key, "password") == 0) creds->password = val;
        else if (strcmp(key, "privateKey") == 0) creds->private_key = val;
        else if (strcmp(key, "passphrase") == 0) creds->passphrase = val;
        else if (strcmp(key, "trust_mode") == 0) creds->trust_mode = val;
        else if (strcmp(key, "trust_pins") == 0) creds->trust_pins = val;
    }
}

static void handle_exec_command(nexterm_control_plane_t* cp,
                                const Nexterm_ControlPlane_Envelope_table_t envelope) {
    const Nexterm_ControlPlane_ExecCommand_table_t exec_msg =
        Nexterm_ControlPlane_Envelope_exec_command(envelope);
    if (!exec_msg) {
        LOG_WARN("Invalid ExecCommand message");
        return;
    }

    const char* req_id = Nexterm_ControlPlane_ExecCommand_request_id(exec_msg);
    const char* host = Nexterm_ControlPlane_ExecCommand_host(exec_msg);
    const uint16_t port = Nexterm_ControlPlane_ExecCommand_port(exec_msg);
    const char* command = Nexterm_ControlPlane_ExecCommand_command(exec_msg);

    if (!req_id || !host || !command) {
        LOG_WARN("ExecCommand: missing required fields");
        return;
    }

    ssh_credentials_t creds;
    extract_ssh_credentials(Nexterm_ControlPlane_ExecCommand_params(exec_msg), &creds);
    if (!creds.username) creds.username = "";

    jump_host_t jump_hosts[MAX_JUMP_HOSTS];
    int jump_count = 0;
    extract_jump_hosts_from_msg(
        Nexterm_ControlPlane_ExecCommand_jump_hosts(exec_msg),
        jump_hosts, &jump_count);

    LOG_DEBUG("ExecCommand: req=%s host=%s:%u cmd=%.64s... (jump_hosts=%d)",
             req_id, host, port, command, jump_count);

    nexterm_ssh_exec_command(cp, req_id, host, port, &creds, command,
                             jump_hosts, jump_count);
}

static void handle_exec_batch(nexterm_control_plane_t* cp,
                              const Nexterm_ControlPlane_Envelope_table_t envelope) {
    const Nexterm_ControlPlane_ExecBatch_table_t batch_msg =
        Nexterm_ControlPlane_Envelope_exec_batch(envelope);
    if (!batch_msg) {
        LOG_WARN("Invalid ExecBatch message");
        return;
    }

    const char* req_id = Nexterm_ControlPlane_ExecBatch_request_id(batch_msg);
    const char* host = Nexterm_ControlPlane_ExecBatch_host(batch_msg);
    const uint16_t port = Nexterm_ControlPlane_ExecBatch_port(batch_msg);

    if (!req_id || !host) {
        LOG_WARN("ExecBatch: missing required fields");
        return;
    }

    Nexterm_ControlPlane_ExecBatchCommand_vec_t cmds =
        Nexterm_ControlPlane_ExecBatch_commands(batch_msg);
    size_t count = cmds ? Nexterm_ControlPlane_ExecBatchCommand_vec_len(cmds) : 0;
    if (count == 0) {
        LOG_WARN("ExecBatch: no commands (req=%s)", req_id);
        nexterm_cp_send_exec_batch_result(cp, req_id, false,
                                          "No commands supplied", NULL, 0);
        return;
    }

    const char** ids = calloc(count, sizeof(char*));
    const char** commands = calloc(count, sizeof(char*));
    if (!ids || !commands) {
        free(ids);
        free(commands);
        nexterm_cp_send_exec_batch_result(cp, req_id, false, "Out of memory", NULL, 0);
        return;
    }

    for (size_t i = 0; i < count; i++) {
        const Nexterm_ControlPlane_ExecBatchCommand_table_t c =
            Nexterm_ControlPlane_ExecBatchCommand_vec_at(cmds, i);
        ids[i] = Nexterm_ControlPlane_ExecBatchCommand_id(c);
        commands[i] = Nexterm_ControlPlane_ExecBatchCommand_command(c);
    }

    ssh_credentials_t creds;
    extract_ssh_credentials(Nexterm_ControlPlane_ExecBatch_params(batch_msg), &creds);
    if (!creds.username) creds.username = "";

    jump_host_t jump_hosts[MAX_JUMP_HOSTS];
    int jump_count = 0;
    extract_jump_hosts_from_msg(
        Nexterm_ControlPlane_ExecBatch_jump_hosts(batch_msg),
        jump_hosts, &jump_count);

    LOG_DEBUG("ExecBatch: req=%s host=%s:%u commands=%zu (jump_hosts=%d)",
             req_id, host, port, count, jump_count);

    nexterm_ssh_exec_batch(cp, req_id, host, port, &creds,
                           ids, commands, (int)count, jump_hosts, jump_count);

    free(ids);
    free(commands);
}

#define PORT_CHECK_BANNER_WAIT_MS 2000u
#define PORT_CHECK_SSH_IDENT "SSH-2.0-Nexterm_StatusCheck\r\n"

/* SSH servers log a probe that closes before sending its identification
 * string as an error, so answer an SSH banner before closing. */
static void close_port_probe(const int fd, const uint32_t timeout_ms) {
    const uint32_t wait_ms = timeout_ms < PORT_CHECK_BANNER_WAIT_MS ? timeout_ms : PORT_CHECK_BANNER_WAIT_MS;
    struct pollfd pfd = { .fd = fd, .events = POLLIN };
    char banner[8];

    if (nx_poll(&pfd, 1, (int)wait_ms) == 1
        && recv(fd, banner, sizeof(banner), 0) >= 4
        && memcmp(banner, "SSH-", 4) == 0)
        send(fd, PORT_CHECK_SSH_IDENT, sizeof(PORT_CHECK_SSH_IDENT) - 1, MSG_NOSIGNAL);

    nx_sock_close(fd);
}

static bool check_port_open(const char* host, const uint16_t port, const uint32_t timeout_ms) {
    struct addrinfo hints = {0};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;

    char port_str[8];
    snprintf(port_str, sizeof(port_str), "%u", port);

    struct addrinfo* res = NULL;
    if (getaddrinfo(host, port_str, &hints, &res) != 0 || !res) {
        if (res) freeaddrinfo(res);
        return false;
    }

    const int fd = (int)socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (fd < 0) {
        freeaddrinfo(res);
        return false;
    }

    nx_sock_set_nonblocking(fd, true);

    int rc = connect(fd, res->ai_addr, (socklen_t)res->ai_addrlen);
    freeaddrinfo(res);

    if (rc == 0) {
        close_port_probe(fd, timeout_ms);
        return true;
    }

    if (!nx_sock_connect_pending()) {
        nx_sock_close(fd);
        return false;
    }

    struct pollfd pfd = { .fd = fd, .events = POLLOUT };
    rc = nx_poll(&pfd, 1, (int)timeout_ms);

    if (rc <= 0) {
        nx_sock_close(fd);
        return false;
    }

    int err = 0;
    socklen_t len = sizeof(err);
    getsockopt(fd, SOL_SOCKET, SO_ERROR, (void*)&err, &len);
    if (err != 0) {
        nx_sock_close(fd);
        return false;
    }

    close_port_probe(fd, timeout_ms);
    return true;
}

typedef struct {
    nexterm_control_plane_t* cp;
    char* request_id;
    char** ids;
    char** hosts;
    uint16_t* ports;
    size_t count;
    uint32_t timeout_ms;
} port_check_ctx_t;

static void free_port_check_ctx(port_check_ctx_t* ctx) {
    for (size_t i = 0; i < ctx->count; i++) {
        free(ctx->ids[i]);
        free(ctx->hosts[i]);
    }
    free(ctx->ids);
    free(ctx->hosts);
    free(ctx->ports);
    free(ctx->request_id);
    free(ctx);
}

#define PORT_CHECK_MAX_WORKERS 32

typedef struct {
    port_check_ctx_t* ctx;
    bool* results;
    pthread_mutex_t lock;
    size_t next;
} port_check_work_t;

static void* port_check_worker(void* arg) {
    port_check_work_t* work = (port_check_work_t*)arg;
    for (;;) {
        pthread_mutex_lock(&work->lock);
        const size_t i = work->next++;
        pthread_mutex_unlock(&work->lock);
        if (i >= work->ctx->count) return NULL;
        work->results[i] = check_port_open(work->ctx->hosts[i], work->ctx->ports[i],
                                           work->ctx->timeout_ms);
    }
}

static void* port_check_thread(void* arg) {
    port_check_ctx_t* ctx = (port_check_ctx_t*)arg;
    bool* results = calloc(ctx->count, sizeof(bool));
    if (!results) {
        free_port_check_ctx(ctx);
        return NULL;
    }

    port_check_work_t work = { .ctx = ctx, .results = results, .next = 0 };
    pthread_mutex_init(&work.lock, NULL);

    const size_t worker_count = ctx->count < PORT_CHECK_MAX_WORKERS ? ctx->count : PORT_CHECK_MAX_WORKERS;
    pthread_t workers[PORT_CHECK_MAX_WORKERS];
    size_t started = 0;
    while (started < worker_count
           && pthread_create(&workers[started], NULL, port_check_worker, &work) == 0)
        started++;

    if (started == 0) port_check_worker(&work);
    for (size_t i = 0; i < started; i++) pthread_join(workers[i], NULL);
    pthread_mutex_destroy(&work.lock);

    nexterm_cp_send_port_check_result(ctx->cp, ctx->request_id,
                                      (const char**)ctx->ids, results, ctx->count);
    free(results);
    free_port_check_ctx(ctx);
    return NULL;
}

static void handle_port_check(nexterm_control_plane_t* cp,
                               const Nexterm_ControlPlane_Envelope_table_t envelope) {
    const Nexterm_ControlPlane_PortCheck_table_t pc_msg =
        Nexterm_ControlPlane_Envelope_port_check(envelope);
    if (!pc_msg) return;

    const char* req_id = Nexterm_ControlPlane_PortCheck_request_id(pc_msg);
    uint32_t timeout_ms = Nexterm_ControlPlane_PortCheck_timeout_ms(pc_msg);
    if (timeout_ms == 0) timeout_ms = 2000;

    Nexterm_ControlPlane_PortCheckTarget_vec_t targets =
        Nexterm_ControlPlane_PortCheck_targets(pc_msg);
    size_t count = targets ? Nexterm_ControlPlane_PortCheckTarget_vec_len(targets) : 0;
    if (!req_id || count == 0) return;

    port_check_ctx_t* ctx = calloc(1, sizeof(port_check_ctx_t));
    ctx->cp = cp;
    ctx->request_id = strdup(req_id);
    ctx->count = count;
    ctx->timeout_ms = timeout_ms;
    ctx->ids = calloc(count, sizeof(char*));
    ctx->hosts = calloc(count, sizeof(char*));
    ctx->ports = calloc(count, sizeof(uint16_t));

    for (size_t i = 0; i < count; i++) {
        const Nexterm_ControlPlane_PortCheckTarget_table_t t =
            Nexterm_ControlPlane_PortCheckTarget_vec_at(targets, i);
        const char* id = Nexterm_ControlPlane_PortCheckTarget_id(t);
        const char* host = Nexterm_ControlPlane_PortCheckTarget_host(t);
        ctx->ids[i] = strdup(id ? id : "");
        ctx->hosts[i] = strdup(host ? host : "");
        ctx->ports[i] = Nexterm_ControlPlane_PortCheckTarget_port(t);
    }

    pthread_t thread;
    if (pthread_create(&thread, NULL, port_check_thread, ctx) != 0) {
        free_port_check_ctx(ctx);
        return;
    }
    pthread_detach(thread);
}

static void handle_http_fetch(nexterm_control_plane_t* cp,
                               const Nexterm_ControlPlane_Envelope_table_t envelope) {
    const Nexterm_ControlPlane_HttpFetch_table_t fetch_msg =
        Nexterm_ControlPlane_Envelope_http_fetch(envelope);
    if (!fetch_msg) {
        LOG_WARN("Invalid HttpFetch message");
        return;
    }

    const char* req_id = Nexterm_ControlPlane_HttpFetch_request_id(fetch_msg);
    const char* method = Nexterm_ControlPlane_HttpFetch_method(fetch_msg);
    const char* url = Nexterm_ControlPlane_HttpFetch_url(fetch_msg);
    const char* body = Nexterm_ControlPlane_HttpFetch_body(fetch_msg);
    const uint32_t timeout_ms = Nexterm_ControlPlane_HttpFetch_timeout_ms(fetch_msg);
    const char* trust_mode = Nexterm_ControlPlane_HttpFetch_trust_mode(fetch_msg);
    const char* trust_pins = Nexterm_ControlPlane_HttpFetch_trust_pins(fetch_msg);
    const bool trust_ca = Nexterm_ControlPlane_HttpFetch_trust_ca(fetch_msg);

    if (!req_id || !method || !url) {
        LOG_WARN("HttpFetch: missing required fields");
        return;
    }

    Nexterm_ControlPlane_HttpHeader_vec_t headers =
        Nexterm_ControlPlane_HttpFetch_headers(fetch_msg);
    size_t header_count = headers ? Nexterm_ControlPlane_HttpHeader_vec_len(headers) : 0;

    const char** header_names = NULL;
    const char** header_values = NULL;

    if (header_count > 0) {
        header_names = calloc(header_count, sizeof(char*));
        header_values = calloc(header_count, sizeof(char*));
        for (size_t i = 0; i < header_count; i++) {
            const Nexterm_ControlPlane_HttpHeader_table_t h =
                Nexterm_ControlPlane_HttpHeader_vec_at(headers, i);
            header_names[i] = Nexterm_ControlPlane_HttpHeader_name(h);
            header_values[i] = Nexterm_ControlPlane_HttpHeader_value(h);
        }
    }

    nexterm_http_fetch(cp, req_id, method, url, header_names, header_values,
                       header_count, body, timeout_ms,
                       trust_mode, trust_pins, trust_ca);

    free(header_names);
    free(header_values);
}

static void handle_message(nexterm_control_plane_t* cp, const uint8_t* buf) {
    const Nexterm_ControlPlane_Envelope_table_t envelope = Nexterm_ControlPlane_Envelope_as_root(buf);
    if (!envelope) {
        LOG_WARN("Failed to parse envelope");
        return;
    }

    switch (Nexterm_ControlPlane_Envelope_msg_type(envelope)) {
        case Nexterm_ControlPlane_MessageType_EngineHelloAck:
            handle_engine_hello_ack(cp, envelope);
            break;
        case Nexterm_ControlPlane_MessageType_Ping:
            handle_ping(cp, envelope);
            break;
        case Nexterm_ControlPlane_MessageType_Pong: {
            const Nexterm_ControlPlane_Pong_table_t pong =
                Nexterm_ControlPlane_Envelope_pong(envelope);
            const uint64_t ts = pong ? Nexterm_ControlPlane_Pong_timestamp(pong) : 0;
            LOG_TRACE("Pong received (ts=%lu)", (unsigned long)ts);
            break;
        }
        case Nexterm_ControlPlane_MessageType_SessionOpen:
            handle_session_open(cp, envelope);
            break;
        case Nexterm_ControlPlane_MessageType_SessionClose:
            handle_session_close(cp, envelope);
            break;
        case Nexterm_ControlPlane_MessageType_SessionResize:
            handle_session_resize(envelope);
            break;
        case Nexterm_ControlPlane_MessageType_DisplayCapture:
            handle_display_capture(cp, envelope);
            break;
        case Nexterm_ControlPlane_MessageType_InjectInput:
            handle_inject_input(envelope);
            break;
        case Nexterm_ControlPlane_MessageType_ViewerAttach:
            handle_viewer_attach(cp, envelope);
            break;
        case Nexterm_ControlPlane_MessageType_ExecCommand:
            handle_exec_command(cp, envelope);
            break;
        case Nexterm_ControlPlane_MessageType_ExecBatch:
            handle_exec_batch(cp, envelope);
            break;
        case Nexterm_ControlPlane_MessageType_PortCheck:
            handle_port_check(cp, envelope);
            break;
        case Nexterm_ControlPlane_MessageType_HttpFetch:
            handle_http_fetch(cp, envelope);
            break;
        default:
            LOG_WARN("Unknown message type: %d",
                     Nexterm_ControlPlane_Envelope_msg_type(envelope));
            break;
    }
}

static bool read_one_frame(nexterm_control_plane_t* cp) {
    uint32_t payload_len;
    uint8_t* payload = nexterm_read_frame_s(cp->sock_fd, cp->ssl, CP_MAX_FRAME_SIZE, &payload_len);
    if (!payload) {
        if (cp->running) {
            LOG_WARN("Control plane connection lost");
            cp->connected = false;
        }
        return false;
    }

    handle_message(cp, payload);
    free(payload);
    return true;
}

static void* read_loop(void* arg) {
    nexterm_control_plane_t* cp = (nexterm_control_plane_t*)arg;
    while (cp->running && read_one_frame(cp));
    cp->running = false;
    return NULL;
}

static int send_ping(nexterm_control_plane_t* cp) {
    flatcc_builder_t builder;
    flatcc_builder_init(&builder);

    Nexterm_ControlPlane_Envelope_start_as_root(&builder);
    Nexterm_ControlPlane_Envelope_msg_type_add(&builder, Nexterm_ControlPlane_MessageType_Ping);
    Nexterm_ControlPlane_Envelope_ping_start(&builder);

    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    Nexterm_ControlPlane_Ping_timestamp_add(&builder,
        (uint64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000);

    Nexterm_ControlPlane_Envelope_ping_end(&builder);
    Nexterm_ControlPlane_Envelope_end_as_root(&builder);

    return cp_send(cp, &builder);
}

static void* keepalive_loop(void* arg) {
    nexterm_control_plane_t* cp = (nexterm_control_plane_t*)arg;

    while (cp->running) {
        for (uint32_t waited = 0; cp->running && waited < cp->keepalive_interval_ms; waited += 100) {
            struct timespec ts = { .tv_sec = 0, .tv_nsec = 100 * 1000000L };
            nanosleep(&ts, NULL);
        }

        if (!cp->running || !cp->connected) continue;

        if (send_ping(cp) != 0)
            LOG_WARN("Failed to send keepalive ping");
    }

    return NULL;
}

nexterm_control_plane_t* nexterm_cp_create(const char* server_host,
                                           const uint16_t server_port,
                                           const char* registration_token,
                                           const bool use_tls,
                                           const char* ca_cert_path,
                                           const bool tls_skip_verify) {
    nexterm_control_plane_t* cp = calloc(1, sizeof(nexterm_control_plane_t));
    if (!cp) return NULL;

    cp->server_host = strdup(server_host);
    cp->server_port = server_port;
    cp->registration_token = registration_token ? strdup(registration_token) : strdup("");

    if (!cp->server_host || !cp->registration_token) {
        free(cp->server_host);
        free(cp->registration_token);
        free(cp);
        return NULL;
    }

    cp->sock_fd = -1;
    cp->connected = false;
    cp->running = false;
    cp->keepalive_interval_ms = 10000;
    cp->reconnect_delay_ms = 5000;
    cp->use_tls = use_tls;
    cp->ssl_ctx = NULL;
    cp->ssl = NULL;

    if (use_tls) {
        cp->ssl_ctx = nexterm_tls_client_ctx_create(ca_cert_path, tls_skip_verify);
        if (!cp->ssl_ctx) {
            LOG_ERROR("Failed to create TLS context");
            free(cp->server_host);
            free(cp->registration_token);
            free(cp);
            return NULL;
        }
        LOG_DEBUG("TLS enabled for control plane connections");
    }

    pthread_mutex_init(&cp->send_mutex, NULL);
    return cp;
}

static void cp_close(nexterm_control_plane_t* cp) {
    pthread_mutex_lock(&cp->send_mutex);
    cp->connected = false;
    if (cp->ssl) {
        nexterm_tls_cleanup(cp->ssl);
        cp->ssl = NULL;
    }
    nx_sock_close(cp->sock_fd);
    cp->sock_fd = -1;
    pthread_mutex_unlock(&cp->send_mutex);
}

int nexterm_cp_start(nexterm_control_plane_t* cp) {
    LOG_INFO("Connecting to control plane at %s:%u%s",
             cp->server_host, cp->server_port,
             cp->use_tls ? " (TLS)" : "");

    cp->sock_fd = nexterm_tcp_connect(cp->server_host, cp->server_port);
    if (cp->sock_fd < 0) {
        LOG_ERROR("Failed to connect to control plane");
        return -1;
    }

    if (cp->use_tls) {
        cp->ssl = nexterm_tls_handshake(cp->ssl_ctx, cp->sock_fd);
        if (!cp->ssl) {
            LOG_ERROR("TLS handshake failed for control plane");
            goto fail;
        }
    }

    cp->running = true;

    if (send_engine_hello(cp) != 0) {
        LOG_ERROR("Failed to send EngineHello");
        goto fail;
    }

    if (pthread_create(&cp->read_thread, NULL, read_loop, cp) != 0) {
        LOG_ERROR("Failed to start read thread");
        goto fail;
    }

    if (pthread_create(&cp->keepalive_thread, NULL, keepalive_loop, cp) != 0) {
        LOG_ERROR("Failed to start keepalive thread");
        cp->running = false;
        nx_sock_shutdown(cp->sock_fd);
        pthread_join(cp->read_thread, NULL);
        goto fail;
    }

    cp->started = true;
    LOG_DEBUG("Control plane client started");
    return 0;

fail:
    cp->running = false;
    cp_close(cp);
    return -1;
}

void nexterm_cp_stop(nexterm_control_plane_t* cp) {
    if (!cp->started) return;
    cp->started = false;

    LOG_DEBUG("Stopping control plane client");
    cp->running = false;

    nx_sock_shutdown(cp->sock_fd);

    pthread_join(cp->read_thread, NULL);
    pthread_join(cp->keepalive_thread, NULL);

    cp_close(cp);
}

void nexterm_cp_destroy(nexterm_control_plane_t* cp) {
    if (!cp) return;
    nexterm_cp_stop(cp);
    if (cp->ssl_ctx) {
        SSL_CTX_free(cp->ssl_ctx);
        cp->ssl_ctx = NULL;
    }
    pthread_mutex_destroy(&cp->send_mutex);
    free(cp->server_host);
    free(cp->registration_token);
    free(cp);
}

int nexterm_cp_send_session_result(nexterm_control_plane_t* cp,
                                   const char* session_id,
                                   bool success,
                                   const char* error_message,
                                   const char* connection_id) {
    nexterm_peer_t* rejected = nexterm_trust_take_rejected();

    flatcc_builder_t builder;
    flatcc_builder_init(&builder);

    Nexterm_ControlPlane_Envelope_start_as_root(&builder);
    Nexterm_ControlPlane_Envelope_msg_type_add(&builder, Nexterm_ControlPlane_MessageType_SessionOpenResult);

    Nexterm_ControlPlane_Envelope_session_open_result_start(&builder);
    Nexterm_ControlPlane_SessionOpenResult_session_id_create_str(&builder, session_id);
    Nexterm_ControlPlane_SessionOpenResult_success_add(&builder, success);

    if (!success) {
        Nexterm_ControlPlane_SessionOpenResult_error_code_add(&builder, rejected
            ? Nexterm_ControlPlane_ErrorCode_HostUntrusted
            : Nexterm_ControlPlane_ErrorCode_ConnectionFailed);
        if (error_message)
            Nexterm_ControlPlane_SessionOpenResult_error_message_create_str(&builder, error_message);
        if (rejected)
            Nexterm_ControlPlane_SessionOpenResult_peer_add(&builder, nexterm_cp_build_peer(&builder, rejected));
    }
    nexterm_peer_free(rejected);

    if (connection_id)
        Nexterm_ControlPlane_SessionOpenResult_connection_id_create_str(&builder, connection_id);

    Nexterm_ControlPlane_Envelope_session_open_result_end(&builder);
    Nexterm_ControlPlane_Envelope_end_as_root(&builder);

    return cp_send(cp, &builder);
}

int nexterm_cp_send_connection_error(nexterm_control_plane_t* cp,
                                     const char* session_id,
                                     const char* error_message,
                                     const nexterm_peer_t* peer) {
    flatcc_builder_t builder;
    flatcc_builder_init(&builder);

    Nexterm_ControlPlane_Envelope_start_as_root(&builder);
    Nexterm_ControlPlane_Envelope_msg_type_add(&builder, Nexterm_ControlPlane_MessageType_ConnectionError);

    Nexterm_ControlPlane_Envelope_connection_error_start(&builder);
    Nexterm_ControlPlane_ConnectionError_session_id_create_str(&builder, session_id);
    Nexterm_ControlPlane_ConnectionError_error_code_add(&builder, peer
        ? Nexterm_ControlPlane_ErrorCode_HostUntrusted
        : Nexterm_ControlPlane_ErrorCode_ConnectionFailed);
    if (error_message)
        Nexterm_ControlPlane_ConnectionError_error_message_create_str(&builder, error_message);
    if (peer)
        Nexterm_ControlPlane_ConnectionError_peer_add(&builder, nexterm_cp_build_peer(&builder, peer));
    Nexterm_ControlPlane_Envelope_connection_error_end(&builder);
    Nexterm_ControlPlane_Envelope_end_as_root(&builder);

    return cp_send(cp, &builder);
}

int nexterm_cp_send_session_closed(nexterm_control_plane_t* cp,
                                    const char* session_id,
                                    const char* reason) {
    flatcc_builder_t builder;
    flatcc_builder_init(&builder);

    Nexterm_ControlPlane_Envelope_start_as_root(&builder);
    Nexterm_ControlPlane_Envelope_msg_type_add(&builder, Nexterm_ControlPlane_MessageType_SessionClosed);

    Nexterm_ControlPlane_Envelope_session_closed_start(&builder);
    Nexterm_ControlPlane_SessionClosed_session_id_create_str(&builder, session_id);
    if (reason)
        Nexterm_ControlPlane_SessionClosed_reason_create_str(&builder, reason);
    Nexterm_ControlPlane_Envelope_session_closed_end(&builder);
    Nexterm_ControlPlane_Envelope_end_as_root(&builder);

    return cp_send(cp, &builder);
}

typedef struct { int fd; SSL* ssl; } cp_raw_conn_t;

static int cp_connect_raw(const nexterm_control_plane_t* cp, cp_raw_conn_t* c) {
    c->fd = nexterm_tcp_connect(cp->server_host, cp->server_port);
    if (c->fd < 0) return -1;
    c->ssl = NULL;
    if (cp->use_tls) {
        c->ssl = nexterm_tls_handshake(cp->ssl_ctx, c->fd);
        if (!c->ssl) { nx_sock_close(c->fd); return -1; }
    }
    return 0;
}

static void cp_close_raw(const cp_raw_conn_t* c) {
    if (c->ssl) nexterm_tls_cleanup(c->ssl);
    nx_sock_close(c->fd);
}

static int open_data_connection(const nexterm_control_plane_t* cp,
                                const char* session_id, const char* connection_id) {
    LOG_DEBUG("Opening data connection for session %s%s",
             session_id, cp->use_tls ? " (TLS)" : "");

    cp_raw_conn_t conn;
    if (cp_connect_raw(cp, &conn) != 0) {
        LOG_ERROR("Failed to open data connection for session %s", session_id);
        return -1;
    }

    flatcc_builder_t builder;
    flatcc_builder_init(&builder);

    Nexterm_ControlPlane_Envelope_start_as_root(&builder);
    Nexterm_ControlPlane_Envelope_msg_type_add(&builder, Nexterm_ControlPlane_MessageType_ConnectionReady);
    Nexterm_ControlPlane_Envelope_connection_ready_start(&builder);
    Nexterm_ControlPlane_ConnectionReady_session_id_create_str(&builder, session_id);
    if (connection_id)
        Nexterm_ControlPlane_ConnectionReady_connection_id_create_str(&builder, connection_id);
    Nexterm_ControlPlane_Envelope_connection_ready_end(&builder);
    Nexterm_ControlPlane_Envelope_end_as_root(&builder);

    if (finalize_and_send(&builder, conn.fd, conn.ssl) != 0) {
        LOG_ERROR("Failed to send ConnectionReady for session %s", session_id);
        cp_close_raw(&conn);
        return -1;
    }

    if (conn.ssl) {
        const int plain_fd = nexterm_tls_proxy_start(conn.ssl, conn.fd);
        if (plain_fd < 0) {
            LOG_ERROR("Failed to start TLS proxy for session %s", session_id);
            cp_close_raw(&conn);
            return -1;
        }
        LOG_DEBUG("TLS data connection proxied for session %s (plain_fd=%d)", session_id, plain_fd);
        return plain_fd;
    }

    LOG_DEBUG("Data connection established for session %s (fd=%d)", session_id, conn.fd);
    return conn.fd;
}

int nexterm_cp_open_data_connection(const nexterm_control_plane_t* cp,
                                    const char* session_id) {
    return open_data_connection(cp, session_id, NULL);
}

int nexterm_cp_open_viewer_connection(const nexterm_control_plane_t* cp,
                                      const char* session_id,
                                      const char* viewer_id) {
    return open_data_connection(cp, session_id, viewer_id);
}

int nexterm_cp_send_session_activity(nexterm_control_plane_t* cp,
                                     const char* session_id,
                                     const nexterm_cp_viewer_activity_t* viewers,
                                     const size_t count) {
    flatcc_builder_t builder;
    flatcc_builder_init(&builder);

    Nexterm_ControlPlane_Envelope_start_as_root(&builder);
    Nexterm_ControlPlane_Envelope_msg_type_add(&builder, Nexterm_ControlPlane_MessageType_SessionActivity);

    Nexterm_ControlPlane_Envelope_session_activity_start(&builder);
    Nexterm_ControlPlane_SessionActivity_session_id_create_str(&builder, session_id);
    Nexterm_ControlPlane_SessionActivity_viewers_start(&builder);
    for (size_t i = 0; i < count; i++) {
        Nexterm_ControlPlane_SessionActivity_viewers_push_start(&builder);
        Nexterm_ControlPlane_ViewerActivity_viewer_id_create_str(&builder, viewers[i].viewer_id);
        Nexterm_ControlPlane_ViewerActivity_typing_add(&builder, viewers[i].typing);
        Nexterm_ControlPlane_ViewerActivity_input_add(&builder, viewers[i].input);
        Nexterm_ControlPlane_ViewerActivity_active_add(&builder, viewers[i].active);
        Nexterm_ControlPlane_SessionActivity_viewers_push_end(&builder);
    }
    Nexterm_ControlPlane_SessionActivity_viewers_end(&builder);
    Nexterm_ControlPlane_Envelope_session_activity_end(&builder);
    Nexterm_ControlPlane_Envelope_end_as_root(&builder);

    return cp_send(cp, &builder);
}

int nexterm_cp_send_exec_result(nexterm_control_plane_t* cp,
                                const char* request_id,
                                bool success,
                                const char* stdout_data,
                                const char* stderr_data,
                                const int32_t exit_code,
                                const char* error_message) {
    nexterm_peer_t* rejected = nexterm_trust_take_rejected();

    flatcc_builder_t builder;
    flatcc_builder_init(&builder);

    Nexterm_ControlPlane_Envelope_start_as_root(&builder);
    Nexterm_ControlPlane_Envelope_msg_type_add(&builder,
        Nexterm_ControlPlane_MessageType_ExecCommandResult);

    Nexterm_ControlPlane_Envelope_exec_command_result_start(&builder);
    Nexterm_ControlPlane_ExecCommandResult_request_id_create_str(&builder, request_id);
    Nexterm_ControlPlane_ExecCommandResult_success_add(&builder, success);
    Nexterm_ControlPlane_ExecCommandResult_exit_code_add(&builder, exit_code);

    if (stdout_data)
        Nexterm_ControlPlane_ExecCommandResult_stdout_data_create_str(&builder, stdout_data);
    if (stderr_data)
        Nexterm_ControlPlane_ExecCommandResult_stderr_data_create_str(&builder, stderr_data);
    if (error_message)
        Nexterm_ControlPlane_ExecCommandResult_error_message_create_str(&builder, error_message);
    if (rejected && !success)
        Nexterm_ControlPlane_ExecCommandResult_peer_add(&builder, nexterm_cp_build_peer(&builder, rejected));
    nexterm_peer_free(rejected);

    Nexterm_ControlPlane_Envelope_exec_command_result_end(&builder);
    Nexterm_ControlPlane_Envelope_end_as_root(&builder);

    return cp_send(cp, &builder);
}

int nexterm_cp_send_exec_batch_result(nexterm_control_plane_t* cp,
                                      const char* request_id,
                                      bool success,
                                      const char* error_message,
                                      const exec_batch_entry_t* entries,
                                      const size_t count) {
    nexterm_peer_t* rejected = nexterm_trust_take_rejected();

    flatcc_builder_t builder;
    flatcc_builder_init(&builder);

    Nexterm_ControlPlane_Envelope_start_as_root(&builder);
    Nexterm_ControlPlane_Envelope_msg_type_add(&builder,
        Nexterm_ControlPlane_MessageType_ExecBatchResult);

    Nexterm_ControlPlane_Envelope_exec_batch_result_start(&builder);
    Nexterm_ControlPlane_ExecBatchResult_request_id_create_str(&builder, request_id);
    Nexterm_ControlPlane_ExecBatchResult_success_add(&builder, success);
    if (error_message)
        Nexterm_ControlPlane_ExecBatchResult_error_message_create_str(&builder, error_message);

    if (entries && count > 0) {
        Nexterm_ControlPlane_ExecBatchResult_results_start(&builder);
        for (size_t i = 0; i < count; i++) {
            Nexterm_ControlPlane_ExecBatchResult_results_push_start(&builder);
            Nexterm_ControlPlane_ExecBatchEntry_id_create_str(&builder,
                entries[i].id ? entries[i].id : "");
            Nexterm_ControlPlane_ExecBatchEntry_success_add(&builder, entries[i].success);
            if (entries[i].stdout_data)
                Nexterm_ControlPlane_ExecBatchEntry_stdout_data_create_str(&builder, entries[i].stdout_data);
            if (entries[i].stderr_data)
                Nexterm_ControlPlane_ExecBatchEntry_stderr_data_create_str(&builder, entries[i].stderr_data);
            Nexterm_ControlPlane_ExecBatchEntry_exit_code_add(&builder, entries[i].exit_code);
            if (entries[i].error_message)
                Nexterm_ControlPlane_ExecBatchEntry_error_message_create_str(&builder, entries[i].error_message);
            Nexterm_ControlPlane_ExecBatchResult_results_push_end(&builder);
        }
        Nexterm_ControlPlane_ExecBatchResult_results_end(&builder);
    }

    if (rejected && !success)
        Nexterm_ControlPlane_ExecBatchResult_peer_add(&builder, nexterm_cp_build_peer(&builder, rejected));
    nexterm_peer_free(rejected);

    Nexterm_ControlPlane_Envelope_exec_batch_result_end(&builder);
    Nexterm_ControlPlane_Envelope_end_as_root(&builder);

    return cp_send(cp, &builder);
}

int nexterm_cp_send_port_check_result(nexterm_control_plane_t* cp,
                                       const char* request_id,
                                       const char** ids,
                                       const bool* online,
                                       const size_t count) {
    flatcc_builder_t builder;
    flatcc_builder_init(&builder);

    Nexterm_ControlPlane_Envelope_start_as_root(&builder);
    Nexterm_ControlPlane_Envelope_msg_type_add(&builder,
        Nexterm_ControlPlane_MessageType_PortCheckResult);

    Nexterm_ControlPlane_Envelope_port_check_result_start(&builder);
    Nexterm_ControlPlane_PortCheckResult_request_id_create_str(&builder, request_id);

    Nexterm_ControlPlane_PortCheckResult_results_start(&builder);
    for (size_t i = 0; i < count; i++) {
        Nexterm_ControlPlane_PortCheckResult_results_push_start(&builder);
        Nexterm_ControlPlane_PortCheckEntry_id_create_str(&builder, ids[i]);
        Nexterm_ControlPlane_PortCheckEntry_online_add(&builder, online[i]);
        Nexterm_ControlPlane_PortCheckResult_results_push_end(&builder);
    }
    Nexterm_ControlPlane_PortCheckResult_results_end(&builder);

    Nexterm_ControlPlane_Envelope_port_check_result_end(&builder);
    Nexterm_ControlPlane_Envelope_end_as_root(&builder);

    return cp_send(cp, &builder);
}

int nexterm_cp_upload_recording(const nexterm_control_plane_t* cp,
                                const char* session_id,
                                const char* file_path) {
    FILE* f = fopen(file_path, "rb");
    if (!f) { LOG_WARN("Recording file not found: %s", file_path); return -1; }

    fseek(f, 0, SEEK_END);
    const long file_size = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (file_size <= 0) { fclose(f); return -1; }

    LOG_DEBUG("Uploading recording for session %s (%ld bytes)", session_id, file_size);

    cp_raw_conn_t conn;
    if (cp_connect_raw(cp, &conn) != 0) {
        LOG_ERROR("Failed to open upload connection for session %s", session_id);
        fclose(f);
        return -1;
    }

    flatcc_builder_t builder;
    flatcc_builder_init(&builder);
    Nexterm_ControlPlane_Envelope_start_as_root(&builder);
    Nexterm_ControlPlane_Envelope_msg_type_add(&builder, Nexterm_ControlPlane_MessageType_RecordingUpload);
    Nexterm_ControlPlane_Envelope_recording_upload_start(&builder);
    Nexterm_ControlPlane_RecordingUpload_session_id_create_str(&builder, session_id);
    Nexterm_ControlPlane_RecordingUpload_file_size_add(&builder, (uint64_t)file_size);
    Nexterm_ControlPlane_Envelope_recording_upload_end(&builder);
    Nexterm_ControlPlane_Envelope_end_as_root(&builder);

    if (finalize_and_send(&builder, conn.fd, conn.ssl) != 0) {
        LOG_ERROR("Failed to send RecordingUpload header for session %s", session_id);
        cp_close_raw(&conn);
        fclose(f);
        return -1;
    }

    uint8_t buf[32768];
    size_t total_sent = 0;
    int ret = 0;

    while (total_sent < (size_t)file_size) {
        const size_t n = fread(buf, 1, sizeof(buf), f);
        if (n == 0) { ret = -1; break; }
        if (nexterm_write_exact_s(conn.fd, conn.ssl, buf, n) != 0) { ret = -1; break; }
        total_sent += n;
    }

    fclose(f);
    cp_close_raw(&conn);

    if (ret == 0) {
        LOG_DEBUG("Recording uploaded for session %s (%zu bytes)", session_id, total_sent);
        unlink(file_path);
    }
    return ret;
}
