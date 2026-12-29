#pragma once

#include <stddef.h>

void   log_init(const char *data_dir);
void   log_close(void);
void   log_info(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void   log_warn(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void   log_err(const char *fmt, ...)  __attribute__((format(printf, 1, 2)));

/* Copies the masked in-memory log ring buffer into dst (null-terminated). Returns bytes written. */
size_t log_snapshot(char *dst, size_t cap);
void   log_clear(void);
