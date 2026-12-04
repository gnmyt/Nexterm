#include "platform.h"
#include "nexterm_io.h"
#include "log.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <openssl/err.h>

int nexterm_read_exact(const int fd, uint8_t* buf, const size_t len) {
    size_t total = 0;
    while (total < len) {
        const ssize_t n = nx_sock_read(fd, buf + total, len - total);
        if (n <= 0) return -1;
        total += (size_t)n;
    }
    return 0;
}

int nexterm_write_exact(const int fd, const uint8_t* buf, const size_t len) {
    size_t total = 0;
    while (total < len) {
        const ssize_t n = nx_sock_write(fd, buf + total, len - total);
        if (n <= 0) return -1;
        total += (size_t)n;
    }
    return 0;
}

int nexterm_tcp_connect(const char* host, const uint16_t port) {
    const struct addrinfo hints = { .ai_family = AF_UNSPEC, .ai_socktype = SOCK_STREAM };

    char port_str[8];
    snprintf(port_str, sizeof(port_str), "%u", port);

    struct addrinfo* result;
    const int ret = getaddrinfo(host, port_str, &hints, &result);
    if (ret != 0) {
        LOG_ERROR("getaddrinfo(%s:%s): %s", host, port_str, gai_strerror(ret));
        return -1;
    }

    int fd = -1;
    for (const struct addrinfo* rp = result; rp; rp = rp->ai_next) {
        fd = (int)socket(rp->ai_family, rp->ai_socktype, rp->ai_protocol);
        if (fd < 0) continue;
        if (connect(fd, rp->ai_addr, (socklen_t)rp->ai_addrlen) == 0) break;
        nx_sock_close(fd);
        fd = -1;
    }
    freeaddrinfo(result);

    if (fd < 0) {
        LOG_ERROR("Failed to connect to %s:%u", host, port);
        return -1;
    }

    const int enable = 1;
    (void)setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, (const void*)&enable, sizeof(enable));
    (void)setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, (const void*)&enable, sizeof(enable));

    return fd;
}

SSL_CTX* nexterm_tls_client_ctx_create(const char* ca_cert_path, const bool skip_verify) {
    const SSL_METHOD* method = TLS_client_method();
    SSL_CTX* ctx = SSL_CTX_new(method);
    if (!ctx) {
        LOG_ERROR("Failed to create SSL_CTX");
        return NULL;
    }

    SSL_CTX_set_min_proto_version(ctx, TLS1_2_VERSION);

    if (skip_verify) {
        LOG_WARN("Control plane TLS certificate verification is DISABLED "
                 "(tls_skip_verify) - the connection is vulnerable to MITM and "
                 "credential theft. Set ca_cert_path instead.");
        SSL_CTX_set_verify(ctx, SSL_VERIFY_NONE, NULL);
        return ctx;
    }

    SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER, NULL);

    if (ca_cert_path && ca_cert_path[0] != '\0') {
        if (SSL_CTX_load_verify_locations(ctx, ca_cert_path, NULL) != 1) {
            LOG_ERROR("Failed to load control plane CA cert from '%s'", ca_cert_path);
            SSL_CTX_free(ctx);
            return NULL;
        }
        LOG_DEBUG("Control plane TLS: verifying server certificate against %s", ca_cert_path);
    } else {
        if (nx_tls_load_system_roots(ctx) != 0)
            LOG_WARN("Failed to load default CA store");
        LOG_WARN("Control plane TLS: no ca_cert_path set - verifying against the "
                 "system CA store. For a self-signed server cert, set ca_cert_path "
                 "to the server's cp-cert.pem or the handshake will fail.");
    }

    return ctx;
}

SSL* nexterm_tls_handshake(SSL_CTX* ctx, const int fd) {
    SSL* ssl = SSL_new(ctx);
    if (!ssl) {
        LOG_ERROR("Failed to create SSL object");
        return NULL;
    }

    if (SSL_set_fd(ssl, fd) != 1) {
        LOG_ERROR("SSL_set_fd failed");
        SSL_free(ssl);
        return NULL;
    }

    const int ret = SSL_connect(ssl);
    if (ret != 1) {
        const int err = SSL_get_error(ssl, ret);
        char errbuf[256];
        ERR_error_string_n(ERR_get_error(), errbuf, sizeof(errbuf));
        LOG_ERROR("TLS handshake failed (err=%d): %s", err, errbuf);
        SSL_free(ssl);
        return NULL;
    }

    LOG_DEBUG("TLS handshake complete (protocol: %s, cipher: %s)",
             SSL_get_version(ssl), SSL_get_cipher_name(ssl));
    return ssl;
}

void nexterm_tls_cleanup(SSL* ssl) {
    if (!ssl) return;
    SSL_shutdown(ssl);
    SSL_free(ssl);
}

int nexterm_read_exact_s(const int fd, SSL* ssl, uint8_t* buf, const size_t len) {
    if (!ssl) return nexterm_read_exact(fd, buf, len);

    size_t total = 0;
    while (total < len) {
        const int n = SSL_read(ssl, buf + total, (int)(len - total));
        if (n <= 0) return -1;
        total += (size_t)n;
    }
    return 0;
}

int nexterm_write_exact_s(const int fd, SSL* ssl, const uint8_t* buf, const size_t len) {
    if (!ssl) return nexterm_write_exact(fd, buf, len);

    size_t total = 0;
    while (total < len) {
        const int n = SSL_write(ssl, buf + total, (int)(len - total));
        if (n <= 0) return -1;
        total += (size_t)n;
    }
    return 0;
}

int nexterm_send_frame_s(const int fd, SSL* ssl, const uint8_t* data, const size_t len,
                         pthread_mutex_t* mutex) {
    uint32_t header = htonl((uint32_t)len);

    if (mutex) pthread_mutex_lock(mutex);
    int ret = nexterm_write_exact_s(fd, ssl, (uint8_t*)&header, FRAME_HEADER_SIZE);
    if (ret == 0)
        ret = nexterm_write_exact_s(fd, ssl, data, len);
    if (mutex) pthread_mutex_unlock(mutex);

    return ret;
}

uint8_t* nexterm_read_frame_s(const int fd, SSL* ssl, const uint32_t max_size, uint32_t* out_len) {
    uint8_t header[FRAME_HEADER_SIZE];
    if (nexterm_read_exact_s(fd, ssl, header, FRAME_HEADER_SIZE) != 0)
        return NULL;

    uint32_t net_len;
    memcpy(&net_len, header, sizeof(net_len));
    const uint32_t payload_len = ntohl(net_len);

    if (payload_len == 0 || payload_len > max_size) {
        LOG_ERROR("Invalid frame length: %u", payload_len);
        return NULL;
    }

    uint8_t* buf = malloc(payload_len);
    if (!buf) {
        LOG_ERROR("Failed to allocate %u bytes for frame", payload_len);
        return NULL;
    }

    if (nexterm_read_exact_s(fd, ssl, buf, payload_len) != 0) {
        free(buf);
        return NULL;
    }

    *out_len = payload_len;
    return buf;
}

typedef struct {
    SSL* ssl;
    int plain_fd;
    int tls_fd;
} tls_proxy_args_t;

#define TLS_PROXY_BUF_SIZE (256 * 1024)

static void* tls_proxy_thread(void* arg) {
    tls_proxy_args_t* a = arg;
    char* buf = malloc(TLS_PROXY_BUF_SIZE);
    if (!buf) {
        nx_sock_close(a->plain_fd);
        SSL_shutdown(a->ssl);
        SSL_free(a->ssl);
        nx_sock_close(a->tls_fd);
        free(a);
        return NULL;
    }

    nx_sock_set_nonblocking(a->tls_fd, true);

    struct pollfd fds[2] = {
        { .fd = a->plain_fd, .events = POLLIN },
        { .fd = a->tls_fd,   .events = POLLIN },
    };

    for (;;) {
        const int has_pending = SSL_pending(a->ssl) > 0;
        const int timeout = has_pending ? 0 : 200;

        const int ret = nx_poll(fds, 2, timeout);
        if (ret < 0 && errno != EINTR) break;

        if (fds[0].revents & POLLIN) {
            const ssize_t n = nx_sock_read(a->plain_fd, buf, TLS_PROXY_BUF_SIZE);
            if (n <= 0) break;
            size_t total = 0;
            while (total < (size_t)n) {
                const int w = SSL_write(a->ssl, buf + total, (int)((size_t)n - total));
                if (w > 0) {
                    total += (size_t)w;
                } else {
                    const int err = SSL_get_error(a->ssl, w);
                    if (err == SSL_ERROR_WANT_WRITE || err == SSL_ERROR_WANT_READ) {
                        struct pollfd wpfd = { .fd = a->tls_fd, .events = POLLOUT };
                        nx_poll(&wpfd, 1, 200);
                        continue;
                    }
                    goto done;
                }
            }
        }

        if ((fds[1].revents & POLLIN) || has_pending) {
            const int n = SSL_read(a->ssl, buf, TLS_PROXY_BUF_SIZE);
            if (n <= 0) {
                const int err = SSL_get_error(a->ssl, n);
                if (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE)
                    continue;
                break;
            }
            if (nexterm_write_exact(a->plain_fd, (const uint8_t*)buf, (size_t)n) != 0)
                break;
        }

        if (fds[0].revents & (POLLERR | POLLHUP)) break;
        if (fds[1].revents & (POLLERR | POLLHUP)) break;
    }
done:

    free(buf);
    nx_sock_close(a->plain_fd);
    SSL_shutdown(a->ssl);
    SSL_free(a->ssl);
    nx_sock_close(a->tls_fd);
    free(a);
    return NULL;
}

int nexterm_tls_proxy_start(SSL* ssl, const int tls_fd) {
    int sv[2];
    if (nx_socketpair(sv) != 0) {
        LOG_ERROR("Failed to create socketpair for TLS proxy: %s", strerror(errno));
        return -1;
    }

    tls_proxy_args_t* args = malloc(sizeof(tls_proxy_args_t));
    if (!args) {
        nx_sock_close(sv[0]);
        nx_sock_close(sv[1]);
        return -1;
    }

    args->ssl = ssl;
    args->plain_fd = sv[0];
    args->tls_fd = tls_fd;

    pthread_t thread;
    if (pthread_create(&thread, NULL, tls_proxy_thread, args) != 0) {
        LOG_ERROR("Failed to start TLS proxy thread: %s", strerror(errno));
        free(args);
        nx_sock_close(sv[0]);
        nx_sock_close(sv[1]);
        return -1;
    }
    pthread_detach(thread);

    return sv[1];
}
