#ifndef __PROSPERO__
#define _DEFAULT_SOURCE
#endif
#include "platform.h"
#include "log.h"
#include "util.h"
#include "version.h"

#include <arpa/inet.h>
#include <errno.h>
#include <ifaddrs.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#ifdef __PROSPERO__
#include <dlfcn.h>
#include <ps5/kernel.h>
#include <sys/sysctl.h>

int sceKernelGetHwModelName(char *out);
#endif

#ifdef __PROSPERO__
static pthread_mutex_t g_plat_mx = PTHREAD_MUTEX_INITIALIZER;
#endif
static int64_t         g_start_sec = 0;

void platform_fw_format(uint32_t raw_bcd, char *out, size_t cap) {
    if (!raw_bcd) {
        str_copy(out, cap, "unknown");
    } else {
        snprintf(out, cap, "%x.%02x",
                 (unsigned)((raw_bcd >> 24) & 0xFF),
                 (unsigned)((raw_bcd >> 16) & 0xFF));
    }
}

int platform_fw_ge(uint32_t raw_bcd, uint32_t min_bcd) {
    if (!raw_bcd) return 0;
    unsigned maj  = (raw_bcd >> 24) & 0xFF;
    unsigned min  = (raw_bcd >> 16) & 0xFF;
    unsigned mmaj = (min_bcd >> 24) & 0xFF;
    unsigned mmin = (min_bcd >> 16) & 0xFF;
    unsigned have = ((maj >> 4) * 10u + (maj & 0xFu)) * 100u +
                    ((min >> 4) * 10u + (min & 0xFu));
    unsigned want = ((mmaj >> 4) * 10u + (mmaj & 0xFu)) * 100u +
                    ((mmin >> 4) * 10u + (mmin & 0xFu));
    return have >= want;
}

void platform_init(void) {
    g_start_sec = now_sec();
#ifdef __PROSPERO__
    pthread_mutex_lock(&g_plat_mx);
    uint32_t fw = kernel_get_fw_version();
    uint8_t caps[16];
    memset(caps, 0xFF, sizeof(caps));
    int auth_rc = kernel_set_ucred_authid(-1, 0x4800000000010003ULL);
    int caps_rc = kernel_set_ucred_caps(-1, caps);
    pthread_mutex_unlock(&g_plat_mx);

    char fw_str[32];
    platform_fw_format(fw, fw_str, sizeof(fw_str));
    log_info("platform: PS5 firmware %s (0x%08x), min required %s (%s)",
             fw_str, (unsigned)fw, APP_MIN_FW_STR,
             platform_fw_ge(fw, APP_MIN_FW_BCD) ? "OK" : "BELOW MINIMUM");
    log_info("platform: pid %d, rights elevation authid=%s caps=%s",
             (int)getpid(), auth_rc == 0 ? "ok" : "refused", caps_rc == 0 ? "ok" : "refused");
#else
    log_info("platform: running in native host mode (Linux/POSIX)");
#endif
}

uint32_t platform_own_ipv4(void) {
    struct ifaddrs *all = NULL;
    uint32_t ip = 0;
    if (getifaddrs(&all) != 0 || !all) return 0;
    for (struct ifaddrs *it = all; it; it = it->ifa_next) {
        if (!it->ifa_addr || it->ifa_addr->sa_family != AF_INET) continue;
        if (strncmp(it->ifa_name, "lo", 2) == 0) continue;
        uint32_t addr = ((struct sockaddr_in *)it->ifa_addr)->sin_addr.s_addr;
        if (addr == 0 || addr == htonl(INADDR_LOOPBACK)) continue;
        ip = addr;
        break;
    }
    freeifaddrs(all);
    return ip;
}

void platform_get_lan_ip(char *out, size_t cap) {
    uint32_t ip = platform_own_ipv4();
    if (ip == 0) {
        str_copy(out, cap, "127.0.0.1");
        return;
    }
    struct in_addr a;
    a.s_addr = ip;
    if (!inet_ntop(AF_INET, &a, out, (socklen_t)cap)) {
        str_copy(out, cap, "127.0.0.1");
    }
}

void platform_get_info(platform_info_t *out) {
    memset(out, 0, sizeof(*out));
    platform_get_lan_ip(out->lan_ip, sizeof(out->lan_ip));
    out->uptime_sec = g_start_sec > 0 ? (now_sec() - g_start_sec) : 0;

#ifdef __PROSPERO__
    str_copy(out->platform, sizeof(out->platform), "PS5");
    pthread_mutex_lock(&g_plat_mx);
    out->fw_bcd = kernel_get_fw_version();
    pthread_mutex_unlock(&g_plat_mx);
    platform_fw_format(out->fw_bcd, out->firmware, sizeof(out->firmware));
    out->fw_supported = platform_fw_ge(out->fw_bcd, APP_MIN_FW_BCD);
    char hw[128] = {0};
    if (sceKernelGetHwModelName(hw) == 0 && hw[0]) {
        str_copy(out->model, sizeof(out->model), hw);
    } else {
        str_copy(out->model, sizeof(out->model), "PlayStation 5");
    }
    struct timeval boot;
    size_t bl = sizeof(boot);
    int mib[2] = { CTL_KERN, KERN_BOOTTIME };
    if (sysctl(mib, 2, &boot, &bl, NULL, 0) == 0 && boot.tv_sec > 0) {
        out->uptime_sec = (int64_t)(time(NULL) - boot.tv_sec);
    }
#else
    str_copy(out->platform, sizeof(out->platform), "Host");
    str_copy(out->model, sizeof(out->model), "Linux Host (Demo/Test)");
    str_copy(out->firmware, sizeof(out->firmware), APP_MIN_FW_STR);
    out->fw_bcd = APP_MIN_FW_BCD;
    out->fw_supported = 1;
#endif
}

void platform_keep_awake(void) {
#ifdef __PROSPERO__
    static int (*fn_tick)(void) = NULL;
    static int (*fn_reset)(void) = NULL;
    static int looked = 0;
    pthread_mutex_lock(&g_plat_mx);
    if (!looked) {
        looked = 1;
        fn_tick  = (int (*)(void))dlsym(RTLD_DEFAULT, "sceSystemServicePowerTick");
        fn_reset = (int (*)(void))dlsym(RTLD_DEFAULT, "sceShellCoreUtilResetAutoPowerDownTimer");
    }
    pthread_mutex_unlock(&g_plat_mx);
    if (fn_tick)  fn_tick();
    if (fn_reset) fn_reset();
#endif
}

int platform_notify(const char *title, const char *body) {
    if (!title) title = APP_NAME;
    if (!body)  body  = "";
#ifdef __PROSPERO__
    typedef int (*send_fn)(int user, bool logged, const char *payload);
    static send_fn fn_send = NULL;
    static int tried = 0;
    pthread_mutex_lock(&g_plat_mx);
    if (!tried) {
        tried = 1;
        void *lib = dlopen("libSceNotification.sprx", RTLD_LAZY);
        if (lib) fn_send = (send_fn)dlsym(lib, "sceNotificationSend");
    }
    pthread_mutex_unlock(&g_plat_mx);
    if (!fn_send) return -1;

    strbuf_t sb;
    sb_init(&sb);
    sb_append(&sb, "{\"rawData\":{\"viewTemplateType\":\"InteractiveToastTemplateB\","
                   "\"channelType\":\"Downloads\",\"useCaseId\":\"IDC\","
                   "\"toastOverwriteType\":\"No\",\"isImmediate\":true,\"priority\":100,"
                   "\"viewData\":{\"message\":{\"body\":");
    sb_append_json_str(&sb, title);
    sb_append(&sb, "},\"subMessage\":{\"body\":");
    sb_append_json_str(&sb, body);
    sb_append(&sb, "}},\"platformViews\":{\"previewDisabled\":{\"viewData\":{\"message\":{\"body\":");
    sb_append_json_str(&sb, title);
    sb_appendf(&sb, "}}}}},\"localNotificationId\":\"%lld\"}", (long long)now_ms());
    int rc = fn_send(0xFE, true, sb.data ? sb.data : "{}");
    sb_free(&sb);
    return rc;
#else
    log_info("notify: [%s] %s", title, body);
    return 0;
#endif
}

int platform_install_pkg(const char *pkg_path, char *err_out, size_t err_cap) {
    if (!pkg_path || !*pkg_path) {
        str_copy(err_out, err_cap, "empty package path");
        return -1;
    }
#ifdef __PROSPERO__
    typedef int (*init_fn)(void);
    typedef int (*install_fn)(const void *arg, void *out_info, int unknown);
    static init_fn fn_init = NULL;
    static install_fn fn_inst = NULL;
    static int inited = 0;

    pthread_mutex_lock(&g_plat_mx);
    if (!inited) {
        inited = 1;
        void *lib = dlopen("libSceAppInstUtil.sprx", RTLD_LAZY);
        if (lib) {
            fn_init = (init_fn)dlsym(lib, "sceAppInstUtilInitialize");
            fn_inst = (install_fn)dlsym(lib, "sceAppInstUtilInstallByPackage");
            if (fn_init) fn_init();
        }
    }
    pthread_mutex_unlock(&g_plat_mx);

    if (!fn_inst) {
        str_copy(err_out, err_cap, "libSceAppInstUtil.sprx unavailable on this console");
        return -1;
    }
    /* Minimal SceAppInstUtilInstallByPackageArg struct (uri at offset 0) */
    struct {
        const char *uri;
        const char *ex_uri;
        const char *playgo_scenario_id;
        const char *content_name;
        const char *icon_url;
        uint32_t    slot;
        uint32_t    reserved;
    } arg;
    memset(&arg, 0, sizeof(arg));
    arg.uri = pkg_path;
    unsigned char info_out[256];
    memset(info_out, 0, sizeof(info_out));
    int rc = fn_inst(&arg, info_out, 0);
    if (rc != 0) {
        snprintf(err_out, err_cap, "sceAppInstUtilInstallByPackage returned 0x%08x", (unsigned)rc);
        return -1;
    }
    log_info("pkg: queued native PS5 install for %s", pkg_path);
    return 0;
#else
    snprintf(err_out, err_cap, "native PKG install is only available on PS5 hardware (%s)", pkg_path);
    return -1;
#endif
}

int platform_handover_elf(const char *elf_path, char *err_out, size_t err_cap) {
    char *buf = NULL;
    size_t len = 0;
    if (read_entire_file(elf_path, &buf, &len, 64 * 1024 * 1024) != 0 || len < 64 ||
        memcmp(buf, "\x7f" "ELF", 4) != 0) {
        free(buf);
        str_copy(err_out, err_cap, "invalid ELF file");
        return -1;
    }
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        free(buf);
        str_copy(err_out, err_cap, "socket creation failed");
        return -1;
    }
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port   = htons(APP_ELFLDR_PORT);
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
        snprintf(err_out, err_cap, "could not connect to elfldr on 127.0.0.1:%d (%s)",
                 APP_ELFLDR_PORT, strerror(errno));
        close(fd);
        free(buf);
        return -1;
    }
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = send(fd, buf + sent, len - sent, 0);
        if (n <= 0) break;
        sent += (size_t)n;
    }
    close(fd);
    free(buf);
    if (sent != len) {
        str_copy(err_out, err_cap, "incomplete ELF transfer to elfldr");
        return -1;
    }
    log_info("update: handed off %zu bytes to elfldr on port %d", len, APP_ELFLDR_PORT);
    return 0;
}
