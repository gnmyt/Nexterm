#ifndef NEXTERM_STREAM_SESSION_H
#define NEXTERM_STREAM_SESSION_H

#include "session.h"
#include "stream.h"

struct nexterm_control_plane;

int nexterm_stream_session_start(nexterm_session_t* session, struct nexterm_control_plane* cp);

int nexterm_stream_session_attach(const char* session_id, const struct nexterm_control_plane* cp,
                                  const char* viewer_id, bool can_write, int monitor, bool is_owner);

bool nexterm_stream_session_capture(const char* session_id, int monitor, bool pixels, bool cursor, nx_capture* out);

bool nexterm_stream_session_inject(const char* session_id, const nx_input_event* events, size_t count,
                                   const char* clipboard, int resize_monitor, int resize_width, int resize_height);

void nexterm_stream_session_wake(const nexterm_session_t* session);

#endif
