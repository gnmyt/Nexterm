#ifndef NX_OPENH264_BINARY_H
#define NX_OPENH264_BINARY_H

#include <stddef.h>

#define NX_OPENH264_VERSION "2.7.0"
#define NX_OPENH264_NOTICE "OpenH264 Video Codec provided by Cisco Systems, Inc."

void nx_openh264_switch_off(void);

const char* nx_openh264_binary(void);

const char* nx_openh264_problem(void);

#endif
