/* SPDX-License-Identifier: MIT */
/*
 * nmv2_pm4_encoder.c — Direct Adreno 830 (Gen8, 0x44050001) PM4 stream
 * encoder and structural validator backed by nmv2_contract.h.
 */

#include "nmv2_pm4_a830.h"
#include "nmv2_pvtmem.h" /* Stage C C.5: pure-C pvtmem isolation layer */

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* ========================================================================== */
/* B6-3a: five-state barrier coalescing + WindowServer GMEM live mode          */
/*                                                                            */
/* Upstream reference: air2ir3 IbWriter barrier_coalesce (see                 */
/* docs/handoff/r916-prep/w2-metal-v2/upstream-extract). States live in        */
/* nmv2_pm4_stream_t::barrier_state (additive tail field; zero-init =          */
/* baseline). Live mode 0..9, hot-switchable for device bisection:             */
/*   env NMV2_WS_GMEM_MODE (always live) > file                               */
/*   /Library/GPUBundles/nmv2_ws_gmem_mode (2s cache) > default 9.             */
/*   0..6 = baseline bytes (pre-B6-3a PM4); 7 = B3 state-aware barrier;        */
/*   8..9 = B3+B4 (single trailing WFI, resolve-clean skip, MRT dirty-mask,    */
/*   full begin-barrier skip). Mode is read per barrier site; the file cache   */
/*   is a benign race (worst case: one stale mode for <=2s).                   */
/* ========================================================================== */

#define NMV2_WS_GMEM_MODE_FILE "/Library/GPUBundles/nmv2_ws_gmem_mode"
#define NMV2_WS_GMEM_MODE_DEFAULT 9u
#define NMV2_WS_GMEM_MODE_CACHE_NS 2000000000ull /* 2s */

#define B6_CCU_DIRTY_BITS (NMV2_BARRIER_STATE_CCU_FLUSHED | \
                           NMV2_BARRIER_STATE_CCU_INVALIDATED | \
                           NMV2_BARRIER_STATE_WFI_DONE)

/* MAPS-B4 (supersedes fix15a 变更1): fix14's blanket per-blit `CP_WAIT_FOR_IDLE` cost 38 -> 112
 * Transient misses, so fix15a defaulted it off — which also dropped the trailing `EV_CCU_CLEAN_COLOR`
 * and let the next tile's `BLIT_EVENT_CLEAR` / depth `EV_CCU_RESOLVE` overwrite `gmem_offset = 0`
 * while an async `CP_BLIT` was still reading it, and let `gmem_pass_sysmem_teardown`'s
 * `CCU_INVALIDATE_COLOR` discard the last edge tile's unflushed Color CCU rows (blanks multi-tile
 * GMEM passes: Maps 173 multi-tile MSAA, Torchlight 3D). The clean+WFI is ALWAYS on now: this
 * function is only reached from `emit_gmem_store_cp_blit_a830` on non-16x4-aligned edge tiles
 * (full-screen 3200x2136 WindowServer/GB7 are 16x4-divisible and take `emit_rb_resolve_attachment`
 * instead — zero calls here, zero regression), and an explicit `NM_V2_POST_BLIT_WFI=0` remains
 * the escape hatch. Table is pure for the host unit test. */
bool nmv2_pm4_post_blit_wfi_from_env(const char *value) {
    return !(value != NULL && value[0] == '0');
}

static int g_postBlitWfi = -1; /* -1 = unresolved */

static bool post_blit_wfi_enabled(void) {
    if (g_postBlitWfi < 0) {
        g_postBlitWfi = nmv2_pm4_post_blit_wfi_from_env(getenv("NM_V2_POST_BLIT_WFI")) ? 1 : 0;
    }
    return g_postBlitWfi == 1;
}

static int g_concurrentResolve = -1;
static bool concurrent_resolve_enabled(void) {
    if (g_concurrentResolve < 0) {
        const char *e = getenv("NM_A830_GMEM_CONCURRENT_RESOLVE");
        g_concurrentResolve = !(e != NULL && e[0] == '0') ? 1 : 0;
    }
    return g_concurrentResolve == 1;
}

static int g_indirectMulti = -1;
static bool indirect_multi_enabled(void) {
    if (g_indirectMulti < 0) {
        const char *e = getenv("NM_A830_INDIRECT_MULTI");
        g_indirectMulti = !(e != NULL && e[0] == '0') ? 1 : 0;
    }
    return g_indirectMulti == 1;
}

static int g_pvtmem2x = -1;
static bool pvtmem_2x_enabled(void) {
    if (g_pvtmem2x < 0) {
        const char *e = getenv("NM_A830_PVTMEM_2X");
        g_pvtmem2x = !(e != NULL && e[0] == '0') ? 1 : 0;
    }
    return g_pvtmem2x == 1;
}

#if defined(NM_V2_HOST_TEST)
void nmv2_pm4_test_reset_env_caches(void) {
    g_postBlitWfi = -1;
    g_concurrentResolve = -1;
    g_indirectMulti = -1;
    g_pvtmem2x = -1;
}
bool nmv2_pm4_test_post_blit_wfi_enabled(void) { return post_blit_wfi_enabled(); }
#endif

static uint64_t nmv2_b6_monotonic_ns(void) {
    struct timespec ts;
#if defined(CLOCK_MONOTONIC)
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
#else
    (void)ts;
    return 0;
#endif
}

static uint32_t nmv2_b6_mode_from_env(void) {
    const char *env = getenv("NMV2_WS_GMEM_MODE");
    if (env != NULL && env[0] >= '0' && env[0] <= '9' && env[1] == '\0') {
        return (uint32_t)(env[0] - '0');
    }
    return 0xFFu; /* no override */
}

static uint32_t nmv2_b6_mode_from_file(void) {
    FILE *f = fopen(NMV2_WS_GMEM_MODE_FILE, "r");
    if (f == NULL) return NMV2_WS_GMEM_MODE_DEFAULT;
    int c = fgetc(f);
    fclose(f);
    if (c >= '0' && c <= '9') return (uint32_t)(c - '0');
    return NMV2_WS_GMEM_MODE_DEFAULT;
}

uint32_t nmv2_pm4_ws_gmem_mode(void) {
    /* agy Non-Blocking (2026-12-16): atomic RELAXED access to the file-mode
     * cache — concurrent PM4 encoding on multiple threads must not race it
     * (the plain statics were a C11 data race; benign on 64-bit but UB). */
    static uint64_t last_ns = 0;
    static uint32_t cached = NMV2_WS_GMEM_MODE_DEFAULT;
    uint32_t env_mode = nmv2_b6_mode_from_env();
    if (env_mode != 0xFFu) return env_mode; /* env override: always live */
    uint64_t now = nmv2_b6_monotonic_ns();
    uint64_t last = __atomic_load_n(&last_ns, __ATOMIC_RELAXED);
    if (last != 0 && now != 0 && (now - last) < NMV2_WS_GMEM_MODE_CACHE_NS) {
        return __atomic_load_n(&cached, __ATOMIC_RELAXED);
    }
    uint32_t mode = nmv2_b6_mode_from_file();
    __atomic_store_n(&cached, mode, __ATOMIC_RELAXED);
    __atomic_store_n(&last_ns, now, __ATOMIC_RELAXED);
    return mode;
}

static inline void b6_state_set(nmv2_pm4_stream_t *s, uint32_t bits) {
    if (s != NULL) s->barrier_state |= bits;
}
static inline void b6_state_clear(nmv2_pm4_stream_t *s, uint32_t bits) {
    if (s != NULL) s->barrier_state &= ~bits;
}

/* Event-level state transitions (air2ir3 barrier_coalesce semantics): */
static inline void b6_on_ccu_clean(nmv2_pm4_stream_t *s) {
    /* A fresh clean supersedes older invalidations; writeback in flight. */
    b6_state_set(s, NMV2_BARRIER_STATE_CCU_FLUSHED);
    b6_state_clear(s, NMV2_BARRIER_STATE_CCU_INVALIDATED |
                       NMV2_BARRIER_STATE_WFI_DONE);
}
static inline void b6_on_ccu_inv(nmv2_pm4_stream_t *s) {
    b6_state_set(s, NMV2_BARRIER_STATE_CCU_INVALIDATED);
}
static inline void b6_on_uche_clean(nmv2_pm4_stream_t *s) {
    b6_state_set(s, NMV2_BARRIER_STATE_UCHE_FLUSHED);
    b6_state_clear(s, NMV2_BARRIER_STATE_UCHE_INVALIDATED);
}
static inline void b6_on_uche_inv(nmv2_pm4_stream_t *s) {
    b6_state_set(s, NMV2_BARRIER_STATE_UCHE_INVALIDATED);
}
static inline void b6_on_wfi(nmv2_pm4_stream_t *s) {
    b6_state_set(s, NMV2_BARRIER_STATE_WFI_DONE);
}

bool nmv2_pm4_barrier_rb_to_tpl1_satisfied(const nmv2_pm4_stream_t *stream) {
    if (stream == NULL) return false;
    uint32_t s = stream->barrier_state;
    return (s & NMV2_BARRIER_STATE_CCU_FLUSHED) != 0u &&
           (s & NMV2_BARRIER_STATE_UCHE_INVALIDATED) != 0u &&
           (s & NMV2_BARRIER_STATE_WFI_DONE) != 0u;
}

bool nmv2_pm4_barrier_pass_begin_satisfied(const nmv2_pm4_stream_t *stream,
                                           bool use_gmem) {
    if (stream == NULL) return false;
    uint32_t s = stream->barrier_state;
    bool ccu_coherent = (s & NMV2_BARRIER_STATE_CCU_FLUSHED) != 0u &&
                        (s & NMV2_BARRIER_STATE_CCU_INVALIDATED) != 0u &&
                        (s & NMV2_BARRIER_STATE_WFI_DONE) != 0u;
    bool region_ok = use_gmem ? ((s & NMV2_BARRIER_STATE_CCU_GMEM_REGION) != 0u)
                              : ((s & NMV2_BARRIER_STATE_CCU_GMEM_REGION) == 0u);
    return ccu_coherent && region_ok;
}

/* -------------------------------------------------------------------------- */
/* Internal Helpers                                                           */
/* -------------------------------------------------------------------------- */

static uint32_t pm4_odd_parity(uint32_t value) {
    uint32_t x = value;
    x ^= x >> 16;
    x ^= x >> 8;
    x ^= x >> 4;
    x ^= x >> 2;
    x ^= x >> 1;
    return (~x) & 1u;
}

static uint32_t f32_bits(float v) {
    uint32_t u = 0;
    memcpy(&u, &v, sizeof(u));
    return u;
}

static uint32_t f32_to_f16_rtz(float v) {
    uint32_t x = f32_bits(v);
    uint32_t sign = (x >> 16) & 0x8000u;
    uint32_t abs_x = x & 0x7FFFFFFFu;

    if (abs_x > 0x7F800000u) {
        return sign | 0x7E00u; /* NaN */
    }
    if (abs_x >= 0x47800000u) {
        return sign | 0x7C00u; /* Infinity or overflow to Inf */
    }
    if (abs_x < 0x38800000u) {
        if (abs_x < 0x33000000u) {
            return sign; /* Flush subnormal underflow to zero */
        }
        uint32_t exp = abs_x >> 23;
        uint32_t mant = 0x00800000u | (abs_x & 0x007FFFFFu);
        uint32_t shift = 126u - exp;
        if (shift >= 24u) {
            return sign;
        }
        return sign | (mant >> shift);
    }
    return sign | (((abs_x - 0x38000000u) >> 13) & 0x7FFFu);
}

static float clamp01(float v) {
    if (v <= 0.0f) return 0.0f;
    if (v >= 1.0f) return 1.0f;
    return v;
}

static float linear_to_srgb(float v) {
    float c = clamp01(v);
    if (c <= 0.0031308f) {
        return c * 12.92f;
    }
    return 1.055f * powf(c, 1.0f / 2.4f) - 0.055f;
}

static uint32_t pack_unorm8(float v) {
    float c = clamp01(v);
    uint32_t r = (uint32_t)(c * 255.0f + 0.5f);
    return (r > 255u) ? 255u : r;
}

static bool is_kmd_protected_a830_reg(uint32_t reg) {
    /* On gen8+, KMD blocks CP_PROTECT protected non-context registers */
    if (reg < 0x0800u) return true;
    if (reg >= 0x0800u && reg <= 0x08FFu) return true; /* CP registers */
    if (reg >= 0x0E00u && reg <= 0x0FFFu) return true; /* UCHE/CCHE global */
    if (reg >= 0x8E00u && reg <= 0x8EFFu) {
        return true; /* KMD CP_PROTECT_NORDWR(0x08e00, 0x00ff): RB_RBP/DBG_ECO/CCU_CNTL/NC_MODE/GMEM_PROTECT */
    }
    return false;
}

static nmv2_status_t stream_reserve(const nmv2_pm4_stream_t *stream, uint32_t extra_words) {
    if (!stream || !stream->words) {
        return NMV2_ERR_INVALID_ARG;
    }
    if (extra_words > stream->word_capacity ||
        stream->word_count > stream->word_capacity - extra_words) {
        return NMV2_ERR_CAPACITY;
    }
    return NMV2_OK;
}

static nmv2_status_t emit_event7(nmv2_pm4_stream_t *stream, enum nmv2_vgt_event_type ev) {
    uint32_t w = nmv2_a8xx_cp_event_write7(ev);
    return nmv2_pm4_emit_pkt7(stream, NMV2_CP_EVENT_WRITE7, &w, 1u);
}

static nmv2_status_t emit_marker(nmv2_pm4_stream_t *stream,
                                 enum nmv2_a8xx_marker mode,
                                 bool uses_gmem) {
    uint32_t w = nmv2_a8xx_cp_set_marker(mode, uses_gmem ? 1u : 0u);
    return nmv2_pm4_emit_pkt7(stream, NMV2_CP_SET_MARKER, &w, 1u);
}

static nmv2_status_t emit_thread_control(nmv2_pm4_stream_t *stream, enum nmv2_cp_thread th) {
    /* V2 never runs BV binning: disable concurrent binning on BR switches
     * (matches Turnip tu7_set_thread_br_patchpoint when CB is disabled) so BV
     * stays in lockstep and cannot race ahead into VPC/PC carveout or IB tail.
     */
    uint32_t cb_dis = (th == NMV2_CP_SET_THREAD_BR) ? 1u : 0u;
    uint32_t w = nmv2_a8xx_cp_thread_control(th, cb_dis, 0u);
    return nmv2_pm4_emit_pkt7(stream, NMV2_CP_THREAD_CONTROL, &w, 1u);
}

static nmv2_status_t emit_vpc_gmem_carveout(nmv2_pm4_stream_t *stream, bool gmem) {
    nmv2_status_t st = emit_thread_control(stream, NMV2_CP_SET_THREAD_BOTH);
    if (st != NMV2_OK) return st;

    uint32_t attr_sz   = gmem ? NMV2_A830_GMEM_VPC_ATTR_SIZE    : NMV2_A830_SYSMEM_VPC_ATTR_SIZE;
    uint32_t attr_off  = gmem ? NMV2_A830_GMEM_VPC_ATTR_OFFSET  : NMV2_A830_SYSMEM_VPC_ATTR_OFFSET;
    uint32_t pos_sz    = gmem ? NMV2_A830_GMEM_VPC_POS_SIZE     : NMV2_A830_SYSMEM_VPC_POS_SIZE;
    uint32_t pos_off   = gmem ? NMV2_A830_GMEM_VPC_POS_OFFSET   : NMV2_A830_SYSMEM_VPC_POS_OFFSET;
    uint32_t bv_sz     = gmem ? NMV2_A830_GMEM_VPC_BV_POS_SIZE  : NMV2_A830_SYSMEM_VPC_BV_POS_SIZE;
    uint32_t bv_off    = gmem ? NMV2_A830_GMEM_VPC_BV_POS_OFFSET: NMV2_A830_SYSMEM_VPC_BV_POS_OFFSET;

    uint32_t vpc_regs[6] = { attr_sz, attr_off, pos_sz, pos_off, bv_sz, bv_off };
    st = nmv2_pm4_emit_pkt4(stream, NMV2_REG_A8XX_VPC_ATTR_BUF_GMEM_SIZE, vpc_regs, 6u);
    if (st != NMV2_OK) return st;

    uint32_t pc_regs[3] = { attr_sz, pos_sz, bv_sz };
    st = nmv2_pm4_emit_pkt4(stream, NMV2_REG_A8XX_PC_ATTR_BUF_GMEM_SIZE, pc_regs, 3u);
    if (st != NMV2_OK) return st;

    return emit_thread_control(stream, NMV2_CP_SET_THREAD_BR);
}

static nmv2_status_t emit_ccu_cntl(nmv2_pm4_stream_t *stream, bool gmem) {
    uint32_t ccu = gmem
        ? nmv2_a8xx_rb_ccu_cache_cntl(NMV2_A830_GMEM_COLOR_CCU_OFFSET, NMV2_CCU_CACHE_SIZE_EIGHTH,
                                      NMV2_A830_GMEM_DEPTH_CCU_OFFSET, NMV2_CCU_CACHE_SIZE_FULL)
        : nmv2_a8xx_rb_ccu_cache_cntl(NMV2_A830_SYSMEM_COLOR_CCU_OFFSET, NMV2_CCU_CACHE_SIZE_FULL,
                                      NMV2_A830_SYSMEM_DEPTH_CCU_OFFSET, NMV2_CCU_CACHE_SIZE_FULL);
    nmv2_status_t st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_RB_CCU_CACHE_CNTL, ccu);
    if (st == NMV2_OK) {
        /* B6-3a: track the current CCU region for switch-skip correctness. */
        if (gmem) b6_state_set(stream, NMV2_BARRIER_STATE_CCU_GMEM_REGION);
        else b6_state_clear(stream, NMV2_BARRIER_STATE_CCU_GMEM_REGION);
    }
    return st;
}

static nmv2_status_t emit_window_scissor(nmv2_pm4_stream_t *stream,
                                         uint32_t x1, uint32_t y1,
                                         uint32_t x2, uint32_t y2) {
    uint32_t win[2] = { nmv2_a8xx_pack_xy14(x1, y1), nmv2_a8xx_pack_xy14(x2, y2) };
    nmv2_status_t st = nmv2_pm4_emit_pkt4(stream, NMV2_REG_A8XX_GRAS_SC_WINDOW_SCISSOR_TL, win, 2u);
    if (st != NMV2_OK) return st;

    return nmv2_pm4_emit_pkt4(stream, NMV2_REG_A8XX_GRAS_A2D_SCISSOR_TL, win, 2u);
}

static nmv2_status_t emit_window_offset(nmv2_pm4_stream_t *stream, uint32_t x1, uint32_t y1) {
    uint32_t xy = nmv2_a8xx_pack_xy14(x1, y1);
    nmv2_status_t st;

    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_RB_WINDOW_OFFSET, xy);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_RB_RESOLVE_WINDOW_OFFSET, xy);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_SP_WINDOW_OFFSET, xy);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_TPL1_WINDOW_OFFSET, xy);
    if (st != NMV2_OK) return st;
    return nmv2_pm4_emit_reg(stream, NMV2_REG_A7XX_TPL1_A2D_WINDOW_OFFSET, xy);
}

static nmv2_status_t emit_bin_size_a830(nmv2_pm4_stream_t *stream,
                                        uint32_t binw,
                                        uint32_t binh,
                                        enum nmv2_a6xx_render_mode mode,
                                        bool lrz_write_dis) {
    uint32_t bin_val = nmv2_a8xx_rb_cntl(binw, binh, mode, lrz_write_dis ? 1u : 0u);
    uint32_t bin_sz  = nmv2_a8xx_pack_bin_size(binw, binh);
    uint32_t dim15   = nmv2_a8xx_pack_dim15(binw, binh);
    nmv2_status_t st;

    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_GRAS_SC_BIN_CNTL, bin_val);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_RB_CNTL, bin_val);
    if (st != NMV2_OK) return st;

    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_TPL1_BIN_SIZE, bin_sz);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_TPL1_A2D_BIN_SIZE, bin_sz);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_SP_BIN_SIZE, bin_sz);
    if (st != NMV2_OK) return st;

    uint32_t mrt_dims[8];
    for (uint32_t i = 0; i < 8u; i++) {
        mrt_dims[i] = dim15;
    }
    st = nmv2_pm4_emit_pkt4(stream, NMV2_REG_A8XX_RB_MRT_GMEM_DIMENSION(0), mrt_dims, 8u);
    if (st != NMV2_OK) return st;

    uint32_t depth_stencil_resolve_dim[3] = { dim15, dim15, dim15 };
    st = nmv2_pm4_emit_pkt4(stream, NMV2_REG_A8XX_RB_DEPTH_GMEM_DIMENSION,
                            depth_stencil_resolve_dim, 3u);
    if (st != NMV2_OK) return st;

    return nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_RB_RESOLVE_CNTL_3, bin_sz);
}

static uint64_t surface_iova(const nmv2_surface_desc_t *surf) {
    if (!surf || !surf->bo || !surf->bo->iova) {
        return 0u;
    }
    return surf->bo->iova + surf->offset;
}

static nmv2_status_t validate_surface(const nmv2_surface_desc_t *surf,
                                      nmv2_a830_format_info_t *out_fmt) {
    if (!surf || !surf->bo || surf->bo->iova == 0u ||
        surf->width == 0u || surf->height == 0u || surf->stride_bytes == 0u) {
        return NMV2_ERR_INVALID_ARG;
    }
    if ((surf->stride_bytes % NMV2_A830_SURFACE_PITCH_ALIGN) != 0u) {
        return NMV2_ERR_INVALID_ARG;
    }
    nmv2_status_t st = nmv2_a830_map_pixel_format(surf->format, out_fmt);
    if (st != NMV2_OK) {
        return st;
    }
    /* fix14 §1A.2 ②: block-compressed (ASTC) formats are addressed in 16-byte blocks, so the
     * minimum pitch is `ceil(width / block_width) * bytes_per_block`, never `width * 16`. */
    uint32_t block_w = 1u;
    uint32_t block_h = 1u;
    uint32_t block_bpb = out_fmt->bpp;
    if (nmv2_a830_format_block_size(surf->format, &block_w, &block_h, &block_bpb) && block_w > 1u) {
        const uint64_t blocks_x = ((uint64_t)surf->width + (block_w - 1u)) / block_w;
        if (surf->stride_bytes < blocks_x * block_bpb) {
            return NMV2_ERR_INVALID_ARG;
        }
    } else if (surf->stride_bytes < surf->width * out_fmt->bpp) {
        return NMV2_ERR_INVALID_ARG;
    }
    /* fix14 R3 P0: for a block-compressed surface `stride_bytes` is ONE BLOCK ROW, so the surface end
     * is ceil(height / block_h) rows, not `height` pixel rows (multiplying by the texel height blew
     * the offset up 4..12x and rejected page-tight ASTC BOs as out of range). */
    const uint64_t rows_y = (block_h > 1u)
        ? (((uint64_t)surf->height + (block_h - 1u)) / (uint64_t)block_h)
        : (uint64_t)surf->height;
    uint64_t end_off = surf->offset + (uint64_t)surf->stride_bytes * rows_y;
    if (end_off < surf->offset || (surf->bo->size != 0u && end_off > surf->bo->size)) {
        return NMV2_ERR_INVALID_ARG;
    }
    return NMV2_OK;
}

static uint32_t pack_d32_clear(float v) {
    if (!(v > 0.0f) || v < 0x1p-126f) {
        return f32_bits(0.0f);
    }
    return f32_bits(v);
}

static uint32_t pack_depth_clear_for_fmt(uint32_t fmt, float v) {
    if (fmt == NMV2_FMT_DEPTH16_UNORM) {
        float c = clamp01(v);
        uint32_t u = (uint32_t)(c * 65535.0f + 0.5f);
        return (u > 65535u) ? 65535u : u;
    }
    return pack_d32_clear(v);
}

/* Mesa freedreno_util.h fd_calc_guardband(offset, scale, is_a8xx=true):
 * Computes 9-bit 3.6 fixed-point log2 guardband clip scale so offscreen giant
 * vector geometry (Maps) is clipped before rasterizer 16-bit fixed-point overflow. */
static uint32_t calc_a830_guardband_adj(float offset, float scale) {
    float abs_s = fabsf(scale);
    if (!(abs_s > 1.0f)) {
        return 0x1FFu;
    }
    /* A8XX guardband limit is [-32768, 32767]. Max safe ratio inside guardband: */
    const float gb_max = 32767.0f;
    float max_extent = gb_max - fabsf(offset);
    if (max_extent < abs_s) {
        return 0u;
    }
    float ratio = max_extent / abs_s;
    if (!(ratio > 1.0f)) {
        return 0u;
    }
    float lg = log2f(ratio);
    if (lg <= 0.0f) return 0u;
    uint32_t fx = (uint32_t)(lg * 64.0f); /* 3.6 fixed point */
    return (fx > 0x1FFu) ? 0x1FFu : fx;
}

static bool chip_id_supported(uint64_t chip_id) {
    return chip_id == 0u ||
           chip_id == NMV2_A830_CHIP_ID ||
           chip_id == NMV2_A830_CHIP_ID_ALT;
}

static uint32_t find_sysval_regid(const nmv2_ir3_shader_t *shader, uint32_t slot) {
    if (!shader) {
        return 0xFCu;
    }
    for (uint32_t i = 0; i < shader->input_count && i < NMV2_MAX_IO; i++) {
        if (shader->inputs[i].sysval && shader->inputs[i].slot == slot) {
            return shader->inputs[i].regid & 0xFFu;
        }
    }
    return 0xFCu;
}

static inline uint32_t shader_branchstack_hw(const nmv2_ir3_shader_t *s) {
    /* Adreno Gen8 pairs branchstack entries; round odd counts up to an even boundary. */
    return s->branchstack_hw ? s->branchstack_hw : ((s->branchstack + 1u) & ~1u);
}

static enum nmv2_adreno_compare_func map_compare_func(uint32_t fn, bool *out_ok) {
    if (fn <= NMV2_FUNC_ALWAYS) {
        *out_ok = true;
        return (enum nmv2_adreno_compare_func)fn;
    }
    *out_ok = false;
    return NMV2_FUNC_ALWAYS;
}

static enum nmv2_a3xx_stencil_op map_stencil_op(uint32_t op, bool *out_ok) {
    if (op <= NMV2_STENCIL6_DECR_WRAP) {
        *out_ok = true;
        return (enum nmv2_a3xx_stencil_op)op;
    }
    *out_ok = false;
    return NMV2_STENCIL6_KEEP;
}

static enum nmv2_a3xx_rb_blend_opcode map_blend_op(uint32_t op, bool *out_ok) {
    if (op <= NMV2_BLEND_MAX_DST_SRC) {
        *out_ok = true;
        return (enum nmv2_a3xx_rb_blend_opcode)op;
    }
    *out_ok = false;
    return NMV2_BLEND_DST_PLUS_SRC;
}

static enum nmv2_rb_factor map_blend_factor(uint32_t factor, bool *out_ok) {
    *out_ok = true;
    switch (factor) {
    case NMV2_BLEND_ZERO:                  return NMV2_FACTOR_ZERO;
    case NMV2_BLEND_ONE:                   return NMV2_FACTOR_ONE;
    case NMV2_BLEND_SRC_COLOR:             return NMV2_FACTOR_SRC_COLOR;
    case NMV2_BLEND_ONE_MINUS_SRC_COLOR:   return NMV2_FACTOR_ONE_MINUS_SRC_COLOR;
    case NMV2_BLEND_SRC_ALPHA:             return NMV2_FACTOR_SRC_ALPHA;
    case NMV2_BLEND_ONE_MINUS_SRC_ALPHA:   return NMV2_FACTOR_ONE_MINUS_SRC_ALPHA;
    case NMV2_BLEND_DST_COLOR:             return NMV2_FACTOR_DST_COLOR;
    case NMV2_BLEND_ONE_MINUS_DST_COLOR:   return NMV2_FACTOR_ONE_MINUS_DST_COLOR;
    case NMV2_BLEND_DST_ALPHA:             return NMV2_FACTOR_DST_ALPHA;
    case NMV2_BLEND_ONE_MINUS_DST_ALPHA:   return NMV2_FACTOR_ONE_MINUS_DST_ALPHA;
    case NMV2_BLEND_SRC_ALPHA_SATURATED:   return NMV2_FACTOR_SRC_ALPHA_SATURATE;
    case NMV2_BLEND_CONSTANT_COLOR:        return NMV2_FACTOR_CONSTANT_COLOR;
    case NMV2_BLEND_ONE_MINUS_CONST_COLOR: return NMV2_FACTOR_ONE_MINUS_CONSTANT_COLOR;
    case NMV2_BLEND_CONSTANT_ALPHA:        return NMV2_FACTOR_CONSTANT_ALPHA;
    case NMV2_BLEND_ONE_MINUS_CONST_ALPHA: return NMV2_FACTOR_ONE_MINUS_CONSTANT_ALPHA;
    /* fix16: SRC1 dual-source factors (contract 15..18 -> rb_factor 20..23,
     * A830 regs + Mesa Turnip parity). Without these the switch fell to
     * default and every draw with an SRC1 factor failed the whole batch
     * (QQ/ANGLE Electron, MyGo Music, Skia subpixel text: status=-1). */
    case NMV2_BLEND_SRC1_COLOR:            return NMV2_FACTOR_SRC1_COLOR;
    case NMV2_BLEND_ONE_MINUS_SRC1_COLOR:  return NMV2_FACTOR_ONE_MINUS_SRC1_COLOR;
    case NMV2_BLEND_SRC1_ALPHA:            return NMV2_FACTOR_SRC1_ALPHA;
    case NMV2_BLEND_ONE_MINUS_SRC1_ALPHA:  return NMV2_FACTOR_ONE_MINUS_SRC1_ALPHA;
    default:
        *out_ok = false;
        return NMV2_FACTOR_ZERO;
    }
}

static enum nmv2_a6xx_tex_filter map_tex_filter(uint32_t f, bool *out_ok) {
    if (f == NMV2_FILTER_NEAREST) {
        *out_ok = true;
        return NMV2_TEX_NEAREST;
    }
    if (f == NMV2_FILTER_LINEAR) {
        *out_ok = true;
        return NMV2_TEX_LINEAR;
    }
    *out_ok = false;
    return NMV2_TEX_NEAREST;
}

static enum nmv2_a6xx_tex_clamp map_tex_clamp(uint32_t mode, bool *out_border, bool *out_ok) {
    *out_ok = true;
    switch (mode) {
    case NMV2_ADDR_CLAMP_TO_EDGE: return NMV2_TEX_CLAMP_TO_EDGE;
    case NMV2_ADDR_REPEAT:        return NMV2_TEX_REPEAT;
    case NMV2_ADDR_MIRROR_REPEAT: return NMV2_TEX_MIRROR_REPEAT;
    case NMV2_ADDR_CLAMP_TO_ZERO:
    case NMV2_ADDR_CLAMP_TO_OPAQUE_BLACK:
    case NMV2_ADDR_CLAMP_TO_OPAQUE_WHITE:
        /* Stage C C.2: every clamp-to-(border-color) variant maps to the
         * hardware CLAMP_TO_BORDER wrap; the specific fast-border color is
         * selected from samp->border_color in nmv2_pm4_pack_samp_desc_a830. */
        if (out_border) *out_border = true;
        return NMV2_TEX_CLAMP_TO_BORDER;
    default:
        *out_ok = false;
        return NMV2_TEX_CLAMP_TO_EDGE;
    }
}

/* Stage C C.5 (AGX-RULING-StageC-C5 §2): emit the four SP_xS_PVT_MEM_*
 * registers via the pure-C pvtmem isolation layer (nmv2_pvtmem.h). scratch_iova
 * comes from the grow-only scratch pool (nmv2_pvtmem_pool); when it is 0 the
 * encoder zero-disables all four registers, matching the pre-C.5 hard-zeroed
 * state. The pool/BO wiring that supplies a non-zero scratch_iova is a
 * metal_spi (NMV2CommandBuffer.mm / NMV2Device) integration step verified on
 * the 204 build host (AGX-SPEC §0.2). */
static nmv2_status_t emit_stage_pvtmem(nmv2_pm4_stream_t *stream,
                                       uint32_t reg_param, uint32_t reg_base,
                                       uint32_t reg_size, uint32_t reg_stack,
                                       uint32_t pvtmem_size, bool pvtmem_per_wave,
                                       nmv2_stage_t stage, uint64_t scratch_iova) {
    uint32_t param = 0u, size = 0u, stack = 0u;
    uint64_t base = 0ULL;
    nmv2_status_t st = nmv2_pvtmem_encode(pvtmem_size, pvtmem_per_wave, stage,
                                          scratch_iova, &param, &base, &size, &stack);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg(stream, reg_param, param);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg64(stream, reg_base, base);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg(stream, reg_size, size);
    if (st != NMV2_OK) return st;
    return nmv2_pm4_emit_reg(stream, reg_stack, stack);
}

static void pack_r2d_clear_color(const nmv2_a830_format_info_t *finfo,
                                 const float clear_color[4],
                                 uint32_t out_dw[4]) {
    memset(out_dw, 0, sizeof(uint32_t) * 4u);
    if (!finfo || !clear_color) {
        return;
    }

    if (finfo->r2d_ifmt == NMV2_R2D_UNORM8 || finfo->r2d_ifmt == NMV2_R2D_UNORM8_SRGB) {
        for (uint32_t i = 0; i < 4u; i++) {
            float val = clear_color[i];
            if (finfo->is_srgb && i < 3u) {
                val = linear_to_srgb(val);
            }
            out_dw[i] = pack_unorm8(val);
        }
    } else if (finfo->r2d_ifmt == NMV2_R2D_FLOAT16) {
        for (uint32_t i = 0; i < 4u; i++) {
            out_dw[i] = f32_to_f16_rtz(clear_color[i]);
        }
    } else {
        for (uint32_t i = 0; i < 4u; i++) {
            out_dw[i] = f32_bits(clear_color[i]);
        }
    }
}

/* W2 r8: GMEM RB_RESOLVE clear value is the attachment's packed texel (GMEM layout = WZYX, component order),
 * not R2D's one-channel-per-dword. Per-dword packing put only R (0x33) in dw0 -> BGRA8 p1_out=0x00330000. */
static void pack_gmem_clear_color(const nmv2_a830_format_info_t *finfo,
                                  const float clear_color[4],
                                  uint32_t out_dw[4]) {
    uint32_t ch[4];
    pack_r2d_clear_color(finfo, clear_color, ch);
    memset(out_dw, 0, sizeof(uint32_t) * 4u);
    if (!finfo || !clear_color) {
        return;
    }
    const uint32_t bpp = finfo->bpp;
    if (finfo->r2d_ifmt == NMV2_R2D_UNORM8 || finfo->r2d_ifmt == NMV2_R2D_UNORM8_SRGB ||
        finfo->r2d_ifmt == NMV2_R2D_INT8) {
        for (uint32_t i = 0; i < bpp && i < 4u; i++) {
            out_dw[0] |= (ch[i] & 0xFFu) << (8u * i);
        }
    } else if (finfo->r2d_ifmt == NMV2_R2D_FLOAT16) {
        for (uint32_t i = 0; i < bpp / 2u && i < 4u; i++) {
            out_dw[i / 2u] |= (ch[i] & 0xFFFFu) << (16u * (i & 1u));
        }
    } else {
        for (uint32_t i = 0; i < bpp / 4u && i < 4u; i++) {
            out_dw[i] = ch[i];
        }
    }
}

static enum nmv2_a6xx_state_block stage_shader_block(uint32_t stage) {
    switch (stage) {
    case NMV2_STAGE_VERTEX:   return NMV2_SB6_VS_SHADER;
    case NMV2_STAGE_FRAGMENT: return NMV2_SB6_FS_SHADER;
    case NMV2_STAGE_COMPUTE:  return NMV2_SB6_CS_SHADER;
    default:                  return NMV2_SB6_VS_SHADER;
    }
}

static uint32_t stage_load_opcode(uint32_t stage) {
    if (stage == NMV2_STAGE_VERTEX) {
        return NMV2_CP_LOAD_STATE6_GEOM;
    }
    if (stage == NMV2_STAGE_COMPUTE) {
        return NMV2_CP_LOAD_STATE6;
    }
    return NMV2_CP_LOAD_STATE6_FRAG;
}

static enum nmv2_a6xx_state_block stage_tex_block(uint32_t stage) {
    switch (stage) {
    case NMV2_STAGE_VERTEX:   return NMV2_SB6_VS_TEX;
    case NMV2_STAGE_FRAGMENT: return NMV2_SB6_FS_TEX;
    case NMV2_STAGE_COMPUTE:  return NMV2_SB6_CS_TEX;
    default:                  return NMV2_SB6_FS_TEX;
    }
}

static void pack_buffer_uav_desc_a830(uint64_t iova,
                                      uint64_t size_bytes,
                                      uint32_t out_dw[NMV2_A830_TEX_DESC_DWORDS]) {
    memset(out_dw, 0, sizeof(uint32_t) * NMV2_A830_TEX_DESC_DWORDS);
    uint64_t elements = size_bytes / 4u;
    if (elements == 0u) elements = 1u;
    if (elements > 0xFFFFFFFFULL) elements = 0xFFFFFFFFULL;
    uint32_t el = (uint32_t)elements;
    out_dw[0] = (uint32_t)(iova & 0xFFFFFFFFu);
    out_dw[1] = ((uint32_t)(iova >> 32) & 0x1FFFFu) |
                (((uint32_t)NMV2_TEX_BUFFER & 0x7u) << 17) |
                (1u << 20); /* STRUCTSIZETEXELS = 1 */
    out_dw[2] = el;
    out_dw[3] = nmv2_a8xx_tex_memobj_3(NMV2_FMT6_32_UINT, NMV2_SWAP_WZYX,
                                       NMV2_A8XX_SWIZ_X, NMV2_A8XX_SWIZ_Y,
                                       NMV2_A8XX_SWIZ_Z, NMV2_A8XX_SWIZ_W);
    out_dw[4] = nmv2_a8xx_tex_memobj_4(NMV2_TILE6_LINEAR, 0u, 0u, 0u, 0u, 0u);
}

static nmv2_status_t emit_const_load_direct(nmv2_pm4_stream_t *stream,
                                            uint32_t stage,
                                            uint32_t dst_vec4,
                                            uint32_t size_vec4,
                                            const uint32_t *dwords) {
    if (size_vec4 == 0u || !dwords) {
        return NMV2_OK;
    }
    uint32_t payload_dwords = size_vec4 * 4u;
    if (payload_dwords > 1024u) {
        return NMV2_ERR_CAPACITY;
    }

    uint32_t pkt[3u + 1024u];
    pkt[0] = nmv2_a8xx_load_state6_0(dst_vec4,
                                     NMV2_ST6_CONSTANTS,
                                     NMV2_SS6_DIRECT,
                                     stage_shader_block(stage),
                                     size_vec4);
    pkt[1] = 0u;
    pkt[2] = 0u;
    memcpy(&pkt[3], dwords, (size_t)payload_dwords * sizeof(uint32_t));
    return nmv2_pm4_emit_pkt7(stream, stage_load_opcode(stage), pkt, 3u + payload_dwords);
}

static nmv2_status_t emit_const_load_indirect(nmv2_pm4_stream_t *stream,
                                              uint32_t stage,
                                              uint32_t dst_vec4,
                                              uint32_t size_vec4,
                                              uint64_t src_iova) {
    if (size_vec4 == 0u || src_iova == 0u || (src_iova & 0xFu) != 0u) {
        return NMV2_ERR_INVALID_ARG;
    }
    uint32_t pkt[3] = {
        nmv2_a8xx_load_state6_0(dst_vec4,
                                NMV2_ST6_CONSTANTS,
                                NMV2_SS6_INDIRECT,
                                stage_shader_block(stage),
                                size_vec4),
        (uint32_t)(src_iova & 0xFFFFFFFFu),
        (uint32_t)(src_iova >> 32)
    };
    return nmv2_pm4_emit_pkt7(stream, stage_load_opcode(stage), pkt, 3u);
}

static void fill_cs_driver_params(const nmv2_ir3_shader_t *shader,
                                  const nmv2_compute_dispatch_desc_t *disp,
                                  uint32_t dp[16]) {
    memset(dp, 0, sizeof(uint32_t) * 16u);
    if (!shader || !disp) {
        return;
    }
    uint32_t sg = shader->subgroup_size ? shader->subgroup_size
                                        : (shader->double_threadsize ? 128u : 64u);
    uint32_t sg_shift = 0u;
    while ((1u << sg_shift) < sg && sg_shift < 10u) {
        sg_shift++;
    }
    /* Matches Mesa struct ir3_driver_params_cs (4 vec4s = 64 bytes) */
    dp[0]  = disp->threadgroups[0];
    dp[1]  = disp->threadgroups[1];
    dp[2]  = disp->threadgroups[2];
    dp[3]  = 3u; /* work_dim */
    dp[7]  = sg;
    dp[8]  = disp->threads_per_tg[0];
    dp[9]  = disp->threads_per_tg[1];
    dp[10] = disp->threads_per_tg[2];
    dp[11] = sg_shift;
}

static void fill_vs_driver_params(const nmv2_draw_desc_t *draw, uint32_t dp[40]) {
    memset(dp, 0, sizeof(uint32_t) * 40u);
    if (!draw) {
        return;
    }
    /* Matches Mesa struct ir3_driver_params_vs (40 dwords = 160 bytes) */
    dp[0] = 0u; /* draw_id */
    dp[1] = draw->indexed ? (uint32_t)draw->base_vertex : draw->vertex_start;
    dp[2] = draw->base_instance;
    dp[3] = draw->vertex_count;
    dp[4] = draw->indexed ? 0xFFFFFFFFu : 0u;
}

/* Emit bindful A6XX_UBO descriptors (ST6_UBO, A6xx..A8xx) so dynamic-offset
 * nir_load_ubo -> nir_lower_ubo_vec4 -> ldc reads valid UBO base/size slots.
 * Matches Mesa fd6_const.cc:fd6_emit_ubos() & a6xx_descriptors.xml:A6XX_UBO. */
static nmv2_status_t emit_stage_ubo_descs(nmv2_pm4_stream_t *stream,
                                          const nmv2_ir3_shader_t *shader,
                                          const nmv2_bound_buffer_t *buffers,
                                          uint32_t buffer_mask) {
    if (!shader || shader->uses_bindless || !buffers || buffer_mask == 0u) {
        return NMV2_OK;
    }

    uint32_t max_slots = (NMV2_MAX_STAGE_BUFFERS < 16u) ? NMV2_MAX_STAGE_BUFFERS : 16u;
    uint32_t num_ubos = 0u;
    for (uint32_t i = 0u; i < max_slots; i++) {
        if ((buffer_mask & (1u << i)) != 0u && buffers[i].iova != 0u) {
            num_ubos = i + 1u;
        }
    }
    if (num_ubos == 0u) {
        return NMV2_OK;
    }

    uint32_t pkt[3u + 16u * 2u];
    pkt[0] = nmv2_a8xx_load_state6_0(0u, NMV2_ST6_UBO, NMV2_SS6_DIRECT,
                                     stage_shader_block(shader->stage), num_ubos);
    pkt[1] = 0u;
    pkt[2] = 0u;
    for (uint32_t i = 0u; i < num_ubos; i++) {
        if ((buffer_mask & (1u << i)) != 0u && buffers[i].iova != 0u) {
            uint64_t va = buffers[i].iova;
            uint64_t sz_bytes = buffers[i].size ? buffers[i].size : (uint64_t)buffers[i].inline_size;
            uint64_t sz_vec4 = sz_bytes ? ((sz_bytes + 15ULL) / 16ULL) : 1ULL;
            if (sz_vec4 > 0x7FFFULL) {
                sz_vec4 = 0x7FFFULL;
            }
            pkt[3u + i * 2u + 0u] = (uint32_t)(va & 0xFFFFFFFFu);
            pkt[3u + i * 2u + 1u] =
                ((uint32_t)(va >> 32) & 0x1FFFFu) | ((uint32_t)sz_vec4 << 17);
        } else {
            pkt[3u + i * 2u + 0u] = 0u;
            pkt[3u + i * 2u + 1u] = 0u;
        }
    }

    uint32_t opcode = (shader->stage == NMV2_STAGE_VERTEX)
                          ? NMV2_CP_LOAD_STATE6_GEOM
                          : NMV2_CP_LOAD_STATE6_FRAG;
    return nmv2_pm4_emit_pkt7(stream, opcode, pkt, 3u + num_ubos * 2u);
}

static nmv2_status_t emit_shader_const_ranges(nmv2_pm4_stream_t *stream,
                                              const nmv2_ir3_shader_t *shader,
                                              const nmv2_bound_buffer_t *buffers,
                                              uint32_t buffer_mask,
                                              const nmv2_draw_desc_t *draw,
                                              const nmv2_compute_dispatch_desc_t *disp) {
    if (!shader) {
        return NMV2_OK;
    }

    nmv2_status_t ubo_st = emit_stage_ubo_descs(stream, shader, buffers, buffer_mask);
    if (ubo_st != NMV2_OK) {
        return ubo_st;
    }

    if (shader->imm_values && shader->imm_words > 0u) {
        uint32_t vec4s = (shader->imm_words + 3u) / 4u;
        if (vec4s > 256u) {
            return NMV2_ERR_CAPACITY;
        }
        uint32_t buf[1024];
        memset(buf, 0, (size_t)vec4s * 16u);
        memcpy(buf, shader->imm_values, (size_t)shader->imm_words * sizeof(uint32_t));
        nmv2_status_t st = emit_const_load_direct(stream, shader->stage,
                                                  shader->imm_offset_vec4, vec4s, buf);
        if (st != NMV2_OK) return st;
    }

    bool emitted_dp_from_ubo = false;
    for (uint32_t i = 0; i < shader->ubo_range_count && i < NMV2_MAX_UBO_RANGES; i++) {
        const nmv2_ir3_const_range_t *cr = &shader->ubo_ranges[i];
        if (cr->src_end_bytes <= cr->src_begin_bytes) {
            continue;
        }
        uint32_t range_bytes = cr->src_end_bytes - cr->src_begin_bytes;
        uint32_t vec4s = (range_bytes + 15u) / 16u;
        if (vec4s > 256u) {
            return NMV2_ERR_CAPACITY;
        }
        if (cr->binding == NMV2_UBO_BINDING_DRIVER_PARAMS) {
            const uint8_t *dp_bytes = NULL;
            uint32_t dp_total_bytes = 0u;
            uint32_t cs_dp[16];
            uint32_t vs_dp[40];
            if (disp) {
                fill_cs_driver_params(shader, disp, cs_dp);
                dp_bytes = (const uint8_t *)cs_dp;
                dp_total_bytes = (uint32_t)sizeof(cs_dp);
            } else if (draw) {
                fill_vs_driver_params(draw, vs_dp);
                dp_bytes = (const uint8_t *)vs_dp;
                dp_total_bytes = (uint32_t)sizeof(vs_dp);
            } else {
                return NMV2_ERR_INVALID_ARG;
            }

            uint32_t scratch[1024];
            memset(scratch, 0, (size_t)vec4s * 16u);
            if (cr->src_begin_bytes < dp_total_bytes) {
                uint32_t avail = dp_total_bytes - cr->src_begin_bytes;
                uint32_t end_b = (cr->src_end_bytes < dp_total_bytes)
                                     ? cr->src_end_bytes
                                     : dp_total_bytes;
                uint32_t copy_bytes = end_b - cr->src_begin_bytes;
                if (copy_bytes > avail) copy_bytes = avail;
                if (copy_bytes > vec4s * 16u) copy_bytes = vec4s * 16u;
                memcpy(scratch, dp_bytes + cr->src_begin_bytes, copy_bytes);
            }
            nmv2_status_t st = emit_const_load_direct(stream, shader->stage,
                                                      cr->dst_vec4_offset, vec4s, scratch);
            if (st != NMV2_OK) return st;
            emitted_dp_from_ubo = true;
            continue;
        }
        if (cr->binding >= NMV2_MAX_STAGE_BUFFERS ||
            !(buffer_mask & (1u << cr->binding))) {
            return NMV2_ERR_INVALID_ARG;
        }

        const nmv2_bound_buffer_t *bb = &buffers[cr->binding];
        if (bb->inline_data && bb->inline_size > 0u) {
            uint32_t scratch[1024];
            memset(scratch, 0, (size_t)vec4s * 16u);
            if (cr->src_begin_bytes < bb->inline_size) {
                uint32_t avail = bb->inline_size - cr->src_begin_bytes;
                uint32_t copy_bytes = vec4s * 16u;
                if (avail < copy_bytes) copy_bytes = avail;
                memcpy(scratch,
                       (const uint8_t *)bb->inline_data + cr->src_begin_bytes,
                       copy_bytes);
            }
            nmv2_status_t st = emit_const_load_direct(stream, shader->stage,
                                                      cr->dst_vec4_offset, vec4s, scratch);
            if (st != NMV2_OK) return st;
        } else if (bb->iova != 0u) {
            uint64_t src_va = bb->iova + (uint64_t)cr->src_begin_bytes;
            if ((src_va & 0xFu) != 0u) {
                return NMV2_ERR_INVALID_ARG;
            }
            nmv2_status_t st = emit_const_load_indirect(stream, shader->stage,
                                                        cr->dst_vec4_offset, vec4s, src_va);
            if (st != NMV2_OK) return st;
        } else {
            return NMV2_ERR_INVALID_ARG;
        }
    }

    if (shader->driver_params_words > 0u && draw) {
        if (!emitted_dp_from_ubo) {
            uint32_t dp_vec4s = (shader->driver_params_words + 3u) / 4u;
            if (dp_vec4s > 4u) {
                return NMV2_ERR_CAPACITY;
            }
            uint32_t dp[16];
            memset(dp, 0, sizeof(dp));
            dp[0] = draw->indexed ? (uint32_t)draw->base_vertex : draw->vertex_start;
            dp[1] = draw->base_instance;
            dp[2] = 0u; /* draw_id */
            dp[3] = draw->indexed ? 0xFFFFFFFFu : 0u;
            if (dp_vec4s >= 2u) {
                dp[4] = f32_bits((float)(draw->viewport.width * 0.5));
                dp[5] = f32_bits((float)(draw->viewport.height * 0.5));
                dp[6] = f32_bits((float)draw->viewport.origin_x);
                dp[7] = f32_bits((float)draw->viewport.origin_y);
            }
            nmv2_status_t st = emit_const_load_direct(stream, shader->stage,
                                                      shader->driver_params_vec4_offset,
                                                      dp_vec4s, dp);
            if (st != NMV2_OK) return st;
        }
    } else if (disp) {
        if (shader->driver_params_words > 0u) {
            if (!emitted_dp_from_ubo) {
                uint32_t dp_vec4s = (shader->driver_params_words + 3u) / 4u;
                if (dp_vec4s > 4u) {
                    return NMV2_ERR_CAPACITY;
                }
                uint32_t dp[16];
                fill_cs_driver_params(shader, disp, dp);
                nmv2_status_t st = emit_const_load_direct(stream, shader->stage,
                                                          shader->driver_params_vec4_offset,
                                                          dp_vec4s, dp);
                if (st != NMV2_OK) return st;
            }
        } else if (!emitted_dp_from_ubo) {
            if (shader->cs_const_num_workgroups_vec4 != 0u) {
                uint32_t nw[4] = {
                    disp->threadgroups[0], disp->threadgroups[1], disp->threadgroups[2], 3u
                };
                nmv2_status_t st = emit_const_load_direct(stream, shader->stage,
                                                          shader->cs_const_num_workgroups_vec4,
                                                          1u, nw);
                if (st != NMV2_OK) return st;
            }
            if (shader->cs_const_local_size_vec4 != 0u) {
                uint32_t ls[4] = {
                    disp->threads_per_tg[0], disp->threads_per_tg[1], disp->threads_per_tg[2], 0u
                };
                nmv2_status_t st = emit_const_load_direct(stream, shader->stage,
                                                          shader->cs_const_local_size_vec4,
                                                          1u, ls);
                if (st != NMV2_OK) return st;
            }
        }
    }

    return NMV2_OK;
}

static enum nmv2_pc_di_primtype map_prim_type(uint32_t prim_type, bool *out_ok) {
    *out_ok = true;
    switch (prim_type) {
    case NMV2_PRIM_POINT:          return NMV2_DI_PT_POINTLIST;
    case NMV2_PRIM_LINE:           return NMV2_DI_PT_LINELIST;
    case NMV2_PRIM_LINE_STRIP:     return NMV2_DI_PT_LINESTRIP;
    case NMV2_PRIM_TRIANGLE:       return NMV2_DI_PT_TRILIST;
    case NMV2_PRIM_TRIANGLE_STRIP: return NMV2_DI_PT_TRISTRIP;
    default:
        *out_ok = false;
        return NMV2_DI_PT_NONE;
    }
}

/* -------------------------------------------------------------------------- */
/* Public Packet Framing & Validator                                          */
/* -------------------------------------------------------------------------- */

bool nmv2_pm4_type4_header(uint32_t reg, uint32_t count, uint32_t *out_header) {
    if (!out_header || reg > 0x3FFFFu || count == 0u || count > 127u ||
        (count - 1u) > (0x3FFFFu - reg)) {
        return false;
    }
    *out_header = 0x40000000u |
                  count |
                  (pm4_odd_parity(count) << 7) |
                  (reg << 8) |
                  (pm4_odd_parity(reg) << 27);
    return true;
}

bool nmv2_pm4_type7_header(uint32_t opcode, uint32_t count, uint32_t *out_header) {
    if (!out_header || opcode > 127u || count > 0x3FFFu) {
        return false;
    }
    *out_header = 0x70000000u |
                  count |
                  (pm4_odd_parity(count) << 15) |
                  (opcode << 16) |
                  (pm4_odd_parity(opcode) << 23);
    return true;
}

bool nmv2_pm4_plan(const uint32_t *words, size_t word_count, nmv2_pm4_packet_info_t *out_info) {
    if (!words || word_count == 0u || !out_info) {
        return false;
    }
    uint32_t hdr = words[0];
    uint32_t pkt_type = hdr >> 28;
    uint32_t expected_hdr = 0u;

    memset(out_info, 0, sizeof(*out_info));
    if (pkt_type == 4u) {
        uint32_t count = hdr & 0x7Fu;
        uint32_t reg = (hdr >> 8) & 0x3FFFFu;
        if (!nmv2_pm4_type4_header(reg, count, &expected_hdr) || expected_hdr != hdr) {
            return false;
        }
        if ((size_t)count + 1u > word_count) {
            return false;
        }
        out_info->is_type7 = false;
        out_info->header = hdr;
        out_info->reg_or_opcode = reg;
        out_info->payload_words = count;
        out_info->total_words = count + 1u;
        return true;
    }
    if (pkt_type == 7u) {
        uint32_t count = hdr & 0x3FFFu;
        uint32_t opcode = (hdr >> 16) & 0x7Fu;
        if (!nmv2_pm4_type7_header(opcode, count, &expected_hdr) || expected_hdr != hdr) {
            return false;
        }
        if ((size_t)count + 1u > word_count) {
            return false;
        }
        out_info->is_type7 = true;
        out_info->header = hdr;
        out_info->reg_or_opcode = opcode;
        out_info->payload_words = count;
        out_info->total_words = count + 1u;
        return true;
    }
    return false;
}

/* fix14 §1A.2 ①: ASTC 2D block decoder. Returns the FMT6 encoding for `pixel_format` when it is
 * one of the 14 standard ASTC block sizes (sRGB 186..200 / LDR 204..218 / HDR 222..236), else
 * 0xFFFFFFFFu. `is_srgb` reports the sRGB view only. All ASTC blocks are 16 bytes. */
static uint32_t nmv2_a830_astc_fmt6(uint32_t pixel_format, uint32_t *out_bw, uint32_t *out_bh,
                                    bool *out_is_srgb) {
    if (out_bw) *out_bw = 0u;
    if (out_bh) *out_bh = 0u;
    if (out_is_srgb) *out_is_srgb = false;
    uint32_t bw = 0u, bh = 0u;
    switch (pixel_format) {
    /* sRGB views (MTLPixelFormat 186..200) */
    case NMV2_FMT_ASTC_4X4_SRGB:   bw = 4u;  bh = 4u;  break;
    case NMV2_FMT_ASTC_5X4_SRGB:   bw = 5u;  bh = 4u;  break;
    case NMV2_FMT_ASTC_5X5_SRGB:   bw = 5u;  bh = 5u;  break;
    case NMV2_FMT_ASTC_6X5_SRGB:   bw = 6u;  bh = 5u;  break;
    case NMV2_FMT_ASTC_6X6_SRGB:   bw = 6u;  bh = 6u;  break;
    case NMV2_FMT_ASTC_8X5_SRGB:   bw = 8u;  bh = 5u;  break;
    case NMV2_FMT_ASTC_8X6_SRGB:   bw = 8u;  bh = 6u;  break;
    case NMV2_FMT_ASTC_8X8_SRGB:   bw = 8u;  bh = 8u;  break;
    case NMV2_FMT_ASTC_10X5_SRGB:  bw = 10u; bh = 5u;  break;
    case NMV2_FMT_ASTC_10X6_SRGB:  bw = 10u; bh = 6u;  break;
    case NMV2_FMT_ASTC_10X8_SRGB:  bw = 10u; bh = 8u;  break;
    case NMV2_FMT_ASTC_10X10_SRGB: bw = 10u; bh = 10u; break;
    case NMV2_FMT_ASTC_12X10_SRGB: bw = 12u; bh = 10u; break;
    case NMV2_FMT_ASTC_12X12_SRGB: bw = 12u; bh = 12u; break;
    /* LDR views (204..218) */
    case NMV2_FMT_ASTC_4X4_LDR:    bw = 4u;  bh = 4u;  break;
    case NMV2_FMT_ASTC_5X4_LDR:    bw = 5u;  bh = 4u;  break;
    case NMV2_FMT_ASTC_5X5_LDR:    bw = 5u;  bh = 5u;  break;
    case NMV2_FMT_ASTC_6X5_LDR:    bw = 6u;  bh = 5u;  break;
    case NMV2_FMT_ASTC_6X6_LDR:    bw = 6u;  bh = 6u;  break;
    case NMV2_FMT_ASTC_8X5_LDR:    bw = 8u;  bh = 5u;  break;
    case NMV2_FMT_ASTC_8X6_LDR:    bw = 8u;  bh = 6u;  break;
    case NMV2_FMT_ASTC_8X8_LDR:    bw = 8u;  bh = 8u;  break;
    case NMV2_FMT_ASTC_10X5_LDR:   bw = 10u; bh = 5u;  break;
    case NMV2_FMT_ASTC_10X6_LDR:   bw = 10u; bh = 6u;  break;
    case NMV2_FMT_ASTC_10X8_LDR:   bw = 10u; bh = 8u;  break;
    case NMV2_FMT_ASTC_10X10_LDR:  bw = 10u; bh = 10u; break;
    case NMV2_FMT_ASTC_12X10_LDR:  bw = 12u; bh = 10u; break;
    case NMV2_FMT_ASTC_12X12_LDR:  bw = 12u; bh = 12u; break;
    /* HDR views (222..236) */
    case NMV2_FMT_ASTC_4X4_HDR:    bw = 4u;  bh = 4u;  break;
    case NMV2_FMT_ASTC_5X4_HDR:    bw = 5u;  bh = 4u;  break;
    case NMV2_FMT_ASTC_5X5_HDR:    bw = 5u;  bh = 5u;  break;
    case NMV2_FMT_ASTC_6X5_HDR:    bw = 6u;  bh = 5u;  break;
    case NMV2_FMT_ASTC_6X6_HDR:    bw = 6u;  bh = 6u;  break;
    case NMV2_FMT_ASTC_8X5_HDR:    bw = 8u;  bh = 5u;  break;
    case NMV2_FMT_ASTC_8X6_HDR:    bw = 8u;  bh = 6u;  break;
    case NMV2_FMT_ASTC_8X8_HDR:    bw = 8u;  bh = 8u;  break;
    case NMV2_FMT_ASTC_10X5_HDR:   bw = 10u; bh = 5u;  break;
    case NMV2_FMT_ASTC_10X6_HDR:   bw = 10u; bh = 6u;  break;
    case NMV2_FMT_ASTC_10X8_HDR:   bw = 10u; bh = 8u;  break;
    case NMV2_FMT_ASTC_10X10_HDR:  bw = 10u; bh = 10u; break;
    case NMV2_FMT_ASTC_12X10_HDR:  bw = 12u; bh = 10u; break;
    case NMV2_FMT_ASTC_12X12_HDR:  bw = 12u; bh = 12u; break;
    default:
        return 0xFFFFFFFFu;
    }
    /* FMT6 encodes the block footprint only: sRGB / LDR / HDR share one value and select the
     * sRGB decode through the separate is_srgb bit (TEX_MEMOBJ_4), never a distinct fmt. */
    static const uint32_t kFmt6[14] = {
        NMV2_FMT6_ASTC_4x4,   NMV2_FMT6_ASTC_5x4,   NMV2_FMT6_ASTC_5x5,
        NMV2_FMT6_ASTC_6x5,   NMV2_FMT6_ASTC_6x6,   NMV2_FMT6_ASTC_8x5,
        NMV2_FMT6_ASTC_8x6,   NMV2_FMT6_ASTC_8x8,   NMV2_FMT6_ASTC_10x5,
        NMV2_FMT6_ASTC_10x6,  NMV2_FMT6_ASTC_10x8,  NMV2_FMT6_ASTC_10x10,
        NMV2_FMT6_ASTC_12x10, NMV2_FMT6_ASTC_12x12,
    };
    static const uint32_t kBw[14] = {4u, 5u, 5u, 6u, 6u, 8u, 8u, 8u, 10u, 10u, 10u, 10u, 12u, 12u};
    static const uint32_t kBh[14] = {4u, 4u, 5u, 5u, 6u, 5u, 6u, 8u, 5u,  6u,  8u,  10u, 10u, 12u};
    for (uint32_t i = 0u; i < 14u; ++i) {
        if (bw == kBw[i] && bh == kBh[i]) {
            if (out_bw) *out_bw = bw;
            if (out_bh) *out_bh = bh;
            if (out_is_srgb) *out_is_srgb = (pixel_format <= 200u);
            return kFmt6[i];
        }
    }
    return 0xFFFFFFFFu;
}

bool nmv2_a830_format_block_size(uint32_t pixel_format, uint32_t *out_block_w,
                                 uint32_t *out_block_h, uint32_t *out_bytes_per_block) {
    uint32_t bw = 0u, bh = 0u;
    bool srgb = false;
    if (nmv2_a830_astc_fmt6(pixel_format, &bw, &bh, &srgb) == 0xFFFFFFFFu) {
        if (out_block_w) *out_block_w = 1u;
        if (out_block_h) *out_block_h = 1u;
        if (out_bytes_per_block) *out_bytes_per_block = 0u;
        return false;
    }
    if (out_block_w) *out_block_w = bw;
    if (out_block_h) *out_block_h = bh;
    if (out_bytes_per_block) *out_bytes_per_block = 16u;
    return true;
}

nmv2_status_t nmv2_a830_map_pixel_format(uint32_t pixel_format, nmv2_a830_format_info_t *out_info) {
    if (!out_info) {
        return NMV2_ERR_INVALID_ARG;
    }
    memset(out_info, 0, sizeof(*out_info));

    switch (pixel_format) {
    case NMV2_FMT_A8_UNORM:
        out_info->fmt = NMV2_FMT6_A8_UNORM;
        out_info->swap = NMV2_SWAP_WZYX;
        out_info->r2d_ifmt = NMV2_R2D_UNORM8;
        out_info->a2d_out_type = NMV2_OUTPUT_IFMT_2D_FLOAT;
        out_info->bpp = 1u;
        return NMV2_OK;

    case NMV2_FMT_R8_UNORM:
        out_info->fmt = NMV2_FMT6_8_UNORM;
        out_info->swap = NMV2_SWAP_WZYX;
        out_info->r2d_ifmt = NMV2_R2D_UNORM8;
        out_info->a2d_out_type = NMV2_OUTPUT_IFMT_2D_FLOAT;
        out_info->bpp = 1u;
        return NMV2_OK;

    case NMV2_FMT_R8_SNORM:
        out_info->fmt = NMV2_FMT6_8_SNORM;
        out_info->swap = NMV2_SWAP_WZYX;
        out_info->r2d_ifmt = NMV2_R2D_SNORM8;
        out_info->a2d_out_type = NMV2_OUTPUT_IFMT_2D_FLOAT;
        out_info->bpp = 1u;
        return NMV2_OK;

    case NMV2_FMT_R8_UINT:
        out_info->fmt = NMV2_FMT6_8_UINT;
        out_info->swap = NMV2_SWAP_WZYX;
        out_info->r2d_ifmt = NMV2_R2D_INT8;
        out_info->a2d_out_type = NMV2_OUTPUT_IFMT_2D_UINT;
        out_info->bpp = 1u;
        return NMV2_OK;

    case NMV2_FMT_R8_SINT:
        out_info->fmt = NMV2_FMT6_8_SINT;
        out_info->swap = NMV2_SWAP_WZYX;
        out_info->r2d_ifmt = NMV2_R2D_INT8;
        out_info->a2d_out_type = NMV2_OUTPUT_IFMT_2D_SINT;
        out_info->bpp = 1u;
        return NMV2_OK;

    case NMV2_FMT_R16_UNORM:
        out_info->fmt = NMV2_FMT6_16_UNORM;
        out_info->swap = NMV2_SWAP_WZYX;
        out_info->r2d_ifmt = NMV2_R2D_FLOAT32;
        out_info->a2d_out_type = NMV2_OUTPUT_IFMT_2D_FLOAT;
        out_info->bpp = 2u;
        return NMV2_OK;

    case NMV2_FMT_R16_SNORM:
        out_info->fmt = NMV2_FMT6_16_SNORM;
        out_info->swap = NMV2_SWAP_WZYX;
        out_info->r2d_ifmt = NMV2_R2D_FLOAT32;
        out_info->a2d_out_type = NMV2_OUTPUT_IFMT_2D_FLOAT;
        out_info->bpp = 2u;
        return NMV2_OK;

    case NMV2_FMT_R16_UINT:
        out_info->fmt = NMV2_FMT6_16_UINT;
        out_info->swap = NMV2_SWAP_WZYX;
        out_info->r2d_ifmt = NMV2_R2D_INT16;
        out_info->a2d_out_type = NMV2_OUTPUT_IFMT_2D_UINT;
        out_info->bpp = 2u;
        return NMV2_OK;

    case NMV2_FMT_R16_SINT:
        out_info->fmt = NMV2_FMT6_16_SINT;
        out_info->swap = NMV2_SWAP_WZYX;
        out_info->r2d_ifmt = NMV2_R2D_INT16;
        out_info->a2d_out_type = NMV2_OUTPUT_IFMT_2D_SINT;
        out_info->bpp = 2u;
        return NMV2_OK;

    case NMV2_FMT_R16_FLOAT:
        out_info->fmt = NMV2_FMT6_16_FLOAT;
        out_info->swap = NMV2_SWAP_WZYX;
        out_info->r2d_ifmt = NMV2_R2D_FLOAT16;
        out_info->a2d_out_type = NMV2_OUTPUT_IFMT_2D_FLOAT;
        out_info->bpp = 2u;
        out_info->is_float = true;
        return NMV2_OK;

    case NMV2_FMT_RG8_UNORM:
        out_info->fmt = NMV2_FMT6_8_8_UNORM;
        out_info->swap = NMV2_SWAP_WZYX;
        out_info->r2d_ifmt = NMV2_R2D_UNORM8;
        out_info->a2d_out_type = NMV2_OUTPUT_IFMT_2D_FLOAT;
        out_info->bpp = 2u;
        return NMV2_OK;

    case NMV2_FMT_RG8_SNORM:
        out_info->fmt = NMV2_FMT6_8_8_SNORM;
        out_info->swap = NMV2_SWAP_WZYX;
        out_info->r2d_ifmt = NMV2_R2D_SNORM8;
        out_info->a2d_out_type = NMV2_OUTPUT_IFMT_2D_FLOAT;
        out_info->bpp = 2u;
        return NMV2_OK;

    case NMV2_FMT_RG8_UINT:
        out_info->fmt = NMV2_FMT6_8_8_UINT;
        out_info->swap = NMV2_SWAP_WZYX;
        out_info->r2d_ifmt = NMV2_R2D_INT8;
        out_info->a2d_out_type = NMV2_OUTPUT_IFMT_2D_UINT;
        out_info->bpp = 2u;
        return NMV2_OK;

    case NMV2_FMT_RG8_SINT:
        out_info->fmt = NMV2_FMT6_8_8_SINT;
        out_info->swap = NMV2_SWAP_WZYX;
        out_info->r2d_ifmt = NMV2_R2D_INT8;
        out_info->a2d_out_type = NMV2_OUTPUT_IFMT_2D_SINT;
        out_info->bpp = 2u;
        return NMV2_OK;

    case NMV2_FMT_R32_UINT:
        out_info->fmt = NMV2_FMT6_32_UINT;
        out_info->swap = NMV2_SWAP_WZYX;
        out_info->r2d_ifmt = NMV2_R2D_INT32;
        out_info->a2d_out_type = NMV2_OUTPUT_IFMT_2D_UINT;
        out_info->bpp = 4u;
        return NMV2_OK;

    case NMV2_FMT_R32_SINT:
        out_info->fmt = NMV2_FMT6_32_SINT;
        out_info->swap = NMV2_SWAP_WZYX;
        out_info->r2d_ifmt = NMV2_R2D_INT32;
        out_info->a2d_out_type = NMV2_OUTPUT_IFMT_2D_SINT;
        out_info->bpp = 4u;
        return NMV2_OK;

    case NMV2_FMT_R32_FLOAT:
        out_info->fmt = NMV2_FMT6_32_FLOAT;
        out_info->swap = NMV2_SWAP_WZYX;
        out_info->r2d_ifmt = NMV2_R2D_FLOAT32;
        out_info->a2d_out_type = NMV2_OUTPUT_IFMT_2D_FLOAT;
        out_info->bpp = 4u;
        out_info->is_float = true;
        return NMV2_OK;

    case NMV2_FMT_RG16_UNORM:
        out_info->fmt = NMV2_FMT6_16_16_UNORM;
        out_info->swap = NMV2_SWAP_WZYX;
        out_info->r2d_ifmt = NMV2_R2D_FLOAT32;
        out_info->a2d_out_type = NMV2_OUTPUT_IFMT_2D_FLOAT;
        out_info->bpp = 4u;
        return NMV2_OK;

    case NMV2_FMT_RG16_SNORM:
        out_info->fmt = NMV2_FMT6_16_16_SNORM;
        out_info->swap = NMV2_SWAP_WZYX;
        out_info->r2d_ifmt = NMV2_R2D_FLOAT32;
        out_info->a2d_out_type = NMV2_OUTPUT_IFMT_2D_FLOAT;
        out_info->bpp = 4u;
        return NMV2_OK;

    case NMV2_FMT_RG16_UINT:
        out_info->fmt = NMV2_FMT6_16_16_UINT;
        out_info->swap = NMV2_SWAP_WZYX;
        out_info->r2d_ifmt = NMV2_R2D_INT16;
        out_info->a2d_out_type = NMV2_OUTPUT_IFMT_2D_UINT;
        out_info->bpp = 4u;
        return NMV2_OK;

    case NMV2_FMT_RG16_SINT:
        out_info->fmt = NMV2_FMT6_16_16_SINT;
        out_info->swap = NMV2_SWAP_WZYX;
        out_info->r2d_ifmt = NMV2_R2D_INT16;
        out_info->a2d_out_type = NMV2_OUTPUT_IFMT_2D_SINT;
        out_info->bpp = 4u;
        return NMV2_OK;

    case NMV2_FMT_RG16_FLOAT:
        out_info->fmt = NMV2_FMT6_16_16_FLOAT;
        out_info->swap = NMV2_SWAP_WZYX;
        out_info->r2d_ifmt = NMV2_R2D_FLOAT16;
        out_info->a2d_out_type = NMV2_OUTPUT_IFMT_2D_FLOAT;
        out_info->bpp = 4u;
        out_info->is_float = true;
        return NMV2_OK;

    case NMV2_FMT_RGBA8_UNORM:
        out_info->fmt = NMV2_FMT6_8_8_8_8_UNORM;
        out_info->swap = NMV2_SWAP_WZYX;
        out_info->r2d_ifmt = NMV2_R2D_UNORM8;
        out_info->a2d_out_type = NMV2_OUTPUT_IFMT_2D_FLOAT;
        out_info->bpp = 4u;
        return NMV2_OK;

    case NMV2_FMT_RGBA8_SRGB:
        out_info->fmt = NMV2_FMT6_8_8_8_8_UNORM;
        out_info->swap = NMV2_SWAP_WZYX;
        out_info->r2d_ifmt = NMV2_R2D_UNORM8_SRGB;
        out_info->a2d_out_type = NMV2_OUTPUT_IFMT_2D_FLOAT;
        out_info->bpp = 4u;
        out_info->is_srgb = true;
        return NMV2_OK;

    case NMV2_FMT_RGBA8_SNORM:
        out_info->fmt = NMV2_FMT6_8_8_8_8_SNORM;
        out_info->swap = NMV2_SWAP_WZYX;
        out_info->r2d_ifmt = NMV2_R2D_SNORM8;
        out_info->a2d_out_type = NMV2_OUTPUT_IFMT_2D_FLOAT;
        out_info->bpp = 4u;
        return NMV2_OK;

    case NMV2_FMT_RGBA8_UINT:
        out_info->fmt = NMV2_FMT6_8_8_8_8_UINT;
        out_info->swap = NMV2_SWAP_WZYX;
        out_info->r2d_ifmt = NMV2_R2D_INT8;
        out_info->a2d_out_type = NMV2_OUTPUT_IFMT_2D_UINT;
        out_info->bpp = 4u;
        return NMV2_OK;

    case NMV2_FMT_RGBA8_SINT:
        out_info->fmt = NMV2_FMT6_8_8_8_8_SINT;
        out_info->swap = NMV2_SWAP_WZYX;
        out_info->r2d_ifmt = NMV2_R2D_INT8;
        out_info->a2d_out_type = NMV2_OUTPUT_IFMT_2D_SINT;
        out_info->bpp = 4u;
        return NMV2_OK;

    case NMV2_FMT_BGRA8_UNORM:
        out_info->fmt = NMV2_FMT6_8_8_8_8_UNORM;
        out_info->swap = NMV2_SWAP_WXYZ;
        out_info->r2d_ifmt = NMV2_R2D_UNORM8;
        out_info->a2d_out_type = NMV2_OUTPUT_IFMT_2D_FLOAT;
        out_info->bpp = 4u;
        return NMV2_OK;

    case NMV2_FMT_BGRA8_SRGB:
        out_info->fmt = NMV2_FMT6_8_8_8_8_UNORM;
        out_info->swap = NMV2_SWAP_WXYZ;
        out_info->r2d_ifmt = NMV2_R2D_UNORM8_SRGB;
        out_info->a2d_out_type = NMV2_OUTPUT_IFMT_2D_FLOAT;
        out_info->bpp = 4u;
        out_info->is_srgb = true;
        return NMV2_OK;

    case NMV2_FMT_RGB10A2_UNORM:
        out_info->fmt = NMV2_FMT6_10_10_10_2_UNORM_DEST;
        out_info->swap = NMV2_SWAP_WZYX;
        out_info->r2d_ifmt = NMV2_R2D_FLOAT16;
        out_info->a2d_out_type = NMV2_OUTPUT_IFMT_2D_FLOAT;
        out_info->bpp = 4u;
        return NMV2_OK;

    case NMV2_FMT_RGB10A2_UINT:
        out_info->fmt = NMV2_FMT6_10_10_10_2_UINT;
        out_info->swap = NMV2_SWAP_WZYX;
        out_info->r2d_ifmt = NMV2_R2D_INT16;
        out_info->a2d_out_type = NMV2_OUTPUT_IFMT_2D_UINT;
        out_info->bpp = 4u;
        return NMV2_OK;

    case NMV2_FMT_BGR10A2_UNORM:
        out_info->fmt = NMV2_FMT6_10_10_10_2_UNORM_DEST;
        out_info->swap = NMV2_SWAP_WXYZ;
        out_info->r2d_ifmt = NMV2_R2D_FLOAT16;
        out_info->a2d_out_type = NMV2_OUTPUT_IFMT_2D_FLOAT;
        out_info->bpp = 4u;
        return NMV2_OK;

    case NMV2_FMT_RG11B10_FLOAT:
        out_info->fmt = NMV2_FMT6_11_11_10_FLOAT;
        out_info->swap = NMV2_SWAP_WZYX;
        out_info->r2d_ifmt = NMV2_R2D_FLOAT16;
        out_info->a2d_out_type = NMV2_OUTPUT_IFMT_2D_FLOAT;
        out_info->bpp = 4u;
        out_info->is_float = true;
        return NMV2_OK;

    case NMV2_FMT_RG32_UINT:
        out_info->fmt = NMV2_FMT6_32_32_UINT;
        out_info->swap = NMV2_SWAP_WZYX;
        out_info->r2d_ifmt = NMV2_R2D_INT32;
        out_info->a2d_out_type = NMV2_OUTPUT_IFMT_2D_UINT;
        out_info->bpp = 8u;
        return NMV2_OK;

    case NMV2_FMT_RG32_SINT:
        out_info->fmt = NMV2_FMT6_32_32_SINT;
        out_info->swap = NMV2_SWAP_WZYX;
        out_info->r2d_ifmt = NMV2_R2D_INT32;
        out_info->a2d_out_type = NMV2_OUTPUT_IFMT_2D_SINT;
        out_info->bpp = 8u;
        return NMV2_OK;

    case NMV2_FMT_RG32_FLOAT:
        out_info->fmt = NMV2_FMT6_32_32_FLOAT;
        out_info->swap = NMV2_SWAP_WZYX;
        out_info->r2d_ifmt = NMV2_R2D_FLOAT32;
        out_info->a2d_out_type = NMV2_OUTPUT_IFMT_2D_FLOAT;
        out_info->bpp = 8u;
        out_info->is_float = true;
        return NMV2_OK;

    case NMV2_FMT_RGBA16_UNORM:
        out_info->fmt = NMV2_FMT6_16_16_16_16_UNORM;
        out_info->swap = NMV2_SWAP_WZYX;
        out_info->r2d_ifmt = NMV2_R2D_FLOAT32;
        out_info->a2d_out_type = NMV2_OUTPUT_IFMT_2D_FLOAT;
        out_info->bpp = 8u;
        return NMV2_OK;

    case NMV2_FMT_RGBA16_SNORM:
        out_info->fmt = NMV2_FMT6_16_16_16_16_SNORM;
        out_info->swap = NMV2_SWAP_WZYX;
        out_info->r2d_ifmt = NMV2_R2D_FLOAT32;
        out_info->a2d_out_type = NMV2_OUTPUT_IFMT_2D_FLOAT;
        out_info->bpp = 8u;
        return NMV2_OK;

    case NMV2_FMT_RGBA16_UINT:
        out_info->fmt = NMV2_FMT6_16_16_16_16_UINT;
        out_info->swap = NMV2_SWAP_WZYX;
        out_info->r2d_ifmt = NMV2_R2D_INT16;
        out_info->a2d_out_type = NMV2_OUTPUT_IFMT_2D_UINT;
        out_info->bpp = 8u;
        return NMV2_OK;

    case NMV2_FMT_RGBA16_SINT:
        out_info->fmt = NMV2_FMT6_16_16_16_16_SINT;
        out_info->swap = NMV2_SWAP_WZYX;
        out_info->r2d_ifmt = NMV2_R2D_INT16;
        out_info->a2d_out_type = NMV2_OUTPUT_IFMT_2D_SINT;
        out_info->bpp = 8u;
        return NMV2_OK;

    case NMV2_FMT_RGBA16_FLOAT:
        out_info->fmt = NMV2_FMT6_16_16_16_16_FLOAT;
        out_info->swap = NMV2_SWAP_WZYX;
        out_info->r2d_ifmt = NMV2_R2D_FLOAT16;
        out_info->a2d_out_type = NMV2_OUTPUT_IFMT_2D_FLOAT;
        out_info->bpp = 8u;
        out_info->is_float = true;
        return NMV2_OK;

    case NMV2_FMT_RGBA32_UINT:
        out_info->fmt = NMV2_FMT6_32_32_32_32_UINT;
        out_info->swap = NMV2_SWAP_WZYX;
        out_info->r2d_ifmt = NMV2_R2D_INT32;
        out_info->a2d_out_type = NMV2_OUTPUT_IFMT_2D_UINT;
        out_info->bpp = 16u;
        return NMV2_OK;

    case NMV2_FMT_RGBA32_SINT:
        out_info->fmt = NMV2_FMT6_32_32_32_32_SINT;
        out_info->swap = NMV2_SWAP_WZYX;
        out_info->r2d_ifmt = NMV2_R2D_INT32;
        out_info->a2d_out_type = NMV2_OUTPUT_IFMT_2D_SINT;
        out_info->bpp = 16u;
        return NMV2_OK;

    case NMV2_FMT_RGBA32_FLOAT:
        out_info->fmt = NMV2_FMT6_32_32_32_32_FLOAT;
        out_info->swap = NMV2_SWAP_WZYX;
        out_info->r2d_ifmt = NMV2_R2D_FLOAT32;
        out_info->a2d_out_type = NMV2_OUTPUT_IFMT_2D_FLOAT;
        out_info->bpp = 16u;
        out_info->is_float = true;
        return NMV2_OK;

    case NMV2_FMT_DEPTH32_FLOAT:
        out_info->fmt = NMV2_FMT6_32_FLOAT;
        out_info->swap = NMV2_SWAP_WZYX;
        out_info->r2d_ifmt = NMV2_R2D_FLOAT32;
        out_info->a2d_out_type = NMV2_OUTPUT_IFMT_2D_FLOAT;
        out_info->bpp = 4u;
        out_info->is_float = true;
        out_info->is_depth = true;
        return NMV2_OK;

    case NMV2_FMT_DEPTH16_UNORM:
        out_info->fmt = NMV2_FMT6_16_UNORM;
        out_info->swap = NMV2_SWAP_WZYX;
        out_info->r2d_ifmt = NMV2_R2D_INT16;
        out_info->a2d_out_type = NMV2_OUTPUT_IFMT_2D_UINT;
        out_info->bpp = 2u;
        out_info->is_depth = true;
        return NMV2_OK;

    case NMV2_FMT_STENCIL8:
        out_info->fmt = NMV2_FMT6_8_UINT;
        out_info->swap = NMV2_SWAP_WZYX;
        out_info->r2d_ifmt = NMV2_R2D_INT8;
        out_info->a2d_out_type = NMV2_OUTPUT_IFMT_2D_UINT;
        out_info->bpp = 1u;
        out_info->is_depth = true;
        return NMV2_OK;

    case NMV2_FMT_DEPTH32_STENCIL8:
        out_info->fmt = NMV2_FMT6_32_FLOAT;
        out_info->swap = NMV2_SWAP_WZYX;
        out_info->r2d_ifmt = NMV2_R2D_FLOAT32;
        out_info->a2d_out_type = NMV2_OUTPUT_IFMT_2D_FLOAT;
        out_info->bpp = 4u;
        out_info->is_float = true;
        out_info->is_depth = true;
        return NMV2_OK;

    default:
        break;
    }

    /* fix14 §1A.2 ①: ASTC 2D (14 block sizes x sRGB/LDR/HDR), 16 bytes per block. */
    {
        uint32_t astc_bw = 0u, astc_bh = 0u;
        bool astc_srgb = false;
        const uint32_t fmt6 = nmv2_a830_astc_fmt6(pixel_format, &astc_bw, &astc_bh, &astc_srgb);
        if (fmt6 != 0xFFFFFFFFu) {
            out_info->fmt = (enum nmv2_a6xx_format)fmt6;
            out_info->swap = NMV2_SWAP_WZYX;
            out_info->r2d_ifmt = NMV2_R2D_UNORM8; /* A2D/TPL1 never samples ASTC; only 16B block copies */
            out_info->a2d_out_type = NMV2_OUTPUT_IFMT_2D_FLOAT;
            out_info->bpp = 16u; /* bytes per block, NOT per texel (see validate_surface) */
            out_info->is_srgb = astc_srgb;
            return NMV2_OK;
        }
    }
    return NMV2_ERR_UNSUPPORTED;
}

nmv2_status_t nmv2_pm4_init(nmv2_pm4_stream_t *stream,
                            uint32_t *words,
                            uint32_t word_capacity,
                            const nmv2_bo_t *bo,
                            uint64_t iova) {
    if (!stream || !words || word_capacity == 0u) {
        return NMV2_ERR_INVALID_ARG;
    }
    memset(stream, 0, sizeof(*stream));
    stream->words = words;
    stream->word_capacity = word_capacity;
    stream->bo = bo;
    stream->iova = (iova != 0u) ? iova : (bo ? bo->iova : 0u);
    return NMV2_OK;
}

nmv2_status_t nmv2_pm4_emit_pkt4(nmv2_pm4_stream_t *stream,
                                 uint32_t reg,
                                 const uint32_t *values,
                                 uint32_t count) {
    if (!values && count > 0u) {
        return NMV2_ERR_INVALID_ARG;
    }
    uint32_t hdr = 0u;
    if (!nmv2_pm4_type4_header(reg, count, &hdr)) {
        return NMV2_ERR_INVALID_ARG;
    }
    for (uint32_t i = 0; i < count; i++) {
        if (is_kmd_protected_a830_reg(reg + i)) {
            return NMV2_ERR_UNSUPPORTED;
        }
    }
    nmv2_status_t st = stream_reserve(stream, 1u + count);
    if (st != NMV2_OK) {
        return st;
    }
    stream->words[stream->word_count++] = hdr;
    memcpy(&stream->words[stream->word_count], values, (size_t)count * sizeof(uint32_t));
    stream->word_count += count;
    stream->packet_count++;
    return NMV2_OK;
}

nmv2_status_t nmv2_pm4_emit_reg(nmv2_pm4_stream_t *stream, uint32_t reg, uint32_t value) {
    return nmv2_pm4_emit_pkt4(stream, reg, &value, 1u);
}

nmv2_status_t nmv2_pm4_emit_reg64(nmv2_pm4_stream_t *stream, uint32_t reg_lo, uint64_t value) {
    uint32_t pair[2] = {
        (uint32_t)(value & 0xFFFFFFFFu),
        (uint32_t)(value >> 32)
    };
    return nmv2_pm4_emit_pkt4(stream, reg_lo, pair, 2u);
}

nmv2_status_t nmv2_pm4_emit_pkt7(nmv2_pm4_stream_t *stream,
                                 uint32_t opcode,
                                 const uint32_t *payload,
                                 uint32_t count) {
    if (count > 0u && !payload) {
        return NMV2_ERR_INVALID_ARG;
    }
    uint32_t hdr = 0u;
    if (!nmv2_pm4_type7_header(opcode, count, &hdr)) {
        return NMV2_ERR_INVALID_ARG;
    }
    nmv2_status_t st = stream_reserve(stream, 1u + count);
    if (st != NMV2_OK) {
        return st;
    }
    stream->words[stream->word_count++] = hdr;
    if (count > 0u) {
        memcpy(&stream->words[stream->word_count], payload, (size_t)count * sizeof(uint32_t));
        stream->word_count += count;
    }
    stream->packet_count++;
    return NMV2_OK;
}

nmv2_status_t nmv2_pm4_validate(const uint32_t *words,
                                uint32_t word_count,
                                uint32_t *out_packet_count) {
    if (!words || word_count == 0u) {
        return NMV2_ERR_INVALID_ARG;
    }
    uint32_t pos = 0u;
    uint32_t pkts = 0u;
    while (pos < word_count) {
        nmv2_pm4_packet_info_t info;
        if (!nmv2_pm4_plan(&words[pos], (size_t)(word_count - pos), &info)) {
            return NMV2_ERR_PARSE;
        }
        if (!info.is_type7) {
            for (uint32_t i = 0; i < info.payload_words; i++) {
                if (is_kmd_protected_a830_reg(info.reg_or_opcode + i)) {
                    return NMV2_ERR_UNSUPPORTED;
                }
            }
        }
        pos += info.total_words;
        pkts++;
    }
    if (out_packet_count) {
        *out_packet_count = pkts;
    }
    return NMV2_OK;
}

/* -------------------------------------------------------------------------- */
/* High-Level A830 Encoders                                                   */
/* -------------------------------------------------------------------------- */

nmv2_status_t nmv2_pm4_emit_preamble_a830(nmv2_pm4_stream_t *stream,
                                          uint64_t border_color_iova,
                                          uint64_t tess_iova) {
    nmv2_status_t st;

    st = emit_thread_control(stream, NMV2_CP_SET_THREAD_BOTH);
    if (st != NMV2_OK) return st;

    st = nmv2_pm4_emit_pkt7(stream, NMV2_CP_WAIT_FOR_IDLE, NULL, 0u);
    if (st != NMV2_OK) return st;

    /* UMD-safe static magic regs from freedreno_devices.py: a8xx_base_raw_magic_regs */
    for (uint32_t i = 0; i < 6u; i++) {
        st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_GRAS_BIN_FOVEAT_XY_FDM(i), 0u);
        if (st != NMV2_OK) return st;
    }
    uint32_t rb_zeros[7] = { 0u, 0u, 0u, 0u, 0u, 0u, 0u };
    st = nmv2_pm4_emit_pkt4(stream, NMV2_REG_A6XX_RB_UNKNOWN_8818, rb_zeros, 7u);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A7XX_RB_LRZ_CNTL2, 0u);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_RB_RESOLVE_CNTL_5, 1u);
    if (st != NMV2_OK) return st;

    uint32_t sp_ab[2] = { 0u, 0u };
    st = nmv2_pm4_emit_pkt4(stream, NMV2_REG_A7XX_SP_UNKNOWN_AB01, sp_ab, 2u);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_SP_UNKNOWN_AB23, 0u);
    if (st != NMV2_OK) return st;

    uint32_t tpl1_rot[2] = { 4u, 0u }; /* TPL1_PS_ROTATION_CNTL=4, TPL1_PS_SWIZZLE_CNTL=0 */
    st = nmv2_pm4_emit_pkt4(stream, NMV2_REG_A6XX_TPL1_PS_ROTATION_CNTL, tpl1_rot, 2u);
    if (st != NMV2_OK) return st;

    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_PC_UNKNOWN_980B, 0x00800280u);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_PC_MODE_CNTL, 0x00003F00u);
    if (st != NMV2_OK) return st;

    /* tu6_init_hw core state (A8XX safe subset) */
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_SP_PERFCTR_SHADER_MASK, 0x3Fu);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_SP_GFX_USIZE, 0u);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_SP_UNKNOWN_A9A8, 0u);
    if (st != NMV2_OK) return st;
    /* SP_MODE_CNTL: constant_demotion_enable (bit 0) | ISAMMODE_GL (2 << 1) */
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_SP_MODE_CNTL, 0x1u | (NMV2_ISAMMODE_GL << 1));
    if (st != NMV2_OK) return st;
    /* VFD_MODE_CNTL: vertex=1 | instance=2 */
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_VFD_MODE_CNTL, 0x3u);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_RB_MODE_CNTL, 0x00000010u);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_GRAS_MODE_CNTL, 0x2u);
    if (st != NMV2_OK) return st;

    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_VPC_REPLACE_MODE_CNTL, 0u);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_VPC_ROTATION_CNTL, 0u);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_VPC_SO_OVERRIDE, 1u);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_GRAS_SC_SCREEN_SCISSOR_CNTL, 0u);
    if (st != NMV2_OK) return st;

    /* TPL1_MODE_CNTL: ISAMMODE_GL | CLAMP_ROUND_TRUNCATE | DESTDATATYPEOVERRIDE | CLAMP_DISABLE */
    uint32_t tpl1_mode = NMV2_ISAMMODE_GL | (1u << 5) | (1u << 7) | (1u << 12);
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_TPL1_MODE_CNTL, tpl1_mode);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A7XX_SP_REG_PROG_ID_3, 0xFCu);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_VFD_RENDER_MODE, 0u);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_RB_ALPHA_TEST_CNTL, 0u);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_SP_ALPHA_TEST_CNTL, 0u);
    if (st != NMV2_OK) return st;

    st = nmv2_pm4_emit_reg64(stream, NMV2_REG_A6XX_TPL1_GFX_BORDER_COLOR_BASE, border_color_iova);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg64(stream, NMV2_REG_A6XX_TPL1_CS_BORDER_COLOR_BASE, border_color_iova);
    if (st != NMV2_OK) return st;

    if (tess_iova != 0u) {
        st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_PC_HS_BUFFER_SIZE, 0x20000u);
        if (st != NMV2_OK) return st;
        st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_PC_TF_BUFFER_SIZE, 0x20000u);
        if (st != NMV2_OK) return st;
        st = nmv2_pm4_emit_reg64(stream, NMV2_REG_A8XX_PC_TESS_BASE, tess_iova);
        if (st != NMV2_OK) return st;
    }

    /* Reset LRZ, depth-bounds [0, 1], and SP update latch state across both threads */
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_GRAS_LRZ_CNTL, 0u);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_GRAS_LRZ_DEPTH_BUFFER_INFO, 0u);
    if (st != NMV2_OK) return st;
    uint32_t depth_bounds[2] = { 0u, 0x3F800000u };
    st = nmv2_pm4_emit_pkt4(stream, NMV2_REG_A6XX_RB_DEPTH_BOUND_MIN, depth_bounds, 2u);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_SP_UPDATE_CNTL, NMV2_A8XX_SP_UPDATE_CNTL_ALL);
    if (st != NMV2_OK) return st;

    /* Zero-instance early-preamble safety workaround (tu_cmd_buffer.cc:2350) */
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_SP_PS_CNTL_0, 0u);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A7XX_SP_VS_CONST_CONFIG,
                           nmv2_a8xx_sp_const_config(8u, 1u));
    if (st != NMV2_OK) return st;

    /* Initial sysmem CCU + VPC GMEM carveout setup on BR, paired with segment-entry
     * CCU + UCHE clean-then-invalidate so cross-process IOSurface / CPU-updated BOs
     * never hit stale cache lines from an earlier IB1 segment. Note: WFI below
     * drains writebacks without emitting CP_WAIT_MEM_WRITES in the preamble. */
    st = emit_thread_control(stream, NMV2_CP_SET_THREAD_BR);
    if (st != NMV2_OK) return st;
    st = emit_event7(stream, NMV2_EV_CCU_CLEAN_COLOR);
    if (st != NMV2_OK) return st;
    st = emit_event7(stream, NMV2_EV_CCU_INVALIDATE_COLOR);
    if (st != NMV2_OK) return st;
    st = emit_event7(stream, NMV2_EV_CCU_CLEAN_DEPTH);
    if (st != NMV2_OK) return st;
    st = emit_event7(stream, NMV2_EV_CCU_INVALIDATE_DEPTH);
    if (st != NMV2_OK) return st;
    st = emit_event7(stream, NMV2_EV_CACHE_CLEAN);
    if (st != NMV2_OK) return st;
    st = emit_event7(stream, NMV2_EV_CACHE_INVALIDATE7);
    if (st != NMV2_OK) return st;
    st = emit_ccu_cntl(stream, false);
    if (st != NMV2_OK) return st;
    st = emit_vpc_gmem_carveout(stream, false);
    if (st != NMV2_OK) return st;

    return nmv2_pm4_emit_pkt7(stream, NMV2_CP_WAIT_FOR_IDLE, NULL, 0u);
}

nmv2_status_t nmv2_pm4_emit_gmem_sysmem_barrier(nmv2_pm4_stream_t *stream,
                                                bool to_gmem,
                                                bool flush_color,
                                                bool flush_depth,
                                                bool flush_uche) {
    nmv2_status_t st;

    if (flush_color) {
        st = emit_event7(stream, NMV2_EV_CCU_CLEAN_COLOR);
        if (st != NMV2_OK) return st;
        b6_on_ccu_clean(stream);
        st = emit_event7(stream, NMV2_EV_CCU_INVALIDATE_COLOR);
        if (st != NMV2_OK) return st;
        b6_on_ccu_inv(stream);
    }
    if (flush_depth) {
        st = emit_event7(stream, NMV2_EV_CCU_CLEAN_DEPTH);
        if (st != NMV2_OK) return st;
        b6_on_ccu_clean(stream);
        st = emit_event7(stream, NMV2_EV_CCU_INVALIDATE_DEPTH);
        if (st != NMV2_OK) return st;
        b6_on_ccu_inv(stream);
    }
    if (flush_uche) {
        st = emit_event7(stream, NMV2_EV_CACHE_CLEAN);
        if (st != NMV2_OK) return st;
        b6_on_uche_clean(stream);
        st = emit_event7(stream, NMV2_EV_CACHE_INVALIDATE7);
        if (st != NMV2_OK) return st;
        b6_on_uche_inv(stream);
    }

    st = nmv2_pm4_emit_pkt7(stream, NMV2_CP_WAIT_MEM_WRITES, NULL, 0u);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_pkt7(stream, NMV2_CP_WAIT_FOR_IDLE, NULL, 0u);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_pkt7(stream, NMV2_CP_WAIT_FOR_ME, NULL, 0u);
    if (st != NMV2_OK) return st;
    b6_on_wfi(stream);

    st = emit_ccu_cntl(stream, to_gmem);
    if (st != NMV2_OK) return st;
    return emit_vpc_gmem_carveout(stream, to_gmem);
}

nmv2_status_t nmv2_pm4_emit_rb_to_tpl1_barrier(nmv2_pm4_stream_t *stream,
                                               bool clean_color,
                                               bool clean_depth,
                                               bool clean_uche,
                                               bool inv_uche) {
    nmv2_status_t st;
    if (!stream) {
        return NMV2_ERR_INVALID_ARG;
    }
    if (clean_color) {
        st = emit_event7(stream, NMV2_EV_CCU_CLEAN_COLOR);
        if (st != NMV2_OK) return st;
    }
    if (clean_depth) {
        st = emit_event7(stream, NMV2_EV_CCU_CLEAN_DEPTH);
        if (st != NMV2_OK) return st;
    }
    if (clean_uche) {
        st = emit_event7(stream, NMV2_EV_CACHE_CLEAN);
        if (st != NMV2_OK) return st;
    }
    if (inv_uche) {
        st = emit_event7(stream, NMV2_EV_CACHE_INVALIDATE7);
        if (st != NMV2_OK) return st;
    }
    st = nmv2_pm4_emit_pkt7(stream, NMV2_CP_WAIT_MEM_WRITES, NULL, 0u);
    if (st != NMV2_OK) return st;
    return nmv2_pm4_emit_pkt7(stream, NMV2_CP_WAIT_FOR_IDLE, NULL, 0u);
}

nmv2_status_t nmv2_pm4_emit_segment_end_clean(nmv2_pm4_stream_t *stream,
                                              bool clean_ccu_color,
                                              bool clean_ccu_depth,
                                              bool clean_uche) {
    nmv2_status_t st;
    if (!stream) {
        return NMV2_ERR_INVALID_ARG;
    }
    if (!clean_ccu_color && !clean_ccu_depth && !clean_uche) {
        return NMV2_OK;
    }
    st = nmv2_pm4_emit_pkt7(stream, NMV2_CP_WAIT_FOR_IDLE, NULL, 0u);
    if (st != NMV2_OK) return st;
    if (clean_ccu_color) {
        st = emit_event7(stream, NMV2_EV_CCU_CLEAN_COLOR);
        if (st != NMV2_OK) return st;
        st = emit_event7(stream, NMV2_EV_CCU_INVALIDATE_COLOR);
        if (st != NMV2_OK) return st;
    }
    if (clean_ccu_depth) {
        st = emit_event7(stream, NMV2_EV_CCU_CLEAN_DEPTH);
        if (st != NMV2_OK) return st;
        st = emit_event7(stream, NMV2_EV_CCU_INVALIDATE_DEPTH);
        if (st != NMV2_OK) return st;
    }
    if (clean_uche) {
        st = emit_event7(stream, NMV2_EV_CACHE_CLEAN);
        if (st != NMV2_OK) return st;
        st = emit_event7(stream, NMV2_EV_CACHE_INVALIDATE7);
        if (st != NMV2_OK) return st;
    }
    st = nmv2_pm4_emit_pkt7(stream, NMV2_CP_WAIT_MEM_WRITES, NULL, 0u);
    if (st != NMV2_OK) return st;
    return nmv2_pm4_emit_pkt7(stream, NMV2_CP_WAIT_FOR_IDLE, NULL, 0u);
}

static nmv2_status_t emit_clear_2d_raw(nmv2_pm4_stream_t *stream,
                                       const nmv2_surface_desc_t *surface,
                                       const nmv2_a830_format_info_t *finfo,
                                       const nmv2_rect_t *rect,
                                       const uint32_t clear_dw[4]) {
    if (!surface || !finfo || !clear_dw) {
        return NMV2_ERR_INVALID_ARG;
    }

    nmv2_rect_t r;
    if (rect) {
        r = *rect;
    } else {
        r.x = 0u;
        r.y = 0u;
        r.width = surface->width;
        r.height = surface->height;
    }
    if (r.width == 0u || r.height == 0u ||
        r.x >= surface->width || r.y >= surface->height ||
        r.width > surface->width - r.x || r.height > surface->height - r.y) {
        return NMV2_ERR_INVALID_ARG;
    }

    uint64_t dst_va = surface_iova(surface);
    /* A830 hardware forbids TILE6_LINEAR on depth/stencil surfaces in sysmem */
    enum nmv2_a6xx_tile_mode tile = (surface->tiled || finfo->is_depth)
                                        ? NMV2_TILE6_3
                                        : NMV2_TILE6_LINEAR;

    nmv2_status_t st = emit_ccu_cntl(stream, false);
    if (st != NMV2_OK) return st;
    st = emit_marker(stream, NMV2_RM6_BLIT2DSCALE, false);
    if (st != NMV2_OK) return st;
    st = emit_window_scissor(stream, 0u, 0u, surface->width - 1u, surface->height - 1u);
    if (st != NMV2_OK) return st;
    st = emit_window_offset(stream, 0u, 0u);
    if (st != NMV2_OK) return st;

    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_RB_A2D_PIXEL_CNTL, 0u);
    if (st != NMV2_OK) return st;

    uint32_t blt_cntl = (1u << 7) /* solid_color */ |
                        (((uint32_t)finfo->fmt & 0xFFu) << 8) |
                        (0xFu << 20) /* mask */ |
                        (((uint32_t)finfo->r2d_ifmt & 0x7u) << 24);
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_RB_A2D_BLT_CNTL, blt_cntl);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_GRAS_A2D_BLT_CNTL, blt_cntl);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_TPL1_A2D_BLT_CNTL,
                           ((uint32_t)NMV2_TEX_2D & 0x7u) << 29);
    if (st != NMV2_OK) return st;

    uint32_t sp_a2d = (finfo->r2d_ifmt == NMV2_R2D_FLOAT16 ? 1u : 0u) |
                      (((uint32_t)finfo->a2d_out_type & 0x3u) << 1) |
                      (((uint32_t)finfo->fmt & 0xFFu) << 3) |
                      (finfo->is_srgb ? (1u << 11) : 0u) |
                      (0xFu << 12);
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A7XX_SP_A2D_OUTPUT_INFO, sp_a2d);
    if (st != NMV2_OK) return st;

    /* Mesa fd6_pipe2swap: CCU/A2D always uses WZYX on TILE6_3 so TPL1 & RB/A2D agree. */
    enum nmv2_a3xx_color_swap eff_dst_swap =
        (tile != NMV2_TILE6_LINEAR) ? NMV2_SWAP_WZYX : finfo->swap;
    uint32_t dst_info = ((uint32_t)finfo->fmt & 0xFFu) |
                        (((uint32_t)tile & 0x3u) << 8) |
                        (((uint32_t)eff_dst_swap & 0x3u) << 10) |
                        (finfo->is_srgb ? (1u << 13) : 0u);
    uint32_t dst_regs[4] = {
        dst_info,
        (uint32_t)(dst_va & 0xFFFFFFFFu),
        (uint32_t)(dst_va >> 32),
        (surface->stride_bytes >> 6) & 0xFFFFu
    };
    st = nmv2_pm4_emit_pkt4(stream, NMV2_REG_A6XX_RB_A2D_DEST_BUFFER_INFO, dst_regs, 4u);
    if (st != NMV2_OK) return st;
    uint32_t zero_flags[3] = { 0u, 0u, 0u };
    st = nmv2_pm4_emit_pkt4(stream, NMV2_REG_A6XX_RB_A2D_DEST_FLAG_BUFFER_BASE, zero_flags, 3u);
    if (st != NMV2_OK) return st;

    st = nmv2_pm4_emit_pkt4(stream, NMV2_REG_A6XX_RB_A2D_CLEAR_COLOR_DW0, clear_dw, 4u);
    if (st != NMV2_OK) return st;

    uint32_t coords[2] = {
        nmv2_a8xx_pack_xy14(r.x, r.y),
        nmv2_a8xx_pack_xy14(r.x + r.width - 1u, r.y + r.height - 1u)
    };
    st = nmv2_pm4_emit_pkt4(stream, NMV2_REG_A8XX_GRAS_A2D_DEST_TL, coords, 2u);
    if (st != NMV2_OK) return st;

    uint32_t blit_op = (uint32_t)NMV2_BLIT_OP_SCALE;
    st = nmv2_pm4_emit_pkt7(stream, NMV2_CP_BLIT, &blit_op, 1u);
    if (st != NMV2_OK) return st;

    st = emit_event7(stream, NMV2_EV_CCU_RESOLVE_CLEAN);
    if (st != NMV2_OK) return st;
    st = emit_event7(stream, NMV2_EV_CCU_CLEAN_COLOR);
    if (st != NMV2_OK) return st;
    st = emit_event7(stream, NMV2_EV_CCU_CLEAN_DEPTH);
    if (st != NMV2_OK) return st;
    st = emit_event7(stream, NMV2_EV_CACHE_CLEAN);
    if (st != NMV2_OK) return st;
    st = emit_event7(stream, NMV2_EV_CACHE_INVALIDATE7);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_pkt7(stream, NMV2_CP_WAIT_MEM_WRITES, NULL, 0u);
    if (st != NMV2_OK) return st;
    return nmv2_pm4_emit_pkt7(stream, NMV2_CP_WAIT_FOR_IDLE, NULL, 0u);
}

static bool nmv2_tiled_is_r8g8_2comp(const nmv2_a830_format_info_t *finfo) {
    if (!finfo || finfo->bpp != 2u) return false;
    return finfo->fmt == NMV2_FMT6_8_8_UNORM ||
           finfo->fmt == NMV2_FMT6_8_8_SNORM ||
           finfo->fmt == NMV2_FMT6_8_8_UINT ||
           finfo->fmt == NMV2_FMT6_8_8_SINT;
}

static uint32_t nmv2_tiled_pitchalign_rel(const nmv2_surface_desc_t *surf,
                                          const nmv2_a830_format_info_t *finfo) {
    const uint32_t samples = surf->sample_count ? surf->sample_count : 1u;
    const uint32_t cpp = finfo->bpp * samples;
    if (cpp == 0u) return 0u;
    if ((nmv2_tiled_is_r8g8_2comp(finfo) && samples == 1u) || cpp == 1u) return 1u;
    if (cpp == 2u) return 2u;
    uint32_t shift = 0u;
    uint32_t tmp = cpp;
    while ((tmp & 1u) == 0u) { ++shift; tmp >>= 1u; }
    return shift;
}

static uint64_t nmv2_tiled_depth_per_layer_bytes(const nmv2_surface_desc_t *surf,
                                                  const nmv2_a830_format_info_t *finfo) {
    const uint32_t samples = surf->sample_count ? surf->sample_count : 1u;
    const uint32_t cpp = finfo->bpp * samples;
    if (cpp == 0u) return 0ULL;
    const uint32_t pitchalign_rel = nmv2_tiled_pitchalign_rel(surf, finfo);
    const uint32_t height_align =
        (cpp == 1u || (nmv2_tiled_is_r8g8_2comp(finfo) && samples == 1u)) ? 32u : 16u;
    const uint64_t pitch_align = 1ULL << (pitchalign_rel + 6u);
    const uint32_t mips = surf->mip_levels ? surf->mip_levels : 1u;
    uint64_t sum = 0ULL;
    for (uint32_t m = 0u; m < mips; ++m) {
        const uint32_t lw = (m < 32u && (surf->width >> m)) ? (surf->width >> m) : 1u;
        const uint32_t lh = (m < 32u && (surf->height >> m)) ? (surf->height >> m) : 1u;
        const uint64_t raw_pitch = (uint64_t)lw * (uint64_t)cpp;
        const uint64_t pitch = (raw_pitch + pitch_align - 1ULL) & ~(pitch_align - 1ULL);
        const uint32_t h_aligned = ((lh + height_align - 1u) / height_align) * height_align;
        const uint64_t lvl = (pitch * (uint64_t)h_aligned + 4095ULL) & ~4095ULL;
        sum += lvl;
    }
    return (sum + 4095ULL) & ~4095ULL;
}

nmv2_status_t nmv2_pm4_pack_tex_desc_a830(const nmv2_surface_desc_t *surf,
                                           uint32_t out_dw[NMV2_A830_TEX_DESC_DWORDS]) {
    if (!surf || !out_dw) {
        return NMV2_ERR_INVALID_ARG;
    }
    nmv2_a830_format_info_t finfo;
    nmv2_status_t st = validate_surface(surf, &finfo);
    if (st != NMV2_OK) {
        return st;
    }
    uint64_t va = surface_iova(surf);
    if ((va & 0x3FULL) != 0u) {
        return NMV2_ERR_INVALID_ARG;
    }

    uint32_t depth = (surf->depth > 1u)
                         ? surf->depth
                         : ((surf->array_layers > 0u) ? surf->array_layers : 1u);
    enum nmv2_a6xx_tex_type tex_type = (surf->depth > 1u) ? NMV2_TEX_3D : NMV2_TEX_2D;
    enum nmv2_a6xx_tile_mode tile = surf->tiled ? NMV2_TILE6_3 : NMV2_TILE6_LINEAR;
    uint32_t miplvls_minus_1 = (surf->mip_levels > 1u) ? (surf->mip_levels - 1u) : 0u;
    uint32_t tex_line_bits = surf->stride_bytes * 8u;
    uint64_t layer_bytes = (uint64_t)surf->stride_bytes * (uint64_t)surf->height;
    const bool tile_all = (surf->tiled != 0u && surf->mip_levels > 1u);
    if (tile_all) {
        const uint64_t pyr_bytes = nmv2_tiled_depth_per_layer_bytes(surf, &finfo);
        if (pyr_bytes != 0ULL) layer_bytes = pyr_bytes;
    }
    /* fix14 §1B B3b: `min_line_offset` only describes the pitch relationship *between*
     * mip levels of a tiled surface. For a single-mip surface (e.g. the Torchlight shadow
     * map) or a linear surface it must stay 0, otherwise TEX_MEMOBJ_6 mis-describes the
     * only level and the sampler reads the wrong line offset. */
    const uint32_t min_line_offset =
        (surf->mip_levels > 1u && surf->tiled != 0u)
            ? nmv2_tiled_pitchalign_rel(surf, &finfo) : 0u;
    enum nmv2_a3xx_msaa_samples msaa = NMV2_MSAA_ONE;
    if (surf->sample_count == 2u) msaa = NMV2_MSAA_TWO;
    else if (surf->sample_count == 4u) msaa = NMV2_MSAA_FOUR;
    else if (surf->sample_count == 8u) msaa = NMV2_MSAA_EIGHT;
    else if (surf->sample_count > 1u) return NMV2_ERR_UNSUPPORTED;

    memset(out_dw, 0, sizeof(uint32_t) * NMV2_A830_TEX_DESC_DWORDS);
    out_dw[0] = nmv2_a8xx_tex_memobj_0(va);
    out_dw[1] = nmv2_a8xx_tex_memobj_1(va, tex_type, depth);
    out_dw[2] = nmv2_a8xx_tex_memobj_2(surf->width, surf->height, msaa);
    out_dw[3] = nmv2_a8xx_tex_memobj_3(finfo.fmt, finfo.swap,
                                       NMV2_A8XX_SWIZ_X, NMV2_A8XX_SWIZ_Y,
                                       NMV2_A8XX_SWIZ_Z, NMV2_A8XX_SWIZ_W);
    out_dw[4] = nmv2_a8xx_tex_memobj_4(tile, 0u, 0u, tile_all ? 1u : 0u, finfo.is_srgb ? 1u : 0u, 0u);
    out_dw[5] = nmv2_a8xx_tex_memobj_5(0u, 0u, 0u, 0u);
    out_dw[6] = nmv2_a8xx_tex_memobj_6(tex_line_bits, min_line_offset, miplvls_minus_1);
    const uint32_t layer_bytes32 = (layer_bytes > UINT32_MAX) ? UINT32_MAX : (uint32_t)layer_bytes;
    out_dw[7] = nmv2_a8xx_tex_memobj_7((depth > 1u) ? layer_bytes32 : 0u, 0u, 0u);
    return NMV2_OK;
}

nmv2_status_t nmv2_pm4_pack_samp_desc_a830(const nmv2_sampler_desc_t *samp,
                                            uint32_t out_dw[NMV2_A830_SAMP_DESC_DWORDS]) {
    if (!samp || !out_dw) {
        return NMV2_ERR_INVALID_ARG;
    }

    bool ok = false;
    enum nmv2_a6xx_tex_filter mag = map_tex_filter(samp->mag_filter, &ok);
    if (!ok) return NMV2_ERR_INVALID_ARG;
    enum nmv2_a6xx_tex_filter min = map_tex_filter(samp->min_filter, &ok);
    if (!ok) return NMV2_ERR_INVALID_ARG;

    bool needs_border = false;
    enum nmv2_a6xx_tex_clamp ws = map_tex_clamp(samp->s_addr, &needs_border, &ok);
    if (!ok) return NMV2_ERR_INVALID_ARG;
    enum nmv2_a6xx_tex_clamp wt = map_tex_clamp(samp->t_addr, &needs_border, &ok);
    if (!ok) return NMV2_ERR_INVALID_ARG;
    enum nmv2_a6xx_tex_clamp wr = map_tex_clamp(samp->r_addr, &needs_border, &ok);
    if (!ok) return NMV2_ERR_INVALID_ARG;

    if (samp->mip_filter > NMV2_MIP_FILTER_LINEAR) {
        return NMV2_ERR_INVALID_ARG;
    }
    enum nmv2_adreno_compare_func cmp = map_compare_func(samp->compare_func, &ok);
    if (!ok) return NMV2_ERR_INVALID_ARG;

    enum nmv2_a6xx_tex_aniso aniso = NMV2_TEX_ANISO_1;
    if (samp->max_anisotropy >= 16u) aniso = NMV2_TEX_ANISO_16;
    else if (samp->max_anisotropy >= 8u) aniso = NMV2_TEX_ANISO_8;
    else if (samp->max_anisotropy >= 4u) aniso = NMV2_TEX_ANISO_4;
    else if (samp->max_anisotropy >= 2u) aniso = NMV2_TEX_ANISO_2;

    if (aniso != NMV2_TEX_ANISO_1) {
        if (mag == NMV2_TEX_LINEAR) mag = NMV2_TEX_ANISO;
        if (min == NMV2_TEX_LINEAR) min = NMV2_TEX_ANISO;
    }

    uint32_t mip_linear = (samp->mip_filter == NMV2_MIP_FILTER_LINEAR) ? 1u : 0u;
    uint32_t mip_dis = (samp->mip_filter == NMV2_MIP_FILTER_NONE) ? 1u : 0u;
    uint32_t chroma_linear = (samp->mag_filter == NMV2_FILTER_LINEAR &&
                              samp->min_filter == NMV2_FILTER_LINEAR) ? 1u : 0u;
    /* Stage C C.2: prefer the explicit constexpr unnorm_coords field; fall back
     * to the legacy normalized_coords polarity for pre-C.2 API samplers. */
    uint32_t unnorm = (samp->unnorm_coords != 0u) ? 1u
                    : ((samp->normalized_coords == 0u) ? 1u : 0u);

    const float max_lod_cap = 4095.0f / 256.0f;
    float min_lod = samp->lod_min_clamp;
    float max_lod = samp->lod_max_clamp;
    if (unnorm) {
        min_lod = 0.0f;
        max_lod = 0.0f;
    } else if (mip_dis) {
        if (min_lod < 0.0f) min_lod = 0.0f;
        if (min_lod > 0.25f) min_lod = 0.25f;
        if (max_lod < 0.0f) max_lod = 0.0f;
        if (max_lod > 0.25f) max_lod = 0.25f;
    } else {
        if (min_lod < 0.0f) min_lod = 0.0f;
        if (min_lod > max_lod_cap) min_lod = max_lod_cap;
        if (max_lod < 0.0f) max_lod = 0.0f;
        if (max_lod > max_lod_cap) max_lod = max_lod_cap;
    }

    /* Stage C C.2 (AGX-RULING ruling point 1): lod_bias clamped to the 13-bit
     * signed 5.8 range [-16.0, 4095/256]; reduction_mode and the fast-border
     * color come from the descriptor instead of being hardcoded. */
    float lod_bias = samp->lod_bias;
    const float lod_bias_cap = 4095.0f / 256.0f;
    if (lod_bias < -16.0f) lod_bias = -16.0f;
    if (lod_bias > lod_bias_cap) lod_bias = lod_bias_cap;

    uint32_t red = samp->reduction_mode; /* 0=avg, 1=min, 2=max (decode rejects 3) */
    if (red > 2u) red = 0u;

    uint32_t fbc_en = 0u;
    uint32_t fbc_color = 0u;
    if (needs_border) {
        fbc_en = 1u;
        switch (samp->border_color) {
        case 1u:  fbc_color = NMV2_BORDER_COLOR_0_0_0_1; break; /* (0,0,0,1) */
        case 2u:  fbc_color = NMV2_BORDER_COLOR_1_1_1_1; break; /* (1,1,1,1) */
        default:  fbc_color = NMV2_BORDER_COLOR_0_0_0_0; break; /* (0,0,0,0) */
        }
    }

    out_dw[0] = nmv2_a8xx_tex_samp_0(mip_linear, mip_dis, mag, min, ws, wt, wr, lod_bias, aniso);
    out_dw[1] = nmv2_a8xx_tex_samp_1(max_lod, min_lod, (enum nmv2_a6xx_reduction_mode)red,
                                     cmp, chroma_linear, 0u, unnorm);
    out_dw[2] = nmv2_a8xx_tex_samp_2(fbc_en, (enum nmv2_a6xx_fast_border_color)fbc_color, 0u);
    out_dw[3] = nmv2_a8xx_tex_samp_3();
    return NMV2_OK;
}

static nmv2_status_t emit_stage_tex_samp(nmv2_pm4_stream_t *stream,
                                         uint32_t stage,
                                         const nmv2_bound_texture_t *textures,
                                         uint32_t tex_mask,
                                         const nmv2_sampler_desc_t *samplers,
                                         uint32_t samp_mask,
                                         uint64_t descriptor_bo_iova,
                                         void *descriptor_bo_cpu,
                                         uint32_t descriptor_bo_size,
                                         uint32_t *out_ntex,
                                         uint32_t *out_nsamp,
                                         uint32_t *out_used_bytes) {
    uint32_t ntex = 0u;
    uint32_t nsamp = 0u;
    for (uint32_t i = 0; i < NMV2_MAX_STAGE_TEXTURES; i++) {
        if (tex_mask & (1u << i)) ntex = i + 1u;
    }
    for (uint32_t i = 0; i < NMV2_MAX_STAGE_SAMPLERS; i++) {
        if (samp_mask & (1u << i)) nsamp = i + 1u;
    }
    if (out_ntex) *out_ntex = ntex;
    if (out_nsamp) *out_nsamp = nsamp;
    if (out_used_bytes) *out_used_bytes = 0u;

    if (ntex == 0u && nsamp == 0u) {
        return NMV2_OK;
    }

    uint32_t tex_dwords[NMV2_MAX_STAGE_TEXTURES * NMV2_A830_TEX_DESC_DWORDS];
    uint32_t samp_dwords[NMV2_MAX_STAGE_SAMPLERS * NMV2_A830_SAMP_DESC_DWORDS];
    memset(tex_dwords, 0, sizeof(tex_dwords));
    memset(samp_dwords, 0, sizeof(samp_dwords));

    for (uint32_t i = 0; i < ntex; i++) {
        if (tex_mask & (1u << i)) {
            nmv2_status_t st = nmv2_pm4_pack_tex_desc_a830(&textures[i].surface,
                                                           &tex_dwords[i * NMV2_A830_TEX_DESC_DWORDS]);
            if (st != NMV2_OK) return st;
        }
    }

    nmv2_sampler_desc_t def_samp;
    memset(&def_samp, 0, sizeof(def_samp));
    def_samp.normalized_coords = 1u;
    def_samp.compare_func = NMV2_COMPARE_ALWAYS;

    for (uint32_t i = 0; i < nsamp; i++) {
        const nmv2_sampler_desc_t *src = (samp_mask & (1u << i)) ? &samplers[i] : &def_samp;
        nmv2_status_t st = nmv2_pm4_pack_samp_desc_a830(src,
                                                        &samp_dwords[i * NMV2_A830_SAMP_DESC_DWORDS]);
        if (st != NMV2_OK) return st;
    }

    uint32_t tex_bytes = ntex * NMV2_A830_TEX_DESC_DWORDS * 4u;
    uint32_t samp_bytes = nsamp * NMV2_A830_SAMP_DESC_DWORDS * 4u;
    uint32_t total_bytes = tex_bytes + samp_bytes;

    uint32_t reg_samp_base = (stage == NMV2_STAGE_COMPUTE)
                                 ? NMV2_REG_A6XX_SP_CS_SAMPLER_BASE
                                 : NMV2_REG_A6XX_SP_PS_SAMPLER_BASE;
    uint32_t reg_tex_base  = (stage == NMV2_STAGE_COMPUTE)
                                 ? NMV2_REG_A6XX_SP_CS_TEXMEMOBJ_BASE
                                 : NMV2_REG_A6XX_SP_PS_TEXMEMOBJ_BASE;
    uint32_t reg_tsize     = (stage == NMV2_STAGE_COMPUTE)
                                 ? NMV2_REG_A6XX_SP_CS_TSIZE
                                 : NMV2_REG_A6XX_SP_PS_TSIZE;
    enum nmv2_a6xx_state_block sb = stage_tex_block(stage);
    uint32_t op = stage_load_opcode(stage);

    if (descriptor_bo_iova != 0u && descriptor_bo_cpu != NULL) {
        if ((descriptor_bo_iova & 0x3FULL) != 0u || descriptor_bo_size < total_bytes) {
            return NMV2_ERR_CAPACITY;
        }
        uint8_t *cpu = (uint8_t *)descriptor_bo_cpu;
        uint64_t tex_va = ntex ? descriptor_bo_iova : 0u;
        uint64_t samp_va = nsamp ? (descriptor_bo_iova + tex_bytes) : 0u;
        if (tex_bytes > 0u) memcpy(cpu, tex_dwords, tex_bytes);
        if (samp_bytes > 0u) memcpy(cpu + tex_bytes, samp_dwords, samp_bytes);
        if (out_used_bytes) *out_used_bytes = (total_bytes + 63u) & ~63u;

        nmv2_status_t st = nmv2_pm4_emit_reg64(stream, reg_samp_base, samp_va);
        if (st != NMV2_OK) return st;
        st = nmv2_pm4_emit_reg64(stream, reg_tex_base, tex_va);
        if (st != NMV2_OK) return st;
        st = nmv2_pm4_emit_reg(stream, reg_tsize, ntex & 0xFFu);
        if (st != NMV2_OK) return st;

        if (nsamp > 0u) {
            uint32_t pkt[3] = {
                nmv2_a8xx_load_state6_0(0u, NMV2_ST6_SHADER, NMV2_SS6_INDIRECT, sb, nsamp),
                (uint32_t)(samp_va & 0xFFFFFFFFu),
                (uint32_t)(samp_va >> 32)
            };
            st = nmv2_pm4_emit_pkt7(stream, op, pkt, 3u);
            if (st != NMV2_OK) return st;
        }
        if (ntex > 0u) {
            uint32_t pkt[3] = {
                nmv2_a8xx_load_state6_0(0u, NMV2_ST6_CONSTANTS, NMV2_SS6_INDIRECT, sb, ntex),
                (uint32_t)(tex_va & 0xFFFFFFFFu),
                (uint32_t)(tex_va >> 32)
            };
            st = nmv2_pm4_emit_pkt7(stream, op, pkt, 3u);
            if (st != NMV2_OK) return st;
        }
        return NMV2_OK;
    }

    nmv2_status_t st = nmv2_pm4_emit_reg64(stream, reg_samp_base, 0u);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg64(stream, reg_tex_base, 0u);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg(stream, reg_tsize, ntex & 0xFFu);
    if (st != NMV2_OK) return st;

    if (nsamp > 0u) {
        uint32_t samp_dw_count = nsamp * NMV2_A830_SAMP_DESC_DWORDS;
        uint32_t pkt[3u + NMV2_MAX_STAGE_SAMPLERS * NMV2_A830_SAMP_DESC_DWORDS];
        pkt[0] = nmv2_a8xx_load_state6_0(0u, NMV2_ST6_SHADER, NMV2_SS6_DIRECT, sb, nsamp);
        pkt[1] = 0u;
        pkt[2] = 0u;
        memcpy(&pkt[3], samp_dwords, (size_t)samp_dw_count * sizeof(uint32_t));
        st = nmv2_pm4_emit_pkt7(stream, op, pkt, 3u + samp_dw_count);
        if (st != NMV2_OK) return st;
    }
    if (ntex > 0u) {
        uint32_t tex_dw_count = ntex * NMV2_A830_TEX_DESC_DWORDS;
        uint32_t pkt[3u + NMV2_MAX_STAGE_TEXTURES * NMV2_A830_TEX_DESC_DWORDS];
        pkt[0] = nmv2_a8xx_load_state6_0(0u, NMV2_ST6_CONSTANTS, NMV2_SS6_DIRECT, sb, ntex);
        pkt[1] = 0u;
        pkt[2] = 0u;
        memcpy(&pkt[3], tex_dwords, (size_t)tex_dw_count * sizeof(uint32_t));
        st = nmv2_pm4_emit_pkt7(stream, op, pkt, 3u + tex_dw_count);
        if (st != NMV2_OK) return st;
    }
    return NMV2_OK;
}

nmv2_status_t nmv2_pm4_emit_clear_2d(nmv2_pm4_stream_t *stream,
                                     const nmv2_surface_desc_t *surface,
                                     const nmv2_rect_t *rect,
                                     const float clear_color[4]) {
    nmv2_a830_format_info_t finfo;
    nmv2_status_t st = validate_surface(surface, &finfo);
    if (st != NMV2_OK || finfo.is_depth || !clear_color) {
        return NMV2_ERR_INVALID_ARG;
    }

    uint32_t clear_dw[4];
    pack_r2d_clear_color(&finfo, clear_color, clear_dw);
    return emit_clear_2d_raw(stream, surface, &finfo, rect, clear_dw);
}

nmv2_status_t nmv2_pm4_emit_blit_2d_surfaces_ex(nmv2_pm4_stream_t *stream,
                                                const nmv2_surface_desc_t *src,
                                                const nmv2_rect_t *src_rect,
                                                const nmv2_surface_desc_t *dst,
                                                const nmv2_rect_t *dst_rect,
                                                bool linear_filter,
                                                bool emit_post_sync) {
    nmv2_a830_format_info_t sinfo, dinfo;
    nmv2_status_t st = validate_surface(src, &sinfo);
    if (st != NMV2_OK || sinfo.is_depth) return NMV2_ERR_INVALID_ARG;
    st = validate_surface(dst, &dinfo);
    if (st != NMV2_OK || dinfo.is_depth) return NMV2_ERR_INVALID_ARG;

    nmv2_rect_t sr = src_rect ? *src_rect : (nmv2_rect_t){ 0u, 0u, src->width, src->height };
    nmv2_rect_t dr = dst_rect ? *dst_rect : (nmv2_rect_t){ 0u, 0u, dst->width, dst->height };
    if (sr.width == 0u || sr.height == 0u || dr.width == 0u || dr.height == 0u ||
        sr.x >= src->width || sr.y >= src->height ||
        sr.width > src->width - sr.x || sr.height > src->height - sr.y ||
        dr.x >= dst->width || dr.y >= dst->height ||
        dr.width > dst->width - dr.x || dr.height > dst->height - dr.y) {
        return NMV2_ERR_INVALID_ARG;
    }

    uint64_t src_va = surface_iova(src);
    uint64_t dst_va = surface_iova(dst);
    enum nmv2_a6xx_tile_mode stile = src->tiled ? NMV2_TILE6_3 : NMV2_TILE6_LINEAR;
    enum nmv2_a6xx_tile_mode dtile = dst->tiled ? NMV2_TILE6_3 : NMV2_TILE6_LINEAR;

    st = emit_ccu_cntl(stream, false);
    if (st != NMV2_OK) return st;
    st = emit_marker(stream, NMV2_RM6_BLIT2DSCALE, false);
    if (st != NMV2_OK) return st;
    st = emit_window_scissor(stream, 0u, 0u, dst->width - 1u, dst->height - 1u);
    if (st != NMV2_OK) return st;
    st = emit_window_offset(stream, 0u, 0u);
    if (st != NMV2_OK) return st;

    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_RB_A2D_PIXEL_CNTL, 0u);
    if (st != NMV2_OK) return st;

    /* Mesa fd6_pipe2swap: CCU/A2D always uses WZYX when tiled so TPL1 & RB/A2D agree. */
    enum nmv2_a3xx_color_swap eff_src_swap =
        (stile != NMV2_TILE6_LINEAR) ? NMV2_SWAP_WZYX : sinfo.swap;
    enum nmv2_a3xx_color_swap eff_dst_swap =
        (dtile != NMV2_TILE6_LINEAR) ? NMV2_SWAP_WZYX : dinfo.swap;
    bool copy_fast = (!linear_filter && !sinfo.is_srgb && !dinfo.is_srgb &&
                      sr.width == dr.width && sr.height == dr.height &&
                      sinfo.fmt == dinfo.fmt && eff_src_swap == eff_dst_swap);

    uint32_t blt_cntl = (((uint32_t)dinfo.fmt & 0xFFu) << 8) |
                        (0xFu << 20) |
                        (((uint32_t)dinfo.r2d_ifmt & 0x7u) << 24) |
                        (copy_fast ? (1u << 30) : 0u);
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_RB_A2D_BLT_CNTL, blt_cntl);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_GRAS_A2D_BLT_CNTL, blt_cntl);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_TPL1_A2D_BLT_CNTL,
                           ((uint32_t)NMV2_TEX_2D & 0x7u) << 29);
    if (st != NMV2_OK) return st;

    uint32_t sp_a2d = (sinfo.r2d_ifmt == NMV2_R2D_FLOAT16 ? 1u : 0u) |
                      (((uint32_t)dinfo.a2d_out_type & 0x3u) << 1) |
                      (((uint32_t)dinfo.fmt & 0xFFu) << 3) |
                      (dinfo.is_srgb ? (1u << 11) : 0u) |
                      (0xFu << 12);
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A7XX_SP_A2D_OUTPUT_INFO, sp_a2d);
    if (st != NMV2_OK) return st;

    /* TPL1_A2D source uses FMT6_10_10_10_2_UNORM (0x36) while RB/A2D dest uses _DEST (0x37). */
    enum nmv2_a6xx_format src_hw_fmt =
        (sinfo.fmt == NMV2_FMT6_10_10_10_2_UNORM_DEST) ? NMV2_FMT6_10_10_10_2_UNORM : sinfo.fmt;
    uint32_t src_info = ((uint32_t)src_hw_fmt & 0xFFu) |
                        (((uint32_t)stile & 0x3u) << 8) |
                        (((uint32_t)eff_src_swap & 0x3u) << 10) |
                        (sinfo.is_srgb ? (1u << 13) : 0u) |
                        (linear_filter ? (1u << 16) : 0u) |
                        (1u << 20) | (1u << 22);
    uint32_t src_regs[5] = {
        src_info,
        (src->width & 0x7FFFu) | ((src->height & 0x7FFFu) << 15),
        (uint32_t)(src_va & 0xFFFFFFFFu),
        (uint32_t)(src_va >> 32),
        ((src->stride_bytes >> 6) & 0xFFFFu) << 9
    };
    st = nmv2_pm4_emit_pkt4(stream, NMV2_REG_A7XX_TPL1_A2D_SRC_TEXTURE_INFO, src_regs, 5u);
    if (st != NMV2_OK) return st;
    uint32_t zero_flags[3] = { 0u, 0u, 0u };
    st = nmv2_pm4_emit_pkt4(stream, NMV2_REG_A7XX_TPL1_A2D_SRC_TEXTURE_FLAG_BASE, zero_flags, 3u);
    if (st != NMV2_OK) return st;

    uint32_t dst_info = ((uint32_t)dinfo.fmt & 0xFFu) |
                        (((uint32_t)dtile & 0x3u) << 8) |
                        (((uint32_t)eff_dst_swap & 0x3u) << 10) |
                        (dinfo.is_srgb ? (1u << 13) : 0u);
    uint32_t dst_regs[4] = {
        dst_info,
        (uint32_t)(dst_va & 0xFFFFFFFFu),
        (uint32_t)(dst_va >> 32),
        (dst->stride_bytes >> 6) & 0xFFFFu
    };
    st = nmv2_pm4_emit_pkt4(stream, NMV2_REG_A6XX_RB_A2D_DEST_BUFFER_INFO, dst_regs, 4u);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_pkt4(stream, NMV2_REG_A6XX_RB_A2D_DEST_FLAG_BUFFER_BASE, zero_flags, 3u);
    if (st != NMV2_OK) return st;

    uint32_t src_coords[6] = {
        (sr.x & 0x1FFFFu) << 8,
        ((sr.x + sr.width - 1u) & 0x1FFFFu) << 8,
        (sr.y & 0x1FFFFu) << 8,
        ((sr.y + sr.height - 1u) & 0x1FFFFu) << 8,
        nmv2_a8xx_pack_xy14(dr.x, dr.y),
        nmv2_a8xx_pack_xy14(dr.x + dr.width - 1u, dr.y + dr.height - 1u)
    };
    st = nmv2_pm4_emit_pkt4(stream, NMV2_REG_A8XX_GRAS_A2D_SRC_XMIN, src_coords, 6u);
    if (st != NMV2_OK) return st;

    uint32_t blit_op = (uint32_t)NMV2_BLIT_OP_SCALE;
    st = nmv2_pm4_emit_pkt7(stream, NMV2_CP_BLIT, &blit_op, 1u);
    if (st != NMV2_OK) return st;

    if (!emit_post_sync) {
        return NMV2_OK;
    }

    st = emit_event7(stream, NMV2_EV_CCU_RESOLVE_CLEAN);
    if (st != NMV2_OK) return st;
    st = emit_event7(stream, NMV2_EV_CCU_CLEAN_COLOR);
    if (st != NMV2_OK) return st;
    st = emit_event7(stream, NMV2_EV_CCU_CLEAN_DEPTH);
    if (st != NMV2_OK) return st;
    st = emit_event7(stream, NMV2_EV_CACHE_CLEAN);
    if (st != NMV2_OK) return st;
    st = emit_event7(stream, NMV2_EV_CACHE_INVALIDATE7);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_pkt7(stream, NMV2_CP_WAIT_MEM_WRITES, NULL, 0u);
    if (st != NMV2_OK) return st;
    return nmv2_pm4_emit_pkt7(stream, NMV2_CP_WAIT_FOR_IDLE, NULL, 0u);
}

nmv2_status_t nmv2_pm4_emit_blit_2d_surfaces(nmv2_pm4_stream_t *stream,
                                             const nmv2_surface_desc_t *src,
                                             const nmv2_rect_t *src_rect,
                                             const nmv2_surface_desc_t *dst,
                                             const nmv2_rect_t *dst_rect,
                                             bool linear_filter) {
    return nmv2_pm4_emit_blit_2d_surfaces_ex(stream, src, src_rect, dst, dst_rect, linear_filter, true);
}

nmv2_status_t nmv2_pm4_emit_blit_2d(nmv2_pm4_stream_t *stream, const nmv2_blit_desc_t *blit) {
    if (!blit || !blit->dst_bo || blit->dst_bo->iova == 0u) {
        return NMV2_ERR_INVALID_ARG;
    }

    if (blit->op == NMV2_BLIT_FILL_BUFFER) {
        if (blit->size_bytes == 0u || (blit->size_bytes % 4u) != 0u ||
            (blit->dst_offset % 64u) != 0u) {
            return NMV2_ERR_INVALID_ARG;
        }
        uint32_t texels = (uint32_t)(blit->size_bytes / 4u);
        uint32_t width = (texels <= 1024u) ? texels : 1024u;
        uint32_t height = (texels + width - 1u) / width;
        uint32_t stride = ((width * 4u + 63u) & ~63u);
        nmv2_surface_desc_t dst_surf = {
            .bo = blit->dst_bo,
            .offset = blit->dst_offset,
            .width = width,
            .height = height,
            .depth = 1u,
            .stride_bytes = stride,
            .format = NMV2_FMT_RGBA8_UNORM,
            .sample_count = 1u,
            .mip_levels = 1u,
            .array_layers = 1u,
        };
        float rgba[4] = {
            (float)(blit->fill_value & 0xFFu) / 255.0f,
            (float)((blit->fill_value >> 8) & 0xFFu) / 255.0f,
            (float)((blit->fill_value >> 16) & 0xFFu) / 255.0f,
            (float)((blit->fill_value >> 24) & 0xFFu) / 255.0f
        };
        return nmv2_pm4_emit_clear_2d(stream, &dst_surf, NULL, rgba);
    }

    if (!blit->src_bo || blit->src_bo->iova == 0u) {
        return NMV2_ERR_INVALID_ARG;
    }

    if (blit->op == NMV2_BLIT_COPY_BUFFER) {
        if (blit->size_bytes == 0u || (blit->src_offset % 64u) != 0u ||
            (blit->dst_offset % 64u) != 0u || (blit->size_bytes % 64u) != 0u) {
            return NMV2_ERR_INVALID_ARG;
        }
        uint32_t texels = (uint32_t)(blit->size_bytes / 4u);
        uint32_t width = (texels <= 1024u) ? texels : 1024u;
        uint32_t height = texels / width;
        uint32_t stride = width * 4u;
        nmv2_surface_desc_t s = {
            .bo = blit->src_bo, .offset = blit->src_offset,
            .width = width, .height = height, .depth = 1u,
            .stride_bytes = stride, .format = NMV2_FMT_RGBA8_UNORM,
            .sample_count = 1u, .mip_levels = 1u, .array_layers = 1u
        };
        nmv2_surface_desc_t d = s;
        d.bo = blit->dst_bo;
        d.offset = blit->dst_offset;
        return nmv2_pm4_emit_blit_2d_surfaces(stream, &s, NULL, &d, NULL, false);
    }

    if (blit->src_rect.width == 0u || blit->src_rect.height == 0u ||
        blit->dst_rect.width == 0u || blit->dst_rect.height == 0u) {
        return NMV2_ERR_INVALID_ARG;
    }

    uint32_t s_stride = blit->src_stride ? blit->src_stride : ((blit->src_rect.width * 4u + 63u) & ~63u);
    uint32_t d_stride = blit->dst_stride ? blit->dst_stride : ((blit->dst_rect.width * 4u + 63u) & ~63u);

    nmv2_surface_desc_t s = {
        .bo = blit->src_bo, .offset = blit->src_offset,
        .width = blit->src_rect.x + blit->src_rect.width,
        .height = blit->src_rect.y + blit->src_rect.height,
        .depth = 1u, .stride_bytes = s_stride,
        .format = NMV2_FMT_BGRA8_UNORM,
        .sample_count = 1u, .mip_levels = 1u, .array_layers = 1u
    };
    nmv2_surface_desc_t d = {
        .bo = blit->dst_bo, .offset = blit->dst_offset,
        .width = blit->dst_rect.x + blit->dst_rect.width,
        .height = blit->dst_rect.y + blit->dst_rect.height,
        .depth = 1u, .stride_bytes = d_stride,
        .format = NMV2_FMT_BGRA8_UNORM,
        .sample_count = 1u, .mip_levels = 1u, .array_layers = 1u
    };
    return nmv2_pm4_emit_blit_2d_surfaces(stream, &s, &blit->src_rect, &d, &blit->dst_rect, false);
}

static enum nmv2_a3xx_msaa_samples map_msaa_samples_u32(uint32_t samples) {
    if (samples >= 8u) return NMV2_MSAA_EIGHT;
    if (samples >= 4u) return NMV2_MSAA_FOUR;
    if (samples >= 2u) return NMV2_MSAA_TWO;
    return NMV2_MSAA_ONE;
}

static inline bool rp_color_slot_is_empty(const nmv2_render_pass_desc_t *desc, uint32_t i) {
    return desc->color[i].surface.bo == NULL &&
           (desc->color_surface_flags[i] & NMV2_SURFACE_FLAG_MEMORYLESS) == 0u &&
           desc->color[i].surface.format == NMV2_FMT_INVALID &&
           desc->color_resolve[i].bo == NULL;
}

static bool rp_has_memoryless_attachment(const nmv2_render_pass_desc_t *desc) {
    if (!desc) return false;
    for (uint32_t i = 0; i < desc->color_count && i < NMV2_MAX_COLOR_RTS; i++) {
        if ((desc->color_surface_flags[i] & NMV2_SURFACE_FLAG_MEMORYLESS) != 0u) {
            return true;
        }
    }
    if ((desc->depth_surface_flags & NMV2_SURFACE_FLAG_MEMORYLESS) != 0u) {
        return true;
    }
    if ((desc->stencil_surface_flags & NMV2_SURFACE_FLAG_MEMORYLESS) != 0u) {
        return true;
    }
    return false;
}

static bool rp_prefers_gmem_m3(const nmv2_render_pass_desc_t *desc) {
    if (!desc) return false;
    /* Stage C-C3 (AGX-RULING-StageC-C3 §3.5): framebuffer fetch reads GMEM in-shader
     * via bindless fb-read; GMEM binning is mandatory, never sysmem. */
    if ((desc->rp_flags & NMV2_RP_FLAG_USES_FB_FETCH) != 0u) {
        return true;
    }
    if (desc->use_gmem != 0u || (desc->rp_flags & NMV2_RP_FLAG_ALLOW_GMEM) != 0u) {
        return true;
    }
    if (rp_has_memoryless_attachment(desc)) {
        return true;
    }
    for (uint32_t i = 0; i < desc->color_count && i < NMV2_MAX_COLOR_RTS; i++) {
        if (rp_color_slot_is_empty(desc, i)) continue;
        if ((desc->color_surface_flags[i] & NMV2_SURFACE_FLAG_TRANSIENT) != 0u &&
            desc->color[i].load_action != NMV2_LOAD_LOAD &&
            desc->color[i].store_action != NMV2_STORE_STORE) {
            return true;
        }
    }
    if ((desc->depth_surface_flags & NMV2_SURFACE_FLAG_TRANSIENT) != 0u &&
        desc->depth_load_action != NMV2_LOAD_LOAD &&
        desc->depth_store_action != NMV2_STORE_STORE) {
        return true;
    }
    if ((desc->stencil_surface_flags & NMV2_SURFACE_FLAG_TRANSIENT) != 0u &&
        desc->stencil_load_action != NMV2_LOAD_LOAD &&
        desc->stencil_store_action != NMV2_STORE_STORE) {
        return true;
    }
    return false;
}

static nmv2_status_t validate_rp_attachment(const nmv2_surface_desc_t *surf,
                                            uint32_t surf_flags,
                                            nmv2_load_action_t load_act,
                                            nmv2_store_action_t store_act,
                                            bool has_resolve_target,
                                            bool expect_depth,
                                            bool expect_stencil,
                                            uint32_t fallback_w,
                                            uint32_t fallback_h,
                                            nmv2_a830_format_info_t *out_fmt,
                                            bool *out_has_backing) {
    if (!surf || !out_fmt || !out_has_backing) {
        return NMV2_ERR_INVALID_ARG;
    }
    if (surf->bo != NULL) {
        if (surf->bo->iova == 0u) {
            return NMV2_ERR_INVALID_ARG;
        }
        nmv2_status_t st = validate_surface(surf, out_fmt);
        if (st != NMV2_OK) {
            return st;
        }
        *out_has_backing = true;
    } else {
        /* 0052: Only memoryless attachments are permitted without backing BO,
         * and they cannot LOAD from or STORE directly into a missing backing BO. */
        if ((surf_flags & NMV2_SURFACE_FLAG_MEMORYLESS) == 0u) {
            return NMV2_ERR_INVALID_ARG;
        }
        if (load_act == NMV2_LOAD_LOAD || store_act == NMV2_STORE_STORE ||
            store_act == NMV2_STORE_STORE_AND_RESOLVE) {
            return NMV2_ERR_INVALID_ARG;
        }
        if (store_act == NMV2_STORE_MULTISAMPLE_RESOLVE && !has_resolve_target) {
            /* Allowed in planning if resolve target is attached or deferred,
             * wait: for color attachments we require valid resolve format if provided. */
            (void)has_resolve_target;
        }
        uint32_t eff_w = surf->width ? surf->width : fallback_w;
        uint32_t eff_h = surf->height ? surf->height : fallback_h;
        if (eff_w == 0u || eff_h == 0u) {
            return NMV2_ERR_INVALID_ARG;
        }
        nmv2_status_t st = nmv2_a830_map_pixel_format(surf->format, out_fmt);
        if (st != NMV2_OK) {
            return st;
        }
        *out_has_backing = false;
    }

    if (expect_stencil) {
        if (surf->format != NMV2_FMT_STENCIL8) return NMV2_ERR_INVALID_ARG;
    } else if (expect_depth) {
        if (!out_fmt->is_depth || surf->format == NMV2_FMT_STENCIL8) return NMV2_ERR_INVALID_ARG;
    } else {
        if (out_fmt->is_depth) return NMV2_ERR_INVALID_ARG;
    }
    return NMV2_OK;
}

#define NMV2_A830_GMEM_ALIGN_BYTES 24576ULL /* 6 CCUs * 4096 B = (1<<3) * 96 * 32 */

static inline uint64_t nmv2_align_up_gmem_a830(uint64_t bytes) {
    return ((bytes + NMV2_A830_GMEM_ALIGN_BYTES - 1ULL) / NMV2_A830_GMEM_ALIGN_BYTES) *
           NMV2_A830_GMEM_ALIGN_BYTES;
}

static inline uint32_t nmv2_calc_arr_pitch_div64(const nmv2_surface_desc_t *surf,
                                                 enum nmv2_a6xx_tile_mode tile,
                                                 uint32_t cpp) {
    uint64_t h = (uint64_t)surf->height;
    if (tile == NMV2_TILE6_3) {
        const uint64_t h_align = (cpp <= 1u) ? 32ULL : 16ULL;
        h = (h + h_align - 1ULL) & ~(h_align - 1ULL);
    }
    uint64_t bytes = (uint64_t)surf->stride_bytes * h;
    if (tile == NMV2_TILE6_3) {
        bytes = (bytes + 4095ULL) & ~4095ULL;
    }
    return (uint32_t)(bytes >> 6);
}

static nmv2_status_t emit_rb_resolve_attachment(nmv2_pm4_stream_t *stream,
                                                enum nmv2_a6xx_blit_event_type op_type,
                                                const nmv2_surface_desc_t *sys_surf,
                                                const nmv2_a830_format_info_t *sys_info,
                                                uint32_t gmem_offset,
                                                enum nmv2_a3xx_msaa_samples gmem_samples,
                                                uint32_t x0,
                                                uint32_t y0,
                                                uint32_t x1,
                                                uint32_t y1,
                                                bool is_depth,
                                                uint32_t clear_mask,
                                                uint32_t buffer_id,
                                                const uint32_t clear_dw[4]) {
    if (!stream || !sys_info || x1 < x0 || y1 < y0) {
        return NMV2_ERR_INVALID_ARG;
    }
    if (op_type != NMV2_BLIT_EVENT_CLEAR &&
        (!sys_surf || !sys_surf->bo || sys_surf->bo->iova == 0u)) {
        return NMV2_ERR_INVALID_ARG;
    }
    /* B6-3b (agy ruling D5): defensive RB_RESOLVE_OPERATION.BUFFER_ID slot
     * validation — color RTs occupy 0..7, depth 8, separate stencil 9
     * (a6xx.xml RB_RESOLVE_OPERATION BUFFER_ID; turnip tu_clear_blit.cc
     * concurrent-resolve groups keep .last = 0, so `last` stays 0 here).
     * STENCIL8 is the only is_depth-side format mapping to FMT6_8_UINT/bpp1
     * (nmv2_a830_map_pixel_format); depth formats map to FMT6_32_FLOAT. */
    if (is_depth) {
        bool stencil_fmt = (sys_info->fmt == NMV2_FMT6_8_UINT && sys_info->bpp == 1u);
        uint32_t required_slot = stencil_fmt ? NMV2_A8XX_RB_RESOLVE_BUFFER_ID_STENCIL
                                             : NMV2_A8XX_RB_RESOLVE_BUFFER_ID_DEPTH;
        if (buffer_id != required_slot) {
            return NMV2_ERR_INVALID_ARG;
        }
    } else if (buffer_id > 7u) {
        return NMV2_ERR_INVALID_ARG;
    }

    nmv2_status_t st;
    uint32_t cntl012[3] = {
        0u,
        nmv2_a8xx_pack_xy14(x0, y0),
        nmv2_a8xx_pack_xy14(x1, y1)
    };
    st = nmv2_pm4_emit_pkt4(stream, NMV2_REG_A6XX_RB_RESOLVE_CNTL_0, cntl012, 3u);
    if (st != NMV2_OK) return st;

    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_RB_RESOLVE_GMEM_BUFFER_CNTL, 0u);
    if (st != NMV2_OK) return st;

    uint32_t gmem_regs[2] = {
        nmv2_a8xx_rb_resolve_gmem_buffer_info(gmem_samples),
        gmem_offset
    };
    st = nmv2_pm4_emit_pkt4(stream, NMV2_REG_A6XX_RB_RESOLVE_GMEM_BUFFER_INFO, gmem_regs, 2u);
    if (st != NMV2_OK) return st;

    /* Depth/stencil sysmem backing on A830 must use tiled mode TILE6_3 */
    enum nmv2_a6xx_tile_mode tile = (is_depth || (sys_surf && sys_surf->tiled))
                                        ? NMV2_TILE6_3
                                        : NMV2_TILE6_LINEAR;
    enum nmv2_a3xx_color_swap res_swap = (tile == NMV2_TILE6_3) ? NMV2_SWAP_WZYX : sys_info->swap;
    enum nmv2_a3xx_msaa_samples sys_samples = sys_surf ? map_msaa_samples_u32(sys_surf->sample_count) : NMV2_MSAA_ONE;
    uint64_t va = sys_surf ? surface_iova(sys_surf) : 0ULL;
    uint32_t pitch = sys_surf ? ((sys_surf->stride_bytes >> 6) & 0xFFFFu) : 0u;
    uint32_t sys_cpp = sys_info->bpp * ((sys_surf && sys_surf->sample_count) ? sys_surf->sample_count : 1u);
    uint32_t arr_pitch = sys_surf ? nmv2_calc_arr_pitch_div64(sys_surf, tile, sys_cpp) : 0u;

    uint32_t sys_regs[5] = {
        nmv2_a8xx_rb_resolve_system_buffer_info(tile, 0u, sys_samples, res_swap, sys_info->fmt, 0u),
        (uint32_t)(va & 0xFFFFFFFFu),
        (uint32_t)(va >> 32),
        pitch,
        arr_pitch
    };
    st = nmv2_pm4_emit_pkt4(stream, NMV2_REG_A6XX_RB_RESOLVE_SYSTEM_BUFFER_INFO, sys_regs, 5u);
    if (st != NMV2_OK) return st;

    if (clear_dw && (op_type == NMV2_BLIT_EVENT_CLEAR || op_type == NMV2_BLIT_EVENT_STORE_AND_CLEAR)) {
        st = nmv2_pm4_emit_pkt4(stream, NMV2_REG_A6XX_RB_RESOLVE_CLEAR_COLOR_DW0, clear_dw, 4u);
        if (st != NMV2_OK) return st;
    }

    bool is_int_fmt = (sys_info->a2d_out_type == NMV2_OUTPUT_IFMT_2D_UINT ||
                       sys_info->a2d_out_type == NMV2_OUTPUT_IFMT_2D_SINT);
    uint32_t sample0 = ((is_depth || is_int_fmt) && op_type != NMV2_BLIT_EVENT_CLEAR) ? 1u : 0u;
    uint32_t op_depth = (is_depth && op_type != NMV2_BLIT_EVENT_CLEAR) ? 1u : 0u;
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_RB_RESOLVE_OPERATION,
                           nmv2_a8xx_rb_resolve_operation(op_type, sample0, op_depth,
                                                          clear_mask, 0u, buffer_id));
    if (st != NMV2_OK) return st;

    return emit_event7(stream, NMV2_EV_CCU_RESOLVE);
}

static bool nmv2_a830_blit_can_resolve(uint32_t pixel_format) {
    switch (pixel_format) {
    case NMV2_FMT_A8_UNORM:
    case NMV2_FMT_R8_UNORM:
    case NMV2_FMT_RGBA8_UNORM:
    case NMV2_FMT_RGBA8_SRGB:
    case NMV2_FMT_BGRA8_UNORM:
    case NMV2_FMT_BGRA8_SRGB:
    case NMV2_FMT_RGB10A2_UNORM:
    case NMV2_FMT_BGR10A2_UNORM:
        return true;
    default:
        return false;
    }
}

static bool nmv2_surf_can_align_16x4(const nmv2_surface_desc_t *s, uint32_t bpp,
                                     uint32_t ax2, uint32_t ay2) {
    if (!s || !s->bo || s->bo->iova == 0u || bpp == 0u) return false;
    if (s->tiled != 0u) return true;
    uint64_t row_need = (uint64_t)(ax2 + 1u) * (uint64_t)bpp;
    if (s->stride_bytes < row_need) return false;
    return s->bo->size >= s->offset + (uint64_t)ay2 * (uint64_t)s->stride_bytes + row_need;
}

static nmv2_status_t emit_gmem_store_cp_blit_a830(nmv2_pm4_stream_t *stream,
                                                  const nmv2_surface_desc_t *dst_surf,
                                                  const nmv2_a830_format_info_t *dst_info,
                                                  uint32_t gmem_offset,
                                                  uint32_t gmem_tile_w,
                                                  uint32_t gmem_cpp,
                                                  enum nmv2_a3xx_msaa_samples gmem_samples,
                                                  uint32_t wx,
                                                  uint32_t wy,
                                                  uint32_t rx0,
                                                  uint32_t ry0,
                                                  uint32_t rx1,
                                                  uint32_t ry1) {
    if (!stream || !dst_surf || !dst_info || !dst_surf->bo || dst_surf->bo->iova == 0u ||
        rx1 < rx0 || ry1 < ry0 || gmem_tile_w == 0u || gmem_cpp == 0u) {
        return NMV2_ERR_INVALID_ARG;
    }
    uint32_t gmem_pitch_bytes = gmem_tile_w * gmem_cpp;
    if ((gmem_pitch_bytes & 63u) != 0u) {
        return NMV2_ERR_INVALID_ARG;
    }
    nmv2_status_t st;
    /* Q1 ③: switch marker to BLIT2DSCALE (keep GMEM RB_CCU_CACHE_CNTL untouched; GMEM < 0x9CC000). */
    st = emit_marker(stream, NMV2_RM6_BLIT2DSCALE, false);
    if (st != NMV2_OK) return st;

    /* Q1 ②: refresh TPL1_A2D_WINDOW_OFFSET for current tile (required under gmem_pass_keep). */
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A7XX_TPL1_A2D_WINDOW_OFFSET,
                           nmv2_a8xx_pack_xy14(wx, wy));
    if (st != NMV2_OK) return st;

    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_RB_A2D_PIXEL_CNTL, 0u);
    if (st != NMV2_OK) return st;

    enum nmv2_a6xx_tile_mode dtile = dst_surf->tiled ? NMV2_TILE6_3 : NMV2_TILE6_LINEAR;
    enum nmv2_a3xx_color_swap eff_dst_swap =
        (dtile != NMV2_TILE6_LINEAR) ? NMV2_SWAP_WZYX : dst_info->swap;
    bool is_int_fmt = (dst_info->a2d_out_type == NMV2_OUTPUT_IFMT_2D_UINT ||
                       dst_info->a2d_out_type == NMV2_OUTPUT_IFMT_2D_SINT);

    /* Q1 ①: exact clipped tile coords in IB1 -> SCISSOR=0, copy_fast=0 (supports MSAA average & swap). */
    uint32_t blt_cntl = (((uint32_t)dst_info->fmt & 0xFFu) << 8) |
                        (0xFu << 20) |
                        (((uint32_t)dst_info->r2d_ifmt & 0x7u) << 24);
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_RB_A2D_BLT_CNTL, blt_cntl);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_GRAS_A2D_BLT_CNTL, blt_cntl);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_TPL1_A2D_BLT_CNTL,
                           ((uint32_t)NMV2_TEX_2D & 0x7u) << 29);
    if (st != NMV2_OK) return st;

    uint32_t sp_a2d = (dst_info->r2d_ifmt == NMV2_R2D_FLOAT16 ? 1u : 0u) |
                      (((uint32_t)dst_info->a2d_out_type & 0x3u) << 1) |
                      (((uint32_t)dst_info->fmt & 0xFFu) << 3) |
                      (dst_info->is_srgb ? (1u << 11) : 0u) |
                      (0xFu << 12);
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A7XX_SP_A2D_OUTPUT_INFO, sp_a2d);
    if (st != NMV2_OK) return st;

    /* Mesa tu_clear_blit.cc:5623-5672 (store_cp_blit<A8XX>):
     * GMEM (TILE6_2, MUTABLEEN=0) always uses identity swap WZYX;
     * Gen8 address is gmem_offset directly (no gmem_base). */
    enum nmv2_a6xx_format src_hw_fmt =
        (dst_info->fmt == NMV2_FMT6_10_10_10_2_UNORM_DEST) ? NMV2_FMT6_10_10_10_2_UNORM : dst_info->fmt;
    uint32_t samples_avg = (!is_int_fmt && !dst_info->is_depth) ? (1u << 18) : 0u;
    uint32_t src_info = ((uint32_t)src_hw_fmt & 0xFFu) |
                        (((uint32_t)NMV2_TILE6_2 & 0x3u) << 8) |
                        (((uint32_t)NMV2_SWAP_WZYX & 0x3u) << 10) |
                        (dst_info->is_srgb ? (1u << 13) : 0u) |
                        (((uint32_t)gmem_samples & 0x3u) << 14) |
                        samples_avg |
                        (1u << 20) | (1u << 22);
    uint64_t gmem_va = (uint64_t)gmem_offset;
    uint32_t src_regs[5] = {
        src_info,
        (dst_surf->width & 0x7FFFu) | ((dst_surf->height & 0x7FFFu) << 15),
        (uint32_t)(gmem_va & 0xFFFFFFFFu),
        (uint32_t)(gmem_va >> 32),
        ((gmem_pitch_bytes >> 6) & 0xFFFFu) << 9
    };
    st = nmv2_pm4_emit_pkt4(stream, NMV2_REG_A7XX_TPL1_A2D_SRC_TEXTURE_INFO, src_regs, 5u);
    if (st != NMV2_OK) return st;
    uint32_t zero_flags[3] = { 0u, 0u, 0u };
    st = nmv2_pm4_emit_pkt4(stream, NMV2_REG_A7XX_TPL1_A2D_SRC_TEXTURE_FLAG_BASE, zero_flags, 3u);
    if (st != NMV2_OK) return st;

    uint64_t dst_va = surface_iova(dst_surf);
    uint32_t dst_info_val = ((uint32_t)dst_info->fmt & 0xFFu) |
                            (((uint32_t)dtile & 0x3u) << 8) |
                            (((uint32_t)eff_dst_swap & 0x3u) << 10) |
                            (dst_info->is_srgb ? (1u << 13) : 0u);
    uint32_t dst_regs[4] = {
        dst_info_val,
        (uint32_t)(dst_va & 0xFFFFFFFFu),
        (uint32_t)(dst_va >> 32),
        (dst_surf->stride_bytes >> 6) & 0xFFFFu
    };
    st = nmv2_pm4_emit_pkt4(stream, NMV2_REG_A6XX_RB_A2D_DEST_BUFFER_INFO, dst_regs, 4u);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_pkt4(stream, NMV2_REG_A6XX_RB_A2D_DEST_FLAG_BUFFER_BASE, zero_flags, 3u);
    if (st != NMV2_OK) return st;

    uint32_t coords[6] = {
        (rx0 & 0x1FFFFu) << 8,
        (rx1 & 0x1FFFFu) << 8,
        (ry0 & 0x1FFFFu) << 8,
        (ry1 & 0x1FFFFu) << 8,
        nmv2_a8xx_pack_xy14(rx0, ry0),
        nmv2_a8xx_pack_xy14(rx1, ry1)
    };
    st = nmv2_pm4_emit_pkt4(stream, NMV2_REG_A8XX_GRAS_A2D_SRC_XMIN, coords, 6u);
    if (st != NMV2_OK) return st;

    /* Q1 ④: pre-blit sync (GMEM writes visible to TPL1 + finish prior BLIT clear/load). */
    st = emit_event7(stream, NMV2_EV_CACHE_INVALIDATE7);
    if (st != NMV2_OK) return st;
    st = emit_event7(stream, NMV2_EV_CCU_RESOLVE_CLEAN);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_pkt7(stream, NMV2_CP_WAIT_FOR_IDLE, NULL, 0u);
    if (st != NMV2_OK) return st;
    b6_on_wfi(stream);

    uint32_t blit_op = (uint32_t)NMV2_BLIT_OP_SCALE;
    st = nmv2_pm4_emit_pkt7(stream, NMV2_CP_BLIT, &blit_op, 1u);
    if (st != NMV2_OK) return st;

    /* MAPS-B4: `CP_BLIT` reads GMEM at `gmem_offset = 0` asynchronously; without this fence the
     * same tile's depth `EV_CCU_RESOLVE` (or the next tile's `BLIT_EVENT_CLEAR` + 3D draw)
     * overwrites `gmem_offset = 0` with the clear colour while the BLIT is still reading it, and
     * the teardown `CCU_INVALIDATE_COLOR` discards the edge tile's unflushed Color CCU rows —
     * which blanks multi-tile GMEM passes (Maps 173 multi-tile MSAA, Torchlight 3D). Always on
     * (edge tiles only); `NM_V2_POST_BLIT_WFI=0` is the explicit escape. */
    if (post_blit_wfi_enabled()) {
        st = emit_event7(stream, NMV2_EV_CCU_CLEAN_COLOR);
        if (st != NMV2_OK) return st;
        b6_on_ccu_clean(stream);
        st = nmv2_pm4_emit_pkt7(stream, NMV2_CP_WAIT_FOR_IDLE, NULL, 0u);
        if (st != NMV2_OK) return st;
        b6_on_wfi(stream);
    }

    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A7XX_TPL1_A2D_WINDOW_OFFSET, 0u);
    if (st != NMV2_OK) return st;

    /* Q1 ③: restore BIN_RESOLVE marker for subsequent MRT/depth resolves in this tile. */
    return emit_marker(stream, NMV2_RM6_BIN_RESOLVE, true);
}

nmv2_status_t nmv2_pm4_plan_gmem_pass(const nmv2_render_pass_desc_t *desc,
                                      nmv2_gmem_plan_t *out_plan) {
    if (!desc || !out_plan || desc->color_count > NMV2_MAX_COLOR_RTS ||
        desc->render_width == 0u || desc->render_height == 0u) {
        return NMV2_ERR_INVALID_ARG;
    }
    memset(out_plan, 0, sizeof(*out_plan));

    bool depth_present = (desc->depth_surface.bo != NULL) ||
                         ((desc->depth_surface_flags & NMV2_SURFACE_FLAG_MEMORYLESS) != 0u &&
                          desc->depth_surface.format != NMV2_FMT_INVALID);
    bool stencil_present = (desc->stencil_surface.bo != NULL) ||
                           ((desc->stencil_surface_flags & NMV2_SURFACE_FLAG_MEMORYLESS) != 0u &&
                            desc->stencil_surface.format != NMV2_FMT_INVALID);
    bool any_live_color = false;
    for (uint32_t i = 0; i < desc->color_count; i++) {
        if (!rp_color_slot_is_empty(desc, i)) {
            any_live_color = true;
            break;
        }
    }
    if (!any_live_color && !depth_present && !stencil_present) {
        return NMV2_ERR_INVALID_ARG;
    }

    nmv2_a830_format_info_t rt_info[NMV2_MAX_COLOR_RTS];
    nmv2_a830_format_info_t dinfo, sinfo;
    memset(rt_info, 0, sizeof(rt_info));
    memset(&dinfo, 0, sizeof(dinfo));
    memset(&sinfo, 0, sizeof(sinfo));

    bool any_missing_backing = false;
    bool has_memoryless = rp_has_memoryless_attachment(desc);
    uint32_t eff_samples = desc->sample_count ? desc->sample_count : 1u;
    bool has_resolve_action = ((desc->rp_flags & NMV2_RP_FLAG_HAS_RESOLVE) != 0u);

    for (uint32_t i = 0; i < desc->color_count; i++) {
        if (rp_color_slot_is_empty(desc, i)) continue;
        bool has_res_target = (desc->color_resolve[i].bo != NULL);
        if (has_res_target) {
            nmv2_a830_format_info_t rinfo;
            nmv2_status_t rst = validate_surface(&desc->color_resolve[i], &rinfo);
            if (rst != NMV2_OK || rinfo.is_depth) {
                return NMV2_ERR_INVALID_ARG;
            }
            has_resolve_action = true;
        }
        if (desc->color[i].store_action == NMV2_STORE_MULTISAMPLE_RESOLVE ||
            desc->color[i].store_action == NMV2_STORE_STORE_AND_RESOLVE) {
            has_resolve_action = true;
        }
        bool backing = false;
        nmv2_status_t st = validate_rp_attachment(&desc->color[i].surface,
                                                  desc->color_surface_flags[i],
                                                  desc->color[i].load_action,
                                                  desc->color[i].store_action,
                                                  has_res_target,
                                                  false, false,
                                                  desc->render_width, desc->render_height,
                                                  &rt_info[i], &backing);
        if (st != NMV2_OK) {
            return st;
        }
        if (!backing) {
            any_missing_backing = true;
        }
        if (desc->color[i].surface.sample_count > eff_samples) {
            eff_samples = desc->color[i].surface.sample_count;
        }
    }

    if (depth_present) {
        bool dbacking = false;
        nmv2_status_t st = validate_rp_attachment(&desc->depth_surface,
                                                  desc->depth_surface_flags,
                                                  desc->depth_load_action,
                                                  desc->depth_store_action,
                                                  false, true, false,
                                                  desc->render_width, desc->render_height,
                                                  &dinfo, &dbacking);
        if (st != NMV2_OK) {
            return st;
        }
        if (!dbacking) {
            any_missing_backing = true;
        }
        if (desc->depth_surface.sample_count > eff_samples) {
            eff_samples = desc->depth_surface.sample_count;
        }
    } else if (desc->depth_load_action == NMV2_LOAD_CLEAR) {
        return NMV2_ERR_INVALID_ARG;
    }

    if (stencil_present) {
        bool sbacking = false;
        nmv2_status_t st = validate_rp_attachment(&desc->stencil_surface,
                                                  desc->stencil_surface_flags,
                                                  desc->stencil_load_action,
                                                  desc->stencil_store_action,
                                                  false, false, true,
                                                  desc->render_width, desc->render_height,
                                                  &sinfo, &sbacking);
        if (st != NMV2_OK) {
            return st;
        }
        if (!sbacking) {
            any_missing_backing = true;
        }
        if (desc->stencil_surface.sample_count > eff_samples) {
            eff_samples = desc->stencil_surface.sample_count;
        }
    } else if (desc->stencil_load_action == NMV2_LOAD_CLEAR && !depth_present) {
        return NMV2_ERR_INVALID_ARG;
    }

    /* Compute overflow-safe int64_t clamped render_area (0053) */
    int64_t ix0 = 0;
    int64_t iy0 = 0;
    int64_t ix1 = (int64_t)desc->render_width;
    int64_t iy1 = (int64_t)desc->render_height;
    if (desc->has_render_area != 0u) {
        int64_t ra_x0 = (int64_t)desc->render_area.x;
        int64_t ra_y0 = (int64_t)desc->render_area.y;
        int64_t ra_x1 = ra_x0 + (int64_t)desc->render_area.width;
        int64_t ra_y1 = ra_y0 + (int64_t)desc->render_area.height;
        if (ra_x0 > ix0) ix0 = ra_x0;
        if (ra_y0 > iy0) iy0 = ra_y0;
        if (ra_x1 < ix1) ix1 = ra_x1;
        if (ra_y1 < iy1) iy1 = ra_y1;
    }
    bool has_intersection = (ix1 > ix0 && iy1 > iy0);
    if (has_intersection) {
        out_plan->render_area.x = (uint32_t)ix0;
        out_plan->render_area.y = (uint32_t)iy0;
        out_plan->render_area.width = (uint32_t)(ix1 - ix0);
        out_plan->render_area.height = (uint32_t)(iy1 - iy0);
    }

    if (!rp_prefers_gmem_m3(desc)) {
        out_plan->valid = 1u;
        out_plan->use_gmem = 0u;
        out_plan->sysmem_fallback_reason = 1u; /* GMEM not enabled */
        return NMV2_OK;
    }

    /* fix8: A830 GMEM resolve writes/loads in 16x4 CCU blocks; demote unpadded
     * backed LINEAR attachments to SYSMEM (memoryless attachments have bo==NULL
     * and are never intercepted). */
    if (!any_missing_backing && !has_memoryless &&
        (desc->sample_count <= 1u) &&
        (desc->rp_flags & NMV2_RP_FLAG_HAS_RESOLVE) == 0u) {
        bool linear_16x4_ok = true;
        for (uint32_t i = 0u; i < desc->color_count && linear_16x4_ok; i++) {
            const nmv2_surface_desc_t *s = &desc->color[i].surface;
            if (s->bo != NULL && surface_iova(s) != 0ULL && !s->tiled) {
                uint32_t csamp = s->sample_count ? s->sample_count : eff_samples;
                if (eff_samples > csamp) csamp = eff_samples;
                uint32_t cpp = rt_info[i].bpp * csamp;
                const bool exact_store_ok = (csamp <= 1u) && (desc->color[i].load_action != NMV2_LOAD_LOAD);
                uint32_t req_stride = exact_store_ok ? (s->width * cpp) : (((s->width + 15u) & ~15u) * cpp);
                uint64_t req_bytes = exact_store_ok
                    ? ((uint64_t)(s->height > 0u ? (s->height - 1u) : 0u) * (uint64_t)s->stride_bytes + (uint64_t)req_stride)
                    : ((uint64_t)s->stride_bytes * (((uint64_t)s->height + 3ULL) & ~3ULL));
                if ((s->stride_bytes & 63u) != 0u || s->stride_bytes < req_stride ||
                    (s->bo->size > 0ULL && (s->offset > s->bo->size || req_bytes > s->bo->size - s->offset))) {
                    linear_16x4_ok = false;
                }
            }
            const nmv2_surface_desc_t *rs = &desc->color_resolve[i];
            if (linear_16x4_ok && rs->bo != NULL && surface_iova(rs) != 0ULL && !rs->tiled) {
                nmv2_a830_format_info_t rinfo;
                if (validate_surface(rs, &rinfo) == NMV2_OK) {
                    uint32_t rcpp = rinfo.bpp * (rs->sample_count ? rs->sample_count : 1u);
                    uint32_t req_stride = ((rs->width + 15u) & ~15u) * rcpp;
                    uint64_t req_bytes = (uint64_t)rs->stride_bytes * (((uint64_t)rs->height + 3ULL) & ~3ULL);
                    if ((rs->stride_bytes & 63u) != 0u || rs->stride_bytes < req_stride ||
                        (rs->bo->size > 0ULL && (rs->offset > rs->bo->size || req_bytes > rs->bo->size - rs->offset))) {
                        linear_16x4_ok = false;
                    }
                }
            }
        }
        if (linear_16x4_ok && depth_present && desc->depth_surface.bo != NULL &&
            surface_iova(&desc->depth_surface) != 0ULL && !desc->depth_surface.tiled) {
            const nmv2_surface_desc_t *s = &desc->depth_surface;
            uint32_t dsamp = s->sample_count ? s->sample_count : eff_samples;
            if (eff_samples > dsamp) dsamp = eff_samples;
            uint32_t cpp = dinfo.bpp * dsamp;
            uint32_t req_stride = ((s->width + 15u) & ~15u) * cpp;
            uint64_t req_bytes = (uint64_t)s->stride_bytes * (((uint64_t)s->height + 3ULL) & ~3ULL);
            if ((s->stride_bytes & 63u) != 0u || s->stride_bytes < req_stride ||
                (s->bo->size > 0ULL && (s->offset > s->bo->size || req_bytes > s->bo->size - s->offset))) {
                linear_16x4_ok = false;
            }
        }
        if (linear_16x4_ok && stencil_present && desc->stencil_surface.bo != NULL &&
            surface_iova(&desc->stencil_surface) != 0ULL && !desc->stencil_surface.tiled) {
            const nmv2_surface_desc_t *s = &desc->stencil_surface;
            uint32_t ssamp = s->sample_count ? s->sample_count : eff_samples;
            if (eff_samples > ssamp) ssamp = eff_samples;
            uint32_t cpp = sinfo.bpp * ssamp;
            uint32_t req_stride = ((s->width + 15u) & ~15u) * cpp;
            uint64_t req_bytes = (uint64_t)s->stride_bytes * (((uint64_t)s->height + 3ULL) & ~3ULL);
            if ((s->stride_bytes & 63u) != 0u || s->stride_bytes < req_stride ||
                (s->bo->size > 0ULL && (s->offset > s->bo->size || req_bytes > s->bo->size - s->offset))) {
                linear_16x4_ok = false;
            }
        }
        if (!linear_16x4_ok) {
            out_plan->valid = 1u;
            out_plan->use_gmem = 0u;
            out_plan->sysmem_fallback_reason = 3u; /* LINEAR attachment not 16x4 CCU-safe */
            return NMV2_OK;
        }
    }

    /* A830 hardware bin candidate table (tile_align_w = 96, tile_align_h = 32).
     * B6-3b (agy ruling D6b): 9 candidates in pixel-area descending order, all
     * tw % 96 == 0 && th % 32 == 0; 384x256 / 384x128 / 288x256 appended to cut
     * large-RT tile counts (3200x2136: 12x17=204 -> 9x9=81 tiles, -60.3%). */
    /* fix12 Q3: 17 candidates (8 large bins prepended for 4x MSAA / big canvas passes). */
    static const uint32_t k_cand_w[17] = { 960u, 768u, 768u, 576u, 768u, 576u, 384u, 576u,
                                           384u, 384u, 288u, 288u, 192u, 192u, 96u, 96u, 96u };
    static const uint32_t k_cand_h[17] = { 512u, 512u, 384u, 512u, 256u, 384u, 512u, 256u,
                                           256u, 128u, 256u, 128u, 128u,  64u, 96u, 64u, 32u };

    /* B6-3b (agy ruling D6a): min single-pixel byte count across all
     * GMEM-resident attachments (tu_pass.h min_cpp semantics). The candidate
     * loop enforces (tw * min_cpp) % 64 == 0 (64B pitch alignment); with
     * min_cpp == 1 (Stencil8 / R8-type attachment) that forces tw % 192 == 0,
     * excluding 96 and 288. */
    uint32_t min_cpp = 0u;
    for (uint32_t i = 0u; i < desc->color_count; i++) {
        if (rp_color_slot_is_empty(desc, i)) continue;
        uint32_t csamp = desc->color[i].surface.sample_count
                             ? desc->color[i].surface.sample_count
                             : eff_samples;
        if (eff_samples > csamp) csamp = eff_samples;
        uint32_t cpp = rt_info[i].bpp * csamp;
        if (min_cpp == 0u || cpp < min_cpp) min_cpp = cpp;
    }
    if (depth_present) {
        uint32_t dsamp = desc->depth_surface.sample_count
                             ? desc->depth_surface.sample_count
                             : eff_samples;
        if (eff_samples > dsamp) dsamp = eff_samples;
        uint32_t cpp = dinfo.bpp * dsamp;
        if (min_cpp == 0u || cpp < min_cpp) min_cpp = cpp;
    }
    if (stencil_present) {
        uint32_t ssamp = desc->stencil_surface.sample_count
                             ? desc->stencil_surface.sample_count
                             : eff_samples;
        if (eff_samples > ssamp) ssamp = eff_samples;
        uint32_t cpp = sinfo.bpp * ssamp;
        if (min_cpp == 0u || cpp < min_cpp) min_cpp = cpp;
    }
    if (min_cpp == 0u) min_cpp = 4u; /* no attachments: conservative default (ruling) */

    bool found_bin = false;
    uint32_t chosen_w = 0u;
    uint32_t chosen_h = 0u;
    uint64_t chosen_used = 0u;
    uint32_t tmp_coff[NMV2_MAX_COLOR_RTS];
    uint32_t tmp_ccpp[NMV2_MAX_COLOR_RTS];
    uint32_t tmp_doff = 0u, tmp_dcpp = 0u;
    uint32_t tmp_soff = 0u, tmp_scpp = 0u;

    for (uint32_t c = 0u; c < 17u; c++) {
        uint32_t tw = k_cand_w[c];
        uint32_t th = k_cand_h[c];
        /* B6-3b (agy ruling D6a): 64B pitch alignment filter — with min_cpp == 1
         * this forces tw % 192 == 0 (skips 96 and 288); cpp >= 2 keeps all
         * candidate widths (96/192/288/384 all 64B-aligned). */
        if (((tw * min_cpp) % 64u) != 0u) continue;
        /* fix11 B1: when any effective attachment has gmem_cpp == 1 (1x A8/R8),
         * enforce tile_w multiple of lcm(96, 64) = 192 explicitly so every
         * (tile_w * gmem_cpp) stays 64B pitch-aligned. */
        if (min_cpp == 1u && (tw % 192u) != 0u) continue;
        /* Avoid picking unnecessarily large bins on tiny render targets.
         * B6-3b: the 96-wide / 32-tall guards apply only when a 96-wide bin is
         * 64B-aligned ((96 * min_cpp) % 64 == 0); for min_cpp == 1 the guards
         * would otherwise double-filter 64x32/64x64 R8-type targets (tw > 96
         * skips 192/384 while tw == 96 is killed by the alignment filter) and
         * wrongly fall back to sysmem. */
        if (desc->render_width <= 96u && tw > 96u && ((96u * min_cpp) % 64u) == 0u) continue;
        if (desc->render_width <= 192u && tw > 192u) continue;
        if (desc->render_height <= 32u && th > 32u && ((96u * min_cpp) % 64u) == 0u) continue;
        if (desc->render_height <= 64u && th > 64u) continue;
        if (desc->render_width <= 384u && tw > 384u) continue;
        if (desc->render_height <= 256u && th > 256u) continue;

        uint64_t pixels = (uint64_t)tw * (uint64_t)th;
        uint64_t off = 0u;
        memset(tmp_coff, 0, sizeof(tmp_coff));
        memset(tmp_ccpp, 0, sizeof(tmp_ccpp));
        tmp_doff = 0u;
        tmp_dcpp = 0u;
        tmp_soff = 0u;
        tmp_scpp = 0u;

        bool overflow = false;
        for (uint32_t i = 0; i < desc->color_count; i++) {
            if (rp_color_slot_is_empty(desc, i)) continue;
            uint32_t csamp = desc->color[i].surface.sample_count
                                 ? desc->color[i].surface.sample_count
                                 : eff_samples;
            if (eff_samples > csamp) csamp = eff_samples;
            uint32_t cpp = rt_info[i].bpp * csamp;
            uint64_t bytes = pixels * (uint64_t)cpp;
            uint64_t abytes = nmv2_align_up_gmem_a830(bytes);
            if (off > UINT64_MAX - abytes) {
                overflow = true;
                break;
            }
            tmp_coff[i] = (uint32_t)off;
            tmp_ccpp[i] = cpp;
            off += abytes;
        }
        if (!overflow && depth_present) {
            uint32_t dsamp = desc->depth_surface.sample_count
                                 ? desc->depth_surface.sample_count
                                 : eff_samples;
            if (eff_samples > dsamp) dsamp = eff_samples;
            uint32_t dcpp = dinfo.bpp * dsamp;
            uint64_t bytes = pixels * (uint64_t)dcpp;
            uint64_t abytes = nmv2_align_up_gmem_a830(bytes);
            if (off > UINT64_MAX - abytes) {
                overflow = true;
            } else {
                tmp_doff = (uint32_t)off;
                tmp_dcpp = dcpp;
                off += abytes;
            }
        }
        if (!overflow && stencil_present) {
            uint32_t ssamp = desc->stencil_surface.sample_count
                                 ? desc->stencil_surface.sample_count
                                 : eff_samples;
            if (eff_samples > ssamp) ssamp = eff_samples;
            uint32_t scpp = sinfo.bpp * ssamp;
            uint64_t bytes = pixels * (uint64_t)scpp;
            uint64_t abytes = nmv2_align_up_gmem_a830(bytes);
            if (off > UINT64_MAX - abytes) {
                overflow = true;
            } else {
                tmp_soff = (uint32_t)off;
                tmp_scpp = scpp;
                off += abytes;
            }
        }

        /* Cap GMEM attachments below the A830 CCU/VPC carveout (0x9CC000) */
        if (!overflow && off <= (uint64_t)NMV2_A830_GMEM_DEPTH_CCU_OFFSET) {
            found_bin = true;
            chosen_w = tw;
            chosen_h = th;
            chosen_used = off;
            break;
        }
    }

    if (!found_bin) {
        /* 0052: memoryless attachments without backing BO cannot spill to sysmem */
        if (any_missing_backing || has_memoryless) {
            memset(out_plan, 0, sizeof(*out_plan));
            return NMV2_ERR_CAPACITY;
        }
        out_plan->valid = 1u;
        out_plan->use_gmem = 0u;
        out_plan->sysmem_fallback_reason = 2u; /* GMEM footprint exceeds usable GMEM */
        return NMV2_OK;
    }

    out_plan->valid = 1u;
    out_plan->use_gmem = 1u;
    out_plan->tile_w = chosen_w;
    out_plan->tile_h = chosen_h;
    out_plan->nbins_x = (desc->render_width + chosen_w - 1u) / chosen_w;
    out_plan->nbins_y = (desc->render_height + chosen_h - 1u) / chosen_h;
    for (uint32_t i = 0; i < desc->color_count; i++) {
        out_plan->color_gmem_offset[i] = tmp_coff[i];
        out_plan->color_gmem_cpp[i] = tmp_ccpp[i];
    }
    out_plan->depth_gmem_offset = tmp_doff;
    out_plan->depth_gmem_cpp = tmp_dcpp;
    out_plan->stencil_gmem_offset = tmp_soff;
    out_plan->stencil_gmem_cpp = tmp_scpp;
    out_plan->gmem_bytes_used = (uint32_t)chosen_used;
    out_plan->sysmem_fallback_reason = 0u;

    /* 0053 A8XX render-area tile cull: strictly single-sampled, color-only,
     * no resolve, no queries, no secondary cmdbuf, valid render_area. */
    bool can_tile_cull = ((desc->rp_flags & NMV2_RP_FLAG_TILE_CULL) != 0u) &&
                         (eff_samples <= 1u) &&
                         !depth_present &&
                         !stencil_present &&
                         !has_resolve_action &&
                         ((desc->rp_flags & NMV2_RP_FLAG_HAS_QUERIES) == 0u) &&
                         ((desc->rp_flags & NMV2_RP_FLAG_SECONDARY) == 0u) &&
                         (desc->has_render_area != 0u);

    if (can_tile_cull) {
        out_plan->tile_cull_enabled = 1u;
        if (!has_intersection) {
            out_plan->active_bin_x0 = 0u;
            out_plan->active_bin_y0 = 0u;
            out_plan->active_bin_x1 = 0u;
            out_plan->active_bin_y1 = 0u;
        } else {
            uint32_t ax0 = (uint32_t)(ix0 / (int64_t)chosen_w);
            uint32_t ay0 = (uint32_t)(iy0 / (int64_t)chosen_h);
            uint32_t ax1 = (uint32_t)((ix1 + (int64_t)chosen_w - 1) / (int64_t)chosen_w);
            uint32_t ay1 = (uint32_t)((iy1 + (int64_t)chosen_h - 1) / (int64_t)chosen_h);
            if (ax1 > out_plan->nbins_x) ax1 = out_plan->nbins_x;
            if (ay1 > out_plan->nbins_y) ay1 = out_plan->nbins_y;
            out_plan->active_bin_x0 = ax0;
            out_plan->active_bin_y0 = ay0;
            out_plan->active_bin_x1 = ax1;
            out_plan->active_bin_y1 = ay1;
        }
    } else {
        out_plan->tile_cull_enabled = 0u;
        out_plan->active_bin_x0 = 0u;
        out_plan->active_bin_y0 = 0u;
        out_plan->active_bin_x1 = out_plan->nbins_x;
        out_plan->active_bin_y1 = out_plan->nbins_y;
    }

    return NMV2_OK;
}

/* ==========================================================================
 * Stage C-C3 2a (AGX-RULING-StageC-C3-MEMOBJ.md §1): GMEM fb-fetch bindless
 * texture descriptor (A8XX_TEX_MEMOBJ_0..7 + desc[8..15]=0).
 *
 * Key ruled truths (never guessed; cross-checked fd6_gmem.cc / tu_clear_blit.cc):
 *  - base_addr = color_gmem_offset[rt_idx]; gmem_base_iova (0x04000000) is
 *    deliberately NOT added (A8XX TILE6_2 TPL1 addresses GMEM by pure internal
 *    byte offset; adding 0x04000000 would read 64MiB out of bounds).
 *  - width/height = full render surface (ir3 fb-read uses full-screen fragcoord,
 *    not tile_w/tile_h).
 *  - swap forced WZYX(0); swiz = (X,Y,Z,W); tile_mode = TILE6_2; flag_en/prt_en/
 *    tile_all = 0; srgb from rt_info; tex_line_offset_bits = tile_w*cpp*8.
 * ========================================================================== */
void nmv2_pm4_build_fbfetch_tex_desc(const nmv2_gmem_plan_t *plan,
                                     const nmv2_render_pass_desc_t *desc,
                                     const nmv2_a830_format_info_t *rt_info,
                                     uint32_t eff_samples,
                                     uint32_t rt_idx,
                                     uint32_t out_dw[16])
{
    const nmv2_surface_desc_t *surf = &desc->color[rt_idx].surface;
    const uint64_t base_addr = (uint64_t)plan->color_gmem_offset[rt_idx];
    const uint32_t depth = (surf->array_layers > 0u) ? surf->array_layers : 1u;
    const uint32_t rt_samples = (surf->sample_count != 0u) ? surf->sample_count : eff_samples;
    const enum nmv2_a3xx_msaa_samples msaa =
        (rt_samples >= 8u) ? NMV2_MSAA_EIGHT :
        (rt_samples >= 4u) ? NMV2_MSAA_FOUR  :
        (rt_samples >= 2u) ? NMV2_MSAA_TWO   : NMV2_MSAA_ONE;
    const uint32_t tex_line_bits = plan->tile_w * plan->color_gmem_cpp[rt_idx] * 8u;

    memset(out_dw, 0, sizeof(uint32_t) * 16u); /* desc[8..15] = 0 */
    if (plan->color_gmem_cpp[rt_idx] == 0u || surf->format == NMV2_FMT_INVALID) {
        return;
    }
    /* G-P0-10: A8_UNORM stores alpha in channel X in GMEM (WZYX), so fb_fetch must swizzle (0,0,0,X). */
    const bool is_a8 = (surf->format == NMV2_FMT_A8_UNORM);
    const enum nmv2_a8xx_tex_swiz swz_r = is_a8 ? NMV2_A8XX_SWIZ_ZERO : NMV2_A8XX_SWIZ_X;
    const enum nmv2_a8xx_tex_swiz swz_g = is_a8 ? NMV2_A8XX_SWIZ_ZERO : NMV2_A8XX_SWIZ_Y;
    const enum nmv2_a8xx_tex_swiz swz_b = is_a8 ? NMV2_A8XX_SWIZ_ZERO : NMV2_A8XX_SWIZ_Z;
    const enum nmv2_a8xx_tex_swiz swz_a = is_a8 ? NMV2_A8XX_SWIZ_X    : NMV2_A8XX_SWIZ_W;
    out_dw[0] = nmv2_a8xx_tex_memobj_0(base_addr);
    out_dw[1] = nmv2_a8xx_tex_memobj_1(base_addr, NMV2_TEX_2D, depth);
    out_dw[2] = nmv2_a8xx_tex_memobj_2(desc->render_width, desc->render_height, msaa);
    out_dw[3] = nmv2_a8xx_tex_memobj_3(rt_info[rt_idx].fmt, NMV2_SWAP_WZYX,
                                       swz_r, swz_g, swz_b, swz_a);
    out_dw[4] = nmv2_a8xx_tex_memobj_4(NMV2_TILE6_2, 0u, 0u, 0u,
                                       rt_info[rt_idx].is_srgb ? 1u : 0u, 0ULL);
    out_dw[5] = nmv2_a8xx_tex_memobj_5(0ULL, 0u, 0u, 0u);
    out_dw[6] = nmv2_a8xx_tex_memobj_6(tex_line_bits, 0u, 0u);
    out_dw[7] = nmv2_a8xx_tex_memobj_7(0u, 0u, 0u);
}

nmv2_status_t nmv2_pm4_build_fbfetch_desc_table(const nmv2_gmem_plan_t *plan,
                                                const nmv2_render_pass_desc_t *desc,
                                                const nmv2_a830_format_info_t *rt_info,
                                                uint32_t eff_samples,
                                                uint32_t out_table_dwords[1008u])
{
    /* G-P0-1: Only zero unused prefix once and populate fb-read slots 55..62 (512 B active). */
    memset(out_table_dwords, 0, sizeof(uint32_t) * (55u * 16u));
    memset(&out_table_dwords[55u * 16u], 0, sizeof(uint32_t) * (8u * 16u));
    for (uint32_t rt = 0u; rt < desc->color_count && rt < NMV2_MAX_COLOR_RTS; rt++) {
        if (plan->color_gmem_cpp[rt] == 0u || desc->color[rt].surface.format == NMV2_FMT_INVALID) {
            continue;
        }
        nmv2_pm4_build_fbfetch_tex_desc(plan, desc, rt_info, eff_samples, rt,
                                        &out_table_dwords[(55u + rt) * 16u]);
    }
    return NMV2_OK;
}

nmv2_status_t nmv2_pm4_emit_fbfetch_bindless(nmv2_pm4_stream_t *stream,
                                             uint64_t desc_bo_iova)
{
    /* PKT4(SP_GFX_BINDLESS_BASE(4)=0xAB12, 2): DESC_SIZE=64B(3) in low 2 bits. */
    uint32_t base_dw[2];
    base_dw[0] = (uint32_t)((desc_bo_iova & ~0x3ULL) | NMV2_A6XX_BINDLESS_DESC_64B);
    base_dw[1] = (uint32_t)(desc_bo_iova >> 32);
    nmv2_status_t st = nmv2_pm4_emit_pkt4(stream,
                                          NMV2_REG_A7XX_SP_GFX_BINDLESS_BASE(4u),
                                          base_dw, 2u);
    if (st != NMV2_OK) return st;
    /* PKT4(SP_GFX_BINDLESS_INVALIDATE=0xAB08, 1) = 1 : flush descriptor cache. */
    return nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_SP_GFX_BINDLESS_INVALIDATE, 1u);
}

nmv2_status_t nmv2_pm4_build_fbfetch_tex_desc_for_rp(const nmv2_gmem_plan_t *plan,
                                                     const nmv2_render_pass_desc_t *desc,
                                                     uint32_t rt_idx,
                                                     uint32_t out_dw[16])
{
    if (!plan || !desc || !out_dw || rt_idx >= desc->color_count || rt_idx >= NMV2_MAX_COLOR_RTS) {
        return NMV2_ERR_INVALID_ARG;
    }
    /* G-P0-10: Sparse nil / Memoryless MRT slot yields an all-zero descriptor instead of failing the pass. */
    if (desc->color[rt_idx].surface.format == NMV2_FMT_INVALID || plan->color_gmem_cpp[rt_idx] == 0u) {
        memset(out_dw, 0, sizeof(uint32_t) * 16u);
        return NMV2_OK;
    }
    nmv2_a830_format_info_t rt_info[NMV2_MAX_COLOR_RTS];
    memset(rt_info, 0, sizeof(rt_info));
    if (desc->color[rt_idx].surface.bo != NULL) {
        nmv2_status_t vst = validate_surface(&desc->color[rt_idx].surface, &rt_info[rt_idx]);
        if (vst != NMV2_OK) return vst;
    } else {
        nmv2_status_t fst = nmv2_a830_map_pixel_format(desc->color[rt_idx].surface.format, &rt_info[rt_idx]);
        if (fst != NMV2_OK) return fst;
    }
    const uint32_t eff_samples = (desc->sample_count != 0u) ? desc->sample_count : 1u;
    nmv2_pm4_build_fbfetch_tex_desc(plan, desc, rt_info, eff_samples, rt_idx, out_dw);
    return NMV2_OK;
}
static bool gmem_tile_clipped_rect(const nmv2_render_pass_desc_t *desc,
                                   const nmv2_gmem_plan_t *plan,
                                   uint32_t tile_x,
                                   uint32_t tile_y,
                                   uint32_t *out_wx,
                                   uint32_t *out_wy,
                                   uint32_t *out_rx0,
                                   uint32_t *out_ry0,
                                   uint32_t *out_rx1,
                                   uint32_t *out_ry1) {
    uint32_t bin_w = plan->tile_w ? plan->tile_w : 96u;
    uint32_t bin_h = plan->tile_h ? plan->tile_h : 32u;
    uint64_t wx = (uint64_t)tile_x * (uint64_t)bin_w;
    uint64_t wy = (uint64_t)tile_y * (uint64_t)bin_h;
    if (wx >= desc->render_width || wy >= desc->render_height) {
        *out_wx = *out_wy = *out_rx0 = *out_ry0 = *out_rx1 = *out_ry1 = 0u;
        return false;
    }

    uint64_t tx0 = wx;
    uint64_t ty0 = wy;
    uint64_t tx1 = wx + (uint64_t)bin_w - 1ULL;
    uint64_t ty1 = wy + (uint64_t)bin_h - 1ULL;
    if (tx1 >= desc->render_width) tx1 = (uint64_t)desc->render_width - 1ULL;
    if (ty1 >= desc->render_height) ty1 = (uint64_t)desc->render_height - 1ULL;

    if (plan->tile_cull_enabled) {
        if (plan->render_area.width == 0u || plan->render_area.height == 0u) {
            *out_wx = *out_wy = *out_rx0 = *out_ry0 = *out_rx1 = *out_ry1 = 0u;
            return false;
        }
        uint64_t ax0 = (uint64_t)plan->render_area.x;
        uint64_t ay0 = (uint64_t)plan->render_area.y;
        uint64_t ax1 = ax0 + (uint64_t)plan->render_area.width - 1ULL;
        uint64_t ay1 = ay0 + (uint64_t)plan->render_area.height - 1ULL;
        if (ax0 > tx1 || ay0 > ty1 || ax1 < tx0 || ay1 < ty0) {
            *out_wx = *out_wy = *out_rx0 = *out_ry0 = *out_rx1 = *out_ry1 = 0u;
            return false;
        }
    }

    *out_wx = (uint32_t)wx;
    *out_wy = (uint32_t)wy;
    *out_rx0 = (uint32_t)tx0;
    *out_ry0 = (uint32_t)ty0;
    *out_rx1 = (uint32_t)tx1;
    *out_ry1 = (uint32_t)ty1;
    return true;
}

/* B6-3a: state-aware pass/tile-begin barrier. Replaces the unconditional
 * nmv2_pm4_emit_gmem_sysmem_barrier(stream, use_gmem, true, true, false) in
 * emit_rp_begin_internal. mode<7: baseline bytes. mode>=7: skip CCU
 * clean/invalidate events proven redundant by barrier_state (B3, in-pass and
 * out-of-pass); mode>=8: full skip when the target region is already coherent
 * (the draw_idx==0 skip) and a single trailing WFI instead of WMW+WFI+WFME
 * (B4). The CCU region switch itself is never skipped unless the whole
 * barrier is skipped (region already matches and coherent). */
static nmv2_status_t emit_pass_begin_barrier(nmv2_pm4_stream_t *stream, bool use_gmem) {
    uint32_t mode = nmv2_pm4_ws_gmem_mode();
    if (mode < 7u) {
        return nmv2_pm4_emit_gmem_sysmem_barrier(stream, use_gmem, true, true, false);
    }

    uint32_t s = stream->barrier_state;
    bool ccu_coherent = (s & NMV2_BARRIER_STATE_CCU_FLUSHED) != 0u &&
                        (s & NMV2_BARRIER_STATE_CCU_INVALIDATED) != 0u &&
                        (s & NMV2_BARRIER_STATE_WFI_DONE) != 0u;
    bool region_ok = use_gmem ? ((s & NMV2_BARRIER_STATE_CCU_GMEM_REGION) != 0u)
                              : ((s & NMV2_BARRIER_STATE_CCU_GMEM_REGION) == 0u);
    bool skip_inv = (s & NMV2_BARRIER_STATE_CCU_INVALIDATED) != 0u &&
                    (s & NMV2_BARRIER_STATE_WFI_DONE) != 0u;
    nmv2_status_t st;

    if (ccu_coherent && region_ok && mode >= 8u) {
        return NMV2_OK; /* fully redundant: zero packets (B4 draw_idx==0 skip) */
    }

    if (!ccu_coherent) {
        st = emit_event7(stream, NMV2_EV_CCU_CLEAN_COLOR);
        if (st != NMV2_OK) return st;
        b6_on_ccu_clean(stream);
        st = emit_event7(stream, NMV2_EV_CCU_CLEAN_DEPTH);
        if (st != NMV2_OK) return st;
        b6_on_ccu_clean(stream);
    }
    if (!skip_inv) {
        st = emit_event7(stream, NMV2_EV_CCU_INVALIDATE_COLOR);
        if (st != NMV2_OK) return st;
        b6_on_ccu_inv(stream);
        st = emit_event7(stream, NMV2_EV_CCU_INVALIDATE_DEPTH);
        if (st != NMV2_OK) return st;
        b6_on_ccu_inv(stream);
    }

    if (mode >= 8u) {
        /* B4: single trailing WFI (Mesa tu6_emit_flushes consolidation).
         * WFI subsumes WMW for the preceding clean/invalidate writeback. */
        st = nmv2_pm4_emit_pkt7(stream, NMV2_CP_WAIT_FOR_IDLE, NULL, 0u);
        if (st != NMV2_OK) return st;
        b6_on_wfi(stream);
    } else {
        st = nmv2_pm4_emit_pkt7(stream, NMV2_CP_WAIT_MEM_WRITES, NULL, 0u);
        if (st != NMV2_OK) return st;
        st = nmv2_pm4_emit_pkt7(stream, NMV2_CP_WAIT_FOR_IDLE, NULL, 0u);
        if (st != NMV2_OK) return st;
        st = nmv2_pm4_emit_pkt7(stream, NMV2_CP_WAIT_FOR_ME, NULL, 0u);
        if (st != NMV2_OK) return st;
        b6_on_wfi(stream);
    }

    st = emit_ccu_cntl(stream, use_gmem);
    if (st != NMV2_OK) return st;
    return emit_vpc_gmem_carveout(stream, use_gmem);
}

typedef enum {
    NMV2_GMEM_PHASE_LEGACY_FULL = 0, /* NATIVE_METAL_GMEM_PASS_KEEP=0 原始路径 */
    NMV2_GMEM_PHASE_PASS_ONLY   = 1, /* Pass/Segment 级单次进入与退出 GMEM */
    NMV2_GMEM_PHASE_TILE_FAST   = 2, /* Per-Tile 轻量 bin 渲染与并发 resolve */
} nmv2_gmem_phase_t;

/* MAPS-B2/B3 helpers (AUDIT-LIVE-MAPS-PM4-BLACKSCREEN \u00a73 Fixes 2/3). */

/* MAPS-B2: one A2D `BLIT_OP_SCALE` resolve of an MSAA SYSMEM source into its 1x target,
 * mirroring pm4-a740 sysmem_3d.cpp:1596-1797 `emit_sysmem_msaa_resolve` with the A830
 * register packing of `emit_gmem_store_cp_blit_a830` above (Mesa tu_clear_blit.cc
 * store_cp_blit / fd6_view.cc). The caller owns the pre/post CCU sync. */
static nmv2_status_t emit_sysmem_msaa_resolve_blit_a830(nmv2_pm4_stream_t *stream,
                                                        const nmv2_surface_desc_t *src,
                                                        const nmv2_a830_format_info_t *sinfo,
                                                        const nmv2_surface_desc_t *dst,
                                                        const nmv2_a830_format_info_t *dinfo,
                                                        uint32_t rw, uint32_t rh,
                                                        uint32_t samples) {
    if (!stream || !src || !src->bo || src->bo->iova == 0u ||
        !dst || !dst->bo || dst->bo->iova == 0u ||
        !sinfo || !dinfo || rw == 0u || rh == 0u || samples < 2u) {
        return NMV2_ERR_INVALID_ARG;
    }
    uint64_t src_va = surface_iova(src);
    uint64_t dst_va = surface_iova(dst);
    if ((src_va & 0x3FULL) != 0u || (dst_va & 0x3FULL) != 0u) {
        return NMV2_ERR_INVALID_ARG;
    }
    /* MT-B2: rect must fit both surfaces (GRAS_A2D_DEST_BR OOB-SMMU guard). */
    if (rw > src->width || rh > src->height || rw > dst->width || rh > dst->height) {
        return NMV2_ERR_INVALID_ARG;
    }
    enum nmv2_a6xx_tile_mode stile = src->tiled ? NMV2_TILE6_3 : NMV2_TILE6_LINEAR;
    enum nmv2_a6xx_tile_mode dtile = dst->tiled ? NMV2_TILE6_3 : NMV2_TILE6_LINEAR;
    /* Mesa fd6_pipe2swap: tiled always WZYX; linear preserves the format swap. */
    enum nmv2_a3xx_color_swap src_swap = (stile != NMV2_TILE6_LINEAR) ? NMV2_SWAP_WZYX : sinfo->swap;
    enum nmv2_a3xx_color_swap dst_swap = (dtile != NMV2_TILE6_LINEAR) ? NMV2_SWAP_WZYX : dinfo->swap;
    bool is_int_fmt = (sinfo->a2d_out_type == NMV2_OUTPUT_IFMT_2D_UINT ||
                       sinfo->a2d_out_type == NMV2_OUTPUT_IFMT_2D_SINT);

    nmv2_status_t st = emit_marker(stream, NMV2_RM6_BLIT2DSCALE, false);
    if (st != NMV2_OK) return st;
    /* MT-B2: defensive A2D window scissor/offset (emit_clear_2d_raw parity). */
    st = emit_window_scissor(stream, 0u, 0u, rw - 1u, rh - 1u);
    if (st != NMV2_OK) return st;
    st = emit_window_offset(stream, 0u, 0u);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_RB_A2D_PIXEL_CNTL, 0u);
    if (st != NMV2_OK) return st;
    uint32_t blt_cntl = (((uint32_t)dinfo->fmt & 0xFFu) << 8) |
                        (0xFu << 20) |
                        (((uint32_t)dinfo->r2d_ifmt & 0x7u) << 24);
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_RB_A2D_BLT_CNTL, blt_cntl);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_GRAS_A2D_BLT_CNTL, blt_cntl);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_TPL1_A2D_BLT_CNTL,
                           ((uint32_t)NMV2_TEX_2D & 0x7u) << 29);
    if (st != NMV2_OK) return st;
    uint32_t sp_a2d = (sinfo->r2d_ifmt == NMV2_R2D_FLOAT16 ? 1u : 0u) |
                      (((uint32_t)dinfo->a2d_out_type & 0x3u) << 1) |
                      (((uint32_t)dinfo->fmt & 0xFFu) << 3) |
                      (dinfo->is_srgb ? (1u << 11) : 0u) |
                      (0xFu << 12);
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A7XX_SP_A2D_OUTPUT_INFO, sp_a2d);
    if (st != NMV2_OK) return st;

    /* SRC = the MSAA surface; SAMPLES_AVERAGE only for non-integer formats
     * (Mesa tu_clear_blit.cc:6052-6053: pure-integer resolves pick sample 0). MT-B2: TPL1
     * source uses FMT6_10_10_10_2_UNORM (0x36) where RB/A2D dest carries the RB-only _DEST
     * (0x37) — macOS EDR BGR10A2 CAMetalLayer (reference :2436-2437 / :2911). */
    enum nmv2_a6xx_format src_hw_fmt =
        (sinfo->fmt == NMV2_FMT6_10_10_10_2_UNORM_DEST) ? NMV2_FMT6_10_10_10_2_UNORM : sinfo->fmt;
    uint32_t samples_avg = !is_int_fmt ? (1u << 18) : 0u;
    uint32_t src_info = ((uint32_t)src_hw_fmt & 0xFFu) |
                        (((uint32_t)stile & 0x3u) << 8) |
                        (((uint32_t)src_swap & 0x3u) << 10) |
                        (sinfo->is_srgb ? (1u << 13) : 0u) |
                        (((uint32_t)map_msaa_samples_u32(samples) & 0x3u) << 14) |
                        samples_avg |
                        (1u << 20) | (1u << 22);
    uint32_t src_regs[5] = {
        src_info,
        (src->width & 0x7FFFu) | ((src->height & 0x7FFFu) << 15),
        (uint32_t)(src_va & 0xFFFFFFFFu),
        (uint32_t)(src_va >> 32),
        ((src->stride_bytes >> 6) & 0xFFFFu) << 9
    };
    st = nmv2_pm4_emit_pkt4(stream, NMV2_REG_A7XX_TPL1_A2D_SRC_TEXTURE_INFO, src_regs, 5u);
    if (st != NMV2_OK) return st;
    uint32_t zero_flags[3] = { 0u, 0u, 0u };
    st = nmv2_pm4_emit_pkt4(stream, NMV2_REG_A7XX_TPL1_A2D_SRC_TEXTURE_FLAG_BASE, zero_flags, 3u);
    if (st != NMV2_OK) return st;

    /* DEST = the 1x resolve target (the SAMPLES field stays 0 = MSAA_ONE). */
    uint32_t dst_info_val = ((uint32_t)dinfo->fmt & 0xFFu) |
                            (((uint32_t)dtile & 0x3u) << 8) |
                            (((uint32_t)dst_swap & 0x3u) << 10) |
                            (dinfo->is_srgb ? (1u << 13) : 0u);
    uint32_t dst_regs[4] = {
        dst_info_val,
        (uint32_t)(dst_va & 0xFFFFFFFFu),
        (uint32_t)(dst_va >> 32),
        (dst->stride_bytes >> 6) & 0xFFFFu
    };
    st = nmv2_pm4_emit_pkt4(stream, NMV2_REG_A6XX_RB_A2D_DEST_BUFFER_INFO, dst_regs, 4u);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_pkt4(stream, NMV2_REG_A6XX_RB_A2D_DEST_FLAG_BUFFER_BASE, zero_flags, 3u);
    if (st != NMV2_OK) return st;

    uint32_t coords[6] = {
        0u,
        ((rw - 1u) & 0x1FFFFu) << 8,
        0u,
        ((rh - 1u) & 0x1FFFFu) << 8,
        nmv2_a8xx_pack_xy14(0u, 0u),
        nmv2_a8xx_pack_xy14(rw - 1u, rh - 1u)
    };
    st = nmv2_pm4_emit_pkt4(stream, NMV2_REG_A8XX_GRAS_A2D_SRC_XMIN, coords, 6u);
    if (st != NMV2_OK) return st;

    uint32_t blit_op = (uint32_t)NMV2_BLIT_OP_SCALE;
    st = nmv2_pm4_emit_pkt7(stream, NMV2_CP_BLIT, &blit_op, 1u);
    if (st != NMV2_OK) return st;

    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A7XX_TPL1_A2D_WINDOW_OFFSET, 0u);
    if (st != NMV2_OK) return st;
    return NMV2_OK;
}

/* MAPS-B2: per-color-attachment SYSMEM MSAA resolve driver for `emit_rp_end_internal`'s
 * !use_gmem branch. Live forensics: without it the CAMetalLayer IOSurface addresses appeared
 * 0 times in batch_0002..0016.pm4 \u2014 a 4x MSAA SYSMEM pass never wrote a byte to the present
 * target, so the screen kept its initial all-zero black. */
static nmv2_status_t emit_sysmem_msaa_resolves_a830(nmv2_pm4_stream_t *stream,
                                                    const nmv2_render_pass_desc_t *desc) {
    const uint32_t eff = desc->sample_count ? desc->sample_count : 1u;
    bool any = false;
    for (uint32_t i = 0u; i < desc->color_count; i++) {
        nmv2_store_action_t sa = desc->color[i].store_action;
        if (sa != NMV2_STORE_MULTISAMPLE_RESOLVE && sa != NMV2_STORE_STORE_AND_RESOLVE) continue;
        const nmv2_surface_desc_t *cs = &desc->color[i].surface;
        const nmv2_surface_desc_t *rs = &desc->color_resolve[i];
        if (!cs->bo || cs->bo->iova == 0u || !rs->bo || rs->bo->iova == 0u) continue;
        uint32_t smp = cs->sample_count ? cs->sample_count : eff;
        if (smp <= 1u && eff <= 1u) continue;
        any = true;
        break;
    }
    if (!any) return NMV2_OK;

    /* MT-B1 pre-sync: the A830 UCHE iron law — EV_CACHE_CLEAN *before* EV_CACHE_INVALIDATE7,
     * or the invalidate discards uncommitted dirty L2 lines; then the CCU resolve-clean plus a
     * full ME drain (WMW + WFI, nmv2_pm4_emit_rb_to_tpl1_barrier parity) so TPL1 sees the prior
     * SYSMEM 3D renders (or a previous pass's Store). */
    nmv2_status_t st = emit_event7(stream, NMV2_EV_CACHE_CLEAN);
    if (st != NMV2_OK) return st;
    b6_on_uche_clean(stream);
    st = emit_event7(stream, NMV2_EV_CACHE_INVALIDATE7);
    if (st != NMV2_OK) return st;
    b6_on_uche_inv(stream);
    st = emit_event7(stream, NMV2_EV_CCU_RESOLVE_CLEAN);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_pkt7(stream, NMV2_CP_WAIT_MEM_WRITES, NULL, 0u);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_pkt7(stream, NMV2_CP_WAIT_FOR_IDLE, NULL, 0u);
    if (st != NMV2_OK) return st;
    b6_on_wfi(stream);

    for (uint32_t i = 0u; i < desc->color_count; i++) {
        nmv2_store_action_t sa = desc->color[i].store_action;
        if (sa != NMV2_STORE_MULTISAMPLE_RESOLVE && sa != NMV2_STORE_STORE_AND_RESOLVE) continue;
        const nmv2_surface_desc_t *cs = &desc->color[i].surface;
        const nmv2_surface_desc_t *rs = &desc->color_resolve[i];
        if (!cs->bo || cs->bo->iova == 0u || !rs->bo || rs->bo->iova == 0u) continue;
        uint32_t smp = cs->sample_count ? cs->sample_count : eff;
        if (smp <= 1u && eff <= 1u) continue;
        nmv2_a830_format_info_t sinfo, dinfo;
        st = validate_surface(cs, &sinfo);
        if (st != NMV2_OK) return st;
        st = validate_surface(rs, &dinfo);
        if (st != NMV2_OK) return st;
        if (sinfo.fmt != dinfo.fmt) return NMV2_ERR_INVALID_ARG;
        st = emit_sysmem_msaa_resolve_blit_a830(stream, cs, &sinfo, rs, &dinfo,
                                                desc->render_width, desc->render_height, smp);
        if (st != NMV2_OK) return st;
    }

    /* MT-B1 post-sync: full writeback — CCU clean + UCHE clean + WMW + WFI — so the resolved
     * CAMetalLayer IOSurface is coherent in DRAM/SLC even when defer_end == true skips the
     * pass-end tail's own EV_CACHE_CLEAN + WMW. */
    st = emit_event7(stream, NMV2_EV_CCU_CLEAN_COLOR);
    if (st != NMV2_OK) return st;
    b6_on_ccu_clean(stream);
    st = emit_event7(stream, NMV2_EV_CACHE_CLEAN);
    if (st != NMV2_OK) return st;
    b6_on_uche_clean(stream);
    st = nmv2_pm4_emit_pkt7(stream, NMV2_CP_WAIT_MEM_WRITES, NULL, 0u);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_pkt7(stream, NMV2_CP_WAIT_FOR_IDLE, NULL, 0u);
    if (st != NMV2_OK) return st;
    b6_on_wfi(stream);
    return NMV2_OK;
}

/* MAPS-B3: SYSMEM MSAA pre-clear through GMEM. A2D CP_BLIT cannot write dst.samples > 1
 * (Mesa fd6_view.cc:560-566, tu_clear_blit.cc:5310; pm4-a740 sysmem_3d.cpp:676-681 refuses
 * the same shape), so a 1x A2D clear of a 4x surface leaves 3/4 stale samples (live
 * forensics: depth kept 0.0f instead of 1.0f, stencil 0x00 instead of 0x80). This runs the
 * same empty-body chunk loop the flex replay uses (pass begin + per-tile begin/end fast +
 * pass end) with LOAD_CLEAR + STORE, so every sample macro-block reaches SYSMEM through
 * the hardware CCU resolve. Returns NMV2_ERR_UNSUPPORTED when GMEM planning is impossible;
 * the caller then applies the linear width\u00d7samples A2D fallback or refuses TILE6_3 MSAA. */
static nmv2_status_t emit_sysmem_msaa_preclear_a830(nmv2_pm4_stream_t *stream,
                                                    const nmv2_render_pass_desc_t *desc) {
    nmv2_render_pass_desc_t cdesc = *desc;
    /* The pre-clear is its own GMEM cycle regardless of the outer pass's SYSMEM mode. */
    cdesc.use_gmem = 1u;
    /* MT-B3: sanitize to CLEAR-only. A `cdesc = *desc` copy keeps the non-CLEAR attachments'
     * store actions and resolve targets, so the pre-clear would write uninitialized GMEM
     * garbage into LOAD_DONT_CARE/LOAD_LOAD surfaces or resolve them before any draw ran. */
    memset(cdesc.color_resolve, 0, sizeof(cdesc.color_resolve));
    cdesc.rp_flags &= ~(NMV2_RP_FLAG_HAS_RESOLVE | NMV2_RP_FLAG_USES_FB_FETCH);
    for (uint32_t i = 0u; i < cdesc.color_count; i++) {
        if (rp_color_slot_is_empty(&cdesc, i)) continue;
        if (cdesc.color[i].load_action != NMV2_LOAD_CLEAR) {
            cdesc.color[i].load_action = NMV2_LOAD_DONT_CARE;
            cdesc.color[i].store_action = NMV2_STORE_DONT_CARE;
        } else if (cdesc.color[i].surface.bo != NULL && cdesc.color[i].surface.bo->iova != 0u) {
            cdesc.color[i].store_action = NMV2_STORE_STORE;
        } else {
            cdesc.color[i].store_action = NMV2_STORE_DONT_CARE;   /* memoryless: nothing to write back */
        }
    }
    if (cdesc.depth_load_action != NMV2_LOAD_CLEAR) {
        cdesc.depth_load_action = NMV2_LOAD_DONT_CARE;
        cdesc.depth_store_action = NMV2_STORE_DONT_CARE;
        memset(&cdesc.depth_surface, 0, sizeof(cdesc.depth_surface));
        cdesc.depth_surface_flags = 0u;
    } else if (cdesc.depth_surface.bo != NULL && cdesc.depth_surface.bo->iova != 0u) {
        cdesc.depth_store_action = NMV2_STORE_STORE;
    } else {
        cdesc.depth_store_action = NMV2_STORE_DONT_CARE;
    }
    if (cdesc.stencil_load_action != NMV2_LOAD_CLEAR) {
        cdesc.stencil_load_action = NMV2_LOAD_DONT_CARE;
        cdesc.stencil_store_action = NMV2_STORE_DONT_CARE;
        memset(&cdesc.stencil_surface, 0, sizeof(cdesc.stencil_surface));
        cdesc.stencil_surface_flags = 0u;
    } else if (cdesc.stencil_surface.bo != NULL && cdesc.stencil_surface.bo->iova != 0u) {
        cdesc.stencil_store_action = NMV2_STORE_STORE;
    } else {
        cdesc.stencil_store_action = NMV2_STORE_DONT_CARE;
    }
    nmv2_gmem_plan_t plan;
    nmv2_status_t st = nmv2_pm4_plan_gmem_pass(&cdesc, &plan);
    if (st != NMV2_OK) return st;
    if (!plan.valid || !plan.use_gmem) return NMV2_ERR_UNSUPPORTED;
    /* MT-B4: refuse with 0 bytes emitted when the tile loop would not fit the current IB1
     * segment (the caller then applies the linear width-samples fallback or errors out). */
    const uint64_t need_dw = 256ULL + (uint64_t)plan.nbins_x * (uint64_t)plan.nbins_y * 224ULL;
    const uint64_t room_dw = (stream->word_capacity >= stream->word_count)
                                 ? ((uint64_t)stream->word_capacity - (uint64_t)stream->word_count)
                                 : 0ULL;
    if (need_dw > room_dw) return NMV2_ERR_UNSUPPORTED;
    st = nmv2_pm4_emit_gmem_pass_begin(stream, &cdesc, &plan);
    if (st != NMV2_OK) return st;
    for (uint32_t ty = 0u; ty < plan.nbins_y; ty++) {
        for (uint32_t tx = 0u; tx < plan.nbins_x; tx++) {
            st = nmv2_pm4_emit_gmem_tile_begin_fast(stream, &cdesc, &plan, tx, ty);
            if (st != NMV2_OK) return st;
            st = nmv2_pm4_emit_gmem_tile_end_fast(stream, &cdesc, &plan, tx, ty);
            if (st != NMV2_OK) return st;
        }
    }
    st = nmv2_pm4_emit_gmem_pass_end(stream, &cdesc, &plan);
    if (st != NMV2_OK) return st;
    return NMV2_OK;
}

static nmv2_status_t emit_rp_begin_internal(nmv2_pm4_stream_t *stream,
                                            const nmv2_render_pass_desc_t *desc,
                                            const nmv2_gmem_plan_t *plan,
                                            uint32_t tile_x,
                                            uint32_t tile_y,
                                            bool allow_resolve,
                                            nmv2_gmem_phase_t gphase) {
    if (!stream || !desc || !plan || !plan->valid ||
        desc->color_count > NMV2_MAX_COLOR_RTS ||
        desc->render_width == 0u || desc->render_height == 0u) {
        return NMV2_ERR_INVALID_ARG;
    }

    bool depth_present = (desc->depth_surface.bo != NULL) ||
                         ((desc->depth_surface_flags & NMV2_SURFACE_FLAG_MEMORYLESS) != 0u &&
                          desc->depth_surface.format != NMV2_FMT_INVALID);
    bool stencil_present = (desc->stencil_surface.bo != NULL) ||
                           ((desc->stencil_surface_flags & NMV2_SURFACE_FLAG_MEMORYLESS) != 0u &&
                            desc->stencil_surface.format != NMV2_FMT_INVALID);
    bool any_live_color = false;
    for (uint32_t i = 0; i < desc->color_count; i++) {
        if (!rp_color_slot_is_empty(desc, i)) {
            any_live_color = true;
            break;
        }
    }
    if (!any_live_color && !depth_present && !stencil_present) {
        return NMV2_ERR_INVALID_ARG;
    }

    nmv2_a830_format_info_t rt_info[NMV2_MAX_COLOR_RTS];
    memset(rt_info, 0, sizeof(rt_info));
    bool rt_has_backing[NMV2_MAX_COLOR_RTS];
    memset(rt_has_backing, 0, sizeof(rt_has_backing));
    for (uint32_t i = 0; i < desc->color_count; i++) {
        if (rp_color_slot_is_empty(desc, i)) continue;
        nmv2_status_t st = validate_rp_attachment(&desc->color[i].surface,
                                                  desc->color_surface_flags[i],
                                                  desc->color[i].load_action,
                                                  desc->color[i].store_action,
                                                  desc->color_resolve[i].bo != NULL,
                                                  false, false,
                                                  desc->render_width, desc->render_height,
                                                  &rt_info[i], &rt_has_backing[i]);
        if (st != NMV2_OK) {
            return st;
        }
        if (!plan->use_gmem && !rt_has_backing[i]) {
            return NMV2_ERR_INVALID_ARG;
        }
    }

    nmv2_a830_format_info_t dinfo;
    memset(&dinfo, 0, sizeof(dinfo));
    bool depth_has_backing = false;
    if (depth_present) {
        nmv2_status_t st = validate_rp_attachment(&desc->depth_surface,
                                                  desc->depth_surface_flags,
                                                  desc->depth_load_action,
                                                  desc->depth_store_action,
                                                  false, true, false,
                                                  desc->render_width, desc->render_height,
                                                  &dinfo, &depth_has_backing);
        if (st != NMV2_OK) {
            return st;
        }
        if (!plan->use_gmem && !depth_has_backing) {
            return NMV2_ERR_INVALID_ARG;
        }
    } else if (desc->depth_load_action == NMV2_LOAD_CLEAR) {
        return NMV2_ERR_INVALID_ARG;
    }

    nmv2_a830_format_info_t sinfo;
    memset(&sinfo, 0, sizeof(sinfo));
    bool stencil_has_backing = false;
    if (stencil_present) {
        nmv2_status_t st = validate_rp_attachment(&desc->stencil_surface,
                                                  desc->stencil_surface_flags,
                                                  desc->stencil_load_action,
                                                  desc->stencil_store_action,
                                                  false, false, true,
                                                  desc->render_width, desc->render_height,
                                                  &sinfo, &stencil_has_backing);
        if (st != NMV2_OK) {
            return st;
        }
        if (!plan->use_gmem && !stencil_has_backing) {
            return NMV2_ERR_INVALID_ARG;
        }
    } else if (desc->stencil_load_action == NMV2_LOAD_CLEAR && !depth_present) {
        return NMV2_ERR_INVALID_ARG;
    }

    nmv2_status_t st;
    bool use_gmem = (plan->use_gmem != 0u);
    if (!use_gmem) {
        /* MAPS-B3: sample-aware clears. A2D CP_BLIT cannot write dst.samples > 1 (Mesa
         * fd6_view.cc:560-566, tu_clear_blit.cc:5310; pm4-a740 sysmem_3d.cpp:676-681 refuses
         * the same shape), so a 1x A2D clear of an MSAA surface leaves 3/4 stale samples
         * (live forensics: depth kept 0.0f instead of 1.0f, stencil 0x00 instead of 0x80).
         * MSAA clears pre-clear through GMEM (empty-body LOAD_CLEAR -> STORE chunk loop, full
         * sample coverage via the hardware CCU resolve); when GMEM planning is impossible the
         * TILE6_LINEAR fallback widens the A2D rect by the sample count, and TILE6_3 MSAA is
         * refused rather than silently half-cleared. */
        const uint32_t eff_s = desc->sample_count ? desc->sample_count : 1u;
        bool any_msaa_clear = false;
        for (uint32_t i = 0; i < desc->color_count; i++) {
            if (rp_color_slot_is_empty(desc, i)) continue;
            uint32_t smp_i = desc->color[i].surface.sample_count ? desc->color[i].surface.sample_count : eff_s;
            if (desc->color[i].load_action == NMV2_LOAD_CLEAR && smp_i > 1u) { any_msaa_clear = true; break; }
        }
        if (!any_msaa_clear && depth_has_backing && desc->depth_load_action == NMV2_LOAD_CLEAR) {
            uint32_t smp_d = desc->depth_surface.sample_count ? desc->depth_surface.sample_count : eff_s;
            if (smp_d > 1u) any_msaa_clear = true;
        }
        if (!any_msaa_clear && stencil_has_backing && desc->stencil_load_action == NMV2_LOAD_CLEAR) {
            uint32_t smp_s = desc->stencil_surface.sample_count ? desc->stencil_surface.sample_count : eff_s;
            if (smp_s > 1u) any_msaa_clear = true;
        }
        bool gmem_precleared = false;
        if (any_msaa_clear) {
            st = emit_sysmem_msaa_preclear_a830(stream, desc);
            if (st == NMV2_OK) {
                gmem_precleared = true;   /* every CLEAR attachment (1x and MSAA) is done */
            } else if (st != NMV2_ERR_UNSUPPORTED) {
                return st;
            }
        }
        /* Perform A2D sysmem clears prior to entering RM6_DIRECT_RENDER (skipped for the
         * attachments the GMEM pre-clear already covered). */
        for (uint32_t i = 0; i < desc->color_count; i++) {
            if (rp_color_slot_is_empty(desc, i)) continue;
            if (desc->color[i].load_action != NMV2_LOAD_CLEAR || gmem_precleared) continue;
            uint32_t smp = desc->color[i].surface.sample_count ? desc->color[i].surface.sample_count : eff_s;
            nmv2_rect_t area = { 0u, 0u, desc->render_width, desc->render_height };
            if (area.width > desc->color[i].surface.width) area.width = desc->color[i].surface.width;
            if (area.height > desc->color[i].surface.height) area.height = desc->color[i].surface.height;
            if (smp > 1u) {
                if (desc->color[i].surface.tiled) return NMV2_ERR_UNSUPPORTED;
                uint32_t cw = (desc->render_width < desc->color[i].surface.width)
                                  ? desc->render_width : desc->color[i].surface.width;
                if ((uint64_t)cw * smp > 16384u) return NMV2_ERR_UNSUPPORTED;
                /* MAPS-B3 fallback: clear through a width-scaled view of the same BO — the
                 * MSAA-linear row footprint is width*samples pixels at 1x cpp, and the raw
                 * clear bounds-checks against surface->width. */
                nmv2_surface_desc_t ms_view = desc->color[i].surface;
                ms_view.width = cw * smp;
                nmv2_rect_t wide = { 0u, 0u, cw * smp, area.height };
                st = nmv2_pm4_emit_clear_2d(stream, &ms_view, &wide, desc->color[i].clear_color);
            } else {
                st = nmv2_pm4_emit_clear_2d(stream, &desc->color[i].surface, &area,
                                            desc->color[i].clear_color);
            }
            if (st != NMV2_OK) return st;
        }
        if (depth_has_backing && desc->depth_load_action == NMV2_LOAD_CLEAR && !gmem_precleared) {
            uint32_t smp = desc->depth_surface.sample_count ? desc->depth_surface.sample_count : eff_s;
            if (smp > 1u) return NMV2_ERR_UNSUPPORTED;   /* TILE6_3 MSAA: no legal 1x A2D clear */
            nmv2_rect_t area = { 0u, 0u, desc->render_width, desc->render_height };
            if (area.width > desc->depth_surface.width) area.width = desc->depth_surface.width;
            if (area.height > desc->depth_surface.height) area.height = desc->depth_surface.height;
            uint32_t dclear[4] = { pack_depth_clear_for_fmt(desc->depth_surface.format, (float)desc->clear_depth), 0u, 0u, 0u };
            st = emit_clear_2d_raw(stream, &desc->depth_surface, &dinfo, &area, dclear);
            if (st != NMV2_OK) return st;
        }
        if (stencil_has_backing && desc->stencil_load_action == NMV2_LOAD_CLEAR && !gmem_precleared) {
            uint32_t smp = desc->stencil_surface.sample_count ? desc->stencil_surface.sample_count : eff_s;
            if (smp > 1u) return NMV2_ERR_UNSUPPORTED;
            nmv2_rect_t area = { 0u, 0u, desc->render_width, desc->render_height };
            if (area.width > desc->stencil_surface.width) area.width = desc->stencil_surface.width;
            if (area.height > desc->stencil_surface.height) area.height = desc->stencil_surface.height;
            uint32_t sclear[4] = { desc->clear_stencil & 0xFFu, 0u, 0u, 0u };
            st = emit_clear_2d_raw(stream, &desc->stencil_surface, &sinfo, &area, sclear);
            if (st != NMV2_OK) return st;
        }
    }

    uint32_t bin_w = use_gmem ? (plan->tile_w ? plan->tile_w : 96u) : 0u;
    uint32_t bin_h = use_gmem ? (plan->tile_h ? plan->tile_h : 32u) : 0u;

    uint32_t wx = 0u, wy = 0u;
    uint32_t sc_x1 = 0u, sc_y1 = 0u;
    uint32_t sc_x2 = desc->render_width - 1u;
    uint32_t sc_y2 = desc->render_height - 1u;
    bool has_tile_rect = true;

    if (use_gmem) {
        has_tile_rect = gmem_tile_clipped_rect(desc, plan, tile_x, tile_y,
                                               &wx, &wy, &sc_x1, &sc_y1, &sc_x2, &sc_y2);
        if (!has_tile_rect) {
            wx = 0u;
            wy = 0u;
            sc_x1 = 0u;
            sc_y1 = 0u;
            sc_x2 = 0u;
            sc_y2 = 0u;
        }
    }

    uint32_t zero = 0u, one = 1u;
    uint32_t eff_samples = desc->sample_count ? desc->sample_count : 1u;

    if (use_gmem && gphase == NMV2_GMEM_PHASE_TILE_FAST) {
        /* P2 Step 1 (4 Carbon): Per-Tile lightweight begin (Pass-level CCU/VPC/bin/MRT/DS
         * state already active from nmv2_pm4_emit_gmem_pass_begin). */
        st = emit_marker(stream, NMV2_RM6_BIN_RENDER_START, true);
        if (st != NMV2_OK) return st;
        st = emit_window_scissor(stream, sc_x1, sc_y1, sc_x2, sc_y2);
        if (st != NMV2_OK) return st;
        st = emit_window_offset(stream, wx, wy);
        if (st != NMV2_OK) return st;
        goto gmem_tile_clear_load;
    }

    /* Program CCU + VPC/PC carveout BEFORE RM6_BIN_RENDER_START so no
     * CP_THREAD_CONTROL(BOTH) switch occurs inside the GMEM marker window
     * (matches Turnip tu6_tile_render_begin -> tu6_emit_tile_select).
     * B6-3a: state-aware (mode>=7) — see emit_pass_begin_barrier. */
    st = emit_pass_begin_barrier(stream, use_gmem);
    if (st != NMV2_OK) return st;

    uint32_t rb_buf_cntl = use_gmem ? 0u : 0x3FFu; /* GMEM = 0, Sysmem = Z | S | RT0..RT7 */
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A7XX_RB_BUFFER_CNTL, rb_buf_cntl);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A7XX_RB_CLEAR_TARGET,
                           use_gmem ? (uint32_t)NMV2_CLEAR_MODE_GMEM : (uint32_t)NMV2_CLEAR_MODE_SYSMEM);
    if (st != NMV2_OK) return st;

    st = nmv2_pm4_emit_pkt7(stream, NMV2_CP_SKIP_IB2_ENABLE_GLOBAL, &zero, 1u);
    if (st != NMV2_OK) return st;

    if (!use_gmem || gphase != NMV2_GMEM_PHASE_PASS_ONLY) {
        st = emit_marker(stream,
                         use_gmem ? NMV2_RM6_BIN_RENDER_START : NMV2_RM6_DIRECT_RENDER,
                         use_gmem);
        if (st != NMV2_OK) return st;
    }

    st = emit_bin_size_a830(stream, bin_w, bin_h, NMV2_RENDERING_PASS, true);
    if (st != NMV2_OK) return st;
    if (use_gmem) {
        st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_VSC_BIN_SIZE,
                               nmv2_a8xx_pack_bin_size(bin_w, bin_h));
        if (st != NMV2_OK) return st;
    }

    if (!use_gmem || gphase != NMV2_GMEM_PHASE_PASS_ONLY) {
        st = emit_window_scissor(stream, sc_x1, sc_y1, sc_x2, sc_y2);
        if (st != NMV2_OK) return st;
        st = emit_window_offset(stream, wx, wy);
        if (st != NMV2_OK) return st;
    }

    st = nmv2_pm4_emit_pkt7(stream, NMV2_CP_SET_VISIBILITY_OVERRIDE, &one, 1u);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_pkt7(stream, NMV2_CP_SET_MODE, &zero, 1u);
    if (st != NMV2_OK) return st;

    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_GRAS_BIN_FOVEAT, 0u);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_RB_BIN_FOVEAT, 0u);
    if (st != NMV2_OK) return st;

    enum nmv2_a3xx_msaa_samples msaa = map_msaa_samples_u32(eff_samples);
    uint32_t dest_msaa_val = ((uint32_t)msaa & 0x3u) | ((eff_samples <= 1u) ? (1u << 2) : 0u);
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_RB_RAS_MSAA_CNTL, (uint32_t)msaa);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_RB_DEST_MSAA_CNTL, dest_msaa_val);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_GRAS_SC_RAS_MSAA_CNTL, (uint32_t)msaa);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_GRAS_SC_DEST_MSAA_CNTL, dest_msaa_val);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_TPL1_RAS_MSAA_CNTL, (uint32_t)msaa);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_TPL1_DEST_MSAA_CNTL, dest_msaa_val);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_GRAS_SC_MSAA_SAMPLE_POS_CNTL, 0u);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_RB_MSAA_SAMPLE_POS_CNTL, 0u);
    if (st != NMV2_OK) return st;

    /* Program color MRTs 0..7.
     * B6-3a (mode>=8): MRT dirty-mask — slots [color_count, 8) that a previous
     * pass already zeroed (and nothing since touched) keep their zeroed
     * RB_MRT_BUF_INFO/SP_PS_MRT_REG values, saving 2 packets per dead slot
     * per pass (the upstream 16k-dead-PM4-words-per-frame MRT item). */
    uint32_t srgb_mask = 0u;
    uint32_t live_mrt_mask = 0u;
    uint32_t b6_mrt_mode = nmv2_pm4_ws_gmem_mode();
    uint32_t b6_old_zero_mask = stream->mrt_zero_mask;
    for (uint32_t i = 0; i < NMV2_MAX_COLOR_RTS; i++) {
        if (i < desc->color_count && !rp_color_slot_is_empty(desc, i)) {
            live_mrt_mask |= (1u << i);
            const nmv2_surface_desc_t *surf = &desc->color[i].surface;
            uint64_t va = rt_has_backing[i] ? surface_iova(surf) : 0ULL;
            enum nmv2_a6xx_tile_mode tile = (rt_has_backing[i] && surf->tiled) ? NMV2_TILE6_3 : NMV2_TILE6_LINEAR;
            enum nmv2_a3xx_color_swap mrt_swap = (tile == NMV2_TILE6_3) ? NMV2_SWAP_WZYX : rt_info[i].swap;
            uint32_t buf_info = nmv2_a8xx_rb_mrt_buf_info(rt_info[i].fmt, tile, mrt_swap);
            uint32_t pitch = rt_has_backing[i] ? ((surf->stride_bytes >> 6) & 0xFFFFu) : 0u;
            uint32_t rt_cpp = rt_info[i].bpp * (surf->sample_count ? surf->sample_count : eff_samples);
            uint32_t arr_pitch = rt_has_backing[i] ? nmv2_calc_arr_pitch_div64(surf, tile, rt_cpp) : 0u;
            uint32_t mrt_regs[6] = {
                buf_info,
                pitch,
                arr_pitch,
                (uint32_t)(va & 0xFFFFFFFFu),
                (uint32_t)(va >> 32),
                use_gmem ? plan->color_gmem_offset[i] : 0u
            };
            st = nmv2_pm4_emit_pkt4(stream, NMV2_REG_A6XX_RB_MRT_BUF_INFO(i), mrt_regs, 6u);
            if (st != NMV2_OK) return st;
            st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_SP_PS_MRT_REG(i),
                                   nmv2_a8xx_sp_ps_mrt_reg(rt_info[i].fmt, 0u, 0u));
            if (st != NMV2_OK) return st;
            if (rt_info[i].is_srgb) {
                srgb_mask |= (1u << i);
            }
        } else {
            if (b6_mrt_mode >= 8u && (b6_old_zero_mask & (1u << i)) != 0u) {
                /* B4: slot known-zero from a previous pass; registers still
                 * hold zero, nothing to re-program. */
                continue;
            }
            uint32_t zeros[6] = { 0u, 0u, 0u, 0u, 0u, 0u };
            st = nmv2_pm4_emit_pkt4(stream, NMV2_REG_A6XX_RB_MRT_BUF_INFO(i), zeros, 6u);
            if (st != NMV2_OK) return st;
            st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_SP_PS_MRT_REG(i), 0u);
            if (st != NMV2_OK) return st;
        }
    }
    if (b6_mrt_mode >= 8u) {
        /* After this pass every non-live slot (including pruned sparse slots) is zero. */
        stream->mrt_zero_mask = (~live_mrt_mask) & 0xFFu;
    } else {
        /* agy Non-Blocking (2026-12-16): mode<8 never consults the mask;
         * clear it so a later 8->0->8 hot-switch on the same stream cannot
         * reuse a stale mask. */
        stream->mrt_zero_mask = 0u;
    }

    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_GRAS_LRZ_MRT_BUFFER_INFO_0,
                           (desc->color_count > 0u) ? ((uint32_t)rt_info[0].fmt & 0xFFu) : 0u);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_RB_DITHER_CNTL, 0u);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A7XX_SP_DITHER_CNTL, 0u);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_RB_SRGB_CNTL, srgb_mask);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_SP_SRGB_CNTL, srgb_mask);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_GRAS_CL_ARRAY_SIZE, 0u);
    if (st != NMV2_OK) return st;

    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_RB_PS_MRT_CNTL, desc->color_count & 0xFu);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_SP_PS_MRT_CNTL, desc->color_count & 0xFu);
    if (st != NMV2_OK) return st;

    /* Depth/stencil binding (A830 requires TILE6_3 on depth/stencil surfaces) */
    if (depth_present) {
        enum nmv2_a6xx_tile_mode dtile = NMV2_TILE6_3;
        enum nmv2_a6xx_depth_format hw_dfmt =
            (desc->depth_surface.format == NMV2_FMT_DEPTH16_UNORM) ? NMV2_DEPTH6_16 : NMV2_DEPTH6_32;
        uint64_t zva = depth_has_backing ? surface_iova(&desc->depth_surface) : 0ULL;
        uint32_t z_pitch = depth_has_backing ? ((desc->depth_surface.stride_bytes >> 6) & 0x3FFFu) : 0u;
        uint32_t z_ah = (desc->depth_surface.height + 15u) & ~15u;
        uint32_t z_arr = depth_has_backing
                             ? (uint32_t)(((uint64_t)desc->depth_surface.stride_bytes * (uint64_t)z_ah) >> 6)
                             : 0u;
        uint32_t d_regs[6] = {
            (uint32_t)hw_dfmt | (((uint32_t)dtile & 0x3u) << 5),
            z_pitch,
            z_arr,
            (uint32_t)(zva & 0xFFFFFFFFu),
            (uint32_t)(zva >> 32),
            use_gmem ? plan->depth_gmem_offset : 0u
        };
        st = nmv2_pm4_emit_pkt4(stream, NMV2_REG_A6XX_RB_DEPTH_BUFFER_INFO, d_regs, 6u);
        if (st != NMV2_OK) return st;
        st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_GRAS_SU_DEPTH_BUFFER_INFO, (uint32_t)hw_dfmt);
        if (st != NMV2_OK) return st;
    } else if (stencil_present) {
        /* Adreno 830: DEPTH6_NONE disables the entire Z/S unit (including a separate
         * stencil), so a stencil-only pass keeps the unit alive with DEPTH6_32|TILE6_3
         * (Mesa Turnip tu_cmd_buffer.cc / pm4-a740 gmem_a740.cpp) or Liquid Glass
         * stencil icons never render. */
        uint32_t d_regs[6] = {
            (uint32_t)NMV2_DEPTH6_32 | (((uint32_t)NMV2_TILE6_3 & 0x3u) << 5),
            0u, 0u, 0u, 0u, 0u
        };
        st = nmv2_pm4_emit_pkt4(stream, NMV2_REG_A6XX_RB_DEPTH_BUFFER_INFO, d_regs, 6u);
        if (st != NMV2_OK) return st;
        st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_GRAS_SU_DEPTH_BUFFER_INFO, (uint32_t)NMV2_DEPTH6_32);
        if (st != NMV2_OK) return st;
    } else {
        uint32_t dz[6] = { 0u, 0u, 0u, 0u, 0u, 0u };
        st = nmv2_pm4_emit_pkt4(stream, NMV2_REG_A6XX_RB_DEPTH_BUFFER_INFO, dz, 6u);
        if (st != NMV2_OK) return st;
        st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_GRAS_SU_DEPTH_BUFFER_INFO, NMV2_DEPTH6_NONE);
        if (st != NMV2_OK) return st;
    }

    if (stencil_present) {
        enum nmv2_a6xx_tile_mode stile = NMV2_TILE6_3;
        uint64_t sva = stencil_has_backing ? surface_iova(&desc->stencil_surface) : 0ULL;
        uint32_t s_pitch = stencil_has_backing ? ((desc->stencil_surface.stride_bytes >> 6) & 0xFFFu) : 0u;
        uint32_t s_ah = (desc->stencil_surface.height + 31u) & ~31u;
        uint32_t s_arr = stencil_has_backing
                             ? (uint32_t)(((uint64_t)desc->stencil_surface.stride_bytes * (uint64_t)s_ah) >> 6)
                             : 0u;
        uint32_t s_regs[6] = {
            1u /* SEPARATE_STENCIL */ | (((uint32_t)stile & 0x3u) << 2),
            s_pitch,
            s_arr,
            (uint32_t)(sva & 0xFFFFFFFFu),
            (uint32_t)(sva >> 32),
            use_gmem ? plan->stencil_gmem_offset : 0u
        };
        st = nmv2_pm4_emit_pkt4(stream, NMV2_REG_A6XX_RB_STENCIL_BUFFER_INFO, s_regs, 6u);
        if (st != NMV2_OK) return st;
    } else {
        st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_RB_STENCIL_BUFFER_INFO, 0u);
        if (st != NMV2_OK) return st;
    }

    /* Zero UBWC flag buffer base/pitch registers so stale addresses from other contexts never fault */
    uint32_t depth_flag_zeros[3] = { 0u, 0u, 0u };
    st = nmv2_pm4_emit_pkt4(stream, NMV2_REG_A6XX_RB_DEPTH_FLAG_BUFFER_BASE, depth_flag_zeros, 3u);
    if (st != NMV2_OK) return st;

    uint32_t color_flag_zeros[24];
    memset(color_flag_zeros, 0, sizeof(color_flag_zeros));
    st = nmv2_pm4_emit_pkt4(stream, NMV2_REG_A6XX_RB_COLOR_FLAG_BUFFER(0), color_flag_zeros, 24u);
    if (st != NMV2_OK) return st;

    /* Stage C-C3 2b (AGX-RULING-StageC-C3-2b Q4): fb-fetch bindless set-4 base +
     * descriptor-cache invalidate at GMEM render-pass begin (Pass-invariant). */
    if (use_gmem && gphase == NMV2_GMEM_PHASE_PASS_ONLY) {
        if ((desc->rp_flags & NMV2_RP_FLAG_USES_FB_FETCH) != 0u &&
            desc->fbfetch_desc_bo_iova != 0ULL) {
            st = nmv2_pm4_emit_fbfetch_bindless(stream, desc->fbfetch_desc_bo_iova);
            if (st != NMV2_OK) return st;
        }
        return NMV2_OK;
    }

gmem_tile_clear_load:
    /* GMEM Clear / Load RB_RESOLVE passes when active tile rect is non-empty */
    if (use_gmem && allow_resolve && has_tile_rect) {
        bool emitted_resolve = false;
        uint32_t bin_max_x = wx + (plan->tile_w ? plan->tile_w : 96u) - 1u;
        uint32_t bin_max_y = wy + (plan->tile_h ? plan->tile_h : 32u) - 1u;
        uint32_t cl_x1 = sc_x1 & ~15u;
        uint32_t cl_y1 = sc_y1 & ~3u;
        uint32_t cl_x2 = ((sc_x2 + 16u) & ~15u) - 1u;
        uint32_t cl_y2 = ((sc_y2 + 4u) & ~3u) - 1u;
        if (cl_x1 < wx) cl_x1 = wx;
        if (cl_y1 < wy) cl_y1 = wy;
        if (cl_x2 > bin_max_x) cl_x2 = bin_max_x;
        if (cl_y2 > bin_max_y) cl_y2 = bin_max_y;
        for (uint32_t i = 0; i < desc->color_count; i++) {
            if (rp_color_slot_is_empty(desc, i)) continue;
            const nmv2_surface_desc_t *csurf = &desc->color[i].surface;
            enum nmv2_a3xx_msaa_samples gmsaa = map_msaa_samples_u32(
                csurf->sample_count ? csurf->sample_count : eff_samples);
            if (desc->color[i].load_action == NMV2_LOAD_CLEAR) {
                uint32_t cdw[4] = { 0u, 0u, 0u, 0u };
                pack_gmem_clear_color(&rt_info[i], desc->color[i].clear_color, cdw);
                st = emit_rb_resolve_attachment(stream, NMV2_BLIT_EVENT_CLEAR,
                                                rt_has_backing[i] ? csurf : NULL, &rt_info[i],
                                                plan->color_gmem_offset[i], gmsaa,
                                                cl_x1, cl_y1, cl_x2, cl_y2,
                                                false, 0xFu, i, cdw);
                if (st != NMV2_OK) return st;
                emitted_resolve = true;
            } else if (desc->color[i].load_action == NMV2_LOAD_LOAD && rt_has_backing[i]) {
                uint32_t csamp = csurf->sample_count ? csurf->sample_count : eff_samples;
                if (eff_samples > csamp) csamp = eff_samples;
                const bool load_cl = nmv2_surf_can_align_16x4(csurf, rt_info[i].bpp * csamp, cl_x2, cl_y2);
                st = emit_rb_resolve_attachment(stream, NMV2_BLIT_EVENT_LOAD,
                                                csurf, &rt_info[i],
                                                plan->color_gmem_offset[i], gmsaa,
                                                load_cl ? cl_x1 : sc_x1, load_cl ? cl_y1 : sc_y1,
                                                load_cl ? cl_x2 : sc_x2, load_cl ? cl_y2 : sc_y2,
                                                false, 0xFu, i, NULL);
                if (st != NMV2_OK) return st;
                emitted_resolve = true;
            }
        }
        if (depth_present) {
            enum nmv2_a3xx_msaa_samples dmsaa = map_msaa_samples_u32(
                desc->depth_surface.sample_count ? desc->depth_surface.sample_count : eff_samples);
            if (desc->depth_load_action == NMV2_LOAD_CLEAR) {
                uint32_t ddw[4] = { pack_depth_clear_for_fmt(desc->depth_surface.format, (float)desc->clear_depth), 0u, 0u, 0u };
                st = emit_rb_resolve_attachment(stream, NMV2_BLIT_EVENT_CLEAR,
                                                depth_has_backing ? &desc->depth_surface : NULL, &dinfo,
                                                plan->depth_gmem_offset, dmsaa,
                                                cl_x1, cl_y1, cl_x2, cl_y2,
                                                true, 0xFu, NMV2_A8XX_RB_RESOLVE_BUFFER_ID_DEPTH, ddw);
                if (st != NMV2_OK) return st;
                emitted_resolve = true;
            } else if (desc->depth_load_action == NMV2_LOAD_LOAD && depth_has_backing) {
                uint32_t dsamp = desc->depth_surface.sample_count ? desc->depth_surface.sample_count : eff_samples;
                if (eff_samples > dsamp) dsamp = eff_samples;
                const bool load_cl = nmv2_surf_can_align_16x4(&desc->depth_surface, dinfo.bpp * dsamp, cl_x2, cl_y2);
                st = emit_rb_resolve_attachment(stream, NMV2_BLIT_EVENT_LOAD,
                                                &desc->depth_surface, &dinfo,
                                                plan->depth_gmem_offset, dmsaa,
                                                load_cl ? cl_x1 : sc_x1, load_cl ? cl_y1 : sc_y1,
                                                load_cl ? cl_x2 : sc_x2, load_cl ? cl_y2 : sc_y2,
                                                true, 0xFu, NMV2_A8XX_RB_RESOLVE_BUFFER_ID_DEPTH, NULL);
                if (st != NMV2_OK) return st;
                emitted_resolve = true;
            }
        }
        if (stencil_present) {
            enum nmv2_a3xx_msaa_samples smsaa = map_msaa_samples_u32(
                desc->stencil_surface.sample_count ? desc->stencil_surface.sample_count : eff_samples);
            if (desc->stencil_load_action == NMV2_LOAD_CLEAR) {
                uint32_t sdw[4] = { desc->clear_stencil & 0xFFu, 0u, 0u, 0u };
                st = emit_rb_resolve_attachment(stream, NMV2_BLIT_EVENT_CLEAR,
                                                stencil_has_backing ? &desc->stencil_surface : NULL, &sinfo,
                                                plan->stencil_gmem_offset, smsaa,
                                                cl_x1, cl_y1, cl_x2, cl_y2,
                                                true, 0xFu, NMV2_A8XX_RB_RESOLVE_BUFFER_ID_STENCIL, sdw);
                if (st != NMV2_OK) return st;
                emitted_resolve = true;
            } else if (desc->stencil_load_action == NMV2_LOAD_LOAD && stencil_has_backing) {
                uint32_t ssamp = desc->stencil_surface.sample_count ? desc->stencil_surface.sample_count : eff_samples;
                if (eff_samples > ssamp) ssamp = eff_samples;
                const bool load_cl = nmv2_surf_can_align_16x4(&desc->stencil_surface, sinfo.bpp * ssamp, cl_x2, cl_y2);
                st = emit_rb_resolve_attachment(stream, NMV2_BLIT_EVENT_LOAD,
                                                &desc->stencil_surface, &sinfo,
                                                plan->stencil_gmem_offset, smsaa,
                                                load_cl ? cl_x1 : sc_x1, load_cl ? cl_y1 : sc_y1,
                                                load_cl ? cl_x2 : sc_x2, load_cl ? cl_y2 : sc_y2,
                                                true, 0xFu, NMV2_A8XX_RB_RESOLVE_BUFFER_ID_STENCIL, NULL);
                if (st != NMV2_OK) return st;
                emitted_resolve = true;
            }
        }
        if (emitted_resolve) {
            st = emit_event7(stream, NMV2_EV_CCU_END_RESOLVE_GROUP);
            if (st != NMV2_OK) return st;
            if (gphase == NMV2_GMEM_PHASE_TILE_FAST) {
                /* P2 Step 1 Q1 (4 Carbon): KMD RB_CCU_CNTL=0x68 handles RB/CCU unresolve
                 * interlock via 0x1f; only fb_fetch (TPL1 direct GMEM txf) needs 0x1a+WFI. */
                if ((desc->rp_flags & NMV2_RP_FLAG_USES_FB_FETCH) != 0u) {
                    st = emit_event7(stream, NMV2_EV_CCU_RESOLVE_CLEAN);
                    if (st != NMV2_OK) return st;
                    st = nmv2_pm4_emit_pkt7(stream, NMV2_CP_WAIT_FOR_IDLE, NULL, 0u);
                    if (st != NMV2_OK) return st;
                    b6_on_wfi(stream);
                }
            } else {
                st = emit_event7(stream, NMV2_EV_CCU_RESOLVE_CLEAN);
                if (st != NMV2_OK) return st;
            }
        }
    }

    if (gphase == NMV2_GMEM_PHASE_TILE_FAST) {
        return NMV2_OK;
    }

    /* Stage C-C3 2b (AGX-RULING-StageC-C3-2b Q4): fb-fetch bindless set-4 base +
     * descriptor-cache invalidate at GMEM render-pass/tile begin (legacy path). */
    if (use_gmem && (desc->rp_flags & NMV2_RP_FLAG_USES_FB_FETCH) != 0u &&
        desc->fbfetch_desc_bo_iova != 0ULL) {
        st = nmv2_pm4_emit_fbfetch_bindless(stream, desc->fbfetch_desc_bo_iova);
        if (st != NMV2_OK) return st;
    }

    return NMV2_OK;
}

static nmv2_status_t emit_rp_end_internal(nmv2_pm4_stream_t *stream,
                                          const nmv2_render_pass_desc_t *desc,
                                          const nmv2_gmem_plan_t *plan,
                                          uint32_t tile_x,
                                          uint32_t tile_y,
                                          bool allow_resolve,
                                          nmv2_gmem_phase_t gphase) {
    if (!stream || !desc || !plan || !plan->valid ||
        desc->color_count > NMV2_MAX_COLOR_RTS) {
        return NMV2_ERR_INVALID_ARG;
    }
    nmv2_status_t st;
    uint32_t zero = 0u, one = 1u;
    uint32_t b6_mode = nmv2_pm4_ws_gmem_mode(); /* B6-3a live mode */
    bool depth_present = (desc->depth_surface.bo != NULL) ||
                         ((desc->depth_surface_flags & NMV2_SURFACE_FLAG_MEMORYLESS) != 0u &&
                          desc->depth_surface.format != NMV2_FMT_INVALID);
    bool stencil_present = (desc->stencil_surface.bo != NULL) ||
                           ((desc->stencil_surface_flags & NMV2_SURFACE_FLAG_MEMORYLESS) != 0u &&
                            desc->stencil_surface.format != NMV2_FMT_INVALID);

    if (plan->use_gmem) {
        if (gphase == NMV2_GMEM_PHASE_PASS_ONLY) {
            /* P2 Step 1 (4 Carbon): Pass/segment-level GMEM teardown — single 0x1a
             * resolve clean across all tiles, then restore SYSMEM CCU/VPC and clean/inv UCHE. */
            st = emit_event7(stream, NMV2_EV_CCU_RESOLVE_CLEAN);
            if (st != NMV2_OK) return st;
            b6_on_ccu_clean(stream);
            goto gmem_pass_sysmem_teardown;
        }

        uint32_t eff_samples = desc->sample_count ? desc->sample_count : 1u;
        uint32_t wx = 0u, wy = 0u, rx0 = 0u, ry0 = 0u, rx1 = 0u, ry1 = 0u;
        bool has_tile_rect = allow_resolve &&
                             gmem_tile_clipped_rect(desc, plan, tile_x, tile_y,
                                                    &wx, &wy, &rx0, &ry0, &rx1, &ry1);
        /* B6-3a: hoisted so the trailing CCU_RESOLVE_CLEAN can be skipped
         * (mode>=8) when this pass-end emitted no resolve work at all. */
        bool resolved_any = false;
        bool emitted_ccu_resolve = false;

        st = emit_event7(stream, NMV2_EV_CCU_CLEAN_COLOR);
        if (st != NMV2_OK) return st;
        b6_on_ccu_clean(stream);
        if (depth_present || stencil_present) {
            st = emit_event7(stream, NMV2_EV_CCU_CLEAN_DEPTH);
            if (st != NMV2_OK) return st;
            b6_on_ccu_clean(stream);
        }
        st = emit_marker(stream, NMV2_RM6_BIN_RESOLVE, true);
        if (st != NMV2_OK) return st;

        if (has_tile_rect) {
            bool is_unaligned_16x4 = (((rx0 & 15u) | (ry0 & 3u) |
                                       ((rx1 + 1u) & 15u) | ((ry1 + 1u) & 3u)) != 0u);
            uint32_t bin_max_x = wx + (plan->tile_w ? plan->tile_w : 96u) - 1u;
            uint32_t bin_max_y = wy + (plan->tile_h ? plan->tile_h : 32u) - 1u;
            uint32_t al_x1 = rx0 & ~15u;
            uint32_t al_y1 = ry0 & ~3u;
            uint32_t al_x2 = ((rx1 + 16u) & ~15u) - 1u;
            uint32_t al_y2 = ((ry1 + 4u) & ~3u) - 1u;
            if (al_x1 < wx) al_x1 = wx;
            if (al_y1 < wy) al_y1 = wy;
            if (al_x2 > bin_max_x) al_x2 = bin_max_x;
            if (al_y2 > bin_max_y) al_y2 = bin_max_y;
            for (uint32_t i = 0; i < desc->color_count; i++) {
                if (rp_color_slot_is_empty(desc, i)) continue;
                const nmv2_surface_desc_t *csurf = &desc->color[i].surface;
                nmv2_store_action_t sa = desc->color[i].store_action;
                enum nmv2_a3xx_msaa_samples gmsaa = map_msaa_samples_u32(
                    csurf->sample_count ? csurf->sample_count : eff_samples);

                if ((sa == NMV2_STORE_STORE || sa == NMV2_STORE_STORE_AND_RESOLVE) &&
                    csurf->bo != NULL && csurf->bo->iova != 0u) {
                    nmv2_a830_format_info_t finfo;
                    st = validate_surface(csurf, &finfo);
                    if (st != NMV2_OK) return st;
                    const bool surf_padded_16x4 = nmv2_surf_can_align_16x4(csurf, finfo.bpp, al_x2, al_y2);
                    if ((is_unaligned_16x4 || !surf_padded_16x4) && csurf->sample_count <= 1u && eff_samples <= 1u) {
                        st = emit_gmem_store_cp_blit_a830(stream, csurf, &finfo,
                                                          plan->color_gmem_offset[i], plan->tile_w,
                                                          plan->color_gmem_cpp[i], gmsaa, wx, wy,
                                                          rx0, ry0, rx1, ry1);
                        if (st != NMV2_OK) return st;
                        resolved_any = true;
                    } else {
                        uint32_t csamp = csurf->sample_count ? csurf->sample_count : eff_samples;
                        if (eff_samples > csamp) csamp = eff_samples;
                        const bool use_al = is_unaligned_16x4 &&
                            nmv2_surf_can_align_16x4(csurf, finfo.bpp * csamp, al_x2, al_y2);
                        st = emit_rb_resolve_attachment(stream, NMV2_BLIT_EVENT_STORE,
                                                        csurf, &finfo,
                                                        plan->color_gmem_offset[i], gmsaa,
                                                        use_al ? al_x1 : rx0, use_al ? al_y1 : ry0,
                                                        use_al ? al_x2 : rx1, use_al ? al_y2 : ry1,
                                                        false, 0xFu, i, NULL);
                        if (st != NMV2_OK) return st;
                        resolved_any = true;
                        emitted_ccu_resolve = true;
                    }
                }
                if ((sa == NMV2_STORE_MULTISAMPLE_RESOLVE || sa == NMV2_STORE_STORE_AND_RESOLVE) &&
                    desc->color_resolve[i].bo != NULL && desc->color_resolve[i].bo->iova != 0u) {
                    nmv2_a830_format_info_t rinfo;
                    st = validate_surface(&desc->color_resolve[i], &rinfo);
                    if (st != NMV2_OK) return st;
                    const bool use_cp_blit = is_unaligned_16x4 ||
                                             !nmv2_a830_blit_can_resolve(desc->color_resolve[i].format);
                    if (use_cp_blit) {
                        st = emit_gmem_store_cp_blit_a830(stream, &desc->color_resolve[i], &rinfo,
                                                          plan->color_gmem_offset[i], plan->tile_w,
                                                          plan->color_gmem_cpp[i], gmsaa, wx, wy,
                                                          rx0, ry0, rx1, ry1);
                        if (st != NMV2_OK) return st;
                        resolved_any = true;
                    } else {
                        st = emit_rb_resolve_attachment(stream, NMV2_BLIT_EVENT_STORE,
                                                        &desc->color_resolve[i], &rinfo,
                                                        plan->color_gmem_offset[i], gmsaa,
                                                        rx0, ry0, rx1, ry1,
                                                        false, 0xFu, i, NULL);
                        if (st != NMV2_OK) return st;
                        resolved_any = true;
                        emitted_ccu_resolve = true;
                    }
                }
            }

            if (desc->depth_surface.bo != NULL && desc->depth_surface.bo->iova != 0u &&
                desc->depth_store_action != NMV2_STORE_DONT_CARE) {
                nmv2_a830_format_info_t dinfo;
                st = validate_surface(&desc->depth_surface, &dinfo);
                if (st != NMV2_OK) return st;
                enum nmv2_a3xx_msaa_samples dmsaa = map_msaa_samples_u32(
                    desc->depth_surface.sample_count ? desc->depth_surface.sample_count : eff_samples);
                uint32_t dsamp = desc->depth_surface.sample_count ? desc->depth_surface.sample_count : eff_samples;
                if (eff_samples > dsamp) dsamp = eff_samples;
                const bool use_al_d = is_unaligned_16x4 &&
                    nmv2_surf_can_align_16x4(&desc->depth_surface, dinfo.bpp * dsamp, al_x2, al_y2);
                st = emit_rb_resolve_attachment(stream, NMV2_BLIT_EVENT_STORE,
                                                &desc->depth_surface, &dinfo,
                                                plan->depth_gmem_offset, dmsaa,
                                                use_al_d ? al_x1 : rx0,
                                                use_al_d ? al_y1 : ry0,
                                                use_al_d ? al_x2 : rx1,
                                                use_al_d ? al_y2 : ry1,
                                                true, 0xFu, NMV2_A8XX_RB_RESOLVE_BUFFER_ID_DEPTH, NULL);
                if (st != NMV2_OK) return st;
                resolved_any = true;
                emitted_ccu_resolve = true;
            }

            if (desc->stencil_surface.bo != NULL && desc->stencil_surface.bo->iova != 0u &&
                desc->stencil_store_action != NMV2_STORE_DONT_CARE) {
                nmv2_a830_format_info_t sinfo;
                st = validate_surface(&desc->stencil_surface, &sinfo);
                if (st != NMV2_OK) return st;
                enum nmv2_a3xx_msaa_samples smsaa = map_msaa_samples_u32(
                    desc->stencil_surface.sample_count ? desc->stencil_surface.sample_count : eff_samples);
                uint32_t ssamp = desc->stencil_surface.sample_count ? desc->stencil_surface.sample_count : eff_samples;
                if (eff_samples > ssamp) ssamp = eff_samples;
                const bool use_al_s = is_unaligned_16x4 &&
                    nmv2_surf_can_align_16x4(&desc->stencil_surface, sinfo.bpp * ssamp, al_x2, al_y2);
                st = emit_rb_resolve_attachment(stream, NMV2_BLIT_EVENT_STORE,
                                                &desc->stencil_surface, &sinfo,
                                                plan->stencil_gmem_offset, smsaa,
                                                use_al_s ? al_x1 : rx0,
                                                use_al_s ? al_y1 : ry0,
                                                use_al_s ? al_x2 : rx1,
                                                use_al_s ? al_y2 : ry1,
                                                true, 0xFu, NMV2_A8XX_RB_RESOLVE_BUFFER_ID_STENCIL, NULL);
                if (st != NMV2_OK) return st;
                resolved_any = true;
                emitted_ccu_resolve = true;
            }

            if (emitted_ccu_resolve) {
                st = emit_event7(stream, NMV2_EV_CCU_END_RESOLVE_GROUP);
                if (st != NMV2_OK) return st;
            }
        }

        if (gphase == NMV2_GMEM_PHASE_TILE_FAST) {
            /* G-P1-1: KMD RB_CCU_CNTL=0x68 + EV_CCU_END_RESOLVE_GROUP (0x1f) hardware-interlocks
             * GMEM resolve groups across tiles (Turnip Concurrent Resolve). Only fb_fetch passes
             * (where TPL1 samples GMEM directly) or NM_A830_GMEM_CONCURRENT_RESOLVE=0 need WFI. */
            if (((desc->rp_flags & NMV2_RP_FLAG_USES_FB_FETCH) != 0u) || !concurrent_resolve_enabled()) {
                st = nmv2_pm4_emit_pkt7(stream, NMV2_CP_WAIT_FOR_IDLE, NULL, 0u);
                if (st != NMV2_OK) return st;
                b6_on_wfi(stream);
            }
            return emit_marker(stream, NMV2_RM6_BIN_RENDER_END, false);
        }

        /* B6-3a (mode>=8): skip the trailing CCU_RESOLVE_CLEAN when this
         * pass-end emitted no resolve work (nothing entered the resolve
         * path; the following WFI still orders the pre-resolve CCU clean).
         * mode<8: baseline bytes. */
        if (!(b6_mode >= 8u && !resolved_any)) {
            st = emit_event7(stream, NMV2_EV_CCU_RESOLVE_CLEAN);
            if (st != NMV2_OK) return st;
            b6_on_ccu_clean(stream);
        }
        st = nmv2_pm4_emit_pkt7(stream, NMV2_CP_WAIT_FOR_IDLE, NULL, 0u);
        if (st != NMV2_OK) return st;
        b6_on_wfi(stream);
        st = emit_marker(stream, NMV2_RM6_BIN_RENDER_END, false);
        if (st != NMV2_OK) return st;

gmem_pass_sysmem_teardown:

        /* Restore clean sysmem defaults strictly on BR | CONCURRENT_BIN_DISABLE
         * after GMEM render pass (matches Turnip tu_emit_cache_flush_ccu + sysmem
         * defaults; never set VISIBILITY_OVERRIDE=0 without a VSC stream and never
         * switch to CP_SET_THREAD_BOTH before trailing EV_CACHE_CLEAN / WFI).
         */
        st = nmv2_pm4_emit_pkt7(stream, NMV2_CP_SET_VISIBILITY_OVERRIDE, &one, 1u);
        if (st != NMV2_OK) return st;
        st = nmv2_pm4_emit_pkt7(stream, NMV2_CP_SET_MODE, &zero, 1u);
        if (st != NMV2_OK) return st;
        st = emit_bin_size_a830(stream, 0u, 0u, NMV2_RENDERING_PASS, true);
        if (st != NMV2_OK) return st;
        st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_VSC_BIN_SIZE, 0u);
        if (st != NMV2_OK) return st;
        st = nmv2_pm4_emit_reg(stream, NMV2_REG_A7XX_RB_BUFFER_CNTL, 0x3FFu);
        if (st != NMV2_OK) return st;
        st = nmv2_pm4_emit_reg(stream, NMV2_REG_A7XX_RB_CLEAR_TARGET, 0u);
        if (st != NMV2_OK) return st;

        /* Switching RB_CCU_CACHE_CNTL GMEM -> SYSMEM requires CCU invalidates
         * before reprogramming CCU/VPC/PC carveouts (tu_cmd_buffer.cc:819-860).
         * emit_vpc_gmem_carveout returns in BR | CONCURRENT_BIN_DISABLE.
         */
        st = emit_event7(stream, NMV2_EV_CCU_INVALIDATE_COLOR);
        if (st != NMV2_OK) return st;
        b6_on_ccu_inv(stream);
        st = emit_event7(stream, NMV2_EV_CCU_INVALIDATE_DEPTH);
        if (st != NMV2_OK) return st;
        b6_on_ccu_inv(stream);
        if (b6_mode >= 8u) {
            /* B4: single trailing WFI (Mesa tu6_emit_flushes consolidation).
             * WFI subsumes WMW for the invalidate writeback ordering. */
            st = nmv2_pm4_emit_pkt7(stream, NMV2_CP_WAIT_FOR_IDLE, NULL, 0u);
            if (st != NMV2_OK) return st;
            b6_on_wfi(stream);
        } else {
            st = nmv2_pm4_emit_pkt7(stream, NMV2_CP_WAIT_MEM_WRITES, NULL, 0u);
            if (st != NMV2_OK) return st;
            st = nmv2_pm4_emit_pkt7(stream, NMV2_CP_WAIT_FOR_IDLE, NULL, 0u);
            if (st != NMV2_OK) return st;
            st = nmv2_pm4_emit_pkt7(stream, NMV2_CP_WAIT_FOR_ME, NULL, 0u);
            if (st != NMV2_OK) return st;
            b6_on_wfi(stream);
        }
        st = emit_ccu_cntl(stream, false);
        if (st != NMV2_OK) return st;
        st = emit_vpc_gmem_carveout(stream, false);
        if (st != NMV2_OK) return st;
    } else {
        const bool defer_end = ((desc->rp_flags & NMV2_RP_FLAG_DEFER_SYSMEM_END_FLUSH) != 0u);
        st = nmv2_pm4_emit_pkt7(stream, NMV2_CP_SKIP_IB2_ENABLE_GLOBAL, &zero, 1u);
        if (st != NMV2_OK) return st;
        st = emit_event7(stream, NMV2_EV_CCU_CLEAN_COLOR);
        if (st != NMV2_OK) return st;
        if (!defer_end) b6_on_ccu_clean(stream);
        if (depth_present || stencil_present) {
            st = emit_event7(stream, NMV2_EV_CCU_CLEAN_DEPTH);
            if (st != NMV2_OK) return st;
            if (!defer_end) b6_on_ccu_clean(stream);
        }
        /* MAPS-B2: write the MSAA sources into their 1x color_resolve[i] targets (the
         * CAMetalLayer IOSurfaces) before the SYSMEM pass ends. */
        st = emit_sysmem_msaa_resolves_a830(stream, desc);
        if (st != NMV2_OK) return st;
        if (defer_end) {
            return NMV2_OK;
        }
    }

    st = emit_event7(stream, NMV2_EV_CACHE_CLEAN);
    if (st != NMV2_OK) return st;
    b6_on_uche_clean(stream);
    st = emit_event7(stream, NMV2_EV_CACHE_INVALIDATE7);
    if (st != NMV2_OK) return st;
    b6_on_uche_inv(stream);
    st = nmv2_pm4_emit_pkt7(stream, NMV2_CP_WAIT_MEM_WRITES, NULL, 0u);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_pkt7(stream, NMV2_CP_WAIT_FOR_IDLE, NULL, 0u);
    if (st != NMV2_OK) return st;
    b6_on_wfi(stream);
    return NMV2_OK;
}

nmv2_status_t nmv2_pm4_emit_gmem_tile_begin(nmv2_pm4_stream_t *stream,
                                            const nmv2_render_pass_desc_t *desc,
                                            const nmv2_gmem_plan_t *plan,
                                            uint32_t tile_x,
                                            uint32_t tile_y) {
    if (!stream || !desc || !plan || !plan->valid) {
        return NMV2_ERR_INVALID_ARG;
    }
    if (plan->use_gmem) {
        if (tile_x >= plan->nbins_x || tile_y >= plan->nbins_y) {
            return NMV2_ERR_INVALID_ARG;
        }
        return emit_rp_begin_internal(stream, desc, plan, tile_x, tile_y, true,
                                      NMV2_GMEM_PHASE_LEGACY_FULL);
    }
    if (tile_x != 0u || tile_y != 0u) {
        return NMV2_ERR_INVALID_ARG;
    }
    return emit_rp_begin_internal(stream, desc, plan, 0u, 0u, false,
                                  NMV2_GMEM_PHASE_LEGACY_FULL);
}

nmv2_status_t nmv2_pm4_emit_gmem_tile_end(nmv2_pm4_stream_t *stream,
                                          const nmv2_render_pass_desc_t *desc,
                                          const nmv2_gmem_plan_t *plan,
                                          uint32_t tile_x,
                                          uint32_t tile_y) {
    if (!stream || !desc || !plan || !plan->valid) {
        return NMV2_ERR_INVALID_ARG;
    }
    if (plan->use_gmem) {
        if (tile_x >= plan->nbins_x || tile_y >= plan->nbins_y) {
            return NMV2_ERR_INVALID_ARG;
        }
        return emit_rp_end_internal(stream, desc, plan, tile_x, tile_y, true,
                                    NMV2_GMEM_PHASE_LEGACY_FULL);
    }
    if (tile_x != 0u || tile_y != 0u) {
        return NMV2_ERR_INVALID_ARG;
    }
    return emit_rp_end_internal(stream, desc, plan, 0u, 0u, false,
                                NMV2_GMEM_PHASE_LEGACY_FULL);
}

nmv2_status_t nmv2_pm4_emit_gmem_pass_begin(nmv2_pm4_stream_t *stream,
                                            const nmv2_render_pass_desc_t *desc,
                                            const nmv2_gmem_plan_t *plan) {
    if (!stream || !desc || !plan || !plan->valid || !plan->use_gmem) {
        return NMV2_ERR_INVALID_ARG;
    }
    return emit_rp_begin_internal(stream, desc, plan, 0u, 0u, false,
                                  NMV2_GMEM_PHASE_PASS_ONLY);
}

nmv2_status_t nmv2_pm4_emit_gmem_tile_begin_fast(nmv2_pm4_stream_t *stream,
                                                 const nmv2_render_pass_desc_t *desc,
                                                 const nmv2_gmem_plan_t *plan,
                                                 uint32_t tile_x,
                                                 uint32_t tile_y) {
    if (!stream || !desc || !plan || !plan->valid || !plan->use_gmem) {
        return NMV2_ERR_INVALID_ARG;
    }
    if (tile_x >= plan->nbins_x || tile_y >= plan->nbins_y) {
        return NMV2_ERR_INVALID_ARG;
    }
    return emit_rp_begin_internal(stream, desc, plan, tile_x, tile_y, true,
                                  NMV2_GMEM_PHASE_TILE_FAST);
}

nmv2_status_t nmv2_pm4_emit_gmem_tile_end_fast(nmv2_pm4_stream_t *stream,
                                               const nmv2_render_pass_desc_t *desc,
                                               const nmv2_gmem_plan_t *plan,
                                               uint32_t tile_x,
                                               uint32_t tile_y) {
    if (!stream || !desc || !plan || !plan->valid || !plan->use_gmem) {
        return NMV2_ERR_INVALID_ARG;
    }
    if (tile_x >= plan->nbins_x || tile_y >= plan->nbins_y) {
        return NMV2_ERR_INVALID_ARG;
    }
    return emit_rp_end_internal(stream, desc, plan, tile_x, tile_y, true,
                                NMV2_GMEM_PHASE_TILE_FAST);
}

nmv2_status_t nmv2_pm4_emit_gmem_pass_end(nmv2_pm4_stream_t *stream,
                                          const nmv2_render_pass_desc_t *desc,
                                          const nmv2_gmem_plan_t *plan) {
    if (!stream || !desc || !plan || !plan->valid || !plan->use_gmem) {
        return NMV2_ERR_INVALID_ARG;
    }
    return emit_rp_end_internal(stream, desc, plan, 0u, 0u, false,
                                NMV2_GMEM_PHASE_PASS_ONLY);
}

nmv2_status_t nmv2_pm4_emit_render_pass_begin_planned(nmv2_pm4_stream_t *stream,
                                                      const nmv2_render_pass_desc_t *desc,
                                                      const nmv2_gmem_plan_t *plan) {
    if (!stream || !desc || !plan || !plan->valid) {
        return NMV2_ERR_INVALID_ARG;
    }
    bool has_active_bins = (plan->active_bin_x1 > plan->active_bin_x0 &&
                            plan->active_bin_y1 > plan->active_bin_y0);
    if (plan->use_gmem && has_active_bins) {
        return emit_rp_begin_internal(stream, desc, plan,
                                      plan->active_bin_x0, plan->active_bin_y0, true,
                                      NMV2_GMEM_PHASE_LEGACY_FULL);
    }
    return emit_rp_begin_internal(stream, desc, plan, 0u, 0u, false,
                                  NMV2_GMEM_PHASE_LEGACY_FULL);
}

nmv2_status_t nmv2_pm4_emit_render_pass_end_planned(nmv2_pm4_stream_t *stream,
                                                    const nmv2_render_pass_desc_t *desc,
                                                    const nmv2_gmem_plan_t *plan) {
    if (!stream || !desc || !plan || !plan->valid) {
        return NMV2_ERR_INVALID_ARG;
    }
    bool has_active_bins = (plan->active_bin_x1 > plan->active_bin_x0 &&
                            plan->active_bin_y1 > plan->active_bin_y0);
    if (plan->use_gmem && has_active_bins) {
        return emit_rp_end_internal(stream, desc, plan,
                                    plan->active_bin_x0, plan->active_bin_y0, true,
                                    NMV2_GMEM_PHASE_LEGACY_FULL);
    }
    return emit_rp_end_internal(stream, desc, plan, 0u, 0u, false,
                                NMV2_GMEM_PHASE_LEGACY_FULL);
}

nmv2_status_t nmv2_pm4_emit_render_pass_begin(nmv2_pm4_stream_t *stream,
                                              const nmv2_render_pass_desc_t *desc) {
    nmv2_gmem_plan_t plan;
    nmv2_status_t st = nmv2_pm4_plan_gmem_pass(desc, &plan);
    if (st != NMV2_OK) {
        return st;
    }
    return nmv2_pm4_emit_render_pass_begin_planned(stream, desc, &plan);
}

nmv2_status_t nmv2_pm4_emit_render_pass_end(nmv2_pm4_stream_t *stream,
                                            const nmv2_render_pass_desc_t *desc) {
    nmv2_gmem_plan_t plan;
    nmv2_status_t st = nmv2_pm4_plan_gmem_pass(desc, &plan);
    if (st != NMV2_OK) {
        return st;
    }
    return nmv2_pm4_emit_render_pass_end_planned(stream, desc, &plan);
}

static nmv2_status_t emit_draw_blend_state(nmv2_pm4_stream_t *stream,
                                           const nmv2_draw_desc_t *draw,
                                           const nmv2_pm4_cabi_draw_state_t *cabi) {
    nmv2_status_t st;
    uint32_t dual_src = (cabi && cabi->has_cabi_linkage && cabi->blend_dual_src) ? 1u : 0u;
    uint32_t a2c      = (cabi && cabi->has_cabi_linkage && cabi->alpha_to_coverage) ? 1u : 0u;
    uint32_t a2o      = (cabi && cabi->has_cabi_linkage && cabi->alpha_to_one) ? 1u : 0u;
    const uint32_t eff_samples = (cabi && cabi->rp_sample_count > 1u) ? (uint32_t)cabi->rp_sample_count : 1u;
    const uint32_t eff_sample_mask = (eff_samples > 1u && eff_samples <= 8u) ? ((1u << eff_samples) - 1u) : 0xFFFFu;
    /* PR #92: Under CABI MRT tracking (has_cabi_mrt), any MRT index omitted from
     * color_blend_mask is unbound/nil in the active render pass and MUST disable
     * COMPONENT_ENABLE (0u) rather than enabling 4-channel writes to a null RT VA.
     * Legacy non-CABI direct encoder tests without cabi->has_cabi_mrt keep (0xFu << 7). */
    const uint32_t inactive_mrt_w0 = (cabi && cabi->has_cabi_mrt) ? 0u : (0xFu << 7);
    if (draw->color_blend_mask == 0u) {
        st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_RB_BLEND_CNTL,
                               nmv2_a8xx_rb_blend_cntl(0u, 0u, dual_src, a2c, a2o, eff_sample_mask));
        if (st != NMV2_OK) return st;
        st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_SP_BLEND_CNTL,
                               nmv2_a8xx_sp_blend_cntl(0u, 0u, dual_src, a2c, a2o));
        if (st != NMV2_OK) return st;

        uint32_t mrt_ctrl[2] = { inactive_mrt_w0, 0u };
        for (uint32_t i = 0; i < NMV2_MAX_COLOR_RTS; i++) {
            st = nmv2_pm4_emit_pkt4(stream, NMV2_REG_A6XX_RB_MRT_CONTROL(i), mrt_ctrl, 2u);
            if (st != NMV2_OK) return st;
            st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_SP_MRT_BLEND_CNTL(i), inactive_mrt_w0);
            if (st != NMV2_OK) return st;
        }
        return NMV2_OK;
    }

    uint32_t mrt_ctrls[NMV2_MAX_COLOR_RTS][2];
    uint32_t sp_mrts[NMV2_MAX_COLOR_RTS];
    uint32_t blend_enable_mask = 0u;

    for (uint32_t i = 0; i < NMV2_MAX_COLOR_RTS; i++) {
        if (draw->color_blend_mask & (1u << i)) {
            const nmv2_color_blend_desc_t *cb = &draw->color_blend[i];
            bool ok = false;
            enum nmv2_a3xx_rb_blend_opcode rgb_op = map_blend_op(cb->rgb_op, &ok);
            if (!ok) return NMV2_ERR_INVALID_ARG;
            enum nmv2_a3xx_rb_blend_opcode alpha_op = map_blend_op(cb->alpha_op, &ok);
            if (!ok) return NMV2_ERR_INVALID_ARG;
            enum nmv2_rb_factor src_rgb = map_blend_factor(cb->src_rgb, &ok);
            if (!ok) return NMV2_ERR_INVALID_ARG;
            enum nmv2_rb_factor dst_rgb = map_blend_factor(cb->dst_rgb, &ok);
            if (!ok) return NMV2_ERR_INVALID_ARG;
            enum nmv2_rb_factor src_a = map_blend_factor(cb->src_alpha, &ok);
            if (!ok) return NMV2_ERR_INVALID_ARG;
            enum nmv2_rb_factor dst_a = map_blend_factor(cb->dst_alpha, &ok);
            if (!ok) return NMV2_ERR_INVALID_ARG;

            uint32_t en = (cb->blend_enable != 0u) ? 1u : 0u;
            uint32_t wmask = cb->write_mask & 0xFu;
            if (en) blend_enable_mask |= (1u << i);

            mrt_ctrls[i][0] = nmv2_a8xx_rb_mrt_control(en, en, 0u, 0u, wmask);
            mrt_ctrls[i][1] = nmv2_a8xx_rb_mrt_blend_control(src_rgb, rgb_op, dst_rgb,
                                                             src_a, alpha_op, dst_a);
            sp_mrts[i] = nmv2_a8xx_sp_mrt_blend_cntl(en, en, wmask);
        } else {
            mrt_ctrls[i][0] = inactive_mrt_w0;
            mrt_ctrls[i][1] = 0u;
            sp_mrts[i] = inactive_mrt_w0;
        }
    }

    uint32_t bconst[4] = {
        f32_bits(draw->blend_color[0]),
        f32_bits(draw->blend_color[1]),
        f32_bits(draw->blend_color[2]),
        f32_bits(draw->blend_color[3])
    };
    st = nmv2_pm4_emit_pkt4(stream, NMV2_REG_A6XX_RB_BLEND_CONSTANT_RED_FP32, bconst, 4u);
    if (st != NMV2_OK) return st;

    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_RB_BLEND_CNTL,
                           nmv2_a8xx_rb_blend_cntl(blend_enable_mask, 1u, dual_src, a2c, a2o, eff_sample_mask));
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_SP_BLEND_CNTL,
                           nmv2_a8xx_sp_blend_cntl(blend_enable_mask, 1u, dual_src, a2c, a2o));
    if (st != NMV2_OK) return st;

    for (uint32_t i = 0; i < NMV2_MAX_COLOR_RTS; i++) {
        st = nmv2_pm4_emit_pkt4(stream, NMV2_REG_A6XX_RB_MRT_CONTROL(i), mrt_ctrls[i], 2u);
        if (st != NMV2_OK) return st;
        st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_SP_MRT_BLEND_CNTL(i), sp_mrts[i]);
        if (st != NMV2_OK) return st;
    }
    return NMV2_OK;
}

static nmv2_status_t emit_draw_depth_stencil_state(nmv2_pm4_stream_t *stream,
                                                   const nmv2_draw_desc_t *draw,
                                                   bool extra_late_z) {
    const nmv2_depth_stencil_desc_t *ds = &draw->depth_stencil;
    bool late_z = (draw->fs && draw->fs->writes_pos) || extra_late_z;
    bool ds_active = (ds->depth_test_enable != 0u) ||
                     (ds->depth_write_enable != 0u) ||
                     (ds->stencil_test_enable != 0u);
    nmv2_status_t st;

    if (!ds_active) {
        st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_RB_DEPTH_CNTL, (1u << 5) | (1u << 8));
        if (st != NMV2_OK) return st;
        st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_GRAS_SU_DEPTH_CNTL, 0u);
        if (st != NMV2_OK) return st;
        st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_GRAS_SU_DEPTH_PLANE_CNTL,
                               late_z ? NMV2_LATE_Z : NMV2_EARLY_Z);
        if (st != NMV2_OK) return st;
        /* Always emit RB_DEPTH_PLANE_CNTL so an earlier LATE_Z draw cannot leak */
        st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_RB_DEPTH_PLANE_CNTL,
                               late_z ? NMV2_LATE_Z : NMV2_EARLY_Z);
        if (st != NMV2_OK) return st;
        st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_RB_STENCIL_CNTL, 0u);
        if (st != NMV2_OK) return st;
        return nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_GRAS_SU_STENCIL_CNTL, 0u);
    }

    bool ok = false;
    enum nmv2_adreno_compare_func zfunc = (ds->depth_test_enable != 0u)
                                             ? map_compare_func(ds->depth_compare_func, &ok)
                                             : NMV2_FUNC_ALWAYS;
    if (ds->depth_test_enable != 0u && !ok) return NMV2_ERR_INVALID_ARG;

    enum nmv2_adreno_compare_func f_func = NMV2_FUNC_ALWAYS;
    enum nmv2_a3xx_stencil_op f_fail = NMV2_STENCIL6_KEEP;
    enum nmv2_a3xx_stencil_op f_zpass = NMV2_STENCIL6_KEEP;
    enum nmv2_a3xx_stencil_op f_zfail = NMV2_STENCIL6_KEEP;
    enum nmv2_adreno_compare_func b_func = NMV2_FUNC_ALWAYS;
    enum nmv2_a3xx_stencil_op b_fail = NMV2_STENCIL6_KEEP;
    enum nmv2_a3xx_stencil_op b_zpass = NMV2_STENCIL6_KEEP;
    enum nmv2_a3xx_stencil_op b_zfail = NMV2_STENCIL6_KEEP;

    if (ds->stencil_test_enable != 0u) {
        f_func = map_compare_func(ds->front.compare_func, &ok);
        if (!ok) return NMV2_ERR_INVALID_ARG;
        f_fail = map_stencil_op(ds->front.stencil_fail_op, &ok);
        if (!ok) return NMV2_ERR_INVALID_ARG;
        f_zpass = map_stencil_op(ds->front.depth_stencil_pass_op, &ok);
        if (!ok) return NMV2_ERR_INVALID_ARG;
        f_zfail = map_stencil_op(ds->front.depth_fail_op, &ok);
        if (!ok) return NMV2_ERR_INVALID_ARG;

        b_func = map_compare_func(ds->back.compare_func, &ok);
        if (!ok) return NMV2_ERR_INVALID_ARG;
        b_fail = map_stencil_op(ds->back.stencil_fail_op, &ok);
        if (!ok) return NMV2_ERR_INVALID_ARG;
        b_zpass = map_stencil_op(ds->back.depth_stencil_pass_op, &ok);
        if (!ok) return NMV2_ERR_INVALID_ARG;
        b_zfail = map_stencil_op(ds->back.depth_fail_op, &ok);
        if (!ok) return NMV2_ERR_INVALID_ARG;
    }

    uint32_t z_test = ((ds->depth_test_enable != 0u) || (ds->depth_write_enable != 0u)) ? 1u : 0u;
    uint32_t z_write = (ds->depth_write_enable != 0u) ? 1u : 0u;
    uint32_t z_read = (ds->depth_test_enable != 0u &&
                       zfunc != NMV2_FUNC_NEVER &&
                       zfunc != NMV2_FUNC_ALWAYS) ? 1u : 0u;

    /* Preserve A8XX O_DEPTH_01_CLAMP_EN (bit 8) and Z_CLAMP_ENABLE (bit 5) */
    uint32_t rb_depth = nmv2_a8xx_rb_depth_cntl(z_test, z_write, zfunc, 1u, z_read, 0u, 1u);
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_RB_DEPTH_CNTL, rb_depth);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_GRAS_SU_DEPTH_CNTL,
                           nmv2_a8xx_gras_su_depth_cntl(z_test));
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_GRAS_SU_DEPTH_PLANE_CNTL,
                           late_z ? NMV2_LATE_Z : NMV2_EARLY_Z);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_RB_DEPTH_PLANE_CNTL,
                           late_z ? NMV2_LATE_Z : NMV2_EARLY_Z);
    if (st != NMV2_OK) return st;

    uint32_t s_en = (ds->stencil_test_enable != 0u) ? 1u : 0u;
    uint32_t rb_stencil = s_en
                              ? nmv2_a8xx_rb_stencil_cntl(1u, 1u, 1u,
                                                          f_func, f_fail, f_zpass, f_zfail,
                                                          b_func, b_fail, b_zpass, b_zfail)
                              : 0u;
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_RB_STENCIL_CNTL, rb_stencil);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_GRAS_SU_STENCIL_CNTL,
                           nmv2_a8xx_gras_su_stencil_cntl(s_en));
    if (st != NMV2_OK) return st;

    if (s_en) {
        uint32_t s_regs[3] = {
            nmv2_a8xx_rb_stencil_ref(draw->stencil_ref_front, draw->stencil_ref_back),
            nmv2_a8xx_rb_stencil_mask(ds->front.read_mask, ds->back.read_mask),
            nmv2_a8xx_rb_stencil_mask(ds->front.write_mask, ds->back.write_mask)
        };
        st = nmv2_pm4_emit_pkt4(stream, NMV2_REG_A6XX_RB_STENCIL_REF_CNTL, s_regs, 3u);
        if (st != NMV2_OK) return st;
    }
    return NMV2_OK;
}

static nmv2_status_t emit_cabi_const_spans(nmv2_pm4_stream_t *stream,
                                           enum nmv2_a6xx_state_block sb,
                                           uint32_t pkt_op,
                                           const nmv2_pm4_cabi_const_span_t *spans,
                                           uint32_t span_count,
                                           uint32_t limit_vec4)
{
    if (!spans || span_count == 0u) return NMV2_OK;
    for (uint32_t i = 0u; i < span_count; i++) {
        const nmv2_pm4_cabi_const_span_t *sp = &spans[i];
        if (sp->count_vec4 == 0u) continue;
        if (sp->dst_vec4 >= 512u || sp->count_vec4 > 512u || sp->dst_vec4 + sp->count_vec4 > 512u) {
            return NMV2_ERR_INVALID_ARG;
        }
        if (sp->dst_vec4 >= limit_vec4) continue;
        uint32_t eff_cnt = sp->count_vec4;
        if (sp->dst_vec4 + eff_cnt > limit_vec4) eff_cnt = limit_vec4 - sp->dst_vec4;
        if (eff_cnt == 0u) continue;
        if (sp->indirect_va != 0ULL) {
            if ((sp->indirect_va & 0x3FULL) != 0ULL || (sp->dst_vec4 & 3u) != 0u || (eff_cnt & 3u) != 0u) {
                return NMV2_ERR_INVALID_ARG;
            }
            uint32_t pkt[3] = {
                nmv2_a8xx_load_state6_0(sp->dst_vec4, NMV2_ST6_CONSTANTS, NMV2_SS6_INDIRECT, sb, eff_cnt),
                (uint32_t)(sp->indirect_va & 0xFFFFFFFFULL),
                (uint32_t)(sp->indirect_va >> 32)
            };
            nmv2_status_t st = nmv2_pm4_emit_pkt7(stream, pkt_op, pkt, 3u);
            if (st != NMV2_OK) return st;
        } else if (sp->dwords != NULL) {
            uint32_t rem = eff_cnt;
            uint32_t off = 0u;
            while (rem > 0u) {
                uint32_t chunk = (rem > 128u) ? 128u : rem;
                uint32_t pkt[3u + 128u * 4u];
                pkt[0] = nmv2_a8xx_load_state6_0(sp->dst_vec4 + off, NMV2_ST6_CONSTANTS, NMV2_SS6_DIRECT, sb, chunk);
                pkt[1] = 0u;
                pkt[2] = 0u;
                memcpy(&pkt[3], sp->dwords + off * 4u, (size_t)chunk * 16u);
                nmv2_status_t st = nmv2_pm4_emit_pkt7(stream, pkt_op, pkt, 3u + chunk * 4u);
                if (st != NMV2_OK) return st;
                off += chunk;
                rem -= chunk;
            }
        }
    }
    return NMV2_OK;
}

static nmv2_status_t emit_cabi_ubos(nmv2_pm4_stream_t *stream,
                                    enum nmv2_a6xx_state_block sb,
                                    uint32_t pkt_op,
                                    uint16_t ubo_mask,
                                    const uint32_t ubo_desc[16][2])
{
    if (ubo_mask == 0u) return NMV2_OK;
    for (uint32_t slot = 0u; slot < 16u; slot++) {
        if ((ubo_mask & (uint16_t)(1u << slot)) == 0u) continue;
        uint32_t pkt[5] = {
            nmv2_a8xx_load_state6_0(slot, NMV2_ST6_UBO, NMV2_SS6_DIRECT, sb, 1u),
            0u, 0u,
            ubo_desc[slot][0],
            ubo_desc[slot][1]
        };
        nmv2_status_t st = nmv2_pm4_emit_pkt7(stream, pkt_op, pkt, 5u);
        if (st != NMV2_OK) return st;
    }
    return NMV2_OK;
}

static nmv2_status_t emit_cabi_pvtmem_a830(nmv2_pm4_stream_t *stream,
                                           uint32_t reg_param, uint32_t reg_base,
                                           uint32_t reg_size, uint32_t reg_stack,
                                           uint64_t va, uint32_t per_item,
                                           uint32_t total_sp, uint8_t per_wave) {
    uint32_t param = 0u, sz = 0u, stack = 0u;
    uint64_t base = 0ULL;
    if (per_item > 0u && va != 0ULL) {
        uint32_t eff_total_sp = total_sp;
        if (eff_total_sp == 0u) {
            uint64_t pf = nmv2_pvtmem_next_pow2(nmv2_pvtmem_align(per_item, 512ULL));
            uint64_t slots = (per_wave != 0u && pvtmem_2x_enabled()) ? 8192ULL : 4096ULL;
            uint64_t req_sp = nmv2_pvtmem_align(pf * slots, 4096ULL);
            if (req_sp <= 0x3FFFF000ULL) {
                eff_total_sp = (uint32_t)req_sp;
            }
        }
        /* 4 Carbon §2a: ceiling shifts to prevent small-size truncation to 0 */
        param = ((per_item + 511u) >> 9u) & 0xFFu;
        base  = va;
        sz    = (((eff_total_sp + 4095u) >> 12u) & 0x3FFFFu) | (per_wave ? (1u << 31) : 0u);
        stack = ((eff_total_sp + 2047u) >> 11u) & 0x7FFFFu;
    }
    nmv2_status_t st = nmv2_pm4_emit_reg(stream, reg_param, param);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg64(stream, reg_base, base);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg(stream, reg_size, sz);
    if (st != NMV2_OK) return st;
    return nmv2_pm4_emit_reg(stream, reg_stack, stack);
}

nmv2_status_t nmv2_pm4_emit_draw_with_cabi_state(nmv2_pm4_stream_t *stream, const nmv2_draw_desc_t *draw, const nmv2_pm4_cabi_draw_state_t *cabi) {
    if (!draw || !draw->vs ||
        draw->vs_iova == 0u || (draw->vs_iova & (NMV2_A830_SHADER_IOVA_ALIGN - 1u)) != 0u) {
        return NMV2_ERR_INVALID_ARG;
    }
    if (draw->is_indirect) {
        if (draw->indirect_iova == 0u ||
            draw->indirect_iova > UINT64_MAX - draw->indirect_offset ||
            ((draw->indirect_iova + draw->indirect_offset) & 3ULL) != 0ULL) {
            return NMV2_ERR_INVALID_ARG;
        }
    } else {
        if (draw->vertex_count == 0u || draw->instance_count == 0u) {
            return NMV2_ERR_INVALID_ARG;
        }
    }
    if (draw->fs && (draw->fs_iova == 0u ||
                     (draw->fs_iova & (NMV2_A830_SHADER_IOVA_ALIGN - 1u)) != 0u)) {
        return NMV2_ERR_INVALID_ARG;
    }
    if (!draw->fs && (draw->fs_texture_mask != 0u || draw->fs_sampler_mask != 0u)) {
        return NMV2_ERR_INVALID_ARG;
    }
    if (!chip_id_supported(draw->vs->chip_id)) {
        return NMV2_ERR_UNSUPPORTED;
    }
    if (draw->fs && !chip_id_supported(draw->fs->chip_id)) {
        return NMV2_ERR_UNSUPPORTED;
    }
    bool vs_pvt_missing =
        ((cabi && cabi->has_cabi_pvtmem && cabi->vs_pvtmem_size_per_item > 0u && cabi->vs_pvtmem_va == 0ULL) ||
         (draw->vs && draw->vs->pvtmem_size > 0u &&
          (!cabi || !cabi->has_cabi_pvtmem || cabi->vs_pvtmem_va == 0ULL)));
    bool fs_pvt_missing =
        ((cabi && cabi->has_cabi_pvtmem && cabi->fs_pvtmem_size_per_item > 0u && cabi->fs_pvtmem_va == 0ULL) ||
         (draw->fs && draw->fs->pvtmem_size > 0u &&
          (!cabi || !cabi->has_cabi_pvtmem || cabi->fs_pvtmem_va == 0ULL)));
    if (vs_pvt_missing || fs_pvt_missing) {
        static uint32_t s_pvt_skip = 0u;
        if (s_pvt_skip < 32u) {
            s_pvt_skip++;
            fprintf(stderr, "[nmv2-pm4-err] draw skipped: vs_pvt=%u fs_pvt=%u with PVT_MEM_BASE=0\n",
                    (cabi && cabi->has_cabi_pvtmem) ? cabi->vs_pvtmem_size_per_item
                                                    : (draw->vs ? draw->vs->pvtmem_size : 0u),
                    (cabi && cabi->has_cabi_pvtmem) ? cabi->fs_pvtmem_size_per_item
                                                    : (draw->fs ? draw->fs->pvtmem_size : 0u));
        }
        return NMV2_OK;
    }

    if (draw->indexed && (!draw->index_bo || draw->index_bo->iova == 0u)) {
        return NMV2_ERR_INVALID_ARG;
    }

    bool prim_ok = false;
    enum nmv2_pc_di_primtype di_prim = map_prim_type(draw->primitive_type, &prim_ok);
    if (!prim_ok) {
        return NMV2_ERR_UNSUPPORTED;
    }

    /* B6-3a: a draw dirties the CCU and introduces unwritten writes; any
     * proven-coherent state from earlier barriers is void from here. */
    b6_state_clear(stream, B6_CCU_DIRTY_BITS);

    nmv2_status_t st;

    /* Stage C-C3 2b (AGX-RULING-StageC-C3-2b Q3): draw-between CCU color barrier.
     * The caller flags an fb_fetch read-after-write dependency on a dirty RT via
     * NMV2_BARRIER_FB_FETCH; flush CCU color, wait for idle, invalidate the
     * bindless descriptor cache so the next fb_read sees freshly-written GMEM. */
    if (draw->memory_barrier_mask & NMV2_BARRIER_FB_FETCH) {
        st = emit_event7(stream, NMV2_EV_CCU_FLUSH_COLOR);
        if (st != NMV2_OK) return st;
        st = emit_event7(stream, NMV2_EV_CACHE_CLEAN);
        if (st != NMV2_OK) return st;
        st = emit_event7(stream, NMV2_EV_CACHE_INVALIDATE7);
        if (st != NMV2_OK) return st;
        st = nmv2_pm4_emit_pkt7(stream, NMV2_CP_WAIT_FOR_IDLE, NULL, 0u);
        if (st != NMV2_OK) return st;
    }

    /* 1. Rasterization, depth bias (poly offset), viewport & scissor (A8XX offsets) */
    bool has_poly_offset = (draw->depth_bias != 0.0f ||
                            draw->depth_bias_slope_scale != 0.0f ||
                            draw->depth_bias_clamp != 0.0f);
    /* G-P2-1: Negative viewport height (ANGLE OpenGL Y-flip) or negative width inverts screen winding. */
    bool flip_winding = ((draw->viewport.width < 0.0) != (draw->viewport.height < 0.0));
    bool eff_cw = (draw->winding == NMV2_WINDING_CW);
    if (flip_winding) eff_cw = !eff_cw;
    uint32_t su_cntl = nmv2_a8xx_gras_su_cntl(
        draw->cull_mode == NMV2_CULL_FRONT ? 1u : 0u,
        draw->cull_mode == NMV2_CULL_BACK  ? 1u : 0u,
        eff_cw ? 1u : 0u,
        1u, /* linehalfwidth 1.0px */
        has_poly_offset ? 1u : 0u);
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_GRAS_SU_CNTL, su_cntl);
    if (st != NMV2_OK) return st;
    uint32_t poly_regs[3] = {
        f32_bits(draw->depth_bias_slope_scale),
        f32_bits(draw->depth_bias),
        f32_bits(draw->depth_bias_clamp)
    };
    st = nmv2_pm4_emit_pkt4(stream, NMV2_REG_A8XX_GRAS_SU_POLY_OFFSET_SCALE, poly_regs, 3u);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_GRAS_SU_STEREO_CNTL, 0u);
    if (st != NMV2_OK) return st;

    /* GRAS_CL_CNTL (a6xx.xml a6xx_gras_cl_cntl, A8XX- @0x8200): CLIP_DISABLE(0) |
     * ZNEAR_CLIP_DISABLE(1) | ZFAR_CLIP_DISABLE(2) | Z_CLAMP_ENABLE(5) | ZERO_GB_SCALE_Z(6,
     * [0,1] Z unless the dynamic/GL state asks for [-1,1]) | VP_CLIP_CODE_IGNORE(7) |
     * VP_XFORM_DISABLE(8) | PERSP_DIVISION_DISABLE(9). The clip/xform encoding follows
     * pm4-a740 sysmem_3d.cpp:3585-3597 (Mesa tu_pipeline.cc:3127-3133, 3562-3571). */
    bool neg1_to_1 = (cabi && cabi->has_cabi_linkage && cabi->depth_clip_neg1_to_1 != 0u);
    bool vp_xform_dis = (cabi && cabi->has_cabi_linkage && cabi->vp_xform_disable != 0u);
    bool znear_dis = (cabi && cabi->has_cabi_linkage && cabi->znear_clip_disable != 0u);
    bool zfar_dis = (cabi && cabi->has_cabi_linkage && cabi->zfar_clip_disable != 0u);
    uint32_t cl_cntl = (vp_xform_dis ? 0u : (1u << 5))       /* Z_CLAMP_ENABLE = !vp_xform_disable */
                     | (neg1_to_1 ? 0u : (1u << 6))          /* ZERO_GB_SCALE_Z */
                     | (1u << 7)                              /* VP_CLIP_CODE_IGNORE */
                     | (znear_dis ? (1u << 1) : 0u)
                     | (zfar_dis ? (1u << 2) : 0u)
                     | (vp_xform_dis ? ((1u << 0) | (1u << 8) | (1u << 9)) : 0u);
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_GRAS_CL_CNTL, cl_cntl);
    if (st != NMV2_OK) return st;

    uint32_t poly_mode = (cabi && cabi->has_cabi_linkage && cabi->fill_mode == 1u)
                             ? 1u /* POLYMODE6_LINES */
                             : (uint32_t)NMV2_POLYMODE6_TRIANGLES;
    uint32_t rast_stream = (cabi && cabi->has_cabi_linkage && cabi->raster_discard) ? (1u << 2) : 0u;
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_VPC_RAST_CNTL, poly_mode);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_PC_DGEN_RAST_CNTL, poly_mode);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_GRAS_RAST_CNTL, poly_mode);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_VPC_PS_RAST_CNTL, poly_mode);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_VPC_RAST_STREAM_CNTL, rast_stream);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A7XX_RB_RENDER_CNTL,
                           draw->fs ? 0u : (1u << 7) /* FS_DISABLE */);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_GRAS_SU_RENDER_CNTL, 0u);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_PC_DGEN_SU_CONSERVATIVE_RAS_CNTL, 0u);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_GRAS_SU_CONSERVATIVE_RAS_CNTL, 0u);
    if (st != NMV2_OK) return st;
    uint32_t single_prim_mode = 0u;
    bool draw_fb_fetch = (draw->fs && draw->fs->uses_fb_fetch) || (cabi && cabi->fb_fetch_ntex > 0u);
    bool draw_uav_store = (cabi && cabi->fs_uses_uav_store != 0u);
    if (draw_uav_store || (draw_fb_fetch && (!cabi || cabi->rp_use_gmem == 0u))) {
        single_prim_mode = 1u; /* FLUSH_PER_OVERLAP_AND_OVERWRITE (SYSMEM fb_fetch / UAV store) */
    } else if (draw_fb_fetch) {
        single_prim_mode = 3u; /* FLUSH_PER_OVERLAP (GMEM fb_fetch) */
    }
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_GRAS_SC_CNTL,
                           nmv2_a8xx_gras_sc_cntl(single_prim_mode, 0u));
    if (st != NMV2_OK) return st;

    float xscale = (float)(draw->viewport.width * 0.5);
    /* fix7: Metal clip-space Y points up while screen Y points down -> negative YSCALE */
    float yscale = -(float)(draw->viewport.height * 0.5);
    float xoff   = (float)draw->viewport.origin_x + xscale;
    float yoff   = (float)draw->viewport.origin_y + (float)(draw->viewport.height * 0.5);
    float znear  = (float)draw->viewport.znear;
    float zfar   = (float)draw->viewport.zfar;
    float zscale = neg1_to_1 ? (0.5f * (zfar - znear)) : (zfar - znear);
    float zoff   = neg1_to_1 ? (0.5f * (znear + zfar)) : znear;

    uint32_t vp_regs[6] = {
        f32_bits(xoff), f32_bits(xscale),
        f32_bits(yoff), f32_bits(yscale),
        f32_bits(zoff), f32_bits(zscale)
    };
    st = nmv2_pm4_emit_pkt4(stream, NMV2_REG_A8XX_GRAS_CL_VIEWPORT(0), vp_regs, 6u);
    if (st != NMV2_OK) return st;

    float zmin = (znear < zfar) ? znear : zfar;
    float zmax = (znear > zfar) ? znear : zfar;
    uint32_t zclamp[2] = { f32_bits(zmin), f32_bits(zmax) };
    st = nmv2_pm4_emit_pkt4(stream, NMV2_REG_A8XX_GRAS_CL_VIEWPORT_ZCLAMP(0), zclamp, 2u);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_RB_VIEWPORT_ZCLAMP_MIN(0), zclamp[0]);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_RB_VIEWPORT_ZCLAMP_MAX(0), zclamp[1]);
    if (st != NMV2_OK) return st;
    uint32_t gbh = draw->has_explicit_guardband ? (draw->guardband_horz & 0x1FFu)
                                                : calc_a830_guardband_adj(xoff, xscale);
    uint32_t gbv = draw->has_explicit_guardband ? (draw->guardband_vert & 0x1FFu)
                                                : calc_a830_guardband_adj(yoff, yscale);
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_GRAS_CL_GUARDBAND_CLIP_ADJ,
                           (gbh & 0x1FFu) | ((gbv & 0x1FFu) << 10u));
    if (st != NMV2_OK) return st;

    uint32_t sc_x1 = draw->scissor.x;
    uint32_t sc_y1 = draw->scissor.y;
    uint32_t sc_x2 = (draw->scissor.width > 0u) ? (sc_x1 + draw->scissor.width - 1u) : 0u;
    uint32_t sc_y2 = (draw->scissor.height > 0u) ? (sc_y1 + draw->scissor.height - 1u) : 0u;
    /* G-P0-9: Empty 0x0 scissor with UAV side effects encodes inverted degenerate rect (1,1)..(0,0),
     * NEVER full-screen 0x7FFF! (Non-UAV 0x0 scissor draws are already elided in pm4_a830_cabi.cpp.) */
    if (draw->scissor.width == 0u || draw->scissor.height == 0u) {
        sc_x1 = 1u;
        sc_y1 = 1u;
        sc_x2 = 0u;
        sc_y2 = 0u;
    }
    uint32_t sc_regs[2] = {
        nmv2_a8xx_pack_xy16(sc_x1, sc_y1),
        nmv2_a8xx_pack_xy16(sc_x2, sc_y2)
    };
    st = nmv2_pm4_emit_pkt4(stream, NMV2_REG_A8XX_GRAS_SC_SCREEN_SCISSOR(0), sc_regs, 2u);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_pkt4(stream, NMV2_REG_A8XX_GRAS_SC_VIEWPORT_SCISSOR(0), sc_regs, 2u);
    if (st != NMV2_OK) return st;

    /* fix9 (4 Carbon Q2): preserve pass MSAA sample count instead of clobbering to 1x per draw */
    uint32_t draw_eff_samples = (cabi && cabi->rp_sample_count > 1u) ? (uint32_t)cabi->rp_sample_count : 1u;
    enum nmv2_a3xx_msaa_samples draw_msaa = map_msaa_samples_u32(draw_eff_samples);
    uint32_t draw_dest_msaa = ((uint32_t)draw_msaa & 0x3u) | ((draw_eff_samples <= 1u) ? (1u << 2) : 0u);
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_TPL1_RAS_MSAA_CNTL, (uint32_t)draw_msaa);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_TPL1_DEST_MSAA_CNTL, draw_dest_msaa);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_GRAS_SC_RAS_MSAA_CNTL, (uint32_t)draw_msaa);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_GRAS_SC_DEST_MSAA_CNTL, draw_dest_msaa);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_RB_RAS_MSAA_CNTL, (uint32_t)draw_msaa);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_RB_DEST_MSAA_CNTL, draw_dest_msaa);
    if (st != NMV2_OK) return st;

    st = emit_draw_blend_state(stream, draw, cabi);
    if (st != NMV2_OK) return st;

    bool extra_late_z = (cabi && cabi->has_cabi_linkage && cabi->force_late_z != 0u);
    st = emit_draw_depth_stencil_state(stream, draw, extra_late_z);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_GRAS_LRZ_CNTL, 0u);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_GRAS_LRZ_DEPTH_BUFFER_INFO, 0u);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_RB_LRZ_CNTL, 0u);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_RB_VRS_CONFIG, 0u);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A7XX_SP_VRS_CONFIG, 0u);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_GRAS_VRS_CONFIG, 0u);
    if (st != NMV2_OK) return st;

    /* 2. VS & FS Program Registers (A8XX SP_*_BASE direct, SP_*_CONST_CONFIG >> 2) */
    const nmv2_ir3_shader_t *vs = draw->vs;
    const nmv2_ir3_shader_t *fs = draw->fs;

    uint32_t vs_constlen = vs->constlen_vec4;
    if (cabi && cabi->vs_const_max_vec4 > vs_constlen) vs_constlen = cabi->vs_const_max_vec4;
    vs_constlen = (vs_constlen + 3u) & ~3u;
    if (cabi && vs_constlen < 8u) vs_constlen = 8u;
    if (vs_constlen > 508u) vs_constlen = 508u;

    uint32_t fs_constlen = fs ? fs->constlen_vec4 : 0u;
    if (fs && cabi && cabi->fs_const_max_vec4 > fs_constlen) fs_constlen = cabi->fs_const_max_vec4;
    if (fs) {
        fs_constlen = (fs_constlen + 3u) & ~3u;
        if (cabi && fs_constlen < 4u) fs_constlen = 4u;
        if (vs_constlen + fs_constlen > 512u) fs_constlen = 512u - vs_constlen;
    }

    uint32_t fs_ntex = 0u;
    uint32_t fs_nsamp = 0u;
    for (uint32_t i = 0; i < NMV2_MAX_STAGE_TEXTURES; i++) {
        if (draw->fs_texture_mask & (1u << i)) fs_ntex = i + 1u;
    }
    for (uint32_t i = 0; i < NMV2_MAX_STAGE_SAMPLERS; i++) {
        if (draw->fs_sampler_mask & (1u << i)) fs_nsamp = i + 1u;
    }
    bool has_fs_tex = (fs_ntex > 0u || fs_nsamp > 0u);
    uint32_t fb_ntex = (cabi && cabi->fb_fetch_ntex <= 8u && draw->fs_texture_mask == 0u)
                       ? cabi->fb_fetch_ntex : 0u;
    uint32_t sp_ps_ntex = (fb_ntex > fs_ntex) ? fb_ntex : fs_ntex;
    const bool skip_sp_cfg = (cabi != NULL && cabi->skip_sp_config != 0u && !has_fs_tex);
    const bool skip_pso_imm = (cabi != NULL && cabi->skip_pso_immutable != 0u);

    if (!skip_sp_cfg) {
        st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_SP_UPDATE_CNTL,
                               NMV2_A8XX_SP_UPDATE_CNTL_VS_STATE |
                               (fs ? NMV2_A8XX_SP_UPDATE_CNTL_FS_STATE : 0u));
        if (st != NMV2_OK) return st;
        st = nmv2_pm4_emit_reg(stream, NMV2_REG_A7XX_SP_VS_CONST_CONFIG,
                               nmv2_a8xx_sp_const_config(vs_constlen, 1u));
        if (st != NMV2_OK) return st;
        st = nmv2_pm4_emit_reg(stream, NMV2_REG_A7XX_SP_HS_CONST_CONFIG, 0u);
        if (st != NMV2_OK) return st;
        st = nmv2_pm4_emit_reg(stream, NMV2_REG_A7XX_SP_DS_CONST_CONFIG, 0u);
        if (st != NMV2_OK) return st;
        st = nmv2_pm4_emit_reg(stream, NMV2_REG_A7XX_SP_GS_CONST_CONFIG, 0u);
        if (st != NMV2_OK) return st;
        st = nmv2_pm4_emit_reg(stream, NMV2_REG_A7XX_SP_PS_CONST_CONFIG,
                               fs ? nmv2_a8xx_sp_const_config(fs_constlen, 1u) : 0u);
        if (st != NMV2_OK) return st;

        uint32_t vs_ntex = 0u;
        uint32_t vs_bindless = vs->uses_bindless ? 0xFu : 0u;
        st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_SP_VS_CONFIG,
                               nmv2_a8xx_sp_xs_config(1u, vs_ntex, 0u, 0u, vs_bindless));
        if (st != NMV2_OK) return st;
        st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_SP_HS_CONFIG, 0u);
        if (st != NMV2_OK) return st;
        st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_SP_DS_CONFIG, 0u);
        if (st != NMV2_OK) return st;
        st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_SP_GS_CONFIG, 0u);
        if (st != NMV2_OK) return st;

        uint32_t fs_bindless = (fs && fs->uses_bindless) ? 0xFu : 0u;
        st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_SP_PS_CONFIG,
                               fs ? nmv2_a8xx_sp_xs_config(1u, sp_ps_ntex, fs_nsamp, 0u, fs_bindless) : 0u);
        if (st != NMV2_OK) return st;
    }

    uint32_t non_pos_var = 0u;
    bool has_varyings = false;
    if (!skip_pso_imm) {
        uint32_t vs_half_fp = (vs->max_half_reg >= 0) ? (uint32_t)(vs->max_half_reg + 1) : 0u;
        uint32_t vs_full_fp = (vs->max_full_reg >= 0) ? (uint32_t)(vs->max_full_reg + 1) : 0u;
        uint32_t vs_instrlen = vs->instrlen
                                   ? vs->instrlen
                                   : ((vs->code_dwords + 31u) / 32u);
        if (vs_instrlen == 0u) vs_instrlen = 1u;

        uint32_t vs_merged = cabi ? 1u : (vs->merged_regs ? 1u : 0u);
        st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_SP_VS_CNTL_0,
                               nmv2_a8xx_sp_vs_cntl_0(vs_half_fp, vs_full_fp,
                                                      shader_branchstack_hw(vs), vs_merged,
                                                      0u /* fix6: force early_preamble=0 */));
        if (st != NMV2_OK) return st;
        st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_SP_VS_INSTR_SIZE, vs_instrlen);
        if (st != NMV2_OK) return st;
        st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_SP_VS_PROGRAM_COUNTER_OFFSET, 0u);
        if (st != NMV2_OK) return st;
        st = nmv2_pm4_emit_reg64(stream, NMV2_REG_A6XX_SP_VS_BASE, draw->vs_iova);
        if (st != NMV2_OK) return st;
        if (cabi && cabi->has_cabi_pvtmem) {
            st = emit_cabi_pvtmem_a830(stream,
                                       NMV2_REG_A6XX_SP_VS_PVT_MEM_PARAM,
                                       NMV2_REG_A6XX_SP_VS_PVT_MEM_BASE,
                                       NMV2_REG_A6XX_SP_VS_PVT_MEM_SIZE,
                                       NMV2_REG_A6XX_SP_VS_PVT_MEM_STACK_OFFSET,
                                       cabi->vs_pvtmem_va, cabi->vs_pvtmem_size_per_item,
                                       cabi->vs_pvtmem_total_size, cabi->vs_pvtmem_per_wave);
        } else {
            st = emit_stage_pvtmem(stream,
                                   NMV2_REG_A6XX_SP_VS_PVT_MEM_PARAM,
                                   NMV2_REG_A6XX_SP_VS_PVT_MEM_BASE,
                                   NMV2_REG_A6XX_SP_VS_PVT_MEM_SIZE,
                                   NMV2_REG_A6XX_SP_VS_PVT_MEM_STACK_OFFSET,
                                   vs->pvtmem_size, vs->pvtmem_per_wave,
                                   NMV2_STAGE_VERTEX, 0ULL);
        }
        if (st != NMV2_OK) return st;
        st = nmv2_pm4_emit_reg(stream, NMV2_REG_A7XX_SP_VS_VGS_CNTL, 0u);
        if (st != NMV2_OK) return st;

        if (fs) {
            uint32_t fs_half_fp = (fs->max_half_reg >= 0) ? (uint32_t)(fs->max_half_reg + 1) : 0u;
            uint32_t fs_full_fp = (fs->max_full_reg >= 0) ? (uint32_t)(fs->max_full_reg + 1) : 0u;
            uint32_t fs_instrlen = fs->instrlen
                                       ? fs->instrlen
                                       : ((fs->code_dwords + 31u) / 32u);
            if (fs_instrlen == 0u) fs_instrlen = 1u;

            for (uint32_t i = 0; i < fs->input_count && i < NMV2_MAX_IO; i++) {
                if (!fs->inputs[i].sysval && fs->inputs[i].slot != NMV2_IR3_VARYING_SLOT_POS) {
                    non_pos_var++;
                }
            }
            has_varyings = (cabi && cabi->has_cabi_linkage)
                               ? (cabi->has_varyings != 0u)
                               : ((non_pos_var > 0u) || (fs->total_in > 0u));
            uint32_t fs_full_quad = (cabi && cabi->has_cabi_linkage)
                                        ? (cabi->need_full_quad ? 1u : 0u)
                                        : (fs->need_full_quad ? 1u : 0u);
            uint32_t fs_pixlod    = (cabi && cabi->has_cabi_linkage)
                                        ? (cabi->need_pixlod ? 1u : 0u)
                                        : (fs->need_pixlod ? 1u : 0u);
            uint32_t fs_merged    = cabi ? 1u : (fs->merged_regs ? 1u : 0u);

            st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_SP_PS_CNTL_0,
                                   nmv2_a8xx_sp_ps_cntl_0(fs_half_fp, fs_full_fp,
                                                          shader_branchstack_hw(fs), fs->double_threadsize,
                                                          has_varyings ? 1u : 0u,
                                                          fs_full_quad, fs_pixlod,
                                                          0u /* fix6: force early_preamble=0 */,
                                                          fs_merged));
            if (st != NMV2_OK) return st;
            st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_RB_PS_CNTL,
                                   (fs_pixlod ? 1u : 0u) |
                                   (fs_full_quad ? (1u << 1) : 0u));
            if (st != NMV2_OK) return st;
            st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_SP_PS_INSTR_SIZE, fs_instrlen);
            if (st != NMV2_OK) return st;
            st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_SP_PS_PROGRAM_COUNTER_OFFSET, 0u);
            if (st != NMV2_OK) return st;
            st = nmv2_pm4_emit_reg64(stream, NMV2_REG_A6XX_SP_PS_BASE, draw->fs_iova);
            if (st != NMV2_OK) return st;
            if (cabi && cabi->has_cabi_pvtmem) {
                st = emit_cabi_pvtmem_a830(stream,
                                           NMV2_REG_A6XX_SP_PS_PVT_MEM_PARAM,
                                           NMV2_REG_A6XX_SP_PS_PVT_MEM_BASE,
                                           NMV2_REG_A6XX_SP_PS_PVT_MEM_SIZE,
                                           NMV2_REG_A6XX_SP_PS_PVT_MEM_STACK_OFFSET,
                                           cabi->fs_pvtmem_va, cabi->fs_pvtmem_size_per_item,
                                           cabi->fs_pvtmem_total_size, cabi->fs_pvtmem_per_wave);
            } else {
                st = emit_stage_pvtmem(stream,
                                       NMV2_REG_A6XX_SP_PS_PVT_MEM_PARAM,
                                       NMV2_REG_A6XX_SP_PS_PVT_MEM_BASE,
                                       NMV2_REG_A6XX_SP_PS_PVT_MEM_SIZE,
                                       NMV2_REG_A6XX_SP_PS_PVT_MEM_STACK_OFFSET,
                                       fs->pvtmem_size, fs->pvtmem_per_wave,
                                       NMV2_STAGE_FRAGMENT, 0ULL);
            }
            if (st != NMV2_OK) return st;
            st = nmv2_pm4_emit_reg(stream, NMV2_REG_A7XX_SP_SP_VGS_CNTL_PS, 0u);
            if (st != NMV2_OK) return st;
            st = nmv2_pm4_emit_reg(stream, NMV2_REG_A7XX_SP_RENDER_CNTL, 0u);
            if (st != NMV2_OK) return st;
        } else {
            st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_SP_PS_CNTL_0, 0u);
            if (st != NMV2_OK) return st;
            st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_RB_PS_CNTL, 0u);
            if (st != NMV2_OK) return st;
            st = nmv2_pm4_emit_reg(stream, NMV2_REG_A7XX_SP_RENDER_CNTL, 1u /* fs_disable */);
            if (st != NMV2_OK) return st;
        }
    }

    if (cabi) {
        /* fix6: emit ST6_UBO before ST6_CONSTANTS / immediates */
        st = emit_cabi_ubos(stream, NMV2_SB6_VS_SHADER, NMV2_CP_LOAD_STATE6_GEOM,
                            cabi->vs_ubo_mask, cabi->vs_ubo_desc);
        if (st != NMV2_OK) return st;
        if (fs) {
            st = emit_cabi_ubos(stream, NMV2_SB6_FS_SHADER, NMV2_CP_LOAD_STATE6_FRAG,
                                cabi->fs_ubo_mask, cabi->fs_ubo_desc);
            if (st != NMV2_OK) return st;
        }
        st = emit_cabi_const_spans(stream, NMV2_SB6_VS_SHADER, NMV2_CP_LOAD_STATE6_GEOM,
                                   cabi->vs_const_spans, cabi->vs_const_span_count, vs_constlen);
        if (st != NMV2_OK) return st;
        if (fs) {
            st = emit_cabi_const_spans(stream, NMV2_SB6_FS_SHADER, NMV2_CP_LOAD_STATE6_FRAG,
                                       cabi->fs_const_spans, cabi->fs_const_span_count, fs_constlen);
            if (st != NMV2_OK) return st;
        }
    }
    /* 3. Push constant buffers / inline UBOs / immediates / driver params & FS textures */
    st = emit_shader_const_ranges(stream, vs, draw->vs_buffers, draw->vs_buffer_mask, draw, NULL);
    if (st != NMV2_OK) return st;
    if (fs) {
        st = emit_shader_const_ranges(stream, fs, draw->fs_buffers, draw->fs_buffer_mask, draw, NULL);
        if (st != NMV2_OK) return st;
    }
    if (has_fs_tex) {
        st = emit_stage_tex_samp(stream, NMV2_STAGE_FRAGMENT,
                                 draw->fs_textures, draw->fs_texture_mask,
                                 draw->fs_samplers, draw->fs_sampler_mask,
                                 draw->descriptor_bo_iova, draw->descriptor_bo_cpu,
                                 draw->descriptor_bo_size,
                                 NULL, NULL, NULL);
        if (st != NMV2_OK) return st;
    }
    if (cabi && fs && fb_ntex > 0u) {
        uint32_t ntex = fb_ntex;
        st = nmv2_pm4_emit_reg64(stream, NMV2_REG_A6XX_SP_PS_SAMPLER_BASE, 0ULL);
        if (st != NMV2_OK) return st;
        if (cabi->fb_fetch_use_indirect) {
            /* fix7: real 64B-aligned intra-BO VA via backend ib2_patches (0x48a9e402 + 0x70348003) */
            uint32_t base_lo_off = stream->word_count + 1u;
            st = nmv2_pm4_emit_reg64(stream, NMV2_REG_A6XX_SP_PS_TEXMEMOBJ_BASE, 0ULL);
            if (st != NMV2_OK) return st;
            st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_SP_PS_TSIZE, ntex & 0xFFu);
            if (st != NMV2_OK) return st;
            uint32_t load_lo_off = stream->word_count + 2u;
            uint32_t pkt[3] = {
                nmv2_a8xx_load_state6_0(0u, NMV2_ST6_CONSTANTS, NMV2_SS6_INDIRECT, NMV2_SB6_FS_TEX, ntex),
                0u,
                0u
            };
            st = nmv2_pm4_emit_pkt7(stream, NMV2_CP_LOAD_STATE6_FRAG, pkt, 3u);
            if (st != NMV2_OK) return st;
            if (cabi->out_fb_base_patch_off) *cabi->out_fb_base_patch_off = base_lo_off;
            if (cabi->out_fb_load_patch_off) *cabi->out_fb_load_patch_off = load_lo_off;
        } else {
            uint32_t pkt[3u + 8u * 16u];
            st = nmv2_pm4_emit_reg64(stream, NMV2_REG_A6XX_SP_PS_TEXMEMOBJ_BASE, 0ULL);
            if (st != NMV2_OK) return st;
            st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_SP_PS_TSIZE, ntex & 0xFFu);
            if (st != NMV2_OK) return st;
            pkt[0] = nmv2_a8xx_load_state6_0(0u, NMV2_ST6_CONSTANTS, NMV2_SS6_DIRECT, NMV2_SB6_FS_TEX, ntex);
            pkt[1] = 0u;
            pkt[2] = 0u;
            memcpy(&pkt[3], cabi->fb_fetch_tex_desc, (size_t)ntex * 16u * sizeof(uint32_t));
            st = nmv2_pm4_emit_pkt7(stream, NMV2_CP_LOAD_STATE6_FRAG, pkt, 3u + ntex * 16u);
            if (st != NMV2_OK) return st;
        }
    }

    if (cabi && cabi->has_cabi_linkage) {
        /* Always program per-draw dynamic primitive restart even when immutable PSO linkage is cached/skipped. */
        bool use_prim_restart = false;
        if (draw->indexed != 0u) {
            if (draw->prim_restart_explicit != 0u) {
                use_prim_restart = (draw->prim_restart_enable != 0u);
            } else {
                use_prim_restart = (draw->primitive_type == NMV2_PRIM_TRIANGLE_STRIP ||
                                    draw->primitive_type == NMV2_PRIM_LINE_STRIP);
            }
        }
        uint32_t pc_cntl_val = use_prim_restart ? 1u : 0u; /* PRIMITIVE_RESTART bit 0 */
        st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_VPC_PC_CNTL, pc_cntl_val);
        if (st != NMV2_OK) return st;
        st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_PC_CNTL, pc_cntl_val);
        if (st != NMV2_OK) return st;
        if (use_prim_restart) {
            uint32_t restart_idx = (draw->prim_restart_explicit != 0u && draw->prim_restart_has_custom != 0u)
                ? ((draw->index_type == 0u) ? (draw->prim_restart_custom_index & 0xFFFFu) : draw->prim_restart_custom_index)
                : ((draw->index_type == 0u) ? 0xFFFFu : 0xFFFFFFFFu);
            st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_PC_RESTART_INDEX, restart_idx);
            if (st != NMV2_OK) return st;
        }
        if (!skip_pso_imm) {
        /* 4. Full A830 VS -> VPC -> PS Linkage from pre-packed NmRenderPipeline* payloads */
        st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_VPC_SO_MAPPING_WPTR, 0u);
        if (st != NMV2_OK) return st;
        st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_VPC_SO_CNTL, 0u);
        if (st != NMV2_OK) return st;
        st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_PC_DGEN_SO_CNTL, 0u);
        if (st != NMV2_OK) return st;

        st = nmv2_pm4_emit_pkt4(stream, NMV2_REG_A8XX_VPC_VARYING_INTERP_MODE(0),
                                cabi->vpc_interp_mode, 8u);
        if (st != NMV2_OK) return st;
        st = nmv2_pm4_emit_pkt4(stream, NMV2_REG_A8XX_VPC_VARYING_REPLACE_MODE(0),
                                cabi->vpc_ps_repl_mode, 8u);
        if (st != NMV2_OK) return st;

        uint32_t sp_out_cnt = cabi->sp_out_reg_count;
        if (sp_out_cnt == 0u) sp_out_cnt = 1u;
        if (sp_out_cnt > 16u) sp_out_cnt = 16u;
        uint32_t sp_dst_cnt = cabi->sp_vpc_dst_count;
        if (sp_dst_cnt == 0u) sp_dst_cnt = 1u;
        if (sp_dst_cnt > 8u) sp_dst_cnt = 8u;
        st = nmv2_pm4_emit_pkt4(stream, NMV2_REG_A6XX_SP_VS_OUTPUT_REG(0),
                                cabi->vs_out_reg, sp_out_cnt);
        if (st != NMV2_OK) return st;
        st = nmv2_pm4_emit_pkt4(stream, NMV2_REG_A6XX_SP_VS_VPC_DEST_REG(0),
                                cabi->vs_vpc_dst, sp_dst_cnt);
        if (st != NMV2_OK) return st;

        uint32_t eff_stride = cabi->vpc_stride ? cabi->vpc_stride : 4u;
        uint32_t eff_vs_out = cabi->vs_out_count ? cabi->vs_out_count : 1u;
        uint32_t en_var     = (fs && cabi->has_varyings) ? 1u : 0u;

        st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_VPC_VS_CNTL,
                               (eff_stride & 0xFFu) |
                               ((cabi->pos_loc & 0xFFu) << 8) |
                               ((cabi->psize_loc & 0xFFu) << 16));
        if (st != NMV2_OK) return st;
        st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_VPC_VS_CLIP_CULL_CNTL,
                               (cabi->clip_mask & 0xFFu) |
                               ((cabi->clip_dist_03_loc & 0xFFu) << 8) |
                               ((cabi->clip_dist_47_loc & 0xFFu) << 16));
        if (st != NMV2_OK) return st;
        st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_VPC_VS_SIV_CNTL,
                               (cabi->layer_loc & 0xFFu) |
                               ((cabi->viewport_loc & 0xFFu) << 8) |
                               (0xFFu << 16));
        if (st != NMV2_OK) return st;
        st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_GRAS_SU_VS_SIV_CNTL,
                               ((cabi->layer_loc != 255u) ? 1u : 0u) |
                               ((cabi->viewport_loc != 255u) ? (1u << 1) : 0u));
        if (st != NMV2_OK) return st;
        st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_SP_VS_OUTPUT_CNTL, eff_vs_out & 0x3Fu);
        if (st != NMV2_OK) return st;

        st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_VPC_PS_CNTL,
                               (cabi->num_nonpos_var & 0xFFu) |
                               ((cabi->primid_loc & 0xFFu) << 8) |
                               (en_var << 16) |
                               ((cabi->viewid_loc & 0xFFu) << 24));
        if (st != NMV2_OK) return st;
        st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_PC_VS_CNTL,
                               (eff_stride & 0xFFu) |
                               (cabi->has_psize ? (1u << 8) : 0u) |
                               ((cabi->layer_loc != 255u) ? (1u << 9) : 0u) |
                               ((cabi->viewport_loc != 255u) ? (1u << 10) : 0u) |
                               ((cabi->clip_mask & 0xFFu) << 16));
        if (st != NMV2_OK) return st;
        st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_PC_PS_CNTL,
                               (cabi->primid_loc != 255u) ? 1u : 0u);
        if (st != NMV2_OK) return st;

        uint32_t vm[4] = { 0u, 0u, 0u, 0u };
        if (cabi->has_varmask) {
            vm[0] = cabi->varmask[0];
            vm[1] = cabi->varmask[1];
            vm[2] = cabi->varmask[2];
            vm[3] = cabi->varmask[3];
        } else {
            /* 4 Carbon §2e-3: safe bit loop avoiding 1u << 32 UB */
            uint32_t nvar = (cabi->num_nonpos_var < 128u) ? cabi->num_nonpos_var : 128u;
            for (uint32_t k = 0u; k < nvar; k++) {
                vm[k >> 5u] |= (1u << (k & 31u));
            }
        }
        uint32_t lm_disable[4] = { ~vm[0], ~vm[1], ~vm[2], ~vm[3] };
        st = nmv2_pm4_emit_pkt4(stream, NMV2_REG_A8XX_VPC_VARYING_LM_TRANSFER_CNTL(0), lm_disable, 4u);
        if (st != NMV2_OK) return st;

        uint32_t ij0 = cabi->ij_regid[0] & 0xFFu;
        uint32_t ij1 = cabi->ij_regid[1] & 0xFFu;
        uint32_t ij2 = cabi->ij_regid[2] & 0xFFu;
        uint32_t ij3 = cabi->ij_regid[3] & 0xFFu;
        uint32_t ij4 = cabi->ij_regid[4] & 0xFFu;
        uint32_t ij5 = cabi->ij_regid[5] & 0xFFu;
        uint32_t ij6 = cabi->ij_regid[6] & 0xFFu;
        uint32_t face_r    = cabi->face_regid & 0xFFu;
        uint32_t samp_r    = cabi->samp_id_regid & 0xFFu;
        uint32_t smask_r   = cabi->smask_in_regid & 0xFFu;
        uint32_t cxy_r     = cabi->coord_xy_regid & 0xFFu;
        uint32_t czw_r     = cabi->coord_zw_regid & 0xFFu;

        bool any_ij_valid = (ij0 != 0xFCu) || (ij1 != 0xFCu) || (ij2 != 0xFCu) ||
                            (ij3 != 0xFCu) || (ij4 != 0xFCu) || (ij5 != 0xFCu) ||
                            (ij6 != 0xFCu);
        st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_SP_PS_INITIAL_TEX_LOAD_CNTL,
                               nmv2_a8xx_sp_ps_initial_tex_load_cntl(
                                   0u, any_ij_valid ? 0u : 1u, 0u));
        if (st != NMV2_OK) return st;
        st = nmv2_pm4_emit_reg(stream, NMV2_REG_A7XX_SP_LB_PARAM_LIMIT, 0x7u);
        if (st != NMV2_OK) return st;
        st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_RB_LB_PARAM_LIMIT, 0x7u);
        if (st != NMV2_OK) return st;

        uint32_t prog_id[4] = {
            nmv2_a8xx_sp_reg_prog_id_0(face_r, samp_r, smask_r, ij3),
            nmv2_a8xx_sp_reg_prog_id_1(ij0, ij4, ij2, ij5),
            nmv2_a8xx_sp_reg_prog_id_2(ij1, ij6, cxy_r, czw_r),
            nmv2_a8xx_sp_reg_prog_id_3(0xFCu, 0xFCu)
        };
        st = nmv2_pm4_emit_pkt4(stream, NMV2_REG_A7XX_SP_REG_PROG_ID_0, prog_id, 4u);
        if (st != NMV2_OK) return st;

        st = nmv2_pm4_emit_reg(stream, NMV2_REG_A7XX_SP_PS_CNTL_1,
                               nmv2_a8xx_sp_ps_cntl_1(cabi->ps_sysval_regs, 1u, 1u));
        if (st != NMV2_OK) return st;
        st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_SP_PS_WAVE_CNTL,
                               nmv2_a8xx_sp_ps_wave_cntl(en_var));
        if (st != NMV2_OK) return st;

        uint32_t sample_sh   = (cabi->sample_shading || samp_r != 0xFCu || ij1 != 0xFCu || ij6 != 0xFCu) ? 1u : 0u;
        uint32_t fcoord_mode = sample_sh ? 3u : 0u;
        uint32_t faceness    = (cabi->frag_face || face_r != 0xFCu) ? 1u : 0u;
        uint32_t sampleid_en = (samp_r != 0xFCu) ? 1u : 0u;
        uint32_t smask_en    = (smask_r != 0xFCu) ? 1u : 0u;
        uint32_t crhw_en     = (ij3 != 0xFCu) ? 1u : 0u;
        uint32_t ij_pp       = (ij0 != 0xFCu) ? 1u : 0u;
        uint32_t ij_pc       = (ij2 != 0xFCu) ? 1u : 0u;
        uint32_t ij_ps       = (ij1 != 0xFCu) ? 1u : 0u;
        uint32_t ij_lp       = ((ij4 != 0xFCu) || (crhw_en && !sample_sh)) ? 1u : 0u;
        uint32_t ij_lc       = (ij5 != 0xFCu) ? 1u : 0u;
        uint32_t ij_ls       = ((ij6 != 0xFCu) || (crhw_en && sample_sh)) ? 1u : 0u;
        uint32_t fcmask      = cabi->fragcoord_compmask & 0xFu;

        st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_GRAS_CL_INTERP_CNTL,
                               nmv2_a8xx_gras_cl_interp_cntl(
                                   ij_pp, ij_pc, ij_ps, ij_lp, ij_lc, ij_ls,
                                   fcmask, faceness, crhw_en));
        if (st != NMV2_OK) return st;
        st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_RB_INTERP_CNTL,
                               nmv2_a8xx_rb_interp_cntl(
                                   ij_pp, ij_pc, ij_ps, ij_lp, ij_lc, ij_ls,
                                   fcmask, en_var));
        if (st != NMV2_OK) return st;
        st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_RB_PS_INPUT_CNTL,
                               nmv2_a8xx_rb_ps_input_cntl(
                                   smask_en, cabi->post_depth_cov ? 1u : 0u,
                                   faceness, sampleid_en, fcoord_mode, crhw_en, 0u));
        if (st != NMV2_OK) return st;
        st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_RB_PS_SAMPLEFREQ_CNTL, sample_sh);
        if (st != NMV2_OK) return st;
        st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_GRAS_LRZ_PS_INPUT_CNTL,
                               nmv2_a8xx_gras_lrz_ps_input_cntl(sampleid_en, fcoord_mode));
        if (st != NMV2_OK) return st;
        st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_GRAS_LRZ_PS_SAMPLEFREQ_CNTL, sample_sh);
        if (st != NMV2_OK) return st;

        /* Multi-MRT fragment shader outputs (both SP and RB sides) */
        if (cabi->has_cabi_mrt) {
            uint32_t d_reg = cabi->fs_depth_regid & 0xFFu;
            uint32_t m_reg = cabi->fs_smask_regid & 0xFFu;
            uint32_t s_reg = cabi->fs_stencilref_regid & 0xFFu;
            st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_SP_PS_OUTPUT_CNTL,
                                   (cabi->fs_dual_src_blend ? 1u : 0u) |
                                   (d_reg << 8) | (m_reg << 16) | (s_reg << 24));
            if (st != NMV2_OK) return st;
            st = nmv2_pm4_emit_pkt4(stream, NMV2_REG_A6XX_SP_PS_OUTPUT_REG(0), cabi->frag_out_reg, 8u);
            if (st != NMV2_OK) return st;
            st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_SP_PS_OUTPUT_MASK, cabi->out_mask);
            if (st != NMV2_OK) return st;
            st = nmv2_pm4_emit_reg(stream, NMV2_REG_A7XX_SP_PS_OUTPUT_CONST_CNTL,
                                   (cabi->out_const_mask != 0u) ? 1u : 0u);
            if (st != NMV2_OK) return st;
            st = nmv2_pm4_emit_reg(stream, NMV2_REG_A7XX_SP_PS_OUTPUT_CONST_MASK, cabi->out_const_mask);
            if (st != NMV2_OK) return st;
            st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_RB_PS_OUTPUT_CNTL,
                                   (cabi->fs_dual_src_blend ? 1u : 0u) |
                                   ((d_reg != 0xFCu) ? (1u << 1) : 0u) |
                                   ((m_reg != 0xFCu) ? (1u << 2) : 0u) |
                                   ((s_reg != 0xFCu) ? (1u << 3) : 0u));
            if (st != NMV2_OK) return st;
            st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_RB_PS_OUTPUT_MASK, cabi->out_mask);
            if (st != NMV2_OK) return st;
            st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_SP_PS_MRT_CNTL, cabi->mrt_count & 0xFu);
            if (st != NMV2_OK) return st;
            st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_RB_PS_MRT_CNTL, cabi->mrt_count & 0xFu);
            if (st != NMV2_OK) return st;
        }
        } /* !skip_pso_imm */

        /* 5. VFD vertex buffers + fetch/dest + sysvals (vertex_id / instance_id) */
        uint32_t vtx_regid  = cabi->vfd_vertex_regid & 0xFFu;
        uint32_t inst_regid = cabi->vfd_instance_regid & 0xFFu;
        uint32_t attr_cnt   = (cabi->has_cabi_vfd && cabi->vfd_attr_count <= 16u)
                                  ? cabi->vfd_attr_count : 0u;
        if (attr_cnt > 0u) {
            uint32_t bind_cnt = (cabi->vfd_binding_count <= 16u) ? cabi->vfd_binding_count : 16u;
            for (uint32_t bi = 0u; bi < bind_cnt; bi++) {
                if (cabi->vfd_vb_va[bi] == 0ULL) continue;
                uint32_t vb_regs[4] = {
                    (uint32_t)(cabi->vfd_vb_va[bi] & 0xFFFFFFFFu),
                    (uint32_t)(cabi->vfd_vb_va[bi] >> 32),
                    cabi->vfd_vb_size[bi],
                    cabi->vfd_vb_stride[bi]
                };
                st = nmv2_pm4_emit_pkt4(stream, NMV2_REG_A6XX_VFD_VERTEX_BUFFER_BASE(bi), vb_regs, 4u);
                if (st != NMV2_OK) return st;
            }
            for (uint32_t ai = 0u; ai < attr_cnt; ai++) {
                uint32_t fetch[2] = {
                    cabi->vfd_fetch_instr[ai],
                    cabi->vfd_fetch_step_rate[ai]
                };
                st = nmv2_pm4_emit_pkt4(stream, NMV2_REG_A6XX_VFD_FETCH_INSTR_INSTR(ai), fetch, 2u);
                if (st != NMV2_OK) return st;
                st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_VFD_DEST_CNTL_INSTR(ai),
                                       cabi->vfd_dest_cntl[ai]);
                if (st != NMV2_OK) return st;
            }
        }
        st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_VFD_CNTL_0,
                               (attr_cnt & 0x3Fu) | ((attr_cnt & 0x3Fu) << 8));
        if (st != NMV2_OK) return st;
        uint32_t sideband_cnt = ((vtx_regid != 0xFCu) ? 1u : 0u) +
                                ((inst_regid != 0xFCu) ? 1u : 0u);
        st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_PC_VS_INPUT_CNTL,
                               nmv2_a8xx_pc_vs_input_cntl(attr_cnt, sideband_cnt));
        if (st != NMV2_OK) return st;
        uint32_t vfd_sys[6] = {
            vtx_regid | (inst_regid << 8) | 0xFCFC0000u,
            0x0000FCFCu,
            0xFCFCFCFCu,
            0x000000FCu,
            0x0000FCFCu,
            (cabi->primid_loc != 255u) ? 1u : 0u
        };
        st = nmv2_pm4_emit_pkt4(stream, NMV2_REG_A6XX_VFD_CNTL_1, vfd_sys, 6u);
        if (st != NMV2_OK) return st;
    } else {
    /* 4. VS -> VPC -> PS Linkage */
    uint32_t link_regid[32] = { 0 };
    uint32_t link_mask[32]  = { 0 };
    uint32_t link_loc[32]   = { 0 };
    uint32_t link_cnt = 0u;
    uint32_t max_loc  = 0u;
    uint32_t pos_loc  = 0xFFu;
    uint32_t psize_loc = 0xFFu;

    uint32_t interp_modes[8]  = { 0 };
    uint32_t replace_modes[8] = { 0 };

    if (fs) {
        for (uint32_t fi = 0; fi < fs->input_count && fi < NMV2_MAX_IO; fi++) {
            const nmv2_ir3_io_reg_t *fin = &fs->inputs[fi];
            if (fin->sysval || fin->slot == NMV2_IR3_VARYING_SLOT_POS ||
                fin->slot == NMV2_IR3_VARYING_SLOT_PSIZ) continue;

            for (uint32_t vi = 0; vi < vs->output_count && vi < NMV2_MAX_IO; vi++) {
                const nmv2_ir3_io_reg_t *vout = &vs->outputs[vi];
                if (vout->slot == fin->slot) {
                    if (link_cnt >= 32u) break;
                    uint32_t mask = (fin->compmask & 0xFu)
                                        ? (fin->compmask & 0xFu)
                                        : (vout->compmask ? (vout->compmask & 0xFu) : 0xFu);
                    uint32_t loc = (fin->inloc < 128u) ? fin->inloc : max_loc;
                    link_regid[link_cnt] = vout->regid & 0xFFu;
                    link_mask[link_cnt]  = mask;
                    link_loc[link_cnt]   = loc;

                    uint32_t ncomp = 0u;
                    for (uint32_t b = 0; b < 4u; b++) {
                        if (mask & (1u << b)) {
                            ncomp++;
                        }
                    }
                    /* Smooth interpolation leaves interp_modes entries 0. */
                    if (loc + ncomp > max_loc) {
                        max_loc = loc + ncomp;
                    }
                    link_cnt++;
                    break;
                }
            }
        }
    }
    uint32_t non_pos_link_cnt = link_cnt;

    for (uint32_t vi = 0; vi < vs->output_count && vi < NMV2_MAX_IO; vi++) {
        const nmv2_ir3_io_reg_t *vout = &vs->outputs[vi];
        if (vout->slot == NMV2_IR3_VARYING_SLOT_POS && link_cnt < 32u) {
            pos_loc = max_loc;
            link_regid[link_cnt] = vout->regid & 0xFFu;
            link_mask[link_cnt]  = 0xFu;
            link_loc[link_cnt]   = pos_loc;
            max_loc += 4u;
            link_cnt++;
        } else if (vout->slot == NMV2_IR3_VARYING_SLOT_PSIZ && link_cnt < 32u) {
            psize_loc = max_loc;
            link_regid[link_cnt] = vout->regid & 0xFFu;
            link_mask[link_cnt]  = 0x1u;
            link_loc[link_cnt]   = psize_loc;
            max_loc += 1u;
            link_cnt++;
        }
    }

    /* Hardware requires at least 1 SP output entry */
    if (link_cnt == 0u) {
        pos_loc = 0u;
        link_regid[0] = 0u;
        link_mask[0]  = 0xFu;
        link_loc[0]   = 0u;
        max_loc       = 4u;
        link_cnt      = 1u;
    }

    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_VPC_SO_MAPPING_WPTR, 0u);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_VPC_SO_CNTL, 0u);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_PC_DGEN_SO_CNTL, 0u);
    if (st != NMV2_OK) return st;

    uint32_t interp_words = (max_loc > 0u) ? ((max_loc * 2u + 31u) / 32u) : 1u;
    if (interp_words > 8u) interp_words = 8u;
    st = nmv2_pm4_emit_pkt4(stream, NMV2_REG_A8XX_VPC_VARYING_INTERP_MODE(0), interp_modes, interp_words);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_pkt4(stream, NMV2_REG_A8XX_VPC_VARYING_REPLACE_MODE(0), replace_modes, interp_words);
    if (st != NMV2_OK) return st;

    uint32_t sp_out_cnt = (link_cnt + 1u) / 2u;
    uint32_t sp_dst_cnt = (link_cnt + 3u) / 4u;
    uint32_t sp_out[16];
    uint32_t sp_dst[8];
    memset(sp_out, 0, sizeof(sp_out));
    memset(sp_dst, 0, sizeof(sp_dst));
    for (uint32_t i = 0; i < link_cnt; i++) {
        uint32_t half_val = (link_regid[i] & 0xFFu) | ((link_mask[i] & 0xFu) << 8);
        sp_out[i / 2u] |= (half_val << ((i & 1u) * 16u));
        sp_dst[i / 4u] |= ((link_loc[i] & 0xFFu) << ((i & 3u) * 8u));
    }

    st = nmv2_pm4_emit_pkt4(stream, NMV2_REG_A6XX_SP_VS_OUTPUT_REG(0), sp_out, sp_out_cnt);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_pkt4(stream, NMV2_REG_A6XX_SP_VS_VPC_DEST_REG(0), sp_dst, sp_dst_cnt);
    if (st != NMV2_OK) return st;

    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_VPC_VS_CNTL,
                           (max_loc & 0xFFu) |
                           ((pos_loc & 0xFFu) << 8) |
                           ((psize_loc & 0xFFu) << 16));
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_VPC_VS_CLIP_CULL_CNTL, 0xFFFF00u);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_VPC_VS_SIV_CNTL, 0xFFFFFFu);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_GRAS_SU_VS_SIV_CNTL, 0u);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_SP_VS_OUTPUT_CNTL, link_cnt & 0x3Fu);
    if (st != NMV2_OK) return st;

    uint32_t nonpos_count = (fs && fs->total_in > 0u) ? fs->total_in : ((pos_loc != 0xFFu) ? pos_loc : 0u);
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_VPC_PS_CNTL,
                           (nonpos_count & 0xFFu) |
                           (0xFFu << 8) /* primidloc */ |
                           ((nonpos_count > 0u) ? (1u << 16) : 0u) |
                           (0xFFu << 24) /* viewidloc */);
    if (st != NMV2_OK) return st;
    bool use_prim_restart = (draw->indexed != 0u) &&
        (draw->primitive_type == NMV2_PRIM_TRIANGLE_STRIP ||
         draw->primitive_type == NMV2_PRIM_LINE_STRIP);
    uint32_t pc_cntl_val = use_prim_restart ? 1u : 0u; /* PRIMITIVE_RESTART bit 0 */
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_VPC_PC_CNTL, pc_cntl_val);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_PC_CNTL, pc_cntl_val);
    if (st != NMV2_OK) return st;
    if (use_prim_restart) {
        uint32_t restart_idx = (draw->index_type == 0u) ? 0xFFFFu : 0xFFFFFFFFu;
        st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_PC_RESTART_INDEX, restart_idx);
        if (st != NMV2_OK) return st;
    }
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_PC_VS_CNTL,
                           (max_loc & 0xFFu) | ((psize_loc != 0xFFu) ? (1u << 8) : 0u));
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_PC_PS_CNTL, 0u);
    if (st != NMV2_OK) return st;

    /* A8XX FS input, interpolation & local-memory transfer state (tu6_emit_fs_inputs<A8XX>) */
    uint32_t face_regid          = 0xFCu;
    uint32_t samp_id_regid       = 0xFCu;
    uint32_t smask_in_regid      = 0xFCu;
    uint32_t coord_regid         = 0xFCu;
    uint32_t zwcoord_regid       = 0xFCu;
    uint32_t shading_rate_regid  = 0xFCu;
    uint32_t ij_persp_pixel      = 0xFCu;
    uint32_t ij_persp_sample     = 0xFCu;
    uint32_t ij_persp_centroid   = 0xFCu;
    uint32_t ij_persp_center_rhw = 0xFCu;
    uint32_t ij_linear_pixel     = 0xFCu;
    uint32_t ij_linear_centroid  = 0xFCu;
    uint32_t ij_linear_sample    = 0xFCu;
    uint32_t fragcoord_mask      = 0u;
    uint32_t varmask[4]          = { 0u, 0u, 0u, 0u };

    if (fs) {
        for (uint32_t i = 0u; i < fs->input_count && i < NMV2_MAX_IO; i++) {
            const nmv2_ir3_io_reg_t *fin = &fs->inputs[i];
            if (fin->sysval) {
                uint32_t regid = fin->regid & 0xFFu;
                switch (fin->slot) {
                case NMV2_IR3_SYSVAL_FRONT_FACE:
                    face_regid = regid;
                    break;
                case NMV2_IR3_SYSVAL_SAMPLE_ID:
                    samp_id_regid = regid;
                    break;
                case NMV2_IR3_SYSVAL_SAMPLE_MASK_IN:
                    smask_in_regid = regid;
                    break;
                case NMV2_IR3_SYSVAL_FRAG_COORD:
                    coord_regid = regid;
                    if (regid != 0xFCu) {
                        fragcoord_mask |= (fin->compmask & 0xFu);
                    }
                    break;
                case NMV2_IR3_SYSVAL_FRAG_SHADING_RATE:
                    shading_rate_regid = regid;
                    break;
                case NMV2_IR3_SYSVAL_BARYCENTRIC_PERSP_PIXEL:
                    ij_persp_pixel = regid;
                    break;
                case NMV2_IR3_SYSVAL_BARYCENTRIC_PERSP_SAMPLE:
                    ij_persp_sample = regid;
                    break;
                case NMV2_IR3_SYSVAL_BARYCENTRIC_PERSP_CENTROID:
                    ij_persp_centroid = regid;
                    break;
                case NMV2_IR3_SYSVAL_BARYCENTRIC_PERSP_CENTER_RHW:
                    ij_persp_center_rhw = regid;
                    break;
                case NMV2_IR3_SYSVAL_BARYCENTRIC_LINEAR_PIXEL:
                    ij_linear_pixel = regid;
                    break;
                case NMV2_IR3_SYSVAL_BARYCENTRIC_LINEAR_CENTROID:
                    ij_linear_centroid = regid;
                    break;
                case NMV2_IR3_SYSVAL_BARYCENTRIC_LINEAR_SAMPLE:
                    ij_linear_sample = regid;
                    break;
                default:
                    break;
                }
            } else if (fin->slot != NMV2_IR3_VARYING_SLOT_POS &&
                       fin->slot != NMV2_IR3_VARYING_SLOT_PSIZ &&
                       fin->inloc < 128u) {
                uint32_t cm = fin->compmask & 0xFu;
                uint32_t last_bit = 0u;
                for (uint32_t b = 0u; b < 4u; b++) {
                    if (cm & (1u << b)) {
                        last_bit = b + 1u;
                    }
                }
                for (uint32_t j = 0u; j < last_bit; j++) {
                    uint32_t comploc = fin->inloc + j;
                    if (comploc < 128u) {
                        varmask[comploc / 32u] |= (1u << (comploc % 32u));
                    }
                }
            }
        }
        if (coord_regid != 0xFCu) {
            zwcoord_regid = (coord_regid + 2u) & 0xFFu;
        }
        for (uint32_t i = 0u; i < non_pos_link_cnt; i++) {
            uint32_t ncomp = 0u;
            for (uint32_t b = 0u; b < 4u; b++) {
                if (link_mask[i] & (1u << b)) {
                    ncomp++;
                }
            }
            for (uint32_t j = 0u; j < ncomp; j++) {
                uint32_t comploc = link_loc[i] + j;
                if (comploc < 128u) {
                    varmask[comploc / 32u] |= (1u << (comploc % 32u));
                }
            }
        }
    }

    uint32_t lm_disable[4] = { ~varmask[0], ~varmask[1], ~varmask[2], ~varmask[3] };
    st = nmv2_pm4_emit_pkt4(stream, NMV2_REG_A8XX_VPC_VARYING_LM_TRANSFER_CNTL(0), lm_disable, 4u);
    if (st != NMV2_OK) return st;

    bool any_ij_valid = (ij_persp_pixel != 0xFCu) || (ij_persp_sample != 0xFCu) ||
                        (ij_persp_centroid != 0xFCu) || (ij_persp_center_rhw != 0xFCu) ||
                        (ij_linear_pixel != 0xFCu) || (ij_linear_centroid != 0xFCu) ||
                        (ij_linear_sample != 0xFCu);
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_SP_PS_INITIAL_TEX_LOAD_CNTL,
                           nmv2_a8xx_sp_ps_initial_tex_load_cntl(
                               0u, any_ij_valid ? 0u : 1u, 0u));
    if (st != NMV2_OK) return st;

    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A7XX_SP_LB_PARAM_LIMIT, 0x7u);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_RB_LB_PARAM_LIMIT, 0x7u);
    if (st != NMV2_OK) return st;

    uint32_t prog_id[4] = {
        nmv2_a8xx_sp_reg_prog_id_0(face_regid, samp_id_regid, smask_in_regid, ij_persp_center_rhw),
        nmv2_a8xx_sp_reg_prog_id_1(ij_persp_pixel, ij_linear_pixel, ij_persp_centroid, ij_linear_centroid),
        nmv2_a8xx_sp_reg_prog_id_2(ij_persp_sample, ij_linear_sample, coord_regid, zwcoord_regid),
        nmv2_a8xx_sp_reg_prog_id_3(0xFCu, shading_rate_regid)
    };
    st = nmv2_pm4_emit_pkt4(stream, NMV2_REG_A7XX_SP_REG_PROG_ID_0, prog_id, 4u);
    if (st != NMV2_OK) return st;

    uint32_t sysval_regs = 0u;
    if (ij_persp_pixel      != 0xFCu) sysval_regs += 2u;
    if (ij_persp_sample     != 0xFCu) sysval_regs += 2u;
    if (ij_persp_centroid   != 0xFCu) sysval_regs += 2u;
    if (ij_persp_center_rhw != 0xFCu) sysval_regs += 1u;
    if (ij_linear_pixel     != 0xFCu) sysval_regs += 2u;
    if (ij_linear_centroid  != 0xFCu) sysval_regs += 2u;
    if (ij_linear_sample    != 0xFCu) sysval_regs += 2u;
    if (face_regid          != 0xFCu) sysval_regs += 1u;
    if (samp_id_regid       != 0xFCu) sysval_regs += 1u;
    if (smask_in_regid      != 0xFCu) sysval_regs += 1u;
    if (shading_rate_regid  != 0xFCu) sysval_regs += 1u;
    if (coord_regid         != 0xFCu) sysval_regs += 2u;
    if (zwcoord_regid       != 0xFCu) sysval_regs += 2u;

    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A7XX_SP_PS_CNTL_1,
                           nmv2_a8xx_sp_ps_cntl_1(sysval_regs, 1u, 1u));
    if (st != NMV2_OK) return st;

    uint32_t fs_varyings = (fs && has_varyings) ? 1u : 0u;
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_SP_PS_WAVE_CNTL,
                           nmv2_a8xx_sp_ps_wave_cntl(fs_varyings));
    if (st != NMV2_OK) return st;

    uint32_t sample_shading = (samp_id_regid != 0xFCu ||
                               ij_persp_sample != 0xFCu ||
                               ij_linear_sample != 0xFCu) ? 1u : 0u;
    uint32_t fragcoord_mode = sample_shading ? 3u : 0u;
    uint32_t faceness       = (face_regid != 0xFCu) ? 1u : 0u;
    uint32_t sampleid_en    = (samp_id_regid != 0xFCu) ? 1u : 0u;
    uint32_t samplemask_en  = (smask_in_regid != 0xFCu) ? 1u : 0u;
    uint32_t center_rhw_en  = (ij_persp_center_rhw != 0xFCu) ? 1u : 0u;
    uint32_t foveation_en   = (shading_rate_regid != 0xFCu) ? 1u : 0u;
    uint32_t ij_persp_px    = (ij_persp_pixel != 0xFCu) ? 1u : 0u;
    uint32_t ij_persp_cen   = (ij_persp_centroid != 0xFCu) ? 1u : 0u;
    uint32_t ij_persp_smp   = (ij_persp_sample != 0xFCu) ? 1u : 0u;
    uint32_t ij_lin_px      = ((ij_linear_pixel != 0xFCu) ||
                               (center_rhw_en && !sample_shading)) ? 1u : 0u;
    uint32_t ij_lin_cen     = (ij_linear_centroid != 0xFCu) ? 1u : 0u;
    uint32_t ij_lin_smp     = ((ij_linear_sample != 0xFCu) ||
                               (center_rhw_en && sample_shading)) ? 1u : 0u;

    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_GRAS_CL_INTERP_CNTL,
                           nmv2_a8xx_gras_cl_interp_cntl(
                               ij_persp_px, ij_persp_cen, ij_persp_smp,
                               ij_lin_px, ij_lin_cen, ij_lin_smp,
                               fragcoord_mask, faceness, center_rhw_en));
    if (st != NMV2_OK) return st;

    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_RB_INTERP_CNTL,
                           nmv2_a8xx_rb_interp_cntl(
                               ij_persp_px, ij_persp_cen, ij_persp_smp,
                               ij_lin_px, ij_lin_cen, ij_lin_smp,
                               fragcoord_mask, fs_varyings));
    if (st != NMV2_OK) return st;

    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_RB_PS_INPUT_CNTL,
                           nmv2_a8xx_rb_ps_input_cntl(
                               samplemask_en, 0u, faceness, sampleid_en,
                               fragcoord_mode, center_rhw_en, foveation_en));
    if (st != NMV2_OK) return st;

    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_RB_PS_SAMPLEFREQ_CNTL, sample_shading);
    if (st != NMV2_OK) return st;

    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_GRAS_LRZ_PS_INPUT_CNTL,
                           nmv2_a8xx_gras_lrz_ps_input_cntl(sampleid_en, fragcoord_mode));
    if (st != NMV2_OK) return st;

    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_GRAS_LRZ_PS_SAMPLEFREQ_CNTL, sample_shading);
    if (st != NMV2_OK) return st;

    /* Fragment shader outputs */
    uint32_t frag_out_regids[8];
    for (uint32_t i = 0; i < 8u; i++) frag_out_regids[i] = 0xFCu;
    uint32_t out_count = 0u;
    uint32_t posz_regid = 0xFCu;
    uint32_t render_components = 0u;

    if (fs) {
        for (uint32_t i = 0; i < fs->output_count && i < NMV2_MAX_IO; i++) {
            const nmv2_ir3_io_reg_t *fout = &fs->outputs[i];
            if (fout->slot == NMV2_IR3_FRAG_RESULT_DEPTH) {
                posz_regid = fout->regid & 0xFFu;
            } else if (fout->slot == NMV2_IR3_FRAG_RESULT_COLOR) {
                frag_out_regids[0] = (fout->regid & 0xFFu) |
                                     (fout->half_precision ? (1u << 8) : 0u);
                render_components |= 0xFu;
                if (out_count < 1u) out_count = 1u;
            } else if (fout->slot >= NMV2_IR3_FRAG_RESULT_DATA0 &&
                       fout->slot < NMV2_IR3_FRAG_RESULT_DATA0 + NMV2_MAX_COLOR_RTS) {
                uint32_t rt = fout->slot - NMV2_IR3_FRAG_RESULT_DATA0;
                frag_out_regids[rt] = (fout->regid & 0xFFu) |
                                      (fout->half_precision ? (1u << 8) : 0u);
                render_components |= (0xFu << (rt * 4u));
                if (rt + 1u > out_count) out_count = rt + 1u;
            }
        }
    }
    if (out_count == 0u && fs) {
        out_count = 1u;
        frag_out_regids[0] = 0u;
        render_components = 0xFu;
    }

    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_SP_PS_OUTPUT_CNTL,
                           (posz_regid << 8) | (0xFCu << 16) | (0xFCu << 24));
    if (st != NMV2_OK) return st;
    if (out_count > 0u) {
        st = nmv2_pm4_emit_pkt4(stream, NMV2_REG_A6XX_SP_PS_OUTPUT_REG(0), frag_out_regids, out_count);
        if (st != NMV2_OK) return st;
    }
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_SP_PS_OUTPUT_MASK, render_components);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A7XX_SP_PS_OUTPUT_CONST_CNTL, 0u);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A7XX_SP_PS_OUTPUT_CONST_MASK, 0u);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_RB_PS_OUTPUT_CNTL,
                           (posz_regid != 0xFCu)
                               ? NMV2_A6XX_RB_PS_OUTPUT_CNTL_FRAG_WRITES_Z
                               : 0u);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_RB_PS_OUTPUT_MASK, render_components);
    if (st != NMV2_OK) return st;

    /* 5. VFD sysvals (vertex_id / instance_id) + generic vertex attributes */
    uint32_t vtx_regid  = 0xFCu;
    uint32_t inst_regid = 0xFCu;
    uint32_t attr_cnt   = 0u;

    for (uint32_t i = 0; i < vs->input_count && i < NMV2_MAX_IO; i++) {
        const nmv2_ir3_io_reg_t *vin = &vs->inputs[i];
        if (vin->sysval) {
            if (vin->slot == NMV2_IR3_SYSVAL_VERTEX_ID ||
                vin->slot == NMV2_IR3_SYSVAL_VERTEX_ID_ZERO_BASE) {
                vtx_regid = vin->regid & 0xFFu;
            } else if (vin->slot == NMV2_IR3_SYSVAL_INSTANCE_ID ||
                       vin->slot == NMV2_IR3_SYSVAL_INSTANCE_INDEX) {
                inst_regid = vin->regid & 0xFFu;
            }
        } else {
            uint32_t vb_slot = (vin->slot >= NMV2_IR3_VERT_ATTRIB_GENERIC0)
                                   ? (vin->slot - NMV2_IR3_VERT_ATTRIB_GENERIC0)
                                   : vin->slot;
            if (vb_slot < NMV2_MAX_STAGE_BUFFERS &&
                (draw->vs_buffer_mask & (1u << vb_slot)) &&
                draw->vs_buffers[vb_slot].iova != 0u) {
                const nmv2_bound_buffer_t *vb = &draw->vs_buffers[vb_slot];
                uint32_t vb_stride = (vb->flags != 0u) ? (vb->flags & 0xFFFFu) : 16u;
                uint32_t vb_regs[4] = {
                    (uint32_t)(vb->iova & 0xFFFFFFFFu),
                    (uint32_t)(vb->iova >> 32),
                    (uint32_t)(vb->size & 0xFFFFFFFFu),
                    vb_stride
                };
                st = nmv2_pm4_emit_pkt4(stream, NMV2_REG_A6XX_VFD_VERTEX_BUFFER_BASE(vb_slot),
                                        vb_regs, 4u);
                if (st != NMV2_OK) return st;

                uint32_t fetch[2] = {
                    (vb_slot & 0x1Fu) |
                    (((uint32_t)NMV2_FMT6_32_32_32_32_FLOAT & 0xFFu) << 20) |
                    (1u << 30) | (1u << 31),
                    0u
                };
                st = nmv2_pm4_emit_pkt4(stream, NMV2_REG_A6XX_VFD_FETCH_INSTR_INSTR(attr_cnt),
                                        fetch, 2u);
                if (st != NMV2_OK) return st;
                st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_VFD_DEST_CNTL_INSTR(attr_cnt),
                                       (vin->compmask ? (vin->compmask & 0xFu) : 0xFu) |
                                       ((vin->regid & 0xFFu) << 4));
                if (st != NMV2_OK) return st;
                attr_cnt++;
            }
        }
    }

    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_VFD_CNTL_0,
                           (attr_cnt & 0x3Fu) | ((attr_cnt & 0x3Fu) << 8));
    if (st != NMV2_OK) return st;
    uint32_t sideband_cnt = ((vtx_regid != 0xFCu) ? 1u : 0u) +
                            ((inst_regid != 0xFCu) ? 1u : 0u);
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_PC_VS_INPUT_CNTL,
                           nmv2_a8xx_pc_vs_input_cntl(attr_cnt, sideband_cnt));
    if (st != NMV2_OK) return st;
    uint32_t vfd_sys[6] = {
        (vtx_regid & 0xFFu) | ((inst_regid & 0xFFu) << 8) | 0xFCFC0000u,
        0x0000FCFCu,
        0xFCFCFCFCu,
        0x000000FCu,
        0x0000FCFCu,
        0u
    };
    st = nmv2_pm4_emit_pkt4(stream, NMV2_REG_A6XX_VFD_CNTL_1, vfd_sys, 6u);
    if (st != NMV2_OK) return st;
    }
    uint32_t vtx_offset = draw->indexed ? (uint32_t)draw->base_vertex : draw->vertex_start;
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_VFD_INDEX_OFFSET, vtx_offset);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_VFD_INSTANCE_START_OFFSET, draw->base_instance);
    if (st != NMV2_OK) return st;

    if (cabi && cabi->ib1_draw_breadcrumb != 0u) {
        uint32_t tag = cabi->ib1_draw_breadcrumb;
        st = nmv2_pm4_emit_pkt7(stream, NMV2_CP_NOP, &tag, 1u);
        if (st != NMV2_OK) return st;
    }
    /* 6. Draw call trigger (direct CP_DRAW_INDX_OFFSET or indirect CP_DRAW_INDIRECT_MULTI / CP_DRAW[_INDX]_INDIRECT) */
    const bool use_ind_multi = draw->is_indirect &&
                               indirect_multi_enabled() &&
                               draw->vs &&
                               draw->vs->driver_params_words > 0u &&
                               draw->vs->driver_params_vec4_offset < 512u;
    if (draw->is_indirect) {
        uint64_t ind_va = draw->indirect_iova + draw->indirect_offset;
        uint32_t draw_cnt = (draw->indirect_draw_count > 0u) ? draw->indirect_draw_count : 1u;
        if (draw->indexed) {
            enum nmv2_a4xx_index_size isz = (draw->index_type == 0u)
                                                ? NMV2_INDEX4_SIZE_16_BIT
                                                : NMV2_INDEX4_SIZE_32_BIT;
            uint32_t elem_sz = (draw->index_type == 0u) ? 2u : 4u;
            uint64_t ib_va = draw->index_bo->iova + draw->index_offset;
            uint32_t max_indices = 0xFFFFFFFFu;
            if (draw->index_bo->size > draw->index_offset) {
                uint64_t avail_elems = (draw->index_bo->size - draw->index_offset) / elem_sz;
                max_indices = (avail_elems > 0xFFFFFFFFULL) ? 0xFFFFFFFFu : (uint32_t)avail_elems;
            }
            uint32_t dc0 = nmv2_a8xx_drawcall_0(di_prim, NMV2_DI_SRC_SEL_DMA, NMV2_IGNORE_VISIBILITY, isz);
            if (use_ind_multi) {
                uint32_t stride = (draw->indirect_stride >= 20u) ? draw->indirect_stride : 20u;
                uint32_t w1 = 4u /* INDIRECT_OP_INDEXED */ |
                              ((draw->vs->driver_params_vec4_offset & 0x1FFu) << 8u);
                uint32_t pkt[9] = {
                    dc0,
                    w1,
                    draw_cnt,
                    (uint32_t)(ib_va & 0xFFFFFFFFu),
                    (uint32_t)(ib_va >> 32),
                    max_indices,
                    (uint32_t)(ind_va & 0xFFFFFFFFu),
                    (uint32_t)(ind_va >> 32),
                    stride
                };
                return nmv2_pm4_emit_pkt7(stream, NMV2_CP_DRAW_INDIRECT_MULTI, pkt, 9u);
            }
            uint32_t pkt[6] = {
                dc0,
                (uint32_t)(ib_va & 0xFFFFFFFFu),
                (uint32_t)(ib_va >> 32),
                max_indices,
                (uint32_t)(ind_va & 0xFFFFFFFFu),
                (uint32_t)(ind_va >> 32)
            };
            return nmv2_pm4_emit_pkt7(stream, NMV2_CP_DRAW_INDX_INDIRECT, pkt, 6u);
        } else {
            uint32_t dc0 = nmv2_a8xx_drawcall_0(di_prim, NMV2_DI_SRC_SEL_AUTO_INDEX,
                                                NMV2_IGNORE_VISIBILITY, NMV2_INDEX4_SIZE_32_BIT);
            if (use_ind_multi) {
                uint32_t stride = (draw->indirect_stride >= 16u) ? draw->indirect_stride : 16u;
                uint32_t w1 = 2u /* INDIRECT_OP_NORMAL */ |
                              ((draw->vs->driver_params_vec4_offset & 0x1FFu) << 8u);
                uint32_t pkt[6] = {
                    dc0,
                    w1,
                    draw_cnt,
                    (uint32_t)(ind_va & 0xFFFFFFFFu),
                    (uint32_t)(ind_va >> 32),
                    stride
                };
                return nmv2_pm4_emit_pkt7(stream, NMV2_CP_DRAW_INDIRECT_MULTI, pkt, 6u);
            }
            uint32_t pkt[3] = {
                dc0,
                (uint32_t)(ind_va & 0xFFFFFFFFu),
                (uint32_t)(ind_va >> 32)
            };
            return nmv2_pm4_emit_pkt7(stream, NMV2_CP_DRAW_INDIRECT, pkt, 3u);
        }
    } else if (draw->indexed) {
        enum nmv2_a4xx_index_size isz = (draw->index_type == 0u)
                                            ? NMV2_INDEX4_SIZE_16_BIT
                                            : NMV2_INDEX4_SIZE_32_BIT;
        uint32_t elem_sz = (draw->index_type == 0u) ? 2u : 4u;
        uint64_t ib_va = draw->index_bo->iova + draw->index_offset;
        uint32_t max_indices = draw->vertex_count + draw->vertex_start;
        if (draw->index_bo->size > draw->index_offset) {
            uint64_t avail_elems = (draw->index_bo->size - draw->index_offset) / elem_sz;
            max_indices = (avail_elems > 0xFFFFFFFFULL) ? 0xFFFFFFFFu : (uint32_t)avail_elems;
        }
        uint32_t dc0 = nmv2_a8xx_drawcall_0(di_prim, NMV2_DI_SRC_SEL_DMA, NMV2_IGNORE_VISIBILITY, isz);
        /* G-P1-1 (A830 ~32,768 degenerate-triangle GMEM hang workaround): in VISIBILITY_OVERRIDE=1
         * GMEM mode, chunk indexed TriangleList draws > 65,535 indices into 49,152-index (16,384-tri) slices. */
        if (cabi && cabi->rp_use_gmem != 0u &&
            draw->primitive_type == NMV2_PRIM_TRIANGLE &&
            draw->vertex_count > 65535u) {
            uint32_t done = 0u;
            while (done < draw->vertex_count) {
                uint32_t chunk = draw->vertex_count - done;
                if (chunk > 49152u) chunk = 49152u;
                uint32_t pkt[7] = {
                    dc0,
                    draw->instance_count,
                    chunk,
                    draw->vertex_start + done,
                    (uint32_t)(ib_va & 0xFFFFFFFFu),
                    (uint32_t)(ib_va >> 32),
                    max_indices
                };
                st = nmv2_pm4_emit_pkt7(stream, NMV2_CP_DRAW_INDX_OFFSET, pkt, 7u);
                if (st != NMV2_OK) return st;
                done += chunk;
            }
            return NMV2_OK;
        }
        uint32_t pkt[7] = {
            dc0,
            draw->instance_count,
            draw->vertex_count,
            draw->vertex_start,
            (uint32_t)(ib_va & 0xFFFFFFFFu),
            (uint32_t)(ib_va >> 32),
            max_indices
        };
        return nmv2_pm4_emit_pkt7(stream, NMV2_CP_DRAW_INDX_OFFSET, pkt, 7u);
    } else {
        uint32_t dc0 = nmv2_a8xx_drawcall_0(di_prim, NMV2_DI_SRC_SEL_AUTO_INDEX,
                                            NMV2_IGNORE_VISIBILITY, NMV2_INDEX4_SIZE_32_BIT);
        if (cabi && cabi->rp_use_gmem != 0u &&
            draw->primitive_type == NMV2_PRIM_TRIANGLE &&
            draw->vertex_count > 65535u) {
            uint32_t done = 0u;
            while (done < draw->vertex_count) {
                uint32_t chunk = draw->vertex_count - done;
                if (chunk > 49152u) chunk = 49152u;
                uint32_t cur_vstart = draw->vertex_start + done;
                st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_VFD_INDEX_OFFSET, cur_vstart);
                if (st != NMV2_OK) return st;
                if (draw->vs && draw->vs->driver_params_words > 0u) {
                    uint32_t dp_vec4 = (draw->vs->driver_params_words + 3u) / 4u;
                    if (dp_vec4 <= 4u) {
                        uint32_t dp[16];
                        memset(dp, 0, sizeof(dp));
                        dp[0] = cur_vstart;
                        dp[1] = draw->base_instance;
                        if (dp_vec4 >= 2u) {
                            dp[4] = f32_bits((float)(draw->viewport.width * 0.5));
                            dp[5] = f32_bits((float)(draw->viewport.height * 0.5));
                            dp[6] = f32_bits((float)draw->viewport.origin_x);
                            dp[7] = f32_bits((float)draw->viewport.origin_y);
                        }
                        st = emit_const_load_direct(stream, NMV2_STAGE_VERTEX,
                                                    draw->vs->driver_params_vec4_offset, dp_vec4, dp);
                        if (st != NMV2_OK) return st;
                    }
                }
                uint32_t pkt[3] = {
                    dc0,
                    draw->instance_count,
                    chunk
                };
                st = nmv2_pm4_emit_pkt7(stream, NMV2_CP_DRAW_INDX_OFFSET, pkt, 3u);
                if (st != NMV2_OK) return st;
                done += chunk;
            }
            return NMV2_OK;
        }
        uint32_t pkt[3] = {
            dc0,
            draw->instance_count,
            draw->vertex_count
        };
        return nmv2_pm4_emit_pkt7(stream, NMV2_CP_DRAW_INDX_OFFSET, pkt, 3u);
    }
}
nmv2_status_t nmv2_pm4_emit_draw(nmv2_pm4_stream_t *stream, const nmv2_draw_desc_t *draw) {
    return nmv2_pm4_emit_draw_with_cabi_state(stream, draw, NULL);
}

nmv2_status_t nmv2_pm4_emit_compute_dispatch(nmv2_pm4_stream_t *stream,
                                             const nmv2_compute_dispatch_desc_t *disp) {
    if (!stream || !disp || !disp->cs) {
        return NMV2_ERR_INVALID_ARG;
    }
    const nmv2_ir3_shader_t *cs = disp->cs;
    if (cs->stage != NMV2_STAGE_COMPUTE) {
        return NMV2_ERR_INVALID_ARG;
    }
    if (!chip_id_supported(cs->chip_id)) {
        return NMV2_ERR_UNSUPPORTED;
    }
    if (disp->cs_iova == 0u ||
        (disp->cs_iova & (NMV2_A830_SHADER_IOVA_ALIGN - 1u)) != 0u) {
        return NMV2_ERR_INVALID_ARG;
    }
    if (disp->is_indirect) {
        if (disp->indirect_iova == 0u ||
            disp->indirect_iova > UINT64_MAX - disp->indirect_offset ||
            ((disp->indirect_iova + disp->indirect_offset) & 3ULL) != 0ULL) {
            return NMV2_ERR_INVALID_ARG;
        }
    } else {
        if (disp->threadgroups[0] == 0u || disp->threadgroups[1] == 0u || disp->threadgroups[2] == 0u) {
            return NMV2_ERR_INVALID_ARG;
        }
    }
    if (disp->threads_per_tg[0] == 0u || disp->threads_per_tg[1] == 0u || disp->threads_per_tg[2] == 0u) {
        return NMV2_ERR_INVALID_ARG;
    }
    if (disp->threads_per_tg[0] > NMV2_A830_CS_MAX_THREADS_PER_TG ||
        disp->threads_per_tg[1] > NMV2_A830_CS_MAX_THREADS_PER_TG ||
        disp->threads_per_tg[2] > NMV2_A830_CS_MAX_THREADS_PER_TG) {
        return NMV2_ERR_INVALID_ARG;
    }
    uint64_t total_tg_threads = (uint64_t)disp->threads_per_tg[0] *
                                (uint64_t)disp->threads_per_tg[1] *
                                (uint64_t)disp->threads_per_tg[2];
    if (total_tg_threads > NMV2_A830_CS_MAX_THREADS_PER_TG) {
        return NMV2_ERR_INVALID_ARG;
    }

    uint32_t eff_tg_mem = disp->threadgroup_mem_bytes;
    if (cs->shared_mem_bytes > eff_tg_mem) {
        eff_tg_mem = cs->shared_mem_bytes;
    }
    if (eff_tg_mem > NMV2_A830_CS_SHARED_MEM_MAX) {
        return NMV2_ERR_INVALID_ARG;
    }

    nmv2_status_t st;

    /* 1. Optional pre-dispatch memory barrier */
    if (disp->memory_barrier_mask != 0u) {
        st = emit_event7(stream, NMV2_EV_CACHE_CLEAN);
        if (st != NMV2_OK) return st;
        st = emit_event7(stream, NMV2_EV_CACHE_INVALIDATE7);
        if (st != NMV2_OK) return st;
        st = nmv2_pm4_emit_pkt7(stream, NMV2_CP_WAIT_MEM_WRITES, NULL, 0u);
        if (st != NMV2_OK) return st;
        st = nmv2_pm4_emit_pkt7(stream, NMV2_CP_WAIT_FOR_IDLE, NULL, 0u);
        if (st != NMV2_OK) return st;
    }

    /* 2. Switch pipeline marker to RM6_COMPUTE */
    st = emit_marker(stream, NMV2_RM6_COMPUTE, false);
    if (st != NMV2_OK) return st;

    /* 3. Compute texture/sampler/non-bindless UAV counts */
    uint32_t cs_ntex = 0u;
    uint32_t cs_nsamp = 0u;
    for (uint32_t i = 0; i < NMV2_MAX_STAGE_TEXTURES; i++) {
        if (disp->texture_mask & (1u << i)) cs_ntex = i + 1u;
    }
    for (uint32_t i = 0; i < NMV2_MAX_STAGE_SAMPLERS; i++) {
        if (disp->sampler_mask & (1u << i)) cs_nsamp = i + 1u;
    }

    uint32_t ubo_used_mask = 0u;
    for (uint32_t i = 0; i < cs->ubo_range_count && i < NMV2_MAX_UBO_RANGES; i++) {
        if (cs->ubo_ranges[i].binding < 32u) {
            ubo_used_mask |= (1u << cs->ubo_ranges[i].binding);
        }
    }
    uint32_t uav_slots[NMV2_MAX_STAGE_BUFFERS];
    uint32_t cs_nuav = 0u;
    if (!cs->uses_bindless && cs->num_ssbos > 0u) {
        for (uint32_t i = 0; i < NMV2_MAX_STAGE_BUFFERS; i++) {
            if ((disp->buffer_mask & (1u << i)) &&
                !(ubo_used_mask & (1u << i)) &&
                disp->buffers[i].iova != 0u) {
                uav_slots[cs_nuav++] = i;
            }
        }
    }

    /* 4. SP_CS_* Compute State Registers */
    uint32_t cs_half_fp = (cs->max_half_reg >= 0) ? (uint32_t)(cs->max_half_reg + 1) : 0u;
    uint32_t cs_full_fp = (cs->max_full_reg >= 0) ? (uint32_t)(cs->max_full_reg + 1) : 0u;
    uint32_t cs_instrlen = cs->instrlen ? cs->instrlen : ((cs->code_dwords + 31u) / 32u);
    if (cs_instrlen == 0u) cs_instrlen = 1u;

    uint32_t shared_chunks = (eff_tg_mem > 2048u) ? ((eff_tg_mem - 1u) / 1024u) : 1u;
    enum nmv2_a6xx_const_ram_mode cram_mode =
        (cs->constlen_vec4 > 256u) ? NMV2_CONSTLEN_512 :
        (cs->constlen_vec4 > 192u) ? NMV2_CONSTLEN_256 :
        (cs->constlen_vec4 > 128u) ? NMV2_CONSTLEN_192 : NMV2_CONSTLEN_128;

    uint32_t thrsz_cs = 1u; /* THREAD128 mandatory on A830 (!supports_double_threadsize), Mesa tu_shader.cc:2312,2495 */
    uint32_t wgid_reg = find_sysval_regid(cs, NMV2_IR3_SYSVAL_WORKGROUP_ID);
    uint32_t lid_reg = find_sysval_regid(cs, NMV2_IR3_SYSVAL_LOCAL_INVOCATION_ID);
    uint32_t lin_lid_reg = find_sysval_regid(cs, NMV2_IR3_SYSVAL_LOCAL_INVOCATION_INDEX);
    uint32_t tile_h = (disp->threads_per_tg[1] % 8u == 0u) ? 3u :
                      (disp->threads_per_tg[1] % 4u == 0u) ? 5u :
                      (disp->threads_per_tg[1] % 2u == 0u) ? 9u : 17u;

    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_SP_UPDATE_CNTL,
                           NMV2_A8XX_SP_UPDATE_CNTL_CS_STATE);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A7XX_SP_CS_CONST_CONFIG,
                           nmv2_a8xx_sp_const_config(cs->constlen_vec4, 1u));
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_SP_CS_CONFIG,
                           nmv2_a8xx_sp_xs_config(1u, cs_ntex, cs_nsamp, cs_nuav,
                                                  cs->uses_bindless ? 0xFu : 0u));
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_SP_PS_WAVE_CNTL, 0u);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_SP_CS_HYSTERESIS, 0u);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A7XX_SP_CS_VGS_CNTL, 0u);
    if (st != NMV2_OK) return st;

    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_SP_CS_CNTL_0,
                           nmv2_a8xx_sp_cs_cntl_0(cs_half_fp, cs_full_fp,
                                                  shader_branchstack_hw(cs), thrsz_cs, 0u,
                                                  cs->early_preamble ? 1u : 0u,
                                                  cs->merged_regs ? 1u : 0u));
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_SP_CS_CNTL_1,
                           nmv2_a8xx_sp_cs_cntl_1(shared_chunks, cram_mode, 0u));
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_SP_CS_INSTR_SIZE, cs_instrlen);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_SP_CS_PROGRAM_COUNTER_OFFSET, 0u);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg64(stream, NMV2_REG_A6XX_SP_CS_BASE, disp->cs_iova);
    if (st != NMV2_OK) return st;

    /* Stage C C.5: scratch_iova=0 until the metal_spi grow-only pool is wired
     * (204); emit_stage_pvtmem then zero-disables, preserving prior behavior.
     * CS is the only stage where pvtmem_per_wave is honored (PERWAVEMEMLAYOUT). */
    st = emit_stage_pvtmem(stream,
                           NMV2_REG_A6XX_SP_CS_PVT_MEM_PARAM,
                           NMV2_REG_A6XX_SP_CS_PVT_MEM_BASE,
                           NMV2_REG_A6XX_SP_CS_PVT_MEM_SIZE,
                           NMV2_REG_A6XX_SP_CS_PVT_MEM_STACK_OFFSET,
                           cs->pvtmem_size, cs->pvtmem_per_wave,
                           NMV2_STAGE_COMPUTE, 0ULL);
    if (st != NMV2_OK) return st;

    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_SP_CS_WIE_CNTL_0,
                           nmv2_a8xx_sp_cs_wie_cntl_0(wgid_reg, 0xFCu, 0xFCu, lid_reg));
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A7XX_SP_CS_WIE_CNTL_1,
                           nmv2_a8xx_sp_cs_wie_cntl_1(lin_lid_reg, thrsz_cs, 0u,
                                                      NMV2_WORKITEMRASTORDER_TILED));
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A7XX_SP_CS_WGE_CNTL,
                           nmv2_a8xx_sp_cs_wge_cntl(lin_lid_reg, thrsz_cs, 1u, 4u, tile_h));
    if (st != NMV2_OK) return st;

    uint32_t ndrange[7] = {
        nmv2_a8xx_sp_cs_ndrange_0(3u,
                                  disp->threads_per_tg[0] - 1u,
                                  disp->threads_per_tg[1] - 1u,
                                  disp->threads_per_tg[2] - 1u),
        disp->threads_per_tg[0] * disp->threadgroups[0],
        0u,
        disp->threads_per_tg[1] * disp->threadgroups[1],
        0u,
        disp->threads_per_tg[2] * disp->threadgroups[2],
        0u
    };
    st = nmv2_pm4_emit_pkt4(stream, NMV2_REG_A7XX_SP_CS_NDRANGE_0, ndrange, 7u);
    if (st != NMV2_OK) return st;

    uint32_t kgroup[4] = {
        disp->threadgroups[0],
        disp->threadgroups[1],
        disp->threadgroups[2],
        nmv2_a8xx_sp_cs_ndrange_7(disp->threads_per_tg[0] - 1u,
                                  disp->threads_per_tg[1] - 1u,
                                  disp->threads_per_tg[2] - 1u)
    };
    st = nmv2_pm4_emit_pkt4(stream, NMV2_REG_A7XX_SP_CS_KERNEL_GROUP_X, kgroup, 4u);
    if (st != NMV2_OK) return st;

    /* 5. UBOs / Immediates / CS Driver Params */
    st = emit_shader_const_ranges(stream, cs, disp->buffers, disp->buffer_mask, NULL, disp);
    if (st != NMV2_OK) return st;

    /* 6. Compute Textures / Samplers & Non-Bindless UAVs */
    uint32_t desc_used_bytes = 0u;
    if (cs_ntex > 0u || cs_nsamp > 0u) {
        st = emit_stage_tex_samp(stream, NMV2_STAGE_COMPUTE,
                                 disp->textures, disp->texture_mask,
                                 disp->samplers, disp->sampler_mask,
                                 disp->descriptor_bo_iova, disp->descriptor_bo_cpu,
                                 disp->descriptor_bo_size,
                                 NULL, NULL, &desc_used_bytes);
        if (st != NMV2_OK) return st;
    } else {
        st = nmv2_pm4_emit_reg64(stream, NMV2_REG_A6XX_SP_CS_SAMPLER_BASE, 0u);
        if (st != NMV2_OK) return st;
        st = nmv2_pm4_emit_reg64(stream, NMV2_REG_A6XX_SP_CS_TEXMEMOBJ_BASE, 0u);
        if (st != NMV2_OK) return st;
        st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_SP_CS_TSIZE, 0u);
        if (st != NMV2_OK) return st;
    }

    if (cs_nuav > 0u) {
        uint32_t uav_dwords[NMV2_MAX_STAGE_BUFFERS * NMV2_A830_TEX_DESC_DWORDS];
        for (uint32_t i = 0; i < cs_nuav; i++) {
            const nmv2_bound_buffer_t *ub = &disp->buffers[uav_slots[i]];
            pack_buffer_uav_desc_a830(ub->iova, ub->size,
                                      &uav_dwords[i * NMV2_A830_TEX_DESC_DWORDS]);
        }
        uint32_t uav_bytes = cs_nuav * NMV2_A830_TEX_DESC_DWORDS * 4u;
        if (disp->descriptor_bo_iova != 0u && disp->descriptor_bo_cpu != NULL) {
            if ((disp->descriptor_bo_iova & 0x3FULL) != 0u ||
                desc_used_bytes > disp->descriptor_bo_size ||
                uav_bytes > disp->descriptor_bo_size - desc_used_bytes) {
                return NMV2_ERR_CAPACITY;
            }
            uint64_t uav_va = disp->descriptor_bo_iova + desc_used_bytes;
            memcpy((uint8_t *)disp->descriptor_bo_cpu + desc_used_bytes, uav_dwords, uav_bytes);
            st = nmv2_pm4_emit_reg64(stream, NMV2_REG_A7XX_SP_CS_UAV_BASE, uav_va);
            if (st != NMV2_OK) return st;
            st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_SP_CS_USIZE, cs_nuav & 0x7Fu);
            if (st != NMV2_OK) return st;
        } else {
            st = nmv2_pm4_emit_reg64(stream, NMV2_REG_A7XX_SP_CS_UAV_BASE, 0u);
            if (st != NMV2_OK) return st;
            st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_SP_CS_USIZE, cs_nuav & 0x7Fu);
            if (st != NMV2_OK) return st;
            uint32_t uav_dw_cnt = cs_nuav * NMV2_A830_TEX_DESC_DWORDS;
            uint32_t pkt[3u + NMV2_MAX_STAGE_BUFFERS * NMV2_A830_TEX_DESC_DWORDS];
            pkt[0] = nmv2_a8xx_load_state6_0(0u, NMV2_ST6_UAV, NMV2_SS6_DIRECT,
                                             NMV2_SB6_CS_SHADER, cs_nuav);
            pkt[1] = 0u;
            pkt[2] = 0u;
            memcpy(&pkt[3], uav_dwords, (size_t)uav_dw_cnt * sizeof(uint32_t));
            st = nmv2_pm4_emit_pkt7(stream, NMV2_CP_LOAD_STATE6_FRAG, pkt, 3u + uav_dw_cnt);
            if (st != NMV2_OK) return st;
        }
    } else {
        st = nmv2_pm4_emit_reg64(stream, NMV2_REG_A7XX_SP_CS_UAV_BASE, 0u);
        if (st != NMV2_OK) return st;
        st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_SP_CS_USIZE, 0u);
        if (st != NMV2_OK) return st;
    }

    /* 7. Dispatch CS threadgroups (direct CP_EXEC_CS or indirect CP_EXEC_CS_INDIRECT) */
    if (disp->is_indirect) {
        uint64_t ind_va = disp->indirect_iova + disp->indirect_offset;
        uint32_t exec_pkt[4] = {
            0u,
            (uint32_t)(ind_va & 0xFFFFFFFFu),
            (uint32_t)(ind_va >> 32),
            nmv2_a8xx_cp_exec_cs_indirect_3(disp->threads_per_tg[0] - 1u,
                                            disp->threads_per_tg[1] - 1u,
                                            disp->threads_per_tg[2] - 1u)
        };
        st = nmv2_pm4_emit_pkt7(stream, NMV2_CP_EXEC_CS_INDIRECT, exec_pkt, 4u);
    } else {
        uint32_t exec_pkt[4] = {
            0u,
            disp->threadgroups[0],
            disp->threadgroups[1],
            disp->threadgroups[2]
        };
        st = nmv2_pm4_emit_pkt7(stream, NMV2_CP_EXEC_CS, exec_pkt, 4u);
    }
    if (st != NMV2_OK) return st;

    /* 8. Post-dispatch coherence barrier */
    st = emit_event7(stream, NMV2_EV_CACHE_CLEAN);
    if (st != NMV2_OK) return st;
    st = emit_event7(stream, NMV2_EV_CACHE_INVALIDATE7);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_pkt7(stream, NMV2_CP_WAIT_MEM_WRITES, NULL, 0u);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_pkt7(stream, NMV2_CP_WAIT_FOR_IDLE, NULL, 0u);
    if (st != NMV2_OK) return st;
    return nmv2_pm4_emit_pkt7(stream, NMV2_CP_WAIT_FOR_ME, NULL, 0u);
}
