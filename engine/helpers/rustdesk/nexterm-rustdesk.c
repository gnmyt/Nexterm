#include "nexterm_io.h"
#include "platform.h"
#include "source.h"
#include "wire.h"

#include <sodium.h>
#include <zstd.h>

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

enum { MSG_INPUT, MSG_CLIPBOARD };
enum { MSG_READY, MSG_VIDEO, MSG_AUDIO, MSG_CURSOR, MSG_TEXT, MSG_ENDED };

enum { PUNCH_HOLE_REQUEST = 8, PUNCH_HOLE_RESPONSE = 11, REQUEST_RELAY = 18, RELAY_RESPONSE = 19 };
enum {
    SIGNED_ID = 3, PUBLIC_KEY, TEST_DELAY, VIDEO_FRAME, LOGIN_REQUEST, LOGIN_RESPONSE, HASH, MOUSE_INPUT, AUDIO_FRAME, CURSOR_DATA,
    CURSOR_ID = 14, KEY_INPUT, CLIPBOARD, MISC = 19,
};
enum { KEY_ALT = 1, KEY_CONTROL = 4, KEY_META = 23, KEY_SHIFT = 29 };
enum { MOUSE_MOVE, MOUSE_DOWN, MOUSE_UP, MOUSE_WHEEL };

#define VERSION "1.5.3"
#define RELAY_PORT 21117
#define TIMEOUT 30000
#define ANSWER_TIMEOUT 5000
#define DIRECT_TIMEOUT 1000
#define ATTEMPTS 3
#define MAX_MESSAGE (64u << 20)
#define MODIFIERS (1u << KEY_ALT | 1u << KEY_CONTROL | 1u << KEY_META | 1u << KEY_SHIFT)

static const uint8_t CONTROL_KEYS[256] = {
    [0x08] = 2, [0x09] = 31, [0x0d] = 27, [0x13] = 46, [0x14] = 62, [0x1b] = 8,
    [0x50] = 21, [0x51] = 22, [0x52] = 32, [0x53] = 28, [0x54] = 6, [0x55] = 26, [0x56] = 25, [0x57] = 7,
    [0x61] = 57, [0x63] = 58, [0x67] = 65, [0x7f] = 63, [0x8d] = 72, [0xaa] = 66, [0xab] = 67, [0xad] = 68, [0xae] = 69, [0xaf] = 70,
    [0xb0] = 33, [0xb1] = 34, [0xb2] = 35, [0xb3] = 36, [0xb4] = 37, [0xb5] = 38, [0xb6] = 39, [0xb7] = 40, [0xb8] = 41, [0xb9] = 42,
    [0xbe] = 9, [0xbf] = 13, [0xc0] = 14, [0xc1] = 15, [0xc2] = 16, [0xc3] = 17, [0xc4] = 18, [0xc5] = 19, [0xc6] = 20,
    [0xc7] = 10, [0xc8] = 11, [0xc9] = 12, [0xe1] = KEY_SHIFT, [0xe2] = KEY_SHIFT, [0xe3] = KEY_CONTROL, [0xe4] = KEY_CONTROL,
    [0xe5] = 3, [0xe7] = KEY_META, [0xe8] = KEY_META, [0xe9] = KEY_ALT, [0xea] = KEY_ALT, [0xeb] = KEY_META, [0xec] = KEY_META, [0xff] = 5,
};

typedef struct { uint8_t* data; size_t size; } bytes;
typedef struct { int id; uint64_t number; bytes body; } field;

static int channel, host;
static const char *server, *port, *peer, *server_key, *password;
static bool encrypted;
static uint8_t send_key[32], receive_key[32];
static uint64_t sent, received;
static int origin_x, origin_y;
static uint32_t held;

static void put(bytes* m, const void* data, const size_t size) {
    m->data = realloc(m->data, m->size + size + 1);
    memcpy(m->data + m->size, data, size);
    m->size += size;
}

static void put_varint(bytes* m, uint64_t value) {
    for (; value > 0x7f; value >>= 7) put(m, &(uint8_t) { (uint8_t) (value | 0x80) }, 1);
    put(m, &(uint8_t) { (uint8_t) value }, 1);
}

static void put_number(bytes* m, const int id, const uint64_t value) {
    put_varint(m, (uint64_t) id << 3);
    put_varint(m, value);
}

static void put_signed(bytes* m, const int id, const int value) {
    put_number(m, id, (uint32_t) value << 1 ^ (uint32_t) (value >> 31));
}

static void put_bytes(bytes* m, const int id, const void* data, const size_t size) {
    put_varint(m, (uint64_t) id << 3 | 2);
    put_varint(m, size);
    put(m, data, size);
}

static void put_text(bytes* m, const int id, const char* text) {
    put_bytes(m, id, text, strlen(text));
}

static bool next_varint(bytes* m, uint64_t* value) {
    *value = 0;
    for (int shift = 0; m->size && shift < 64; shift += 7) {
        const uint8_t byte = *m->data++;
        m->size--;
        *value |= (uint64_t) (byte & 0x7f) << shift;
        if (byte < 0x80) return true;
    }
    return false;
}

static bool next_field(bytes* m, field* f) {
    uint64_t tag, size;
    if (!next_varint(m, &tag)) return false;
    *f = (field) { .id = (int) (tag >> 3) };
    if ((tag & 7) == 0) return next_varint(m, &f->number);
    if ((tag & 7) == 2) {
        if (!next_varint(m, &size)) return false;
    } else size = (tag & 7) == 1 ? 8 : 4;
    if (size > m->size) return false;
    f->body = (bytes) { m->data, size };
    m->data += size;
    m->size -= size;
    return true;
}

static field get(bytes m, const int id) {
    field f;
    while (next_field(&m, &f)) if (f.id == id) return f;
    return (field) { 0 };
}

static int get_signed(const bytes m, const int id) {
    const uint32_t value = (uint32_t) get(m, id).number;
    return (int) (value >> 1 ^ (0 - (value & 1)));
}

static char* get_text(const bytes m, const int id) {
    const bytes body = get(m, id).body;
    char* text = calloc(1, body.size + 1);
    if (body.size) memcpy(text, body.data, body.size);
    return text;
}

static void to_engine(const uint8_t type, const void* data, const size_t size) {
    bytes m = { 0 };
    put(&m, &type, 1);
    if (size) put(&m, data, size);
    nexterm_send_frame(channel, m.data, m.size, NULL);
    free(m.data);
}

static _Noreturn void finish(const char* format, ...) {
    char message[512];
    va_list args;
    va_start(args, format);
    vsnprintf(message, sizeof(message), format, args);
    va_end(args);
    to_engine(MSG_ENDED, message, strlen(message) + 1);
    _exit(0);
}

static void send_message(const int fd, const int id, const bytes body) {
    bytes m = { 0 }, frame = { 0 };
    put_bytes(&m, id, body.data, body.size);
    if (encrypted) {
        m.data = realloc(m.data, m.size + crypto_secretbox_MACBYTES);
        crypto_secretbox_easy(m.data, m.data, m.size, (uint8_t*) (uint64_t[3]) { ++sent }, send_key);
        m.size += crypto_secretbox_MACBYTES;
    }
    uint8_t head[4];
    nx_put32(head, (uint32_t) m.size << 2 | 3);
    put(&frame, head, sizeof(head));
    put(&frame, m.data, m.size);
    nexterm_write_exact(fd, frame.data, frame.size);
    free(frame.data);
    free(m.data);
    free(body.data);
}

static bytes receive(const int fd, const int timeout) {
    uint8_t head[4] = { 0 };
    if (nx_poll(&(struct pollfd) { .fd = fd, .events = POLLIN }, 1, timeout) <= 0 || nexterm_read_exact(fd, head, 1) != 0) return (bytes) { 0 };
    if ((head[0] & 3) && nexterm_read_exact(fd, head + 1, head[0] & 3) != 0) return (bytes) { 0 };
    bytes m = { .size = nx_get32(head) >> 2 };
    if (m.size > MAX_MESSAGE) return (bytes) { 0 };
    m.data = malloc(m.size + 1);
    if (m.size && nexterm_read_exact(fd, m.data, m.size) != 0) return (bytes) { 0 };
    if (encrypted && m.size > 1) {
        if (crypto_secretbox_open_easy(m.data, m.data, m.size, (uint8_t*) (uint64_t[3]) { ++received }, receive_key) != 0) return (bytes) { 0 };
        m.size -= crypto_secretbox_MACBYTES;
    }
    return m;
}

static int dial(const char* address, int to) {
    char name[256];
    snprintf(name, sizeof(name), "%s", address);
    char* colon = strrchr(name, ':');
    if (colon) {
        *colon = 0;
        to = atoi(colon + 1);
    }
    const int fd = nexterm_tcp_connect(name, (uint16_t) to);
    if (fd < 0) finish("%s unreachable", name);
    return fd;
}

static int dial_direct(const bytes address) {
    unsigned __int128 packed = 0;
    if (address.size > sizeof(packed)) return -1;
    memcpy(&packed, address.data, address.size);
    const uint32_t time = (uint32_t) (packed >> 17);
    const struct sockaddr_in to = {
        .sin_family = AF_INET,
        .sin_port = htons((uint16_t) (packed - time)),
        .sin_addr.s_addr = (uint32_t) (packed >> 49) - time,
    };
    const int fd = (int) socket(AF_INET, SOCK_STREAM, 0);
    nx_sock_set_nonblocking(fd, true);
    int error = 0;
    if (connect(fd, (const struct sockaddr*) &to, sizeof(to)) != 0 &&
        (!nx_sock_connect_pending() || nx_poll(&(struct pollfd) { .fd = fd, .events = POLLOUT }, 1, DIRECT_TIMEOUT) <= 0 ||
         getsockopt(fd, SOL_SOCKET, SO_ERROR, (void*) &error, &(socklen_t) { sizeof(error) }) != 0 || error)) {
        nx_sock_close(fd);
        return -1;
    }
    nx_sock_set_nonblocking(fd, false);
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, (const void*) &(int) { 1 }, sizeof(int));
    return fd;
}

static field ask_server(const int id, const bytes request) {
    const int fd = dial(server, atoi(port));
    send_message(fd, id, request);
    for (bytes answer; (answer = receive(fd, ANSWER_TIMEOUT)).data;) {
        field f;
        if (!next_field(&answer, &f) || (f.id != PUNCH_HOLE_RESPONSE && f.id != RELAY_RESPONSE)) continue;
        nx_sock_close(fd);
        return f;
    }
    nx_sock_close(fd);
    return (field) { 0 };
}

static bytes reach_host(bytes* signed_key) {
    for (int attempt = 0; attempt < ATTEMPTS; attempt++) {
        bytes punch = { 0 }, join = { 0 };
        put_text(&punch, 1, peer);
        put_number(&punch, 2, 2);
        put_text(&punch, 3, server_key);
        put_text(&punch, 6, VERSION);
        const field answer = ask_server(PUNCH_HOLE_REQUEST, punch);
        if (!answer.id) continue;
        const bool relayed = answer.id == RELAY_RESPONSE;
        const char* relay = get_text(answer.body, relayed ? 3 : 4);
        char* uuid = get_text(answer.body, 2);
        *signed_key = get(answer.body, relayed ? 5 : 2).body;

        if (!relayed) {
            const uint64_t failure = get(answer.body, 3).number;
            if (!get(answer.body, 1).body.size)
                finish("%s", get(answer.body, 7).id ? get_text(answer.body, 7) : failure == 0 ? "Unknown RustDesk ID" : failure == 2 ? "PC is offline" : "Wrong key");
            uint8_t random[16];
            randombytes_buf(random, sizeof(random));
            uuid = sodium_bin2hex(malloc(33), 33, random, sizeof(random));
            if (get(answer.body, 6).number && (host = dial_direct(get(answer.body, 1).body)) >= 0) {
                const bytes hello = receive(host, ANSWER_TIMEOUT);
                if (hello.data) return hello;
                nx_sock_close(host);
            }
            bytes request = { 0 };
            put_text(&request, 1, peer);
            put_text(&request, 2, uuid);
            put_text(&request, 4, relay);
            put_number(&request, 5, 1);
            const char* refused = get_text(ask_server(REQUEST_RELAY, request).body, 6);
            if (*refused) finish("%s", refused);
        }

        usleep(100000);
        host = dial(*relay ? relay : server, RELAY_PORT);
        put_text(&join, 1, peer);
        put_text(&join, 2, uuid);
        put_text(&join, 6, server_key);
        send_message(host, REQUEST_RELAY, join);
        const bytes hello = receive(host, ANSWER_TIMEOUT);
        if (hello.data) return hello;
        nx_sock_close(host);
    }
    finish("PC did not answer");
}

static bytes open_identity(const bytes signed_identity, const uint8_t* key) {
    bytes identity = { .data = malloc(signed_identity.size + 1) };
    unsigned long long size = 0;
    if (crypto_sign_open(identity.data, &size, signed_identity.data, signed_identity.size, key) != 0) finish("Wrong key");
    identity.size = size;
    if (strcmp(get_text(identity, 1), peer) != 0 || get(identity, 2).body.size != 32) finish("PC could not be verified");
    return identity;
}

static void derive_key(uint8_t* out, const uint8_t* secret, const uint8_t direction, const uint32_t offered, const uint8_t* ours, const uint8_t* theirs) {
    uint8_t versions[8];
    nx_put32(versions, offered);
    nx_put32(versions + 4, 1);
    crypto_generichash_state state;
    crypto_generichash_init(&state, secret, 32, 32);
    crypto_generichash_update(&state, (const uint8_t*) "rdkx-spl", 8);
    crypto_generichash_update(&state, &direction, 1);
    crypto_generichash_update(&state, versions, sizeof(versions));
    crypto_generichash_update(&state, ours, 32);
    crypto_generichash_update(&state, theirs, 32);
    crypto_generichash_final(&state, out, 32);
}

static void encrypt_session(const bytes hello, const bytes signed_key) {
    uint8_t key[32], ours[32], private_key[32], secret[32], sealed[32 + crypto_box_MACBYTES];
    size_t size = 0;
    if (sodium_base642bin(key, sizeof(key), server_key, strlen(server_key), NULL, &size, NULL, sodium_base64_VARIANT_ORIGINAL) != 0 || size != 32)
        finish("Wrong key");
    const bytes known = open_identity(signed_key, key);
    const bytes identity = open_identity(get(get(hello, SIGNED_ID).body, 1).body, get(known, 2).body.data);
    const uint8_t* theirs = get(identity, 2).body.data;
    const uint32_t offered = (uint32_t) get(identity, 4).number;

    crypto_box_keypair(ours, private_key);
    randombytes_buf(secret, sizeof(secret));
    if (crypto_box_easy(sealed, secret, sizeof(secret), (const uint8_t[24]) { 0 }, theirs, private_key) != 0) finish("PC could not be verified");
    bytes answer = { 0 };
    put_bytes(&answer, 1, ours, sizeof(ours));
    put_bytes(&answer, 2, sealed, sizeof(sealed));
    put_number(&answer, 3, offered > 0);
    send_message(host, PUBLIC_KEY, answer);

    memcpy(send_key, secret, 32);
    memcpy(receive_key, secret, 32);
    if (offered) {
        derive_key(send_key, secret, 1, offered, ours, theirs);
        derive_key(receive_key, secret, 2, offered, ours, theirs);
    }
    encrypted = true;
}

static void log_in(const bytes hash) {
    const char* parts[] = { get_text(hash, 1), get_text(hash, 2) };
    uint8_t digest[32];
    crypto_hash_sha256_state state;
    crypto_hash_sha256_init(&state);
    crypto_hash_sha256_update(&state, (const uint8_t*) password, strlen(password));
    crypto_hash_sha256_update(&state, (const uint8_t*) parts[0], strlen(parts[0]));
    crypto_hash_sha256_final(&state, digest);
    crypto_hash_sha256_init(&state);
    crypto_hash_sha256_update(&state, digest, sizeof(digest));
    crypto_hash_sha256_update(&state, (const uint8_t*) parts[1], strlen(parts[1]));
    crypto_hash_sha256_final(&state, digest);

    bytes login = { 0 }, option = { 0 }, codecs = { 0 }, full_color = { 0 };
    put_number(&codecs, 1, 1);
    put_number(&codecs, 4, 1);
    put_number(&full_color, 2, 1);
    put_bytes(&codecs, 7, full_color.data, full_color.size);
    put_number(&codecs, 8, 1);
    put_number(&option, 1, 4);
    put_bytes(&option, 10, codecs.data, codecs.size);
    put_text(&login, 1, peer);
    put_bytes(&login, 2, digest, sizeof(digest));
    put_text(&login, 4, "nexterm");
    put_text(&login, 5, "Nexterm");
    put_bytes(&login, 6, option.data, option.size);
    put_text(&login, 11, VERSION);
    send_message(host, LOGIN_REQUEST, login);
}

static void logged_in(const bytes response) {
    if (get(response, 1).id) finish("%s", get_text(response, 1));
    const bytes info = get(response, 2).body;
    uint64_t current = get(info, 5).number;
    field f;
    for (bytes rest = info; next_field(&rest, &f);) {
        if (f.id != 4 || current--) continue;
        origin_x = get_signed(f.body, 1);
        origin_y = get_signed(f.body, 2);
    }
    const field sessions = get(info, 13);
    if (sessions.id) {
        bytes selected = { 0 };
        put_number(&selected, 35, get(sessions.body, 2).number);
        send_message(host, MISC, selected);
    }
    to_engine(MSG_READY, NULL, 0);
}

static bytes unpack(const bytes packed) {
    const unsigned long long size = ZSTD_getFrameContentSize(packed.data, packed.size);
    if (size > MAX_MESSAGE) return (bytes) { 0 };
    const bytes out = { malloc(size + 1), size };
    return ZSTD_decompress(out.data, size, packed.data, packed.size) == size ? out : (bytes) { 0 };
}

static void show_cursor(const uint64_t id, const bytes shape) {
    static struct { uint64_t id; bytes shape; } cursors[256];
    static unsigned count;
    if (shape.data) {
        cursors[count % 256].id = id;
        free(cursors[count % 256].shape.data);
        cursors[count++ % 256].shape = shape;
    }
    for (unsigned i = 0; i < 256; i++)
        if (cursors[i].id == id && cursors[i].shape.data) return to_engine(MSG_CURSOR, cursors[i].shape.data, cursors[i].shape.size);
}

static void on_message(const bytes m) {
    field f, frame;
    if (!next_field(&(bytes) { m.data, m.size }, &f)) return;
    switch (f.id) {
        case HASH: log_in(f.body); break;
        case LOGIN_RESPONSE: logged_in(f.body); break;
        case TEST_DELAY: {
            bytes echo = { 0 };
            put(&echo, f.body.data, f.body.size);
            if (!get(f.body, 2).number) send_message(host, TEST_DELAY, echo);
            break;
        }
        case VIDEO_FRAME:
            for (bytes frames = get(f.body, 6).body; next_field(&frames, &frame);) {
                const bytes data = get(frame.body, 1).body;
                to_engine(MSG_VIDEO, data.data, data.size);
            }
            break;
        case AUDIO_FRAME: {
            const bytes data = get(f.body, 1).body;
            to_engine(MSG_AUDIO, data.data, data.size);
            break;
        }
        case CURSOR_DATA: {
            const int head[4] = { (int) get(f.body, 4).number, (int) get(f.body, 5).number, get_signed(f.body, 2), get_signed(f.body, 3) };
            const bytes rgba = unpack(get(f.body, 6).body);
            bytes shape = { 0 };
            put(&shape, head, sizeof(head));
            put(&shape, rgba.data, rgba.size);
            free(rgba.data);
            show_cursor(get(f.body, 1).number, shape);
            break;
        }
        case CURSOR_ID: show_cursor(f.number, (bytes) { 0 }); break;
        case CLIPBOARD: {
            if (get(f.body, 5).number) break;
            const bytes content = get(f.body, 2).body, text = get(f.body, 1).number ? unpack(content) : content;
            to_engine(MSG_TEXT, text.data, text.size);
            if (text.data != content.data) free(text.data);
            break;
        }
        case MISC:
            if (get(f.body, 9).id) finish("%s", get_text(f.body, 9));
            break;
    }
}

static void put_modifiers(bytes* m, const int id) {
    for (int key = 0; key < 32; key++) if (held >> key & 1) put_number(m, id, (uint64_t) key);
}

static void send_mouse(const int mask, const int x, const int y) {
    bytes m = { 0 };
    put_number(&m, 1, (uint64_t) mask);
    put_signed(&m, 2, x);
    put_signed(&m, 3, y);
    put_modifiers(&m, 4);
    send_message(host, MOUSE_INPUT, m);
}

static void send_key_event(const uint32_t keysym, const bool pressed) {
    const uint8_t control = keysym >> 8 == 0xff ? CONTROL_KEYS[keysym & 0xff] : 0;
    const uint32_t character = keysym >> 24 == 1 ? keysym & 0xffffff : keysym < 0x100 ? keysym : 0;
    if (!control && !character) return;
    bytes m = { 0 };
    put_number(&m, 1, pressed);
    put_number(&m, control ? 3 : 4, control ? control : character);
    put_modifiers(&m, 8);
    send_message(host, KEY_INPUT, m);
    if (control >= 32 || !(MODIFIERS >> control & 1)) return;
    held = pressed ? held | 1u << control : held & ~(1u << control);
}

static void on_input(const nx_input_event* event) {
    static int wheel_x, wheel_y;
    if (event->type == NX_INPUT_KEY) return send_key_event(event->keysym, event->pressed);
    send_mouse(MOUSE_MOVE, origin_x + event->x, origin_y + event->y);
    if (event->type == NX_INPUT_BUTTON)
        return send_mouse((event->pressed ? MOUSE_DOWN : MOUSE_UP) | (event->button == 0 ? 1 : event->button == 1 ? 4 : 2) << 3, 0, 0);
    wheel_x += event->wheel_x;
    wheel_y += event->wheel_y;
    if (wheel_x / 120 || wheel_y / 120) send_mouse(MOUSE_WHEEL, wheel_x / 120, -(wheel_y / 120));
    wheel_x %= 120;
    wheel_y %= 120;
}

int main(void) {
    nx_platform_init(NULL);
    channel = nx_helper_channel();
    uint32_t size;
    const char* request = (const char*) nexterm_read_frame(channel, MAX_MESSAGE, &size);
    if (!request || sodium_init() < 0) return 1;
    const char** params[] = { &server, &port, &peer, &server_key, &password };
    for (int i = 0; i < 5; i++, request += strlen(request) + 1) *params[i] = request;

    bytes signed_key;
    const bytes hello = reach_host(&signed_key);
    encrypt_session(hello, signed_key);

    for (;;) {
        struct pollfd ready[] = { { .fd = channel, .events = POLLIN }, { .fd = host, .events = POLLIN } };
        if (nx_poll(ready, 2, TIMEOUT) <= 0) finish("Connection lost");
        if (ready[0].revents) {
            uint8_t* m = nexterm_read_frame(channel, MAX_MESSAGE, &size);
            if (!m) return 0;
            if (m[0] == MSG_INPUT) {
                nx_input_event event;
                memcpy(&event, m + 1, sizeof(event));
                on_input(&event);
            } else {
                bytes clipboard = { 0 };
                put_bytes(&clipboard, 2, m + 1, size - 1);
                send_message(host, CLIPBOARD, clipboard);
            }
            free(m);
        }
        if (ready[1].revents) {
            const bytes m = receive(host, TIMEOUT);
            if (!m.data) finish("Connection lost");
            on_message(m);
            free(m.data);
        }
    }
}
