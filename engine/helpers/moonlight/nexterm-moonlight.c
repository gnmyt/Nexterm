#include "nexterm_io.h"
#include "platform.h"

#include <Limelight.h>

#include <curl/curl.h>
#include <openssl/rand.h>

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

enum { MSG_KEY, MSG_MOVE, MSG_POSITION, MSG_BUTTON, MSG_SCROLL, MSG_KEYFRAME, MSG_TEXT };
enum { MSG_VIDEO, MSG_AUDIO, MSG_ENDED };

#define MAX_MESSAGE 16384
#define HTTPS_PORT_OFFSET (-5)

static int channel;
static pthread_mutex_t write_lock = PTHREAD_MUTEX_INITIALIZER;
static const char* request;
static uint32_t request_size;

static _Noreturn void finish(int error, const char* format, ...) {
    char message[512] = { MSG_ENDED, (char) error };
    va_list args;
    va_start(args, format);
    vsnprintf(message + 2, sizeof(message) - 2, format, args);
    va_end(args);
    nexterm_send_frame(channel, (uint8_t*) message, strlen(message + 2) + 3, &write_lock);
    _exit(0);
}

static const char* param(const char* key) {
    for (const char* at = request; at < request + request_size;) {
        const char* value = at + strlen(at) + 1;
        if (!strcmp(at, key)) return value;
        at = value + strlen(value) + 1;
    }
    return NULL;
}

static char* element(const char* xml, const char* tag) {
    char open[64];
    snprintf(open, sizeof(open), "<%s>", tag);
    const char* start = strstr(xml, open);
    if (!start) return strdup("");
    start += strlen(open);
    char* text = strdup(start);
    text[strcspn(text, "<")] = 0;
    return text;
}

static size_t collect(char* data, size_t size, size_t count, void* target) {
    char** body = target;
    const size_t length = strlen(*body);
    *body = realloc(*body, length + size * count + 1);
    memcpy(*body + length, data, size * count);
    (*body)[length + size * count] = 0;
    return size * count;
}

static char* host_get(const char* command, const char* query) {
    char url[2048];
    char* body = strdup("");
    snprintf(url, sizeof(url), strchr(param("host"), ':') ? "https://[%s]:%d/%s?uniqueid=0123456789ABCDEF%s" : "https://%s:%d/%s?uniqueid=0123456789ABCDEF%s",
             param("host"), atoi(param("port")) + HTTPS_PORT_OFFSET, command, query);

    CURL* curl = curl_easy_init();
    struct curl_blob cert = { (void*) param("client_cert"), strlen(param("client_cert")), CURL_BLOB_NOCOPY };
    struct curl_blob key = { (void*) param("client_key"), strlen(param("client_key")), CURL_BLOB_NOCOPY };
    struct curl_blob server = { (void*) param("server_cert"), strlen(param("server_cert")), CURL_BLOB_NOCOPY };
    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_SSLCERT_BLOB, &cert);
    curl_easy_setopt(curl, CURLOPT_SSLKEY_BLOB, &key);
    curl_easy_setopt(curl, CURLOPT_CAINFO_BLOB, &server);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 0L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 10L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 30L);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, collect);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &body);
    const CURLcode code = curl_easy_perform(curl);
    curl_easy_cleanup(curl);

    if (code == CURLE_PEER_FAILED_VERIFICATION) finish(1, "Not paired");
    if (code != CURLE_OK) finish(1, "Host unreachable");
    if (strstr(body, "status_code=\"401\"")) finish(1, "Not paired");
    if (strstr(body, "status_code=\"403\"")) finish(1, "Not allowed");
    if (!strstr(body, "status_code=\"200\"")) {
        const char* message = strstr(body, "status_message=\"");
        finish(1, "%.*s", message ? (int) strcspn(message + 16, "\"") : 0, message ? message + 16 : "");
    }
    return body;
}

static int find_app(const char* wanted) {
    for (const char* app = host_get("applist", ""); (app = strstr(app, "<App>")); app++)
        if (!wanted || !strcasecmp(element(app, "AppTitle"), wanted)) return atoi(element(app, "ID"));
    finish(1, "Application not found");
}

static int on_video(PDECODE_UNIT unit) {
    uint8_t* frame = malloc((size_t) unit->fullLength + 2);
    size_t size = 2;
    frame[0] = MSG_VIDEO;
    frame[1] = unit->frameType == FRAME_TYPE_IDR;
    for (PLENTRY part = unit->bufferList; part; size += (size_t) part->length, part = part->next)
        memcpy(frame + size, part->data, (size_t) part->length);
    nexterm_send_frame(channel, frame, size, &write_lock);
    free(frame);
    return DR_OK;
}

static void on_audio(char* data, int length) {
    uint8_t packet[1500] = { MSG_AUDIO };
    if (!data || length >= (int) sizeof(packet)) return;
    memcpy(packet + 1, data, (size_t) length);
    nexterm_send_frame(channel, packet, (size_t) length + 1, &write_lock);
}

static void on_stage_failed(int stage, int code) {
    (void) stage;
    (void) code;
    finish(1, "Stream failed to start (UDP ports blocked?)");
}

static void on_terminated(int code) {
    if (code == ML_ERROR_GRACEFUL_TERMINATION) finish(0, "Stream ended");
    if (code == ML_ERROR_NO_VIDEO_TRAFFIC) finish(1, "No video received (UDP ports blocked?)");
    finish(1, "Connection lost");
}

static void start_stream(void) {
    const char* info = host_get("serverinfo", "");
    const int app = find_app(param("app"));
    int running = strstr(element(info, "state"), "_SERVER_BUSY") ? atoi(element(info, "currentgame")) : 0;
    if (running && running != app) {
        host_get("cancel", "");
        running = 0;
    }

    STREAM_CONFIGURATION config;
    LiInitializeStreamConfiguration(&config);
    config.width = atoi(param("width"));
    config.height = atoi(param("height"));
    config.fps = atoi(param("fps"));
    config.bitrate = atoi(param("bitrate"));
    config.packetSize = 1392;
    config.streamingRemotely = STREAM_CFG_AUTO;
    config.audioConfiguration = AUDIO_CONFIGURATION_STEREO;
    config.supportedVideoFormats = VIDEO_FORMAT_H264;
    config.clientRefreshRateX100 = config.fps * 100;
    config.colorSpace = COLORSPACE_REC_601;
    config.colorRange = COLOR_RANGE_LIMITED;
    config.encryptionFlags = ENCFLG_ALL;

    uint8_t* key = (uint8_t*) config.remoteInputAesKey;
    uint8_t* id = (uint8_t*) config.remoteInputAesIv;
    char key_hex[33];
    if (RAND_bytes(key, 16) != 1 || RAND_bytes(id, 4) != 1) finish(1, "Stream failed to start");
    id[0] &= 0x7f;
    for (int i = 0; i < 16; i++) snprintf(key_hex + i * 2, 3, "%02x", key[i]);

    char query[1024];
    snprintf(query, sizeof(query), "&appid=%d&mode=%dx%dx%d&additionalStates=1&sops=0&rikey=%s&rikeyid=%d&localAudioPlayMode=0"
             "&surroundAudioInfo=%d&remoteControllersBitmap=0&gcmap=0&gcpersist=0%s", app, config.width, config.height, config.fps, key_hex,
             id[0] << 24 | id[1] << 16 | id[2] << 8 | id[3], SURROUNDAUDIOINFO_FROM_AUDIO_CONFIGURATION(AUDIO_CONFIGURATION_STEREO),
             LiGetLaunchUrlQueryParameters());
    const char* launched = host_get(running ? "resume" : "launch", query);

    SERVER_INFORMATION server;
    LiInitializeServerInformation(&server);
    server.address = param("host");
    server.serverInfoAppVersion = element(info, "appversion");
    server.serverInfoGfeVersion = element(info, "GfeVersion");
    server.serverCodecModeSupport = atoi(element(info, "ServerCodecModeSupport"));
    server.rtspSessionUrl = element(launched, "sessionUrl0");

    DECODER_RENDERER_CALLBACKS video;
    LiInitializeVideoCallbacks(&video);
    video.submitDecodeUnit = on_video;
    video.capabilities = CAPABILITY_DIRECT_SUBMIT | CAPABILITY_SLICES_PER_FRAME(1);
    AUDIO_RENDERER_CALLBACKS audio;
    LiInitializeAudioCallbacks(&audio);
    audio.decodeAndPlaySample = on_audio;
    audio.capabilities = CAPABILITY_DIRECT_SUBMIT;
    CONNECTION_LISTENER_CALLBACKS listener;
    LiInitializeConnectionCallbacks(&listener);
    listener.stageFailed = on_stage_failed;
    listener.connectionTerminated = on_terminated;
    if (LiStartConnection(&server, &config, &listener, &video, &audio, NULL, 0, NULL, 0) != 0) finish(1, "Stream failed to start");
}

static short number(const uint8_t* body, int index) {
    return (short) (body[index * 2 + 1] | body[index * 2 + 2] << 8);
}

static void send_text(unsigned code) {
    char text[4];
    unsigned length = code < 0x80 ? 1 : code < 0x800 ? 2 : code < 0x10000 ? 3 : 4;
    for (unsigned i = length - 1; i > 0; i--, code >>= 6) text[i] = (char) (0x80 | (code & 0x3f));
    text[0] = (char) ((length > 1 ? 0xf00 >> length & 0xf0 : 0) | code);
    LiSendUtf8TextEvent(text, length);
}

static void* exit_late(void* arg) {
    sleep(5);
    _exit(0);
    return arg;
}

int main(void) {
    nx_platform_init(NULL);
    channel = nx_helper_channel();
    request = (const char*) nexterm_read_frame(channel, MAX_MESSAGE, &request_size);
    if (!request) return 1;
    start_stream();

    uint32_t size;
    for (uint8_t* m; (m = nexterm_read_frame(channel, MAX_MESSAGE, &size)); free(m)) {
        switch (m[0]) {
            case MSG_KEY: LiSendKeyboardEvent((short) (0x8000 | number(m, 0)), number(m, 1) ? KEY_ACTION_DOWN : KEY_ACTION_UP, 0); break;
            case MSG_MOVE: LiSendMouseMoveEvent(number(m, 0), number(m, 1)); break;
            case MSG_POSITION: LiSendMousePositionEvent(number(m, 0), number(m, 1), number(m, 2), number(m, 3)); break;
            case MSG_BUTTON: LiSendMouseButtonEvent(number(m, 1) ? BUTTON_ACTION_PRESS : BUTTON_ACTION_RELEASE, number(m, 0)); break;
            case MSG_SCROLL:
                LiSendHighResScrollEvent(number(m, 0));
                LiSendHighResHScrollEvent(number(m, 1));
                break;
            case MSG_KEYFRAME: LiRequestIdrFrame(); break;
            case MSG_TEXT: send_text((unsigned short) number(m, 0) | (unsigned) number(m, 1) << 16); break;
        }
    }

    pthread_t thread;
    pthread_create(&thread, NULL, exit_late, NULL);
    LiStopConnection();
    return 0;
}
