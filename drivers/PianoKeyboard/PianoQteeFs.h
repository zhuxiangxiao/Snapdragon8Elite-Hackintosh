/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* QTEE FILE_SERVICE (0x0a) listener command dispatcher backed by an immutable preload from UFS persist and an
 * in-memory overlay (writes stay in RAM and never touch physical storage). Pure C shared by the kernel and host tests. */
#ifndef PIANO_QTEE_FS_H
#define PIANO_QTEE_FS_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PIANO_FS_LISTENER 0x0au
#define PIANO_FS_BUF_LEN 24576u       /* 24 KiB page-aligned (>= TZ_MAX_BUF_LEN 20040 and FILE_SERVICE_BUF_LEN 20480) */
#define PIANO_FS_MAX_NAME 256u        /* TZ_CM_MAX_NAME_LEN */
#define PIANO_FS_MAX_DATA 20000u      /* TZ_CM_MAX_DATA_LEN */
#define PIANO_FS_MAX_FILES 16u
#define PIANO_FS_MAX_FILE_BYTES 4096u
#define PIANO_FS_MAX_FDS 8u
#define PIANO_FS_ENTRY_NAME 128u

#define PIANO_FS_ONLINE_V2_FILE "34303030303030325f646576617574685f6f6e6c696e65446572697665645f6b6579"

enum piano_fs_cmd {
    PianoFsOpen = 0x202u,
    PianoFsCreat = 0x206u,
    PianoFsRead = 0x207u,
    PianoFsWrite = 0x208u,
    PianoFsClose = 0x209u,
    PianoFsLseek = 0x20au,
    PianoFsUnlink = 0x20cu,
    PianoFsFstat = 0x20eu,
    PianoFsLstat = 0x20fu,
    PianoFsMkdir = 0x210u,
    PianoFsTestdir = 0x211u,
    PianoFsRemove = 0x213u,
    PianoFsChownChmod = 0x214u,
    PianoFsSync = 0x216u,
    PianoFsRename = 0x217u,
    PianoFsGetErrno = 0x21cu,
    PianoFsEnd = 0x21du,
};

struct piano_qtee_fs_entry {
    char name[PIANO_FS_ENTRY_NAME];
    uint8_t data[PIANO_FS_MAX_FILE_BYTES];
    uint32_t size;
    uint8_t used;
};

struct piano_qtee_fs_fd {
    uint32_t file_idx;
    uint32_t pos;
    int32_t flags;
    uint8_t open;
};

struct piano_qtee_fs_stats {
    uint32_t opens, fstats, reads, writes, closes, unlinks, others, errors;
    uint32_t last_cmd;
    int32_t last_ret;
    uint32_t preloaded_files;
    uint32_t online_v2_bytes;
};

struct piano_qtee_fs {
    struct piano_qtee_fs_entry files[PIANO_FS_MAX_FILES];
    struct piano_qtee_fs_fd fds[PIANO_FS_MAX_FDS];
    int32_t last_errno;
    struct piano_qtee_fs_stats stats;
};

void piano_qtee_fs_init(struct piano_qtee_fs *fs);
/* Preloads or replaces a file in the in-memory devauth directory. Returns 0 on success or -22/-28 on invalid input/capacity. */
int piano_qtee_fs_preload(struct piano_qtee_fs *fs, const char *basename, const uint8_t *data, uint32_t size);
/* Dispatches one QTEE FILE_SERVICE (0x0a) in-place request in buf[0..len). Returns 0 when a response was written or -1 on bad args. */
int piano_qtee_fs_dispatch(struct piano_qtee_fs *fs, uint8_t *buf, uint32_t len);

#ifdef __cplusplus
}
#endif
#endif
