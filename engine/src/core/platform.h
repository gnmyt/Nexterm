#ifndef NEXTERM_PLATFORM_H
#define NEXTERM_PLATFORM_H

#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>
#include <time.h>

#ifdef _WIN32

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif
#define NX_SHUT_RDWR SD_BOTH
#define NX_PATH_SEP "\\"

#define timegm _mkgmtime
char* nx_strcasestr(const char* haystack, const char* needle);
#define strcasestr nx_strcasestr

#else

#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#define NX_SHUT_RDWR SHUT_RDWR
#define NX_PATH_SEP "/"

bool nx_sibling_binary(const char* name, char* out, size_t out_sz);
pid_t nx_spawn_child(const char* const* argv, char* const* envp, int stdin_fd, int stdout_fd);

#endif

int nx_platform_init(void (*on_stop)(void));

int nx_platform_run_service(int (*run)(void), bool as_service);

ssize_t nx_sock_read(int fd, void* buf, size_t len);
ssize_t nx_sock_write(int fd, const void* buf, size_t len);
int nx_sock_close(int fd);
int nx_sock_shutdown(int fd);
int nx_sock_set_nonblocking(int fd, bool on);
bool nx_sock_connect_pending(void);
int nx_socketpair(int sv[2]);
int nx_poll(struct pollfd* fds, unsigned int count, int timeout_ms);

intptr_t nx_helper_start(const char* name, int channel);
void nx_helper_wait(intptr_t helper);
int nx_helper_channel(void);

int nx_cond_init_monotonic(pthread_cond_t* cond);
int nx_cond_timedwait_monotonic(pthread_cond_t* cond, pthread_mutex_t* mutex, const struct timespec* deadline);

void* nx_dl_open(const char* path);
void* nx_dl_sym(void* handle, const char* name);
void nx_dl_close(void* handle);
const char* nx_dl_error(void);

int nx_tls_load_system_roots(void* ssl_ctx);
int nx_tls_verify_chain(void* x509_store_ctx);
void nx_curl_use_system_roots(void* curl);

long nx_cpu_count(void);

void* nx_aligned_alloc(size_t alignment, size_t size);
void nx_aligned_free(void* p);

const char* nx_temp_dir(void);
int nx_mkdir_private(const char* path);
int nx_mkdir(const char* path);
int nx_rename_replace(const char* from, const char* to);
bool nx_path_is_absolute(const char* path);
void nx_file_make_private(const char* path);

#endif
