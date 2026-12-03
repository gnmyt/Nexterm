#include "rdp.h"
#include "log.h"

#include <freerdp/channels/cliprdr.h>
#include <winpr/clipboard.h>
#include <winpr/string.h>

#include <stdlib.h>
#include <string.h>

static rdp_t* rdp_of(const CliprdrClientContext* cliprdr) {
    return cliprdr->custom;
}

static UINT send_format_list(CliprdrClientContext* cliprdr) {
    CLIPRDR_FORMAT formats[] = { { .formatId = CF_TEXT }, { .formatId = CF_UNICODETEXT } };
    CLIPRDR_FORMAT_LIST list = {
        .common = { .msgType = CB_FORMAT_LIST },
        .formats = formats,
        .numFormats = 2,
    };
    return cliprdr->ClientFormatList(cliprdr, &list);
}

static UINT on_monitor_ready(CliprdrClientContext* cliprdr, const CLIPRDR_MONITOR_READY* ready) {
    (void) ready;
    CLIPRDR_GENERAL_CAPABILITY_SET general = {
        .capabilitySetType = CB_CAPSTYPE_GENERAL,
        .capabilitySetLength = 12,
        .version = CB_CAPS_VERSION_2,
        .generalFlags = CB_USE_LONG_FORMAT_NAMES,
    };
    CLIPRDR_CAPABILITIES capabilities = {
        .cCapabilitiesSets = 1,
        .capabilitySets = (CLIPRDR_CAPABILITY_SET*) &general,
    };
    const UINT status = cliprdr->ClientCapabilities(cliprdr, &capabilities);
    return status != CHANNEL_RC_OK ? status : send_format_list(cliprdr);
}

static bool has_format(const CLIPRDR_FORMAT_LIST* list, const UINT32 id) {
    for (UINT32 i = 0; i < list->numFormats; i++)
        if (list->formats[i].formatId == id) return true;
    return false;
}

static UINT on_format_list(CliprdrClientContext* cliprdr, const CLIPRDR_FORMAT_LIST* list) {
    rdp_t* rdp = rdp_of(cliprdr);
    CLIPRDR_FORMAT_LIST_RESPONSE response = {
        .common = { .msgType = CB_FORMAT_LIST_RESPONSE, .msgFlags = CB_RESPONSE_OK },
    };
    cliprdr->ClientFormatListResponse(cliprdr, &response);

    const UINT32 format = has_format(list, CF_UNICODETEXT) ? CF_UNICODETEXT : has_format(list, CF_TEXT) ? CF_TEXT : 0;
    if (!format) return CHANNEL_RC_OK;

    rdp->clip_requested = format;
    const CLIPRDR_FORMAT_DATA_REQUEST request = { .requestedFormatId = format };
    return cliprdr->ClientFormatDataRequest(cliprdr, &request);
}

static UINT on_format_list_response(CliprdrClientContext* cliprdr, const CLIPRDR_FORMAT_LIST_RESPONSE* response) {
    (void) cliprdr; (void) response;
    return CHANNEL_RC_OK;
}

static UINT on_server_capabilities(CliprdrClientContext* cliprdr, const CLIPRDR_CAPABILITIES* capabilities) {
    (void) cliprdr; (void) capabilities;
    return CHANNEL_RC_OK;
}

static BYTE* to_remote(const char* text, const size_t length, const UINT32 format, size_t* out_length) {
    char* crlf = malloc(length * 2 + 1);
    if (!crlf) return NULL;
    size_t n = 0;
    for (size_t i = 0; i < length; i++) {
        if (text[i] == '\n' && (i == 0 || text[i - 1] != '\r')) crlf[n++] = '\r';
        crlf[n++] = text[i];
    }
    crlf[n] = '\0';

    size_t chars = 0;
    WCHAR* wide = ConvertUtf8NToWCharAlloc(crlf, n, &chars);
    free(crlf);
    if (!wide) return NULL;

    if (format == CF_UNICODETEXT) {
        *out_length = (chars + 1) * sizeof(WCHAR);
        return (BYTE*) wide;
    }

    BYTE* narrow = malloc(chars + 1);
    for (size_t i = 0; narrow && i < chars; i++) narrow[i] = wide[i] < 0x100 ? (BYTE) wide[i] : '?';
    if (narrow) narrow[chars] = 0;
    free(wide);
    *out_length = chars + 1;
    return narrow;
}

static UINT on_format_data_request(CliprdrClientContext* cliprdr, const CLIPRDR_FORMAT_DATA_REQUEST* request) {
    rdp_t* rdp = rdp_of(cliprdr);
    size_t length = 0;
    BYTE* data = NULL;

    if (request->requestedFormatId == CF_UNICODETEXT || request->requestedFormatId == CF_TEXT) {
        pthread_mutex_lock(&rdp->lock);
        data = to_remote(rdp->clip_text ? rdp->clip_text : "", rdp->clip_length, request->requestedFormatId, &length);
        pthread_mutex_unlock(&rdp->lock);
    }

    CLIPRDR_FORMAT_DATA_RESPONSE response = {
        .common = { .msgType = CB_FORMAT_DATA_RESPONSE, .msgFlags = data ? CB_RESPONSE_OK : CB_RESPONSE_FAIL, .dataLen = data ? (UINT32) length : 0 },
        .requestedFormatData = data,
    };
    const UINT status = cliprdr->ClientFormatDataResponse(cliprdr, &response);
    free(data);
    return status;
}

static UINT on_format_data_response(CliprdrClientContext* cliprdr, const CLIPRDR_FORMAT_DATA_RESPONSE* response) {
    rdp_t* rdp = rdp_of(cliprdr);
    const BYTE* data = response->requestedFormatData;
    const size_t length = response->common.dataLen;
    if (response->common.msgFlags != CB_RESPONSE_OK || !data) return CHANNEL_RC_OK;

    char* text = NULL;
    size_t text_length = 0;
    if (rdp->clip_requested == CF_UNICODETEXT) {
        const WCHAR* wide = (const WCHAR*) data;
        const size_t chars = _wcsnlen(wide, length / sizeof(WCHAR));
        text = ConvertWCharNToUtf8Alloc(wide, chars, &text_length);
    } else {
        const size_t chars = strnlen((const char*) data, length);
        text = malloc(chars * 2 + 1);
        for (size_t i = 0; text && i < chars; i++) {
            if (data[i] < 0x80) text[text_length++] = (char) data[i];
            else {
                text[text_length++] = (char) (0xC0 | (data[i] >> 6));
                text[text_length++] = (char) (0x80 | (data[i] & 0x3F));
            }
        }
    }
    if (!text) return CHANNEL_RC_OK;

    size_t n = 0;
    for (size_t i = 0; i < text_length; i++)
        if (!(text[i] == '\r' && i + 1 < text_length && text[i + 1] == '\n')) text[n++] = text[i];

    nx_emit_clipboard(rdp->src, text, n);
    free(text);
    return CHANNEL_RC_OK;
}

void rdp_clipboard_connected(rdp_t* rdp, CliprdrClientContext* cliprdr) {
    cliprdr->custom = rdp;
    cliprdr->MonitorReady = on_monitor_ready;
    cliprdr->ServerCapabilities = on_server_capabilities;
    cliprdr->ServerFormatList = on_format_list;
    cliprdr->ServerFormatListResponse = on_format_list_response;
    cliprdr->ServerFormatDataRequest = on_format_data_request;
    cliprdr->ServerFormatDataResponse = on_format_data_response;

    pthread_mutex_lock(&rdp->lock);
    rdp->cliprdr = cliprdr;
    pthread_mutex_unlock(&rdp->lock);
}

void rdp_clipboard_disconnected(rdp_t* rdp) {
    pthread_mutex_lock(&rdp->lock);
    rdp->cliprdr = NULL;
    pthread_mutex_unlock(&rdp->lock);
}

void rdp_clipboard_set(nx_source* src, const char* text, const size_t length) {
    rdp_t* rdp = src->data;
    if (!rdp) return;

    char* copy = malloc(length + 1);
    if (!copy) return;
    memcpy(copy, text, length);
    copy[length] = '\0';

    pthread_mutex_lock(&rdp->lock);
    free(rdp->clip_text);
    rdp->clip_text = copy;
    rdp->clip_length = length;
    rdp->clip_announce = true;
    pthread_mutex_unlock(&rdp->lock);
    SetEvent(rdp->wake);
}

void rdp_clipboard_announce(rdp_t* rdp) {
    pthread_mutex_lock(&rdp->lock);
    CliprdrClientContext* cliprdr = rdp->clip_announce ? rdp->cliprdr : NULL;
    if (cliprdr) rdp->clip_announce = false;
    pthread_mutex_unlock(&rdp->lock);
    if (cliprdr && send_format_list(cliprdr) != CHANNEL_RC_OK) LOG_DEBUG("[rdp] the clipboard could not be announced");
}
