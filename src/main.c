#ifndef __PROSPERO__
#define _DEFAULT_SOURCE
#endif
#include "config.h"
#include "downloader.h"
#include "extractor.h"
#include "http_client.h"
#include "log.h"
#include "platform.h"
#include "storage.h"
#include "util.h"
#include "version.h"
#include "web.h"

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static volatile sig_atomic_t g_quit = 0;

static void on_signal(int sig) {
    (void)sig;
    g_quit = 1;
}

static void print_usage(const char *prog) {
    fprintf(stderr,
            "%s v%s (PS5 FW %s+ / nanoDNS)\n"
            "Usage: %s [--port N] [--data-dir DIR] [--root DIR]\n",
            APP_NAME, APP_VERSION, APP_MIN_FW_STR, prog);
}

int main(int argc, char **argv) {
    int port = APP_DEFAULT_PORT;
    char data_dir[512];
    char custom_root[512] = {0};

#ifdef __PROSPERO__
    str_copy(data_dir, sizeof(data_dir), APP_DATA_DIR_PS5);
#else
    const char *home = getenv("HOME");
    snprintf(data_dir, sizeof(data_dir), "%s/.ps5-rd-downloader", home ? home : "/tmp");
#endif

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--port") == 0 && i + 1 < argc) {
            port = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--data-dir") == 0 && i + 1 < argc) {
            str_copy(data_dir, sizeof(data_dir), argv[++i]);
        } else if (strcmp(argv[i], "--root") == 0 && i + 1 < argc) {
            str_copy(custom_root, sizeof(custom_root), argv[++i]);
        } else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            print_usage(argv[0]);
            return 0;
        }
    }

    signal(SIGPIPE, SIG_IGN);
    signal(SIGINT,  on_signal);
    signal(SIGTERM, on_signal);

    mkdir_p(data_dir);
    log_init(data_dir);
    log_install_crash_handler();
    log_info("========================================================");
    log_info("%s v%s starting (min PS5 FW %s, nanoDNS DoH ready)",
             APP_NAME, APP_VERSION, APP_MIN_FW_STR);

    platform_init();
    platform_stop_previous_instance(data_dir);
    http_global_init();

#ifndef __PROSPERO__
    if (!custom_root[0]) {
        snprintf(custom_root, sizeof(custom_root), "%s/storage", data_dir);
    }
    mkdir_p(custom_root);
    const char *roots[1] = { custom_root };
    storage_set_roots(roots, 1);
#else
    if (custom_root[0]) {
        const char *roots[1] = { custom_root };
        storage_set_roots(roots, 1);
    }
#endif

    config_init(data_dir, storage_default_root());
    extractor_init();
    downloader_init(data_dir);

    if (web_start(data_dir, port) != 0) {
        log_err("main: failed to start HTTP web server on port %d", port);
        return 1;
    }

    char lan_ip[64];
    platform_get_lan_ip(lan_ip, sizeof(lan_ip));
    log_info("web: dashboard ready at http://%s:%d", lan_ip, port);

    char welcome[192];
    snprintf(welcome, sizeof(welcome), "Open http://%s:%d in your browser", lan_ip, port);
    platform_notify(APP_NAME " Ready", welcome);

    while (!g_quit) {
        if (platform_stop_flag_exists(data_dir)) {
            log_info("main: stop flag detected (newer instance taking over)");
            break;
        }
        sleep(1);
    }

    log_info("main: shutting down gracefully...");
    web_stop();
    downloader_shutdown();
    extractor_shutdown();
    http_global_cleanup();
    platform_cleanup_instance_files(data_dir);
    log_close();
    return 0;
}
