/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* QTEE FILE_SERVICE (0x0a) listener dispatcher (Qualcomm minkipc libfsservice/fs/fs_msg.h wire layout). */
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "PianoQteeFs.h"

/* Linux ARM64 errno and open(2) flag constants used by devauth.mdt. */
#define FS_ENOENT 2
#define FS_EBADF 9
#define FS_EEXIST 17
#define FS_EINVAL 22
#define FS_EMFILE 24
#define FS_ENOSPC 28

#define FS_O_ACCMODE 0x3
#define FS_O_WRONLY 0x1
#define FS_O_RDWR 0x2
#define FS_O_CREAT 0x40
#define FS_O_EXCL 0x80
#define FS_O_TRUNC 0x200
#define FS_O_APPEND 0x400

#define FS_SEEK_SET 0
#define FS_SEEK_CUR 1
#define FS_SEEK_END 2

#define FS_STAT_BYTES 96u
#define FS_STAT_RSP_BYTES (4u + FS_STAT_BYTES + 4u)
#define FS_READ_RSP_BYTES (4u + PIANO_FS_MAX_DATA + 4u)
#define FS_WRITE_REQ_BYTES (4u + 4u + PIANO_FS_MAX_DATA + 4u)

static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static int32_t sle32(const uint8_t *p)
{
    return (int32_t)le32(p);
}

static void put_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static void put_le64(uint8_t *p, uint64_t v)
{
    for (unsigned i = 0; i < 8; ++i) p[i] = (uint8_t)(v >> (8u * i));
}

static int copy_cstr(const uint8_t *src, size_t max_in, char *dst, size_t dst_cap)
{
    size_t n = 0;
    while (n < max_in && src[n] != 0) ++n;
    if (n == max_in || n >= dst_cap) return -1;
    memcpy(dst, src, n);
    dst[n] = '\0';
    return 0;
}

static int valid_basename(const char *name)
{
    if (!name || !name[0]) return 0;
    size_t n = 0;
    while (name[n]) {
        if (name[n] == '/') return 0;
        if (n + 1 >= PIANO_FS_ENTRY_NAME) return 0;
        ++n;
    }
    if ((n == 1 && name[0] == '.') || (n == 2 && name[0] == '.' && name[1] == '.')) return 0;
    return 1;
}

/* Normalizes /mnt/vendor/persist/data/devauth/<name> or /persist/data/devauth/<name>.
 * Returns 1 for file (<out> filled), 2 for the devauth directory itself, or -1 if outside devauth / invalid. */
static int normalize_devauth_path(const char *raw, char out[PIANO_FS_ENTRY_NAME])
{
    static const char *const kPrefixes[] = {
        "/mnt/vendor/persist/data/devauth",
        "/persist/data/devauth",
        "/mnt/vendor/persist/data",
        "/persist/data",
    };
    if (!raw || !raw[0]) return -1;
    for (unsigned i = 0; i < sizeof(kPrefixes) / sizeof(kPrefixes[0]); ++i) {
        const char *pfx = kPrefixes[i];
        size_t plen = strlen(pfx);
        if (strncmp(raw, pfx, plen) != 0) continue;
        if (raw[plen] == '\0' || (raw[plen] == '/' && raw[plen + 1] == '\0')) return 2;
        if (raw[plen] != '/') continue;
        const char *rest = raw + plen + 1;
        while (*rest == '/') ++rest;
        if (!*rest) return 2;
        if (i >= 2) {
            if (strcmp(rest, "devauth") == 0) return 2;
            if (strncmp(rest, "devauth/", 8) != 0) return -1;
            rest += 8;
            while (*rest == '/') ++rest;
            if (!*rest) return 2;
        }
        if (!valid_basename(rest)) return -1;
        size_t rlen = strlen(rest);
        if (rlen >= PIANO_FS_ENTRY_NAME) return -1;
        memcpy(out, rest, rlen + 1u);
        return 1;
    }
    return -1;
}

static int find_file(const struct piano_qtee_fs *fs, const char *name)
{
    for (unsigned i = 0; i < PIANO_FS_MAX_FILES; ++i) {
        if (fs->files[i].used && strcmp(fs->files[i].name, name) == 0) return (int)i;
    }
    return -1;
}

static int alloc_file(struct piano_qtee_fs *fs, const char *name)
{
    for (unsigned i = 0; i < PIANO_FS_MAX_FILES; ++i) {
        if (!fs->files[i].used) {
            size_t len = strlen(name);
            if (len >= PIANO_FS_ENTRY_NAME) return -1;
            memset(&fs->files[i], 0, sizeof(fs->files[i]));
            memcpy(fs->files[i].name, name, len + 1u);
            fs->files[i].used = 1;
            return (int)i;
        }
    }
    return -1;
}

static void write_stat_buf(uint8_t *st, uint32_t mode, uint64_t size, uint64_t ino)
{
    memset(st, 0, FS_STAT_BYTES);
    put_le32(st + 16, mode);
    put_le32(st + 20, 1u);
    put_le64(st + 44, size);
    put_le32(st + 52, 4096u);
    put_le64(st + 56, (size + 511ull) / 512ull);
    put_le64(st + 88, ino);
}

static int32_t open_impl(struct piano_qtee_fs *fs, const char *raw_path, int32_t flags)
{
    char base[PIANO_FS_ENTRY_NAME];
    if (normalize_devauth_path(raw_path, base) != 1) {
        fs->last_errno = FS_ENOENT;
        return -1;
    }
    int idx = find_file(fs, base);
    if (idx >= 0 && (flags & FS_O_CREAT) && (flags & FS_O_EXCL)) {
        fs->last_errno = FS_EEXIST;
        return -1;
    }
    if (idx < 0) {
        if (!(flags & FS_O_CREAT)) {
            fs->last_errno = FS_ENOENT;
            return -1;
        }
        idx = alloc_file(fs, base);
        if (idx < 0) {
            fs->last_errno = FS_ENOSPC;
            return -1;
        }
    } else if (flags & FS_O_TRUNC) {
        fs->files[idx].size = 0;
        memset(fs->files[idx].data, 0, sizeof(fs->files[idx].data));
    }
    for (unsigned slot = 0; slot < PIANO_FS_MAX_FDS; ++slot) {
        if (!fs->fds[slot].open) {
            fs->fds[slot].file_idx = (uint32_t)idx;
            fs->fds[slot].pos = (flags & FS_O_APPEND) ? fs->files[idx].size : 0u;
            fs->fds[slot].flags = flags;
            fs->fds[slot].open = 1;
            return (int32_t)(slot + 3u);
        }
    }
    fs->last_errno = FS_EMFILE;
    return -1;
}

static struct piano_qtee_fs_fd *lookup_fd(struct piano_qtee_fs *fs, int32_t fd)
{
    if (fd < 3 || (uint32_t)(fd - 3) >= PIANO_FS_MAX_FDS) return NULL;
    struct piano_qtee_fs_fd *slot = &fs->fds[(uint32_t)(fd - 3)];
    if (!slot->open || slot->file_idx >= PIANO_FS_MAX_FILES || !fs->files[slot->file_idx].used) return NULL;
    return slot;
}

static int32_t finish_ret(struct piano_qtee_fs *fs, uint8_t *buf, uint32_t cmd, int32_t ret)
{
    put_le32(buf, cmd);
    put_le32(buf + 4, (uint32_t)ret);
    fs->stats.last_ret = ret;
    if (ret < 0) ++fs->stats.errors;
    return 0;
}

void piano_qtee_fs_init(struct piano_qtee_fs *fs)
{
    if (!fs) return;
    memset(fs, 0, sizeof(*fs));
}

int piano_qtee_fs_preload(struct piano_qtee_fs *fs, const char *basename, const uint8_t *data, uint32_t size)
{
    if (!fs || !valid_basename(basename) || (size && !data)) return -22;
    if (size > PIANO_FS_MAX_FILE_BYTES) return -28;
    int idx = find_file(fs, basename);
    int is_new = (idx < 0);
    if (is_new) {
        idx = alloc_file(fs, basename);
        if (idx < 0) return -28;
    }
    memset(fs->files[idx].data, 0, sizeof(fs->files[idx].data));
    if (size) memcpy(fs->files[idx].data, data, size);
    fs->files[idx].size = size;
    if (is_new) ++fs->stats.preloaded_files;
    if (strcmp(basename, PIANO_FS_ONLINE_V2_FILE) == 0) fs->stats.online_v2_bytes = size;
    return 0;
}

int piano_qtee_fs_dispatch(struct piano_qtee_fs *fs, uint8_t *buf, uint32_t len)
{
    if (!fs || !buf || len < 8u) return -1;
    uint32_t cmd = le32(buf);
    fs->stats.last_cmd = cmd;

    switch (cmd) {
    case PianoFsOpen: {
        ++fs->stats.opens;
        if (len < 4u + PIANO_FS_MAX_NAME + 4u) return finish_ret(fs, buf, cmd, -1);
        char path[PIANO_FS_MAX_NAME];
        if (copy_cstr(buf + 4, PIANO_FS_MAX_NAME, path, sizeof(path)) != 0) {
            fs->last_errno = FS_EINVAL;
            return finish_ret(fs, buf, cmd, -1);
        }
        int32_t flags = sle32(buf + 4u + PIANO_FS_MAX_NAME);
        return finish_ret(fs, buf, cmd, open_impl(fs, path, flags));
    }
    case PianoFsCreat: {
        ++fs->stats.opens;
        if (len < 4u + PIANO_FS_MAX_NAME + 4u) return finish_ret(fs, buf, cmd, -1);
        char path[PIANO_FS_MAX_NAME];
        if (copy_cstr(buf + 4, PIANO_FS_MAX_NAME, path, sizeof(path)) != 0) {
            fs->last_errno = FS_EINVAL;
            return finish_ret(fs, buf, cmd, -1);
        }
        return finish_ret(fs, buf, cmd, open_impl(fs, path, FS_O_CREAT | FS_O_WRONLY | FS_O_TRUNC));
    }
    case PianoFsRead: {
        ++fs->stats.reads;
        if (len < FS_READ_RSP_BYTES) return -1;
        int32_t fd = sle32(buf + 4);
        uint32_t count = le32(buf + 8);
        if (count > PIANO_FS_MAX_DATA) count = PIANO_FS_MAX_DATA;
        struct piano_qtee_fs_fd *slot = lookup_fd(fs, fd);
        int32_t ret = -1;
        if (!slot) {
            fs->last_errno = FS_EBADF;
            ++fs->stats.errors;
        } else {
            struct piano_qtee_fs_entry *e = &fs->files[slot->file_idx];
            uint32_t avail = slot->pos < e->size ? (e->size - slot->pos) : 0u;
            uint32_t take = count < avail ? count : avail;
            if (take) memcpy(buf + 4, e->data + slot->pos, take);
            slot->pos += take;
            ret = (int32_t)take;
        }
        put_le32(buf, cmd);
        put_le32(buf + 4u + PIANO_FS_MAX_DATA, (uint32_t)ret);
        fs->stats.last_ret = ret;
        return 0;
    }
    case PianoFsWrite: {
        ++fs->stats.writes;
        if (len < FS_WRITE_REQ_BYTES) return finish_ret(fs, buf, cmd, -1);
        int32_t fd = sle32(buf + 4);
        uint32_t count = le32(buf + 8u + PIANO_FS_MAX_DATA);
        if (count > PIANO_FS_MAX_DATA) count = PIANO_FS_MAX_DATA;
        struct piano_qtee_fs_fd *slot = lookup_fd(fs, fd);
        if (!slot) {
            fs->last_errno = FS_EBADF;
            return finish_ret(fs, buf, cmd, -1);
        }
        if ((slot->flags & FS_O_ACCMODE) == 0 && (slot->flags & FS_O_WRONLY) == 0 && (slot->flags & FS_O_RDWR) == 0) {
            /* Open flags 0 (O_RDONLY) without write access */
            fs->last_errno = FS_EBADF;
            return finish_ret(fs, buf, cmd, -1);
        }
        struct piano_qtee_fs_entry *e = &fs->files[slot->file_idx];
        if (slot->pos > PIANO_FS_MAX_FILE_BYTES || count > PIANO_FS_MAX_FILE_BYTES - slot->pos) {
            fs->last_errno = FS_ENOSPC;
            return finish_ret(fs, buf, cmd, -1);
        }
        if (count) memmove(e->data + slot->pos, buf + 8, count);
        slot->pos += count;
        if (slot->pos > e->size) e->size = slot->pos;
        if (strcmp(e->name, PIANO_FS_ONLINE_V2_FILE) == 0) fs->stats.online_v2_bytes = e->size;
        return finish_ret(fs, buf, cmd, (int32_t)count);
    }
    case PianoFsClose: {
        ++fs->stats.closes;
        int32_t fd = sle32(buf + 4);
        struct piano_qtee_fs_fd *slot = lookup_fd(fs, fd);
        if (!slot) {
            fs->last_errno = FS_EBADF;
            return finish_ret(fs, buf, cmd, -1);
        }
        memset(slot, 0, sizeof(*slot));
        return finish_ret(fs, buf, cmd, 0);
    }
    case PianoFsLseek: {
        ++fs->stats.others;
        if (len < 16u) return finish_ret(fs, buf, cmd, -1);
        int32_t fd = sle32(buf + 4);
        int32_t offset = sle32(buf + 8);
        int32_t whence = sle32(buf + 12);
        struct piano_qtee_fs_fd *slot = lookup_fd(fs, fd);
        if (!slot) {
            fs->last_errno = FS_EBADF;
            return finish_ret(fs, buf, cmd, -1);
        }
        int64_t base = 0;
        if (whence == FS_SEEK_SET) base = 0;
        else if (whence == FS_SEEK_CUR) base = (int64_t)slot->pos;
        else if (whence == FS_SEEK_END) base = (int64_t)fs->files[slot->file_idx].size;
        else {
            fs->last_errno = FS_EINVAL;
            return finish_ret(fs, buf, cmd, -1);
        }
        int64_t next = base + (int64_t)offset;
        if (next < 0 || next > (int64_t)PIANO_FS_MAX_FILE_BYTES) {
            fs->last_errno = FS_EINVAL;
            return finish_ret(fs, buf, cmd, -1);
        }
        slot->pos = (uint32_t)next;
        return finish_ret(fs, buf, cmd, (int32_t)slot->pos);
    }
    case PianoFsFstat: {
        ++fs->stats.fstats;
        if (len < FS_STAT_RSP_BYTES) return -1;
        int32_t fd = sle32(buf + 4);
        struct piano_qtee_fs_fd *slot = lookup_fd(fs, fd);
        int32_t ret = 0;
        if (!slot) {
            memset(buf + 4, 0, FS_STAT_BYTES);
            fs->last_errno = FS_EBADF;
            ret = -1;
            ++fs->stats.errors;
        } else {
            const struct piano_qtee_fs_entry *e = &fs->files[slot->file_idx];
            write_stat_buf(buf + 4, 0100600u, (uint64_t)e->size, (uint64_t)(slot->file_idx + 1u));
        }
        put_le32(buf, cmd);
        put_le32(buf + 4u + FS_STAT_BYTES, (uint32_t)ret);
        fs->stats.last_ret = ret;
        return 0;
    }
    case PianoFsLstat: {
        ++fs->stats.fstats;
        if (len < 4u + PIANO_FS_MAX_NAME || len < FS_STAT_RSP_BYTES) return -1;
        char path[PIANO_FS_MAX_NAME];
        char base[PIANO_FS_ENTRY_NAME];
        int32_t ret = -1;
        if (copy_cstr(buf + 4, PIANO_FS_MAX_NAME, path, sizeof(path)) != 0) {
            memset(buf + 4, 0, FS_STAT_BYTES);
            fs->last_errno = FS_EINVAL;
            ++fs->stats.errors;
        } else {
            int kind = normalize_devauth_path(path, base);
            if (kind == 2) {
                write_stat_buf(buf + 4, 0040700u, 4096ull, 1ull);
                ret = 0;
            } else if (kind == 1) {
                int idx = find_file(fs, base);
                if (idx >= 0) {
                    write_stat_buf(buf + 4, 0100600u, (uint64_t)fs->files[idx].size, (uint64_t)(idx + 1));
                    ret = 0;
                } else {
                    memset(buf + 4, 0, FS_STAT_BYTES);
                    fs->last_errno = FS_ENOENT;
                    ++fs->stats.errors;
                }
            } else {
                memset(buf + 4, 0, FS_STAT_BYTES);
                fs->last_errno = FS_ENOENT;
                ++fs->stats.errors;
            }
        }
        put_le32(buf, cmd);
        put_le32(buf + 4u + FS_STAT_BYTES, (uint32_t)ret);
        fs->stats.last_ret = ret;
        return 0;
    }
    case PianoFsUnlink:
    case PianoFsRemove: {
        ++fs->stats.unlinks;
        if (len < 4u + PIANO_FS_MAX_NAME) return finish_ret(fs, buf, cmd, -1);
        char path[PIANO_FS_MAX_NAME], base[PIANO_FS_ENTRY_NAME];
        if (copy_cstr(buf + 4, PIANO_FS_MAX_NAME, path, sizeof(path)) != 0 ||
            normalize_devauth_path(path, base) != 1) {
            fs->last_errno = FS_ENOENT;
            return finish_ret(fs, buf, cmd, -1);
        }
        int idx = find_file(fs, base);
        if (idx < 0) {
            fs->last_errno = FS_ENOENT;
            return finish_ret(fs, buf, cmd, -1);
        }
        for (unsigned slot = 0; slot < PIANO_FS_MAX_FDS; ++slot) {
            if (fs->fds[slot].open && fs->fds[slot].file_idx == (uint32_t)idx) memset(&fs->fds[slot], 0, sizeof(fs->fds[slot]));
        }
        memset(&fs->files[idx], 0, sizeof(fs->files[idx]));
        if (strcmp(base, PIANO_FS_ONLINE_V2_FILE) == 0) fs->stats.online_v2_bytes = 0;
        return finish_ret(fs, buf, cmd, 0);
    }
    case PianoFsRename: {
        ++fs->stats.others;
        if (len < 4u + 2u * PIANO_FS_MAX_NAME) return finish_ret(fs, buf, cmd, -1);
        char oldp[PIANO_FS_MAX_NAME], newp[PIANO_FS_MAX_NAME];
        char oldb[PIANO_FS_ENTRY_NAME], newb[PIANO_FS_ENTRY_NAME];
        if (copy_cstr(buf + 4, PIANO_FS_MAX_NAME, oldp, sizeof(oldp)) != 0 ||
            copy_cstr(buf + 4u + PIANO_FS_MAX_NAME, PIANO_FS_MAX_NAME, newp, sizeof(newp)) != 0 ||
            normalize_devauth_path(oldp, oldb) != 1 || normalize_devauth_path(newp, newb) != 1) {
            fs->last_errno = FS_ENOENT;
            return finish_ret(fs, buf, cmd, -1);
        }
        int old_idx = find_file(fs, oldb);
        if (old_idx < 0) {
            fs->last_errno = FS_ENOENT;
            return finish_ret(fs, buf, cmd, -1);
        }
        int new_idx = find_file(fs, newb);
        if (new_idx >= 0 && new_idx != old_idx) {
            for (unsigned slot = 0; slot < PIANO_FS_MAX_FDS; ++slot) {
                if (fs->fds[slot].open && fs->fds[slot].file_idx == (uint32_t)new_idx)
                    memset(&fs->fds[slot], 0, sizeof(fs->fds[slot]));
            }
            memset(&fs->files[new_idx], 0, sizeof(fs->files[new_idx]));
        }
        const int was_online_v2 = (strcmp(oldb, PIANO_FS_ONLINE_V2_FILE) == 0);
        size_t nlen = strlen(newb);
        memcpy(fs->files[old_idx].name, newb, nlen + 1u);
        if (strcmp(newb, PIANO_FS_ONLINE_V2_FILE) == 0) fs->stats.online_v2_bytes = fs->files[old_idx].size;
        else if (was_online_v2) fs->stats.online_v2_bytes = 0;
        return finish_ret(fs, buf, cmd, 0);
    }
    case PianoFsMkdir:
    case PianoFsTestdir:
    case PianoFsChownChmod:
    case PianoFsSync:
    case PianoFsEnd:
        ++fs->stats.others;
        return finish_ret(fs, buf, cmd, 0);
    case PianoFsGetErrno:
        ++fs->stats.others;
        put_le32(buf, cmd);
        put_le32(buf + 4, (uint32_t)fs->last_errno);
        fs->stats.last_ret = fs->last_errno;
        return 0;
    default:
        ++fs->stats.others;
        ++fs->stats.errors;
        fs->last_errno = FS_EINVAL;
        put_le32(buf, cmd);
        put_le32(buf + 4, (uint32_t)-1);
        fs->stats.last_ret = -1;
        return 0;
    }
}
