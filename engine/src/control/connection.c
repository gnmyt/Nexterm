#include "connection.h"
#include "stream_session.h"
#include "log.h"

#include <stdio.h>
#include <time.h>

extern nexterm_session_manager_t g_session_manager;

void nexterm_connection_close(nexterm_session_t* session) {
    if (session->state == SESSION_STATE_CLOSED ||
        session->state == SESSION_STATE_CLOSING)
        return;

    LOG_DEBUG("Closing connection for session %s", session->session_id);

    session->state = SESSION_STATE_CLOSING;

    nexterm_stream_session_wake(session);
}

void nexterm_connection_close_all(const int wait_ms) {
    for (int waited = 0;; waited += 50) {
        nexterm_sm_lock(&g_session_manager);
        const int open = g_session_manager.count;
        for (int i = 0; i < MAX_SESSIONS; i++)
            if (g_session_manager.sessions[i].session_id[0] != '\0')
                nexterm_connection_close(&g_session_manager.sessions[i]);
        nexterm_sm_unlock(&g_session_manager);

        if (open == 0 || waited >= wait_ms) return;
        struct timespec delay = { .tv_sec = 0, .tv_nsec = 50 * 1000000L };
        nanosleep(&delay, NULL);
    }
}
