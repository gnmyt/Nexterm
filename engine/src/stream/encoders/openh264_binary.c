#include "platform.h"
#include "openh264_binary.h"
#include "log.h"

#include <stdbool.h>
#include <bzlib.h>
#include <curl/curl.h>
#include <openssl/evp.h>

#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define DOWNLOAD_HOST "https://ciscobinary.openh264.org/"
#define MAX_DOWNLOAD (4u << 20)
#define MAX_LIBRARY (16u << 20)
#define RETRY_SECONDS 60

#if defined(_WIN32) && defined(__x86_64__)
#define PLATFORM "win64"
#define LIBRARY_SHA256 "0ef5e7f3b38753b15c13afa0418d4d7805fa228e6adfd3e425bbf758cff1c288"
#elif defined(_WIN32)
#define PLATFORM NULL
#define LIBRARY_SHA256 ""
#elif defined(__x86_64__)
#define PLATFORM "linux64"
#define LIBRARY_SHA256 "1522f873a482923c5ec018a4415e1866898197528828c50f90fd300c94620df3"
#elif defined(__aarch64__)
#define PLATFORM "linux-arm64"
#define LIBRARY_SHA256 "9ac664b0154fd0868491c2a904397b8a05779874c0603b8b1f16ad15de1ffd82"
#else
#define PLATFORM NULL
#define LIBRARY_SHA256 ""
#endif
#define SONAME_VERSION "8"

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static char g_path[600];
static char g_problem[512];
static time_t g_tried;
static bool g_off;

static const char* directory(void) {
    const char* dir = getenv("NEXTERM_OPENH264_DIR");
    return dir && *dir ? dir : "openh264";
}

static void binary_name(char* out, const size_t size) {
#ifdef _WIN32
    snprintf(out, size, "openh264-" NX_OPENH264_VERSION "-%s.dll", PLATFORM ? PLATFORM : "unknown");
#else
    snprintf(out, size, "libopenh264-" NX_OPENH264_VERSION "-%s." SONAME_VERSION ".so", PLATFORM ? PLATFORM : "unknown");
#endif
}

static bool sha256_matches(const uint8_t* data, const size_t size) {
    unsigned char digest[EVP_MAX_MD_SIZE];
    unsigned int length = 0;
    if (!EVP_Digest(data, size, digest, &length, EVP_sha256(), NULL) || length != 32) return false;
    char hex[65];
    for (unsigned int i = 0; i < 32; i++) snprintf(hex + i * 2, 3, "%02x", digest[i]);
    return strcmp(hex, LIBRARY_SHA256) == 0;
}

static uint8_t* read_file(const char* path, size_t* size) {
    FILE* f = fopen(path, "rb");
    if (!f) return NULL;
    uint8_t* data = malloc(MAX_LIBRARY);
    *size = data ? fread(data, 1, MAX_LIBRARY, f) : 0;
    const bool whole = data && feof(f);
    fclose(f);
    if (!whole) {
        free(data);
        return NULL;
    }
    return data;
}

typedef struct {
    uint8_t* data;
    size_t size;
} download_t;

static size_t on_data(const char* chunk, const size_t one, const size_t count, void* user) {
    download_t* d = user;
    const size_t bytes = one * count;
    if (d->size + bytes > MAX_DOWNLOAD) return 0;
    memcpy(d->data + d->size, chunk, bytes);
    d->size += bytes;
    return bytes;
}

static uint8_t* download(const char* name, size_t* size) {
    char url[256];
    snprintf(url, sizeof(url), DOWNLOAD_HOST "%s.bz2", name);

    download_t archive = { .data = malloc(MAX_DOWNLOAD) };
    uint8_t* library = malloc(MAX_LIBRARY);
    CURL* curl = curl_easy_init();
    char error[CURL_ERROR_SIZE] = "";
    long status = 0;
    CURLcode code = CURLE_FAILED_INIT;
    if (curl && archive.data && library) {
        curl_easy_setopt(curl, CURLOPT_URL, url);
        curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, on_data);
        curl_easy_setopt(curl, CURLOPT_WRITEDATA, &archive);
        curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, error);
        curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
        curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 10L);
        curl_easy_setopt(curl, CURLOPT_TIMEOUT, 60L);
        curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
        curl_easy_setopt(curl, CURLOPT_USERAGENT, "nexterm-engine");
        nx_curl_use_system_roots(curl);
        code = curl_easy_perform(curl);
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
    }
    if (curl) curl_easy_cleanup(curl);

    unsigned int unpacked = MAX_LIBRARY;
    if (code != CURLE_OK || status != 200) {
        snprintf(g_problem, sizeof(g_problem), "Cisco's OpenH264 could not be downloaded from %s (%s)", url,
                 code != CURLE_OK ? (*error ? error : curl_easy_strerror(code)) : "the server refused the request");
    } else if (BZ2_bzBuffToBuffDecompress((char*) library, &unpacked, (char*) archive.data, (unsigned int) archive.size, 0, 0) != BZ_OK) {
        snprintf(g_problem, sizeof(g_problem), "What %s sent is not the archive it should be", url);
    } else if (!sha256_matches(library, unpacked)) {
        snprintf(g_problem, sizeof(g_problem), "The OpenH264 library downloaded from %s does not have the expected checksum and was not used", url);
    } else {
        free(archive.data);
        *size = unpacked;
        return library;
    }
    free(archive.data);
    free(library);
    return NULL;
}

static bool store(const char* path, const uint8_t* data, const size_t size) {
    char temporary[640];
    snprintf(temporary, sizeof(temporary), "%s.XXXXXX", path);
    const int fd = mkstemp(temporary);
    if (fd < 0) return false;
    FILE* f = fdopen(fd, "wb");
    if (!f) close(fd);
    bool ok = f && fwrite(data, 1, size, f) == size;
    if (f) ok = fclose(f) == 0 && ok;
    if (ok) ok = chmod(temporary, 0755) == 0 && nx_rename_replace(temporary, path) == 0;
    if (!ok) {
        const int error = errno;
        unlink(temporary);
        errno = error;
    }
    return ok;
}

void nx_openh264_switch_off(void) {
    pthread_mutex_lock(&g_lock);
    g_off = true;
    pthread_mutex_unlock(&g_lock);
}

const char* nx_openh264_binary(void) {
    pthread_mutex_lock(&g_lock);
    if (g_path[0]) {
        pthread_mutex_unlock(&g_lock);
        return g_path;
    }
    const char* result = NULL;
    char name[128], path[600];
    binary_name(name, sizeof(name));
    snprintf(path, sizeof(path), "%s" NX_PATH_SEP "%s", directory(), name);

    if (g_off) {
        snprintf(g_problem, sizeof(g_problem), "The software H.264 encoder is switched off (openh264: off)");
    } else if (!PLATFORM) {
        snprintf(g_problem, sizeof(g_problem), "Cisco publishes no OpenH264 binary this engine could use on this processor");
    } else {
        size_t size = 0;
        uint8_t* library = read_file(path, &size);
        if (library && sha256_matches(library, size)) {
            result = path;
        } else {
            if (library) LOG_WARN("OpenH264: %s is not Cisco's %s binary of version " NX_OPENH264_VERSION "; it is replaced", path, PLATFORM);
            free(library);
            library = NULL;
            const time_t now = time(NULL);
            if (!g_tried || now - g_tried >= RETRY_SECONDS) {
                g_tried = now;
                LOG_INFO("OpenH264: downloading Cisco's binary " NX_OPENH264_VERSION " for the software H.264 encoder");
                library = download(name, &size);
                if (library) {
                    if (nx_mkdir(directory()) != 0 && errno != EEXIST)
                        snprintf(g_problem, sizeof(g_problem), "The directory %s for Cisco's OpenH264 cannot be created (%s)", directory(), strerror(errno));
                    else if (!store(path, library, size))
                        snprintf(g_problem, sizeof(g_problem), "Cisco's OpenH264 cannot be written to %s (%s)", path, strerror(errno));
                    else
                        result = path;
                }
                if (!result) LOG_WARN("OpenH264: %s", g_problem);
            }
        }
        free(library);
    }

    if (result) {
        snprintf(g_path, sizeof(g_path), "%s", result);
        g_problem[0] = '\0';
        result = g_path;
    }
    pthread_mutex_unlock(&g_lock);
    return result;
}

const char* nx_openh264_problem(void) {
    static char text[1400];
    pthread_mutex_lock(&g_lock);
    if (!g_problem[0]) {
        text[0] = '\0';
    } else {
        char name[128], where[600], cwd[400] = "";
        binary_name(name, sizeof(name));
        if (!nx_path_is_absolute(directory()) && getcwd(cwd, sizeof(cwd))) snprintf(where, sizeof(where), "%s" NX_PATH_SEP "%s", cwd, directory());
        else snprintf(where, sizeof(where), "%s", directory());
        snprintf(text, sizeof(text), "The H.264 encoder is missing. %s. Without a graphics card that encodes, the engine needs "
                 "Cisco's OpenH264: let it reach ciscobinary.openh264.org, or put %s from there into %s on the engine host",
                 g_problem, name, where);
    }
    pthread_mutex_unlock(&g_lock);
    return text;
}
