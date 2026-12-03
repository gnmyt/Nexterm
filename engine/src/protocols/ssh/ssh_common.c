#include "platform.h"
#include "ssh_common.h"

#include <stdio.h>

#include "nexterm_io.h"
#include "log.h"

#include <string.h>
#include <pthread.h>
#include <errno.h>
#include <stdlib.h>

#include <openssl/evp.h>

#define SSH_HOSTKEY_METHODS \
    "ssh-ed25519,ecdsa-sha2-nistp256,ecdsa-sha2-nistp384,ecdsa-sha2-nistp521," \
    "rsa-sha2-512,rsa-sha2-256,ssh-rsa"

static void ssh_prefer_pinned_hostkey(LIBSSH2_SESSION* session, const nexterm_trust_t* trust,
                                      const char* host, const uint16_t port) {
    char pinned[64];
    if (!nexterm_trust_pinned_algorithm(trust, NEXTERM_TRUST_KIND_SSH, host, port,
                                        pinned, sizeof(pinned)))
        return;

    const char* first = strcmp(pinned, "ssh-rsa") == 0
        ? "rsa-sha2-512,rsa-sha2-256,ssh-rsa" : pinned;

    char methods[512];
    snprintf(methods, sizeof(methods), "%s,%s", first, SSH_HOSTKEY_METHODS);
    libssh2_session_method_pref(session, LIBSSH2_METHOD_HOSTKEY, methods);
}

static void ssh_hostkey_algorithm(const char* key, const size_t key_len, char* out, const size_t out_sz) {
    snprintf(out, out_sz, "unknown");
    if (key_len < 4) return;

    const unsigned char* raw = (const unsigned char*)key;
    const size_t name_len = ((size_t)raw[0] << 24) | ((size_t)raw[1] << 16)
                    | ((size_t)raw[2] << 8) | (size_t)raw[3];
    if (name_len == 0 || name_len > key_len - 4 || name_len >= out_sz) return;

    memcpy(out, key + 4, name_len);
    out[name_len] = '\0';
}

static int ssh_verify_hostkey(LIBSSH2_SESSION* session, const nexterm_trust_t* trust,
                              const char* host, const uint16_t port) {
    if (trust && trust->accept_any) return 0;

    size_t key_len = 0;
    int key_type = 0;
    const char* key = libssh2_session_hostkey(session, &key_len, &key_type);
    const char* digest = libssh2_hostkey_hash(session, LIBSSH2_HOSTKEY_HASH_SHA256);
    if (!key || !digest) {
        LOG_ERROR("SSH host key of %s:%u is not available", host, port);
        return -1;
    }

    char encoded[64];
    EVP_EncodeBlock((unsigned char*)encoded, (const unsigned char*)digest, 32);
    size_t encoded_len = strlen(encoded);
    while (encoded_len > 0 && encoded[encoded_len - 1] == '=')
        encoded[--encoded_len] = '\0';

    char fingerprint[128];
    snprintf(fingerprint, sizeof(fingerprint), "SHA256:%s", encoded);

    if (nexterm_trust_is_pinned(trust, NEXTERM_TRUST_KIND_SSH, host, port, fingerprint))
        return 0;

    char algorithm[64];
    ssh_hostkey_algorithm(key, key_len, algorithm, sizeof(algorithm));
    nexterm_trust_reject(NEXTERM_TRUST_KIND_SSH, host, port, algorithm, fingerprint,
                         (const unsigned char*)key, key_len);
    return -1;
}

static int ssh_handshake_trusted(LIBSSH2_SESSION* session, const int sock, const nexterm_trust_t* trust,
                                 const char* host, const uint16_t port) {
    libssh2_session_set_timeout(session, 30000);
    ssh_prefer_pinned_hostkey(session, trust, host, port);

    if (libssh2_session_handshake(session, sock) != 0) {
        char* errmsg = NULL;
        libssh2_session_last_error(session, &errmsg, NULL, 0);
        LOG_ERROR("SSH handshake with %s:%u failed: %s", host, port, errmsg ? errmsg : "unknown");
        return -1;
    }

    if (ssh_verify_hostkey(session, trust, host, port) != 0) {
        libssh2_session_disconnect(session, "Host key not trusted");
        return -1;
    }

    return 0;
}

int nexterm_ssh_setup(const char* host, const uint16_t port, const nexterm_trust_t* trust,
                      int* out_sock, LIBSSH2_SESSION** out_session) {
    const int sock = nexterm_tcp_connect(host, port);
    if (sock < 0) return -1;

    LIBSSH2_SESSION* session = libssh2_session_init();
    if (!session) {
        nx_sock_close(sock);
        return -1;
    }

    if (ssh_handshake_trusted(session, sock, trust, host, port) != 0) {
        libssh2_session_free(session);
        nx_sock_close(sock);
        return -1;
    }

    *out_sock = sock;
    *out_session = session;
    return 0;
}

typedef struct {
    LIBSSH2_SESSION* parent_session;
    LIBSSH2_CHANNEL* channel;
    int sockfd;
    int parent_sock;
    volatile int* stop;
} channel_proxy_ctx_t;

static void* channel_proxy_thread(void* arg) {
    channel_proxy_ctx_t* ctx = arg;
    LIBSSH2_SESSION* parent_session = ctx->parent_session;
    LIBSSH2_CHANNEL* channel = ctx->channel;
    const int sockfd = ctx->sockfd;
    const int parent_sock = ctx->parent_sock;
    const volatile int* stop = ctx->stop;
    free(ctx);

    char buf[16384];
    const int was_blocking = libssh2_session_get_blocking(parent_session);
    libssh2_session_set_blocking(parent_session, 0);

    while (!*stop) {
        for (;;) {
            const ssize_t n = libssh2_channel_read(channel, buf, sizeof(buf));
            if (n > 0) {
                ssize_t off = 0;
                while (off < n) {
                    const ssize_t w = nx_sock_write(sockfd, buf + off, (size_t)(n - off));
                    if (w <= 0) goto done;
                    off += w;
                }
                continue;
            }
            if (n == 0) {
                if (libssh2_channel_eof(channel)) goto done;
                break;
            }
            if (n == LIBSSH2_ERROR_EAGAIN) break;
            goto done;
        }

        struct pollfd fds[2] = {
            { .fd = sockfd,      .events = POLLIN, .revents = 0 },
            { .fd = parent_sock, .events = POLLIN, .revents = 0 },
        };
        const int ret = nx_poll(fds, 2, 200);
        if (ret < 0) {
            if (errno == EINTR) continue;
            goto done;
        }

        if (fds[0].revents & POLLIN) {
            const ssize_t nr = nx_sock_read(sockfd, buf, sizeof(buf));
            if (nr <= 0) goto done;
            ssize_t off = 0;
            while (off < nr) {
                const ssize_t w = libssh2_channel_write(channel, buf + off, (size_t)(nr - off));
                if (w == LIBSSH2_ERROR_EAGAIN) {
                    struct pollfd wp = { .fd = parent_sock, .events = POLLOUT, .revents = 0 };
                    nx_poll(&wp, 1, 1000);
                    continue;
                }
                if (w < 0) goto done;
                off += w;
            }
        }

        if (fds[0].revents & (POLLHUP | POLLERR)) goto done;
        if (fds[1].revents & (POLLHUP | POLLERR)) {
            for (;;) {
                const ssize_t n = libssh2_channel_read(channel, buf, sizeof(buf));
                if (n <= 0) break;
                ssize_t off = 0;
                while (off < n) {
                    const ssize_t w = nx_sock_write(sockfd, buf + off, (size_t)(n - off));
                    if (w <= 0) goto done;
                    off += w;
                }
            }
            goto done;
        }
    }

done:
    libssh2_session_set_blocking(parent_session, was_blocking);
    nx_sock_close(sockfd);
    return NULL;
}

static int ssh_setup_on_channel(jump_chain_t* chain,
                                LIBSSH2_SESSION* parent_session,
                                const int parent_sock,
                                LIBSSH2_CHANNEL* channel,
                                const nexterm_trust_t* trust,
                                const char* host, const uint16_t port,
                                LIBSSH2_SESSION** out_session,
                                int* out_proxy_sock) {
    int sv[2];
    if (nx_socketpair(sv) != 0) {
        LOG_ERROR("socketpair failed for jump host tunnel");
        return -1;
    }

    channel_proxy_ctx_t* ctx = malloc(sizeof(channel_proxy_ctx_t));
    if (!ctx) {
        nx_sock_close(sv[0]);
        nx_sock_close(sv[1]);
        return -1;
    }
    ctx->parent_session = parent_session;
    ctx->channel = channel;
    ctx->sockfd = sv[1];
    ctx->parent_sock = parent_sock;
    ctx->stop = &chain->stop_proxies;

    pthread_t tid;
    if (pthread_create(&tid, NULL, channel_proxy_thread, ctx) != 0) {
        LOG_ERROR("Failed to create channel proxy thread");
        free(ctx);
        nx_sock_close(sv[0]);
        nx_sock_close(sv[1]);
        return -1;
    }
    chain->proxies[chain->proxy_count++] = tid;

    LIBSSH2_SESSION* session = libssh2_session_init();
    if (!session) {
        nx_sock_close(sv[0]);
        return -1;
    }

    if (ssh_handshake_trusted(session, sv[0], trust, host, port) != 0) {
        libssh2_session_free(session);
        nx_sock_close(sv[0]);
        return -1;
    }

    *out_session = session;
    *out_proxy_sock = sv[0];
    return 0;
}

int nexterm_ssh_setup_with_jumphosts(const char* target_host, const uint16_t target_port,
                                     const jump_host_t* jump_hosts, const int jump_count,
                                     const nexterm_trust_t* trust,
                                     int* out_sock, LIBSSH2_SESSION** out_session,
                                     jump_chain_t* chain) {
    memset(chain, 0, sizeof(jump_chain_t));
    for (int i = 0; i < MAX_JUMP_HOSTS; i++)
        chain->sockets[i] = -1;

    if (jump_count <= 0 || jump_count > MAX_JUMP_HOSTS)
        return nexterm_ssh_setup(target_host, target_port, trust, out_sock, out_session);

    const jump_host_t* jh = &jump_hosts[0];
    LOG_DEBUG("Jump host chain: connecting to hop 1 (%s:%u)", jh->host, jh->port);

    if (nexterm_ssh_setup(jh->host, jh->port, trust,
                          &chain->sockets[0], &chain->sessions[0]) != 0) {
        LOG_ERROR("Failed to connect to jump host 1 (%s:%u)", jh->host, jh->port);
        return -1;
    }

    if (nexterm_ssh_auth(chain->sessions[0], jh->username,
                         jh->password, jh->private_key, jh->passphrase) != 0) {
        LOG_ERROR("Failed to authenticate to jump host 1 (%s:%u)", jh->host, jh->port);
        nexterm_jump_chain_teardown(chain);
        return -1;
    }
    chain->count = 1;

    for (int i = 1; i < jump_count; i++) {
        const jump_host_t* next_jh = &jump_hosts[i];
        LOG_DEBUG("Jump host chain: forwarding to hop %d (%s:%u)", i + 1, next_jh->host, next_jh->port);

        LIBSSH2_CHANNEL* fwd = libssh2_channel_direct_tcpip(
            chain->sessions[i - 1], next_jh->host, next_jh->port);
        if (!fwd) {
            char* errmsg = NULL;
            libssh2_session_last_error(chain->sessions[i - 1], &errmsg, NULL, 0);
            LOG_ERROR("Failed to forward to jump host %d (%s:%u): %s",
                      i + 1, next_jh->host, next_jh->port, errmsg ? errmsg : "unknown");
            nexterm_jump_chain_teardown(chain);
            return -1;
        }
        chain->channels[i - 1] = fwd;

        int proxy_sock = -1;
        if (ssh_setup_on_channel(chain, chain->sessions[i - 1], chain->sockets[i - 1], fwd,
                                 trust, next_jh->host, next_jh->port,
                                 &chain->sessions[i], &proxy_sock) != 0) {
            LOG_ERROR("Failed SSH handshake over tunnel to jump host %d", i + 1);
            nexterm_jump_chain_teardown(chain);
            return -1;
        }
        chain->sockets[i] = proxy_sock;

        if (nexterm_ssh_auth(chain->sessions[i], next_jh->username,
                             next_jh->password, next_jh->private_key, next_jh->passphrase) != 0) {
            LOG_ERROR("Failed to authenticate to jump host %d (%s:%u)", i + 1, next_jh->host, next_jh->port);
            nexterm_jump_chain_teardown(chain);
            return -1;
        }
        chain->count = i + 1;
    }

    LOG_DEBUG("Jump host chain: forwarding to target %s:%u", target_host, target_port);
    LIBSSH2_CHANNEL* target_fwd = libssh2_channel_direct_tcpip(
        chain->sessions[jump_count - 1], target_host, target_port);
    if (!target_fwd) {
        char* errmsg = NULL;
        libssh2_session_last_error(chain->sessions[jump_count - 1], &errmsg, NULL, 0);
        LOG_ERROR("Failed to forward to target %s:%u: %s",
                  target_host, target_port, errmsg ? errmsg : "unknown");
        nexterm_jump_chain_teardown(chain);
        return -1;
    }
    chain->channels[jump_count - 1] = target_fwd;

    int target_proxy_sock = -1;
    if (ssh_setup_on_channel(chain, chain->sessions[jump_count - 1], chain->sockets[jump_count - 1], target_fwd,
                             trust, target_host, target_port,
                             out_session, &target_proxy_sock) != 0) {
        LOG_ERROR("Failed SSH handshake to target over jump host chain");
        nexterm_jump_chain_teardown(chain);
        return -1;
    }

    *out_sock = target_proxy_sock;
    return 0;
}

int nexterm_ssh_auth(LIBSSH2_SESSION* session, const char* username,
                     const char* password, const char* private_key,
                     const char* passphrase) {
    if (private_key && private_key[0] != '\0') {
        const char* pp = (passphrase && passphrase[0] != '\0') ? passphrase : NULL;
        if (libssh2_userauth_publickey_frommemory(
                session, username, strlen(username),
                NULL, 0, private_key, strlen(private_key), pp) == 0)
            return 0;
    }

    if (password && password[0] != '\0'
            && libssh2_userauth_password(session, username, password) == 0)
        return 0;

    return -1;
}

void nexterm_ssh_teardown(LIBSSH2_SESSION* session, LIBSSH2_CHANNEL* channel,
                          const int sock, const char* reason) {
    if (channel) {
        libssh2_channel_send_eof(channel);
        libssh2_channel_close(channel);
        libssh2_channel_wait_closed(channel);
        libssh2_channel_free(channel);
    }
    if (session) {
        libssh2_session_disconnect(session, reason);
        libssh2_session_free(session);
    }
    if (sock >= 0) nx_sock_close(sock);
}

void nexterm_jump_chain_teardown(jump_chain_t* chain) {
    if (!chain) return;

    chain->stop_proxies = 1;

    for (int i = chain->count - 1; i >= 0; i--) {
        if (chain->sockets[i] >= 0) {
            nx_sock_close(chain->sockets[i]);
            chain->sockets[i] = -1;
        }
    }

    for (int i = 0; i < chain->proxy_count; i++)
        pthread_join(chain->proxies[i], NULL);
    chain->proxy_count = 0;

    for (int i = chain->count - 1; i >= 0; i--) {
        if (chain->channels[i]) {
            libssh2_channel_free(chain->channels[i]);
            chain->channels[i] = NULL;
        }
        if (chain->sessions[i]) {
            libssh2_session_disconnect(chain->sessions[i], "Jump chain teardown");
            libssh2_session_free(chain->sessions[i]);
            chain->sessions[i] = NULL;
        }
    }
    chain->count = 0;
}

void nexterm_ssh_full_cleanup(LIBSSH2_SESSION* session, LIBSSH2_CHANNEL* channel,
                              const int sock, jump_chain_t* chain, const char* reason) {
    nexterm_ssh_teardown(session, channel,
                         (chain && chain->count > 0) ? -1 : sock, reason);
    if (chain && chain->count > 0) {
        nexterm_jump_chain_teardown(chain);
        if (sock >= 0) nx_sock_close(sock);
    }
}

void nexterm_ssh_read_stream(LIBSSH2_CHANNEL* channel, char* buf,
                             const size_t buf_sz, const int use_stderr) {
    char tmp[4096];
    size_t len = 0;

    while (len < buf_sz - 1) {
        const ssize_t n = use_stderr
            ? libssh2_channel_read_stderr(channel, tmp, sizeof(tmp))
            : libssh2_channel_read(channel, tmp, sizeof(tmp));
        if (n <= 0) break;
        const size_t remaining = buf_sz - 1 - len;
        const size_t copy = ((size_t)n <= remaining) ? (size_t)n : remaining;
        memcpy(buf + len, tmp, copy);
        len += copy;
    }
    buf[len] = '\0';
}
