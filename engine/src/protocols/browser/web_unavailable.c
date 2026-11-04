#include "web.h"
#include "control_plane.h"

#include <stddef.h>

int nexterm_web_prepare(nexterm_session_t* session,
                        struct nexterm_control_plane* cp,
                        uint16_t* out_vnc_port) {
    (void)out_vnc_port;
    nexterm_cp_send_session_result(cp, session->session_id, false,
                                   "The remote browser is not available on Windows engines. "
                                   "Run it on an engine on Linux.", NULL);
    return -1;
}

void nexterm_web_teardown(nexterm_session_t* session) {
    (void)session;
}

void nexterm_web_attach_sink(const nexterm_session_t* session, const nexterm_web_event_sink sink, void* user) {
    (void)session; (void)sink; (void)user;
}

int nexterm_web_command(const nexterm_session_t* session, const char* command) {
    (void)session; (void)command;
    return -1;
}
