#ifndef NEXTERM_CONNECTION_H
#define NEXTERM_CONNECTION_H

#include "session.h"

void nexterm_connection_close(nexterm_session_t* session);

void nexterm_connection_close_all(int wait_ms);

#endif
