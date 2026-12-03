#ifndef NX_XCAPTURE_H
#define NX_XCAPTURE_H

#include "source.h"

typedef struct nx_xcapture nx_xcapture;

nx_xcapture* nx_xcapture_start(nx_source* src, const char* display);
void nx_xcapture_watch(nx_xcapture* capture, bool watched);
void nx_xcapture_stop(nx_xcapture* capture);

#endif
