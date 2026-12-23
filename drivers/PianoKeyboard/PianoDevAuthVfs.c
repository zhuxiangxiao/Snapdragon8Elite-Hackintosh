// SPDX-License-Identifier: BSD-2-Clause-Patent
// BSD VFS read-only helper for loading devauth.mbn from mounted volumes when present.
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/vnode.h>
#include <sys/uio.h>
#include <sys/fcntl.h>
#include <sys/kauth.h>
#include <sys/errno.h>
#include <IOKit/IOLib.h>
#include "PianoDevAuth.h"

int piano_devauth_vfs_read(const char *path, uint8_t **out, size_t *out_size, size_t max_bytes)
{
    if (!path || !out || !out_size || !max_bytes) return EINVAL;
    *out = NULL;
    *out_size = 0;

    vfs_context_t ctx = vfs_context_kernel();
    vnode_t vp = NULLVP;
    int error = vnode_open(path, FREAD, 0, 0, &vp, ctx);
    if (error) return error;

    struct vnode_attr va;
    VATTR_INIT(&va);
    VATTR_WANTED(&va, va_data_size);
    error = vnode_getattr(vp, &va, ctx);
    if (error || !VATTR_IS_SUPPORTED(&va, va_data_size)) {
        vnode_close(vp, FREAD, ctx);
        return error ? error : EFTYPE;
    }
    if (va.va_data_size == 0 || va.va_data_size > max_bytes) {
        vnode_close(vp, FREAD, ctx);
        return EFTYPE;
    }

    const size_t total = (size_t)va.va_data_size;
    uint8_t *buf = (uint8_t *)IOMallocData((vm_size_t)total);
    if (!buf) {
        vnode_close(vp, FREAD, ctx);
        return ENOMEM;
    }

    size_t off = 0;
    while (off < total) {
        const size_t rem = total - off;
        const int want = rem > (1u << 20) ? (int)(1u << 20) : (int)rem;
        int resid = want;
        error = vn_rdwr(UIO_READ, vp, (caddr_t)(buf + off), want, (off_t)off, UIO_SYSSPACE, IO_NOAUTH,
                        vfs_context_ucred(ctx), &resid, vfs_context_proc(ctx));
        if (error) break;
        if (resid < 0 || resid >= want) {
            error = EIO;
            break;
        }
        off += (size_t)(want - resid);
    }

    vnode_close(vp, FREAD, ctx);
    if (error) {
        IOFreeData(buf, (vm_size_t)total);
        return error;
    }
    *out = buf;
    *out_size = total;
    return 0;
}
