#ifndef NEXTERM_SESSION_H
#define NEXTERM_SESSION_H

#include <stdint.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <pthread.h>

#define MAX_SESSION_ID_LEN 64
#define MAX_SESSIONS 256
#define MAX_PARAMS 128

typedef enum {
    SESSION_TYPE_VNC,
    SESSION_TYPE_RDP,
    SESSION_TYPE_SSH,
    SESSION_TYPE_SFTP,
    SESSION_TYPE_TELNET,
    SESSION_TYPE_TUNNEL,
    SESSION_TYPE_WEBSOCKET,
    SESSION_TYPE_DEMO,
    SESSION_TYPE_WEB,
    SESSION_TYPE_MOONLIGHT,
    SESSION_TYPE_RUSTDESK,
    SESSION_TYPE_UNKNOWN,
} session_type_t;

typedef enum {
    SESSION_STATE_PENDING,
    SESSION_STATE_CONNECTING,
    SESSION_STATE_ACTIVE,
    SESSION_STATE_CLOSING,
    SESSION_STATE_CLOSED,
} session_state_t;

typedef struct {
    char key[64];
    char* value;
} session_param_t;

typedef struct nexterm_session {
    char session_id[MAX_SESSION_ID_LEN];
    session_type_t type;
    _Atomic session_state_t state;

    char host[256];
    uint16_t port;

    session_param_t params[MAX_PARAMS];
    int param_count;

    atomic_uint_least16_t pending_cols;
    atomic_uint_least16_t pending_rows;
    atomic_bool resize_pending;

    int data_fd;

    void* web_ctx;
    void* stream_ctx;

    void* ssh_session;
    void* ssh_channel;
    int ssh_sock;

    int telnet_sock;

    pthread_t thread;
    bool thread_active;
} nexterm_session_t;

typedef struct {
    nexterm_session_t sessions[MAX_SESSIONS];
    int count;
    pthread_mutex_t mutex;
} nexterm_session_manager_t;

static inline bool nexterm_session_advance(nexterm_session_t* session, session_state_t from, const session_state_t to) {
    return atomic_compare_exchange_strong(&session->state, &from, to);
}

void nexterm_sm_init(nexterm_session_manager_t* sm);

nexterm_session_t* nexterm_sm_create(nexterm_session_manager_t* sm,
                                     const char* session_id,
                                     session_type_t type,
                                     const char* host,
                                     uint16_t port);

void nexterm_sm_lock(nexterm_session_manager_t* sm);
void nexterm_sm_unlock(nexterm_session_manager_t* sm);

nexterm_session_t* nexterm_sm_find_locked(nexterm_session_manager_t* sm,
                                          const char* session_id);

void nexterm_sm_remove(nexterm_session_manager_t* sm,
                       const char* session_id);

void nexterm_sm_finish(nexterm_session_manager_t* sm,
                       const char* session_id);

void nexterm_sm_request_resize(nexterm_session_manager_t* sm,
                               const char* session_id,
                               uint16_t cols, uint16_t rows);

const char* nexterm_session_get_param(const nexterm_session_t* session,
                                      const char* key);

int nexterm_session_add_param(nexterm_session_t* session,
                              const char* key,
                              const char* value);

void nexterm_sm_destroy(nexterm_session_manager_t* sm);

#endif
