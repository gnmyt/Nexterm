#include "platform.h"
#include "ssh.h"
#include "ssh_common.h"
#include "control_plane.h"
#include "nexterm_io.h"
#include "log.h"
#include "session.h"

extern nexterm_session_manager_t g_session_manager;

#include <libssh2.h>

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define SSH_READ_BUF_SIZE  16384
#define SSH_EXEC_BUF_SIZE  (256 * 1024)
#define SSH_KEEPALIVE_INTERVAL_SECONDS 10
#define SSH_SILENCE_LIMIT_SECONDS 30

int nexterm_extract_jump_hosts(const nexterm_session_t* session,
                               jump_host_t* jump_hosts,
                               const int max_jump_hosts) {
    const char* count_str = nexterm_session_get_param(session, "jumpHostCount");
    if (!count_str) return 0;
    int count = (int)strtol(count_str, NULL, 10);
    if (count <= 0) return 0;
    if (count > max_jump_hosts) count = max_jump_hosts;

    for (int i = 0; i < count; i++) {
        char key[64];
        memset(&jump_hosts[i], 0, sizeof(jump_host_t));

        snprintf(key, sizeof(key), "jumpHost%d_host", i);
        const char* host = nexterm_session_get_param(session, key);
        if (!host || host[0] == '\0') return i;
        snprintf(jump_hosts[i].host, sizeof(jump_hosts[i].host), "%s", host);

        snprintf(key, sizeof(key), "jumpHost%d_port", i);
        const char* port_str = nexterm_session_get_param(session, key);
        jump_hosts[i].port = port_str ? (uint16_t)strtol(port_str, NULL, 10) : 22;

        snprintf(key, sizeof(key), "jumpHost%d_username", i);
        const char* username = nexterm_session_get_param(session, key);
        if (username) snprintf(jump_hosts[i].username, sizeof(jump_hosts[i].username), "%s", username);

        snprintf(key, sizeof(key), "jumpHost%d_password", i);
        jump_hosts[i].password = (char*)nexterm_session_get_param(session, key);

        snprintf(key, sizeof(key), "jumpHost%d_privateKey", i);
        jump_hosts[i].private_key = (char*)nexterm_session_get_param(session, key);

        snprintf(key, sizeof(key), "jumpHost%d_passphrase", i);
        jump_hosts[i].passphrase = (char*)nexterm_session_get_param(session, key);
    }
    return count;
}

typedef struct {
    nexterm_session_t* session;
    nexterm_control_plane_t* cp;
} ssh_thread_args_t;

static void nanosleep_ms(const unsigned int ms) {
    struct timespec ts = {
        .tv_sec = ms / 1000,
        .tv_nsec = (ms % 1000) * 1000000L
    };
    nanosleep(&ts, NULL);
}

static int ssh_write_to_channel(LIBSSH2_CHANNEL* channel,
                                const char* buf, const size_t len) {
    size_t written = 0;
    while (written < len) {
        const ssize_t w = libssh2_channel_write(channel, buf + written, len - written);
        if (w == LIBSSH2_ERROR_EAGAIN) {
            nanosleep_ms(1);
            continue;
        }
        if (w < 0) return -1;
        written += (size_t)w;
    }
    return 0;
}

static int ssh_read_channel_to_fd(LIBSSH2_CHANNEL* channel, const int fd) {
    char buf[SSH_READ_BUF_SIZE];
    for (;;) {
        const ssize_t n = libssh2_channel_read(channel, buf, sizeof(buf));
        if (n == LIBSSH2_ERROR_EAGAIN) return 0;
        if (n < 0) return -1;
        if (n == 0) return 0;
        if (nexterm_write_exact(fd, (const uint8_t*)buf, (size_t)n) != 0) return -1;
    }
}

static void ssh_drain_channel(LIBSSH2_CHANNEL* channel, const int fd) {
    char buf[SSH_READ_BUF_SIZE];
    for (;;) {
        const ssize_t n = libssh2_channel_read(channel, buf, sizeof(buf));
        if (n <= 0) break;
        nexterm_write_exact(fd, (const uint8_t*)buf, (size_t)n);
    }
}

static void ssh_apply_pending_resize(nexterm_session_t* session,
                                     LIBSSH2_CHANNEL* channel) {
    uint16_t cols, rows;
    nexterm_sm_lock(&g_session_manager);
    const bool pending = session->resize_pending;
    cols = session->pending_cols;
    rows = session->pending_rows;
    session->resize_pending = false;
    nexterm_sm_unlock(&g_session_manager);

    if (!pending) return;

    const int rc = libssh2_channel_request_pty_size(channel, cols, rows);
    if (rc && rc != LIBSSH2_ERROR_EAGAIN)
        LOG_WARN("SSH session %s: PTY resize failed (rc=%d)", session->session_id, rc);
    else
        LOG_DEBUG("SSH session %s: resized to %ux%u", session->session_id, cols, rows);
}

typedef enum {
    SSH_END_CONTINUE = 0,
    SSH_END_NORMAL,
    SSH_END_DISCONNECTED,
} ssh_end_reason_t;

typedef struct {
    LIBSSH2_SESSION* ssh;
    time_t last_heard;
} ssh_liveness_t;

static time_t ssh_monotonic_seconds(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return now.tv_sec;
}

static bool ssh_peer_silent(ssh_liveness_t* liveness) {
    int next = 0;
    libssh2_keepalive_send(liveness->ssh, &next);
    return ssh_monotonic_seconds() - liveness->last_heard > SSH_SILENCE_LIMIT_SECONDS;
}

static ssh_end_reason_t ssh_bridge_poll(nexterm_session_t* session, const int data_fd, const int ssh_sock,
                           LIBSSH2_CHANNEL* channel, ssh_liveness_t* liveness) {
    char buf[SSH_READ_BUF_SIZE];
    struct pollfd fds[2] = {
        { .fd = data_fd,  .events = POLLIN },
        { .fd = ssh_sock, .events = POLLIN },
    };

    ssh_apply_pending_resize(session, channel);

    if (ssh_read_channel_to_fd(channel, data_fd) != 0)
        return SSH_END_DISCONNECTED;

    if (ssh_peer_silent(liveness)) {
        LOG_WARN("SSH session %s: no reply from the server for %d seconds", session->session_id, SSH_SILENCE_LIMIT_SECONDS);
        return SSH_END_DISCONNECTED;
    }

    const int ret = nx_poll(fds, 2, 200);
    if (ret < 0)
        return errno == EINTR ? SSH_END_CONTINUE : SSH_END_DISCONNECTED;
    if (ret == 0)
        return SSH_END_CONTINUE;

    if (fds[1].revents & POLLIN) liveness->last_heard = ssh_monotonic_seconds();

    if (fds[0].revents & POLLIN) {
        const ssize_t n = nx_sock_read(data_fd, buf, sizeof(buf));
        if (n <= 0) return SSH_END_NORMAL;
        if (ssh_write_to_channel(channel, buf, (size_t)n) != 0) return SSH_END_DISCONNECTED;
    }

    if ((fds[1].revents & POLLIN)
            && ssh_read_channel_to_fd(channel, data_fd) != 0)
        return SSH_END_DISCONNECTED;

    if (fds[1].revents & (POLLERR | POLLHUP)) {
        ssh_drain_channel(channel, data_fd);
        return SSH_END_DISCONNECTED;
    }

    if (fds[0].revents & (POLLERR | POLLHUP))
        return SSH_END_NORMAL;

    if (libssh2_channel_eof(channel)) {
        ssh_drain_channel(channel, data_fd);
        return SSH_END_NORMAL;
    }

    return SSH_END_CONTINUE;
}

static ssh_end_reason_t ssh_bridge_data(nexterm_session_t* session, const int data_fd,
                            LIBSSH2_SESSION* ssh_session, LIBSSH2_CHANNEL* channel, const int ssh_sock) {
    ssh_end_reason_t reason = SSH_END_NORMAL;
    ssh_liveness_t liveness = { .ssh = ssh_session, .last_heard = ssh_monotonic_seconds() };
    libssh2_keepalive_config(ssh_session, 1, SSH_KEEPALIVE_INTERVAL_SECONDS);
    while (session->state == SESSION_STATE_ACTIVE) {
        const ssh_end_reason_t r = ssh_bridge_poll(session, data_fd, ssh_sock, channel, &liveness);
        if (r != SSH_END_CONTINUE) { reason = r; break; }
    }
    return reason;
}

static void* ssh_session_thread(void* arg) {
    ssh_thread_args_t* args = arg;
    nexterm_session_t* session = args->session;
    nexterm_control_plane_t* cp = args->cp;
    int data_fd = -1;
    int ssh_sock = -1;
    LIBSSH2_SESSION* ssh_session = NULL;
    LIBSSH2_CHANNEL* channel = NULL;
    jump_chain_t jump_chain = {0};
    ssh_end_reason_t end_reason = SSH_END_NORMAL;

    nexterm_session_advance(session, SESSION_STATE_PENDING, SESSION_STATE_CONNECTING);

    const char* username = nexterm_session_get_param(session, "username");
    const char* password = nexterm_session_get_param(session, "password");
    const char* private_key = nexterm_session_get_param(session, "privateKey");
    const char* passphrase = nexterm_session_get_param(session, "passphrase");

    if (!username || username[0] == '\0') {
        LOG_ERROR("SSH session %s: missing username", session->session_id);
        nexterm_cp_send_session_result(cp, session->session_id, false,
                                       "Missing username", NULL);
        goto cleanup;
    }

    jump_host_t jump_hosts[MAX_JUMP_HOSTS];
    const int jump_count = nexterm_extract_jump_hosts(session, jump_hosts, MAX_JUMP_HOSTS);

    LOG_DEBUG("SSH session %s: connecting to %s:%u as %s (jump_hosts=%d)",
             session->session_id, session->host, session->port, username, jump_count);

    data_fd = nexterm_cp_open_data_connection(cp, session->session_id);
    if (data_fd < 0) {
        nexterm_cp_send_session_result(cp, session->session_id, false,
                                       "Failed to open data connection", NULL);
        goto cleanup;
    }

    nexterm_trust_t trust;
    nexterm_trust_from_session(session, &trust);

    if (nexterm_ssh_setup_with_jumphosts(session->host, session->port,
            jump_hosts, jump_count, &trust, &ssh_sock, &ssh_session, &jump_chain) != 0) {
        nexterm_cp_send_session_result(cp, session->session_id, false,
                                       "Failed to connect to SSH host", NULL);
        goto cleanup;
    }

    if (nexterm_ssh_auth(ssh_session, username, password, private_key, passphrase) != 0) {
        nexterm_cp_send_session_result(cp, session->session_id, false,
                                       "SSH authentication failed", NULL);
        goto cleanup;
    }

    LOG_DEBUG("SSH session %s: authenticated", session->session_id);

    channel = libssh2_channel_open_session(ssh_session);
    if (!channel) {
        nexterm_cp_send_session_result(cp, session->session_id, false,
                                       "Failed to open SSH channel", NULL);
        goto cleanup;
    }

    if (libssh2_channel_request_pty(channel, "xterm-256color") != 0) {
        nexterm_cp_send_session_result(cp, session->session_id, false,
                                       "Failed to request PTY", NULL);
        goto cleanup;
    }

    if (libssh2_channel_shell(channel) != 0) {
        nexterm_cp_send_session_result(cp, session->session_id, false,
                                       "Failed to start shell", NULL);
        goto cleanup;
    }

    libssh2_session_set_blocking(ssh_session, 0);

    session->ssh_session = ssh_session;
    session->ssh_channel = channel;
    session->ssh_sock = ssh_sock;
    nexterm_session_advance(session, SESSION_STATE_CONNECTING, SESSION_STATE_ACTIVE);
    nexterm_cp_send_session_result(cp, session->session_id, true, NULL, NULL);

    LOG_DEBUG("SSH session %s active (target=%s:%d, user=%s)",
             session->session_id, session->host, session->port, username);

    end_reason = ssh_bridge_data(session, data_fd, ssh_session, channel, ssh_sock);

    LOG_DEBUG("SSH session %s ending (reason=%s)", session->session_id,
        end_reason == SSH_END_DISCONNECTED ? "disconnected" : "normal");

cleanup:
    session->ssh_session = NULL;
    session->ssh_channel = NULL;
    session->ssh_sock = -1;

    nexterm_ssh_full_cleanup(ssh_session, channel, ssh_sock, &jump_chain, "Session ended");

    char sid[MAX_SESSION_ID_LEN];
    snprintf(sid, sizeof(sid), "%s", session->session_id);
    nexterm_cp_send_session_closed(cp, sid,
        end_reason == SSH_END_DISCONNECTED ? "connection lost" : "session ended");

    if (data_fd >= 0)
        nx_sock_close(data_fd);

    nexterm_sm_finish(&g_session_manager, sid);

    free(args);
    return NULL;
}

int nexterm_ssh_start(nexterm_session_t* session,
                      nexterm_control_plane_t* cp) {
    ssh_thread_args_t* args = calloc(1, sizeof(ssh_thread_args_t));
    if (!args) return -1;

    args->session = session;
    args->cp = cp;

    if (pthread_create(&session->thread, NULL, ssh_session_thread, args) != 0) {
        LOG_ERROR("Failed to create SSH thread for session %s", session->session_id);
        free(args);
        return -1;
    }

    session->thread_active = true;
    pthread_detach(session->thread);
    return 0;
}

void nexterm_ssh_resize(const nexterm_session_t* session,
                        const uint16_t cols, const uint16_t rows) {
    nexterm_sm_request_resize(&g_session_manager, session->session_id, cols, rows);
}

static void* tunnel_session_thread(void* arg) {
    ssh_thread_args_t* args = arg;
    nexterm_session_t* session = args->session;
    nexterm_control_plane_t* cp = args->cp;
    int data_fd = -1;
    int ssh_sock = -1;
    LIBSSH2_SESSION* ssh_session = NULL;
    LIBSSH2_CHANNEL* channel = NULL;
    jump_chain_t jump_chain = {0};

    nexterm_session_advance(session, SESSION_STATE_PENDING, SESSION_STATE_CONNECTING);

    const char* username = nexterm_session_get_param(session, "username");
    const char* password = nexterm_session_get_param(session, "password");
    const char* private_key = nexterm_session_get_param(session, "privateKey");
    const char* passphrase = nexterm_session_get_param(session, "passphrase");
    const char* remote_host = nexterm_session_get_param(session, "remoteHost");
    const char* remote_port_str = nexterm_session_get_param(session, "remotePort");

    if (!username || username[0] == '\0') {
        nexterm_cp_send_session_result(cp, session->session_id, false, "Missing username", NULL);
        nexterm_sm_finish(&g_session_manager, session->session_id);
        free(args);
        return NULL;
    }
    if (!remote_host || !remote_port_str) {
        nexterm_cp_send_session_result(cp, session->session_id, false, "Missing remoteHost/remotePort", NULL);
        nexterm_sm_finish(&g_session_manager, session->session_id);
        free(args);
        return NULL;
    }

    char* endptr;
    const long remote_port = strtol(remote_port_str, &endptr, 10);
    if (*endptr != '\0' || remote_port <= 0 || remote_port > 65535) {
        nexterm_cp_send_session_result(cp, session->session_id, false, "Invalid remotePort", NULL);
        nexterm_sm_finish(&g_session_manager, session->session_id);
        free(args);
        return NULL;
    }

    jump_host_t jump_hosts[MAX_JUMP_HOSTS];
    const int jump_count = nexterm_extract_jump_hosts(session, jump_hosts, MAX_JUMP_HOSTS);

    LOG_DEBUG("Tunnel session %s: %s:%u -> forward to %s:%ld (jump_hosts=%d)",
             session->session_id, session->host, session->port, remote_host, remote_port, jump_count);

    data_fd = nexterm_cp_open_data_connection(cp, session->session_id);
    if (data_fd < 0) {
        nexterm_cp_send_session_result(cp, session->session_id, false,
                                       "Failed to open data connection", NULL);
        nexterm_sm_finish(&g_session_manager, session->session_id);
        free(args);
        return NULL;
    }

    nexterm_trust_t trust;
    nexterm_trust_from_session(session, &trust);

    if (nexterm_ssh_setup_with_jumphosts(session->host, session->port,
            jump_hosts, jump_count, &trust, &ssh_sock, &ssh_session, &jump_chain) != 0) {
        nexterm_cp_send_session_result(cp, session->session_id, false,
                                       "Failed to connect to SSH host", NULL);
        goto cleanup;
    }

    if (nexterm_ssh_auth(ssh_session, username, password, private_key, passphrase) != 0) {
        nexterm_cp_send_session_result(cp, session->session_id, false,
                                       "SSH authentication failed", NULL);
        goto cleanup;
    }

    channel = libssh2_channel_direct_tcpip(ssh_session, remote_host, (int)remote_port);
    if (!channel) {
        char* errmsg = NULL;
        libssh2_session_last_error(ssh_session, &errmsg, NULL, 0);
        LOG_ERROR("Tunnel session %s: forwardOut failed: %s",
                  session->session_id, errmsg ? errmsg : "unknown");
        nexterm_cp_send_session_result(cp, session->session_id, false,
                                       "Port forward failed", NULL);
        goto cleanup;
    }

    libssh2_session_set_blocking(ssh_session, 0);

    session->ssh_session = ssh_session;
    session->ssh_channel = channel;
    session->ssh_sock = ssh_sock;
    nexterm_session_advance(session, SESSION_STATE_CONNECTING, SESSION_STATE_ACTIVE);
    nexterm_cp_send_session_result(cp, session->session_id, true, NULL, NULL);

    LOG_DEBUG("Tunnel session %s active (%s:%u -> %s:%ld)",
             session->session_id, session->host, session->port, remote_host, remote_port);

    ssh_bridge_data(session, data_fd, ssh_session, channel, ssh_sock);

    LOG_DEBUG("Tunnel session %s ending", session->session_id);

cleanup:
    session->ssh_session = NULL;
    session->ssh_channel = NULL;
    session->ssh_sock = -1;

    nexterm_ssh_full_cleanup(ssh_session, channel, ssh_sock, &jump_chain, "Tunnel ended");

    if (data_fd >= 0)
        nx_sock_close(data_fd);

    char sid[MAX_SESSION_ID_LEN];
    snprintf(sid, sizeof(sid), "%s", session->session_id);
    nexterm_cp_send_session_closed(cp, sid, "tunnel ended");
    nexterm_sm_finish(&g_session_manager, sid);

    free(args);
    return NULL;
}

int nexterm_tunnel_start(nexterm_session_t* session,
                         nexterm_control_plane_t* cp) {
    ssh_thread_args_t* args = calloc(1, sizeof(ssh_thread_args_t));
    if (!args) return -1;

    args->session = session;
    args->cp = cp;

    if (pthread_create(&session->thread, NULL, tunnel_session_thread, args) != 0) {
        LOG_ERROR("Failed to create tunnel thread for session %s", session->session_id);
        free(args);
        return -1;
    }

    session->thread_active = true;
    pthread_detach(session->thread);
    return 0;
}

typedef struct {
    nexterm_control_plane_t* cp;
    char request_id[128];
    char host[256];
    uint16_t port;
    char* username;
    char* password;
    char* private_key;
    char* passphrase;
    char* trust_mode;
    char* trust_pins;
    char* command;
    jump_host_t jump_hosts[MAX_JUMP_HOSTS];
    int jump_count;
} exec_cmd_args_t;

static void exec_cmd_free(exec_cmd_args_t* args) {
    free(args->username);
    free(args->password);
    free(args->private_key);
    free(args->passphrase);
    free(args->trust_mode);
    free(args->trust_pins);
    free(args->command);
    for (int i = 0; i < args->jump_count; i++) {
        free(args->jump_hosts[i].password);
        free(args->jump_hosts[i].private_key);
        free(args->jump_hosts[i].passphrase);
    }
    free(args);
}

static void* exec_command_thread(void* arg) {
    exec_cmd_args_t* args = arg;
    int ssh_sock = -1;
    LIBSSH2_SESSION* ssh = NULL;
    LIBSSH2_CHANNEL* channel = NULL;
    jump_chain_t jump_chain = {0};

    nexterm_trust_t trust;
    nexterm_trust_from_values(args->trust_mode, args->trust_pins, false, &trust);

    if (nexterm_ssh_setup_with_jumphosts(args->host, args->port,
            args->jump_hosts, args->jump_count, &trust, &ssh_sock, &ssh, &jump_chain) != 0) {
        nexterm_cp_send_exec_result(args->cp, args->request_id, false,
                                    NULL, NULL, -1, "Failed to connect to SSH host");
        exec_cmd_free(args);
        return NULL;
    }

    if (nexterm_ssh_auth(ssh, args->username, args->password,
                         args->private_key, args->passphrase) != 0) {
        nexterm_cp_send_exec_result(args->cp, args->request_id, false,
                                    NULL, NULL, -1, "SSH authentication failed");
        goto cleanup;
    }

    channel = libssh2_channel_open_session(ssh);
    if (!channel) {
        nexterm_cp_send_exec_result(args->cp, args->request_id, false,
                                    NULL, NULL, -1, "Failed to open SSH channel");
        goto cleanup;
    }

    if (libssh2_channel_exec(channel, args->command) != 0) {
        nexterm_cp_send_exec_result(args->cp, args->request_id, false,
                                    NULL, NULL, -1, "Failed to execute command");
        goto cleanup;
    }

    {
        char* stdout_buf = malloc(SSH_EXEC_BUF_SIZE);
        char* stderr_buf = malloc(SSH_EXEC_BUF_SIZE);
        if (!stdout_buf || !stderr_buf) {
            free(stdout_buf);
            free(stderr_buf);
            nexterm_cp_send_exec_result(args->cp, args->request_id, false,
                                        NULL, NULL, -1, "Out of memory");
            goto cleanup;
        }

        nexterm_ssh_read_stream(channel, stdout_buf, SSH_EXEC_BUF_SIZE, 0);
        nexterm_ssh_read_stream(channel, stderr_buf, SSH_EXEC_BUF_SIZE, 1);

        libssh2_channel_close(channel);
        libssh2_channel_wait_closed(channel);
        const int exit_code = libssh2_channel_get_exit_status(channel);

        nexterm_cp_send_exec_result(args->cp, args->request_id, true,
                                    stdout_buf, stderr_buf, exit_code, NULL);

        free(stdout_buf);
        free(stderr_buf);
        channel = NULL;
    }

cleanup:
    nexterm_ssh_full_cleanup(ssh, channel, ssh_sock, &jump_chain, "Done");
    exec_cmd_free(args);
    return NULL;
}

int nexterm_ssh_exec_command(nexterm_control_plane_t* cp,
                             const char* request_id,
                             const char* host, const uint16_t port,
                             const ssh_credentials_t* creds,
                             const char* command,
                             const jump_host_t* jump_hosts,
                             const int jump_count) {
    exec_cmd_args_t* args = calloc(1, sizeof(exec_cmd_args_t));
    if (!args) return -1;

    args->cp = cp;
    snprintf(args->request_id, sizeof(args->request_id), "%s", request_id);
    snprintf(args->host, sizeof(args->host), "%s", host);
    args->port = port;
    args->username = strdup(creds->username ? creds->username : "");
    args->password = strdup(creds->password ? creds->password : "");
    args->private_key = strdup(creds->private_key ? creds->private_key : "");
    args->passphrase = strdup(creds->passphrase ? creds->passphrase : "");
    args->trust_mode = strdup(creds->trust_mode ? creds->trust_mode : "");
    args->trust_pins = strdup(creds->trust_pins ? creds->trust_pins : "");
    args->command = strdup(command ? command : "");

    if (!args->username || !args->password || !args->private_key ||
        !args->passphrase || !args->trust_mode || !args->trust_pins || !args->command) {
        exec_cmd_free(args);
        return -1;
    }

    args->jump_count = (jump_count > MAX_JUMP_HOSTS) ? MAX_JUMP_HOSTS : jump_count;
    for (int i = 0; i < args->jump_count; i++) {
        snprintf(args->jump_hosts[i].host, sizeof(args->jump_hosts[i].host), "%s", jump_hosts[i].host);
        args->jump_hosts[i].port = jump_hosts[i].port;
        snprintf(args->jump_hosts[i].username, sizeof(args->jump_hosts[i].username), "%s", jump_hosts[i].username);
        args->jump_hosts[i].password = strdup(jump_hosts[i].password ? jump_hosts[i].password : "");
        args->jump_hosts[i].private_key = strdup(jump_hosts[i].private_key ? jump_hosts[i].private_key : "");
        args->jump_hosts[i].passphrase = strdup(jump_hosts[i].passphrase ? jump_hosts[i].passphrase : "");
    }

    pthread_t thread;
    if (pthread_create(&thread, NULL, exec_command_thread, args) != 0) {
        LOG_ERROR("Failed to create exec command thread for %s", request_id);
        exec_cmd_free(args);
        return -1;
    }
    pthread_detach(thread);
    return 0;
}

typedef struct {
    nexterm_control_plane_t* cp;
    char request_id[128];
    char host[256];
    uint16_t port;
    char* username;
    char* password;
    char* private_key;
    char* passphrase;
    char* trust_mode;
    char* trust_pins;
    char** ids;
    char** commands;
    int command_count;
    jump_host_t jump_hosts[MAX_JUMP_HOSTS];
    int jump_count;
} exec_batch_args_t;

static void exec_batch_free(exec_batch_args_t* args) {
    free(args->username);
    free(args->password);
    free(args->private_key);
    free(args->passphrase);
    free(args->trust_mode);
    free(args->trust_pins);
    if (args->ids) {
        for (int i = 0; i < args->command_count; i++) free(args->ids[i]);
        free(args->ids);
    }
    if (args->commands) {
        for (int i = 0; i < args->command_count; i++) free(args->commands[i]);
        free(args->commands);
    }
    for (int i = 0; i < args->jump_count; i++) {
        free(args->jump_hosts[i].password);
        free(args->jump_hosts[i].private_key);
        free(args->jump_hosts[i].passphrase);
    }
    free(args);
}

static void exec_batch_run_one(LIBSSH2_SESSION* ssh, const char* command,
                               exec_batch_entry_t* entry,
                               char** out_stdout, char** out_stderr) {
    *out_stdout = NULL;
    *out_stderr = NULL;
    entry->success = false;
    entry->exit_code = -1;

    LIBSSH2_CHANNEL* channel = libssh2_channel_open_session(ssh);
    if (!channel) {
        entry->error_message = "Failed to open SSH channel";
        return;
    }

    if (libssh2_channel_exec(channel, command) != 0) {
        entry->error_message = "Failed to execute command";
        libssh2_channel_free(channel);
        return;
    }

    char* stdout_buf = malloc(SSH_EXEC_BUF_SIZE);
    char* stderr_buf = malloc(SSH_EXEC_BUF_SIZE);
    if (!stdout_buf || !stderr_buf) {
        free(stdout_buf);
        free(stderr_buf);
        entry->error_message = "Out of memory";
        libssh2_channel_free(channel);
        return;
    }

    nexterm_ssh_read_stream(channel, stdout_buf, SSH_EXEC_BUF_SIZE, 0);
    nexterm_ssh_read_stream(channel, stderr_buf, SSH_EXEC_BUF_SIZE, 1);

    libssh2_channel_close(channel);
    libssh2_channel_wait_closed(channel);
    entry->exit_code = libssh2_channel_get_exit_status(channel);
    libssh2_channel_free(channel);

    *out_stdout = stdout_buf;
    *out_stderr = stderr_buf;
    entry->success = true;
    entry->stdout_data = stdout_buf;
    entry->stderr_data = stderr_buf;
    entry->error_message = NULL;
}

static void* exec_batch_thread(void* arg) {
    exec_batch_args_t* a = arg;
    int ssh_sock = -1;
    LIBSSH2_SESSION* ssh = NULL;
    jump_chain_t jump_chain = {0};

    nexterm_trust_t trust;
    nexterm_trust_from_values(a->trust_mode, a->trust_pins, false, &trust);

    if (nexterm_ssh_setup_with_jumphosts(a->host, a->port,
            a->jump_hosts, a->jump_count, &trust, &ssh_sock, &ssh, &jump_chain) != 0) {
        nexterm_cp_send_exec_batch_result(a->cp, a->request_id, false,
                                          "Failed to connect to SSH host", NULL, 0);
        exec_batch_free(a);
        return NULL;
    }

    if (nexterm_ssh_auth(ssh, a->username, a->password,
                         a->private_key, a->passphrase) != 0) {
        nexterm_cp_send_exec_batch_result(a->cp, a->request_id, false,
                                          "SSH authentication failed", NULL, 0);
        nexterm_ssh_full_cleanup(ssh, NULL, ssh_sock, &jump_chain, "Auth failed");
        exec_batch_free(a);
        return NULL;
    }

    exec_batch_entry_t* entries = calloc(a->command_count, sizeof(exec_batch_entry_t));
    char** outs = calloc(a->command_count, sizeof(char*));
    char** errs = calloc(a->command_count, sizeof(char*));
    if (!entries || !outs || !errs) {
        free(entries);
        free(outs);
        free(errs);
        nexterm_cp_send_exec_batch_result(a->cp, a->request_id, false,
                                          "Out of memory", NULL, 0);
        nexterm_ssh_full_cleanup(ssh, NULL, ssh_sock, &jump_chain, "OOM");
        exec_batch_free(a);
        return NULL;
    }

    for (int i = 0; i < a->command_count; i++) {
        entries[i].id = a->ids[i];
        exec_batch_run_one(ssh, a->commands[i], &entries[i], &outs[i], &errs[i]);
    }

    nexterm_cp_send_exec_batch_result(a->cp, a->request_id, true, NULL,
                                      entries, (size_t)a->command_count);

    for (int i = 0; i < a->command_count; i++) {
        free(outs[i]);
        free(errs[i]);
    }
    free(outs);
    free(errs);
    free(entries);

    nexterm_ssh_full_cleanup(ssh, NULL, ssh_sock, &jump_chain, "Batch done");
    exec_batch_free(a);
    return NULL;
}

int nexterm_ssh_exec_batch(nexterm_control_plane_t* cp,
                           const char* request_id,
                           const char* host, const uint16_t port,
                           const ssh_credentials_t* creds,
                           const char* const* ids,
                           const char* const* commands,
                           const int command_count,
                           const jump_host_t* jump_hosts,
                           const int jump_count) {
    if (command_count <= 0) {
        nexterm_cp_send_exec_batch_result(cp, request_id, false,
                                          "No commands supplied", NULL, 0);
        return -1;
    }

    exec_batch_args_t* args = calloc(1, sizeof(exec_batch_args_t));
    if (!args) return -1;

    args->cp = cp;
    snprintf(args->request_id, sizeof(args->request_id), "%s", request_id);
    snprintf(args->host, sizeof(args->host), "%s", host);
    args->port = port;
    args->username = strdup(creds->username ? creds->username : "");
    args->password = strdup(creds->password ? creds->password : "");
    args->private_key = strdup(creds->private_key ? creds->private_key : "");
    args->passphrase = strdup(creds->passphrase ? creds->passphrase : "");
    args->trust_mode = strdup(creds->trust_mode ? creds->trust_mode : "");
    args->trust_pins = strdup(creds->trust_pins ? creds->trust_pins : "");

    args->command_count = command_count;
    args->ids = calloc(command_count, sizeof(char*));
    args->commands = calloc(command_count, sizeof(char*));
    if (!args->username || !args->password || !args->private_key ||
        !args->passphrase || !args->trust_mode || !args->trust_pins || !args->ids || !args->commands) {
        exec_batch_free(args);
        nexterm_cp_send_exec_batch_result(cp, request_id, false, "Out of memory", NULL, 0);
        return -1;
    }

    for (int i = 0; i < command_count; i++) {
        args->ids[i] = strdup(ids[i] ? ids[i] : "");
        args->commands[i] = strdup(commands[i] ? commands[i] : "");
        if (!args->ids[i] || !args->commands[i]) {
            exec_batch_free(args);
            nexterm_cp_send_exec_batch_result(cp, request_id, false, "Out of memory", NULL, 0);
            return -1;
        }
    }

    args->jump_count = (jump_count > MAX_JUMP_HOSTS) ? MAX_JUMP_HOSTS : jump_count;
    for (int i = 0; i < args->jump_count; i++) {
        snprintf(args->jump_hosts[i].host, sizeof(args->jump_hosts[i].host), "%s", jump_hosts[i].host);
        args->jump_hosts[i].port = jump_hosts[i].port;
        snprintf(args->jump_hosts[i].username, sizeof(args->jump_hosts[i].username), "%s", jump_hosts[i].username);
        args->jump_hosts[i].password = strdup(jump_hosts[i].password ? jump_hosts[i].password : "");
        args->jump_hosts[i].private_key = strdup(jump_hosts[i].private_key ? jump_hosts[i].private_key : "");
        args->jump_hosts[i].passphrase = strdup(jump_hosts[i].passphrase ? jump_hosts[i].passphrase : "");
    }

    pthread_t thread;
    if (pthread_create(&thread, NULL, exec_batch_thread, args) != 0) {
        LOG_ERROR("Failed to create exec batch thread for %s", request_id);
        exec_batch_free(args);
        return -1;
    }
    pthread_detach(thread);
    return 0;
}
