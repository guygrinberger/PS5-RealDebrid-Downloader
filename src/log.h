#pragma once

#include <stddef.h>

void   log_init(const char *data_dir);
void   log_install_crash_handler(void);
void   log_close(void);
void   log_info(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void   log_warn(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void   log_err(const char *fmt, ...)  __attribute__((format(printf, 1, 2)));

/* Reads masked logs: prefers persistent app.log on disk (tail up to cap-1) so previous
 * sessions and crash traces survive restarts; falls back to in-memory ring buffer. */
size_t log_snapshot(char *dst, size_t cap);
void   log_clear(void);
