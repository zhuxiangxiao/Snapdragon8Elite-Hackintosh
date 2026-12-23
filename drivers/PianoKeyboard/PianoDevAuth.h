// SPDX-License-Identifier: BSD-2-Clause-Patent
// Asynchronous SM8750 QTEE Trusted Application client for Xiaomi keyboard MiAuth (Online V2 40000002 + Offline 00000002).
#ifndef PIANO_DEVAUTH_H
#define PIANO_DEVAUTH_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

void piano_devauth_start(void);
bool piano_devauth_ready(void);
bool piano_devauth_online_ready(void);
bool piano_devauth_offline_ready(void);
bool piano_devauth_submit_prepare_online(uint32_t gen, const uint8_t uid[16],
                                         void (*done)(void *ctx, uint32_t gen, int status, const uint8_t host_challenge[16]),
                                         void *ctx);
bool piano_devauth_submit_online(uint32_t gen, const uint8_t uid[16], const uint8_t host_challenge[16],
                                 const uint8_t kbd_token[16], const uint8_t kbd_challenge[16],
                                 void (*done)(void *ctx, uint32_t gen, int status, const uint8_t host_token[16]),
                                 void *ctx);
bool piano_devauth_submit(uint32_t gen, const uint8_t uid[16], const uint8_t challenge[16],
                          void (*done)(void *ctx, uint32_t gen, int status, const uint8_t token[16]), void *ctx);

/* Read-only BSD VFS helper implemented in PianoDevAuthVfs.c (compiled against BSD kernel headers). */
int piano_devauth_vfs_read(const char *path, uint8_t **out, size_t *out_size, size_t max_bytes);

#ifdef __cplusplus
}
#endif
#endif
