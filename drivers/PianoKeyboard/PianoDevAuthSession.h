/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* The keyboard cover's MiAuth session from the tablet's own devauth trusted application. One session drives QTEE through qtee_invoke:
 * the kernel's privileged client env (ROOT op 5 with a NULL credential), the RPMB listener (0x2000) and FILE_SERVICE listener (0x0a)
 * registered with their shared memory, the QSEECom-compatible app loader (service 122) loading devauth from a buffer, then the
 * Online V2 commands (0x2000/0x2007/0x2008/0x200a/0x2010) or offline fallback (0x2020). Plain C shared by the kernel and host tests;
 * the SMC, the shared memory and the storage belong to the caller.
 * Not re-entrant: the 4160-byte command buffers and listener caches are file-scope, so one session on one thread (the devauth thread). */
#ifndef PIANO_DEVAUTH_SESSION_H
#define PIANO_DEVAUTH_SESSION_H
#include <stdint.h>
#include "QcomTeeMsg.h"
#include "PianoRpmb.h"
#include "PianoQteeFs.h"

#ifdef __cplusplus
extern "C" {
#endif

#define PIANO_DEVAUTH_PRIMORDIAL 0x80000000u
#define PIANO_DEVAUTH_RPMB_CBO 0x80000001u
#define PIANO_DEVAUTH_RPMB_MEM 0x80000002u
#define PIANO_DEVAUTH_RPMB_MAP 0x80000003u
#define PIANO_DEVAUTH_MAP_END 0x80000100u
#define PIANO_DEVAUTH_PROBE_LISTENER 0x2fffu
#define PIANO_DEVAUTH_PROBE_CBO 0x80000101u
#define PIANO_DEVAUTH_PROBE_MEM 0x80000102u
#define PIANO_DEVAUTH_FS_CBO 0x80000201u
#define PIANO_DEVAUTH_FS_MEM 0x80000202u
#define PIANO_DEVAUTH_FS_MAP 0x80000203u
#define PIANO_DEVAUTH_FS_MAP_END 0x80000300u
#define PIANO_DEVAUTH_CLIENT_REGISTER_LISTENER 87u
#define PIANO_DEVAUTH_CLIENT_APP_LOADER 122u

#define PIANO_DEVAUTH_CMD_BLACK_UID_CHECK 0x2000u
#define PIANO_DEVAUTH_CMD_KEY_VERSION 0x2003u
#define PIANO_DEVAUTH_CMD_ONLINE_KEY_CHECK 0x2007u
#define PIANO_DEVAUTH_CMD_CHALLENGE_GET 0x2008u
#define PIANO_DEVAUTH_CMD_ONLINE_VERIFY 0x200au
#define PIANO_DEVAUTH_CMD_OFFLINE_VERIFY 0x200bu
#define PIANO_DEVAUTH_CMD_ONLINE_TOKEN 0x2010u
#define PIANO_DEVAUTH_CMD_OFFLINE_TOKEN 0x2020u
#define PIANO_DEVAUTH_OFFLINE_TOKEN PIANO_DEVAUTH_CMD_OFFLINE_TOKEN

#define PIANO_DEVAUTH_ERR_NOT_FOUND 0xaa00000cu
#define PIANO_DEVAUTH_FS_UNAVAILABLE 0xaa00000du
#define PIANO_DEVAUTH_ERR_EMPTY 0xaa000018u

enum piano_devauth_stage {DevauthNone, DevauthClientEnv, DevauthListener, DevauthLoaded, DevauthFailed};
struct piano_devauth {
    struct qtee_session qtee;                 /* in/out buffers, smc set by the caller; dispatch set by piano_devauth_init */
    struct piano_rpmb_storage storage;
    uint8_t *rpmb; uint32_t rpmb_size; uint64_t rpmb_pa;     /* the RPMB listener's shared memory (>= PIANO_RPMB_BUF_LEN) */
    struct piano_qtee_fs fs;                  /* in-memory FILE_SERVICE (0x0a) state; preloaded before piano_devauth_open */
    uint8_t *fs_buf; uint32_t fs_size; uint64_t fs_pa;       /* optional FILE_SERVICE shared memory (>= PIANO_FS_BUF_LEN) */
    void (*sleep_ms)(void *ctx, uint32_t ms);                /* primordial SLEEP / YIELD */
    uint32_t client_env, register_obj, loader, app;
    uint8_t stage;
    int32_t last_result; int last_scm;        /* what the failing step got */
    uint8_t failed_step;
    struct piano_rpmb_stats rpmb_stats;
    uint32_t tokens, token_failures;
    uint32_t last_cmd, last_ta_status, last_ta_word1, last_rsp_size, empty_tokens;
    uint32_t last_verify_status, last_check_status;
    uint8_t last_tok_nz, last_tail_nz;
    uint32_t next_map;                        /* the next RPMB mapping object id */
    uint32_t next_fs_map;                     /* the next FILE_SERVICE mapping object id */
    uint32_t map_refusals;                    /* MAP_REGION answers refused because the mapping ids ran out */
    uint8_t probe_tried; int32_t probe_result; int probe_scm;
    uint8_t listener_preexisting;
    uint8_t fs_registered, fs_preexisting;
    int32_t fs_reg_result;
    uint32_t keyver_status;
    char keyver[12];
    uint8_t offline_key_present;
};

void piano_devauth_init(struct piano_devauth *d);
int piano_devauth_open(struct piano_devauth *d);
int piano_devauth_retry_register(struct piano_devauth *d);
int piano_devauth_bypass_listener(struct piano_devauth *d);
int piano_devauth_register_fs(struct piano_devauth *d);
int piano_devauth_load(struct piano_devauth *d, const uint8_t *elf, uint32_t size);
int piano_devauth_probe_key_version(struct piano_devauth *d);
int piano_devauth_prepare_online(struct piano_devauth *d, const uint8_t uid[16], uint8_t host_challenge[16]);
int piano_devauth_online_token(struct piano_devauth *d, const uint8_t uid[16], const uint8_t host_challenge[16],
                               const uint8_t kbd_token[16], const uint8_t kbd_challenge[16], uint8_t host_token[16]);
int piano_devauth_token(struct piano_devauth *d, const uint8_t uid[16], const uint8_t challenge[16], uint8_t token[16]);
void piano_devauth_request(const uint8_t uid[16], const uint8_t challenge[16], uint8_t req[128]);

#ifdef __cplusplus
}
#endif
#endif
