#include "platform.h"

#include <wincrypt.h>
#undef X509_NAME
#undef X509_EXTENSIONS
#undef PKCS7_ISSUER_AND_SERIAL
#undef PKCS7_SIGNER_INFO
#undef OCSP_REQUEST
#undef OCSP_RESPONSE

#include <curl/curl.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <openssl/x509_vfy.h>
#include <openssl/x509v3.h>

#include <direct.h>
#include <errno.h>
#include <io.h>
#include <mmsystem.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SERVICE_NAME "NextermEngine"
#define SERVICE_LOG "nexterm-engine.log"

static void (*g_on_stop)(void);

static void set_errno_from_wsa(void) {
    switch (WSAGetLastError()) {
        case WSAEINTR:        errno = EINTR; break;
        case WSAEWOULDBLOCK:  errno = EAGAIN; break;
        case WSAEINPROGRESS:  errno = EINPROGRESS; break;
        case WSAECONNRESET:   errno = ECONNRESET; break;
        case WSAECONNABORTED: errno = ECONNABORTED; break;
        case WSAECONNREFUSED: errno = ECONNREFUSED; break;
        case WSAENOTCONN:     errno = ENOTCONN; break;
        case WSAETIMEDOUT:    errno = ETIMEDOUT; break;
        case WSAENOTSOCK:     errno = EBADF; break;
        case WSAEINVAL:       errno = EINVAL; break;
        case WSAENOBUFS:      errno = ENOBUFS; break;
        default:              errno = EIO; break;
    }
}

static BOOL WINAPI console_handler(const DWORD type) {
    switch (type) {
        case CTRL_C_EVENT:
        case CTRL_BREAK_EVENT:
        case CTRL_CLOSE_EVENT:
        case CTRL_LOGOFF_EVENT:
        case CTRL_SHUTDOWN_EVENT:
            if (g_on_stop) g_on_stop();
            return TRUE;
        default:
            return FALSE;
    }
}

static void crash_write(const char* s) {
    DWORD written;
    WriteFile(GetStdHandle(STD_ERROR_HANDLE), s, (DWORD)strlen(s), &written, NULL);
}

static void crash_write_address(const void* address) {
    char line[MAX_PATH + 64];
    HMODULE module = NULL;
    char name[MAX_PATH] = "?";
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           (LPCSTR)address, &module) && module) {
        GetModuleFileNameA(module, name, sizeof(name));
        const char* base = strrchr(name, '\\');
        snprintf(line, sizeof(line), "  %s+0x%llx\n", base ? base + 1 : name,
                 (unsigned long long)((const char*)address - (const char*)module));
    } else {
        snprintf(line, sizeof(line), "  %p\n", address);
    }
    crash_write(line);
}

static LONG WINAPI crash_filter(EXCEPTION_POINTERS* info) {
    char line[160];
    const EXCEPTION_RECORD* record = info->ExceptionRecord;
    snprintf(line, sizeof(line), "\n[nexterm-crash] Fatal exception 0x%08lx at %p\n",
             (unsigned long)record->ExceptionCode, record->ExceptionAddress);
    crash_write(line);
    if (record->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && record->NumberParameters >= 2) {
        snprintf(line, sizeof(line), "[nexterm-crash] fault_addr=0x%llx (%s)\n",
                 (unsigned long long)record->ExceptionInformation[1],
                 record->ExceptionInformation[0] == 1 ? "write" : "read");
        crash_write(line);
    }
    crash_write("[nexterm-crash] Backtrace:\n");
    crash_write_address(record->ExceptionAddress);
    void* frames[62];
    const USHORT count = RtlCaptureStackBackTrace(0, 62, frames, NULL);
    for (USHORT i = 0; i < count; i++) crash_write_address(frames[i]);
    return EXCEPTION_CONTINUE_SEARCH;
}

static void use_packaged_openssl_modules(void) {
    if (getenv("OPENSSL_MODULES")) return;
    char path[MAX_PATH];
    const DWORD length = GetModuleFileNameA(NULL, path, sizeof(path));
    if (length == 0 || length >= sizeof(path)) return;
    char* slash = strrchr(path, '\\');
    if (!slash || (size_t)(slash - path) + sizeof("\\ossl-modules") > sizeof(path)) return;
    strcpy(slash, "\\ossl-modules");
    const DWORD attributes = GetFileAttributesA(path);
    if (attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY))
        _putenv_s("OPENSSL_MODULES", path);
}

int nx_platform_init(void (*on_stop)(void)) {
    g_on_stop = on_stop;
    use_packaged_openssl_modules();

    WSADATA wsa;
    const int rc = WSAStartup(MAKEWORD(2, 2), &wsa);
    if (rc != 0) {
        fprintf(stderr, "WSAStartup failed: %d\n", rc);
        return -1;
    }

    timeBeginPeriod(1);

    SetConsoleCtrlHandler(console_handler, TRUE);
    SetUnhandledExceptionFilter(crash_filter);
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);
    return 0;
}

static SERVICE_STATUS_HANDLE g_status_handle;
static SERVICE_STATUS g_status;
static int (*g_service_run)(void);
static int g_service_result;

static void report_status(const DWORD state, const DWORD exit_code, const DWORD wait_hint) {
    static DWORD checkpoint = 1;
    g_status.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
    g_status.dwCurrentState = state;
    g_status.dwWin32ExitCode = exit_code;
    g_status.dwWaitHint = wait_hint;
    g_status.dwControlsAccepted = state == SERVICE_RUNNING ? SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN : 0;
    g_status.dwCheckPoint = (state == SERVICE_RUNNING || state == SERVICE_STOPPED) ? 0 : checkpoint++;
    SetServiceStatus(g_status_handle, &g_status);
}

static DWORD WINAPI service_control(const DWORD control, const DWORD type, void* data, void* context) {
    (void)type; (void)data; (void)context;
    switch (control) {
        case SERVICE_CONTROL_STOP:
        case SERVICE_CONTROL_SHUTDOWN:
            report_status(SERVICE_STOP_PENDING, NO_ERROR, 10000);
            if (g_on_stop) g_on_stop();
            return NO_ERROR;
        case SERVICE_CONTROL_INTERROGATE:
            return NO_ERROR;
        default:
            return ERROR_CALL_NOT_IMPLEMENTED;
    }
}

static void enter_executable_directory(void) {
    char path[MAX_PATH];
    const DWORD length = GetModuleFileNameA(NULL, path, sizeof(path));
    if (length == 0 || length >= sizeof(path)) return;
    char* slash = strrchr(path, '\\');
    if (!slash) return;
    *slash = '\0';
    SetCurrentDirectoryA(path);
}

static void redirect_output(void) {
    if (!freopen(SERVICE_LOG, "a", stdout)) return;
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (_dup2(_fileno(stdout), _fileno(stderr)) == 0) {
        SetStdHandle(STD_ERROR_HANDLE, (HANDLE)_get_osfhandle(_fileno(stderr)));
        setvbuf(stderr, NULL, _IONBF, 0);
    }
}

static void WINAPI service_main(const DWORD argc, char** argv) {
    (void)argc; (void)argv;
    g_status_handle = RegisterServiceCtrlHandlerExA(SERVICE_NAME, service_control, NULL);
    if (!g_status_handle) return;
    report_status(SERVICE_START_PENDING, NO_ERROR, 5000);
    report_status(SERVICE_RUNNING, NO_ERROR, 0);
    g_service_result = g_service_run();
    report_status(SERVICE_STOPPED, g_service_result == 0 ? NO_ERROR : ERROR_SERVICE_SPECIFIC_ERROR, 0);
}

int nx_platform_run_service(int (*run)(void), const bool as_service) {
    if (!as_service) return run();

    enter_executable_directory();
    redirect_output();
    g_service_run = run;
    g_status.dwServiceSpecificExitCode = 1;

    SERVICE_TABLE_ENTRYA table[] = {
        { (char*)SERVICE_NAME, service_main },
        { NULL, NULL },
    };
    if (!StartServiceCtrlDispatcherA(table)) {
        fprintf(stderr, "--service: not started by the service control manager (error %lu). "
                        "Install the engine as a service with sc.exe, see the Windows build notes.\n",
                (unsigned long)GetLastError());
        return 1;
    }
    return g_service_result;
}

ssize_t nx_sock_read(const int fd, void* buf, const size_t len) {
    const int n = recv((SOCKET)fd, buf, len > INT_MAX ? INT_MAX : (int)len, 0);
    if (n == SOCKET_ERROR) {
        set_errno_from_wsa();
        return -1;
    }
    return n;
}

ssize_t nx_sock_write(const int fd, const void* buf, const size_t len) {
    const int n = send((SOCKET)fd, buf, len > INT_MAX ? INT_MAX : (int)len, 0);
    if (n == SOCKET_ERROR) {
        set_errno_from_wsa();
        return -1;
    }
    return n;
}

int nx_sock_close(const int fd) {
    if (closesocket((SOCKET)fd) == SOCKET_ERROR) {
        set_errno_from_wsa();
        return -1;
    }
    return 0;
}

int nx_sock_shutdown(const int fd) {
    return shutdown((SOCKET)fd, SD_BOTH) == SOCKET_ERROR ? -1 : 0;
}

int nx_sock_set_nonblocking(const int fd, const bool on) {
    u_long mode = on;
    return ioctlsocket((SOCKET)fd, FIONBIO, &mode) == SOCKET_ERROR ? -1 : 0;
}

bool nx_sock_connect_pending(void) {
    const int error = WSAGetLastError();
    return error == WSAEWOULDBLOCK || error == WSAEINPROGRESS;
}

int nx_socketpair(int sv[2]) {
    SOCKET listener = INVALID_SOCKET, client = INVALID_SOCKET, server = INVALID_SOCKET;
    struct sockaddr_in address = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    int length = sizeof(address);

    listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (listener == INVALID_SOCKET) goto fail;
    const BOOL exclusive = TRUE;
    setsockopt(listener, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (const char*)&exclusive, sizeof(exclusive));
    if (bind(listener, (struct sockaddr*)&address, sizeof(address)) == SOCKET_ERROR) goto fail;
    if (getsockname(listener, (struct sockaddr*)&address, &length) == SOCKET_ERROR) goto fail;
    if (listen(listener, 1) == SOCKET_ERROR) goto fail;

    client = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (client == INVALID_SOCKET) goto fail;
    if (connect(client, (struct sockaddr*)&address, sizeof(address)) == SOCKET_ERROR) goto fail;

    struct sockaddr_in client_address, peer_address;
    int client_length = sizeof(client_address), peer_length = sizeof(peer_address);
    if (getsockname(client, (struct sockaddr*)&client_address, &client_length) == SOCKET_ERROR) goto fail;
    server = accept(listener, (struct sockaddr*)&peer_address, &peer_length);
    if (server == INVALID_SOCKET) goto fail;
    if (peer_address.sin_port != client_address.sin_port
        || peer_address.sin_addr.s_addr != client_address.sin_addr.s_addr) goto fail;
    closesocket(listener);

    const BOOL nodelay = TRUE;
    setsockopt(client, IPPROTO_TCP, TCP_NODELAY, (const char*)&nodelay, sizeof(nodelay));
    setsockopt(server, IPPROTO_TCP, TCP_NODELAY, (const char*)&nodelay, sizeof(nodelay));
    sv[0] = (int)server;
    sv[1] = (int)client;
    return 0;

fail:
    set_errno_from_wsa();
    if (server != INVALID_SOCKET) closesocket(server);
    if (client != INVALID_SOCKET) closesocket(client);
    if (listener != INVALID_SOCKET) closesocket(listener);
    return -1;
}

int nx_poll(struct pollfd* fds, const unsigned int count, const int timeout_ms) {
    WSAPOLLFD local[8];
    WSAPOLLFD* active = count <= 8 ? local : malloc(count * sizeof(WSAPOLLFD));
    unsigned int* index = malloc(count * sizeof(unsigned int));
    if (!active || !index) {
        if (active != local) free(active);
        free(index);
        errno = ENOMEM;
        return -1;
    }

    unsigned int n = 0;
    for (unsigned int i = 0; i < count; i++) {
        fds[i].revents = 0;
        if ((int)fds[i].fd < 0) continue;
        active[n].fd = fds[i].fd;
        active[n].events = (SHORT)(fds[i].events & (POLLRDNORM | POLLWRNORM));
        if (fds[i].events & POLLIN) active[n].events |= POLLRDNORM;
        active[n].revents = 0;
        index[n++] = i;
    }

    int result;
    if (n == 0) {
        Sleep(timeout_ms < 0 ? INFINITE : (DWORD)timeout_ms);
        result = 0;
    } else {
        result = WSAPoll(active, n, timeout_ms);
        if (result == SOCKET_ERROR) {
            set_errno_from_wsa();
            result = -1;
        }
        for (unsigned int k = 0; result > 0 && k < n; k++) {
            SHORT revents = active[k].revents;
            if ((revents & (POLLHUP | POLLERR)) && (fds[index[k]].events & POLLIN)) revents |= POLLRDNORM;
            if (revents & POLLRDNORM) revents |= POLLIN & fds[index[k]].events;
            fds[index[k]].revents = revents;
        }
    }

    if (active != local) free(active);
    free(index);
    return result;
}

int nx_cond_init_monotonic(pthread_cond_t* cond) {
    return pthread_cond_init(cond, NULL);
}

int nx_cond_timedwait_monotonic(pthread_cond_t* cond, pthread_mutex_t* mutex, const struct timespec* deadline) {
    struct timespec now, wall;
    clock_gettime(CLOCK_MONOTONIC, &now);
    int64_t left_ns = (int64_t)(deadline->tv_sec - now.tv_sec) * 1000000000LL + (deadline->tv_nsec - now.tv_nsec);
    if (left_ns <= 0) return ETIMEDOUT;
    clock_gettime(CLOCK_REALTIME, &wall);
    left_ns += wall.tv_nsec;
    wall.tv_sec += (time_t)(left_ns / 1000000000LL);
    wall.tv_nsec = (long)(left_ns % 1000000000LL);
    return pthread_cond_timedwait(cond, mutex, &wall);
}

static _Thread_local char t_dl_error[512];

static void dl_set_error(const char* what) {
    const DWORD code = GetLastError();
    char text[384] = "";
    FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, NULL, code,
                   MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT), text, sizeof(text), NULL);
    for (size_t len = strlen(text); len > 0 && (text[len - 1] == '\n' || text[len - 1] == '\r' || text[len - 1] == ' '); len--)
        text[len - 1] = '\0';
    snprintf(t_dl_error, sizeof(t_dl_error), "%s: %s (error %lu)", what, text[0] ? text : "failed", (unsigned long)code);
}

void* nx_dl_open(const char* path) {
    char full[MAX_PATH];
    const DWORD length = GetFullPathNameA(path, sizeof(full), full, NULL);
    const char* target = length > 0 && length < sizeof(full) ? full : path;
    HMODULE module = LoadLibraryExA(target, NULL, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!module) dl_set_error("LoadLibrary");
    return (void*)module;
}

void* nx_dl_sym(void* handle, const char* name) {
    FARPROC proc = GetProcAddress((HMODULE)handle, name);
    if (!proc) dl_set_error(name);
    void* symbol;
    memcpy(&symbol, &proc, sizeof(symbol));
    return symbol;
}

void nx_dl_close(void* handle) {
    if (handle) FreeLibrary((HMODULE)handle);
}

const char* nx_dl_error(void) {
    return t_dl_error[0] ? t_dl_error : "unknown error";
}

static bool add_der(HCERTSTORE store, X509* cert, PCCERT_CONTEXT* out) {
    unsigned char* der = NULL;
    const int length = i2d_X509(cert, &der);
    if (length <= 0) return false;
    const BOOL added = CertAddEncodedCertificateToStore(store, X509_ASN_ENCODING | PKCS_7_ASN_ENCODING,
                                                        der, (DWORD)length, CERT_STORE_ADD_USE_EXISTING, out);
    OPENSSL_free(der);
    return added;
}

static bool peer_name_matches(X509_STORE_CTX* store_ctx, X509* leaf) {
    X509_VERIFY_PARAM* param = X509_STORE_CTX_get0_param(store_ctx);
    const char* host = param ? X509_VERIFY_PARAM_get0_host(param, 0) : NULL;
    char* ip = param ? X509_VERIFY_PARAM_get1_ip_asc(param) : NULL;
    bool matches = true;
    if (host) matches = X509_check_host(leaf, host, 0, 0, NULL) == 1;
    if (ip) {
        matches = matches && X509_check_ip_asc(leaf, ip, 0) == 1;
        OPENSSL_free(ip);
    }
    return matches;
}

static bool windows_trusts_chain(X509_STORE_CTX* store_ctx) {
    X509* leaf = X509_STORE_CTX_get0_cert(store_ctx);
    if (!leaf || !peer_name_matches(store_ctx, leaf)) return false;

    HCERTSTORE presented = CertOpenStore(CERT_STORE_PROV_MEMORY, 0, 0, 0, NULL);
    if (!presented) return false;
    PCCERT_CONTEXT leaf_context = NULL;
    bool trusted = false;
    if (add_der(presented, leaf, &leaf_context)) {
        STACK_OF(X509)* untrusted = X509_STORE_CTX_get0_untrusted(store_ctx);
        for (int i = 0; untrusted && i < sk_X509_num(untrusted); i++)
            add_der(presented, sk_X509_value(untrusted, i), NULL);

        LPSTR server_auth = (LPSTR)szOID_PKIX_KP_SERVER_AUTH;
        CERT_CHAIN_PARA chain_para = { .cbSize = sizeof(chain_para) };
        chain_para.RequestedUsage.dwType = USAGE_MATCH_TYPE_AND;
        chain_para.RequestedUsage.Usage.cUsageIdentifier = 1;
        chain_para.RequestedUsage.Usage.rgpszUsageIdentifier = &server_auth;

        PCCERT_CHAIN_CONTEXT chain = NULL;
        if (CertGetCertificateChain(NULL, leaf_context, NULL, presented, &chain_para, 0, NULL, &chain)) {
            CERT_CHAIN_POLICY_PARA policy = { .cbSize = sizeof(policy) };
            CERT_CHAIN_POLICY_STATUS status = { .cbSize = sizeof(status) };
            trusted = CertVerifyCertificateChainPolicy(CERT_CHAIN_POLICY_BASE, chain, &policy, &status)
                && status.dwError == 0;
            CertFreeCertificateChain(chain);
        }
        CertFreeCertificateContext(leaf_context);
    }
    CertCloseStore(presented, 0);
    return trusted;
}

int nx_tls_verify_chain(void* x509_store_ctx) {
    X509_STORE_CTX* store_ctx = x509_store_ctx;
    if (X509_verify_cert(store_ctx) == 1) return 1;
    switch (X509_STORE_CTX_get_error(store_ctx)) {
        case X509_V_ERR_UNABLE_TO_GET_ISSUER_CERT:
        case X509_V_ERR_UNABLE_TO_GET_ISSUER_CERT_LOCALLY:
        case X509_V_ERR_SELF_SIGNED_CERT_IN_CHAIN:
        case X509_V_ERR_CERT_UNTRUSTED:
            if (windows_trusts_chain(store_ctx)) {
                X509_STORE_CTX_set_error(store_ctx, X509_V_OK);
                return 1;
            }
            return 0;
        default:
            return 0;
    }
}

static int verify_with_system(X509_STORE_CTX* store_ctx, void* arg) {
    (void)arg;
    return nx_tls_verify_chain(store_ctx);
}

int nx_tls_load_system_roots(void* ssl_ctx) {
    X509_STORE* store = SSL_CTX_get_cert_store(ssl_ctx);
    HCERTSTORE system = CertOpenSystemStoreW(0, L"ROOT");
    if (!store || !system) return -1;

    PCCERT_CONTEXT context = NULL;
    while ((context = CertEnumCertificatesInStore(system, context)) != NULL) {
        const unsigned char* der = context->pbCertEncoded;
        X509* cert = d2i_X509(NULL, &der, (long)context->cbCertEncoded);
        if (!cert) continue;
        X509_STORE_add_cert(store, cert);
        X509_free(cert);
    }
    CertCloseStore(system, 0);
    SSL_CTX_set_cert_verify_callback(ssl_ctx, verify_with_system, NULL);
    return 0;
}

static CURLcode curl_ssl_ctx(CURL* curl, void* ssl_ctx, void* arg) {
    (void)curl; (void)arg;
    return nx_tls_load_system_roots(ssl_ctx) == 0 ? CURLE_OK : CURLE_SSL_CACERT_BADFILE;
}

void nx_curl_use_system_roots(void* curl) {
    curl_easy_setopt((CURL*)curl, CURLOPT_CAINFO, NULL);
    curl_easy_setopt((CURL*)curl, CURLOPT_CAPATH, NULL);
    curl_easy_setopt((CURL*)curl, CURLOPT_SSL_CTX_FUNCTION, curl_ssl_ctx);
}

long nx_cpu_count(void) {
    SYSTEM_INFO info;
    GetSystemInfo(&info);
    return info.dwNumberOfProcessors > 0 ? (long)info.dwNumberOfProcessors : -1;
}

void* nx_aligned_alloc(const size_t alignment, const size_t size) {
    return _aligned_malloc(size, alignment);
}

void nx_aligned_free(void* p) {
    _aligned_free(p);
}

const char* nx_temp_dir(void) {
    static _Thread_local char dir[MAX_PATH + 1];
    if (!dir[0]) {
        DWORD length = GetTempPathA(sizeof(dir), dir);
        if (length == 0 || length >= sizeof(dir)) {
            snprintf(dir, sizeof(dir), "C:\\Windows\\Temp");
        } else {
            while (length > 3 && (dir[length - 1] == '\\' || dir[length - 1] == '/')) dir[--length] = '\0';
        }
    }
    return dir;
}

int nx_mkdir_private(const char* path) {
    return _mkdir(path);
}

int nx_mkdir(const char* path) {
    return _mkdir(path);
}

int nx_rename_replace(const char* from, const char* to) {
    if (MoveFileExA(from, to, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) return 0;
    errno = GetLastError() == ERROR_ACCESS_DENIED || GetLastError() == ERROR_SHARING_VIOLATION ? EACCES : EIO;
    return -1;
}

bool nx_path_is_absolute(const char* path) {
    if (!path || !path[0]) return false;
    if (path[0] == '\\' || path[0] == '/') return true;
    return ((path[0] >= 'A' && path[0] <= 'Z') || (path[0] >= 'a' && path[0] <= 'z'))
        && path[1] == ':' && (path[2] == '\\' || path[2] == '/');
}

void nx_file_make_private(const char* path) {
    (void)path;
}

char* nx_strcasestr(const char* haystack, const char* needle) {
    const size_t length = strlen(needle);
    for (; *haystack; haystack++)
        if (_strnicmp(haystack, needle, length) == 0) return (char*)haystack;
    return length == 0 ? (char*)haystack : NULL;
}

intptr_t nx_helper_start(const char* name, const int channel) {
    HANDLE handle = (HANDLE)(intptr_t)channel;
    char command[MAX_PATH];
    snprintf(command, sizeof(command), "%s.exe", name);

    SIZE_T size = 0;
    InitializeProcThreadAttributeList(NULL, 1, 0, &size);
    LPPROC_THREAD_ATTRIBUTE_LIST inherited = malloc(size);
    if (!inherited || !InitializeProcThreadAttributeList(inherited, 1, 0, &size)) {
        free(inherited);
        return -1;
    }

    STARTUPINFOEXA startup = {
        .StartupInfo = { .cb = sizeof(startup), .dwFlags = STARTF_USESTDHANDLES, .hStdInput = handle },
        .lpAttributeList = inherited,
    };
    PROCESS_INFORMATION process = {0};
    const bool started = SetHandleInformation(handle, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT)
        && UpdateProcThreadAttribute(inherited, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, &handle, sizeof(handle), NULL, NULL)
        && CreateProcessA(NULL, command, NULL, NULL, TRUE, EXTENDED_STARTUPINFO_PRESENT | CREATE_NO_WINDOW, NULL, NULL,
                          &startup.StartupInfo, &process);
    DeleteProcThreadAttributeList(inherited);
    free(inherited);
    if (!started) return -1;
    CloseHandle(process.hThread);
    return (intptr_t)process.hProcess;
}

void nx_helper_wait(const intptr_t helper) {
    WaitForSingleObject((HANDLE)helper, INFINITE);
    CloseHandle((HANDLE)helper);
}

int nx_helper_channel(void) {
    return (int)(intptr_t)GetStdHandle(STD_INPUT_HANDLE);
}
