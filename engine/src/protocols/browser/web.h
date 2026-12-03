#ifndef NEXTERM_WEB_H
#define NEXTERM_WEB_H

#include "session.h"

struct nexterm_control_plane;

int nexterm_web_prepare(nexterm_session_t* session,
                        struct nexterm_control_plane* cp,
                        uint16_t* out_vnc_port);

void nexterm_web_teardown(nexterm_session_t* session);

typedef void (*nexterm_web_event_sink)(void* user, const char* json, int sticky_slot);

void nexterm_web_attach_sink(const nexterm_session_t* session, nexterm_web_event_sink sink, void* user);

int nexterm_web_command(const nexterm_session_t* session, const char* command);

#endif
