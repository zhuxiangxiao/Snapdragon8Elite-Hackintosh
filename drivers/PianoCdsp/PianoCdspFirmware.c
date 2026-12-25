/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * PianoCdspFirmware.c: SM8750 CDSP firmware loader (read-only).
 *   - "modem:NAME": reads split NAME.mdt/.b00 + NAME.bNN directly from modem_a/b
 *     FAT volume via NativeUfs (never commits or stages firmware in the kext).
 *   - any other path: read-only VFS open for /var/run/piano-cdsp/dsp and /usr/local/lib/dsp.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/vnode.h>
#include <sys/uio.h>
#include <sys/fcntl.h>
#include <sys/kauth.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include "FatVolume.h"
#include "QcomMdt.h"
#include "PianoCdspFirmware.h"

extern int native_ufs_part_find(const char *name, uint32_t *lun, uint64_t *first, uint64_t *blocks);
extern int native_ufs_part_read(uint32_t lun, uint64_t lba, uint32_t blocks, void *dst);

struct cdsp_partition {
    uint32_t lun;
    uint64_t first;
    uint64_t cached;
    uint8_t  block[4096];
};

static struct cdsp_partition *gCdspPart __attribute__((unused));
static FatVolume *gCdspVolume;
static IOLock *gCdspPartLock;

static IOLock *cdspEnsurePartLock(void)
{
    IOLock *lk = __atomic_load_n(&gCdspPartLock, __ATOMIC_ACQUIRE);
    if (lk) return lk;
    IOLock *fresh = IOLockAlloc();
    if (!fresh) return NULL;
    IOLock *expected = NULL;
    if (__atomic_compare_exchange_n(&gCdspPartLock, &expected, fresh,
                                    false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        return fresh;
    }
    IOLockFree(fresh);
    return expected;
}

static int cdspPathAllowed(const char *path)
{
    static const char kPfxRun[] = "/var/run/piano-cdsp/dsp/";
    static const char kPfxLib[] = "/usr/local/lib/dsp/";
    if (!path) return 0;
    size_t len = 0;
    while (len < 512 && path[len] != '\0') {
        if ((unsigned char)path[len] < 0x20u) return 0;
        ++len;
    }
    if (len == 0 || len >= 512) return 0;
    size_t pfx = 0;
    if (!strncmp(path, kPfxRun, sizeof(kPfxRun) - 1)) {
        pfx = sizeof(kPfxRun) - 1;
    } else if (!strncmp(path, kPfxLib, sizeof(kPfxLib) - 1)) {
        pfx = sizeof(kPfxLib) - 1;
    } else {
        return 0;
    }
    const char *p = path + pfx;
    if (*p == '\0') return 0;
    int segStart = 1;
    while (*p) {
        if (*p == '/') {
            if (segStart) return 0; /* reject "//" */
            segStart = 1;
            ++p;
            continue;
        }
        if (segStart && p[0] == '.' && p[1] == '.' && (p[2] == '/' || p[2] == '\0')) {
            return 0; /* reject ".." component */
        }
        segStart = 0;
        ++p;
    }
    return 1;
}

static int cdspPartitionRead(void *context, uint64_t offset, void *to, size_t length)
{
    struct cdsp_partition *p = context;
    uint8_t *out = to;
    while (length) {
        const uint64_t lba = offset / 4096;
        const size_t within = (size_t)(offset % 4096);
        if (!within && length >= 4096) {
            const uint32_t n = length / 4096 > 256 ? 256 : (uint32_t)(length / 4096);
            if (!native_ufs_part_read(p->lun, p->first + lba, n, out)) return EIO;
            out += (size_t)n * 4096;
            offset += (uint64_t)n * 4096;
            length -= (size_t)n * 4096;
            continue;
        }
        if (p->cached != lba) {
            p->cached = UINT64_MAX;
            if (!native_ufs_part_read(p->lun, p->first + lba, 1, p->block)) return EIO;
            p->cached = lba;
        }
        const size_t take = 4096 - within < length ? 4096 - within : length;
        memcpy(out, p->block + within, take);
        out += take;
        offset += take;
        length -= take;
    }
    return 0;
}

static int cdspMountPartition(void)
{
    static const char *const names[] = {"modem_a", "modem_b"};
    if (gCdspVolume) return 0;
    struct cdsp_partition *p = IOMallocType(struct cdsp_partition);
    FatVolume *v = IOMallocType(FatVolume);
    int rc = ENOENT;
    for (unsigned i = 0; i < 2 && rc; ++i) {
        uint64_t blocks = 0;
        if (!native_ufs_part_find(names[i], &p->lun, &p->first, &blocks)) {
            rc = ENXIO;
            continue;
        }
        p->cached = UINT64_MAX;
        rc = fat_mount(v, blocks * 4096, cdspPartitionRead, p) ? EFTYPE : 0;
        if (!rc) {
            IOLog("PianoCdsp: firmware partition %s (LUN %u, %llu blocks of 4 KiB)\n",
                  names[i], p->lun, (unsigned long long)blocks);
        }
    }
    if (rc) {
        IOFreeType(p, struct cdsp_partition);
        IOFreeType(v, FatVolume);
        return rc;
    }
    gCdspPart = p;
    gCdspVolume = v;
    return 0;
}

struct cdsp_modem_image {
    QcomMdtSplit split;
    FatFile piece[QCOM_MDT_MAX_SEGMENTS];
};

static int cdspPieceRead(void *context, unsigned piece, uint64_t offset, void *to, size_t length)
{
    struct cdsp_modem_image *m = context;
    IOLock *lk = cdspEnsurePartLock();
    if (!lk) return EIO;
    IOLockLock(lk);
    const int rc = gCdspVolume ? fat_read(gCdspVolume, &m->piece[piece], offset, to, length) : EIO;
    IOLockUnlock(lk);
    return rc;
}

static int cdspOpenModem(const char *name, struct cdsp_modem_image **image, uint64_t *size)
{
    char path[64];
    IOLock *lk = cdspEnsurePartLock();
    if (!lk) return ENOMEM;
    struct cdsp_modem_image *m = IOMallocType(struct cdsp_modem_image);
    if (!m) return ENOMEM;
    FatFile headers;
    uint8_t *copy = NULL;
    uint32_t bytes = 0;

    IOLockLock(lk);
    int rc = cdspMountPartition();
    if (!rc) {
        snprintf(path, sizeof path, "image/%s.b00", name);
        rc = fat_open(gCdspVolume, path, &headers);
        if (rc == FatNotFound) {
            snprintf(path, sizeof path, "image/%s.mdt", name);
            rc = fat_open(gCdspVolume, path, &headers);
        }
        if (rc == FatNotFound) rc = ENOENT;
        else if (rc) rc = EIO;
        else if (headers.size < 52 || headers.size > 1024 * 1024) rc = EFTYPE;
    }
    if (!rc) {
        bytes = headers.size > 64 * 1024 ? 64 * 1024 : headers.size;
        copy = IOMallocData(bytes);
        if (!copy) rc = ENOMEM;
    }
    if (!rc && fat_read(gCdspVolume, &headers, 0, copy, bytes)) rc = EIO;
    if (!rc && qcom_mdt_split(&m->split, copy, bytes)) rc = EFTYPE;
    if (copy) IOFreeData(copy, bytes);
    for (unsigned i = 0; !rc && i < m->split.count; ++i) {
        if (!m->split.piece[i].size) continue;
        if (i == 0) {
            m->piece[0] = headers;
            continue;
        }
        snprintf(path, sizeof path, "image/%s.b%02u", name, i);
        if (fat_open(gCdspVolume, path, &m->piece[i])) rc = ENOENT;
        else if (m->piece[i].size < m->split.piece[i].size) rc = EFTYPE;
    }
    IOLockUnlock(lk);

    if (rc) {
        IOFreeType(m, struct cdsp_modem_image);
        return rc;
    }
    *image = m;
    *size = m->split.size;
    return 0;
}

struct piano_cdsp_fw {
    vnode_t vnode;
    struct cdsp_modem_image *modem;
};

int piano_cdsp_fw_open(const char *path, void **handle, uint64_t *size)
{
    if (!path || !handle || !size) return EINVAL;
    struct piano_cdsp_fw *fw = IOMallocType(struct piano_cdsp_fw);
    if (!fw) return ENOMEM;
    int error;
    if (!strncmp(path, "modem:", 6)) {
        error = cdspOpenModem(path + 6, &fw->modem, size);
    } else if (!cdspPathAllowed(path)) {
        error = EACCES;
    } else {
        vfs_context_t ctx = vfs_context_kernel();
        struct vnode_attr va;
        error = vnode_open(path, FREAD | O_NOFOLLOW, 0, 0, &fw->vnode, ctx);
        if (!error && !vnode_isreg(fw->vnode)) {
            vnode_close(fw->vnode, FREAD, ctx);
            fw->vnode = NULLVP;
            error = EFTYPE;
        }
        if (!error) {
            VATTR_INIT(&va);
            VATTR_WANTED(&va, va_data_size);
            if ((error = vnode_getattr(fw->vnode, &va, ctx)) || !VATTR_IS_SUPPORTED(&va, va_data_size) || !va.va_data_size) {
                vnode_close(fw->vnode, FREAD, ctx);
                fw->vnode = NULLVP;
                if (!error) error = EFTYPE;
            } else {
                *size = va.va_data_size;
            }
        }
    }
    if (error) {
        IOFreeType(fw, struct piano_cdsp_fw);
        return error;
    }
    *handle = fw;
    return 0;
}

int piano_cdsp_fw_read(void *handle, uint64_t offset, void *to, size_t length)
{
    struct piano_cdsp_fw *fw = handle;
    if (fw->modem) return qcom_mdt_split_read(&fw->modem->split, cdspPieceRead, fw->modem, offset, to, length) ? EIO : 0;
    vfs_context_t ctx = vfs_context_kernel();
    uint8_t *out = (uint8_t *)to;
    while (length) {
        const int want = length > (1u << 30) ? (1 << 30) : (int)length;
        if (offset > (uint64_t)INT64_MAX || (uint64_t)want > (uint64_t)INT64_MAX - offset)
            return EINVAL;
        int resid = want;
        const int error = vn_rdwr(UIO_READ, fw->vnode, (caddr_t)out, want, (off_t)offset, UIO_SYSSPACE, IO_NOAUTH,
                                  vfs_context_ucred(ctx), &resid, vfs_context_proc(ctx));
        if (error) return error;
        if (resid == want) return EIO;
        out += want - resid;
        offset += (uint64_t)(want - resid);
        length -= (size_t)(want - resid);
    }
    return 0;
}

void piano_cdsp_fw_close(void *handle)
{
    struct piano_cdsp_fw *fw = handle;
    if (!fw) return;
    if (fw->modem) IOFreeType(fw->modem, struct cdsp_modem_image);
    if (fw->vnode) vnode_close(fw->vnode, FREAD, vfs_context_kernel());
    IOFreeType(fw, struct piano_cdsp_fw);
}
