/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * PianoFastRpcCore.h: Pure-C, allocation-free Qualcomm FastRPC Reverse
 * Listener (remotectl / apps_std) protocol engine for SM8750 CDSP Root PD.
 */
#ifndef PIANO_FASTRPC_CORE_H
#define PIANO_FASTRPC_CORE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PIANO_FRPC_MAX_ARGS             8u
#define PIANO_FRPC_HANDLE_REMOTECTL     0u
#define PIANO_FRPC_HANDLE_INIT          1u
#define PIANO_FRPC_HANDLE_LISTENER      3u

#define PIANO_FRPC_LISTENER_INIT2       3u
#define PIANO_FRPC_LISTENER_NEXT2       4u
#define PIANO_FRPC_LISTENER_GET_INBUFS2 5u

#define PIANO_FRPC_AEE_SUCCESS          0u
#define PIANO_FRPC_AEE_EFAILED          1u
#define PIANO_FRPC_AEE_ENOMEMORY        2u
#define PIANO_FRPC_AEE_EUNSUPPORTED     0x14u
#define PIANO_FRPC_AEE_EBADPARM         0x10u
#define PIANO_FRPC_AEE_ENOENT           0x00000017u

static inline uint32_t piano_frpc_sc_method(uint32_t sc)  { return (sc >> 24) & 0x1Fu; }
static inline uint32_t piano_frpc_sc_inbufs(uint32_t sc)  { return (sc >> 16) & 0xFFu; }
static inline uint32_t piano_frpc_sc_outbufs(uint32_t sc) { return (sc >> 8)  & 0xFFu; }

typedef struct {
    const uint8_t *ptr;
    uint32_t len;
} PianoFrpcInBuf;

typedef struct {
    uint8_t *ptr;
    uint32_t len;
} PianoFrpcOutBuf;

typedef struct {
    uint64_t size;
    uint32_t mode;
    uint64_t ino;
} PianoFrpcStat;

typedef struct {
    void *ctx;
    int (*open_file)(void *ctx, const char *path, const char *mode);
    int (*close_file)(void *ctx, int fd);
    int (*read_file)(void *ctx, int fd, uint8_t *dst, uint32_t cap, uint32_t *out_read, int *out_eof);
    int (*write_file)(void *ctx, int fd, const uint8_t *src, uint32_t len, uint32_t *out_written);
    int (*seek_file)(void *ctx, int fd, int32_t offset, uint32_t whence);
    int (*tell_file)(void *ctx, int fd, int32_t *out_pos);
    int (*len_file)(void *ctx, int fd, uint64_t *out_len);
    int (*eof_file)(void *ctx, int fd, int *out_eof);
    int (*open_dir)(void *ctx, const char *path);
    int (*close_dir)(void *ctx, int dd);
    int (*read_dir)(void *ctx, int dd, char *out_name, uint32_t name_cap, uint32_t *out_ino, int *out_eof);
    int (*stat_path)(void *ctx, const char *path, PianoFrpcStat *out_st);
    int (*remove_path)(void *ctx, const char *path);
    int (*rename_path)(void *ctx, const char *old_path, const char *new_path);
    void (*log_call)(void *ctx, uint32_t handle, uint32_t method, uint32_t sc, const char *info, uint32_t aee_rc);
} PianoAppsStdOps;

int piano_frpc_decode_inbufs(uint32_t n_inbufs, const uint8_t *wire, uint32_t wire_len,
                             PianoFrpcInBuf *out_bufs, uint32_t max_bufs);

uint32_t piano_frpc_encode_outbufs(uint32_t n_outbufs, const PianoFrpcOutBuf *out_bufs,
                                   uint8_t *dst, uint32_t dst_cap);

uint32_t piano_frpc_dispatch_reverse(const PianoAppsStdOps *ops,
                                     uint32_t handle, uint32_t sc,
                                     const uint8_t *in_wire, uint32_t in_wire_len,
                                     uint8_t *out_wire, uint32_t out_wire_cap,
                                     uint32_t *out_wire_len);

#ifdef __cplusplus
}
#endif

#endif /* PIANO_FASTRPC_CORE_H */
