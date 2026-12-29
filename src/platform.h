#pragma once

#include <stddef.h>
#include <stdint.h>

typedef struct {
    char     platform[16];     /* "PS5" or "Linux" */
    char     model[64];        /* e.g. "CFI-2000" or "Host" */
    char     firmware[32];     /* e.g. "14.42" */
    uint32_t fw_bcd;           /* e.g. 0x14420000 */
    int      fw_supported;     /* 1 if >= 14.42 (or Host) */
    char     lan_ip[64];       /* e.g. "192.168.1.42" */
    int64_t  uptime_sec;
} platform_info_t;

void     platform_init(void);
void     platform_stop_previous_instance(const char *data_dir);
int      platform_stop_flag_exists(const char *data_dir);
void     platform_cleanup_instance_files(const char *data_dir);
void     platform_get_info(platform_info_t *out);
uint32_t platform_own_ipv4(void);
void     platform_get_lan_ip(char *out, size_t cap);
void     platform_keep_awake(void);
int      platform_notify(const char *title, const char *body);
int      platform_fw_ge(uint32_t raw_bcd, uint32_t min_bcd);
void     platform_fw_format(uint32_t raw_bcd, char *out, size_t cap);

/* Optional: trigger PS5 native PKG install (returns 0 on success, -1 on host/unsupported). */
int      platform_install_pkg(const char *pkg_path, char *err_out, size_t err_cap);

/* Hand over an updated ELF binary to elfldr on 127.0.0.1:9021. Returns 0 on success. */
int      platform_handover_elf(const char *elf_path, char *err_out, size_t err_cap);
