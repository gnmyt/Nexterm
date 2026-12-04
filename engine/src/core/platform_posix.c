#define _GNU_SOURCE
#include "platform.h"

#include <curl/curl.h>
#include <dlfcn.h>
#include <openssl/ssl.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>

#if defined(__has_include)
#if __has_include(<execinfo.h>)
#define NEXTERM_HAVE_EXECINFO 1
#include <execinfo.h>
#endif
#elif defined(__GLIBC__)
#define NEXTERM_HAVE_EXECINFO 1
#include <execinfo.h>
#endif

static void (*g_on_stop)(void);

static void signal_handler(int sig) {
    (void)sig;
    if (g_on_stop) g_on_stop();
}

static void crash_write(const char* s) {
    size_t n = 0;
    while (s[n]) n++;
    ssize_t r = write(STDERR_FILENO, s, n);
    (void)r;
}

static void crash_write_hex(uintptr_t v) {
    static const char hex[] = "0123456789abcdef";
    char buf[2 + sizeof(uintptr_t) * 2];
    int i = sizeof(buf);
    if (v == 0) {
        buf[--i] = '0';
    } else {
        while (v && i > 2) {
            buf[--i] = hex[v & 0xf];
            v >>= 4;
        }
    }
    buf[--i] = 'x';
    buf[--i] = '0';
    ssize_t r = write(STDERR_FILENO, &buf[i], sizeof(buf) - (size_t)i);
    (void)r;
}

static void crash_signal_handler(int sig, siginfo_t* info, void* ucontext) {
    (void)ucontext;

    crash_write("\n[nexterm-crash] Fatal signal ");
    switch (sig) {
        case SIGSEGV: crash_write("SIGSEGV"); break;
        case SIGABRT: crash_write("SIGABRT"); break;
        case SIGBUS:  crash_write("SIGBUS");  break;
        default:      crash_write("signal");  break;
    }
    if ((sig == SIGSEGV || sig == SIGBUS) && info) {
        crash_write(" fault_addr=");
        crash_write_hex((uintptr_t)info->si_addr);
    }
    crash_write("\n");

#ifdef NEXTERM_HAVE_EXECINFO
    void* frames[64];
    int frame_count = backtrace(frames, 64);
    crash_write("[nexterm-crash] Backtrace:\n");
    backtrace_symbols_fd(frames, frame_count, STDERR_FILENO);
#else
    crash_write("[nexterm-crash] No in-process backtrace (no execinfo); "
                "inspect the core dump under data/logs/crashes.\n");
#endif

    signal(sig, SIG_DFL);
    raise(sig);
}

int nx_platform_init(void (*on_stop)(void)) {
    g_on_stop = on_stop;

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = signal_handler;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

#ifdef NEXTERM_HAVE_EXECINFO
    void* warmup_frame;
    backtrace(&warmup_frame, 1);
#endif

    struct sigaction crash_sa;
    memset(&crash_sa, 0, sizeof(crash_sa));
    crash_sa.sa_sigaction = crash_signal_handler;
    sigemptyset(&crash_sa.sa_mask);
    crash_sa.sa_flags = SA_RESETHAND | SA_SIGINFO;
    sigaction(SIGSEGV, &crash_sa, NULL);
    sigaction(SIGABRT, &crash_sa, NULL);
    sigaction(SIGBUS, &crash_sa, NULL);

    signal(SIGPIPE, SIG_IGN);
    return 0;
}

int nx_platform_run_service(int (*run)(void), const bool as_service) {
    if (as_service) {
        fprintf(stderr, "--service is for Windows; run the engine under systemd or another supervisor instead\n");
        return 1;
    }
    return run();
}

ssize_t nx_sock_read(const int fd, void* buf, const size_t len) {
    return read(fd, buf, len);
}

ssize_t nx_sock_write(const int fd, const void* buf, const size_t len) {
    return write(fd, buf, len);
}

int nx_sock_close(const int fd) {
    return close(fd);
}

int nx_sock_shutdown(const int fd) {
    return shutdown(fd, SHUT_RDWR);
}

int nx_sock_set_nonblocking(const int fd, const bool on) {
    const int flags = fcntl(fd, F_GETFL, 0);
    return flags < 0 ? -1 : fcntl(fd, F_SETFL, on ? flags | O_NONBLOCK : flags & ~O_NONBLOCK);
}

bool nx_sock_connect_pending(void) {
    return errno == EINPROGRESS;
}

int nx_socketpair(int sv[2]) {
    return socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv);
}

int nx_poll(struct pollfd* fds, const unsigned int count, const int timeout_ms) {
    return poll(fds, (nfds_t)count, timeout_ms);
}

int nx_cond_init_monotonic(pthread_cond_t* cond) {
    pthread_condattr_t attr;
    pthread_condattr_init(&attr);
    pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
    const int rc = pthread_cond_init(cond, &attr);
    pthread_condattr_destroy(&attr);
    return rc;
}

int nx_cond_timedwait_monotonic(pthread_cond_t* cond, pthread_mutex_t* mutex, const struct timespec* deadline) {
    return pthread_cond_timedwait(cond, mutex, deadline);
}

void* nx_dl_open(const char* path) {
    return dlopen(path, RTLD_NOW | RTLD_LOCAL);
}

void* nx_dl_sym(void* handle, const char* name) {
    return dlsym(handle, name);
}

void nx_dl_close(void* handle) {
    dlclose(handle);
}

const char* nx_dl_error(void) {
    const char* error = dlerror();
    return error ? error : "unknown error";
}

int nx_tls_load_system_roots(void* ssl_ctx) {
    return SSL_CTX_set_default_verify_paths(ssl_ctx) == 1 ? 0 : -1;
}

int nx_tls_verify_chain(void* x509_store_ctx) {
    return X509_verify_cert(x509_store_ctx);
}

void nx_curl_use_system_roots(void* curl) {
    (void)curl;
}

long nx_cpu_count(void) {
    return sysconf(_SC_NPROCESSORS_ONLN);
}

void* nx_aligned_alloc(const size_t alignment, const size_t size) {
    void* p = NULL;
    return posix_memalign(&p, alignment, size) == 0 ? p : NULL;
}

void nx_aligned_free(void* p) {
    free(p);
}

const char* nx_temp_dir(void) {
    return "/tmp";
}

int nx_mkdir_private(const char* path) {
    return mkdir(path, 0700);
}

int nx_mkdir(const char* path) {
    return mkdir(path, 0755);
}

int nx_rename_replace(const char* from, const char* to) {
    return rename(from, to);
}

bool nx_path_is_absolute(const char* path) {
    return path && path[0] == '/';
}

void nx_file_make_private(const char* path) {
    (void)chmod(path, S_IRUSR | S_IWUSR);
}

bool nx_sibling_binary(const char* name, char* out, const size_t out_sz) {
    char self[512];
    const ssize_t len = readlink("/proc/self/exe", self, sizeof(self) - 1);
    if (len <= 0) return false;
    self[len] = '\0';

    char* slash = strrchr(self, '/');
    if (!slash) return false;
    *slash = '\0';

    snprintf(out, out_sz, "%s/%s", self, name);
    return access(out, X_OK) == 0;
}

pid_t nx_spawn_child(const char* const* argv, char* const* envp,
                     const int stdin_fd, const int stdout_fd) {
    const pid_t pid = fork();
    if (pid < 0) return -1;

    if (pid == 0) {
        setsid();

        if (stdin_fd >= 0) dup2(stdin_fd, STDIN_FILENO);
        else {
            const int devnull = open("/dev/null", O_RDONLY);
            if (devnull >= 0) dup2(devnull, STDIN_FILENO);
        }

        if (stdout_fd >= 0) dup2(stdout_fd, STDOUT_FILENO);

        for (int fd = 3; fd < 256; fd++) close(fd);

        execvpe(argv[0], (char* const*)argv, envp);
        _exit(127);
    }

    return pid;
}

intptr_t nx_helper_start(const char* name, const int channel) {
    char sibling[512];
    const char* const argv[] = { nx_sibling_binary(name, sibling, sizeof(sibling)) ? sibling : name, NULL };
    return nx_spawn_child(argv, environ, channel, -1);
}

void nx_helper_wait(const intptr_t helper) {
    waitpid((pid_t)helper, NULL, 0);
}

int nx_helper_channel(void) {
    return STDIN_FILENO;
}
