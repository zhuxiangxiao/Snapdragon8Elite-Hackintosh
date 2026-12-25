/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * PianoFastRpcCore.c: Pure-C FastRPC Reverse Listener (remotectl + apps_std)
 * for SM8750 CDSP Root PD.
 */
#include "PianoFastRpcCore.h"

#include <string.h>

static inline uint32_t fr_rd32(const uint8_t *p) {
    return (uint32_t)p[0]
         | ((uint32_t)p[1] << 8)
         | ((uint32_t)p[2] << 16)
         | ((uint32_t)p[3] << 24);
}

static inline uint64_t fr_rd64(const uint8_t *p) {
    return (uint64_t)fr_rd32(p) | ((uint64_t)fr_rd32(p + 4) << 32);
}

static inline void fr_wr32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static inline void fr_wr64(uint8_t *p, uint64_t v) {
    fr_wr32(p, (uint32_t)(v & 0xFFFFFFFFu));
    fr_wr32(p + 4, (uint32_t)(v >> 32));
}

int piano_frpc_decode_inbufs(uint32_t n_inbufs, const uint8_t *wire, uint32_t wire_len,
                             PianoFrpcInBuf *out_bufs, uint32_t max_bufs) {
    if (n_inbufs > max_bufs) return -22;
    if (n_inbufs == 0u) return 0;
    if (!wire || !out_bufs) return -22;

    uint32_t pos = 0u;
    for (uint32_t i = 0; i < n_inbufs; ++i) {
        if (pos > wire_len || 4u > wire_len - pos) return -71;
        const uint32_t sz = fr_rd32(wire + pos);
        pos += 4u;
        if (sz > 0u) {
            const uint32_t rem = pos & 7u;
            if (rem) {
                const uint32_t pad = 8u - rem;
                if (pad > wire_len - pos) return -71;
                pos += pad;
            }
            if (sz > wire_len || pos > wire_len - sz) return -71;
            out_bufs[i].ptr = wire + pos;
            out_bufs[i].len = sz;
            pos += sz;
        } else {
            out_bufs[i].ptr = wire + pos;
            out_bufs[i].len = 0u;
        }
    }
    return 0;
}

uint32_t piano_frpc_encode_outbufs(uint32_t n_outbufs, const PianoFrpcOutBuf *out_bufs,
                                   uint8_t *dst, uint32_t dst_cap) {
    if (n_outbufs == 0u || !out_bufs || !dst) return 0u;

    uint32_t pos = 0u;
    for (uint32_t i = 0; i < n_outbufs; ++i) {
        if (pos > dst_cap || 4u > dst_cap - pos) return 0u;
        const uint32_t sz = out_bufs[i].len;
        fr_wr32(dst + pos, sz);
        pos += 4u;
        if (sz > 0u) {
            const uint32_t rem = pos & 7u;
            if (rem) {
                const uint32_t pad = 8u - rem;
                if (pad > dst_cap - pos) return 0u;
                memset(dst + pos, 0, pad);
                pos += pad;
            }
            if (sz > dst_cap || pos > dst_cap - sz) return 0u;
            if (out_bufs[i].ptr) memcpy(dst + pos, out_bufs[i].ptr, sz);
            else memset(dst + pos, 0, sz);
            pos += sz;
        }
    }
    return pos;
}

#define FRPC_LOCAL_HANDLE_APPS_STD  1u

static int cstr_valid(const PianoFrpcInBuf *b) {
    return b && b->ptr && b->len > 0u && b->ptr[b->len - 1u] == '\0';
}

static uint32_t pack_reply(uint8_t *out_wire, uint32_t cap,
                           uint32_t n_out, const PianoFrpcOutBuf *ob,
                           uint32_t *out_wire_len) {
    if (n_out == 0u) {
        *out_wire_len = 0u;
        return PIANO_FRPC_AEE_SUCCESS;
    }
    const uint32_t n = piano_frpc_encode_outbufs(n_out, ob, out_wire, cap);
    if (n == 0u) {
        *out_wire_len = 0u;
        return PIANO_FRPC_AEE_ENOMEMORY;
    }
    *out_wire_len = n;
    return PIANO_FRPC_AEE_SUCCESS;
}

static uint32_t handle_stat(const PianoAppsStdOps *ops, uint32_t handle, uint32_t method, uint32_t sc,
                            const char *path, uint8_t *out_wire, uint32_t out_wire_cap, uint32_t *out_wire_len) {
    if (!ops->stat_path) return PIANO_FRPC_AEE_EUNSUPPORTED;
    PianoFrpcStat st = {0, 0, 0};
    const int r = ops->stat_path(ops->ctx, path, &st);
    const uint32_t rc = (r == 0) ? PIANO_FRPC_AEE_SUCCESS : PIANO_FRPC_AEE_ENOENT;
    if (ops->log_call) ops->log_call(ops->ctx, handle, method, sc, path, rc);
    if (rc != 0u) return rc;
    uint8_t out0[96];
    memset(out0, 0, sizeof(out0));
    fr_wr64(out0 + 0u,  0ULL);
    fr_wr64(out0 + 8u,  1ULL);
    fr_wr64(out0 + 16u, st.ino);
    fr_wr32(out0 + 24u, st.mode);
    fr_wr32(out0 + 28u, 1u);
    fr_wr64(out0 + 32u, 0ULL);
    fr_wr64(out0 + 40u, st.size);
    PianoFrpcOutBuf ob[1] = { {out0, 96u} };
    return pack_reply(out_wire, out_wire_cap, 1u, ob, out_wire_len);
}

uint32_t piano_frpc_dispatch_reverse(const PianoAppsStdOps *ops,
                                     uint32_t handle, uint32_t sc,
                                     const uint8_t *in_wire, uint32_t in_wire_len,
                                     uint8_t *out_wire, uint32_t out_wire_cap,
                                     uint32_t *out_wire_len) {
    if (!out_wire_len) return PIANO_FRPC_AEE_EBADPARM;
    *out_wire_len = 0u;

    const uint32_t method = piano_frpc_sc_method(sc);
    const uint32_t n_in   = piano_frpc_sc_inbufs(sc);
    const uint32_t n_out  = piano_frpc_sc_outbufs(sc);
    PianoFrpcInBuf ib[PIANO_FRPC_MAX_ARGS];
    memset(ib, 0, sizeof(ib));
    if (n_in > PIANO_FRPC_MAX_ARGS ||
        piano_frpc_decode_inbufs(n_in, in_wire, in_wire_len, ib, PIANO_FRPC_MAX_ARGS) != 0) {
        return PIANO_FRPC_AEE_EBADPARM;
    }

    if (handle == PIANO_FRPC_HANDLE_REMOTECTL) {
        if (method == 0u && n_in >= 2u && ib[0].len >= 8u && cstr_valid(&ib[1])) {
            const char *name = (const char *)ib[1].ptr;
            const uint32_t dlerr_cap = fr_rd32(ib[0].ptr + 4u);
            uint32_t out_handle = 0u;
            uint32_t dl_ret = 0u;
            uint32_t rc = PIANO_FRPC_AEE_SUCCESS;
            if (strcmp(name, "apps_std") == 0) {
                out_handle = FRPC_LOCAL_HANDLE_APPS_STD;
                dl_ret = 0u;
            } else {
                out_handle = 0u;
                dl_ret = PIANO_FRPC_AEE_EUNSUPPORTED;
                rc = PIANO_FRPC_AEE_EUNSUPPORTED;
            }
            if (ops && ops->log_call) ops->log_call(ops->ctx, handle, method, dlerr_cap, name, rc);
            if (n_out >= 2u) {
                const uint32_t hdr = (dlerr_cap > 0u) ? 24u : 20u;
                if (dlerr_cap > out_wire_cap || hdr > out_wire_cap - dlerr_cap)
                    return PIANO_FRPC_AEE_ENOMEMORY;
                fr_wr32(out_wire + 0u,  8u);
                fr_wr32(out_wire + 4u,  0u);
                fr_wr32(out_wire + 8u,  out_handle);
                fr_wr32(out_wire + 12u, dl_ret);
                fr_wr32(out_wire + 16u, dlerr_cap);
                if (dlerr_cap > 0u) {
                    fr_wr32(out_wire + 20u, 0u);
                    memset(out_wire + 24u, 0, dlerr_cap);
                }
                *out_wire_len = hdr + dlerr_cap;
            }
            return rc;
        }
        if (method == 1u) {
            const uint32_t dlerr_cap = (n_in >= 1u && ib[0].len >= 8u)
                                           ? fr_rd32(ib[0].ptr + 4u)
                                           : ((n_in >= 1u && ib[0].len >= 4u) ? fr_rd32(ib[0].ptr) : 0u);
            if (n_out >= 2u) {
                if (dlerr_cap > out_wire_cap || 16u > out_wire_cap - dlerr_cap)
                    return PIANO_FRPC_AEE_ENOMEMORY;
                fr_wr32(out_wire + 0u,  4u);
                fr_wr32(out_wire + 4u,  0u);
                fr_wr32(out_wire + 8u,  0u);
                fr_wr32(out_wire + 12u, dlerr_cap);
                if (dlerr_cap > 0u) memset(out_wire + 16u, 0, dlerr_cap);
                *out_wire_len = 16u + dlerr_cap;
            }
            return PIANO_FRPC_AEE_SUCCESS;
        }
        return PIANO_FRPC_AEE_EUNSUPPORTED;
    }

    if (handle != FRPC_LOCAL_HANDLE_APPS_STD || !ops) {
        const char *tag = (n_in >= 2u && cstr_valid(&ib[1])) ? (const char *)ib[1].ptr : "unknown_handle";
        if (ops && ops->log_call) ops->log_call(ops->ctx, handle, method, sc, tag, PIANO_FRPC_AEE_EUNSUPPORTED);
        return PIANO_FRPC_AEE_EUNSUPPORTED;
    }

    switch (method) {
    case 0u: {
        if (n_in < 3u || !cstr_valid(&ib[1]) || !cstr_valid(&ib[2]) || !ops->open_file)
            return PIANO_FRPC_AEE_EBADPARM;
        const char *path = (const char *)ib[1].ptr;
        const char *mode = (const char *)ib[2].ptr;
        const int fd = ops->open_file(ops->ctx, path, mode);
        const uint32_t rc = (fd >= 0) ? PIANO_FRPC_AEE_SUCCESS : PIANO_FRPC_AEE_ENOENT;
        if (ops->log_call) ops->log_call(ops->ctx, handle, method, sc, path, rc);
        if (rc != 0u) return rc;
        uint8_t out0[4];
        fr_wr32(out0, (uint32_t)fd);
        PianoFrpcOutBuf ob[1] = { {out0, 4u} };
        return pack_reply(out_wire, out_wire_cap, 1u, ob, out_wire_len);
    }
    case 2u: {
        if (n_out > 0u) {
            uint8_t z[4] = {0};
            PianoFrpcOutBuf ob[1] = { {z, 0u} };
            (void)pack_reply(out_wire, out_wire_cap, 1u, ob, out_wire_len);
        }
        return PIANO_FRPC_AEE_SUCCESS;
    }
    case 3u: {
        if (n_in < 1u || ib[0].len < 4u || !ops->close_file) return PIANO_FRPC_AEE_EBADPARM;
        const int fd = (int)fr_rd32(ib[0].ptr);
        return ops->close_file(ops->ctx, fd) == 0 ? PIANO_FRPC_AEE_SUCCESS : PIANO_FRPC_AEE_EFAILED;
    }
    case 4u: {
        if (n_in < 1u || ib[0].len < 8u || !ops->read_file) return PIANO_FRPC_AEE_EBADPARM;
        const int fd = (int)fr_rd32(ib[0].ptr + 0u);
        const uint32_t want = fr_rd32(ib[0].ptr + 4u);
        const uint32_t data_off = 24u;
        if (want > out_wire_cap || data_off > out_wire_cap - want) return PIANO_FRPC_AEE_ENOMEMORY;
        uint32_t got = 0u;
        int eof = 0;
        if (ops->read_file(ops->ctx, fd, out_wire + data_off, want, &got, &eof) != 0)
            return PIANO_FRPC_AEE_EFAILED;
        if (got < want) memset(out_wire + data_off + got, 0, want - got);
        fr_wr32(out_wire + 0u,  8u);
        fr_wr32(out_wire + 4u,  0u);
        fr_wr32(out_wire + 8u,  got);
        fr_wr32(out_wire + 12u, eof ? 1u : 0u);
        fr_wr32(out_wire + 16u, want);
        fr_wr32(out_wire + 20u, 0u);
        *out_wire_len = data_off + want;
        return PIANO_FRPC_AEE_SUCCESS;
    }
    case 5u: {
        if (n_in < 2u || ib[0].len < 4u || !ops->write_file) return PIANO_FRPC_AEE_EBADPARM;
        const int fd = (int)fr_rd32(ib[0].ptr + 0u);
        uint32_t wr = 0u;
        if (ops->write_file(ops->ctx, fd, ib[1].ptr, ib[1].len, &wr) != 0)
            return PIANO_FRPC_AEE_EFAILED;
        uint8_t out0[8];
        fr_wr32(out0 + 0u, wr);
        fr_wr32(out0 + 4u, 0u);
        PianoFrpcOutBuf ob[1] = { {out0, 8u} };
        return pack_reply(out_wire, out_wire_cap, 1u, ob, out_wire_len);
    }
    case 8u: {
        if (n_in < 1u || ib[0].len < 4u || !ops->tell_file) return PIANO_FRPC_AEE_EBADPARM;
        const int fd = (int)fr_rd32(ib[0].ptr + 0u);
        int32_t pos = 0;
        if (ops->tell_file(ops->ctx, fd, &pos) != 0) return PIANO_FRPC_AEE_EFAILED;
        uint8_t out0[4];
        fr_wr32(out0, (uint32_t)pos);
        PianoFrpcOutBuf ob[1] = { {out0, 4u} };
        return pack_reply(out_wire, out_wire_cap, 1u, ob, out_wire_len);
    }
    case 9u: {
        if (n_in < 1u || ib[0].len < 12u || !ops->seek_file) return PIANO_FRPC_AEE_EBADPARM;
        const int fd = (int)fr_rd32(ib[0].ptr + 0u);
        const int32_t off = (int32_t)fr_rd32(ib[0].ptr + 4u);
        const uint32_t whence = fr_rd32(ib[0].ptr + 8u);
        return ops->seek_file(ops->ctx, fd, off, whence) == 0 ? PIANO_FRPC_AEE_SUCCESS : PIANO_FRPC_AEE_EFAILED;
    }
    case 10u: {
        if (n_in < 1u || ib[0].len < 4u || !ops->len_file) return PIANO_FRPC_AEE_EBADPARM;
        const int fd = (int)fr_rd32(ib[0].ptr + 0u);
        uint64_t flen = 0ULL;
        if (ops->len_file(ops->ctx, fd, &flen) != 0) return PIANO_FRPC_AEE_EFAILED;
        uint8_t out0[8];
        fr_wr64(out0, flen);
        PianoFrpcOutBuf ob[1] = { {out0, 8u} };
        return pack_reply(out_wire, out_wire_cap, 1u, ob, out_wire_len);
    }
    case 12u: {
        if (n_in < 1u || ib[0].len < 4u) return PIANO_FRPC_AEE_EBADPARM;
        const int fd = (int)fr_rd32(ib[0].ptr + 0u);
        int eof = 0;
        if (ops->eof_file && ops->eof_file(ops->ctx, fd, &eof) == 0) {
            uint8_t out0[4];
            fr_wr32(out0, eof ? 1u : 0u);
            PianoFrpcOutBuf ob[1] = { {out0, 4u} };
            return pack_reply(out_wire, out_wire_cap, 1u, ob, out_wire_len);
        }
        return PIANO_FRPC_AEE_EFAILED;
    }
    case 15u: {
        const char *str = (n_in >= 2u && cstr_valid(&ib[1])) ? (const char *)ib[1].ptr : "";
        if (ops->log_call) ops->log_call(ops->ctx, handle, 15u, sc, str, PIANO_FRPC_AEE_SUCCESS);
        return PIANO_FRPC_AEE_SUCCESS;
    }
    case 16u: {
        if (n_in < 2u || ib[0].len < 8u || !cstr_valid(&ib[1])) return PIANO_FRPC_AEE_EBADPARM;
        const uint32_t val_cap = fr_rd32(ib[0].ptr + 4u);
        const char *name = (const char *)ib[1].ptr;
        const char *val_str = NULL;
        if (strcmp(name, "ADSP_LIBRARY_PATH") == 0 || strcmp(name, "DSP_LIBRARY_PATH") == 0) {
            val_str = "/var/run/piano-cdsp/dsp;/usr/local/lib/dsp";
        }
        if (!val_str) {
            if (ops->log_call) ops->log_call(ops->ctx, handle, 16u, sc, name, PIANO_FRPC_AEE_ENOENT);
            return PIANO_FRPC_AEE_ENOENT;
        }
        const uint32_t need = (uint32_t)strlen(val_str) + 1u;
        if (val_cap > out_wire_cap || 16u > out_wire_cap - val_cap) return PIANO_FRPC_AEE_ENOMEMORY;
        if (ops->log_call) ops->log_call(ops->ctx, handle, 16u, sc, name, PIANO_FRPC_AEE_SUCCESS);
        fr_wr32(out_wire + 0u, 4u);
        fr_wr32(out_wire + 4u, 0u);
        fr_wr32(out_wire + 8u, need);
        fr_wr32(out_wire + 12u, val_cap);
        if (val_cap > 0u) {
            memset(out_wire + 16u, 0, val_cap);
            const uint32_t cpy = (need <= val_cap) ? need : (val_cap - 1u);
            if (cpy > 0u) memcpy(out_wire + 16u, val_str, cpy);
        }
        *out_wire_len = 16u + val_cap;
        return PIANO_FRPC_AEE_SUCCESS;
    }
    case 19u: {
        if (n_in < 5u || !cstr_valid(&ib[3]) || !cstr_valid(&ib[4]) || !ops->open_file)
            return PIANO_FRPC_AEE_EBADPARM;
        const char *name = (const char *)ib[3].ptr;
        const char *mode = (const char *)ib[4].ptr;
        const int fd = ops->open_file(ops->ctx, name, mode);
        const uint32_t rc = (fd >= 0) ? PIANO_FRPC_AEE_SUCCESS : PIANO_FRPC_AEE_ENOENT;
        if (ops->log_call) ops->log_call(ops->ctx, handle, method, sc, name, rc);
        if (rc != 0u) return rc;
        uint8_t out0[4];
        fr_wr32(out0, (uint32_t)fd);
        PianoFrpcOutBuf ob[1] = { {out0, 4u} };
        return pack_reply(out_wire, out_wire_cap, 1u, ob, out_wire_len);
    }
    case 20u: {
        if (n_in < 1u || ib[0].len < 8u || !ops->read_file) return PIANO_FRPC_AEE_EBADPARM;
        const int fd = (int)fr_rd32(ib[0].ptr + 0u);
        const uint32_t want = fr_rd32(ib[0].ptr + 4u);
        if (want == 0u) return PIANO_FRPC_AEE_EBADPARM;
        const uint32_t data_off = 20u;
        if (want > out_wire_cap || data_off > out_wire_cap - want) return PIANO_FRPC_AEE_ENOMEMORY;
        uint8_t *dst = out_wire + data_off;
        memset(dst, 0, want);
        uint32_t pos = 0u;
        int eof = 0;
        while (pos + 1u < want) {
            uint32_t got = 0u;
            uint8_t ch = 0u;
            if (ops->read_file(ops->ctx, fd, &ch, 1u, &got, &eof) != 0) return PIANO_FRPC_AEE_EFAILED;
            if (got == 0u) { eof = 1; break; }
            dst[pos++] = ch;
            if (ch == '\n') break;
        }
        dst[pos] = '\0';
        fr_wr32(out_wire + 0u, 4u);
        fr_wr32(out_wire + 4u, 0u);
        fr_wr32(out_wire + 8u, (pos == 0u && eof) ? 1u : 0u);
        fr_wr32(out_wire + 12u, want);
        fr_wr32(out_wire + 16u, 0u);
        *out_wire_len = data_off + want;
        return PIANO_FRPC_AEE_SUCCESS;
    }
    case 22u: {
        if (n_in < 2u || !cstr_valid(&ib[1]) || !ops->stat_path) return PIANO_FRPC_AEE_EBADPARM;
        const char *path = (const char *)ib[1].ptr;
        PianoFrpcStat st = {0, 0, 0};
        const uint8_t exists = (ops->stat_path(ops->ctx, path, &st) == 0) ? 1u : 0u;
        if (ops->log_call) ops->log_call(ops->ctx, handle, method, sc, path, exists ? 0u : PIANO_FRPC_AEE_ENOENT);
        uint8_t out0[4] = {exists, 0, 0, 0};
        PianoFrpcOutBuf ob[1] = { {out0, 1u} };
        return pack_reply(out_wire, out_wire_cap, 1u, ob, out_wire_len);
    }
    case 24u:
    case 25u: {
        if (n_in < 2u || !cstr_valid(&ib[1])) return PIANO_FRPC_AEE_EBADPARM;
        const char *path = (const char *)ib[1].ptr;
        if (ops->log_call) ops->log_call(ops->ctx, handle, method, sc, path, 0u);
        if (ops->remove_path) (void)ops->remove_path(ops->ctx, path);
        return PIANO_FRPC_AEE_SUCCESS;
    }
    case 26u: {
        if (n_in < 2u || !cstr_valid(&ib[1]) || !ops->open_dir) return PIANO_FRPC_AEE_EBADPARM;
        const char *path = (const char *)ib[1].ptr;
        const int dd = ops->open_dir(ops->ctx, path);
        const uint32_t rc = (dd >= 0) ? PIANO_FRPC_AEE_SUCCESS : PIANO_FRPC_AEE_ENOENT;
        if (ops->log_call) ops->log_call(ops->ctx, handle, method, sc, path, rc);
        if (rc != 0u) return rc;
        uint8_t out0[8];
        fr_wr64(out0, (uint64_t)(uint32_t)dd);
        PianoFrpcOutBuf ob[1] = { {out0, 8u} };
        return pack_reply(out_wire, out_wire_cap, 1u, ob, out_wire_len);
    }
    case 27u: {
        if (n_in < 1u || ib[0].len < 8u || !ops->close_dir) return PIANO_FRPC_AEE_EBADPARM;
        const int dd = (int)(uint32_t)fr_rd64(ib[0].ptr);
        return ops->close_dir(ops->ctx, dd) == 0 ? PIANO_FRPC_AEE_SUCCESS : PIANO_FRPC_AEE_EFAILED;
    }
    case 28u: {
        if (n_in < 1u || ib[0].len < 8u || !ops->read_dir) return PIANO_FRPC_AEE_EBADPARM;
        const int dd = (int)(uint32_t)fr_rd64(ib[0].ptr);
        uint8_t out0[264];
        memset(out0, 0, sizeof(out0));
        uint32_t ino = 0u;
        int eof = 1;
        if (ops->read_dir(ops->ctx, dd, (char *)(out0 + 4u), 255u, &ino, &eof) != 0)
            return PIANO_FRPC_AEE_EFAILED;
        fr_wr32(out0 + 0u, ino);
        fr_wr32(out0 + 260u, eof ? 1u : 0u);
        PianoFrpcOutBuf ob[1] = { {out0, 264u} };
        return pack_reply(out_wire, out_wire_cap, 1u, ob, out_wire_len);
    }
    case 29u: {
        const char *path = (n_in >= 2u && cstr_valid(&ib[1])) ? (const char *)ib[1].ptr : "mkdir";
        if (ops->log_call) ops->log_call(ops->ctx, handle, method, sc, path, 0u);
        return PIANO_FRPC_AEE_SUCCESS;
    }
    case 31u: {
        uint32_t sub = 31u;
        if (n_in >= 1u && ib[0].len >= 4u) {
            const uint32_t w0 = fr_rd32(ib[0].ptr);
            if (w0 >= 31u && w0 <= 40u) sub = w0;
        }
        if (sub == 31u) {
            if (n_in < 2u || !cstr_valid(&ib[1])) return PIANO_FRPC_AEE_EBADPARM;
            return handle_stat(ops, handle, 31u, sc, (const char *)ib[1].ptr,
                               out_wire, out_wire_cap, out_wire_len);
        }
        if (sub == 32u) {
            if (ops->log_call) ops->log_call(ops->ctx, handle, 32u, sc, "ftrunc", 0u);
            return PIANO_FRPC_AEE_SUCCESS;
        }
        if (sub == 33u) {
            if (n_in < 3u || !cstr_valid(&ib[1]) || !cstr_valid(&ib[2])) return PIANO_FRPC_AEE_EBADPARM;
            const char *oldp = (const char *)ib[1].ptr;
            const char *newp = (const char *)ib[2].ptr;
            if (ops->log_call) ops->log_call(ops->ctx, handle, 33u, sc, oldp, 0u);
            if (ops->rename_path) (void)ops->rename_path(ops->ctx, oldp, newp);
            return PIANO_FRPC_AEE_SUCCESS;
        }
        /* sub=34/35/36 (fopen_fd/fclose_fd/fopen_with_env_fd): return real AEE_EUNSUPPORTED (0x14)
         * so CDSP.HT.3.1 falls back cleanly to apps_std_fopen_with_env (method 19) + fread (method 4). */
        if (ops->log_call) ops->log_call(ops->ctx, handle, sub, sc, "escape_unhandled", PIANO_FRPC_AEE_EUNSUPPORTED);
        return PIANO_FRPC_AEE_EUNSUPPORTED;
    }
    default:
        if (ops->log_call) ops->log_call(ops->ctx, handle, method, sc, "unhandled_method", PIANO_FRPC_AEE_EUNSUPPORTED);
        return PIANO_FRPC_AEE_EUNSUPPORTED;
    }
}
