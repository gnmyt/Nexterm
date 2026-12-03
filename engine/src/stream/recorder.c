#include "internal.h"
#include "log.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const uint8_t MAGIC[8] = { 'N', 'X', 'R', 'E', 'C', 1, 0, 0 };

struct nx_recorder {
    FILE* file;
    pthread_mutex_t lock;
    uint64_t start_us;
    bool failed;
};

nx_recorder* nx_recorder_open(const char* path) {
    nx_recorder* r = calloc(1, sizeof(*r));
    if (!r) return NULL;
    r->file = fopen(path, "wb");
    if (!r->file || fwrite(MAGIC, 1, sizeof(MAGIC), r->file) != sizeof(MAGIC)) {
        LOG_WARN("Recording %s could not be created: %s", path, strerror(errno));
        if (r->file) fclose(r->file);
        free(r);
        return NULL;
    }
    pthread_mutex_init(&r->lock, NULL);
    r->start_us = nx_now_us();
    return r;
}

void nx_recorder_write(nx_recorder* r, const nx_buf* message) {
    if (!r || !message) return;
    uint8_t time[4];
    pthread_mutex_lock(&r->lock);
    nx_put32(time, (uint32_t) ((nx_now_us() - r->start_us) / 1000));
    if (!r->failed && (fwrite(time, 1, 4, r->file) != 4 || fwrite(message->data, 1, message->size, r->file) != message->size)) {
        r->failed = true;
        LOG_WARN("Recording stopped: %s", strerror(errno));
    }
    pthread_mutex_unlock(&r->lock);
}

void nx_recorder_close(nx_recorder* r) {
    if (!r) return;
    nx_buf* end = nx_buf_alloc(5);
    if (end) {
        nx_put32(end->data, 1);
        end->data[4] = 0;
        nx_recorder_write(r, end);
        nx_buf_unref(end);
    }
    if (fclose(r->file) != 0 && !r->failed) LOG_WARN("Recording could not be finished: %s", strerror(errno));
    pthread_mutex_destroy(&r->lock);
    free(r);
}
