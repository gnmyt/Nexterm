#include "platform.h"

#include "internal.h"
#include "log.h"

#include "stream_reader.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

#undef ns
#define ns(x) FLATBUFFERS_WRAP_NAMESPACE(Nexterm_Stream, x)

#define TIMEOUT_SECONDS 30

struct nx_drive_call {
    uint32_t id;
    nx_viewer* viewer;
    bool done;
    int status;
    nx_drive_reply* reply;
    pthread_cond_t cond;
    struct nx_drive_call* next;
};

void nx_drive_init(nx_drive* d) {
    pthread_mutex_init(&d->lock, NULL);
    d->next_id = 1;
}

void nx_drive_destroy(nx_drive* d) {
    pthread_mutex_destroy(&d->lock);
}

void nx_drive_reply_free(nx_drive_reply* reply) {
    free(reply->data);
    for (int i = 0; i < reply->entry_count; i++) free(reply->entries[i].name);
    free(reply->entries);
    memset(reply, 0, sizeof(*reply));
}

int nx_drive_request_viewer(nx_drive* d, nx_viewer* viewer, const nx_drive_request* request, nx_drive_reply* reply) {
    memset(reply, 0, sizeof(*reply));
    if (!viewer) return NX_DRIVE_EACCES;

    struct nx_drive_call call = { .viewer = viewer, .status = NX_DRIVE_EIO, .reply = reply };
    nx_cond_init_monotonic(&call.cond);

    pthread_mutex_lock(&d->lock);
    call.id = d->next_id++;
    call.next = d->calls;
    d->calls = &call;
    pthread_mutex_unlock(&d->lock);

    nx_buf* message = nx_msg_drive_request(call.id, request);
    const bool sent = message && nx_viewer_send_bulk(viewer, message, true);
    nx_buf_unref(message);

    struct timespec deadline;
    clock_gettime(CLOCK_MONOTONIC, &deadline);
    deadline.tv_sec += TIMEOUT_SECONDS;

    pthread_mutex_lock(&d->lock);
    while (sent && !call.done) {
        if (nx_cond_timedwait_monotonic(&call.cond, &d->lock, &deadline) == ETIMEDOUT) break;
    }
    for (struct nx_drive_call** at = &d->calls; *at; at = &(*at)->next) {
        if (*at == &call) {
            *at = call.next;
            break;
        }
    }
    const int status = call.done ? call.status : sent ? NX_DRIVE_EIO : NX_DRIVE_EACCES;
    pthread_mutex_unlock(&d->lock);
    pthread_cond_destroy(&call.cond);
    return status;
}

static void read_entry(ns(DriveEntry_table_t) from, nx_drive_entry* to, bool with_name) {
    if (!from) return;
    const char* name = ns(DriveEntry_name(from));
    to->name = with_name ? strdup(name ? name : "") : NULL;
    to->size = ns(DriveEntry_size(from));
    to->attributes = ns(DriveEntry_attributes(from));
    to->ctime = ns(DriveEntry_ctime(from));
    to->mtime = ns(DriveEntry_mtime(from));
    to->atime = ns(DriveEntry_atime(from));
}

void nx_drive_response(nx_drive* d, const nx_viewer* viewer, const void* table) {
    ns(DriveResponse_table_t) response = (ns(DriveResponse_table_t)) table;
    uint32_t id = ns(DriveResponse_id(response));

    pthread_mutex_lock(&d->lock);
    struct nx_drive_call* call = d->calls;
    while (call && (call->id != id || call->viewer != viewer || call->done)) call = call->next;
    if (call) {
        nx_drive_reply* reply = call->reply;
        call->status = ns(DriveResponse_status(response));
        reply->handle = ns(DriveResponse_handle(response));
        reply->written = ns(DriveResponse_written(response));
        read_entry(ns(DriveResponse_entry(response)), &reply->entry, false);

        flatbuffers_uint8_vec_t data = ns(DriveResponse_data(response));
        size_t length = data ? flatbuffers_uint8_vec_len(data) : 0;
        if (length && (reply->data = malloc(length)) != NULL) {
            memcpy(reply->data, data, length);
            reply->data_length = length;
        }

        ns(DriveEntry_vec_t) entries = ns(DriveResponse_entries(response));
        size_t count = entries ? ns(DriveEntry_vec_len(entries)) : 0;
        if (count && (reply->entries = calloc(count, sizeof(nx_drive_entry))) != NULL) {
            for (size_t i = 0; i < count; i++) read_entry(ns(DriveEntry_vec_at(entries, i)), &reply->entries[i], true);
            reply->entry_count = (int) count;
        }
        call->done = true;
        pthread_cond_signal(&call->cond);
    }
    pthread_mutex_unlock(&d->lock);
}

void nx_drive_viewer_gone(nx_drive* d, const nx_viewer* viewer) {
    pthread_mutex_lock(&d->lock);
    for (struct nx_drive_call* call = d->calls; call; call = call->next) {
        if (call->viewer != viewer || call->done) continue;
        call->status = NX_DRIVE_EACCES;
        call->done = true;
        pthread_cond_signal(&call->cond);
    }
    pthread_mutex_unlock(&d->lock);
}
