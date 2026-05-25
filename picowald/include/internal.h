/*
 * internal.h — daemon-internal interfaces (not exposed to library users).
 */
#ifndef PICOWALD_INTERNAL_H
#define PICOWALD_INTERNAL_H

#include <stdint.h>
#include "picowald.h"

/* Singleton hook used by daemon-only protocol code. */
void       picowald_set_singleton(picowal_t *h);
picowal_t *picowald_get_singleton(void);

/* UDP WAL listener — starts background thread, returns 0 on success. */
int  picowald_udp_wal_start(const char *bind_addr, uint16_t port);
void picowald_udp_wal_stop(void);

/* Admin HTTP server — small REST surface for inspection/health. */
int  picowald_admin_http_start(const char *bind_addr, uint16_t port);
void picowald_admin_http_stop(void);

/* One-shot CLI modes. Each returns a process exit code. */
int picowald_mode_check(const char *data_path);
int picowald_mode_repair(const char *data_path);
int picowald_mode_dump(const char *data_path, const char *pack);
int picowald_mode_backup(const char *data_path, const char *out_path);

#endif
