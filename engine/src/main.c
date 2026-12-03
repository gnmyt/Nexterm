#include "platform.h"
#include "control_plane.h"
#include "session.h"
#include "config.h"
#include "connection.h"
#include "stream.h"
#include "stream_session.h"
#include "log.h"
#include "openh264_binary.h"

#include <curl/curl.h>
#include <libssh2.h>

#include <getopt.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

nexterm_session_manager_t g_session_manager;

static nexterm_control_plane_t* _Atomic g_control_plane;
static atomic_bool g_shutdown;

static const char* g_cli_host;
static uint16_t g_cli_port;

static void request_stop(void) {
    g_shutdown = true;
    nexterm_control_plane_t* cp = g_control_plane;
    if (cp) cp->running = false;
}

static nexterm_log_level_t parse_log_level(const char* str) {
    if (strcmp(str, "error") == 0) return NEXTERM_LOG_ERROR;
    if (strcmp(str, "warn") == 0)  return NEXTERM_LOG_WARN;
    if (strcmp(str, "info") == 0 || strcmp(str, "system") == 0) return NEXTERM_LOG_INFO;
    if (strcmp(str, "debug") == 0 || strcmp(str, "verbose") == 0) return NEXTERM_LOG_DEBUG;
    if (strcmp(str, "trace") == 0) return NEXTERM_LOG_TRACE;
    return NEXTERM_LOG_INFO;
}

static void print_usage(const char* prog) {
    printf("Nexterm Engine v%s\n\n", NEXTERM_ENGINE_VERSION);
    printf("Usage: %s [options]\n\n", prog);
    printf("Options:\n");
    printf("  -h, --host HOST    Control plane server host (default: 127.0.0.1)\n");
    printf("  -p, --port PORT    Control plane server port (default: 7800)\n");
    printf("  -l, --log LEVEL    Log level: error|warn|info|debug|trace (default: LOG_LEVEL, else info)\n");
#ifdef _WIN32
    printf("      --service      Run as a Windows service\n");
#endif
    printf("      --help         Show this message\n");
}

static int run_engine(void) {
    nexterm_config_t config;
    nexterm_config_load(&config);
    if (config.openh264_off) nx_openh264_switch_off();

    const char* server_host = g_cli_host ? g_cli_host : config.server_host;
    uint16_t server_port = g_cli_port ? g_cli_port : config.server_port;

    LOG_INFO("Nexterm Engine v%s starting", NEXTERM_ENGINE_VERSION);

    if (nx_platform_init(request_stop) != 0) {
        LOG_ERROR("Failed to initialize the platform layer");
        return 1;
    }

    if (libssh2_init(0) != 0) {
        LOG_ERROR("Failed to initialize libssh2");
        return 1;
    }

    if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK) {
        LOG_ERROR("Failed to initialize libcurl");
        libssh2_exit();
        return 1;
    }

    nexterm_sm_init(&g_session_manager);

    nexterm_control_plane_t* cp = nexterm_cp_create(server_host, server_port,
                                                     config.registration_token,
                                                     config.tls,
                                                     config.ca_cert_path,
                                                     config.tls_skip_verify);
    if (!cp) {
        LOG_ERROR("Failed to create control plane client");
        return 1;
    }
    g_control_plane = cp;

    while (!g_shutdown) {
        if (nexterm_cp_start(cp) == 0) {
            LOG_INFO("Connected to control plane");

            while (cp->running && !g_shutdown) {
                sleep(1);
            }

            nexterm_cp_stop(cp);
            nexterm_connection_close_all(0);
        }

        if (!g_shutdown) {
            LOG_INFO("Reconnecting in %u ms...", cp->reconnect_delay_ms);
            struct timespec ts;
            ts.tv_sec = cp->reconnect_delay_ms / 1000;
            ts.tv_nsec = (cp->reconnect_delay_ms % 1000) * 1000000L;
            nanosleep(&ts, NULL);
        }
    }

    LOG_INFO("Shutting down engine");
    nexterm_connection_close_all(5000);
    nexterm_sm_destroy(&g_session_manager);
    nexterm_cp_destroy(cp);
    curl_global_cleanup();
    libssh2_exit();

    LOG_INFO("Engine stopped");
    return 0;
}

int main(int argc, char* argv[]) {
    const char* log_level_str = getenv("LOG_LEVEL");
    if (!log_level_str || !*log_level_str) log_level_str = "info";
    bool as_service = false;

    static const struct option long_options[] = {
        {"host", required_argument, 0, 'h'},
        {"port", required_argument, 0, 'p'},
        {"log",  required_argument, 0, 'l'},
        {"help", no_argument,       0, 'H'},
        {"service", no_argument,    0, 'S'},
        {0, 0, 0, 0}
    };

    int opt;
    while ((opt = getopt_long(argc, argv, "h:p:l:", long_options, NULL)) != -1) {
        switch (opt) {
            case 'h':
                g_cli_host = optarg;
                break;
            case 'p': {
                char* endptr;
                long val = strtol(optarg, &endptr, 10);
                if (*endptr != '\0' || val <= 0 || val > 65535) {
                    fprintf(stderr, "Invalid port: %s\n", optarg);
                    return 1;
                }
                g_cli_port = (uint16_t)val;
                break;
            }
            case 'l':
                log_level_str = optarg;
                break;
            case 'S':
                as_service = true;
                break;
            case 'H':
                print_usage(argv[0]);
                return 0;
            default:
                print_usage(argv[0]);
                return 1;
        }
    }

    nexterm_log_set_level(parse_log_level(log_level_str));

    return nx_platform_run_service(run_engine, as_service);
}
