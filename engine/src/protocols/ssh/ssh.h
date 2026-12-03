#ifndef NEXTERM_SSH_H
#define NEXTERM_SSH_H

#include "session.h"
#include "ssh_common.h"

struct nexterm_control_plane;

typedef struct {
    const char* username;
    const char* password;
    const char* private_key;
    const char* passphrase;
    const char* trust_mode;
    const char* trust_pins;
} ssh_credentials_t;

int nexterm_ssh_start(nexterm_session_t* session,
                      struct nexterm_control_plane* cp);

void nexterm_ssh_resize(const nexterm_session_t* session,
                        uint16_t cols, uint16_t rows);

int nexterm_tunnel_start(nexterm_session_t* session,
                         struct nexterm_control_plane* cp);

int nexterm_ssh_exec_command(struct nexterm_control_plane* cp,
                             const char* request_id,
                             const char* host, uint16_t port,
                             const ssh_credentials_t* creds,
                             const char* command,
                             const jump_host_t* jump_hosts,
                             int jump_count);

int nexterm_ssh_exec_batch(struct nexterm_control_plane* cp,
                           const char* request_id,
                           const char* host, uint16_t port,
                           const ssh_credentials_t* creds,
                           const char* const* ids,
                           const char* const* commands,
                           int command_count,
                           const jump_host_t* jump_hosts,
                           int jump_count);

int nexterm_extract_jump_hosts(const nexterm_session_t* session,
                               jump_host_t* jump_hosts,
                               int max_jump_hosts);

#endif
