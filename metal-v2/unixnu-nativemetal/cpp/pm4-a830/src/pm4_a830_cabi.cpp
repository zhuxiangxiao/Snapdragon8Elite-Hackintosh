/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Adreno 830 (Gen8, 0x44050001) C ABI bridge at the command_batch.h / pm4_a740_cabi.h seam.
 * Wraps W2's verified docs/native-metal-v2/pm4_a830/src/nmv2_pm4_encoder.c while enforcing
 * all Gen8 silicon invariants:
 *   - Explicit SP_GFX_BINDLESS_INVALIDATE (0xAB08) & SP_CS_BINDLESS_INVALIDATE (0xA9C0)
 *   - SP_{GFX,CS}_BINDLESS_BASE desc_size = 3 (64B)
 *   - sysmem_vpc_pos_buf_size = 65536 (PC_POS_BUF_GMEM_SIZE 0x9B17)
 *   - LRZ disabled (nolrz) & Concurrent Binning disabled (nocb) for Stages A-B
 *   - Scanout IOSurfaces forced TILE6_LINEAR; GpuPrivate RTs allow uncompressed TILE6_3
 *   - Zero a6xx/a7xx register header includes
 */

#include "pm4_a830/pm4_a830_cabi.h"
#include "pm4_a830/descriptors_a830.h"
#include "pm4_a830/gmem_a830.h"
#include "pm4_a830/layout_a830.h"
#include "pm4_a830/pm4_a830_regs_ext.h"

#define NMV2_PM4_NO_ADRENO_ALIASES 1
#include "nmv2_contract.h"
#include "nmv2_a830_regs.h"
#include "nmv2_pm4_a830.h"
#include "nmv2_pvtmem.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <vector>

namespace {

constexpr uint32_t kDefaultMaxDwordsPerIb = 16384u;
constexpr uint32_t kDefaultMaxBosPerIb    = 120u;
constexpr uint32_t kDefaultMaxRelocsPerIb = 1024u;

/* fix15a 变更1 (A4 + B3a): `4 Carbon` reverted both `fix14` defaults - Case B (2 MiB off, WFI on)
 * stayed at GB7 10205, and dropping the pure-UAV `CP_WAIT_FOR_IDLE` / forcing `1x` depth-stencil to
 * SYSMEM cost WindowServer 120 Hz (33 FPS stalls, `-15%` GB7, BO requests 88 -> 549, Transient miss
 * 38 -> 112). Both behaviours are now fix13-by-default and strictly opt-in. The tables are pure
 * functions of the raw env values so the host suite can pin default / explicit / conflict. */
bool nmv2_env_switch_on(const char *v) { return v != nullptr && v[0] != '\0' && v[0] != '0'; }

bool nmv2_barrier_wfi_kept_from_env(const char *keep, const char *drop) {
    if (nmv2_env_switch_on(keep)) return true;    /* explicit KEEP always wins */
    if (nmv2_env_switch_on(drop)) return false;   /* the fix14 behaviour, opt-in only */
    return true;                                  /* fix15a default: emit WFI (fix13 parity) */
}

bool nmv2_force_1x_ds_sysmem_from_env(const char *force) { return nmv2_env_switch_on(force); }

int g_barrierWfiKept = -1;   /* -1 = unresolved */
int g_force1xDsSysmem = -1;

bool barrier_wfi_kept(void) {
    if (g_barrierWfiKept < 0) {
        g_barrierWfiKept = nmv2_barrier_wfi_kept_from_env(std::getenv("NM_V2_A830_BARRIER_KEEP_WFI"),
                                                         std::getenv("NM_V2_A830_BARRIER_DROP_WFI"))
            ? 1 : 0;
    }
    return g_barrierWfiKept == 1;
}

bool force_1x_ds_sysmem_enabled(void) {
    if (g_force1xDsSysmem < 0) {
        g_force1xDsSysmem =
            nmv2_force_1x_ds_sysmem_from_env(std::getenv("NM_V2_FORCE_1X_DS_SYSMEM")) ? 1 : 0;
    }
    return g_force1xDsSysmem == 1;
}

struct FailSiteState {
    const char *file = nullptr;
    int line = 0;
    uint32_t cmd_index = 0u;
    uint32_t opcode = 0u;
    char detail[256]{};
};

static bool env_flag_default_on(const char *name) {
    const char *e = std::getenv(name);
    return !(e && (e[0] == '0' || e[0] == 'f' || e[0] == 'F'));
}

static bool a830_gmem_ib2_enabled() {
    static const bool s_on = env_flag_default_on("NM_A830_GMEM_IB2");
    return s_on;
}

static bool a830_sds_enabled() {
    static const bool s_on = env_flag_default_on("NM_A830_SDS");
    return s_on;
}

static bool a830_prune_memoryless_enabled() {
    static const bool s_on = env_flag_default_on("NM_A830_PRUNE_MEMORYLESS");
    return s_on;
}

static bool a830_pvtmem_2x_enabled() {
    const char *e = std::getenv("NM_A830_PVTMEM_2X");
    return !(e && e[0] == '0');
}

static bool a830_indirect_multi_enabled() {
    const char *e = std::getenv("NM_A830_INDIRECT_MULTI");
    return !(e && e[0] == '0');
}

/* Cap thread_local retained buffers at 2 MiB (524,288 u32s) after rare oversized submits. */
static constexpr size_t kBorrowedMaxRetainedU32 = 524288u;
static constexpr uint32_t kInitialScratchDwords = 4096u; /* 16 KiB steady-state, 0 page-faults */

thread_local FailSiteState t_fail{};
thread_local std::vector<uint32_t> t_borrowed_words;
thread_local std::vector<NmIbSegmentDesc> t_borrowed_segs;
thread_local std::vector<NmResourceToken> t_borrowed_bos;
thread_local std::vector<NmRelocEntry> t_borrowed_relocs;
thread_local std::vector<NmFenceDependency> t_borrowed_fences;
thread_local std::vector<uint32_t> t_borrowed_ib2_words;
thread_local std::vector<NmPm4Ib2Patch> t_borrowed_ib2_patches;
thread_local bool t_borrowed_active = false;

std::atomic<uint64_t> g_gmem_emitted{0};
std::atomic<uint64_t> g_sysmem_emitted{0};
std::atomic<uint64_t> g_msaa_gmem_emitted{0};
std::atomic<uint64_t> g_fb_gmem_kept{0};
std::atomic<uint64_t> g_fb_sysmem_demoted{0};
struct NmV2FlexStats {
    std::atomic<uint64_t> gmem{0};
    std::atomic<uint64_t> sysmem{0};
    std::atomic<uint64_t> by_zero_draw{0};
    std::atomic<uint64_t> by_16x4{0};
    std::atomic<uint64_t> by_small_rt{0};
    std::atomic<uint64_t> by_load_low_draw{0};
    std::atomic<uint64_t> by_max_bins{0};
    std::atomic<uint64_t> by_replay_cap{0};
    std::atomic<uint64_t> by_ds_persist{0};
    std::atomic<uint64_t> by_plan_sysmem{0};
    std::atomic<uint64_t> by_ib_cap{0};
    std::atomic<uint64_t> by_plan_gmem{0};
};
NmV2FlexStats gFlexStats;
std::atomic<uint64_t> gFlexPassSeq{0};

static inline NmEmitStatus fail_at(NmEmitStatus st, const char *file, int line,
                                   uint32_t ci, uint32_t op, const char *msg) {
    t_fail.file = file;
    t_fail.line = line;
    t_fail.cmd_index = ci;
    t_fail.opcode = op;
    std::snprintf(t_fail.detail, sizeof(t_fail.detail), "%s (cmd=%u op=%u status=%d)",
                  msg ? msg : "emit_error", ci, op, static_cast<int>(st));
    return st;
}

static NmEmitStatus map_nmv2_status(nmv2_status_t st) {
    switch (st) {
        case NMV2_OK:               return NM_EMIT_OK;
        case NMV2_ERR_CAPACITY:     return NM_EMIT_ERR_OUT_OF_CAPACITY;
        case NMV2_ERR_UNSUPPORTED:  return NM_EMIT_ERR_UNSUPPORTED_FEATURE;
        case NMV2_ERR_OOM:          return NM_EMIT_ERR_BOUNDS_OVERFLOW;
        case NMV2_ERR_INVALID_ARG:
        default:                    return NM_EMIT_ERR_INVALID_ARGUMENT;
    }
}

static bool map_nm_to_nmv2_pixel_format(uint16_t nm_fmt, nmv2_pixel_format_t *out) {
    if (!out) return false;
    switch (nm_fmt) {
        case NM_FMT_A8_UNORM:               *out = NMV2_FMT_A8_UNORM; return true;
        case NM_FMT_R8_UNORM:               *out = NMV2_FMT_R8_UNORM; return true;
        case NM_FMT_R8_SNORM:               *out = NMV2_FMT_R8_SNORM; return true;
        case NM_FMT_R8_UINT:                *out = NMV2_FMT_R8_UINT; return true;
        case NM_FMT_R8_SINT:                *out = NMV2_FMT_R8_SINT; return true;
        case NM_FMT_R16_UNORM:              *out = NMV2_FMT_R16_UNORM; return true;
        case NM_FMT_R16_SNORM:              *out = NMV2_FMT_R16_SNORM; return true;
        case NM_FMT_R16_UINT:               *out = NMV2_FMT_R16_UINT; return true;
        case NM_FMT_R16_SINT:               *out = NMV2_FMT_R16_SINT; return true;
        case NM_FMT_R16_FLOAT:              *out = NMV2_FMT_R16_FLOAT; return true;
        case NM_FMT_RG8_UNORM:              *out = NMV2_FMT_RG8_UNORM; return true;
        case NM_FMT_RG8_SNORM:              *out = NMV2_FMT_RG8_SNORM; return true;
        case NM_FMT_RG8_UINT:               *out = NMV2_FMT_RG8_UINT; return true;
        case NM_FMT_RG8_SINT:               *out = NMV2_FMT_RG8_SINT; return true;
        case NM_FMT_R32_UINT:               *out = NMV2_FMT_R32_UINT; return true;
        case NM_FMT_R32_SINT:               *out = NMV2_FMT_R32_SINT; return true;
        case NM_FMT_R32_FLOAT:              *out = NMV2_FMT_R32_FLOAT; return true;
        case NM_FMT_RG16_UNORM:             *out = NMV2_FMT_RG16_UNORM; return true;
        case NM_FMT_RG16_SNORM:             *out = NMV2_FMT_RG16_SNORM; return true;
        case NM_FMT_RG16_UINT:              *out = NMV2_FMT_RG16_UINT; return true;
        case NM_FMT_RG16_SINT:              *out = NMV2_FMT_RG16_SINT; return true;
        case NM_FMT_RG16_FLOAT:             *out = NMV2_FMT_RG16_FLOAT; return true;
        case NM_FMT_RGBA8_UNORM:            *out = NMV2_FMT_RGBA8_UNORM; return true;
        case NM_FMT_RGBA8_UNORM_SRGB:       *out = NMV2_FMT_RGBA8_SRGB; return true;
        case NM_FMT_RGBA8_SNORM:            *out = NMV2_FMT_RGBA8_SNORM; return true;
        case NM_FMT_RGBA8_UINT:             *out = NMV2_FMT_RGBA8_UINT; return true;
        case NM_FMT_RGBA8_SINT:             *out = NMV2_FMT_RGBA8_SINT; return true;
        case NM_FMT_BGRA8_UNORM:            *out = NMV2_FMT_BGRA8_UNORM; return true;
        case NM_FMT_BGRA8_UNORM_SRGB:       *out = NMV2_FMT_BGRA8_SRGB; return true;
        case NM_FMT_RGB10A2_UNORM:          *out = NMV2_FMT_RGB10A2_UNORM; return true;
        case NM_FMT_RGB10A2_UINT:           *out = NMV2_FMT_RGB10A2_UINT; return true;
        case NM_FMT_RG11B10_FLOAT:          *out = NMV2_FMT_RG11B10_FLOAT; return true;
        case NM_FMT_BGR10A2_UNORM:          *out = NMV2_FMT_BGR10A2_UNORM; return true;
        case NM_FMT_RG32_UINT:              *out = NMV2_FMT_RG32_UINT; return true;
        case NM_FMT_RG32_SINT:              *out = NMV2_FMT_RG32_SINT; return true;
        case NM_FMT_RG32_FLOAT:             *out = NMV2_FMT_RG32_FLOAT; return true;
        case NM_FMT_RGBA16_UNORM:           *out = NMV2_FMT_RGBA16_UNORM; return true;
        case NM_FMT_RGBA16_SNORM:           *out = NMV2_FMT_RGBA16_SNORM; return true;
        case NM_FMT_RGBA16_UINT:            *out = NMV2_FMT_RGBA16_UINT; return true;
        case NM_FMT_RGBA16_SINT:            *out = NMV2_FMT_RGBA16_SINT; return true;
        case NM_FMT_RGBA16_FLOAT:           *out = NMV2_FMT_RGBA16_FLOAT; return true;
        case NM_FMT_RGBA32_UINT:            *out = NMV2_FMT_RGBA32_UINT; return true;
        case NM_FMT_RGBA32_SINT:            *out = NMV2_FMT_RGBA32_SINT; return true;
        case NM_FMT_RGBA32_FLOAT:           *out = NMV2_FMT_RGBA32_FLOAT; return true;
        case NM_FMT_DEPTH16_UNORM:          *out = NMV2_FMT_DEPTH16_UNORM; return true;
        case NM_FMT_DEPTH32_FLOAT:          *out = NMV2_FMT_DEPTH32_FLOAT; return true;
        case NM_FMT_STENCIL8:               *out = NMV2_FMT_STENCIL8; return true;
        case NM_FMT_DEPTH32_FLOAT_STENCIL8: *out = NMV2_FMT_DEPTH32_STENCIL8; return true;
        default:                            return false;
    }
}

/* fix12 Q1: B2T/T2B block-compressed raw-block aliasing + raw-bitwidth alias for
 * unsupported (renderable-restricted) non-compressed formats. Compressed formats are
 * copied as block-sized RG32_UINT (8B block) / RGBA32_UINT (16B block) pixel aliases. */
static bool resolve_b2t_copy_format(uint16_t nm_fmt, nmv2_pixel_format_t *out_pf,
                                    uint32_t *out_bw, uint32_t *out_bh, uint32_t *out_block_bytes) {
    if (!out_pf || !out_bw || !out_bh || !out_block_bytes) return false;
    uint32_t bw = 1u, bh = 1u, bb = 0u;
    nmv2_pixel_format_t pf = NMV2_FMT_INVALID;
    switch (nm_fmt) {
    /* 8-byte blocks (4x4) -> RG32_UINT alias */
    case NM_FMT_BC1_RGBA:
    case NM_FMT_BC1_RGBA_SRGB:
    case NM_FMT_BC4_R_UNORM:
    case NM_FMT_BC4_R_SNORM:
    case NM_FMT_EAC_R11_UNORM:
    case NM_FMT_EAC_R11_SNORM:
    case NM_FMT_ETC2_RGB8:
    case NM_FMT_ETC2_RGB8_SRGB:
    case NM_FMT_ETC2_RGB8A1:
    case NM_FMT_ETC2_RGB8A1_SRGB:
        bw = 4u; bh = 4u; bb = 8u; pf = NMV2_FMT_RG32_UINT; break;
    /* 16-byte blocks (4x4) -> RGBA32_UINT alias */
    case NM_FMT_BC2_RGBA:
    case NM_FMT_BC2_RGBA_SRGB:
    case NM_FMT_BC3_RGBA:
    case NM_FMT_BC3_RGBA_SRGB:
    case NM_FMT_BC5_RG_UNORM:
    case NM_FMT_BC5_RG_SNORM:
    case NM_FMT_BC6H_RGB_FLOAT:
    case NM_FMT_BC6H_RGB_UFLOAT:
    case NM_FMT_BC7_RGBA_UNORM:
    case NM_FMT_BC7_RGBA_UNORM_SRGB:
    case NM_FMT_EAC_RG11_UNORM:
    case NM_FMT_EAC_RG11_SNORM:
    case NM_FMT_EAC_RGBA8:
    case NM_FMT_EAC_RGBA8_SRGB:
        bw = 4u; bh = 4u; bb = 16u; pf = NMV2_FMT_RGBA32_UINT; break;
    /* ASTC: all 16-byte blocks, per-footprint block width/height (sRGB/LDR/HDR) -> RGBA32_UINT alias */
    case NM_FMT_ASTC_4X4_SRGB:   case NM_FMT_ASTC_4X4_LDR:   case NM_FMT_ASTC_4X4_HDR:
        bw = 4u; bh = 4u; bb = 16u; pf = NMV2_FMT_RGBA32_UINT; break;
    case NM_FMT_ASTC_5X4_SRGB:   case NM_FMT_ASTC_5X4_LDR:   case NM_FMT_ASTC_5X4_HDR:
        bw = 5u; bh = 4u; bb = 16u; pf = NMV2_FMT_RGBA32_UINT; break;
    case NM_FMT_ASTC_5X5_SRGB:   case NM_FMT_ASTC_5X5_LDR:   case NM_FMT_ASTC_5X5_HDR:
        bw = 5u; bh = 5u; bb = 16u; pf = NMV2_FMT_RGBA32_UINT; break;
    case NM_FMT_ASTC_6X5_SRGB:   case NM_FMT_ASTC_6X5_LDR:   case NM_FMT_ASTC_6X5_HDR:
        bw = 6u; bh = 5u; bb = 16u; pf = NMV2_FMT_RGBA32_UINT; break;
    case NM_FMT_ASTC_6X6_SRGB:   case NM_FMT_ASTC_6X6_LDR:   case NM_FMT_ASTC_6X6_HDR:
        bw = 6u; bh = 6u; bb = 16u; pf = NMV2_FMT_RGBA32_UINT; break;
    case NM_FMT_ASTC_8X5_SRGB:   case NM_FMT_ASTC_8X5_LDR:   case NM_FMT_ASTC_8X5_HDR:
        bw = 8u; bh = 5u; bb = 16u; pf = NMV2_FMT_RGBA32_UINT; break;
    case NM_FMT_ASTC_8X6_SRGB:   case NM_FMT_ASTC_8X6_LDR:   case NM_FMT_ASTC_8X6_HDR:
        bw = 8u; bh = 6u; bb = 16u; pf = NMV2_FMT_RGBA32_UINT; break;
    case NM_FMT_ASTC_8X8_SRGB:   case NM_FMT_ASTC_8X8_LDR:   case NM_FMT_ASTC_8X8_HDR:
        bw = 8u; bh = 8u; bb = 16u; pf = NMV2_FMT_RGBA32_UINT; break;
    case NM_FMT_ASTC_10X5_SRGB:  case NM_FMT_ASTC_10X5_LDR:  case NM_FMT_ASTC_10X5_HDR:
        bw = 10u; bh = 5u; bb = 16u; pf = NMV2_FMT_RGBA32_UINT; break;
    case NM_FMT_ASTC_10X6_SRGB:  case NM_FMT_ASTC_10X6_LDR:  case NM_FMT_ASTC_10X6_HDR:
        bw = 10u; bh = 6u; bb = 16u; pf = NMV2_FMT_RGBA32_UINT; break;
    case NM_FMT_ASTC_10X8_SRGB:  case NM_FMT_ASTC_10X8_LDR:  case NM_FMT_ASTC_10X8_HDR:
        bw = 10u; bh = 8u; bb = 16u; pf = NMV2_FMT_RGBA32_UINT; break;
    case NM_FMT_ASTC_10X10_SRGB: case NM_FMT_ASTC_10X10_LDR: case NM_FMT_ASTC_10X10_HDR:
        bw = 10u; bh = 10u; bb = 16u; pf = NMV2_FMT_RGBA32_UINT; break;
    case NM_FMT_ASTC_12X10_SRGB: case NM_FMT_ASTC_12X10_LDR: case NM_FMT_ASTC_12X10_HDR:
        bw = 12u; bh = 10u; bb = 16u; pf = NMV2_FMT_RGBA32_UINT; break;
    case NM_FMT_ASTC_12X12_SRGB: case NM_FMT_ASTC_12X12_LDR: case NM_FMT_ASTC_12X12_HDR:
        bw = 12u; bh = 12u; bb = 16u; pf = NMV2_FMT_RGBA32_UINT; break;
    /* 1-byte raw alias -> R8_UINT */
    case NM_FMT_R8_UNORM_SRGB:
    case NM_FMT_STENCIL8:
        bw = 1u; bh = 1u; bb = 1u; pf = NMV2_FMT_R8_UINT; break;
    /* 2-byte raw alias -> R16_UINT */
    case NM_FMT_RG8_UNORM_SRGB:
    case NM_FMT_B5G6R5_UNORM:
    case NM_FMT_A1BGR5_UNORM:
    case NM_FMT_ABGR4_UNORM:
    case NM_FMT_BGR5A1_UNORM:
    case NM_FMT_DEPTH16_UNORM:
        bw = 1u; bh = 1u; bb = 2u; pf = NMV2_FMT_R16_UINT; break;
    /* 4-byte raw alias -> R32_UINT */
    case NM_FMT_RGBA8_UNORM_SRGB:
    case NM_FMT_BGRA8_UNORM_SRGB:
    case NM_FMT_RGB10A2_UNORM:
    case NM_FMT_RGB10A2_UINT:
    case NM_FMT_BGR10A2_UNORM:
    case NM_FMT_RGB9E5_FLOAT:
    case NM_FMT_RG11B10_FLOAT:
    case NM_FMT_DEPTH32_FLOAT:
        bw = 1u; bh = 1u; bb = 4u; pf = NMV2_FMT_R32_UINT; break;
    default:
        return false;
    }
    *out_pf = pf;
    *out_bw = bw;
    *out_bh = bh;
    *out_block_bytes = bb;
    return true;
}

static nmv2_primitive_type_t map_prim_type(uint32_t pt) {
    switch (pt) {
        case NM_PRIM_POINT_LIST:     return NMV2_PRIM_POINT;
        case NM_PRIM_LINE_LIST:      return NMV2_PRIM_LINE;
        case NM_PRIM_LINE_STRIP:     return NMV2_PRIM_LINE_STRIP;
        case NM_PRIM_TRIANGLE_STRIP: return NMV2_PRIM_TRIANGLE_STRIP;
        case NM_PRIM_TRIANGLE_LIST:
        default:                     return NMV2_PRIM_TRIANGLE;
    }
}

static nmv2_cull_mode_t map_cull_mode(uint32_t cm) {
    switch (cm) {
        case NM_CULL_FRONT: return NMV2_CULL_FRONT;
        case NM_CULL_BACK:  return NMV2_CULL_BACK;
        default:            return NMV2_CULL_NONE;
    }
}

static nmv2_blend_factor_t map_blend_factor(uint32_t bf) {
    if (bf <= NM_BLEND_ONE_MINUS_SRC1_ALPHA) {
        return static_cast<nmv2_blend_factor_t>(bf);
    }
    return NMV2_BLEND_ONE;
}

static nmv2_blend_op_t map_blend_op(uint32_t op) {
    if (op <= NM_BLEND_OP_MAX) {
        return static_cast<nmv2_blend_op_t>(op);
    }
    return NMV2_BLEND_OP_ADD;
}

static nmv2_compare_func_t map_cmp_func(uint32_t fn) {
    if (fn <= NM_COMPARE_ALWAYS) {
        return static_cast<nmv2_compare_func_t>(fn);
    }
    return NMV2_COMPARE_ALWAYS;
}

/* MAPS-B1: the payload's stencil ops are already 0..7 (objc nm_v2_map_stencil_op); clamp
 * defensively like the a740 mapper, then cast (pm4-a740 sysmem_3d.cpp:3490-3495). */
static nmv2_stencil_op_t map_stencil_op_a830(uint32_t op) {
    return (op <= static_cast<uint32_t>(NMV2_STENCIL_DEC_WRAP))
               ? static_cast<nmv2_stencil_op_t>(op)
               : NMV2_STENCIL_KEEP;
}

static bool resource_is_scanout(const NmResourceDescriptor &rd) {
    return ((rd.visibility.capability_flags & NM_VIS_SCANOUT_COMPATIBLE) != 0u) ||
           ((rd.visibility.capability_flags & NM_VIS_EXTERNAL_SHARED) != 0u) ||
           (rd.visibility.coherency_mode == NM_COHERENCY_HOST_IMPORT_EXPLICIT_MAINT);
}

static const NmResourceDescriptor *find_resource_by_va(const NmResourceDescriptor *res,
                                                       uint32_t res_count,
                                                       uint64_t va) {
    if (!res || va == 0ULL) return nullptr;
    for (uint32_t i = 0u; i < res_count; ++i) {
        const uint64_t lo = res[i].gpu_addr.va;
        const uint64_t sz = res[i].gpu_addr.size_bytes;
        if (lo != 0ULL && va >= lo && (sz == 0ULL || va < lo + sz)) {
            return &res[i];
        }
    }
    return nullptr;
}

static nmv2_status_t emit_gen8_silicon_invariants(nmv2_pm4_stream_t *stream) {
    nmv2_status_t st;
    /* sysmem_vpc_pos_buf_size = 65536 (Mesa freedreno_devices.py a8xx_base) */
    st = nmv2_pm4_emit_reg(stream, PM4_A830_REG_PC_POS_BUF_GMEM_SIZE,
                           PM4_A830_SYSMEM_VPC_POS_BUF_SIZE);
    if (st != NMV2_OK) return st;

    /* Stages A-B: disable concurrent binning (nocb) and hardware LRZ (nolrz) */
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_PC_MODE_CNTL, 0u);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_GRAS_LRZ_CNTL, 0u);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_GRAS_LRZ_DEPTH_BUFFER_INFO, 0u);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_RB_LRZ_CNTL, 0u);
    if (st != NMV2_OK) return st;

    const uint32_t vis_override = 1u;
    st = nmv2_pm4_emit_pkt7(stream, NMV2_CP_SET_VISIBILITY_OVERRIDE, &vis_override, 1u);
    if (st != NMV2_OK) return st;

    /* Gen8 requires explicit SP_GFX/CS_BINDLESS_INVALIDATE (removed from SP_UPDATE_CNTL) */
    st = nmv2_pm4_emit_reg(stream, PM4_A830_REG_SP_GFX_BINDLESS_INVALIDATE,
                           PM4_A830_BINDLESS_INVALIDATE_ALL_SLOTS);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg(stream, PM4_A830_REG_SP_CS_BINDLESS_INVALIDATE,
                           PM4_A830_BINDLESS_INVALIDATE_ALL_SLOTS);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg(stream, PM4_A830_REG_SP_UPDATE_CNTL, PM4_A830_SP_UPDATE_ALL);
    if (st != NMV2_OK) return st;
    return nmv2_pm4_emit_pkt7(stream, NMV2_CP_WAIT_FOR_IDLE, nullptr, 0u);
}

static nmv2_status_t emit_bindless_slot_a830(nmv2_pm4_stream_t *stream,
                                             bool is_compute,
                                             uint32_t slot,
                                             uint64_t va) {
    if (slot >= 8u) return NMV2_ERR_INVALID_ARG;
    if (va != 0ULL && (va & 0x3FULL) != 0ULL) return NMV2_ERR_INVALID_ARG;
    const uint64_t encoded = (va != 0ULL)
        ? pm4_a830_pack_bindless_base_desc(va, PM4_A830_BINDLESS_DESC_64B)
        : 0ULL;
    const uint32_t base_reg = is_compute
        ? PM4_A830_REG_SP_CS_BINDLESS_BASE(slot)
        : PM4_A830_REG_SP_GFX_BINDLESS_BASE(slot);
    const uint32_t inv_reg = is_compute
        ? PM4_A830_REG_SP_CS_BINDLESS_INVALIDATE
        : PM4_A830_REG_SP_GFX_BINDLESS_INVALIDATE;

    /* Gen8 (a6xx.xml:4932-4949): SP_UPDATE_CNTL only clears pending CP_LOAD_STATE6 loads
     * (VS..CS_STATE bits [5:0]). Bindless invalidation moved exclusively to
     * SP_{CS,GFX}_BINDLESS_INVALIDATE; writing SP_UPDATE_CNTL here would wipe pending
     * ST6_CONSTANTS / ST6_UBO loads queued before dispatch!
     */
    nmv2_status_t st = nmv2_pm4_emit_reg64(stream, base_reg, encoded);
    if (st != NMV2_OK) return st;
    return nmv2_pm4_emit_reg(stream, inv_reg, 1u);
}

static nmv2_status_t emit_load_state6_constants(nmv2_pm4_stream_t *stream,
                                               uint32_t stage,
                                               uint32_t dst_off_vec4,
                                               const uint8_t *bytes,
                                               uint32_t byte_len) {
    if (byte_len == 0u || !bytes) return NMV2_OK;
    const uint32_t vec4s = (byte_len + 15u) / 16u;
    if (dst_off_vec4 >= 512u || vec4s > 512u || dst_off_vec4 + vec4s > 512u) {
        return NMV2_ERR_INVALID_ARG;
    }
    const uint32_t dwords = vec4s * 4u;
    const uint32_t body_cnt = 3u + dwords;
    const enum nmv2_a6xx_state_block blk =
        (stage == 5u) ? NMV2_SB6_CS_SHADER :
        (stage == 4u) ? NMV2_SB6_FS_SHADER : NMV2_SB6_VS_SHADER;
    const uint32_t pkt_op =
        (stage == 4u || stage == 5u) ? NMV2_CP_LOAD_STATE6_FRAG : NMV2_CP_LOAD_STATE6_GEOM;
    if (!stream || !stream->words) return NMV2_ERR_INVALID_ARG;
    if (1u + body_cnt > stream->word_capacity ||
        stream->word_count > stream->word_capacity - (1u + body_cnt)) {
        return NMV2_ERR_CAPACITY;
    }
    uint32_t hdr = 0u;
    if (!nmv2_pm4_type7_header(pkt_op, body_cnt, &hdr)) {
        return NMV2_ERR_INVALID_ARG;
    }
    uint32_t *dst = stream->words + stream->word_count;
    dst[0] = hdr;
    dst[1] = nmv2_a8xx_load_state6_0(dst_off_vec4, NMV2_ST6_CONSTANTS, NMV2_SS6_DIRECT, blk, vec4s);
    dst[2] = 0u;
    dst[3] = 0u;
    dst[3u + dwords] = 0u; /* zero trailing partial vec4 tail before memcpy */
    std::memcpy(&dst[4], bytes, byte_len);
    stream->word_count += 1u + body_cnt;
    return NMV2_OK;
}

static nmv2_status_t emit_load_state6_constants_indirect(nmv2_pm4_stream_t *stream,
                                                        uint32_t stage,
                                                        uint32_t dst_off_vec4,
                                                        uint64_t src_va,
                                                        uint32_t num_vec4s) {
    if (num_vec4s == 0u) return NMV2_OK;
    if (src_va == 0ULL || (src_va & 0x3FULL) != 0ULL ||
        (dst_off_vec4 & 3u) != 0u || (num_vec4s & 3u) != 0u ||
        dst_off_vec4 >= 512u || num_vec4s > 512u || dst_off_vec4 + num_vec4s > 512u) {
        return NMV2_ERR_INVALID_ARG;
    }
    const enum nmv2_a6xx_state_block blk =
        (stage == 5u) ? NMV2_SB6_CS_SHADER :
        (stage == 4u) ? NMV2_SB6_FS_SHADER : NMV2_SB6_VS_SHADER;
    const uint32_t pkt_op =
        (stage == 4u || stage == 5u) ? NMV2_CP_LOAD_STATE6_FRAG : NMV2_CP_LOAD_STATE6_GEOM;
    uint32_t pkt[3] = {
        nmv2_a8xx_load_state6_0(dst_off_vec4, NMV2_ST6_CONSTANTS, NMV2_SS6_INDIRECT, blk, num_vec4s),
        static_cast<uint32_t>(src_va & 0xFFFFFFFFULL),
        static_cast<uint32_t>(src_va >> 32u),
    };
    return nmv2_pm4_emit_pkt7(stream, pkt_op, pkt, 3u);
}

static nmv2_status_t emit_load_state6_ubo(nmv2_pm4_stream_t *stream,
                                         uint32_t stage,
                                         uint32_t ubo_idx,
                                         uint64_t ubo_va,
                                         uint64_t ubo_bytes) {
    if (ubo_idx >= 16u || ubo_va == 0ULL || ubo_bytes == 0ULL || (ubo_va & 0xFULL) != 0ULL) {
        return NMV2_ERR_INVALID_ARG;
    }
    const enum nmv2_a6xx_state_block blk =
        (stage == 5u) ? NMV2_SB6_CS_SHADER :
        (stage == 4u) ? NMV2_SB6_FS_SHADER : NMV2_SB6_VS_SHADER;
    const uint32_t pkt_op =
        (stage == 4u || stage == 5u) ? NMV2_CP_LOAD_STATE6_FRAG : NMV2_CP_LOAD_STATE6_GEOM;
    const uint32_t vec4s = static_cast<uint32_t>(std::min<uint64_t>((ubo_bytes + 15ULL) / 16ULL, 0x7FFFULL));
    uint32_t pkt[5]{};
    pkt[0] = nmv2_a8xx_load_state6_0(ubo_idx, NMV2_ST6_UBO, NMV2_SS6_DIRECT, blk, 1u);
    pkt[3] = pm4_a830_pack_ubo_dw0(ubo_va);
    pkt[4] = pm4_a830_pack_ubo_dw1(ubo_va, vec4s);
    return nmv2_pm4_emit_pkt7(stream, pkt_op, pkt, 5u);
}

static nmv2_status_t emit_mem_write_u32(nmv2_pm4_stream_t *stream,
                                        uint64_t dst_va,
                                        uint64_t size_bytes,
                                        uint32_t fill_dw) {
    if (dst_va == 0ULL || (dst_va & 3ULL) != 0ULL || size_bytes == 0ULL || (size_bytes & 3ULL) != 0ULL) {
        return NMV2_ERR_INVALID_ARG;
    }
    const uint64_t total_dw = size_bytes / 4ULL;
    uint64_t written = 0ULL;
    uint32_t pkt[2 + 64]{};
    while (written < total_dw) {
        const uint32_t chunk = static_cast<uint32_t>(std::min<uint64_t>(total_dw - written, 64ULL));
        const uint64_t cur = dst_va + written * 4ULL;
        pkt[0] = static_cast<uint32_t>(cur & 0xFFFFFFFFULL);
        pkt[1] = static_cast<uint32_t>(cur >> 32u);
        for (uint32_t k = 0u; k < chunk; ++k) pkt[2u + k] = fill_dw;
        nmv2_status_t st = nmv2_pm4_emit_pkt7(stream, NMV2_CP_MEM_WRITE, pkt, 2u + chunk);
        if (st != NMV2_OK) return st;
        written += chunk;
    }
    return NMV2_OK;
}

static void populate_surface_from_att(const NmRenderPassAttachmentDesc &att,
                                      uint32_t sample_count,
                                      const NmResourceDescriptor *resources,
                                      uint32_t res_count,
                                      nmv2_bo_t *out_bo,
                                      nmv2_surface_desc_t *out_surf) {
    std::memset(out_bo, 0, sizeof(*out_bo));
    std::memset(out_surf, 0, sizeof(*out_surf));
    out_bo->handle = (att.va != 0ULL) ? 1ULL : 0ULL;
    out_bo->iova = att.va;
    out_bo->size = att.size_bytes;

    nmv2_pixel_format_t pf =
        (att.pixel_format == NM_FMT_NONE) ? NMV2_FMT_INVALID : NMV2_FMT_RGBA8_UNORM;
    (void)map_nm_to_nmv2_pixel_format(att.pixel_format, &pf);

    const NmResourceDescriptor *rd = find_resource_by_va(resources, res_count, att.va);
    const bool scanout = rd ? resource_is_scanout(*rd) : false;
    /* Scanout IOSurfaces MUST be TILE6_LINEAR; GpuPrivate RTs may use uncompressed TILE6_3. */
    const uint32_t tiled = scanout ? 0u : ((att.layout == NM_LAYOUT_TILED_6_3) ? 1u : 0u);

    out_surf->bo = (att.va != 0ULL) ? out_bo : nullptr;
    out_surf->offset = 0ULL;
    out_surf->width = att.width;
    out_surf->height = att.height;
    out_surf->depth = 1u;
    out_surf->stride_bytes = att.stride_bytes;
    out_surf->format = pf;
    out_surf->sample_count = sample_count ? sample_count : 1u;
    out_surf->mip_levels = 1u;
    out_surf->array_layers = 1u;
    out_surf->tiled = tiled;
}

static void fill_shader_from_render_payload(const NmRenderPipelinePayload &pl,
                                            const NmRenderPipelineExt2Payload *ext2,
                                            nmv2_ir3_shader_t *out_vs,
                                            nmv2_ir3_shader_t *out_fs) {
    std::memset(out_vs, 0, sizeof(*out_vs));
    std::memset(out_fs, 0, sizeof(*out_fs));

    out_vs->chip_id = PM4_A830_CHIP_ID;
    out_vs->gen = 8u;
    out_vs->stage = NMV2_STAGE_VERTEX;
    out_vs->instrlen = pl.vs_instrlen ? pl.vs_instrlen : 1u;
    out_vs->constlen_vec4 = pl.vs_constlen_vec4s;
    out_vs->max_full_reg = static_cast<int32_t>(pl.vs_full_regs) - 1;
    out_vs->max_half_reg = static_cast<int32_t>(pl.vs_half_regs) - 1;
    out_vs->branchstack = pl.vs_branchstack;
    out_vs->double_threadsize = false; /* A830: supports_double_threadsize = false */
    out_vs->subgroup_size = 64u;
    out_vs->merged_regs = true; /* fix6 B1: A7xx/A8xx mergedregs=true always (bit 0 of vs_flags is earlypreamble) */
    out_vs->early_preamble = false;
    out_vs->writes_pos = true;
    out_vs->uses_bindless = true;
    out_vs->output_count = std::min<uint32_t>(pl.vs_out_count + 1u, NMV2_MAX_IO);
    out_vs->outputs[0].slot = NMV2_IR3_VARYING_SLOT_POS;
    out_vs->outputs[0].regid = static_cast<uint32_t>(pl.vs_out_reg[0] & 0xFFu);
    out_vs->outputs[0].inloc = static_cast<uint32_t>(pl.pos_loc & 0xFFu);
    out_vs->outputs[0].compmask = 0xFu;
    uint32_t vs_in = 0u;
    if ((pl.vfd_vertex_regid & 0xFFu) != 0xFCu) {
        out_vs->inputs[vs_in].slot = NMV2_IR3_SYSVAL_VERTEX_ID;
        out_vs->inputs[vs_in].sysval = true;
        out_vs->inputs[vs_in].regid = static_cast<uint32_t>(pl.vfd_vertex_regid & 0xFFu);
        ++vs_in;
    }
    if ((pl.vfd_instance_regid & 0xFFu) != 0xFCu) {
        out_vs->inputs[vs_in].slot = NMV2_IR3_SYSVAL_INSTANCE_ID;
        out_vs->inputs[vs_in].sysval = true;
        out_vs->inputs[vs_in].regid = static_cast<uint32_t>(pl.vfd_instance_regid & 0xFFu);
        ++vs_in;
    }
    out_vs->input_count = vs_in;
    if (ext2) {
        out_vs->driver_params_vec4_offset = ext2->vs_driver_param_offset_vec4;
        out_vs->driver_params_words = ext2->vs_driver_param_dwords;
        out_vs->pvtmem_size = ext2->vs_pvtmem_size_per_item;
    }

    out_fs->chip_id = PM4_A830_CHIP_ID;
    out_fs->gen = 8u;
    out_fs->stage = NMV2_STAGE_FRAGMENT;
    out_fs->instrlen = pl.fs_instrlen ? pl.fs_instrlen : 1u;
    out_fs->constlen_vec4 = pl.fs_constlen_vec4s;
    out_fs->max_full_reg = static_cast<int32_t>(pl.fs_full_regs) - 1;
    out_fs->max_half_reg = static_cast<int32_t>(pl.fs_half_regs) - 1;
    out_fs->branchstack = pl.fs_branchstack;
    out_fs->double_threadsize = false; /* Force THREAD64 per A840/A830 trace */
    out_fs->subgroup_size = 64u;
    out_fs->merged_regs = true; /* fix6 B1: A7xx/A8xx mergedregs=true always */
    out_fs->early_preamble = false;
    out_fs->uses_bindless = true;
    out_fs->fb_fetch_mask = static_cast<uint8_t>((pl.fs_flags >> 8u) & 0xFFu);
    out_fs->uses_fb_fetch = (out_fs->fb_fetch_mask != 0u);
    out_fs->per_sample_shading = false;
    out_fs->total_in = pl.num_nonpos_var;
    out_fs->output_count = 1u;
    out_fs->outputs[0].slot = NMV2_IR3_FRAG_RESULT_DATA0;
    out_fs->outputs[0].regid = static_cast<uint32_t>(pl.ps_output_regid & 0xFFu);
    out_fs->outputs[0].half_precision = ((pl.fs_flags & (1u << 2u)) != 0u);
    if (ext2) {
        out_fs->pvtmem_size = ext2->fs_pvtmem_size_per_item;
    }
}

struct StageConstShadow {
    uint32_t dwords[512u * 4u]{};
    uint64_t valid_bitmap[8]{};
    uint64_t block_indirect_va[128]{};
    uint32_t max_vec4 = 0u;
};

struct GfxStateShadow {
    uint64_t bl_va[8]{};
    uint8_t bl_dirty_mask = 0u;
    StageConstShadow vs_const{};
    StageConstShadow fs_const{};
    uint16_t vs_ubo_mask = 0u;
    uint32_t vs_ubo_desc[16][2]{};
    uint16_t fs_ubo_mask = 0u;
    uint32_t fs_ubo_desc[16][2]{};
};

struct PassFbFetchInfo {
    bool active = false;
    uint32_t color_count = 0u;
    uint32_t valid_mask = 0u;
    uint32_t ib2_base_off = UINT32_MAX;
    uint32_t tex_desc[8][16]{};
};

static bool is_dual_src_blend_factor_a830(uint32_t bf) {
    return bf == NM_BLEND_SRC1_COLOR || bf == NM_BLEND_ONE_MINUS_SRC1_COLOR ||
           bf == NM_BLEND_SRC1_ALPHA || bf == NM_BLEND_ONE_MINUS_SRC1_ALPHA;
}

static uint32_t map_vertex_format_a830(uint32_t vfmt, bool &is_float_out,
                                       uint32_t &writemask_out, uint32_t &swap_out) {
    is_float_out = true;
    writemask_out = 0xFu;
    swap_out = static_cast<uint32_t>(NMV2_SWAP_WZYX);
    switch (vfmt) {
        case NM_VTX_FMT_FLOAT:             writemask_out = 0x1u; return static_cast<uint32_t>(NMV2_FMT6_32_FLOAT);
        case NM_VTX_FMT_FLOAT2:            writemask_out = 0x3u; return static_cast<uint32_t>(NMV2_FMT6_32_32_FLOAT);
        case NM_VTX_FMT_FLOAT3:            writemask_out = 0x7u; return static_cast<uint32_t>(NMV2_FMT6_32_32_32_FLOAT);
        case NM_VTX_FMT_FLOAT4:            writemask_out = 0xFu; return static_cast<uint32_t>(NMV2_FMT6_32_32_32_32_FLOAT);
        case NM_VTX_FMT_UCHAR4_NORM:       writemask_out = 0xFu; return static_cast<uint32_t>(NMV2_FMT6_8_8_8_8_UNORM);
        case NM_VTX_FMT_UCHAR4_NORM_BGRA:  writemask_out = 0xFu; swap_out = static_cast<uint32_t>(NMV2_SWAP_WXYZ); return static_cast<uint32_t>(NMV2_FMT6_8_8_8_8_UNORM);
        case NM_VTX_FMT_HALF:              writemask_out = 0x1u; return static_cast<uint32_t>(NMV2_FMT6_16_FLOAT);
        case NM_VTX_FMT_HALF2:             writemask_out = 0x3u; return static_cast<uint32_t>(NMV2_FMT6_16_16_FLOAT);
        case NM_VTX_FMT_HALF3:             writemask_out = 0x7u; return 0x5Au; /* FMT6_16_16_16_FLOAT */
        case NM_VTX_FMT_HALF4:             writemask_out = 0xFu; return static_cast<uint32_t>(NMV2_FMT6_16_16_16_16_FLOAT);
        case NM_VTX_FMT_UCHAR:             is_float_out = false; writemask_out = 0x1u; return static_cast<uint32_t>(NMV2_FMT6_8_UINT);
        case NM_VTX_FMT_UCHAR_NORM:        writemask_out = 0x1u; return static_cast<uint32_t>(NMV2_FMT6_8_UNORM);
        case NM_VTX_FMT_UCHAR2:            is_float_out = false; writemask_out = 0x3u; return static_cast<uint32_t>(NMV2_FMT6_8_8_UINT);
        case NM_VTX_FMT_UCHAR2_NORM:       writemask_out = 0x3u; return static_cast<uint32_t>(NMV2_FMT6_8_8_UNORM);
        case NM_VTX_FMT_UCHAR3:            is_float_out = false; writemask_out = 0x7u; return 0x23u; /* FMT6_8_8_8_UINT */
        case NM_VTX_FMT_UCHAR3_NORM:       writemask_out = 0x7u; return 0x21u; /* FMT6_8_8_8_UNORM */
        case NM_VTX_FMT_UCHAR4:            is_float_out = false; writemask_out = 0xFu; return static_cast<uint32_t>(NMV2_FMT6_8_8_8_8_UINT);
        case NM_VTX_FMT_CHAR:              is_float_out = false; writemask_out = 0x1u; return static_cast<uint32_t>(NMV2_FMT6_8_SINT);
        case NM_VTX_FMT_CHAR_NORM:         writemask_out = 0x1u; return static_cast<uint32_t>(NMV2_FMT6_8_SNORM);
        case NM_VTX_FMT_CHAR2:             is_float_out = false; writemask_out = 0x3u; return static_cast<uint32_t>(NMV2_FMT6_8_8_SINT);
        case NM_VTX_FMT_CHAR2_NORM:        writemask_out = 0x3u; return static_cast<uint32_t>(NMV2_FMT6_8_8_SNORM);
        case NM_VTX_FMT_CHAR3:             is_float_out = false; writemask_out = 0x7u; return 0x24u; /* FMT6_8_8_8_SINT */
        case NM_VTX_FMT_CHAR3_NORM:        writemask_out = 0x7u; return 0x22u; /* FMT6_8_8_8_SNORM */
        case NM_VTX_FMT_CHAR4:             is_float_out = false; writemask_out = 0xFu; return static_cast<uint32_t>(NMV2_FMT6_8_8_8_8_SINT);
        case NM_VTX_FMT_CHAR4_NORM:        writemask_out = 0xFu; return static_cast<uint32_t>(NMV2_FMT6_8_8_8_8_SNORM);
        case NM_VTX_FMT_USHORT:            is_float_out = false; writemask_out = 0x1u; return static_cast<uint32_t>(NMV2_FMT6_16_UINT);
        case NM_VTX_FMT_USHORT_NORM:       writemask_out = 0x1u; return static_cast<uint32_t>(NMV2_FMT6_16_UNORM);
        case NM_VTX_FMT_USHORT2:           is_float_out = false; writemask_out = 0x3u; return static_cast<uint32_t>(NMV2_FMT6_16_16_UINT);
        case NM_VTX_FMT_USHORT2_NORM:      writemask_out = 0x3u; return static_cast<uint32_t>(NMV2_FMT6_16_16_UNORM);
        case NM_VTX_FMT_USHORT3:           is_float_out = false; writemask_out = 0x7u; return 0x5Bu; /* FMT6_16_16_16_UINT */
        case NM_VTX_FMT_USHORT3_NORM:      writemask_out = 0x7u; return 0x58u; /* FMT6_16_16_16_UNORM */
        case NM_VTX_FMT_USHORT4:           is_float_out = false; writemask_out = 0xFu; return static_cast<uint32_t>(NMV2_FMT6_16_16_16_16_UINT);
        case NM_VTX_FMT_USHORT4_NORM:      writemask_out = 0xFu; return static_cast<uint32_t>(NMV2_FMT6_16_16_16_16_UNORM);
        case NM_VTX_FMT_SHORT:             is_float_out = false; writemask_out = 0x1u; return static_cast<uint32_t>(NMV2_FMT6_16_SINT);
        case NM_VTX_FMT_SHORT_NORM:        writemask_out = 0x1u; return static_cast<uint32_t>(NMV2_FMT6_16_SNORM);
        case NM_VTX_FMT_SHORT2:            is_float_out = false; writemask_out = 0x3u; return static_cast<uint32_t>(NMV2_FMT6_16_16_SINT);
        case NM_VTX_FMT_SHORT2_NORM:       writemask_out = 0x3u; return static_cast<uint32_t>(NMV2_FMT6_16_16_SNORM);
        case NM_VTX_FMT_SHORT3:            is_float_out = false; writemask_out = 0x7u; return 0x5Cu; /* FMT6_16_16_16_SINT */
        case NM_VTX_FMT_SHORT3_NORM:       writemask_out = 0x7u; return 0x59u; /* FMT6_16_16_16_SNORM */
        case NM_VTX_FMT_SHORT4:            is_float_out = false; writemask_out = 0xFu; return static_cast<uint32_t>(NMV2_FMT6_16_16_16_16_SINT);
        case NM_VTX_FMT_SHORT4_NORM:       writemask_out = 0xFu; return static_cast<uint32_t>(NMV2_FMT6_16_16_16_16_SNORM);
        case NM_VTX_FMT_INT:               is_float_out = false; writemask_out = 0x1u; return static_cast<uint32_t>(NMV2_FMT6_32_SINT);
        case NM_VTX_FMT_INT2:              is_float_out = false; writemask_out = 0x3u; return static_cast<uint32_t>(NMV2_FMT6_32_32_SINT);
        case NM_VTX_FMT_INT3:              is_float_out = false; writemask_out = 0x7u; return 0x73u; /* FMT6_32_32_32_SINT */
        case NM_VTX_FMT_INT4:              is_float_out = false; writemask_out = 0xFu; return static_cast<uint32_t>(NMV2_FMT6_32_32_32_32_SINT);
        case NM_VTX_FMT_UINT:              is_float_out = false; writemask_out = 0x1u; return static_cast<uint32_t>(NMV2_FMT6_32_UINT);
        case NM_VTX_FMT_UINT2:             is_float_out = false; writemask_out = 0x3u; return static_cast<uint32_t>(NMV2_FMT6_32_32_UINT);
        case NM_VTX_FMT_UINT3:             is_float_out = false; writemask_out = 0x7u; return 0x72u; /* FMT6_32_32_32_UINT */
        case NM_VTX_FMT_UINT4:             is_float_out = false; writemask_out = 0xFu; return static_cast<uint32_t>(NMV2_FMT6_32_32_32_32_UINT);
        case NM_VTX_FMT_UINT1010102_NORM:  writemask_out = 0xFu; return static_cast<uint32_t>(NMV2_FMT6_10_10_10_2_UNORM);
        case NM_VTX_FMT_INT1010102_NORM:   writemask_out = 0xFu; return 0x39u; /* FMT6_10_10_10_2_SNORM */
        default:                           writemask_out = 0u;   return static_cast<uint32_t>(NMV2_FMT6_NONE);
    }
}

struct CabiPipelineState {
    bool valid = false;
    nmv2_pm4_cabi_draw_state_t tmpl{};
};

struct CabiVfdState {
    uint32_t binding_count = 0u;
    uint32_t attr_count = 0u;
    uint64_t vb_va[16]{};
    uint32_t vb_size[16]{};
    uint32_t vb_stride[16]{};
    uint32_t fetch_instr[16]{};
    uint32_t fetch_step_rate[16]{};
    uint32_t dest_cntl[16]{};
};

struct TileClipRect {
    bool active = false;
    uint32_t x0 = 0u;
    uint32_t y0 = 0u;
    uint32_t x1 = 0u;
    uint32_t y1 = 0u;
};

static uint32_t build_const_spans_fixed(const StageConstShadow &sc,
                                        nmv2_pm4_cabi_const_span_t *out_fixed,
                                        uint32_t fixed_cap,
                                        std::vector<nmv2_pm4_cabi_const_span_t> &overflow) {
    uint32_t cnt = 0u;
    overflow.clear();
    auto push_span = [&](const nmv2_pm4_cabi_const_span_t &sp) {
        if (cnt < fixed_cap) {
            out_fixed[cnt] = sp;
        } else {
            if (cnt == fixed_cap) {
                overflow.assign(out_fixed, out_fixed + fixed_cap);
            }
            overflow.push_back(sp);
        }
        ++cnt;
    };
    if (sc.max_vec4 == 0u) return 0u;
    /* 1. Remaining indirect 4-vec4 blocks FIRST (coalesce contiguous VA blocks) */
    const uint32_t block_lim = std::min<uint32_t>((sc.max_vec4 + 3u) >> 2u, 128u);
    uint32_t b = 0u;
    while (b < block_lim) {
        if (sc.block_indirect_va[b] == 0ULL) { ++b; continue; }
        const uint32_t start_b = b;
        const uint64_t base_va = sc.block_indirect_va[b];
        ++b;
        while (b < block_lim &&
               sc.block_indirect_va[b] == base_va + static_cast<uint64_t>(b - start_b) * 64ULL) {
            ++b;
        }
        nmv2_pm4_cabi_const_span_t sp{};
        sp.dst_vec4 = start_b * 4u;
        sp.count_vec4 = (b - start_b) * 4u;
        sp.dwords = nullptr;
        sp.indirect_va = base_va;
        push_span(sp);
    }
    /* 2. Authoritative direct vec4 spans SECOND (always override partial blocks cleanly) */
    const uint32_t vec_lim = std::min<uint32_t>(sc.max_vec4, 512u);
    uint32_t i = 0u;
    while (i < vec_lim) {
        if (sc.valid_bitmap[i >> 6u] == 0ULL) {
            i = (i + 64u) & ~63u;
            continue;
        }
        const bool set = ((sc.valid_bitmap[i >> 6u] >> (i & 63u)) & 1ULL) != 0ULL;
        if (!set) { ++i; continue; }
        const uint32_t start = i;
        while (i < vec_lim && (((sc.valid_bitmap[i >> 6u] >> (i & 63u)) & 1ULL) != 0ULL)) {
            ++i;
        }
        nmv2_pm4_cabi_const_span_t sp{};
        sp.dst_vec4 = start;
        sp.count_vec4 = i - start;
        sp.dwords = &sc.dwords[start * 4u];
        sp.indirect_va = 0ULL;
        push_span(sp);
    }
    return cnt;
}

struct EmitContext {
    std::vector<uint32_t> words;
    /* fix14 §2 A4: the compute pipeline path re-programmed ten write-once-constant SP registers on
     * every pipeline change (GB7 rotates ~640 pipelines over 13,641 dispatches). They are now
     * emitted once per IB segment; any path that can rewrite them (a 3D draw, which touches
     * SP_PS_WAVE_CNTL and the bindless CS bases) clears the flag again. */
    bool sp_const_regs_emitted = false;
    std::vector<NmIbSegmentDesc> segments;
    std::vector<NmResourceToken> bo_refs;
    std::vector<NmRelocEntry> relocs;
    std::vector<NmFenceDependency> fences;
    std::vector<uint32_t> ib2_words;
    std::vector<NmPm4Ib2Patch> ib2_patches;
    uint32_t cur_seg_start = 0u;
    uint32_t cur_seg_bo_start = 0u;
    uint32_t cur_seg_rel_start = 0u;
    uint32_t cur_seg_flags = 0u;
    uint32_t ib_index = 0u;
    uint32_t max_dwords_per_ib = kDefaultMaxDwordsPerIb;
    uint32_t max_bos_per_ib = kDefaultMaxBosPerIb;
    uint32_t max_relocs_per_ib = kDefaultMaxRelocsPerIb;
    bool skip_reloc_tables = false;
    bool cs_uche_dirty = false;
    bool ccu_or_a2d_dirty = false;
    bool ccu_depth_dirty = false;
    /* MAPS-B5: dynamic clip state (NM_CMD_SET_VIEWPORT_SCISSOR flags + NM_CMD_SET_DEPTH_BIAS),
     * applied per draw over the PSO template; reset per pass in NM_CMD_BEGIN_PASS. */
    bool dyn_neg1_to_1_valid = false;
    uint32_t dyn_neg1_to_1 = 0u;
    bool dyn_clip_valid = false;
    uint32_t dyn_vp_xform_disable = 0u;
    uint32_t dyn_znear_clip_disable = 0u;
    uint32_t dyn_zfar_clip_disable = 0u;
    bool indirect_wfm_done = false;
    bool cp_mem_write_dirty = false;
    bool has_gpu_writes = false;
    bool in_compute_mode = false;
    /* Stage B.3 barrier coalescing state (cleared by any draw/dispatch/blit/mem-write). */
    bool barrier_ccu_cleaned = false;
    bool barrier_uche_cleaned = false;
    bool barrier_uche_invalidated = false;
    bool barrier_cche_invalidated = false;
    bool barrier_wfi_done = false;
    bool sysmem_end_flush_deferred = false;
    /* Stage B.3 O(1) open-addressing BO ref dedup per segment (epoch-cleared, zero alloc). */
    static constexpr uint32_t kBoRefHashSize = 512u;
    struct BoRefHashSlot {
        uint64_t id = 0ULL;
        uint32_t generation = 0u;
        uint32_t epoch = 0u;
    };
    BoRefHashSlot bo_ref_hash[kBoRefHashSize]{};
    uint32_t bo_ref_hash_epoch = 0u;
    bool bo_ref_hash_overflow = false;
    nmv2_bo_t cmd_bo{};
    nmv2_pm4_stream_t stream{};
    std::vector<uint32_t> scratch;
    std::vector<uint32_t> vs_imm_scratch;
    std::vector<uint32_t> fs_imm_scratch;
    std::vector<nmv2_pm4_cabi_const_span_t> vs_spans_overflow;
    std::vector<nmv2_pm4_cabi_const_span_t> fs_spans_overflow;
    std::vector<uint32_t> gmem_ib2_body;
    bool recording_gmem_ib2 = false;
    bool a2d_uche_sync_needed = false;
    uint64_t active_sds_va = 0ULL;
    uint32_t active_sds_dwords = 0u;
    uint64_t bl_gfx_va[8]{};
    uint64_t bl_cs_va[8]{};
    GfxStateShadow gfx{};
    uint32_t pass_seq = 0u;

    void reset_for_new_batch() {
        words.clear();
        sp_const_regs_emitted = false;
        segments.clear();
        bo_refs.clear();
        relocs.clear();
        fences.clear();
        ib2_words.clear();
        ib2_patches.clear();
        cur_seg_start = 0u;
        cur_seg_bo_start = 0u;
        cur_seg_rel_start = 0u;
        cur_seg_flags = 0u;
        ib_index = 0u;
        max_dwords_per_ib = kDefaultMaxDwordsPerIb;
        max_bos_per_ib = kDefaultMaxBosPerIb;
        max_relocs_per_ib = kDefaultMaxRelocsPerIb;
        skip_reloc_tables = false;
        cs_uche_dirty = false;
        ccu_or_a2d_dirty = false;
        ccu_depth_dirty = false;
        dyn_neg1_to_1_valid = false;
        dyn_neg1_to_1 = 0u;
        dyn_clip_valid = false;
        dyn_vp_xform_disable = 0u;
        dyn_znear_clip_disable = 0u;
        dyn_zfar_clip_disable = 0u;
        indirect_wfm_done = false;
        cp_mem_write_dirty = false;
        has_gpu_writes = false;
        in_compute_mode = false;
        barrier_ccu_cleaned = false;
        barrier_uche_cleaned = false;
        barrier_uche_invalidated = false;
        barrier_cche_invalidated = false;
        barrier_wfi_done = false;
        sysmem_end_flush_deferred = false;
        recording_gmem_ib2 = false;
        a2d_uche_sync_needed = false;
        active_sds_va = 0ULL;
        active_sds_dwords = 0u;
        std::memset(bl_gfx_va, 0, sizeof(bl_gfx_va));
        std::memset(bl_cs_va, 0, sizeof(bl_cs_va));
        gfx.bl_dirty_mask = 0xFFu;
        std::memset(gfx.bl_va, 0, sizeof(gfx.bl_va));
        gfx.vs_const.max_vec4 = 0u;
        std::memset(gfx.vs_const.valid_bitmap, 0, sizeof(gfx.vs_const.valid_bitmap));
        std::memset(gfx.vs_const.block_indirect_va, 0, sizeof(gfx.vs_const.block_indirect_va));
        gfx.fs_const.max_vec4 = 0u;
        std::memset(gfx.fs_const.valid_bitmap, 0, sizeof(gfx.fs_const.valid_bitmap));
        std::memset(gfx.fs_const.block_indirect_va, 0, sizeof(gfx.fs_const.block_indirect_va));
        gfx.vs_ubo_mask = 0u;
        gfx.fs_ubo_mask = 0u;
        pass_seq = 0u;
    }
};

thread_local EmitContext t_emit_ctx{};

static inline bool ensure_stream_scratch_capacity(EmitContext &ctx, uint32_t need_extra_words) {
    const uint64_t req64 = static_cast<uint64_t>(ctx.stream.word_count) + static_cast<uint64_t>(need_extra_words);
    if (req64 > static_cast<uint64_t>(ctx.max_dwords_per_ib)) {
        return false;
    }
    const uint32_t req = static_cast<uint32_t>(req64);
    if (req <= ctx.stream.word_capacity) {
        return true;
    }
    if (!ctx.recording_gmem_ib2) {
        uint64_t new_cap64 = std::max<uint64_t>(ctx.scratch.size(), kInitialScratchDwords);
        while (new_cap64 < req64) {
            new_cap64 = std::min<uint64_t>(new_cap64 * 2ULL, static_cast<uint64_t>(ctx.max_dwords_per_ib));
            if (new_cap64 < req64 && new_cap64 == static_cast<uint64_t>(ctx.max_dwords_per_ib)) break;
        }
        if (new_cap64 < req64) return false;
        ctx.scratch.resize(static_cast<size_t>(new_cap64));
        ctx.stream.words = ctx.scratch.data();
        ctx.stream.word_capacity = static_cast<uint32_t>(ctx.scratch.size());
    } else {
        uint64_t new_cap64 = std::max<uint64_t>(ctx.gmem_ib2_body.size(), kInitialScratchDwords);
        while (new_cap64 < req64) {
            new_cap64 = std::min<uint64_t>(new_cap64 * 2ULL, static_cast<uint64_t>(ctx.max_dwords_per_ib));
            if (new_cap64 < req64 && new_cap64 == static_cast<uint64_t>(ctx.max_dwords_per_ib)) break;
        }
        if (new_cap64 < req64) return false;
        ctx.gmem_ib2_body.resize(static_cast<size_t>(new_cap64));
        ctx.stream.words = ctx.gmem_ib2_body.data();
        ctx.stream.word_capacity = static_cast<uint32_t>(ctx.gmem_ib2_body.size());
    }
    return true;
}

static inline void reset_barrier_satisfied(EmitContext &ctx) {
    ctx.barrier_ccu_cleaned = false;
    ctx.barrier_uche_cleaned = false;
    ctx.barrier_uche_invalidated = false;
    ctx.barrier_cche_invalidated = false;
    ctx.barrier_wfi_done = false;
}

static inline uint32_t bo_ref_hash_slot(const NmResourceToken &tok, uint32_t mask) {
    uint64_t h = (tok.id * 0x9E3779B97F4A7C15ULL) ^
                 (static_cast<uint64_t>(tok.generation) * 0xBF58476D1CE4E5B9ULL);
    h ^= h >> 32u;
    return static_cast<uint32_t>(h) & mask;
}

static nmv2_status_t begin_segment(EmitContext &ctx) {
    ctx.cur_seg_start = static_cast<uint32_t>(ctx.words.size());
    ctx.cur_seg_bo_start = static_cast<uint32_t>(ctx.bo_refs.size());
    ctx.cur_seg_rel_start = static_cast<uint32_t>(ctx.relocs.size());
    ctx.cur_seg_flags = NM_IB_SEG_REQUIRES_STATE_RESTORE;
    ctx.cs_uche_dirty = false;
    ctx.ccu_or_a2d_dirty = false;
    ctx.ccu_depth_dirty = false;
    ctx.cp_mem_write_dirty = false;
    ctx.has_gpu_writes = false;
    ctx.in_compute_mode = false;
    reset_barrier_satisfied(ctx);
    ctx.gfx.bl_dirty_mask = 0xFFu;
    ctx.bo_ref_hash_epoch += 1u;
    if (ctx.bo_ref_hash_epoch == 0u) {
        std::memset(ctx.bo_ref_hash, 0, sizeof(ctx.bo_ref_hash));
        ctx.bo_ref_hash_epoch = 1u;
    }
    ctx.bo_ref_hash_overflow = false;
    ctx.active_sds_va = 0ULL;
    ctx.active_sds_dwords = 0u;
    const uint32_t init_cap = std::min<uint32_t>(
        ctx.max_dwords_per_ib,
        std::max<uint32_t>(static_cast<uint32_t>(ctx.scratch.size()), kInitialScratchDwords));
    if (ctx.scratch.size() < init_cap) {
        ctx.scratch.resize(init_cap);
    }
    ctx.cmd_bo.handle = 1ULL;
    ctx.cmd_bo.iova = UINT64_C(0x20000000) + static_cast<uint64_t>(ctx.ib_index) * 0x100000ULL;
    ctx.cmd_bo.size = static_cast<uint64_t>(ctx.max_dwords_per_ib) * 4ULL;
    nmv2_pm4_init(&ctx.stream, ctx.scratch.data(), static_cast<uint32_t>(ctx.scratch.size()),
                  &ctx.cmd_bo, ctx.cmd_bo.iova);
    /* Fresh IB segment: the preamble below re-programs SP_MODE_CNTL, so the hoisted compute
     * constants must be emitted again inside this segment. */
    ctx.sp_const_regs_emitted = false;
    nmv2_status_t st = nmv2_pm4_emit_preamble_a830(&ctx.stream, 0ULL, 0ULL);
    if (st != NMV2_OK) return st;
    return emit_gen8_silicon_invariants(&ctx.stream);
}

static NmEmitStatus flush_segment(EmitContext &ctx) {
    if (ctx.stream.word_count == 0u) return NM_EMIT_OK;
    /* Stage B.3 (segment-end CCU + UCHE clean, Turnip vkEndCommandBuffer parity):
     * Next IB1 segment (this or another process) opens with CCU_INVALIDATE_COLOR/DEPTH;
     * always clean dirty CCU color/depth (out-of-pass A2D blits / SYSMEM passes) AND UCHE
     * before closing a top-level segment so DRAM/SLC observes every write coherently.
     */
    const bool has_uncleaned_blit =
        ((ctx.cur_seg_flags & NM_IB_SEG_CONTAINS_BLIT) != 0u) && !ctx.barrier_ccu_cleaned && ctx.ccu_or_a2d_dirty;
    const bool need_ccu_color = (ctx.ccu_or_a2d_dirty && !ctx.barrier_ccu_cleaned) || has_uncleaned_blit;
    const bool need_ccu_depth = ctx.ccu_depth_dirty && !ctx.barrier_ccu_cleaned;
    const bool need_uche = (ctx.cs_uche_dirty || ctx.cp_mem_write_dirty || ctx.has_gpu_writes ||
                            need_ccu_color || need_ccu_depth) &&
                           !ctx.barrier_uche_cleaned;
    if (ctx.sysmem_end_flush_deferred &&
        ctx.stream.word_count + 24u <= ctx.max_dwords_per_ib &&
        ensure_stream_scratch_capacity(ctx, 24u)) {
        ctx.cur_seg_flags |= NM_IB_SEG_HAS_POST_BARRIER;
        (void)nmv2_pm4_emit_rb_to_tpl1_barrier(&ctx.stream, need_ccu_color, need_ccu_depth, true, true);
        ctx.cs_uche_dirty = false;
        ctx.cp_mem_write_dirty = false;
        ctx.ccu_or_a2d_dirty = false;
        ctx.a2d_uche_sync_needed = false;
        ctx.ccu_depth_dirty = false;
        ctx.has_gpu_writes = false;
        ctx.sysmem_end_flush_deferred = false;
        ctx.barrier_ccu_cleaned = true;
        ctx.barrier_uche_cleaned = true;
        ctx.barrier_uche_invalidated = true;
        ctx.barrier_cche_invalidated = true;
        ctx.barrier_wfi_done = true;
    } else if (!ctx.sysmem_end_flush_deferred &&
               (need_ccu_color || need_ccu_depth || need_uche) &&
               ctx.stream.word_count + 24u <= ctx.max_dwords_per_ib &&
               ensure_stream_scratch_capacity(ctx, 24u)) {
        ctx.cur_seg_flags |= NM_IB_SEG_HAS_POST_BARRIER;
        (void)nmv2_pm4_emit_segment_end_clean(&ctx.stream, need_ccu_color, need_ccu_depth, need_uche);
        ctx.cs_uche_dirty = false;
        ctx.cp_mem_write_dirty = false;
        ctx.ccu_or_a2d_dirty = false;
        ctx.a2d_uche_sync_needed = false;
        ctx.ccu_depth_dirty = false;
        ctx.has_gpu_writes = false;
        ctx.barrier_ccu_cleaned = true;
        ctx.barrier_uche_cleaned = true;
        ctx.barrier_uche_invalidated = need_uche || ctx.barrier_uche_invalidated;
        ctx.barrier_cche_invalidated = need_uche || ctx.barrier_cche_invalidated;
        ctx.barrier_wfi_done = true;
    }
    uint32_t pkt_cnt = 0u;
    /* fix14 §2 A4: the O(N) packet walk over the whole segment is pure debug scaffolding on the
     * 13,641-submit GB7 hot path, so production only runs it when explicitly asked
     * (NM_V2_PM4_VALIDATE=1). Host unit tests keep it fully ON by default (`NM_V2_HOST_TEST`), so
     * every emitted PM4 packet stays covered by the host gate; `NM_V2_PM4_VALIDATE=0` still opts out. */
    static const bool sPm4Validate = []() {
        const char *e = std::getenv("NM_V2_PM4_VALIDATE");
#if defined(NM_V2_HOST_TEST)
        return e ? (e[0] == '1') : true;
#else
        return e && e[0] == '1';
#endif
    }();
    if (sPm4Validate) {
        const nmv2_status_t vst = nmv2_pm4_validate(ctx.stream.words, ctx.stream.word_count, &pkt_cnt);
        if (vst != NMV2_OK) {
            return map_nmv2_status(vst);
        }
    } else {
        (void)pkt_cnt;
    }
    ctx.words.insert(ctx.words.end(), ctx.stream.words, ctx.stream.words + ctx.stream.word_count);
    NmIbSegmentDesc seg{};
    seg.ib_index = ctx.ib_index++;
    seg.word_offset = ctx.cur_seg_start;
    seg.word_count = ctx.stream.word_count;
    seg.bo_ref_start = ctx.cur_seg_bo_start;
    seg.bo_ref_count = static_cast<uint32_t>(ctx.bo_refs.size()) - ctx.cur_seg_bo_start;
    seg.reloc_start = ctx.cur_seg_rel_start;
    seg.reloc_count = static_cast<uint32_t>(ctx.relocs.size()) - ctx.cur_seg_rel_start;
    seg.flags = ctx.cur_seg_flags;
    ctx.segments.push_back(seg);
    ctx.stream.word_count = 0u;
    return NM_EMIT_OK;
}

static void add_cmd_refs(EmitContext &ctx,
                         const NmCommandRecord &cmd,
                         const NmResourceDescriptor *resources,
                         uint32_t res_count) {
    if (ctx.skip_reloc_tables) return;
    const uint32_t mask = EmitContext::kBoRefHashSize - 1u;
    for (uint32_t i = 0u; i < cmd.resource_count; ++i) {
        const uint32_t ridx = cmd.resource_start + i;
        if (ridx >= res_count) continue;
        const NmResourceToken &tok = resources[ridx].token;
        if (!ctx.bo_ref_hash_overflow) {
            uint32_t idx = bo_ref_hash_slot(tok, mask);
            bool handled = false;
            for (uint32_t probe = 0u; probe < EmitContext::kBoRefHashSize; ++probe) {
                auto &slot = ctx.bo_ref_hash[idx];
                if (slot.epoch != ctx.bo_ref_hash_epoch) {
                    slot.id = tok.id;
                    slot.generation = tok.generation;
                    slot.epoch = ctx.bo_ref_hash_epoch;
                    ctx.bo_refs.push_back(tok);
                    const uint32_t cur_seg_bos = static_cast<uint32_t>(ctx.bo_refs.size()) - ctx.cur_seg_bo_start;
                    if (cur_seg_bos >= (EmitContext::kBoRefHashSize / 2u)) {
                        ctx.bo_ref_hash_overflow = true;
                    }
                    handled = true;
                    break;
                }
                if (slot.id == tok.id && slot.generation == tok.generation) {
                    handled = true;
                    break;
                }
                idx = (idx + 1u) & mask;
            }
            if (handled) continue;
            ctx.bo_ref_hash_overflow = true;
        }
        bool exists = false;
        for (uint32_t b = ctx.cur_seg_bo_start; b < ctx.bo_refs.size(); ++b) {
            if (ctx.bo_refs[b].id == tok.id && ctx.bo_refs[b].generation == tok.generation) {
                exists = true;
                break;
            }
        }
        if (!exists) ctx.bo_refs.push_back(tok);
    }
}

static NmEmitStatus ensure_room_or_split(EmitContext &ctx, uint32_t need_dwords, uint32_t new_bos) {
    const uint32_t cur_bos = static_cast<uint32_t>(ctx.bo_refs.size()) - ctx.cur_seg_bo_start;
    /* Stage B.3: Always reserve 24 dwords of tail headroom for flush_segment's CCU + UCHE clean. */
    if (static_cast<uint64_t>(ctx.stream.word_count) + static_cast<uint64_t>(need_dwords) + 24ULL <=
            static_cast<uint64_t>(ctx.max_dwords_per_ib) &&
        cur_bos + new_bos <= ctx.max_bos_per_ib) {
        if (!ensure_stream_scratch_capacity(ctx, need_dwords + 24u)) {
            return NM_EMIT_ERR_OUT_OF_CAPACITY;
        }
        return NM_EMIT_OK;
    }
    NmEmitStatus st = flush_segment(ctx);
    if (st != NM_EMIT_OK) return st;
    const nmv2_status_t bst = begin_segment(ctx);
    if (bst != NMV2_OK) return map_nmv2_status(bst);
    if (!ensure_stream_scratch_capacity(ctx, need_dwords + 24u)) {
        return NM_EMIT_ERR_OUT_OF_CAPACITY;
    }
    return NM_EMIT_OK;
}

static NmEmitStatus flush_deferred_sysmem_if_needed(EmitContext &ctx) {
    if (!ctx.sysmem_end_flush_deferred) {
        return NM_EMIT_OK;
    }
    const NmEmitStatus rst = ensure_room_or_split(ctx, 24u, 0u);
    if (rst != NM_EMIT_OK) {
        return rst;
    }
    if (!ctx.sysmem_end_flush_deferred) {
        /* ensure_room_or_split already flushed the previous segment cleanly. */
        return NM_EMIT_OK;
    }
    const bool clean_ccu_c = ctx.ccu_or_a2d_dirty || !ctx.barrier_ccu_cleaned;
    const bool clean_ccu_d = ctx.ccu_depth_dirty;
    const nmv2_status_t bst = nmv2_pm4_emit_rb_to_tpl1_barrier(
        &ctx.stream, clean_ccu_c, clean_ccu_d, true, true);
    if (bst != NMV2_OK) {
        return map_nmv2_status(bst);
    }
    ctx.cur_seg_flags |= NM_IB_SEG_HAS_POST_BARRIER;
    ctx.ccu_or_a2d_dirty = false;
    ctx.a2d_uche_sync_needed = false;
    ctx.ccu_depth_dirty = false;
    ctx.cs_uche_dirty = false;
    ctx.has_gpu_writes = false;
    ctx.sysmem_end_flush_deferred = false;
    ctx.barrier_ccu_cleaned = true;
    ctx.barrier_uche_cleaned = true;
    ctx.barrier_uche_invalidated = true;
    ctx.barrier_cche_invalidated = true;
    ctx.barrier_wfi_done = true;
    return NM_EMIT_OK;
}

/* D-1 domain-crossing handoffs:
 * 1) CCU -> ME/UCHE (`CP_MEM_TO_MEM` / `CP_MEM_WRITE`): flush AND invalidate dirty CCU lines so
 *    subsequent CCU eviction or A2D RMW can never overwrite or shadow ME writes on shared 64B lines.
 * 2) ME/UCHE -> CCU (`nmv2_pm4_emit_blit_2d_surfaces` / `nmv2_pm4_emit_clear_2d`): clean AND
 *    invalidate UCHE whenever ME or compute dirtied UCHE/DRAM so A2D reads fresh staging data and
 *    UCHE cannot later evict stale lines over A2D's destination. Zero packets on same-domain runs. */
static NmEmitStatus flush_ccu_before_me_write(EmitContext &ctx) {
    if (!ctx.ccu_or_a2d_dirty && !ctx.ccu_depth_dirty) {
        return NM_EMIT_OK;
    }
    const NmEmitStatus rst = ensure_room_or_split(ctx, 24u, 0u);
    if (rst != NM_EMIT_OK) return rst;
    if (!ctx.ccu_or_a2d_dirty && !ctx.ccu_depth_dirty) {
        return NM_EMIT_OK;
    }
    const nmv2_status_t bst = nmv2_pm4_emit_gmem_sysmem_barrier(
        &ctx.stream, false, ctx.ccu_or_a2d_dirty, ctx.ccu_depth_dirty, false);
    if (bst != NMV2_OK) return map_nmv2_status(bst);
    ctx.cur_seg_flags |= NM_IB_SEG_HAS_POST_BARRIER;
    ctx.ccu_or_a2d_dirty = false;
    ctx.a2d_uche_sync_needed = false;
    ctx.ccu_depth_dirty = false;
    ctx.sysmem_end_flush_deferred = false;
    ctx.barrier_ccu_cleaned = true;
    ctx.barrier_wfi_done = true;
    return NM_EMIT_OK;
}

static NmEmitStatus flush_uche_before_a2d(EmitContext &ctx) {
    if (!ctx.cp_mem_write_dirty && !ctx.cs_uche_dirty) {
        return NM_EMIT_OK;
    }
    const NmEmitStatus rst = ensure_room_or_split(ctx, 24u, 0u);
    if (rst != NM_EMIT_OK) return rst;
    if (!ctx.cp_mem_write_dirty && !ctx.cs_uche_dirty) {
        return NM_EMIT_OK;
    }
    const nmv2_status_t bst = nmv2_pm4_emit_rb_to_tpl1_barrier(
        &ctx.stream, false, false, true, true);
    if (bst != NMV2_OK) return map_nmv2_status(bst);
    ctx.cur_seg_flags |= NM_IB_SEG_HAS_POST_BARRIER;
    ctx.cp_mem_write_dirty = false;
    ctx.cs_uche_dirty = false;
    ctx.barrier_uche_cleaned = true;
    ctx.barrier_uche_invalidated = true;
    ctx.barrier_cche_invalidated = true;
    ctx.barrier_wfi_done = true;
    return NM_EMIT_OK;
}

static NmEmitStatus emit_mem_write_u32_ctx(EmitContext &ctx,
                                           uint64_t dst_va,
                                           uint64_t size_bytes,
                                           uint32_t fill_dw) {
    if (dst_va == 0ULL || (dst_va & 3ULL) != 0ULL || size_bytes == 0ULL || (size_bytes & 3ULL) != 0ULL) {
        return NM_EMIT_ERR_INVALID_ARGUMENT;
    }
    /* Fast hardware A2D fill for 64B-aligned >=4 KiB solid fills (avoids IB overflow on multi-MB fills). */
    const uint8_t b0 = static_cast<uint8_t>(fill_dw & 0xFFu);
    const bool uniform_byte = (fill_dw == (static_cast<uint32_t>(b0) * 0x01010101u));
    uint64_t cur_dst = dst_va;
    uint64_t rem = size_bytes;
    if (uniform_byte && rem >= 4096ULL) {
        const uint64_t head = (64ULL - (cur_dst & 63ULL)) & 63ULL;
        if (head > 0ULL && head <= rem) {
            const NmEmitStatus fst = flush_ccu_before_me_write(ctx);
            if (fst != NM_EMIT_OK) return fst;
            const NmEmitStatus hst = ensure_room_or_split(ctx, 24u, 0u);
            if (hst != NM_EMIT_OK) return hst;
            const nmv2_status_t st = emit_mem_write_u32(&ctx.stream, cur_dst, head, fill_dw);
            if (st != NMV2_OK) return map_nmv2_status(st);
            ctx.cp_mem_write_dirty = true;
            ctx.cs_uche_dirty = true;
            ctx.has_gpu_writes = true;
            cur_dst += head;
            rem -= head;
        }
        if (rem >= 4096ULL) {
            const NmEmitStatus ust = flush_uche_before_a2d(ctx);
            if (ust != NM_EMIT_OK) return ust;
        }
        const float ch = static_cast<float>(b0) / 255.0f;
        const float rgba[4] = { ch, ch, ch, ch };
        while (rem >= 4096ULL) {
            const uint32_t row_bytes = 4096u; /* 1024 RGBA8 px */
            const uint32_t height = static_cast<uint32_t>(std::min<uint64_t>(rem / row_bytes, 4096ULL));
            const uint64_t chunk_bytes = static_cast<uint64_t>(row_bytes) * static_cast<uint64_t>(height);
            const NmEmitStatus bst = ensure_room_or_split(ctx, 96u, 0u);
            if (bst != NM_EMIT_OK) return bst;
            nmv2_bo_t dbo{};
            dbo.handle = 1ULL;
            dbo.iova = cur_dst;
            nmv2_surface_desc_t surf{};
            surf.bo = &dbo;
            surf.width = row_bytes / 4u;
            surf.height = height;
            surf.stride_bytes = row_bytes;
            surf.format = NMV2_FMT_RGBA8_UNORM;
            surf.sample_count = 1u;
            nmv2_rect_t rect{0u, 0u, surf.width, surf.height};
            const nmv2_status_t cst = nmv2_pm4_emit_clear_2d(&ctx.stream, &surf, &rect, rgba);
            if (cst != NMV2_OK) return map_nmv2_status(cst);
            ctx.ccu_or_a2d_dirty = true;
            ctx.a2d_uche_sync_needed = true;
            ctx.has_gpu_writes = true;
            ctx.in_compute_mode = false;
            cur_dst += chunk_bytes;
            rem -= chunk_bytes;
        }
    }
    const uint64_t total_dw = rem / 4ULL;
    if (total_dw > 0ULL) {
        const NmEmitStatus fst = flush_ccu_before_me_write(ctx);
        if (fst != NM_EMIT_OK) return fst;
    }
    uint64_t written = 0ULL;
    uint32_t pkt[2 + 64]{};
    while (written < total_dw) {
        const uint32_t chunk = static_cast<uint32_t>(std::min<uint64_t>(total_dw - written, 64ULL));
        const NmEmitStatus bst = ensure_room_or_split(ctx, 4u + chunk, 0u);
        if (bst != NM_EMIT_OK) return bst;
        const uint64_t cur = cur_dst + written * 4ULL;
        pkt[0] = static_cast<uint32_t>(cur & 0xFFFFFFFFULL);
        pkt[1] = static_cast<uint32_t>(cur >> 32u);
        for (uint32_t k = 0u; k < chunk; ++k) pkt[2u + k] = fill_dw;
        const nmv2_status_t st = nmv2_pm4_emit_pkt7(&ctx.stream, NMV2_CP_MEM_WRITE, pkt, 2u + chunk);
        if (st != NMV2_OK) return map_nmv2_status(st);
        ctx.cp_mem_write_dirty = true;
        ctx.cs_uche_dirty = true;
        ctx.has_gpu_writes = true;
        written += chunk;
    }
    return NM_EMIT_OK;
}

static NmEmitStatus emit_mem_copy_m2m_chunked(EmitContext &ctx,
                                              uint64_t src_va,
                                              uint64_t dst_va,
                                              uint64_t size_bytes) {
    if (size_bytes > 0ULL) {
        const NmEmitStatus fst = flush_ccu_before_me_write(ctx);
        if (fst != NM_EMIT_OK) return fst;
    }
    uint64_t copied = 0ULL;
    while (copied < size_bytes) {
        const NmEmitStatus bst = ensure_room_or_split(ctx, 12u, 0u);
        if (bst != NM_EMIT_OK) return bst;
        const bool is_64 = (((src_va + copied) & 7ULL) == 0ULL) &&
                           (((dst_va + copied) & 7ULL) == 0ULL) &&
                           ((size_bytes - copied) >= 8ULL);
        const uint64_t step = is_64 ? 8ULL : 4ULL;
        const uint64_t d = dst_va + copied;
        const uint64_t s = src_va + copied;
        uint32_t pkt[5] = {
            (is_64 ? (1u << 29u) : 0u) | ((copied == 0ULL) ? (1u << 30u) : 0u),
            static_cast<uint32_t>(d & 0xFFFFFFFFULL),
            static_cast<uint32_t>(d >> 32u),
            static_cast<uint32_t>(s & 0xFFFFFFFFULL),
            static_cast<uint32_t>(s >> 32u)
        };
        const nmv2_status_t st = nmv2_pm4_emit_pkt7(&ctx.stream, PM4_A830_PKT_CP_MEM_TO_MEM, pkt, 5u);
        if (st != NMV2_OK) return map_nmv2_status(st);
        ctx.cp_mem_write_dirty = true;
        ctx.cs_uche_dirty = true;
        ctx.has_gpu_writes = true;
        copied += step;
    }
    return NM_EMIT_OK;
}

static NmEmitStatus emit_mem_copy_ctx(EmitContext &ctx,
                                      uint64_t src_va,
                                      uint64_t dst_va,
                                      uint64_t size_bytes) {
    if (src_va == 0ULL || dst_va == 0ULL || (src_va & 3ULL) != 0ULL ||
        (dst_va & 3ULL) != 0ULL || size_bytes == 0ULL || (size_bytes & 3ULL) != 0ULL) {
        return NM_EMIT_ERR_INVALID_ARGUMENT;
    }
    /* Stage B.2: Hardware A2D 2D blit for >=64B copies with matching mod-64 alignment
     * (matches pm4-a740/src/emitter.cpp:6443: RGBA32_UINT 16B/px, up to 16 MiB per blit
     * in ~70 dwords, preventing the >21 KiB CP_MEM_TO_MEM IB overflow in GB7 302/405/505).
     */
    if (size_bytes >= 64ULL && ((src_va & 63ULL) == (dst_va & 63ULL))) {
        uint64_t cur_src = src_va;
        uint64_t cur_dst = dst_va;
        uint64_t rem = size_bytes;
        const uint64_t head = (64ULL - (cur_dst & 63ULL)) & 63ULL;
        if (head > 0ULL && head <= rem) {
            const NmEmitStatus hst = emit_mem_copy_m2m_chunked(ctx, cur_src, cur_dst, head);
            if (hst != NM_EMIT_OK) return hst;
            cur_src += head;
            cur_dst += head;
            rem -= head;
        }
        if (rem >= 64ULL) {
            const NmEmitStatus ust = flush_uche_before_a2d(ctx);
            if (ust != NM_EMIT_OK) return ust;
        }
        while (rem >= 64ULL) {
            uint32_t row_bytes = 0u;
            uint32_t height = 1u;
            if (rem >= 4096ULL) {
                row_bytes = 4096u;
                height = static_cast<uint32_t>(std::min<uint64_t>(rem / 4096ULL, 4096ULL));
            } else {
                row_bytes = static_cast<uint32_t>(rem & ~63ULL);
                height = 1u;
            }
            const uint32_t width = row_bytes / 16u; /* NMV2_FMT_RGBA32_UINT = 16 B/px */
            const uint64_t chunk_bytes = static_cast<uint64_t>(row_bytes) * static_cast<uint64_t>(height);
            const NmEmitStatus bst = ensure_room_or_split(ctx, 112u, 0u);
            if (bst != NM_EMIT_OK) return bst;
            nmv2_bo_t sbo{}, dbo{};
            sbo.handle = 1ULL; sbo.iova = cur_src;
            dbo.handle = 2ULL; dbo.iova = cur_dst;
            nmv2_surface_desc_t ss{}, ds{};
            ss.bo = &sbo; ss.width = width; ss.height = height; ss.stride_bytes = row_bytes; ss.format = NMV2_FMT_RGBA32_UINT; ss.sample_count = 1u;
            ds.bo = &dbo; ds.width = width; ds.height = height; ds.stride_bytes = row_bytes; ds.format = NMV2_FMT_RGBA32_UINT; ds.sample_count = 1u;
            nmv2_rect_t r{0u, 0u, width, height};
            const nmv2_status_t ast = nmv2_pm4_emit_blit_2d_surfaces(&ctx.stream, &ss, &r, &ds, &r, false);
            if (ast != NMV2_OK) return map_nmv2_status(ast);
            ctx.ccu_or_a2d_dirty = true;
            ctx.a2d_uche_sync_needed = true;
            ctx.has_gpu_writes = true;
            ctx.in_compute_mode = false;
            cur_src += chunk_bytes;
            cur_dst += chunk_bytes;
            rem -= chunk_bytes;
        }
        if (rem > 0ULL) {
            return emit_mem_copy_m2m_chunked(ctx, cur_src, cur_dst, rem);
        }
        return NM_EMIT_OK;
    }
    return emit_mem_copy_m2m_chunked(ctx, src_va, dst_va, size_bytes);
}

/* fix16 Bug2: exact dwords one draw's CABi state emission costs. Mirrors the encoder's
 * emit_cabi_const_spans / emit_cabi_ubos / bindless re-sync packet sizes so
 * ensure_room_or_split never under-reserves. WebKit.GPU's 5624-draw sysmem batch died
 * with NMV2_ERR_CAPACITY (-11) because the draw path had no per-draw split at all — the
 * pass-entry estimate (4 Carbon §2d-2) only pre-flushes once, and one segment cannot
 * hold a multi-thousand-draw pass. With the default 16384-dword segment the worst legal
 * draw (512 fragmented vec4/stage constants + every bounded term below) still fits. */
static uint32_t stage_const_span_dwords(const StageConstShadow &sc, uint32_t pso_constlen)
{
    /* Same limit formula the encoder applies before emitting stage constants. */
    uint32_t limit = pso_constlen;
    if (sc.max_vec4 > limit) limit = sc.max_vec4;
    limit = (limit + 3u) & ~3u;
    if (limit < 8u) limit = 8u;
    uint32_t dw = 0u;
    /* Indirect blocks (build_const_spans part 1): one coalesced span = one 4-dword packet. */
    uint32_t b = 0u;
    while (b < 128u) {
        if (sc.block_indirect_va[b] == 0ULL) { ++b; continue; }
        const uint32_t start = b;
        const uint64_t base = sc.block_indirect_va[b];
        ++b;
        while (b < 128u && sc.block_indirect_va[b] == base + static_cast<uint64_t>(b - start) * 64ULL) ++b;
        if (start * 4u < limit) dw += 4u;
    }
    /* Direct runs (part 2): 4 dwords per vec4 + one 4-dword packet header per 128-vec4 chunk. */
    uint32_t i = 0u;
    while (i < 512u) {
        if (((sc.valid_bitmap[i >> 6u] >> (i & 63u)) & 1ULL) == 0ULL) { ++i; continue; }
        const uint32_t start = i;
        while (i < 512u && ((sc.valid_bitmap[i >> 6u] >> (i & 63u)) & 1ULL) != 0ULL) ++i;
        if (start >= limit) continue;
        uint32_t eff = i - start;
        if (start + eff > limit) eff = limit - start;
        dw += eff * 4u + 4u * ((eff + 127u) / 128u);
    }
    return dw;
}

static uint32_t estimate_draw_ib_dwords(EmitContext &ctx, const nmv2_draw_desc_t &draw,
                                        const CabiVfdState *vfd_st, const PassFbFetchInfo *fb_info)
{
    /* Fixed draw-state emission: SP/RB config registers, the blend state (the cabi MRT
     * synthesis always sets color_blend_mask bit 0, so the encoder's blend-on path runs),
     * depth-stencil state, VPC/PFT setup, the draw packets and the segment-tail barriers.
     * Host-measured at 333 dwords per indexed draw (pm4_a830_flex_test, 2026-12-21); 640
     * keeps a ~2x margin for the depth/VFD-less variants the variable terms below do not
     * see. The split site adds 256 more for the continuation rp_begin + the rp_end reserve
     * (fix16 R2 B2-B1/B2-NB1). Over-reserving only splits a segment earlier — never
     * under-reserving. */
    uint32_t dw = 640u;
    /* Bindless re-sync: a fresh segment marks all 8 slots dirty (begin_segment). */
    if (ctx.gfx.bl_dirty_mask != 0u) dw += 8u * 6u + 8u;
    /* UBO descriptors: emit_cabi_ubos costs 6 dwords per set slot (mask-driven). */
    dw += 6u * static_cast<uint32_t>(__builtin_popcount(ctx.gfx.vs_ubo_mask));
    if (draw.fs) dw += 6u * static_cast<uint32_t>(__builtin_popcount(ctx.gfx.fs_ubo_mask));
    /* Stage constants: exact span sizing — the only unbounded term (512-vec4/stage cap). */
    dw += stage_const_span_dwords(ctx.gfx.vs_const, draw.vs ? draw.vs->constlen_vec4 : 0u);
    if (draw.fs) dw += stage_const_span_dwords(ctx.gfx.fs_const, draw.fs->constlen_vec4);
    /* Stage textures/samplers: mask-driven; zero on today's producers, bounded for the contract. */
    dw += 64u * static_cast<uint32_t>(__builtin_popcount(draw.fs_texture_mask));
    dw += 32u * static_cast<uint32_t>(__builtin_popcount(draw.fs_sampler_mask));
    /* VFD binding/attribute fetch state (fix16 R2 B2-NB1: 5 dwords per binding and per
     * attribute plus a fixed header — the encoder's VFD emission at 16 bindings + 16
     * attributes costs 171 dwords, this reserves 176; both counts <= 16, validated at
     * bind). */
    if (vfd_st && (vfd_st->binding_count > 0u || vfd_st->attr_count > 0u)) {
        dw += 16u + 5u * vfd_st->binding_count + 5u * vfd_st->attr_count;
    }
    /* fb_fetch: per-draw sampler-base + patch bookkeeping (the IB2 block itself is
     * batch-level and resolved per segment by the patch table). */
    if (fb_info && fb_info->active && fb_info->ib2_base_off != UINT32_MAX) dw += 8u * 20u + 16u;
    if (!draw.is_indirect && draw.primitive_type == NMV2_PRIM_TRIANGLE && draw.vertex_count > 65535u) {
        const uint64_t chunks = (static_cast<uint64_t>(draw.vertex_count) + 49151ULL) / 49152ULL;
        dw += static_cast<uint32_t>(std::min<uint64_t>(chunks * 32ULL, 131072ULL));
    }
    return dw;
}

static nmv2_status_t emit_configured_draw_a830(EmitContext &ctx,
                                               nmv2_draw_desc_t &draw,
                                               const PassFbFetchInfo *fb_info,
                                               const CabiPipelineState *pipe_st,
                                               const CabiVfdState *vfd_st,
                                               uint32_t pass_idx,
                                               uint32_t &draw_idx,
                                               uint8_t skip_pso_immutable = 0u,
                                               uint8_t skip_sp_config = 0u) {
    if (!ensure_stream_scratch_capacity(ctx, estimate_draw_ib_dwords(ctx, draw, vfd_st, fb_info) + 32u)) {
        return NMV2_ERR_CAPACITY;
    }
    /* 1. Sync dirty GFX bindless bases BEFORE SP_UPDATE_CNTL (zero SP_UPDATE_CNTL here!) */
    bool wrote_bl = false;
    for (uint32_t sl = 0u; sl < 8u; ++sl) {
        if ((ctx.gfx.bl_dirty_mask & static_cast<uint8_t>(1u << sl)) != 0u &&
            ctx.gfx.bl_va[sl] != 0ULL) {
            if ((ctx.gfx.bl_va[sl] & 0x3FULL) != 0ULL) return NMV2_ERR_INVALID_ARG;
            const uint64_t encoded = pm4_a830_pack_bindless_base_desc(
                ctx.gfx.bl_va[sl], PM4_A830_BINDLESS_DESC_64B);
            nmv2_status_t bst = nmv2_pm4_emit_reg64(
                &ctx.stream, PM4_A830_REG_SP_GFX_BINDLESS_BASE(sl), encoded);
            if (bst != NMV2_OK) return bst;
            wrote_bl = true;
        }
    }
    if (wrote_bl) {
        nmv2_status_t ist = nmv2_pm4_emit_reg(
            &ctx.stream, PM4_A830_REG_SP_GFX_BINDLESS_INVALIDATE, 1u);
        if (ist != NMV2_OK) return ist;
    }
    ctx.gfx.bl_dirty_mask = 0u;

    /* 2. Build CABI delayed state payload on stack-first spans (0 heap allocs per draw!) */
    nmv2_pm4_cabi_const_span_t vs_spans_fixed[32];
    nmv2_pm4_cabi_const_span_t fs_spans_fixed[32];
    const uint32_t vs_span_cnt = build_const_spans_fixed(
        ctx.gfx.vs_const, vs_spans_fixed, 32u, ctx.vs_spans_overflow);
    const uint32_t fs_span_cnt = build_const_spans_fixed(
        ctx.gfx.fs_const, fs_spans_fixed, 32u, ctx.fs_spans_overflow);

    nmv2_pm4_cabi_draw_state_t cabi{};
    if (pipe_st && pipe_st->valid) {
        cabi = pipe_st->tmpl;
    }
    cabi.skip_pso_immutable = skip_pso_immutable;
    cabi.skip_sp_config = skip_sp_config;
    /* MAPS-B5: dynamic clip state (viewport flags / SET_DEPTH_BIAS) over the PSO template. */
    if (ctx.dyn_neg1_to_1_valid) {
        cabi.depth_clip_neg1_to_1 =
            static_cast<uint8_t>(cabi.depth_clip_neg1_to_1 | ctx.dyn_neg1_to_1);
    }
    if (ctx.dyn_clip_valid) {
        cabi.vp_xform_disable = static_cast<uint8_t>(ctx.dyn_vp_xform_disable);
        cabi.znear_clip_disable = static_cast<uint8_t>(ctx.dyn_znear_clip_disable);
        cabi.zfar_clip_disable = static_cast<uint8_t>(ctx.dyn_zfar_clip_disable);
    }
    cabi.vs_const_spans = (vs_span_cnt == 0u)
        ? nullptr
        : ((vs_span_cnt <= 32u) ? vs_spans_fixed : ctx.vs_spans_overflow.data());
    cabi.vs_const_span_count = vs_span_cnt;
    cabi.vs_const_max_vec4 = ctx.gfx.vs_const.max_vec4;
    cabi.fs_const_spans = (fs_span_cnt == 0u)
        ? nullptr
        : ((fs_span_cnt <= 32u) ? fs_spans_fixed : ctx.fs_spans_overflow.data());
    cabi.fs_const_span_count = fs_span_cnt;
    cabi.fs_const_max_vec4 = ctx.gfx.fs_const.max_vec4;
    cabi.vs_ubo_mask = ctx.gfx.vs_ubo_mask;
    std::memcpy(cabi.vs_ubo_desc, ctx.gfx.vs_ubo_desc, sizeof(cabi.vs_ubo_desc));
    cabi.fs_ubo_mask = ctx.gfx.fs_ubo_mask;
    std::memcpy(cabi.fs_ubo_desc, ctx.gfx.fs_ubo_desc, sizeof(cabi.fs_ubo_desc));

    if (vfd_st && vfd_st->attr_count > 0u) {
        cabi.has_cabi_vfd = 1u;
        cabi.vfd_binding_count = vfd_st->binding_count;
        cabi.vfd_attr_count = vfd_st->attr_count;
        std::memcpy(cabi.vfd_vb_va, vfd_st->vb_va, sizeof(cabi.vfd_vb_va));
        std::memcpy(cabi.vfd_vb_size, vfd_st->vb_size, sizeof(cabi.vfd_vb_size));
        std::memcpy(cabi.vfd_vb_stride, vfd_st->vb_stride, sizeof(cabi.vfd_vb_stride));
        std::memcpy(cabi.vfd_fetch_instr, vfd_st->fetch_instr, sizeof(cabi.vfd_fetch_instr));
        std::memcpy(cabi.vfd_fetch_step_rate, vfd_st->fetch_step_rate, sizeof(cabi.vfd_fetch_step_rate));
        std::memcpy(cabi.vfd_dest_cntl, vfd_st->dest_cntl, sizeof(cabi.vfd_dest_cntl));
    } else {
        cabi.has_cabi_vfd = 0u;
        cabi.vfd_binding_count = 0u;
        cabi.vfd_attr_count = 0u;
    }

    const uint32_t saved_barrier = draw.memory_barrier_mask;
    cabi.fb_fetch_ntex = 0u;
    cabi.fb_fetch_use_indirect = 0u;
    cabi.out_fb_base_patch_off = nullptr;
    cabi.out_fb_load_patch_off = nullptr;
    uint32_t fb_base_patch_off = UINT32_MAX;
    uint32_t fb_load_patch_off = UINT32_MAX;
    uint32_t fb_ntex = 0u;
    if (draw.fs && draw.fs->uses_fb_fetch && fb_info && fb_info->active &&
        fb_info->ib2_base_off != UINT32_MAX) {
        for (uint32_t rt = 0u; rt < 8u; ++rt) {
            if ((draw.fs->fb_fetch_mask & (1u << rt)) != 0u) fb_ntex = rt + 1u;
        }
        if (fb_ntex > 8u) fb_ntex = 8u;
        if (fb_ntex > 0u) {
            cabi.fb_fetch_ntex = fb_ntex;
            cabi.fb_fetch_use_indirect = 1u;
            cabi.out_fb_base_patch_off = &fb_base_patch_off;
            cabi.out_fb_load_patch_off = &fb_load_patch_off;
            /* G-P0-10: Tile Draw #0 reads the freshly loaded/cleared GMEM tile (or pre-pass
             * synced SYSMEM RT); only Draw >= 1 needs an intra-tile CCU_FLUSH + UCHE clean/inv. */
            if (draw_idx > 0u) {
                draw.memory_barrier_mask |= NMV2_BARRIER_FB_FETCH;
            }
        }
    }

    cabi.ib1_draw_breadcrumb = 0xD4A00000u | ((pass_idx & 0xFFu) << 12u) | (draw_idx & 0xFFFu);
    const nmv2_status_t st = nmv2_pm4_emit_draw_with_cabi_state(&ctx.stream, &draw, &cabi);
    draw.memory_barrier_mask = saved_barrier;
    /* fix14 §2 A4: a 3D draw re-programs SP_PS_WAVE_CNTL and the bindless SP_CS_{SAMPLER,TEXMEMOBJ}
     * bases, so the hoisted compute constants are no longer guaranteed to be current. */
    if (st == NMV2_OK) ctx.sp_const_regs_emitted = false;
    if (st == NMV2_OK) {
        if (fb_ntex > 0u && fb_base_patch_off != UINT32_MAX && fb_load_patch_off != UINT32_MAX) {
            const uint32_t ib2_cnt = fb_ntex * 16u;
            NmPm4Ib2Patch p_base{};
            p_base.segment_index = ctx.ib_index;
            p_base.ib1_word_offset = fb_base_patch_off;
            p_base.ib2_word_offset = fb_info->ib2_base_off;
            p_base.ib2_word_count = ib2_cnt;
            ctx.ib2_patches.push_back(p_base);

            NmPm4Ib2Patch p_load{};
            p_load.segment_index = ctx.ib_index;
            p_load.ib1_word_offset = fb_load_patch_off;
            p_load.ib2_word_offset = fb_info->ib2_base_off;
            p_load.ib2_word_count = ib2_cnt;
            ctx.ib2_patches.push_back(p_load);
        }
        ++draw_idx;
    }
    return st;
}

static NmEmitStatus replay_pass_commands(EmitContext &ctx,
                                         const NmRenderPassBeginPayload &rp_pl,
                                         const nmv2_render_pass_desc_t &nm_rp,
                                         const NmCommandRecord *commands,
                                         uint32_t pass_begin_ci,
                                         uint32_t pass_end_ci,
                                         const uint8_t *payload_base,
                                         const NmResourceDescriptor *resources,
                                         uint32_t res_count,
                                         const NmRelocEntry *relocs,
                                         uint32_t reloc_count,
                                         const PassFbFetchInfo *fb_info,
                                         uint32_t pass_idx,
                                         const TileClipRect *tile_clip) {
    uint32_t draw_idx = 0u;
    /* fix16 R2 B2-B2: the segment the pass body executes in must carry the pass's own
     * attachment refs — the pass-entry pre-split (4 Carbon §2d-2) can flush a remnant
     * between the main loop attaching BEGIN_PASS's refs and the first draw. Deduped per
     * segment (epoch hash), so a no-split pass is unaffected. */
    if (!ctx.skip_reloc_tables) {
        add_cmd_refs(ctx, commands[pass_begin_ci], resources, res_count);
    }
    (void)rp_pl;
    (void)relocs;
    (void)reloc_count;
    nmv2_draw_desc_t draw{};
    /* MT-B5: dynamic clip state is per-tile-replay — GMEM multi-tile passes call this once
     * per tile, so reset here (not just at BEGIN_PASS): Tile (0,0)'s end-of-pass
     * SET_DEPTH_BIAS / SET_VIEWPORT_SCISSOR flags must never leak onto Tile 1..N-1's
     * Draw 0. (indirect_wfm_done stays per-pass.) */
    ctx.dyn_neg1_to_1_valid = false;
    ctx.dyn_neg1_to_1 = 0u;
    ctx.dyn_clip_valid = false;
    ctx.dyn_vp_xform_disable = 0u;
    ctx.dyn_znear_clip_disable = 0u;
    ctx.dyn_zfar_clip_disable = 0u;
    draw.primitive_type = NMV2_PRIM_TRIANGLE;
    draw.instance_count = 1u;
    draw.cull_mode = NMV2_CULL_NONE;
    draw.winding = NMV2_WINDING_CCW;
    /* MAPS-B1: Metal defaults — before any NM_CMD_SET_DEPTH_STENCIL_STATE the stencil faces
     * are ALWAYS/KEEP with full masks (pm4-a740 sysmem_3d.cpp:3483-3535 convention), never
     * zero-initialized FUNC_NEVER/mask-0 that would kill every fragment. */
    draw.depth_stencil.depth_compare_func = NMV2_COMPARE_ALWAYS;
    draw.depth_stencil.front.compare_func = NMV2_COMPARE_ALWAYS;
    draw.depth_stencil.front.stencil_fail_op = NMV2_STENCIL_KEEP;
    draw.depth_stencil.front.depth_fail_op = NMV2_STENCIL_KEEP;
    draw.depth_stencil.front.depth_stencil_pass_op = NMV2_STENCIL_KEEP;
    draw.depth_stencil.front.read_mask = 0xFFu;
    draw.depth_stencil.front.write_mask = 0xFFu;
    draw.depth_stencil.back.compare_func = NMV2_COMPARE_ALWAYS;
    draw.depth_stencil.back.stencil_fail_op = NMV2_STENCIL_KEEP;
    draw.depth_stencil.back.depth_fail_op = NMV2_STENCIL_KEEP;
    draw.depth_stencil.back.depth_stencil_pass_op = NMV2_STENCIL_KEEP;
    draw.depth_stencil.back.read_mask = 0xFFu;
    draw.depth_stencil.back.write_mask = 0xFFu;
    draw.viewport.width = static_cast<double>(nm_rp.render_width);
    draw.viewport.height = static_cast<double>(nm_rp.render_height);
    draw.viewport.zfar = 1.0;
    draw.scissor.width = nm_rp.render_width;
    draw.scissor.height = nm_rp.render_height;

    nmv2_ir3_shader_t vs{};
    nmv2_ir3_shader_t fs{};
    bool has_pipe = false;
    ctx.vs_imm_scratch.clear();
    ctx.fs_imm_scratch.clear();
    CabiPipelineState pipe_st{};
    CabiVfdState vfd_st{};
    bool has_explicit_scissor = false;
    uint32_t tile_pending_barrier_mask = 0u;
    uint32_t emitted_pso_ci = UINT32_MAX;
    uint32_t emitted_vs_max_vec4 = 0u;
    uint32_t emitted_fs_max_vec4 = 0u;

    auto should_skip_draw_for_tile = [&]() -> bool {
        const bool has_uav_side_effects =
            vs.num_images > 0u || vs.num_ssbos > 0u ||
            (draw.fs && (fs.num_images > 0u || fs.num_ssbos > 0u));
        /* G-P0-9: Empty 0x0 MTLScissorRect produces 0 rasterized fragments in both SYSMEM and
         * GMEM. Elide the draw completely when shaders have no SSBO/image side effects (if side
         * effects exist, nmv2_pm4_encoder.c emits inverted scissor (1,1)..(0,0), never 0x7FFF). */
        if (has_explicit_scissor && (draw.scissor.width == 0u || draw.scissor.height == 0u)) {
            return !has_uav_side_effects;
        }
        if (!tile_clip || !tile_clip->active || !has_explicit_scissor) return false;
        /* Never cull draws in color-less passes or if shader has SSBO/image side effects */
        if (nm_rp.color_count == 0u || has_uav_side_effects) {
            return false;
        }
        const uint64_t sx0 = draw.scissor.x;
        const uint64_t sy0 = draw.scissor.y;
        const uint64_t sx1 = sx0 + draw.scissor.width;
        const uint64_t sy1 = sy0 + draw.scissor.height;
        return (sx1 <= tile_clip->x0 || sx0 >= tile_clip->x1 ||
                sy1 <= tile_clip->y0 || sy0 >= tile_clip->y1);
    };

    /* fix16 R2 B2-B2 + R2-B2 review: the state a mid-pass split must re-attach, tracked as
     * ONE fixed active slot per state (overwritten by the latest bind) — NOT a growing
     * command history. An unbounded pass_state_cmds made reattach_bos exceed
     * kDefaultMaxBosPerIb (120) once a pass accumulated ~60 state updates, so every later
     * draw failed the BO-budget check and degenerated into 1-draw-per-segment splits.
     * Slots mirror the encoder's own state keys: bindless slot < 8, UBO stage x idx < 16,
     * indirect constants per 4-vec4 block (128 per stage; a direct span clears the blocks
     * it fully covers — direct is authoritative, same rule as block_indirect_va). */
    constexpr uint32_t kNoCi = UINT32_MAX;
    uint32_t act_pso_ci = kNoCi;
    uint32_t act_vfd_ci = kNoCi;
    uint32_t act_bl_ci[8];
    uint32_t act_ubo_ci[2][16];
    uint32_t act_ind_const_ci[2][128];
    for (uint32_t &v : act_bl_ci) v = kNoCi;
    for (auto &row : act_ubo_ci) { for (uint32_t &v : row) v = kNoCi; }
    for (auto &row : act_ind_const_ci) { for (uint32_t &v : row) v = kNoCi; }

    /* fix16 R2 B2-B1/B2-B2: the one sysmem mid-pass split. Before the outgoing segment
     * closes it forces the coherency clean (CCU color — draws dirty it without the cabi
     * shadow noticing — plus depth when the pass carries DS, and UCHE) through
     * flush_segment's own close-out; the fresh segment re-opens the pass as a LOAD
     * continuation (never re-clearing), re-arms the Gen8 sysmem VPC invariant, carries the
     * render-pass segment flag, and re-attaches every BO ref the pass depends on (pass
     * begin + active-slot state commands + this command). The +256 dw reservation covers the
     * continuation rp_begin (~232) and the rp_end reserve (24, B2-NB1). GMEM tile replay
     * keeps its own per-tile budget + bookends (mid-tile splits stay a hard error there),
     * so callers gate this on sysmem. */
    auto split_sysmem_midpass = [&](uint32_t need_dwords, uint32_t at_ci) -> NmEmitStatus {
        const bool sv_ccu = ctx.ccu_or_a2d_dirty;
        const bool sv_dep = ctx.ccu_depth_dirty;
        const bool sv_uche = ctx.cs_uche_dirty;
        const bool sv_gw = ctx.has_gpu_writes;
        const bool sv_bccu = ctx.barrier_ccu_cleaned;
        const bool sv_buche = ctx.barrier_uche_cleaned;
        const bool has_ds = nm_rp.depth_surface.bo != nullptr || nm_rp.stencil_surface.bo != nullptr;
        /* Mark the outgoing segment dirty so flush_segment's close-out clean runs
         * (EV_CCU_CLEAN_COLOR + DEPTH when DS + CACHE_CLEAN + WMW + WFI). */
        ctx.ccu_or_a2d_dirty = true;
        ctx.has_gpu_writes = true;
        if (has_ds) ctx.ccu_depth_dirty = true;
        ctx.barrier_ccu_cleaned = false;
        ctx.barrier_uche_cleaned = false;
        const size_t segs_before = ctx.segments.size();
        /* fix16 R2-B2: new_bos=0 — the replay loop head already added this command's refs
         * to cur_bos, so charging a re-attach estimate here would falsely halve the
         * current segment's BO budget; the BO-limit split still fires via
         * cur_bos > max_bos_per_ib inside ensure_room_or_split. */
        const NmEmitStatus st = ensure_room_or_split(ctx, need_dwords + 256u, 0u);
        if (ctx.segments.size() == segs_before) {
            /* Room after all — undo the forced-clean marks. */
            ctx.ccu_or_a2d_dirty = sv_ccu;
            ctx.ccu_depth_dirty = sv_dep;
            ctx.cs_uche_dirty = sv_uche;
            ctx.has_gpu_writes = sv_gw;
            ctx.barrier_ccu_cleaned = sv_bccu;
            ctx.barrier_uche_cleaned = sv_buche;
            return st;
        }
        if (st != NM_EMIT_OK) return st;
        emitted_pso_ci = kNoCi;
        emitted_vs_max_vec4 = 0u;
        emitted_fs_max_vec4 = 0u;
        /* Fresh segment: pass flag + LOAD continuation of the pass + the Gen8 sysmem VPC
         * invariant, exactly like the pass entry (which re-clears only on LOAD_CLEAR). */
        ctx.cur_seg_flags |= NM_IB_SEG_CONTAINS_RENDER_PASS;
        nmv2_render_pass_desc_t cont_rp = nm_rp;
        for (uint32_t i = 0u; i < cont_rp.color_count && i < NMV2_MAX_COLOR_RTS; ++i) {
            if (cont_rp.color[i].surface.format != NMV2_FMT_INVALID) {
                cont_rp.color[i].load_action = NMV2_LOAD_LOAD;
            }
        }
        cont_rp.depth_load_action = NMV2_LOAD_LOAD;
        cont_rp.stencil_load_action = NMV2_LOAD_LOAD;
        nmv2_gmem_plan_t cont_plan{};
        cont_plan.valid = 1u;
        cont_plan.use_gmem = 0u;
        nmv2_status_t pst = nmv2_pm4_emit_render_pass_begin_planned(&ctx.stream, &cont_rp, &cont_plan);
        if (pst != NMV2_OK) return map_nmv2_status(pst);
        pst = nmv2_pm4_emit_reg(&ctx.stream, PM4_A830_REG_PC_POS_BUF_GMEM_SIZE, PM4_A830_SYSMEM_VPC_POS_BUF_SIZE);
        if (pst != NMV2_OK) return map_nmv2_status(pst);
        /* Re-attach the BO refs the continuation needs: pass begin (RT/DS), the ACTIVE
         * slot commands (latest PSO / VB / bindless / UBO / indirect-const per slot —
         * bounded by construction, fix16 R2-B2), and this command (e.g. an IB). */
        if (!ctx.skip_reloc_tables) {
            add_cmd_refs(ctx, commands[pass_begin_ci], resources, res_count);
            if (act_pso_ci != kNoCi) add_cmd_refs(ctx, commands[act_pso_ci], resources, res_count);
            if (act_vfd_ci != kNoCi) add_cmd_refs(ctx, commands[act_vfd_ci], resources, res_count);
            for (uint32_t s = 0u; s < 8u; ++s) {
                if (act_bl_ci[s] != kNoCi) add_cmd_refs(ctx, commands[act_bl_ci[s]], resources, res_count);
            }
            for (uint32_t r = 0u; r < 2u; ++r) {
                for (uint32_t i = 0u; i < 16u; ++i) {
                    if (act_ubo_ci[r][i] != kNoCi) add_cmd_refs(ctx, commands[act_ubo_ci[r][i]], resources, res_count);
                }
                for (uint32_t b = 0u; b < 128u; ++b) {
                    if (act_ind_const_ci[r][b] != kNoCi) add_cmd_refs(ctx, commands[act_ind_const_ci[r][b]], resources, res_count);
                }
            }
            add_cmd_refs(ctx, commands[at_ci], resources, res_count);
        }
        return NM_EMIT_OK;
    };

    for (uint32_t ci = pass_begin_ci + 1u; ci < pass_end_ci; ++ci) {
        const NmCommandRecord &c = commands[ci];
        add_cmd_refs(ctx, c, resources, res_count);
        switch (c.opcode) {
            case NM_CMD_NOP: {
                if (!ensure_stream_scratch_capacity(ctx, 8u)) {
                    return fail_at(NM_EMIT_ERR_OUT_OF_CAPACITY, __FILE__, __LINE__, ci, c.opcode, "nop cap");
                }
                const uint32_t zero = 0u;
                nmv2_status_t st = nmv2_pm4_emit_pkt7(&ctx.stream, NMV2_CP_NOP, &zero, 1u);
                if (st != NMV2_OK) return fail_at(map_nmv2_status(st), __FILE__, __LINE__, ci, c.opcode, "nop");
                break;
            }
            case NM_CMD_BIND_RENDER_PIPELINE: {
                if (c.payload_bytes < sizeof(NmRenderPipelinePayload)) {
                    return fail_at(NM_EMIT_ERR_INVALID_ARGUMENT, __FILE__, __LINE__, ci, c.opcode, "short rp payload");
                }
                act_pso_ci = ci;   /* fix16 R2-B2: one active PSO slot, latest wins */
                const uint8_t *cur_ptr = payload_base + c.payload_offset;
                NmRenderPipelinePayload pl{};
                std::memcpy(&pl, cur_ptr, sizeof(pl));
                if (pl.vs_va == 0ULL || (pl.vs_va & (NMV2_A830_SHADER_IOVA_ALIGN - 1u)) != 0ULL) {
                    return fail_at(NM_EMIT_ERR_INVALID_ALIGNMENT, __FILE__, __LINE__, ci, c.opcode, "bad vs_va align");
                }
                if (pl.fs_va != 0ULL && (pl.fs_va & (NMV2_A830_SHADER_IOVA_ALIGN - 1u)) != 0ULL) {
                    return fail_at(NM_EMIT_ERR_INVALID_ALIGNMENT, __FILE__, __LINE__, ci, c.opcode, "bad fs_va align");
                }
                NmRenderPipelineMrtExtPayload mrt_ext{};
                const NmRenderPipelineMrtExtPayload *mrt_ext_ptr = nullptr;
                NmRenderPipelineLinkageExtPayload link_ext{};
                const NmRenderPipelineLinkageExtPayload *link_ext_ptr = nullptr;
                NmRenderPipelineExt2Payload ext2{};
                const NmRenderPipelineExt2Payload *ext2_ptr = nullptr;
                const uint32_t off_mrt = static_cast<uint32_t>(sizeof(NmRenderPipelinePayload));
                const uint32_t off_link = off_mrt + static_cast<uint32_t>(sizeof(NmRenderPipelineMrtExtPayload));
                const uint32_t off_ext2 = off_link + static_cast<uint32_t>(sizeof(NmRenderPipelineLinkageExtPayload));
                if (c.payload_bytes >= off_link) {
                    std::memcpy(&mrt_ext, cur_ptr + off_mrt, sizeof(mrt_ext));
                    mrt_ext_ptr = &mrt_ext;
                }
                if (c.payload_bytes >= off_ext2) {
                    std::memcpy(&link_ext, cur_ptr + off_link, sizeof(link_ext));
                    link_ext_ptr = &link_ext;
                }
                if (c.payload_bytes >= off_ext2 + sizeof(NmRenderPipelineExt2Payload)) {
                    std::memcpy(&ext2, cur_ptr + off_ext2, sizeof(ext2));
                    ext2_ptr = &ext2;
                }
                if (mrt_ext_ptr && mrt_ext_ptr->mrt_count > 8u) {
                    return fail_at(NM_EMIT_ERR_INVALID_ARGUMENT, __FILE__, __LINE__, ci, c.opcode, "bad mrt_count");
                }

                fill_shader_from_render_payload(pl, ext2_ptr, &vs, &fs);
                fs.per_sample_shading = (nm_rp.sample_count > 1u) && fs.uses_fb_fetch;
                /* 4 Carbon Amendment 1: reset active VFD attr count across pipeline switches (preserves vb_* slots) */
                vfd_st.attr_count = 0u;

                draw.vs = &vs;
                draw.vs_iova = pl.vs_va;
                draw.fs = (pl.fs_va != 0ULL) ? &fs : nullptr;
                draw.fs_iova = pl.fs_va;
                draw.cull_mode = map_cull_mode(pl.cull_mode);
                draw.winding = pl.front_facing_cw ? NMV2_WINDING_CW : NMV2_WINDING_CCW;

                /* Unpack Multi-MRT (0..7) state matching sysmem_3d.cpp:1865-1898 */
                uint32_t eff_mrt_count = 0u;
                uint32_t fs_depth_regid = 0xFCu;
                uint32_t fs_smask_regid = 0xFCu;
                NmRenderPipelineMrtState mrts[8]{};
                for (uint32_t i = 0u; i < 8u; ++i) mrts[i].ps_output_regid = 0xFCu;
                if (mrt_ext_ptr) {
                    eff_mrt_count = mrt_ext_ptr->mrt_count;
                    fs_depth_regid = (mrt_ext_ptr->fs_depth_regid <= 0xFFu) ? mrt_ext_ptr->fs_depth_regid : 0xFCu;
                    fs_smask_regid = (mrt_ext_ptr->fs_smask_regid <= 0xFFu) ? mrt_ext_ptr->fs_smask_regid : 0xFCu;
                    for (uint32_t i = 0u; i < 8u; ++i) mrts[i] = mrt_ext_ptr->mrts[i];
                } else if (pl.mrt0_format != NM_FMT_NONE) {
                    eff_mrt_count = 1u;
                    mrts[0].pixel_format = static_cast<uint16_t>(pl.mrt0_format);
                    mrts[0].color_write_mask = static_cast<uint8_t>(pl.color_write_mask & 0xFu);
                    mrts[0].blend_enable = pl.blend_enable ? 1u : 0u;
                    mrts[0].src_rgb_factor = static_cast<uint8_t>(pl.src_rgb_factor);
                    mrts[0].dst_rgb_factor = static_cast<uint8_t>(pl.dst_rgb_factor);
                    mrts[0].rgb_blend_op = static_cast<uint8_t>(pl.rgb_blend_op);
                    mrts[0].src_alpha_factor = static_cast<uint8_t>(pl.src_alpha_factor);
                    mrts[0].dst_alpha_factor = static_cast<uint8_t>(pl.dst_alpha_factor);
                    mrts[0].alpha_blend_op = static_cast<uint8_t>(pl.alpha_blend_op);
                    mrts[0].ps_output_regid = static_cast<uint8_t>(pl.ps_output_regid & 0xFFu);
                    mrts[0].ps_output_half = ((pl.fs_flags & (1u << 2u)) != 0u) ? 1u : 0u;
                } else {
                    eff_mrt_count = nm_rp.color_count;
                    mrts[0].ps_output_regid = static_cast<uint8_t>(pl.ps_output_regid & 0xFFu);
                    mrts[0].ps_output_half = ((pl.fs_flags & (1u << 2u)) != 0u) ? 1u : 0u;
                    mrts[0].color_write_mask = static_cast<uint8_t>(pl.color_write_mask & 0xFu);
                    mrts[0].blend_enable = pl.blend_enable ? 1u : 0u;
                    mrts[0].src_rgb_factor = static_cast<uint8_t>(pl.src_rgb_factor);
                    mrts[0].dst_rgb_factor = static_cast<uint8_t>(pl.dst_rgb_factor);
                    mrts[0].rgb_blend_op = static_cast<uint8_t>(pl.rgb_blend_op);
                    mrts[0].src_alpha_factor = static_cast<uint8_t>(pl.src_alpha_factor);
                    mrts[0].dst_alpha_factor = static_cast<uint8_t>(pl.dst_alpha_factor);
                    mrts[0].alpha_blend_op = static_cast<uint8_t>(pl.alpha_blend_op);
                }
                /* PR #92: Mask off any MRT slot i that the active render pass leaves nil
                 * (no backing BO and not memoryless, or pixel_format == NM_FMT_NONE). */
                uint32_t pass_color_mask = 0u;
                const uint32_t rp_mrt_lim = std::min<uint32_t>(nm_rp.color_count, 8u);
                for (uint32_t i = 0u; i < rp_mrt_lim; ++i) {
                    const bool has_att =
                        (rp_pl.colors[i].pixel_format != NM_FMT_NONE) &&
                        (nm_rp.color[i].surface.bo != nullptr ||
                         ((nm_rp.color_surface_flags[i] & NMV2_SURFACE_FLAG_MEMORYLESS) != 0u));
                    if (has_att) {
                        pass_color_mask |= (1u << i);
                    }
                }
                draw.color_blend_mask = 0u;
                for (uint32_t i = 0u; i < 8u; ++i) {
                    draw.color_blend[i] = nmv2_color_blend_desc_t{};
                    const bool slot_backed = (pass_color_mask & (1u << i)) != 0u;
                    if (slot_backed && i < eff_mrt_count &&
                        (mrts[i].pixel_format != NM_FMT_NONE || (!mrt_ext_ptr && i == 0u))) {
                        draw.color_blend[i].blend_enable = mrts[i].blend_enable ? 1u : 0u;
                        draw.color_blend[i].rgb_op = map_blend_op(mrts[i].rgb_blend_op);
                        draw.color_blend[i].alpha_op = map_blend_op(mrts[i].alpha_blend_op);
                        draw.color_blend[i].src_rgb = map_blend_factor(mrts[i].src_rgb_factor);
                        draw.color_blend[i].dst_rgb = map_blend_factor(mrts[i].dst_rgb_factor);
                        draw.color_blend[i].src_alpha = map_blend_factor(mrts[i].src_alpha_factor);
                        draw.color_blend[i].dst_alpha = map_blend_factor(mrts[i].dst_alpha_factor);
                        draw.color_blend[i].write_mask = mrts[i].color_write_mask & 0xFu;
                        draw.color_blend_mask |= (1u << i);
                    }
                }

                /* Build exact CABI linkage / MRT / PVT_MEM template (sysmem_3d.cpp parity) */
                auto sanitize_regid = [](uint32_t r) -> uint32_t { return (r <= 0xFFu) ? r : 0xFCu; };
                auto sanitize_out_regid = [](uint32_t r) -> uint32_t {
                    return (r <= 0x1FFu && (r & 0xFFu) != 0xFCu) ? (r & 0xFFu) : 0xFCu;
                };
                auto valid_regid = [](uint32_t r) -> bool { return r != 0xFCu && r <= 0xFFu; };
                auto sanitize_loc = [](uint32_t loc) -> uint32_t { return (loc <= 0xFFu) ? loc : 255u; };

                pipe_st.valid = true;
                pipe_st.tmpl = nmv2_pm4_cabi_draw_state_t{};
                auto &t = pipe_st.tmpl;
                t.has_cabi_linkage = 1u;
                t.has_cabi_mrt = 1u;
                t.has_cabi_pvtmem = (ext2_ptr != nullptr) ? 1u : 0u;

                const uint32_t eff_vs_out = pl.vs_out_count ? pl.vs_out_count : 1u;
                const uint32_t min_sp_out = (eff_vs_out + 1u) / 2u;
                const uint32_t min_sp_dst = (eff_vs_out + 3u) / 4u;
                t.vs_out_count = eff_vs_out;
                if (link_ext_ptr) {
                    t.sp_out_reg_count = (link_ext_ptr->sp_out_reg_count >= min_sp_out &&
                                          link_ext_ptr->sp_out_reg_count <= 16u)
                                             ? link_ext_ptr->sp_out_reg_count
                                             : std::min<uint32_t>(min_sp_out, 16u);
                    t.sp_vpc_dst_count = (link_ext_ptr->sp_vpc_dst_count >= min_sp_dst &&
                                          link_ext_ptr->sp_vpc_dst_count <= 8u)
                                             ? link_ext_ptr->sp_vpc_dst_count
                                             : std::min<uint32_t>(min_sp_dst, 8u);
                    std::memcpy(t.vs_out_reg, link_ext_ptr->vs_out_reg, sizeof(t.vs_out_reg));
                    std::memcpy(t.vs_vpc_dst, link_ext_ptr->vs_vpc_dst, sizeof(t.vs_vpc_dst));
                    std::memcpy(t.vpc_interp_mode, link_ext_ptr->vpc_interp_mode, sizeof(t.vpc_interp_mode));
                    std::memcpy(t.vpc_ps_repl_mode, link_ext_ptr->vpc_ps_repl_mode, sizeof(t.vpc_ps_repl_mode));
                    std::memcpy(t.varmask, link_ext_ptr->varmask, sizeof(t.varmask));
                    t.has_varmask = ((link_ext_ptr->flags & NM_LINK_FLAG_HAS_VARMASK) != 0u) ? 1u : 0u;
                } else {
                    t.sp_out_reg_count = std::min<uint32_t>(min_sp_out, 4u);
                    t.sp_vpc_dst_count = std::min<uint32_t>(min_sp_dst, 4u);
                    for (uint32_t i = 0u; i < 4u; ++i) {
                        t.vs_out_reg[i] = pl.vs_out_reg[i];
                        t.vs_vpc_dst[i] = pl.vs_vpc_dst[i];
                    }
                    t.has_varmask = 0u;
                }

                t.vpc_stride = pl.vpc_stride ? pl.vpc_stride : 4u;
                t.pos_loc = sanitize_loc(pl.pos_loc);
                t.psize_loc = sanitize_loc(pl.psize_loc);
                t.num_nonpos_var = pl.num_nonpos_var;
                t.has_varyings = (pl.num_nonpos_var > 0u) ? 1u : 0u;
                t.fill_mode = pl.fill_mode;
                t.clip_mask = ext2_ptr ? (ext2_ptr->clip_mask & 0xFFu) : 0u;
                t.clip_dist_03_loc = ext2_ptr ? sanitize_loc(ext2_ptr->clip_dist_03_loc) : 255u;
                t.clip_dist_47_loc = ext2_ptr ? sanitize_loc(ext2_ptr->clip_dist_47_loc) : 255u;
                t.has_psize = (ext2_ptr
                                   ? (((ext2_ptr->ext2_flags & NM_EXT2_FLAG_HAS_PSIZE) != 0u) || t.psize_loc != 255u)
                                   : (link_ext_ptr ? (t.psize_loc != 255u) : (t.psize_loc != 255u && t.psize_loc != 0u)))
                                  ? 1u : 0u;
                t.raster_discard = (ext2_ptr && ((ext2_ptr->ext2_flags & NM_EXT2_FLAG_RASTER_DISCARD) != 0u)) ? 1u : 0u;
                t.depth_clip_neg1_to_1 = (ext2_ptr && ((ext2_ptr->ext2_flags & NM_EXT2_FLAG_DEPTH_CLIP_NEG1_TO_1) != 0u)) ? 1u : 0u;
                t.alpha_to_coverage = (ext2_ptr && ((ext2_ptr->ext2_flags & NM_EXT2_FLAG_ALPHA_TO_COVERAGE) != 0u)) ? 1u : 0u;
                t.alpha_to_one = (ext2_ptr && ((ext2_ptr->ext2_flags & NM_EXT2_FLAG_ALPHA_TO_ONE) != 0u)) ? 1u : 0u;

                t.ij_regid[0] = sanitize_regid(pl.ps_ij_persp_pixel_regid);
                for (uint32_t i = 1u; i < 7u; ++i) t.ij_regid[i] = 0xFCu;
                t.face_regid = 0xFCu;
                t.samp_id_regid = 0xFCu;
                t.smask_in_regid = 0xFCu;
                t.coord_xy_regid = 0xFCu;
                t.coord_zw_regid = 0xFCu;
                t.fs_stencilref_regid = 0xFCu;
                t.layer_loc = 255u;
                t.viewport_loc = 255u;
                t.primid_loc = 255u;
                t.viewid_loc = 255u;
                t.ps_sysval_regs = pl.ps_sysval_regs;

                const bool blend_uses_dual_src =
                    ((draw.color_blend_mask & 1u) != 0u) && (mrts[0].blend_enable != 0u) &&
                    (is_dual_src_blend_factor_a830(mrts[0].src_rgb_factor) ||
                     is_dual_src_blend_factor_a830(mrts[0].dst_rgb_factor) ||
                     is_dual_src_blend_factor_a830(mrts[0].src_alpha_factor) ||
                     is_dual_src_blend_factor_a830(mrts[0].dst_alpha_factor));
                t.blend_dual_src = blend_uses_dual_src ? 1u : 0u;
                t.fs_dual_src_blend = t.blend_dual_src;

                if (link_ext_ptr) {
                    for (uint32_t i = 0u; i < 7u; ++i) {
                        t.ij_regid[i] = sanitize_regid(link_ext_ptr->fs_ij_regid[i]);
                    }
                    t.face_regid = sanitize_regid(link_ext_ptr->fs_face_regid);
                    t.samp_id_regid = sanitize_regid(link_ext_ptr->fs_sample_id_regid);
                    t.smask_in_regid = sanitize_regid(link_ext_ptr->fs_sample_mask_in_regid);
                    t.coord_xy_regid = sanitize_regid(link_ext_ptr->fs_coord_xy_regid);
                    t.coord_zw_regid = sanitize_regid(link_ext_ptr->fs_coord_zw_regid);
                    t.fs_stencilref_regid = sanitize_out_regid(link_ext_ptr->fs_stencilref_regid);
                    t.fragcoord_compmask = link_ext_ptr->fs_fragcoord_compmask & 0xFu;
                    t.frag_face = (((link_ext_ptr->flags & NM_LINK_FLAG_FRAG_FACE) != 0u) || valid_regid(t.face_regid)) ? 1u : 0u;
                    t.sample_shading = ((link_ext_ptr->flags & NM_LINK_FLAG_SAMPLE_SHADING) != 0u) ? 1u : 0u;
                    t.post_depth_cov = ((link_ext_ptr->flags & NM_LINK_FLAG_POST_DEPTH_COVERAGE) != 0u) ? 1u : 0u;
                    t.need_pixlod = ((link_ext_ptr->flags & NM_LINK_FLAG_NEED_PIXLOD) != 0u) ? 1u : 0u;
                    t.need_full_quad = ((link_ext_ptr->flags & NM_LINK_FLAG_NEED_FULL_QUAD) != 0u) ? 1u : 0u;
                    t.fs_dual_src_blend = ((link_ext_ptr->flags & NM_LINK_FLAG_DUAL_SRC_BLEND) != 0u) ? 1u : 0u;
                    t.prefetch_eoq = ((link_ext_ptr->flags & NM_LINK_FLAG_PREFETCH_END_OF_QUAD) != 0u) ? 1u : 0u;
                    t.layer_loc = sanitize_loc(link_ext_ptr->layer_loc);
                    t.viewport_loc = sanitize_loc(link_ext_ptr->viewport_loc);
                    t.primid_loc = sanitize_loc(link_ext_ptr->primid_loc);
                    t.viewid_loc = sanitize_loc(link_ext_ptr->viewid_loc);
                    uint32_t sv = 0u;
                    for (uint32_t i = 0u; i < 7u; ++i) {
                        if (valid_regid(t.ij_regid[i])) sv += (i == 3u) ? 1u : 2u;
                    }
                    if (valid_regid(t.face_regid)) sv += 1u;
                    if (valid_regid(t.samp_id_regid)) sv += 1u;
                    if (valid_regid(t.smask_in_regid)) sv += 1u;
                    if (valid_regid(t.coord_xy_regid)) sv += 2u;
                    if (valid_regid(t.coord_zw_regid)) sv += 2u;
                    t.ps_sysval_regs = sv;
                }
                if (fs.per_sample_shading) {
                    t.sample_shading = 1u;
                }
                t.force_late_z = ((link_ext_ptr && (link_ext_ptr->flags & (NM_LINK_FLAG_FORCE_LATE_Z | NM_LINK_FLAG_FS_HAS_KILL)) != 0u) ||
                                  valid_regid(fs_depth_regid) || valid_regid(fs_smask_regid) ||
                                  valid_regid(t.fs_stencilref_regid) || t.alpha_to_coverage != 0u)
                                     ? 1u : 0u;
                t.vfd_vertex_regid = sanitize_regid(pl.vfd_vertex_regid);
                t.vfd_instance_regid = sanitize_regid(pl.vfd_instance_regid);

                t.mrt_count = std::min<uint32_t>(eff_mrt_count, rp_mrt_lim);
                t.fs_depth_regid = fs_depth_regid;
                t.fs_smask_regid = fs_smask_regid;
                const uint32_t raw_const_mask = ext2_ptr ? ext2_ptr->reserved0 : 0u;
                uint32_t out_mask = 0u;
                uint32_t out_const_mask = 0u;
                for (uint32_t i = 0u; i < 8u; ++i) {
                    const uint32_t r_cm = (raw_const_mask >> (i * 4u)) & 0xFu;
                    const bool dual_src1_active =
                        (t.fs_dual_src_blend != 0u) && (i == 1u) && ((pass_color_mask & 1u) != 0u) &&
                        (mrts[1].ps_output_regid != 0xFCu || r_cm != 0u);
                    const bool active = ((draw.color_blend_mask & (1u << i)) != 0u) || dual_src1_active;
                    const uint32_t out_r = active ? sanitize_out_regid(mrts[i].ps_output_regid) : 0xFCu;
                    t.frag_out_reg[i] = out_r | ((out_r != 0xFCu && mrts[i].ps_output_half != 0u) ? (1u << 8u) : 0u);
                    if (active && (out_r != 0xFCu || r_cm != 0u)) {
                        out_mask |= (0xFu << (i * 4u));
                    }
                    if (active) {
                        out_const_mask |= (r_cm << (i * 4u));
                    }
                }
                t.out_mask = out_mask;
                t.out_const_mask = out_const_mask;

                auto maybe_promote_pvtmem_2x = [&](uint64_t pva, uint32_t per_item,
                                                   uint32_t cur_sp, uint8_t per_wave) -> uint32_t {
                    if (pva == 0ULL || per_item == 0u || per_wave == 0u || !a830_pvtmem_2x_enabled()) {
                        return cur_sp;
                    }
                    const uint64_t pf = nmv2_pvtmem_next_pow2(nmv2_pvtmem_align(per_item, 512ULL));
                    const uint64_t req_sp = nmv2_pvtmem_align(pf * 8192ULL, 4096ULL);
                    if (req_sp > 0x3FFFF000ULL || static_cast<uint32_t>(req_sp) <= cur_sp) {
                        return cur_sp;
                    }
                    const NmResourceDescriptor *prd = find_resource_by_va(resources, res_count, pva);
                    if (!prd || prd->gpu_addr.size_bytes >= req_sp * 6ULL) {
                        return static_cast<uint32_t>(req_sp);
                    }
                    return cur_sp;
                };
                if (ext2_ptr) {
                    t.vs_pvtmem_va = ext2_ptr->vs_pvtmem_va;
                    t.vs_pvtmem_size_per_item = ext2_ptr->vs_pvtmem_size_per_item;
                    t.vs_pvtmem_per_wave = ((ext2_ptr->ext2_flags & NM_EXT2_FLAG_VS_PVT_PER_WAVE) != 0u) ? 1u : 0u;
                    t.vs_pvtmem_total_size = maybe_promote_pvtmem_2x(
                        t.vs_pvtmem_va, t.vs_pvtmem_size_per_item,
                        ext2_ptr->vs_pvtmem_total_size, t.vs_pvtmem_per_wave);
                    t.fs_pvtmem_va = ext2_ptr->fs_pvtmem_va;
                    t.fs_pvtmem_size_per_item = ext2_ptr->fs_pvtmem_size_per_item;
                    t.fs_pvtmem_per_wave = ((ext2_ptr->ext2_flags & NM_EXT2_FLAG_FS_PVT_PER_WAVE) != 0u) ? 1u : 0u;
                    t.fs_pvtmem_total_size = maybe_promote_pvtmem_2x(
                        t.fs_pvtmem_va, t.fs_pvtmem_size_per_item,
                        ext2_ptr->fs_pvtmem_total_size, t.fs_pvtmem_per_wave);
                }

                t.rp_sample_count = static_cast<uint8_t>(nm_rp.sample_count ? nm_rp.sample_count : 1u);
                t.rp_use_gmem = static_cast<uint8_t>(nm_rp.use_gmem ? 1u : 0u);
                t.fs_uses_uav_store = 0u; /* pl.fs_flags has no UAV-store bit in current contract */

                /* G-P1-1: Bind pre-baked PSO CP_SET_DRAW_STATE group 0 when sds_va is present
                 * and all PSO MRT slots are backed by the active render pass. */
                uint32_t pso_mrt_mask = 0u;
                for (uint32_t mi = 0u; mi < std::min<uint32_t>(eff_mrt_count, 8u); ++mi) {
                    if (mrts[mi].pixel_format != NM_FMT_NONE || (!mrt_ext_ptr && mi == 0u)) {
                        pso_mrt_mask |= (1u << mi);
                    }
                }
                const uint64_t sds_va = c.inline_args[2];
                const uint32_t sds_dwords = static_cast<uint32_t>(c.inline_args[3] & 0xFFFFu);
                const bool can_use_sds =
                    a830_sds_enabled() &&
                    sds_va != 0ULL && (sds_va & 0xFULL) == 0ULL &&
                    sds_dwords > 0u &&
                    (pso_mrt_mask & ~pass_color_mask) == 0u &&
                    !fs.per_sample_shading;
                if (can_use_sds) {
                    if (ctx.active_sds_va != sds_va || ctx.active_sds_dwords != sds_dwords) {
                        if (!ensure_stream_scratch_capacity(ctx, 16u)) {
                            return fail_at(NM_EMIT_ERR_OUT_OF_CAPACITY, __FILE__, __LINE__, ci, c.opcode, "sds cap");
                        }
                        const uint32_t sds_pkt[3] = {
                            (sds_dwords & 0xFFFFu) | (1u << 16u) /* DIRTY */ | (7u << 20u) /* BIN|GMEM|SYSMEM */,
                            static_cast<uint32_t>(sds_va & 0xFFFFFFFFULL),
                            static_cast<uint32_t>(sds_va >> 32u)
                        };
                        const nmv2_status_t sst = nmv2_pm4_emit_pkt7(
                            &ctx.stream, NMV2_CP_SET_DRAW_STATE, sds_pkt, 3u);
                        if (sst != NMV2_OK) {
                            return fail_at(map_nmv2_status(sst), __FILE__, __LINE__, ci, c.opcode, "emit sds");
                        }
                        ctx.active_sds_va = sds_va;
                        ctx.active_sds_dwords = sds_dwords;
                    }
                } else if (ctx.active_sds_va != 0ULL) {
                    if (!ensure_stream_scratch_capacity(ctx, 16u)) {
                        return fail_at(NM_EMIT_ERR_OUT_OF_CAPACITY, __FILE__, __LINE__, ci, c.opcode, "sds dis cap");
                    }
                    const uint32_t dis_ds[3] = { PM4_A830_CP_SET_DRAW_STATE_DISABLE_ALL, 0u, 0u };
                    const nmv2_status_t dst = nmv2_pm4_emit_pkt7(
                        &ctx.stream, NMV2_CP_SET_DRAW_STATE, dis_ds, 3u);
                    if (dst != NMV2_OK) {
                        return fail_at(map_nmv2_status(dst), __FILE__, __LINE__, ci, c.opcode, "dis sds");
                    }
                    ctx.active_sds_va = 0ULL;
                    ctx.active_sds_dwords = 0u;
                }
                emitted_pso_ci = kNoCi;
                emitted_vs_max_vec4 = 0u;
                emitted_fs_max_vec4 = 0u;

                has_pipe = true;
                break;
            }
            case NM_CMD_SET_VIEWPORT_SCISSOR: {
                if (c.payload_bytes < sizeof(NmViewportScissorPayload)) {
                    return fail_at(NM_EMIT_ERR_INVALID_ARGUMENT, __FILE__, __LINE__, ci, c.opcode, "short vp");
                }
                NmViewportScissorPayload vp{};
                std::memcpy(&vp, payload_base + c.payload_offset, sizeof(vp));
                draw.viewport.origin_x = vp.origin_x;
                draw.viewport.origin_y = vp.origin_y;
                draw.viewport.width = vp.width;
                draw.viewport.height = vp.height;
                draw.viewport.znear = vp.znear;
                draw.viewport.zfar = vp.zfar;
                draw.scissor.x = vp.scissor_x;
                draw.scissor.y = vp.scissor_y;
                draw.scissor.width = vp.scissor_w;
                draw.scissor.height = vp.scissor_h;
                /* MAPS-B5①: AppleMetalOpenGLRenderer openGLModeEnabled carries the GL [-1,+1]
                 * NDC Z range here (viewport flags bit 0); OR-ed over the PSO template per draw. */
                ctx.dyn_neg1_to_1_valid = true;
                ctx.dyn_neg1_to_1 = ((vp.flags & NM_VIEWPORT_FLAG_DEPTH_CLIP_NEG1_TO_1) != 0u) ? 1u : 0u;
                has_explicit_scissor = true;
                break;
            }
            case NM_CMD_SET_DEPTH_STENCIL_STATE: {
                if (c.payload_bytes < sizeof(NmDepthStencilPayload)) {
                    return fail_at(NM_EMIT_ERR_INVALID_ARGUMENT, __FILE__, __LINE__, ci, c.opcode, "short ds");
                }
                NmDepthStencilPayload ds{};
                std::memcpy(&ds, payload_base + c.payload_offset, sizeof(ds));
                /* MAPS-B1: memoryless-capable attachment presence (emitter.cpp:1777-1790);
                 * the full front/back word unpack follows NativeAdrenoMetalV2.mm:906-913's
                 * nm_v2_pack_stencil_word layout ([2:0]=cmp, [6:4]=fail, [10:8]=zpass,
                 * [14:12]=zfail, [16]=valid) and pm4-a740 sysmem_3d.cpp:3483-3535. Before
                 * this, the zero-initialized faces read as FUNC_NEVER and killed every
                 * fragment of every stencil-bound 3D pass (1,685/1,685 live draws). */
                const bool has_d = (nm_rp.depth_surface.bo != nullptr) ||
                                   ((nm_rp.depth_surface_flags & NMV2_SURFACE_FLAG_MEMORYLESS) != 0u &&
                                    nm_rp.depth_surface.format != NMV2_FMT_INVALID);
                const bool has_s = (nm_rp.stencil_surface.bo != nullptr) ||
                                   ((nm_rp.stencil_surface_flags & NMV2_SURFACE_FLAG_MEMORYLESS) != 0u &&
                                    nm_rp.stencil_surface.format != NMV2_FMT_INVALID);
                draw.depth_stencil.depth_test_enable = has_d ? ds.depth_test_enable : 0u;
                draw.depth_stencil.depth_write_enable = has_d ? ds.depth_write_enable : 0u;
                draw.depth_stencil.depth_compare_func = map_cmp_func(ds.depth_compare_func);
                draw.depth_stencil.stencil_test_enable = has_s ? ds.stencil_enable : 0u;

                const bool front_valid = (ds.stencil_front_word & (1u << 16u)) != 0u;
                const bool back_valid = (ds.stencil_back_word & (1u << 16u)) != 0u;
                draw.depth_stencil.front.compare_func =
                    front_valid ? map_cmp_func(ds.stencil_front_word & 0x7u) : NMV2_COMPARE_ALWAYS;
                draw.depth_stencil.front.stencil_fail_op =
                    front_valid ? map_stencil_op_a830((ds.stencil_front_word >> 4u) & 0x7u) : NMV2_STENCIL_KEEP;
                draw.depth_stencil.front.depth_stencil_pass_op =
                    front_valid ? map_stencil_op_a830((ds.stencil_front_word >> 8u) & 0x7u) : NMV2_STENCIL_KEEP;
                draw.depth_stencil.front.depth_fail_op =
                    front_valid ? map_stencil_op_a830((ds.stencil_front_word >> 12u) & 0x7u) : NMV2_STENCIL_KEEP;
                draw.depth_stencil.front.read_mask = ds.stencil_read_write_mask & 0xFFu;
                draw.depth_stencil.front.write_mask = (ds.stencil_read_write_mask >> 16u) & 0xFFu;
                draw.depth_stencil.back.compare_func =
                    back_valid ? map_cmp_func(ds.stencil_back_word & 0x7u) : NMV2_COMPARE_ALWAYS;
                draw.depth_stencil.back.stencil_fail_op =
                    back_valid ? map_stencil_op_a830((ds.stencil_back_word >> 4u) & 0x7u) : NMV2_STENCIL_KEEP;
                draw.depth_stencil.back.depth_stencil_pass_op =
                    back_valid ? map_stencil_op_a830((ds.stencil_back_word >> 8u) & 0x7u) : NMV2_STENCIL_KEEP;
                draw.depth_stencil.back.depth_fail_op =
                    back_valid ? map_stencil_op_a830((ds.stencil_back_word >> 12u) & 0x7u) : NMV2_STENCIL_KEEP;
                draw.depth_stencil.back.read_mask = (ds.stencil_read_write_mask >> 8u) & 0xFFu;
                draw.depth_stencil.back.write_mask = (ds.stencil_read_write_mask >> 24u) & 0xFFu;

                draw.stencil_ref_front = ds.stencil_ref & 0xFFu;
                draw.stencil_ref_back = (ds.stencil_ref >> 8u) & 0xFFu;
                break;
            }
            case NM_CMD_SET_BLEND_COLOR: {
                const uint32_t r = static_cast<uint32_t>(c.inline_args[0] & 0xFFFFFFFFu);
                const uint32_t g = static_cast<uint32_t>(c.inline_args[0] >> 32u);
                const uint32_t b = static_cast<uint32_t>(c.inline_args[1] & 0xFFFFFFFFu);
                const uint32_t a = static_cast<uint32_t>(c.inline_args[1] >> 32u);
                std::memcpy(&draw.blend_color[0], &r, 4u);
                std::memcpy(&draw.blend_color[1], &g, 4u);
                std::memcpy(&draw.blend_color[2], &b, 4u);
                std::memcpy(&draw.blend_color[3], &a, 4u);
                break;
            }
            case NM_CMD_SET_GRAPHICS_BINDLESS: {
                const uint32_t slot = static_cast<uint32_t>(c.inline_args[0]);
                const uint64_t va = c.inline_args[1];
                if (slot >= 8u || (va != 0ULL && (va & 0x3FULL) != 0ULL)) {
                    return fail_at(NM_EMIT_ERR_INVALID_ARGUMENT, __FILE__, __LINE__, ci, c.opcode, "gfx bindless");
                }
                act_bl_ci[slot] = ci;   /* fix16 R2-B2: latest bind per slot (slot < 8 validated) */
                ctx.bl_gfx_va[slot] = va;
                ctx.gfx.bl_va[slot] = va;
                ctx.gfx.bl_dirty_mask |= static_cast<uint8_t>(1u << slot);
                break;
            }
            case NM_CMD_SET_GRAPHICS_CONSTANTS: {
                const uint32_t stage = static_cast<uint32_t>(c.inline_args[0]);
                const uint32_t dst_off = static_cast<uint32_t>(c.inline_args[1]);
                const uint32_t const_row = (stage == 4u) ? 1u : 0u;   /* fix16 R2-B2 */
                StageConstShadow &sc = (stage == 4u) ? ctx.gfx.fs_const : ctx.gfx.vs_const;
                const bool is_indirect = (c.payload_bytes == 0u && c.inline_args[2] != 0ULL && c.inline_args[3] != 0ULL);
                if (is_indirect) {
                    const uint64_t src_va = c.inline_args[2];
                    const uint32_t num_vec4s = static_cast<uint32_t>(c.inline_args[3]);
                    if ((src_va & 0x3FULL) != 0ULL || (dst_off & 3u) != 0u || (num_vec4s & 3u) != 0u ||
                        dst_off >= 512u || num_vec4s > 512u || dst_off + num_vec4s > 512u) {
                        return fail_at(NM_EMIT_ERR_INVALID_ARGUMENT, __FILE__, __LINE__, ci, c.opcode, "gfx const ind");
                    }
                    const uint32_t b0 = dst_off >> 2u;
                    const uint32_t bn = num_vec4s >> 2u;
                    for (uint32_t bi = 0u; bi < bn; ++bi) {
                        sc.block_indirect_va[b0 + bi] = src_va + static_cast<uint64_t>(bi) * 64ULL;
                        /* fix16 R2-B2: latest indirect command per 4-vec4 block (b0+bn <= 128). */
                        act_ind_const_ci[const_row][b0 + bi] = ci;
                    }
                    /* Clear overlapping direct bitmap slots so indirect is authoritative */
                    for (uint32_t k = 0u; k < num_vec4s; ++k) {
                        const uint32_t idx = dst_off + k;
                        sc.valid_bitmap[idx >> 6u] &= ~(1ULL << (idx & 63u));
                    }
                    if (dst_off + num_vec4s > sc.max_vec4) sc.max_vec4 = dst_off + num_vec4s;
                } else if (c.payload_bytes > 0u) {
                    const uint32_t vec4s = (c.payload_bytes + 15u) / 16u;
                    if (dst_off >= 512u || vec4s > 512u || dst_off + vec4s > 512u) {
                        return fail_at(NM_EMIT_ERR_INVALID_ARGUMENT, __FILE__, __LINE__, ci, c.opcode, "gfx const");
                    }
                    std::memset(&sc.dwords[dst_off * 4u], 0, static_cast<size_t>(vec4s) * 16u);
                    std::memcpy(&sc.dwords[dst_off * 4u], payload_base + c.payload_offset, c.payload_bytes);
                    for (uint32_t k = 0u; k < vec4s; ++k) {
                        const uint32_t idx = dst_off + k;
                        sc.valid_bitmap[idx >> 6u] |= (1ULL << (idx & 63u));
                    }
                    /* Direct spans are authoritative: drop indirect for fully-covered 4-vec4 blocks */
                    for (uint32_t blk = dst_off >> 2u; blk <= (dst_off + vec4s - 1u) >> 2u; ++blk) {
                        if (((sc.valid_bitmap[blk >> 4u] >> ((blk & 15u) * 4u)) & 0xFULL) == 0xFULL) {
                            sc.block_indirect_va[blk] = 0ULL;
                            /* fix16 R2-B2: direct span is authoritative for fully-covered
                             * blocks — drop the stale indirect-command tracking (same rule
                             * as block_indirect_va above; blk <= 127 by the <=512 bound). */
                            act_ind_const_ci[const_row][blk] = kNoCi;
                        }
                    }
                    if (dst_off + vec4s > sc.max_vec4) sc.max_vec4 = dst_off + vec4s;
                }
                break;
            }
            case NM_CMD_SET_SHADER_UBO: {
                const uint32_t stage = static_cast<uint32_t>(c.inline_args[0]);
                const uint32_t idx = static_cast<uint32_t>(c.inline_args[1]);
                const uint64_t va = c.inline_args[2];
                const uint64_t sz = c.inline_args[3];
                if (idx >= 16u) {
                    static std::atomic<uint32_t> s_ubo_warn{0};
                    if (s_ubo_warn.fetch_add(1u, std::memory_order_relaxed) < 32u) {
                        std::fprintf(stderr, "[nmv2-a830-warn] stage=%u ubo_slot=%u >= 16 dropped\n", stage, idx);
                    }
                    break;
                }
                if (va == 0ULL || sz == 0ULL || (va & 0xFULL) != 0ULL) {
                    return fail_at(NM_EMIT_ERR_INVALID_ARGUMENT, __FILE__, __LINE__, ci, c.opcode, "gfx ubo");
                }
                act_ubo_ci[(stage == 4u) ? 1u : 0u][idx] = ci;   /* fix16 R2-B2: stage x slot < 16 */
                const uint32_t vec4s = static_cast<uint32_t>(std::min<uint64_t>((sz + 15ULL) / 16ULL, 0x7FFFULL));
                const uint32_t dw0 = pm4_a830_pack_ubo_dw0(va);
                const uint32_t dw1 = pm4_a830_pack_ubo_dw1(va, vec4s);
                if (stage == 4u) {
                    ctx.gfx.fs_ubo_mask |= static_cast<uint16_t>(1u << idx);
                    ctx.gfx.fs_ubo_desc[idx][0] = dw0;
                    ctx.gfx.fs_ubo_desc[idx][1] = dw1;
                } else {
                    ctx.gfx.vs_ubo_mask |= static_cast<uint16_t>(1u << idx);
                    ctx.gfx.vs_ubo_desc[idx][0] = dw0;
                    ctx.gfx.vs_ubo_desc[idx][1] = dw1;
                }
                break;
            }
            case NM_CMD_SET_VERTEX_BUFFERS: {
                if (c.payload_bytes < sizeof(NmVertexInputPayload)) {
                    return fail_at(NM_EMIT_ERR_INVALID_ARGUMENT, __FILE__, __LINE__, ci, c.opcode, "short vtx input");
                }
                NmVertexInputPayload vi{};
                std::memcpy(&vi, payload_base + c.payload_offset, sizeof(vi));
                if (vi.binding_count > 16u || vi.attr_count > 16u) {
                    return fail_at(NM_EMIT_ERR_INVALID_ARGUMENT, __FILE__, __LINE__, ci, c.opcode, "bad vtx counts");
                }
                act_vfd_ci = ci;   /* fix16 R2-B2: one active VB description, latest wins */
                CabiVfdState next_vfd{};
                next_vfd.binding_count = vi.binding_count;
                next_vfd.attr_count = vi.attr_count;
                for (uint32_t bi = 0u; bi < vi.binding_count; ++bi) {
                    const auto &b = vi.bindings[bi];
                    if (b.va == 0ULL || b.size_bytes == 0ULL) {
                        next_vfd.vb_va[bi] = 0ULL;
                        next_vfd.vb_size[bi] = 0u;
                        next_vfd.vb_stride[bi] = 0u;
                        continue;
                    }
                    next_vfd.vb_va[bi] = b.va;
                    next_vfd.vb_size[bi] = static_cast<uint32_t>(std::min<uint64_t>(b.size_bytes, 0xFFFFFFFFULL));
                    next_vfd.vb_stride[bi] = b.stride;
                }
                for (uint32_t ai = 0u; ai < vi.attr_count; ++ai) {
                    const auto &a = vi.attrs[ai];
                    const uint32_t dst_reg = a.dst_regid & 0xFFu;
                    const uint32_t shader_wrmask = (a.dst_regid >> 8u) & 0xFu;
                    if (a.buffer_index >= vi.binding_count || a.offset > 0xFFFu || (a.dst_regid & ~0xFFFu) != 0u) {
                        return fail_at(NM_EMIT_ERR_INVALID_ARGUMENT, __FILE__, __LINE__, ci, c.opcode, "bad vtx attr");
                    }
                    if (next_vfd.vb_va[a.buffer_index] == 0ULL) {
                        return fail_at(NM_EMIT_ERR_INVALID_ARGUMENT, __FILE__, __LINE__, ci, c.opcode, "unbound attr vb");
                    }
                    bool is_float = true;
                    uint32_t writemask = 0xFu;
                    uint32_t vswap = static_cast<uint32_t>(NMV2_SWAP_WZYX);
                    const uint32_t hw_vfmt = map_vertex_format_a830(a.vertex_format, is_float, writemask, vswap);
                    if (hw_vfmt == static_cast<uint32_t>(NMV2_FMT6_NONE)) {
                        return fail_at(NM_EMIT_ERR_UNSUPPORTED_FEATURE, __FILE__, __LINE__, ci, c.opcode, "bad vtx fmt");
                    }
                    const bool instanced = (vi.bindings[a.buffer_index].step_function != 0u);
                    const uint32_t eff_wrmask = (shader_wrmask != 0u) ? shader_wrmask : writemask;
                    next_vfd.fetch_instr[ai] =
                        (a.buffer_index & 0x1Fu) |
                        ((a.offset & 0xFFFu) << 5u) |
                        (instanced ? (1u << 17u) : 0u) |
                        ((hw_vfmt & 0xFFu) << 20u) |
                        ((vswap & 0x3u) << 28u) |
                        (1u << 30u) |
                        (is_float ? (1u << 31u) : 0u);
                    next_vfd.fetch_step_rate[ai] = 1u;
                    next_vfd.dest_cntl[ai] = (eff_wrmask & 0xFu) | ((dst_reg & 0xFFu) << 4u);
                }
                vfd_st = next_vfd;
                break;
            }
            case NM_CMD_SET_DEPTH_BIAS: {
                /* MAPS-B5②: dynamic polygon offset + clip mode (pm4-a740 emitter.cpp:1809-1844
                 * / sysmem_3d.cpp:3550-3598; Mesa tu_pipeline.cc:3127-3133, 3562-3571).
                 * inline_args[0] = bias | slope<<32, [1] = clamp | clip_clamp<<32, [2] = flags. */
                const uint32_t bias_u = static_cast<uint32_t>(c.inline_args[0] & 0xFFFFFFFFu);
                const uint32_t slope_u = static_cast<uint32_t>(c.inline_args[0] >> 32u);
                const uint32_t clamp_u = static_cast<uint32_t>(c.inline_args[1] & 0xFFFFFFFFu);
                const uint32_t clip_clamp = static_cast<uint32_t>(c.inline_args[1] >> 32u);
                const uint32_t db_flags = static_cast<uint32_t>(c.inline_args[2] & 0xFFFFFFFFu);
                float fv;
                std::memcpy(&fv, &bias_u, sizeof(fv));
                draw.depth_bias = fv;
                std::memcpy(&fv, &slope_u, sizeof(fv));
                draw.depth_bias_slope_scale = fv;
                std::memcpy(&fv, &clamp_u, sizeof(fv));
                draw.depth_bias_clamp = fv;
                if ((db_flags & NM_DEPTH_BIAS_FLAG_HAS_CULL_STATE) != 0u) {
                    draw.cull_mode = map_cull_mode((db_flags >> NM_DEPTH_BIAS_CULL_SHIFT) & NM_DEPTH_BIAS_CULL_MASK);
                    draw.winding = ((db_flags & NM_DEPTH_BIAS_FLAG_FRONT_CW) != 0u)
                                       ? NMV2_WINDING_CW : NMV2_WINDING_CCW;
                }
                if ((db_flags & NM_DEPTH_BIAS_FLAG_APPLY_CLIP_MODE) != 0u) {
                    const bool clamp_mode = (clip_clamp != 0u);
                    const bool vpx = ((db_flags & NM_DEPTH_BIAS_FLAG_VP_XFORM_DISABLE) != 0u);
                    ctx.dyn_clip_valid = true;
                    ctx.dyn_vp_xform_disable = vpx ? 1u : 0u;
                    ctx.dyn_znear_clip_disable = (clamp_mode || vpx) ? 1u : 0u;
                    ctx.dyn_zfar_clip_disable = (clamp_mode || vpx) ? 1u : 0u;
                    ctx.dyn_neg1_to_1_valid = true;
                    ctx.dyn_neg1_to_1 = ((db_flags & NM_DEPTH_BIAS_FLAG_DEPTH_CLIP_NEG1_TO_1) != 0u) ? 1u : 0u;
                }
                break;
            }
            case NM_CMD_SET_FS_PREFETCH:
            case NM_CMD_SET_VISIBILITY_RESULT:
            case NM_CMD_SIGNAL_FENCE:
            case NM_CMD_WAIT_FENCE:
                break;
            case NM_CMD_DRAW_PRIMITIVES: {
                if (!has_pipe || !draw.vs) {
                    return fail_at(NM_EMIT_ERR_INVALID_ARGUMENT, __FILE__, __LINE__, ci, c.opcode, "draw no pipeline");
                }
                draw.primitive_type = map_prim_type(static_cast<uint32_t>(c.inline_args[0]));
                draw.vertex_start = static_cast<uint32_t>(c.inline_args[1] & 0xFFFFFFFFu);
                draw.vertex_count = static_cast<uint32_t>(c.inline_args[1] >> 32u);
                draw.instance_count = static_cast<uint32_t>(c.inline_args[2] & 0xFFFFFFFFu);
                draw.base_instance = static_cast<uint32_t>(c.inline_args[2] >> 32u);
                draw.indexed = 0u;
                draw.is_indirect = 0u;
                draw.prim_restart_explicit = 0u;
                draw.indirect_draw_count = 0u;
                draw.indirect_stride = 0u;
                if (should_skip_draw_for_tile()) {
                    tile_pending_barrier_mask |= (draw.memory_barrier_mask & ~NMV2_BARRIER_FB_FETCH);
                    break;
                }
                if (!nm_rp.use_gmem && !ctx.recording_gmem_ib2 && !(tile_clip && tile_clip->active)) {
                    const NmEmitStatus rst = split_sysmem_midpass(
                        estimate_draw_ib_dwords(ctx, draw, &vfd_st, fb_info), ci);
                    if (rst != NM_EMIT_OK) {
                        return fail_at(rst, __FILE__, __LINE__, ci, c.opcode, "emit_draw capacity");
                    }
                }
                const bool same_pso = a830_sds_enabled() && (emitted_pso_ci == act_pso_ci) && (act_pso_ci != kNoCi);
                const uint8_t skip_imm = same_pso ? 1u : 0u;
                const uint8_t skip_sp = (same_pso &&
                                         ctx.gfx.vs_const.max_vec4 <= emitted_vs_max_vec4 &&
                                         ctx.gfx.fs_const.max_vec4 <= emitted_fs_max_vec4)
                                            ? 1u : 0u;
                const uint32_t saved_b = draw.memory_barrier_mask;
                draw.memory_barrier_mask |= tile_pending_barrier_mask;
                tile_pending_barrier_mask = 0u;
                const nmv2_status_t st = emit_configured_draw_a830(
                    ctx, draw, fb_info, &pipe_st, &vfd_st, pass_idx, draw_idx, skip_imm, skip_sp);
                draw.memory_barrier_mask = saved_b;
                if (st != NMV2_OK) return fail_at(map_nmv2_status(st), __FILE__, __LINE__, ci, c.opcode, "emit_draw");
                emitted_pso_ci = act_pso_ci;
                emitted_vs_max_vec4 = std::max<uint32_t>(emitted_vs_max_vec4, ctx.gfx.vs_const.max_vec4);
                emitted_fs_max_vec4 = std::max<uint32_t>(emitted_fs_max_vec4, ctx.gfx.fs_const.max_vec4);
                break;
            }
            case NM_CMD_DRAW_INDEXED_PRIMITIVES: {
                if (!has_pipe || !draw.vs) {
                    return fail_at(NM_EMIT_ERR_INVALID_ARGUMENT, __FILE__, __LINE__, ci, c.opcode, "drawidx no pipe");
                }
                nmv2_bo_t idx_bo{};
                idx_bo.handle = 1ULL;
                idx_bo.iova = c.inline_args[0];
                idx_bo.size = c.inline_args[4];
                draw.primitive_type = map_prim_type(static_cast<uint32_t>(c.inline_args[1] & 0xFFFFFFFFu));
                draw.index_type = static_cast<uint32_t>(c.inline_args[1] >> 32u);
                draw.vertex_count = static_cast<uint32_t>(c.inline_args[2] & 0xFFFFFFFFu);
                draw.instance_count = static_cast<uint32_t>(c.inline_args[2] >> 32u);
                draw.base_vertex = static_cast<int32_t>(c.inline_args[3] & 0xFFFFFFFFu);
                draw.base_instance = static_cast<uint32_t>(c.inline_args[3] >> 32u);
                draw.indexed = 1u;
                draw.index_bo = &idx_bo;
                draw.is_indirect = 0u;
                draw.indirect_draw_count = 0u;
                draw.indirect_stride = 0u;
                draw.prim_restart_explicit = 0u;
                draw.prim_restart_enable = 0u;
                draw.prim_restart_has_custom = 0u;
                draw.prim_restart_custom_index = 0u;
                if (c.payload_bytes >= 8u) {
                    uint32_t pr_words[2]{};
                    std::memcpy(pr_words, payload_base + c.payload_offset, 8u);
                    const bool disable_pr = (pr_words[0] & NM_PRIM_RESTART_FLAG_DISABLE) != 0u;
                    const bool custom_pr = (pr_words[0] & NM_PRIM_RESTART_FLAG_CUSTOM_INDEX) != 0u;
                    if (disable_pr || custom_pr) {
                        draw.prim_restart_explicit = 1u;
                        draw.prim_restart_enable = disable_pr ? 0u : 1u;
                        draw.prim_restart_has_custom = (!disable_pr && custom_pr) ? 1u : 0u;
                        draw.prim_restart_custom_index = pr_words[1];
                    }
                }
                if (should_skip_draw_for_tile()) {
                    tile_pending_barrier_mask |= (draw.memory_barrier_mask & ~NMV2_BARRIER_FB_FETCH);
                    break;
                }
                if (!nm_rp.use_gmem && !ctx.recording_gmem_ib2 && !(tile_clip && tile_clip->active)) {
                    const NmEmitStatus rst = split_sysmem_midpass(
                        estimate_draw_ib_dwords(ctx, draw, &vfd_st, fb_info), ci);
                    if (rst != NM_EMIT_OK) {
                        return fail_at(rst, __FILE__, __LINE__, ci, c.opcode, "emit_draw_idx capacity");
                    }
                }
                const bool same_pso = a830_sds_enabled() && (emitted_pso_ci == act_pso_ci) && (act_pso_ci != kNoCi);
                const uint8_t skip_imm = same_pso ? 1u : 0u;
                const uint8_t skip_sp = (same_pso &&
                                         ctx.gfx.vs_const.max_vec4 <= emitted_vs_max_vec4 &&
                                         ctx.gfx.fs_const.max_vec4 <= emitted_fs_max_vec4)
                                            ? 1u : 0u;
                const uint32_t saved_b = draw.memory_barrier_mask;
                draw.memory_barrier_mask |= tile_pending_barrier_mask;
                tile_pending_barrier_mask = 0u;
                const nmv2_status_t st = emit_configured_draw_a830(
                    ctx, draw, fb_info, &pipe_st, &vfd_st, pass_idx, draw_idx, skip_imm, skip_sp);
                draw.memory_barrier_mask = saved_b;
                if (st != NMV2_OK) return fail_at(map_nmv2_status(st), __FILE__, __LINE__, ci, c.opcode, "emit_draw_idx");
                emitted_pso_ci = act_pso_ci;
                emitted_vs_max_vec4 = std::max<uint32_t>(emitted_vs_max_vec4, ctx.gfx.vs_const.max_vec4);
                emitted_fs_max_vec4 = std::max<uint32_t>(emitted_fs_max_vec4, ctx.gfx.fs_const.max_vec4);
                break;
            }
            case NM_CMD_DRAW_PRIMITIVES_INDIRECT: {
                if (!has_pipe || !draw.vs) {
                    return fail_at(NM_EMIT_ERR_INVALID_ARGUMENT, __FILE__, __LINE__, ci, c.opcode, "drawind no pipe");
                }
                draw.primitive_type = map_prim_type(static_cast<uint32_t>(c.inline_args[1] & 0xFFFFFFFFu));
                const uint32_t draw_count = static_cast<uint32_t>(c.inline_args[1] >> 32u);
                const uint32_t stride = static_cast<uint32_t>(c.inline_args[2] & 0xFFFFFFFFu);
                draw.indexed = 0u;
                draw.is_indirect = 1u;
                draw.indirect_iova = c.inline_args[0];
                draw.indirect_offset = 0ULL;
                draw.prim_restart_explicit = 0u;
                draw.indirect_draw_count = 0u;
                draw.indirect_stride = 0u;
                if (should_skip_draw_for_tile()) {
                    tile_pending_barrier_mask |= (draw.memory_barrier_mask & ~NMV2_BARRIER_FB_FETCH);
                    break;
                }
                if (draw_count == 0u) break;   /* safe skip */
                if (!ctx.indirect_wfm_done) {
                    if (!nm_rp.use_gmem && !ctx.recording_gmem_ib2 && !(tile_clip && tile_clip->active)) {
                        const NmEmitStatus rst_wfm = split_sysmem_midpass(16u, ci);
                        if (rst_wfm != NM_EMIT_OK) {
                            return fail_at(rst_wfm, __FILE__, __LINE__, ci, c.opcode, "indirect wfm room");
                        }
                    } else if (!ensure_stream_scratch_capacity(ctx, 24u)) {
                        return fail_at(NM_EMIT_ERR_OUT_OF_CAPACITY, __FILE__, __LINE__, ci, c.opcode, "indirect wfm cap");
                    }
                    const nmv2_status_t wst = nmv2_pm4_emit_rb_to_tpl1_barrier(&ctx.stream, true, false, true, true);
                    if (wst != NMV2_OK) {
                        return fail_at(map_nmv2_status(wst), __FILE__, __LINE__, ci, c.opcode, "indirect wfm");
                    }
                    const nmv2_status_t mst = nmv2_pm4_emit_pkt7(&ctx.stream, NMV2_CP_WAIT_FOR_ME, NULL, 0u);
                    if (mst != NMV2_OK) {
                        return fail_at(map_nmv2_status(mst), __FILE__, __LINE__, ci, c.opcode, "indirect wait_for_me");
                    }
                    ctx.indirect_wfm_done = true;
                }
                const bool can_ind_multi = a830_indirect_multi_enabled() &&
                                           draw.vs->driver_params_words > 0u &&
                                           draw.vs->driver_params_vec4_offset < 512u &&
                                           (draw_count <= 1u || stride >= 16u);
                const uint32_t loop_cnt = can_ind_multi ? 1u : draw_count;
                for (uint32_t di = 0u; di < loop_cnt; ++di) {
                    draw.indirect_offset = can_ind_multi ? 0ULL : (static_cast<uint64_t>(di) * stride);
                    draw.indirect_draw_count = can_ind_multi ? draw_count : 1u;
                    draw.indirect_stride = can_ind_multi ? (stride ? stride : 16u) : 0u;
                    if (!nm_rp.use_gmem && !ctx.recording_gmem_ib2 && !(tile_clip && tile_clip->active)) {
                        const NmEmitStatus rst = split_sysmem_midpass(
                            estimate_draw_ib_dwords(ctx, draw, &vfd_st, fb_info), ci);
                        if (rst != NM_EMIT_OK) {
                            return fail_at(rst, __FILE__, __LINE__, ci, c.opcode, "emit_draw_ind capacity");
                        }
                    }
                    const bool same_pso = a830_sds_enabled() && (emitted_pso_ci == act_pso_ci) && (act_pso_ci != kNoCi);
                    const uint8_t skip_imm = same_pso ? 1u : 0u;
                    const uint8_t skip_sp = (same_pso &&
                                             ctx.gfx.vs_const.max_vec4 <= emitted_vs_max_vec4 &&
                                             ctx.gfx.fs_const.max_vec4 <= emitted_fs_max_vec4)
                                                ? 1u : 0u;
                    const uint32_t saved_b = draw.memory_barrier_mask;
                    draw.memory_barrier_mask |= tile_pending_barrier_mask;
                    tile_pending_barrier_mask = 0u;
                    const nmv2_status_t st = emit_configured_draw_a830(
                        ctx, draw, fb_info, &pipe_st, &vfd_st, pass_idx, draw_idx, skip_imm, skip_sp);
                    draw.memory_barrier_mask = saved_b;
                    if (st != NMV2_OK) return fail_at(map_nmv2_status(st), __FILE__, __LINE__, ci, c.opcode, "emit_draw_ind");
                    emitted_pso_ci = act_pso_ci;
                    emitted_vs_max_vec4 = std::max<uint32_t>(emitted_vs_max_vec4, ctx.gfx.vs_const.max_vec4);
                    emitted_fs_max_vec4 = std::max<uint32_t>(emitted_fs_max_vec4, ctx.gfx.fs_const.max_vec4);
                }
                break;
            }

            case NM_CMD_DRAW_INDEXED_PRIMITIVES_INDIRECT: {
                if (!has_pipe || !draw.vs) {
                    return fail_at(NM_EMIT_ERR_INVALID_ARGUMENT, __FILE__, __LINE__, ci, c.opcode, "drawindi no pipe");
                }
                const uint64_t idx_va = c.inline_args[0];
                const uint64_t ind_va = c.inline_args[1];
                const uint32_t prim_type = static_cast<uint32_t>(c.inline_args[2] & 0xFFFFFFFFu);
                const uint32_t idx_type = static_cast<uint32_t>(c.inline_args[2] >> 32u);
                const uint32_t max_indices = static_cast<uint32_t>(c.inline_args[3] & 0xFFFFFFFFu);
                const uint32_t draw_count = static_cast<uint32_t>(c.inline_args[3] >> 32u);
                const uint32_t stride = static_cast<uint32_t>(c.inline_args[4] & 0xFFFFFFFFu);
                if (idx_va == 0ULL || ind_va == 0ULL || max_indices == 0u) {
                    return fail_at(NM_EMIT_ERR_INVALID_ARGUMENT, __FILE__, __LINE__, ci, c.opcode, "drawindi args");
                }
                if (idx_type > static_cast<uint32_t>(NM_INDEX_TYPE_UINT32) ||
                    (draw_count > 1u && (stride & 3u) != 0u) ||
                    (idx_va & ((idx_type == NM_INDEX_TYPE_UINT32) ? 3ULL : 1ULL)) != 0ULL) {
                    return fail_at(NM_EMIT_ERR_INVALID_ARGUMENT, __FILE__, __LINE__, ci, c.opcode, "drawindi align");
                }
                nmv2_bo_t idx_bo{};
                idx_bo.handle = 1ULL;
                idx_bo.iova = idx_va;
                idx_bo.size = static_cast<uint64_t>(max_indices) * ((idx_type == NM_INDEX_TYPE_UINT32) ? 4u : 2u);
                draw.primitive_type = map_prim_type(prim_type);
                draw.index_type = idx_type;
                draw.indexed = 1u;
                draw.index_bo = &idx_bo;
                draw.is_indirect = 1u;
                draw.indirect_iova = ind_va;
                draw.indirect_offset = 0ULL;
                draw.indirect_draw_count = 0u;
                draw.indirect_stride = 0u;
                draw.prim_restart_explicit = 0u;
                draw.prim_restart_enable = 0u;
                draw.prim_restart_has_custom = 0u;
                draw.prim_restart_custom_index = 0u;
                if (c.payload_bytes >= 8u) {
                    uint32_t pr_words[2]{};
                    std::memcpy(pr_words, payload_base + c.payload_offset, 8u);
                    const bool disable_pr = (pr_words[0] & NM_PRIM_RESTART_FLAG_DISABLE) != 0u;
                    const bool custom_pr = (pr_words[0] & NM_PRIM_RESTART_FLAG_CUSTOM_INDEX) != 0u;
                    if (disable_pr || custom_pr) {
                        draw.prim_restart_explicit = 1u;
                        draw.prim_restart_enable = disable_pr ? 0u : 1u;
                        draw.prim_restart_has_custom = (!disable_pr && custom_pr) ? 1u : 0u;
                        draw.prim_restart_custom_index = pr_words[1];
                    }
                }
                if (should_skip_draw_for_tile()) {
                    tile_pending_barrier_mask |= (draw.memory_barrier_mask & ~NMV2_BARRIER_FB_FETCH);
                    break;
                }
                if (draw_count == 0u) break;
                if (!ctx.indirect_wfm_done) {
                    if (!nm_rp.use_gmem && !ctx.recording_gmem_ib2 && !(tile_clip && tile_clip->active)) {
                        const NmEmitStatus rst_wfm = split_sysmem_midpass(16u, ci);
                        if (rst_wfm != NM_EMIT_OK) {
                            return fail_at(rst_wfm, __FILE__, __LINE__, ci, c.opcode, "indirect wfm room");
                        }
                    } else if (!ensure_stream_scratch_capacity(ctx, 24u)) {
                        return fail_at(NM_EMIT_ERR_OUT_OF_CAPACITY, __FILE__, __LINE__, ci, c.opcode, "indirect wfm cap");
                    }
                    const nmv2_status_t wst = nmv2_pm4_emit_rb_to_tpl1_barrier(&ctx.stream, true, false, true, true);
                    if (wst != NMV2_OK) {
                        return fail_at(map_nmv2_status(wst), __FILE__, __LINE__, ci, c.opcode, "indirect wfm");
                    }
                    const nmv2_status_t mst = nmv2_pm4_emit_pkt7(&ctx.stream, NMV2_CP_WAIT_FOR_ME, NULL, 0u);
                    if (mst != NMV2_OK) {
                        return fail_at(map_nmv2_status(mst), __FILE__, __LINE__, ci, c.opcode, "indirect wait_for_me");
                    }
                    ctx.indirect_wfm_done = true;
                }
                const bool can_ind_multi = a830_indirect_multi_enabled() &&
                                           draw.vs->driver_params_words > 0u &&
                                           draw.vs->driver_params_vec4_offset < 512u &&
                                           (draw_count <= 1u || stride >= 20u);
                const uint32_t loop_cnt = can_ind_multi ? 1u : draw_count;
                for (uint32_t di = 0u; di < loop_cnt; ++di) {
                    draw.indirect_offset = can_ind_multi ? 0ULL : (static_cast<uint64_t>(di) * stride);
                    draw.indirect_draw_count = can_ind_multi ? draw_count : 1u;
                    draw.indirect_stride = can_ind_multi ? (stride ? stride : 20u) : 0u;
                    if (!nm_rp.use_gmem && !ctx.recording_gmem_ib2 && !(tile_clip && tile_clip->active)) {
                        const NmEmitStatus rst = split_sysmem_midpass(
                            estimate_draw_ib_dwords(ctx, draw, &vfd_st, fb_info), ci);
                        if (rst != NM_EMIT_OK) {
                            return fail_at(rst, __FILE__, __LINE__, ci, c.opcode, "emit_draw_indi capacity");
                        }
                    }
                    const bool same_pso = a830_sds_enabled() && (emitted_pso_ci == act_pso_ci) && (act_pso_ci != kNoCi);
                    const uint8_t skip_imm = same_pso ? 1u : 0u;
                    const uint8_t skip_sp = (same_pso &&
                                             ctx.gfx.vs_const.max_vec4 <= emitted_vs_max_vec4 &&
                                             ctx.gfx.fs_const.max_vec4 <= emitted_fs_max_vec4)
                                                ? 1u : 0u;
                    const uint32_t saved_b = draw.memory_barrier_mask;
                    draw.memory_barrier_mask |= tile_pending_barrier_mask;
                    tile_pending_barrier_mask = 0u;
                    const nmv2_status_t st = emit_configured_draw_a830(
                        ctx, draw, fb_info, &pipe_st, &vfd_st, pass_idx, draw_idx, skip_imm, skip_sp);
                    draw.memory_barrier_mask = saved_b;
                    if (st != NMV2_OK) return fail_at(map_nmv2_status(st), __FILE__, __LINE__, ci, c.opcode, "emit_draw_indi");
                    emitted_pso_ci = act_pso_ci;
                    emitted_vs_max_vec4 = std::max<uint32_t>(emitted_vs_max_vec4, ctx.gfx.vs_const.max_vec4);
                    emitted_fs_max_vec4 = std::max<uint32_t>(emitted_fs_max_vec4, ctx.gfx.fs_const.max_vec4);
                }
                break;
            }
            case NM_CMD_BARRIER: {
                const bool clean_depth = (c.inline_args[0] & NM_STAGE_DEPTH_STENCIL) != 0ULL;
                if (!nm_rp.use_gmem && !ctx.recording_gmem_ib2 && !(tile_clip && tile_clip->active)) {
                    const NmEmitStatus rst = split_sysmem_midpass(12u, ci);
                    if (rst != NM_EMIT_OK) {
                        return fail_at(rst, __FILE__, __LINE__, ci, c.opcode, "inpass barrier capacity");
                    }
                } else if (!ensure_stream_scratch_capacity(ctx, 24u)) {
                    return fail_at(NM_EMIT_ERR_OUT_OF_CAPACITY, __FILE__, __LINE__, ci, c.opcode, "inpass barrier cap");
                }
                const nmv2_status_t bst = nmv2_pm4_emit_rb_to_tpl1_barrier(
                    &ctx.stream, true, clean_depth, true, true);
                if (bst != NMV2_OK) return fail_at(map_nmv2_status(bst), __FILE__, __LINE__, ci, c.opcode, "inpass barrier");
                break;
            }
            default:
                return fail_at(NM_EMIT_ERR_INVALID_COMMAND_OPCODE, __FILE__, __LINE__, ci, c.opcode, "invalid inner cmd");
        }
    }
    return NM_EMIT_OK;
}

struct A830ComputeReflection {
    uint32_t instrlen;
    uint32_t shared_size_bytes;
    uint32_t threadsize_mode;
    uint32_t flags;
    uint32_t local_id_regid;
    uint32_t linear_local_id_regid;
    uint32_t wgid_constid;
    uint32_t wgsize_constid;
    uint32_t wgoffset_constid;
    uint32_t wg_tile_width;
    uint32_t wg_tile_height;
    uint32_t ntex_nsamp_nuav;
    uint64_t pvtmem_va;
    uint32_t pvtmem_size_per_item;
    uint32_t pvtmem_hw_stack_size;
    uint32_t pvtmem_total_size;
    uint32_t pvtmem_stack_offset;
};
static_assert(sizeof(A830ComputeReflection) == 72u, "NmComputePipelineReflection ABI mismatch");

constexpr uint32_t kA830CsReflectEarlyPreamble = 1u << 0;
constexpr uint32_t kA830CsReflectBindlessTex   = 1u << 1;
constexpr uint32_t kA830CsReflectBindlessSamp  = 1u << 2;
constexpr uint32_t kA830CsReflectBindlessUav   = 1u << 3;
constexpr uint32_t kA830CsReflectBindlessUbo   = 1u << 4;
constexpr uint32_t kA830CsReflectWgZFirst      = 1u << 5;
constexpr uint32_t kA830CsReflectWiTiled       = 1u << 6;
constexpr uint32_t kA830CsReflectPvtPerWave    = 1u << 7;
constexpr uint32_t kA830CsReflectRoundRobin    = 1u << 8;

static inline bool is_valid_wie_shared_gpr(uint32_t reg) {
    /* Mesa tu_shader.cc:2227-2230 (#237.5): shared GPRs r48..r55 (0xC0..0xDF) or r63.x (0xFC). */
    return reg == 0xFCu || (reg >= 0xC0u && reg < 0xE0u);
}

struct A830ComputeState {
    struct PendingBl {
        uint32_t slot;
        uint64_t va;
    };
    struct PendingUbo {
        uint32_t idx;
        uint64_t va;
        uint64_t bytes;
    };
    struct PendingConst {
        uint32_t dst_off_vec4;
        bool is_indirect;
        uint64_t src_va;
        uint32_t num_vec4s;
        uint32_t payload_offset;
        uint32_t payload_bytes;
    };

    bool valid = false;
    bool pipeline_dirty = false;
    uint64_t cs_iova = 0ULL;
    uint32_t constlen_vec4 = 0u;
    uint32_t full_regs = 0u;
    uint32_t half_regs = 0u;
    uint32_t branchstack = 0u;
    uint32_t instrlen = 1u;
    uint32_t shared_size_bytes = 0u;
    uint32_t shared_size_blocks = 1u;
    uint32_t bindless_mask = 0xFu;
    bool early_preamble = false;
    bool wg_rast_z_first = false;
    bool workitem_rast_tiled = false;
    bool pvtmem_per_wave = false;
    bool round_robin_mode = false;
    uint32_t local_id_regid = 0xFCu;
    uint32_t linear_local_id_regid = 0xFCu;
    uint32_t wgid_constid = 0xFCu;
    uint32_t wgsize_constid = 0xFCu;
    uint32_t wgoffset_constid = 0xFCu;
    uint32_t wg_tile_width = 4u;
    uint32_t wg_tile_height = 4u;
    // Stage B.4: dirty-tracked dynamic per-dispatch SP_CS_WIE_CNTL_1 / SP_CS_WGE_CNTL state
    // (Mesa fd6_compute.cc:42-53, 143-146: WORKITEMRASTORDER_TILED + Z-first + ly-adaptive tile_h).
    bool wie_wge_emitted = false;
    bool last_eff_tiled = false;
    bool last_eff_z_first = false;
    uint32_t last_tile_h = 4u;
    uint32_t ntex = 0u;
    uint32_t nsamp = 0u;
    uint32_t nuav = 0u;
    uint64_t pvtmem_va = 0ULL;
    uint32_t pvtmem_size_per_item = 0u;
    uint32_t pvtmem_hw_stack_size = 0u;
    uint32_t pvtmem_total_size = 0u;
    uint32_t pvtmem_stack_offset = 0u;
    std::vector<PendingBl> pending_bl;
    std::vector<PendingUbo> pending_ubos;
    std::vector<PendingConst> pending_consts;
};

static nmv2_status_t emit_compute_pipeline_state_a830(nmv2_pm4_stream_t *stream,
                                                      A830ComputeState &cs,
                                                      bool &sp_const_emitted) {
    /* Mesa fd6_program.cc:227 & fd6_compute.cc:38-39: !supports_double_threadsize requires
     * THREAD128 (1) on SP_CS_CNTL_0 / SP_CS_WIE_CNTL_1 / SP_CS_WGE_CNTL, THREADMODE = MULTI (0)
     * (adreno_common.xml:340-343), and SP_PS_WAVE_CNTL = 0 (a6xx.xml:4701 A8XX variant).
     */
    const uint32_t thrsz_cs = 1u;
    const uint32_t branchstack_hw = (cs.branchstack + 1u) & ~1u;
    const enum nmv2_a6xx_const_ram_mode cram_mode =
        (cs.constlen_vec4 > 256u) ? NMV2_CONSTLEN_512 :
        (cs.constlen_vec4 > 192u) ? NMV2_CONSTLEN_256 :
        (cs.constlen_vec4 > 128u) ? NMV2_CONSTLEN_192 : NMV2_CONSTLEN_128;

    nmv2_status_t st = NMV2_OK;

    /* fix14 §2 A4: SP_MODE_CNTL (= GL_DEMOTE 0x5, identical to the value the segment preamble
     * already programs), SP_PS_WAVE_CNTL / SP_CS_HYSTERESIS / SP_CS_VGS_CNTL / SP_CS_PROGRAM_COUNTER_OFFSET
     * are hard-wired constants here, so they only need programming once per IB segment. */
    if (!sp_const_emitted) {
        st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_SP_MODE_CNTL,
                               PM4_A830_SP_MODE_CNTL_GL_DEMOTE);
        if (st != NMV2_OK) return st;
        st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_SP_PS_WAVE_CNTL, 0u);
        if (st != NMV2_OK) return st;
        st = nmv2_pm4_emit_reg(stream, NMV2_REG_A8XX_SP_CS_HYSTERESIS, 0u);
        if (st != NMV2_OK) return st;
        st = nmv2_pm4_emit_reg(stream, NMV2_REG_A7XX_SP_CS_VGS_CNTL, 0u);
        if (st != NMV2_OK) return st;
        st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_SP_CS_PROGRAM_COUNTER_OFFSET, 0u);
        if (st != NMV2_OK) return st;
    }

    st = nmv2_pm4_emit_reg(stream, PM4_A830_REG_SP_UPDATE_CNTL, PM4_A830_SP_UPDATE_CS_STATE);
    if (st != NMV2_OK) return st;

    /* SP_CS_CONST_CONFIG (0xA9CD) MUST enable READ_IMM_SHARED_CONSTS (bit 9) BEFORE any
     * CP_LOAD_STATE6_FRAG(SB6_CS_SHADER, ST6_CONSTANTS / ST6_UBO) uploads run!
     */
    st = nmv2_pm4_emit_reg(stream, PM4_A830_REG_SP_CS_CONST_CONFIG,
                           pm4_a830_pack_cs_const_config(cs.constlen_vec4, 1u, 1u));
    if (st != NMV2_OK) return st;

    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_SP_CS_CONFIG,
                           nmv2_a8xx_sp_xs_config(1u, cs.ntex, cs.nsamp, cs.nuav, cs.bindless_mask));
    if (st != NMV2_OK) return st;

    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_SP_CS_CNTL_0,
                           nmv2_a8xx_sp_cs_cntl_0(cs.half_regs, cs.full_regs, branchstack_hw,
                                                  thrsz_cs, cs.round_robin_mode ? 1u : 0u,
                                                  cs.early_preamble ? 1u : 0u, 1u /* mergedregs */));
    if (st != NMV2_OK) return st;

    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_SP_CS_CNTL_1,
                           nmv2_a8xx_sp_cs_cntl_1(cs.shared_size_blocks, cram_mode, 0u));
    if (st != NMV2_OK) return st;

    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_SP_CS_INSTR_SIZE, cs.instrlen ? cs.instrlen : 1u);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg64(stream, NMV2_REG_A6XX_SP_CS_BASE, cs.cs_iova);
    if (st != NMV2_OK) return st;

    const bool has_pvt = (cs.pvtmem_va != 0ULL && cs.pvtmem_total_size != 0u);
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_SP_CS_PVT_MEM_PARAM,
                           has_pvt ? pm4_a830_pack_pvt_mem_param(cs.pvtmem_size_per_item, cs.pvtmem_hw_stack_size) : 0u);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg64(stream, NMV2_REG_A6XX_SP_CS_PVT_MEM_BASE, has_pvt ? cs.pvtmem_va : 0ULL);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_SP_CS_PVT_MEM_SIZE,
                           has_pvt ? pm4_a830_pack_pvt_mem_size(cs.pvtmem_total_size, cs.pvtmem_per_wave ? 1u : 0u) : 0u);
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_SP_CS_PVT_MEM_STACK_OFFSET,
                           has_pvt ? pm4_a830_pack_pvt_mem_stack_offset(cs.pvtmem_stack_offset) : 0u);
    if (st != NMV2_OK) return st;

    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_SP_CS_WIE_CNTL_0,
                           nmv2_a8xx_sp_cs_wie_cntl_0(cs.wgid_constid, cs.wgsize_constid,
                                                      cs.wgoffset_constid, cs.local_id_regid));
    if (st != NMV2_OK) return st;
    const uint32_t init_tile_w = cs.wg_tile_width ? cs.wg_tile_width : 4u;
    const uint32_t init_tile_h = cs.wg_tile_height ? cs.wg_tile_height : 4u;
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A7XX_SP_CS_WIE_CNTL_1,
                           nmv2_a8xx_sp_cs_wie_cntl_1(cs.linear_local_id_regid, thrsz_cs, 0u,
                                                      cs.workitem_rast_tiled ? NMV2_WORKITEMRASTORDER_TILED
                                                                             : NMV2_WORKITEMRASTORDER_LINEAR));
    if (st != NMV2_OK) return st;
    st = nmv2_pm4_emit_reg(stream, NMV2_REG_A7XX_SP_CS_WGE_CNTL,
                           nmv2_a8xx_sp_cs_wge_cntl(cs.linear_local_id_regid, thrsz_cs,
                                                    cs.wg_rast_z_first ? 1u : 0u,
                                                    init_tile_w, init_tile_h));
    if (st != NMV2_OK) return st;
    cs.wie_wge_emitted = true;
    cs.last_eff_tiled = cs.workitem_rast_tiled;
    cs.last_eff_z_first = cs.wg_rast_z_first;
    cs.last_tile_h = init_tile_h;

    if (!sp_const_emitted) {
        /* Zero-valued bindless / UAV bases: constant for the whole segment as well. */
        st = nmv2_pm4_emit_reg64(stream, NMV2_REG_A6XX_SP_CS_SAMPLER_BASE, 0ULL);
        if (st != NMV2_OK) return st;
        st = nmv2_pm4_emit_reg64(stream, NMV2_REG_A6XX_SP_CS_TEXMEMOBJ_BASE, 0ULL);
        if (st != NMV2_OK) return st;
        st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_SP_CS_TSIZE, 0u);
        if (st != NMV2_OK) return st;
        st = nmv2_pm4_emit_reg64(stream, NMV2_REG_A7XX_SP_CS_UAV_BASE, 0ULL);
        if (st != NMV2_OK) return st;
        st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_SP_CS_USIZE, 0u);
        if (st != NMV2_OK) return st;
        sp_const_emitted = true;
    }
    return NMV2_OK;
}

static bool compute_state_hw_equal(const A830ComputeState &a, const A830ComputeState &b) {
    return a.cs_iova == b.cs_iova &&
           a.constlen_vec4 == b.constlen_vec4 &&
           a.full_regs == b.full_regs &&
           a.half_regs == b.half_regs &&
           a.branchstack == b.branchstack &&
           a.instrlen == b.instrlen &&
           a.shared_size_bytes == b.shared_size_bytes &&
           a.shared_size_blocks == b.shared_size_blocks &&
           a.bindless_mask == b.bindless_mask &&
           a.early_preamble == b.early_preamble &&
           a.wg_rast_z_first == b.wg_rast_z_first &&
           a.workitem_rast_tiled == b.workitem_rast_tiled &&
           a.pvtmem_per_wave == b.pvtmem_per_wave &&
           a.round_robin_mode == b.round_robin_mode &&
           a.local_id_regid == b.local_id_regid &&
           a.linear_local_id_regid == b.linear_local_id_regid &&
           a.wgid_constid == b.wgid_constid &&
           a.wgsize_constid == b.wgsize_constid &&
           a.wgoffset_constid == b.wgoffset_constid &&
           a.wg_tile_width == b.wg_tile_width &&
           a.wg_tile_height == b.wg_tile_height &&
           a.ntex == b.ntex &&
           a.nsamp == b.nsamp &&
           a.nuav == b.nuav &&
           a.pvtmem_va == b.pvtmem_va &&
           a.pvtmem_size_per_item == b.pvtmem_size_per_item &&
           a.pvtmem_hw_stack_size == b.pvtmem_hw_stack_size &&
           a.pvtmem_total_size == b.pvtmem_total_size &&
           a.pvtmem_stack_offset == b.pvtmem_stack_offset;
}

static nmv2_status_t emit_compute_dispatch_body_a830(nmv2_pm4_stream_t *stream,
                                                     A830ComputeState &cs,
                                                     bool is_indirect,
                                                     bool need_mode_switch,
                                                     uint32_t gx, uint32_t gy, uint32_t gz,
                                                     uint32_t lx, uint32_t ly, uint32_t lz,
                                                     uint32_t llx, uint32_t lly, uint32_t llz,
                                                     uint64_t indirect_iova,
                                                     uint64_t bl_va,
                                                     const uint8_t *push_consts,
                                                     uint32_t push_const_bytes) {
    /* NOTE: NEVER emit SP_UPDATE_CNTL or SP_CS_CONST_CONFIG here; constants/UBOs uploaded
     * between BIND_COMPUTE_PIPELINE and DISPATCH_COMPUTE must survive until CP_EXEC_CS.
     * Stage B.3: Back-to-back compute dispatches skip redundant CP_SET_DRAW_STATE(DISABLE_ALL)
     * and CP_SET_MARKER(RM6_COMPUTE) when already in compute mode.
     * Stage B.4: Dynamic Mesa Turnip (fd6_compute.cc:42-53, 143-146) workitem rasterization
     * order & WGE tile height, dirty-tracked so identical back-to-back dispatches emit 0 dwords.
     * THREADSIZE stays THREAD128 (1u) per Mesa Gen8 !supports_double_threadsize invariant.
     */
    nmv2_status_t st = NMV2_OK;
    {
        const uint32_t thrsz_cs = 1u;
        const bool is_2d_or_3d = (ly > 1u || lz > 1u);
        const bool eff_tiled = cs.workitem_rast_tiled && is_2d_or_3d;
        const bool eff_z_first = cs.wg_rast_z_first && is_2d_or_3d;
        const uint32_t tile_w = cs.wg_tile_width ? cs.wg_tile_width : 4u;
        const uint32_t eff_tile_h = eff_tiled
            ? ((ly % 8u == 0u) ? 3u : (ly % 4u == 0u) ? 5u : (ly % 2u == 0u) ? 9u : 17u)
            : (cs.wg_tile_height ? cs.wg_tile_height : 4u);
        if (!cs.wie_wge_emitted ||
            eff_tiled != cs.last_eff_tiled ||
            eff_z_first != cs.last_eff_z_first ||
            eff_tile_h != cs.last_tile_h) {
            st = nmv2_pm4_emit_reg(
                stream, NMV2_REG_A7XX_SP_CS_WIE_CNTL_1,
                nmv2_a8xx_sp_cs_wie_cntl_1(
                    cs.linear_local_id_regid, thrsz_cs, 0u,
                    eff_tiled ? NMV2_WORKITEMRASTORDER_TILED : NMV2_WORKITEMRASTORDER_LINEAR));
            if (st != NMV2_OK) return st;
            st = nmv2_pm4_emit_reg(
                stream, NMV2_REG_A7XX_SP_CS_WGE_CNTL,
                nmv2_a8xx_sp_cs_wge_cntl(cs.linear_local_id_regid, thrsz_cs,
                                         eff_z_first ? 1u : 0u, tile_w, eff_tile_h));
            if (st != NMV2_OK) return st;
            cs.wie_wge_emitted = true;
            cs.last_eff_tiled = eff_tiled;
            cs.last_eff_z_first = eff_z_first;
            cs.last_tile_h = eff_tile_h;
        }
    }
    if (need_mode_switch) {
        const uint32_t dis_ds[3] = { PM4_A830_CP_SET_DRAW_STATE_DISABLE_ALL, 0u, 0u };
        st = nmv2_pm4_emit_pkt7(stream, NMV2_CP_SET_DRAW_STATE, dis_ds, 3u);
        if (st != NMV2_OK) return st;
    }

    if (push_const_bytes > 0u && push_consts) {
        st = emit_load_state6_constants(stream, 5u, 0u, push_consts, push_const_bytes);
        if (st != NMV2_OK) return st;
    }

    if (bl_va != 0ULL) {
        st = emit_bindless_slot_a830(stream, true, 0u, bl_va);
        if (st != NMV2_OK) return st;
    }

    const bool instrlen_wa = (cs.instrlen > 127u);
    const uint32_t dbg_label_w0 = PM4_A830_EV_DEBUG_LABEL;
    if (instrlen_wa) {
        st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_SP_PS_INSTR_SIZE, cs.instrlen);
        if (st != NMV2_OK) return st;
        st = nmv2_pm4_emit_pkt7(stream, NMV2_CP_EVENT_WRITE7, &dbg_label_w0, 1u);
        if (st != NMV2_OK) return st;
    }

    if (need_mode_switch) {
        const uint32_t marker = nmv2_a8xx_cp_set_marker(NMV2_RM6_COMPUTE, 0u);
        st = nmv2_pm4_emit_pkt7(stream, NMV2_CP_SET_MARKER, &marker, 1u);
        if (st != NMV2_OK) return st;
    }

    if (is_indirect) {
        const uint32_t nd0 = nmv2_a8xx_sp_cs_ndrange_0(3u, lx - 1u, ly - 1u, lz - 1u);
        st = nmv2_pm4_emit_reg(stream, NMV2_REG_A7XX_SP_CS_NDRANGE_0, nd0);
        if (st != NMV2_OK) return st;
        const uint32_t nd7 = nmv2_a8xx_sp_cs_ndrange_7(lx - 1u, ly - 1u, lz - 1u);
        st = nmv2_pm4_emit_reg(stream, NMV2_REG_A7XX_SP_CS_NDRANGE_7, nd7);
        if (st != NMV2_OK) return st;
        const uint32_t exec_ind[4] = {
            0u,
            static_cast<uint32_t>(indirect_iova & 0xFFFFFFFFULL),
            static_cast<uint32_t>(indirect_iova >> 32u),
            nmv2_a8xx_cp_exec_cs_indirect_3(lx - 1u, ly - 1u, lz - 1u)
        };
        st = nmv2_pm4_emit_pkt7(stream, NMV2_CP_EXEC_CS_INDIRECT, exec_ind, 4u);
    } else {
        const uint32_t gsx = (gx - 1u) * lx + llx;
        const uint32_t gsy = (gy - 1u) * ly + lly;
        const uint32_t gsz = (gz - 1u) * lz + llz;
        const uint32_t ndrange[7] = {
            nmv2_a8xx_sp_cs_ndrange_0(3u, lx - 1u, ly - 1u, lz - 1u),
            gsx, 0u, gsy, 0u, gsz, 0u
        };
        st = nmv2_pm4_emit_pkt4(stream, NMV2_REG_A7XX_SP_CS_NDRANGE_0, ndrange, 7u);
        if (st != NMV2_OK) return st;

        const uint32_t kgroup[4] = {
            gx, gy, gz,
            nmv2_a8xx_sp_cs_ndrange_7(llx - 1u, lly - 1u, llz - 1u)
        };
        st = nmv2_pm4_emit_pkt4(stream, NMV2_REG_A7XX_SP_CS_KERNEL_GROUP_X, kgroup, 4u);
        if (st != NMV2_OK) return st;

        const uint32_t exec_dir[4] = { 0u, gx, gy, gz };
        st = nmv2_pm4_emit_pkt7(stream, NMV2_CP_EXEC_CS, exec_dir, 4u);
    }
    if (st != NMV2_OK) return st;

    if (instrlen_wa) {
        st = nmv2_pm4_emit_reg(stream, NMV2_REG_A6XX_SP_PS_INSTR_SIZE, 1u);
        if (st != NMV2_OK) return st;
        st = nmv2_pm4_emit_pkt7(stream, NMV2_CP_EVENT_WRITE7, &dbg_label_w0, 1u);
        if (st != NMV2_OK) return st;
    }

    /* Stage B.2: Rely on metal-plan's hazard-scoped NM_CMD_BARRIER and flush_segment's
     * end-of-segment DRAM sync instead of nuking L2 UCHE + draining all 3 slices after every
     * CP_EXEC_CS dispatch (matches pm4-a740/src/emitter.cpp:5893-5918).
     * Emergency runtime escape hatch: NM_V2_A830_PER_DISPATCH_FLUSH=1 restores Stage A.2 flush.
     */
    static const bool sPerDispatchFlush = []() {
        const char *e = std::getenv("NM_V2_A830_PER_DISPATCH_FLUSH");
        return e && e[0] != '\0' && e[0] != '0';
    }();
    if (sPerDispatchFlush) {
        const uint32_t ev_clean = nmv2_a8xx_cp_event_write7(NMV2_EV_CACHE_CLEAN);
        st = nmv2_pm4_emit_pkt7(stream, NMV2_CP_EVENT_WRITE7, &ev_clean, 1u);
        if (st != NMV2_OK) return st;
        const uint32_t ev_inv = nmv2_a8xx_cp_event_write7(NMV2_EV_CACHE_INVALIDATE7);
        st = nmv2_pm4_emit_pkt7(stream, NMV2_CP_EVENT_WRITE7, &ev_inv, 1u);
        if (st != NMV2_OK) return st;
        st = nmv2_pm4_emit_pkt7(stream, NMV2_CP_WAIT_MEM_WRITES, nullptr, 0u);
        if (st != NMV2_OK) return st;
        st = nmv2_pm4_emit_pkt7(stream, NMV2_CP_WAIT_FOR_IDLE, nullptr, 0u);
        if (st != NMV2_OK) return st;
        return nmv2_pm4_emit_pkt7(stream, NMV2_CP_WAIT_FOR_ME, nullptr, 0u);
    }
    return NMV2_OK;
}

static NmEmitStatus emit_batch_impl(const uint8_t *batch_bytes, size_t batch_len,
                                    uint64_t expected_as_gen,
                                    const NmPm4EmitConfig *config,
                                    const NmPm4OqConfig *oq_config,
                                    int verify_checksum,
                                    bool borrowed,
                                    NmPm4SegmentedResult *out_result) {
    (void)oq_config;
    t_fail = FailSiteState{};
    if (!batch_bytes || !out_result) {
        return fail_at(NM_EMIT_ERR_INVALID_ARGUMENT, __FILE__, __LINE__, 0u, 0u, "null arg");
    }
    std::memset(out_result, 0, sizeof(*out_result));

    const NmEmitStatus val_st = nm_command_batch_validate_opts(
        batch_bytes, batch_len, expected_as_gen, verify_checksum);
    if (val_st != NM_EMIT_OK) {
        return fail_at(val_st, __FILE__, __LINE__, 0u, 0u, "batch validate failed");
    }

    NmCommandBatchHeader hdr{};
    std::memcpy(&hdr, batch_bytes, sizeof(hdr));
    /* NM_BATCH_FLAG_ALLOW_UBWC is a planner capability hint ignored on A830 Stages A-B;
     * actual UBWC surfaces (NM_LAYOUT_UBWC_4) are rejected below per resource, pass, and blit. */

    const NmCommandRecord *commands = reinterpret_cast<const NmCommandRecord *>(batch_bytes + hdr.commands_offset);
    const NmResourceDescriptor *resources = reinterpret_cast<const NmResourceDescriptor *>(batch_bytes + hdr.resources_offset);
    const NmRelocEntry *relocs = reinterpret_cast<const NmRelocEntry *>(batch_bytes + hdr.relocs_offset);
    const NmFenceDependency *fences = reinterpret_cast<const NmFenceDependency *>(batch_bytes + hdr.fences_offset);
    const uint8_t *payload_base = batch_bytes + hdr.payload_offset;

    for (uint32_t ri = 0u; ri < hdr.resource_count; ++ri) {
        if (resources[ri].layout == NM_LAYOUT_UBWC_4) {
            return fail_at(NM_EMIT_ERR_UNSUPPORTED_FEATURE, __FILE__, __LINE__, ri, 0u, "NM_LAYOUT_UBWC_4 rejected on A830");
        }
    }

    EmitContext &ctx = t_emit_ctx;
    if (borrowed) {
        /* G-P0-1: Reclaim retained thread_local capacities via std::swap BEFORE reset_for_new_batch()
         * clears sizes (steady-state 0 malloc / 0 free across 200+ submits/s!). */
        if (t_borrowed_words.capacity() > ctx.words.capacity()) std::swap(ctx.words, t_borrowed_words);
        if (t_borrowed_segs.capacity() > ctx.segments.capacity()) std::swap(ctx.segments, t_borrowed_segs);
        if (t_borrowed_bos.capacity() > ctx.bo_refs.capacity()) std::swap(ctx.bo_refs, t_borrowed_bos);
        if (t_borrowed_relocs.capacity() > ctx.relocs.capacity()) std::swap(ctx.relocs, t_borrowed_relocs);
        if (t_borrowed_fences.capacity() > ctx.fences.capacity()) std::swap(ctx.fences, t_borrowed_fences);
        if (t_borrowed_ib2_words.capacity() > ctx.ib2_words.capacity()) std::swap(ctx.ib2_words, t_borrowed_ib2_words);
        if (t_borrowed_ib2_patches.capacity() > ctx.ib2_patches.capacity()) std::swap(ctx.ib2_patches, t_borrowed_ib2_patches);
        t_borrowed_active = false;
    }
    ctx.reset_for_new_batch();
    if (ctx.words.capacity() < kInitialScratchDwords) {
        ctx.words.reserve(kInitialScratchDwords);
    }
    if (config) {
        if (config->max_dwords_per_ib >= 256u) ctx.max_dwords_per_ib = config->max_dwords_per_ib;
        if (config->max_bo_refs_per_ib > 0u) {
            ctx.max_bos_per_ib = std::min<uint32_t>(config->max_bo_refs_per_ib, kDefaultMaxBosPerIb);
        }
        if (config->max_relocs_per_ib > 0u) ctx.max_relocs_per_ib = config->max_relocs_per_ib;
        ctx.skip_reloc_tables = (config->flags & NM_PM4_EMIT_FLAG_NO_RELOC_TABLES) != 0u;
    }

    if (!ctx.skip_reloc_tables && hdr.fence_count > 0u) {
        ctx.fences.assign(fences, fences + hdr.fence_count);
    }
    if (begin_segment(ctx) != NMV2_OK) {
        return fail_at(NM_EMIT_ERR_OUT_OF_CAPACITY, __FILE__, __LINE__, 0u, 0u, "begin_segment");
    }

    A830ComputeState cur_cs{};

    auto flush_pending_bl_only = [&]() -> NmEmitStatus {
        for (const auto &bl : cur_cs.pending_bl) {
            const nmv2_status_t bst = emit_bindless_slot_a830(&ctx.stream, true, bl.slot, bl.va);
            if (bst != NMV2_OK) return map_nmv2_status(bst);
        }
        cur_cs.pending_bl.clear();
        return NM_EMIT_OK;
    };

    auto flush_cs_pipeline_and_pending = [&]() -> NmEmitStatus {
        if (!cur_cs.valid) return NM_EMIT_ERR_INVALID_ARGUMENT;
        if (cur_cs.pipeline_dirty) {
            const nmv2_status_t pst = emit_compute_pipeline_state_a830(&ctx.stream, cur_cs,
                                                                       ctx.sp_const_regs_emitted);
            if (pst != NMV2_OK) return map_nmv2_status(pst);
            cur_cs.pipeline_dirty = false;
        }
        const NmEmitStatus bl_st = flush_pending_bl_only();
        if (bl_st != NM_EMIT_OK) return bl_st;
        for (const auto &u : cur_cs.pending_ubos) {
            const nmv2_status_t ust = emit_load_state6_ubo(&ctx.stream, 5u, u.idx, u.va, u.bytes);
            if (ust != NMV2_OK) return map_nmv2_status(ust);
        }
        cur_cs.pending_ubos.clear();
        for (const auto &pc : cur_cs.pending_consts) {
            const nmv2_status_t cst = pc.is_indirect
                ? emit_load_state6_constants_indirect(&ctx.stream, 5u, pc.dst_off_vec4, pc.src_va, pc.num_vec4s)
                : emit_load_state6_constants(&ctx.stream, 5u, pc.dst_off_vec4,
                                             payload_base + pc.payload_offset, pc.payload_bytes);
            if (cst != NMV2_OK) return map_nmv2_status(cst);
        }
        cur_cs.pending_consts.clear();
        return NM_EMIT_OK;
    };

    auto ensure_room_or_split_cs = [&](uint32_t need_dwords, uint32_t new_bos,
                                       const NmCommandRecord &cmd) -> NmEmitStatus {
        const size_t segs_before = ctx.segments.size();
        const NmEmitStatus est = ensure_room_or_split(ctx, need_dwords, new_bos);
        if (est != NM_EMIT_OK) return est;
        if (ctx.segments.size() > segs_before) {
            if (cur_cs.valid) {
                cur_cs.pipeline_dirty = true;
                cur_cs.wie_wge_emitted = false;
            }
            for (uint32_t s = 0u; s < 8u; ++s) {
                if (ctx.bl_cs_va[s] != 0ULL) {
                    cur_cs.pending_bl.push_back({s, ctx.bl_cs_va[s]});
                }
            }
            add_cmd_refs(ctx, cmd, resources, hdr.resource_count);
        }
        return NM_EMIT_OK;
    };

    for (uint32_t ci = 0u; ci < hdr.command_count; ++ci) {
        const NmCommandRecord &cmd = commands[ci];
        add_cmd_refs(ctx, cmd, resources, hdr.resource_count);

        switch (cmd.opcode) {
            case NM_CMD_NOP: {
                if (!ensure_stream_scratch_capacity(ctx, 8u)) {
                    return fail_at(NM_EMIT_ERR_OUT_OF_CAPACITY, __FILE__, __LINE__, ci, cmd.opcode, "nop cap");
                }
                const uint32_t z = 0u;
                nmv2_status_t st = nmv2_pm4_emit_pkt7(&ctx.stream, NMV2_CP_NOP, &z, 1u);
                if (st != NMV2_OK) return fail_at(map_nmv2_status(st), __FILE__, __LINE__, ci, cmd.opcode, "nop");
                break;
            }
            case NM_CMD_SET_COMPUTE_BINDLESS: {
                const uint32_t slot = static_cast<uint32_t>(cmd.inline_args[0]);
                const uint64_t va = cmd.inline_args[1];
                if (slot >= 8u || (va != 0ULL && (va & 0x3FULL) != 0ULL)) {
                    return fail_at(NM_EMIT_ERR_INVALID_ARGUMENT, __FILE__, __LINE__, ci, cmd.opcode, "cs bindless arg");
                }
                ctx.bl_cs_va[slot] = va;
                ctx.cur_seg_flags |= NM_IB_SEG_CONTAINS_COMPUTE;
                if (ensure_room_or_split_cs(64u, 1u, cmd) != NM_EMIT_OK) {
                    return fail_at(NM_EMIT_ERR_OUT_OF_CAPACITY, __FILE__, __LINE__, ci, cmd.opcode, "cs bl budget");
                }
                if (cur_cs.valid) {
                    const NmEmitStatus fst = flush_cs_pipeline_and_pending();
                    if (fst != NM_EMIT_OK) return fail_at(fst, __FILE__, __LINE__, ci, cmd.opcode, "cs bl flush");
                    const nmv2_status_t st = emit_bindless_slot_a830(&ctx.stream, true, slot, va);
                    if (st != NMV2_OK) return fail_at(map_nmv2_status(st), __FILE__, __LINE__, ci, cmd.opcode, "cs bindless");
                } else {
                    cur_cs.pending_bl.push_back({slot, va});
                }
                break;
            }
            case NM_CMD_BIND_COMPUTE_PIPELINE: {
                if (cmd.resource_count < 1u) {
                    return fail_at(NM_EMIT_ERR_INVALID_ARGUMENT, __FILE__, __LINE__, ci, cmd.opcode, "cs missing res");
                }
                const uint64_t shader_va = cmd.inline_args[0];
                if (shader_va == 0ULL || (shader_va & 0x1FULL) != 0ULL) {
                    return fail_at(NM_EMIT_ERR_INVALID_ALIGNMENT, __FILE__, __LINE__, ci, cmd.opcode, "cs align");
                }
                const uint32_t constlen_vec4 = static_cast<uint32_t>(cmd.inline_args[1]);
                const uint32_t full_regs = static_cast<uint32_t>(cmd.inline_args[2]);
                const uint32_t half_regs = static_cast<uint32_t>(cmd.inline_args[3]);
                const uint32_t bstack = static_cast<uint32_t>(cmd.inline_args[4]);
                if (constlen_vec4 > 512u || full_regs > 63u || half_regs > 63u || bstack > 63u) {
                    return fail_at(NM_EMIT_ERR_INVALID_ARGUMENT, __FILE__, __LINE__, ci, cmd.opcode, "cs limits");
                }

                A830ComputeState next_cs{};
                next_cs.cs_iova = shader_va;
                next_cs.constlen_vec4 = constlen_vec4;
                next_cs.full_regs = full_regs;
                next_cs.half_regs = half_regs;
                next_cs.branchstack = bstack;
                const uint64_t rbytes = resources[cmd.resource_start].gpu_addr.size_bytes;
                next_cs.instrlen = rbytes ? static_cast<uint32_t>(std::max<uint64_t>((rbytes + 127ULL) / 128ULL, 1ULL)) : 1u;
                next_cs.shared_size_bytes = 0u;
                next_cs.shared_size_blocks = 1u;
                next_cs.bindless_mask = 0xFu;
                next_cs.early_preamble = false;
                next_cs.wg_rast_z_first = false;
                next_cs.workitem_rast_tiled = false;
                next_cs.pvtmem_per_wave = false;
                next_cs.round_robin_mode = false;
                next_cs.local_id_regid = 0xFCu;
                next_cs.linear_local_id_regid = 0xFCu;
                next_cs.wgid_constid = 0xFCu;
                next_cs.wgsize_constid = 0xFCu;
                next_cs.wgoffset_constid = 0xFCu;
                next_cs.wg_tile_width = 4u;
                next_cs.wg_tile_height = 4u;
                next_cs.ntex = 0u;
                next_cs.nsamp = 0u;
                next_cs.nuav = 0u;
                next_cs.pvtmem_va = 0ULL;
                next_cs.pvtmem_size_per_item = 0u;
                next_cs.pvtmem_hw_stack_size = 0u;
                next_cs.pvtmem_total_size = 0u;
                next_cs.pvtmem_stack_offset = 0u;

                if (cmd.payload_bytes > 0u) {
                    if (cmd.payload_bytes < sizeof(A830ComputeReflection)) {
                        return fail_at(NM_EMIT_ERR_INVALID_ARGUMENT, __FILE__, __LINE__, ci, cmd.opcode, "short cs refl");
                    }
                    A830ComputeReflection refl{};
                    std::memcpy(&refl, payload_base + cmd.payload_offset, sizeof(refl));
                    if (refl.instrlen > 0u) next_cs.instrlen = refl.instrlen;
                    if (refl.shared_size_bytes > 32768u) {
                        return fail_at(NM_EMIT_ERR_INVALID_ARGUMENT, __FILE__, __LINE__, ci, cmd.opcode, "cs shared > 32KiB");
                    }
                    next_cs.shared_size_bytes = refl.shared_size_bytes;
                    /* fix14 §2 A3: Mesa fd6/fd6_program semantics - the SP_CS_CNTL_1 shared size is
                     * ceil(total_shared_bytes / 1024) 1 KiB blocks and MUST be 0 when the kernel
                     * declares no shared memory (the old `<= 2048 -> 1` floor wasted a 1 KiB block
                     * and under-reported every 2 KiB threadgroup, limiting wave residency). */
                    next_cs.shared_size_blocks = refl.shared_size_bytes
                        ? ((refl.shared_size_bytes + 1023u) >> 10) : 0u;
                    next_cs.early_preamble = (refl.flags & kA830CsReflectEarlyPreamble) != 0u;
                    next_cs.bindless_mask =
                        ((refl.flags & kA830CsReflectBindlessTex)  ? (1u << 0) : 0u) |
                        ((refl.flags & kA830CsReflectBindlessSamp) ? (1u << 1) : 0u) |
                        ((refl.flags & kA830CsReflectBindlessUav)  ? (1u << 2) : 0u) |
                        ((refl.flags & kA830CsReflectBindlessUbo)  ? (1u << 3) : 0u);
                    next_cs.wg_rast_z_first = (refl.flags & kA830CsReflectWgZFirst) != 0u;
                    next_cs.workitem_rast_tiled = (refl.flags & kA830CsReflectWiTiled) != 0u;
                    next_cs.pvtmem_per_wave = (refl.flags & kA830CsReflectPvtPerWave) != 0u;
                    next_cs.round_robin_mode = (refl.flags & kA830CsReflectRoundRobin) != 0u;
                    next_cs.local_id_regid = refl.local_id_regid;
                    next_cs.linear_local_id_regid = refl.linear_local_id_regid;
                    if (!is_valid_wie_shared_gpr(refl.wgid_constid) ||
                        !is_valid_wie_shared_gpr(refl.wgsize_constid) ||
                        !is_valid_wie_shared_gpr(refl.wgoffset_constid)) {
                        return fail_at(NM_EMIT_ERR_INVALID_ARGUMENT, __FILE__, __LINE__, ci, cmd.opcode, "cs invalid wie gpr");
                    }
                    next_cs.wgid_constid = refl.wgid_constid;
                    next_cs.wgsize_constid = refl.wgsize_constid;
                    next_cs.wgoffset_constid = refl.wgoffset_constid;
                    if (refl.wg_tile_width > 0u) next_cs.wg_tile_width = refl.wg_tile_width;
                    if (refl.wg_tile_height > 0u) next_cs.wg_tile_height = refl.wg_tile_height;
                    next_cs.ntex = refl.ntex_nsamp_nuav & 0xFFu;
                    next_cs.nsamp = (refl.ntex_nsamp_nuav >> 8u) & 0xFFu;
                    next_cs.nuav = (refl.ntex_nsamp_nuav >> 16u) & 0xFFu;
                    if (next_cs.nsamp > 31u || next_cs.nuav > 127u) {
                        return fail_at(NM_EMIT_ERR_INVALID_ARGUMENT, __FILE__, __LINE__, ci, cmd.opcode, "cs tex/samp/uav limits");
                    }
                    if (refl.pvtmem_size_per_item != 0u || refl.pvtmem_total_size != 0u || refl.pvtmem_va != 0ULL) {
                        if (refl.pvtmem_va == 0ULL || refl.pvtmem_size_per_item == 0u ||
                            refl.pvtmem_total_size == 0u ||
                            (refl.pvtmem_size_per_item & 0x1FFu) != 0u ||
                            (refl.pvtmem_total_size & 0xFFFu) != 0u ||
                            (refl.pvtmem_stack_offset & 0x7FFu) != 0u ||
                            (refl.pvtmem_size_per_item >> 9u) > 0xFFu ||
                            (refl.pvtmem_total_size >> 12u) > 0x3FFFFu ||
                            (refl.pvtmem_stack_offset >> 11u) > 0x7FFFFu) {
                            return fail_at(NM_EMIT_ERR_INVALID_ARGUMENT, __FILE__, __LINE__, ci, cmd.opcode, "cs pvtmem limits");
                        }
                    }
                    next_cs.pvtmem_va = refl.pvtmem_va;
                    next_cs.pvtmem_size_per_item = refl.pvtmem_size_per_item;
                    next_cs.pvtmem_hw_stack_size = refl.pvtmem_hw_stack_size;
                    next_cs.pvtmem_total_size = refl.pvtmem_total_size;
                    next_cs.pvtmem_stack_offset = refl.pvtmem_stack_offset;
                    if (next_cs.pvtmem_va != 0ULL && next_cs.pvtmem_size_per_item != 0u &&
                        next_cs.pvtmem_per_wave && a830_pvtmem_2x_enabled()) {
                        const uint64_t pf = nmv2_pvtmem_next_pow2(
                            nmv2_pvtmem_align(next_cs.pvtmem_size_per_item, 512ULL));
                        const uint64_t req_sp = nmv2_pvtmem_align(pf * 8192ULL, 4096ULL);
                        if (req_sp <= 0x3FFFF000ULL &&
                            static_cast<uint32_t>(req_sp) > next_cs.pvtmem_total_size) {
                            const NmResourceDescriptor *prd =
                                find_resource_by_va(resources, hdr.resource_count, next_cs.pvtmem_va);
                            if (!prd || prd->gpu_addr.size_bytes >= req_sp * 6ULL) {
                                next_cs.pvtmem_total_size = static_cast<uint32_t>(req_sp);
                                if (next_cs.pvtmem_stack_offset < static_cast<uint32_t>(req_sp)) {
                                    next_cs.pvtmem_stack_offset = static_cast<uint32_t>(req_sp);
                                }
                            }
                        }
                    }
                }

                const bool same_live_pso =
                    cur_cs.valid && !cur_cs.pipeline_dirty && ctx.in_compute_mode &&
                    compute_state_hw_equal(cur_cs, next_cs);
                if (same_live_pso) {
                    next_cs.wie_wge_emitted = cur_cs.wie_wge_emitted;
                    next_cs.last_eff_tiled = cur_cs.last_eff_tiled;
                    next_cs.last_eff_z_first = cur_cs.last_eff_z_first;
                    next_cs.last_tile_h = cur_cs.last_tile_h;
                }
                next_cs.pending_bl = std::move(cur_cs.pending_bl);
                next_cs.pending_ubos = std::move(cur_cs.pending_ubos);
                next_cs.pending_consts = std::move(cur_cs.pending_consts);
                cur_cs = std::move(next_cs);
                cur_cs.valid = true;
                cur_cs.pipeline_dirty = !same_live_pso;
                ctx.cur_seg_flags |= NM_IB_SEG_CONTAINS_COMPUTE;
                /* Reserve room for CS pipeline state + typical immediate/DP constants + dispatch so
                 * constants emitted immediately after BIND_COMPUTE_PIPELINE stay in the same segment.
                 */
                if (ensure_room_or_split_cs(same_live_pso ? 128u : 256u, 1u, cmd) != NM_EMIT_OK) {
                    return fail_at(NM_EMIT_ERR_OUT_OF_CAPACITY, __FILE__, __LINE__, ci, cmd.opcode, "cs pipe budget");
                }
                const NmEmitStatus fst = flush_cs_pipeline_and_pending();
                if (fst != NM_EMIT_OK) {
                    return fail_at(fst, __FILE__, __LINE__, ci, cmd.opcode, "cs emit pipe");
                }
                break;
            }
            case NM_CMD_DISPATCH_COMPUTE: {
                if (ctx.sysmem_end_flush_deferred) {
                    const NmEmitStatus dfst = flush_deferred_sysmem_if_needed(ctx);
                    if (dfst != NM_EMIT_OK) return fail_at(dfst, __FILE__, __LINE__, ci, cmd.opcode, "defer sysmem flush");
                }
                if (!cur_cs.valid) {
                    return fail_at(NM_EMIT_ERR_INVALID_ARGUMENT, __FILE__, __LINE__, ci, cmd.opcode, "dispatch no cs");
                }
                const uint32_t gx = static_cast<uint32_t>(cmd.inline_args[0] & 0xFFFFFFFFu);
                const uint32_t gy = static_cast<uint32_t>(cmd.inline_args[0] >> 32u);
                const uint32_t gz = static_cast<uint32_t>(cmd.inline_args[1] & 0xFFFFFFFFu);
                const uint32_t raw_llx = static_cast<uint32_t>((cmd.inline_args[1] >> 32u) & 0xFFFFu);
                const uint32_t raw_lly = static_cast<uint32_t>((cmd.inline_args[1] >> 48u) & 0xFFFFu);
                const uint32_t lx = static_cast<uint32_t>(cmd.inline_args[2] & 0xFFFFFFFFu);
                const uint32_t ly = static_cast<uint32_t>(cmd.inline_args[2] >> 32u);
                const uint32_t lz = static_cast<uint32_t>(cmd.inline_args[3] & 0xFFFFFFFFu);
                const uint32_t raw_llz = static_cast<uint32_t>((cmd.inline_args[3] >> 32u) & 0xFFFFu);
                if ((cmd.inline_args[3] >> 48u) != 0ULL) {
                    return fail_at(NM_EMIT_ERR_INVALID_ARGUMENT, __FILE__, __LINE__, ci, cmd.opcode, "dispatch llz hi");
                }
                const uint64_t bl_va = cmd.inline_args[4];
                if (gx == 0u || gy == 0u || gz == 0u || lx == 0u || ly == 0u || lz == 0u ||
                    lx > 1024u || ly > 1024u || lz > 64u ||
                    static_cast<uint64_t>(lx) * static_cast<uint64_t>(ly) * static_cast<uint64_t>(lz) > 1024ULL) {
                    return fail_at(NM_EMIT_ERR_INVALID_ARGUMENT, __FILE__, __LINE__, ci, cmd.opcode, "dispatch dims");
                }
                const uint32_t llx = raw_llx ? raw_llx : lx;
                const uint32_t lly = raw_lly ? raw_lly : ly;
                const uint32_t llz = raw_llz ? raw_llz : lz;
                if (llx > lx || lly > ly || llz > lz) {
                    return fail_at(NM_EMIT_ERR_INVALID_ARGUMENT, __FILE__, __LINE__, ci, cmd.opcode, "dispatch ll > l");
                }
                const uint64_t gsx64 = static_cast<uint64_t>(gx - 1u) * static_cast<uint64_t>(lx) + static_cast<uint64_t>(llx);
                const uint64_t gsy64 = static_cast<uint64_t>(gy - 1u) * static_cast<uint64_t>(ly) + static_cast<uint64_t>(lly);
                const uint64_t gsz64 = static_cast<uint64_t>(gz - 1u) * static_cast<uint64_t>(lz) + static_cast<uint64_t>(llz);
                if (gsx64 > UINT32_MAX || gsy64 > UINT32_MAX || gsz64 > UINT32_MAX) {
                    return fail_at(NM_EMIT_ERR_INVALID_ARGUMENT, __FILE__, __LINE__, ci, cmd.opcode, "dispatch gsz overflow");
                }
                if (bl_va != 0ULL && (bl_va & 0x3FULL) != 0ULL) {
                    return fail_at(NM_EMIT_ERR_INVALID_ALIGNMENT, __FILE__, __LINE__, ci, cmd.opcode, "dispatch bl align");
                }
                if (bl_va != 0ULL) ctx.bl_cs_va[0] = bl_va;
                ctx.cur_seg_flags |= NM_IB_SEG_CONTAINS_COMPUTE;

                const uint32_t push_dwords = ((cmd.payload_bytes + 15u) / 16u) * 4u;
                const uint32_t need_dw = 128u + (push_dwords ? (8u + push_dwords) : 0u);
                if (ensure_room_or_split_cs(need_dw + 16u, 1u, cmd) != NM_EMIT_OK) {
                    return fail_at(NM_EMIT_ERR_OUT_OF_CAPACITY, __FILE__, __LINE__, ci, cmd.opcode, "cs budget");
                }
                if (ctx.ccu_or_a2d_dirty || ctx.ccu_depth_dirty || ctx.cp_mem_write_dirty) {
                    const nmv2_status_t bst = nmv2_pm4_emit_rb_to_tpl1_barrier(
                        &ctx.stream, ctx.ccu_or_a2d_dirty, ctx.ccu_depth_dirty,
                        ctx.cp_mem_write_dirty || ctx.ccu_or_a2d_dirty, true);
                    if (bst != NMV2_OK) {
                        return fail_at(map_nmv2_status(bst), __FILE__, __LINE__, ci, cmd.opcode, "cs pre-a2d barrier");
                    }
                    ctx.cur_seg_flags |= NM_IB_SEG_HAS_POST_BARRIER;
                    ctx.ccu_or_a2d_dirty = false;
                    ctx.ccu_depth_dirty = false;
                    ctx.cp_mem_write_dirty = false;
                }
                const NmEmitStatus fst = flush_cs_pipeline_and_pending();
                if (fst != NM_EMIT_OK) {
                    return fail_at(fst, __FILE__, __LINE__, ci, cmd.opcode, "cs flush before disp");
                }
                const uint8_t *push_ptr = (cmd.payload_bytes > 0u) ? (payload_base + cmd.payload_offset) : nullptr;
                const nmv2_status_t dst = emit_compute_dispatch_body_a830(
                    &ctx.stream, cur_cs, false, !ctx.in_compute_mode,
                    gx, gy, gz, lx, ly, lz, llx, lly, llz,
                    0ULL, bl_va, push_ptr, cmd.payload_bytes);
                if (dst != NMV2_OK) {
                    return fail_at(map_nmv2_status(dst), __FILE__, __LINE__, ci, cmd.opcode, "emit_cs");
                }
                ctx.in_compute_mode = true;
                ctx.cs_uche_dirty = true;
                ctx.has_gpu_writes = true;
                reset_barrier_satisfied(ctx);
                break;
            }
            case NM_CMD_DISPATCH_COMPUTE_INDIRECT: {
                if (ctx.sysmem_end_flush_deferred) {
                    const NmEmitStatus dfst = flush_deferred_sysmem_if_needed(ctx);
                    if (dfst != NM_EMIT_OK) return fail_at(dfst, __FILE__, __LINE__, ci, cmd.opcode, "defer sysmem flush");
                }
                if (!cur_cs.valid) {
                    return fail_at(NM_EMIT_ERR_INVALID_ARGUMENT, __FILE__, __LINE__, ci, cmd.opcode, "ind no cs");
                }
                const uint64_t indirect_va = cmd.inline_args[0];
                const uint32_t lx = static_cast<uint32_t>(cmd.inline_args[1] & 0xFFFFFFFFu);
                const uint32_t ly = static_cast<uint32_t>(cmd.inline_args[1] >> 32u);
                const uint32_t lz = static_cast<uint32_t>(cmd.inline_args[2] & 0xFFFFFFFFu);
                const uint64_t bl_va = cmd.inline_args[3];
                if (indirect_va == 0ULL || (indirect_va & 3ULL) != 0ULL) {
                    return fail_at(NM_EMIT_ERR_INVALID_ALIGNMENT, __FILE__, __LINE__, ci, cmd.opcode, "ind va align");
                }
                if (lx == 0u || ly == 0u || lz == 0u || lx > 1024u || ly > 1024u || lz > 64u ||
                    static_cast<uint64_t>(lx) * static_cast<uint64_t>(ly) * static_cast<uint64_t>(lz) > 1024ULL) {
                    return fail_at(NM_EMIT_ERR_INVALID_ARGUMENT, __FILE__, __LINE__, ci, cmd.opcode, "ind dims");
                }
                if (bl_va != 0ULL && (bl_va & 0x3FULL) != 0ULL) {
                    return fail_at(NM_EMIT_ERR_INVALID_ALIGNMENT, __FILE__, __LINE__, ci, cmd.opcode, "ind bl align");
                }
                if (bl_va != 0ULL) ctx.bl_cs_va[0] = bl_va;
                ctx.cur_seg_flags |= NM_IB_SEG_CONTAINS_COMPUTE;

                const uint32_t push_dwords = ((cmd.payload_bytes + 15u) / 16u) * 4u;
                const uint32_t need_dw = 144u + (push_dwords ? (8u + push_dwords) : 0u);
                if (ensure_room_or_split_cs(need_dw, 1u, cmd) != NM_EMIT_OK) {
                    return fail_at(NM_EMIT_ERR_OUT_OF_CAPACITY, __FILE__, __LINE__, ci, cmd.opcode, "ind budget");
                }
                /* CP ME reads indirect args outside SP's UCHE/CCU coherency domains: flush dirty GPU writes first. */
                if (ctx.cs_uche_dirty || ctx.ccu_or_a2d_dirty || ctx.ccu_depth_dirty || ctx.cp_mem_write_dirty) {
                    const nmv2_status_t bst = nmv2_pm4_emit_rb_to_tpl1_barrier(
                        &ctx.stream, ctx.ccu_or_a2d_dirty, ctx.ccu_depth_dirty, true, true);
                    if (bst != NMV2_OK) {
                        return fail_at(map_nmv2_status(bst), __FILE__, __LINE__, ci, cmd.opcode, "ind pre-barrier");
                    }
                    (void)nmv2_pm4_emit_pkt7(&ctx.stream, NMV2_CP_WAIT_FOR_ME, nullptr, 0u);
                    ctx.cur_seg_flags |= NM_IB_SEG_HAS_POST_BARRIER;
                    ctx.ccu_or_a2d_dirty = false;
                    ctx.ccu_depth_dirty = false;
                    ctx.cp_mem_write_dirty = false;
                }
                const NmEmitStatus fst = flush_cs_pipeline_and_pending();
                if (fst != NM_EMIT_OK) {
                    return fail_at(fst, __FILE__, __LINE__, ci, cmd.opcode, "ind flush");
                }
                const uint8_t *push_ptr = (cmd.payload_bytes > 0u) ? (payload_base + cmd.payload_offset) : nullptr;
                const nmv2_status_t dst = emit_compute_dispatch_body_a830(
                    &ctx.stream, cur_cs, true, !ctx.in_compute_mode,
                    1u, 1u, 1u, lx, ly, lz, lx, ly, lz,
                    indirect_va, bl_va, push_ptr, cmd.payload_bytes);
                if (dst != NMV2_OK) return fail_at(map_nmv2_status(dst), __FILE__, __LINE__, ci, cmd.opcode, "emit_cs_ind");
                ctx.in_compute_mode = true;
                ctx.cs_uche_dirty = true;
                ctx.has_gpu_writes = true;
                reset_barrier_satisfied(ctx);
                break;
            }
            case NM_CMD_BEGIN_PASS: {
                if (cmd.payload_bytes < sizeof(NmRenderPassBeginPayload)) {
                    return fail_at(NM_EMIT_ERR_INVALID_ARGUMENT, __FILE__, __LINE__, ci, cmd.opcode, "short rp");
                }
                NmRenderPassBeginPayload rp_pl{};
                std::memcpy(&rp_pl, payload_base + cmd.payload_offset, sizeof(rp_pl));
                if (rp_pl.color_count > 8u) {
                    return fail_at(NM_EMIT_ERR_UNSUPPORTED_FEATURE, __FILE__, __LINE__, ci, cmd.opcode, "mrt > 8");
                }
                uint32_t end_ci = ci + 1u;
                while (end_ci < hdr.command_count && commands[end_ci].opcode != NM_CMD_END_PASS) {
                    if (commands[end_ci].opcode == NM_CMD_BEGIN_PASS) {
                        return fail_at(NM_EMIT_ERR_INVALID_ARGUMENT, __FILE__, __LINE__, end_ci, commands[end_ci].opcode, "nested pass");
                    }
                    ++end_ci;
                }
                if (end_ci >= hdr.command_count) {
                    return fail_at(NM_EMIT_ERR_INVALID_ARGUMENT, __FILE__, __LINE__, ci, cmd.opcode, "unclosed pass");
                }

                NmA830GmemTilePlan plan_check{};
                const NmEmitStatus plan_chk_st = nm_a830_plan_gmem_tiles(&rp_pl, &plan_check);
                if (plan_chk_st == NM_EMIT_ERR_UNSUPPORTED_FEATURE) {
                    return fail_at(plan_chk_st, __FILE__, __LINE__, ci, cmd.opcode, "pass format/ubwc unsupported");
                }

                nmv2_render_pass_desc_t rp{};
                std::memset(&rp, 0, sizeof(rp));
                /* MAPS-B5: dynamic clip/indirect state is per-pass (pm4-a740 pstate reset). */
                ctx.dyn_neg1_to_1_valid = false;
                ctx.dyn_neg1_to_1 = 0u;
                ctx.dyn_clip_valid = false;
                ctx.dyn_vp_xform_disable = 0u;
                ctx.dyn_znear_clip_disable = 0u;
                ctx.dyn_zfar_clip_disable = 0u;
                ctx.indirect_wfm_done = false;
                rp.render_width = rp_pl.render_width;
                rp.render_height = rp_pl.render_height;
                rp.sample_count = rp_pl.sample_count ? rp_pl.sample_count : 1u;
                rp.use_gmem = (rp_pl.render_mode == NM_RENDER_MODE_GMEM) ? 1u : 0u;
                rp.color_count = std::min<uint32_t>(rp_pl.color_count, NMV2_MAX_COLOR_RTS);

                nmv2_bo_t cbo[NMV2_MAX_COLOR_RTS]{};
                nmv2_bo_t rbo[NMV2_MAX_COLOR_RTS]{};
                nmv2_bo_t dbo{};
                nmv2_bo_t sbo{};
                for (uint32_t i = 0u; i < rp.color_count; ++i) {
                    if (rp_pl.colors[i].layout == NM_LAYOUT_UBWC_4) {
                        return fail_at(NM_EMIT_ERR_UNSUPPORTED_FEATURE, __FILE__, __LINE__, ci, cmd.opcode, "color UBWC unsupported");
                    }
                    populate_surface_from_att(rp_pl.colors[i], rp.sample_count, resources, hdr.resource_count, &cbo[i], &rp.color[i].surface);
                    if ((rp_pl.colors[i].flags & NM_ATT_FLAG_MEMORYLESS) != 0u ||
                        (rp.color[i].surface.bo == nullptr && rp_pl.colors[i].pixel_format != NM_FMT_NONE)) {
                        rp.color_surface_flags[i] |= NMV2_SURFACE_FLAG_MEMORYLESS;
                    }
                    rp.color[i].load_action = static_cast<nmv2_load_action_t>(rp_pl.colors[i].load_action);
                    rp.color[i].store_action = static_cast<nmv2_store_action_t>(rp_pl.colors[i].store_action);
                    for (uint32_t k = 0u; k < 4u; ++k) {
                        std::memcpy(&rp.color[i].clear_color[k], &rp_pl.colors[i].clear_value[k], 4u);
                    }
                }
                size_t resolve_off = sizeof(NmRenderPassBeginPayload);
                for (uint32_t i = 0u; i < rp.color_count; ++i) {
                    if (rp_pl.colors[i].pixel_format != NM_FMT_NONE &&
                        (rp_pl.colors[i].flags & NM_ATT_FLAG_HAS_RESOLVE_TARGET) != 0u) {
                        if (resolve_off + sizeof(NmRenderPassAttachmentDesc) > cmd.payload_bytes) {
                            return fail_at(NM_EMIT_ERR_INVALID_ARGUMENT, __FILE__, __LINE__, ci, cmd.opcode, "short rp resolve");
                        }
                        NmRenderPassAttachmentDesc rdesc{};
                        std::memcpy(&rdesc, payload_base + cmd.payload_offset + resolve_off, sizeof(rdesc));
                        resolve_off += sizeof(NmRenderPassAttachmentDesc);
                        if (rdesc.layout == NM_LAYOUT_UBWC_4) {
                            return fail_at(NM_EMIT_ERR_UNSUPPORTED_FEATURE, __FILE__, __LINE__, ci, cmd.opcode, "resolve UBWC unsupported");
                        }
                        if (rdesc.pixel_format != NM_FMT_NONE && rdesc.va != 0ULL) {
                            populate_surface_from_att(rdesc, 1u, resources, hdr.resource_count, &rbo[i], &rp.color_resolve[i]);
                            rp.rp_flags |= NMV2_RP_FLAG_HAS_RESOLVE;
                        }
                    }
                }
                NmRenderPassAttachmentDesc sep_stencil_desc{};
                bool has_sep_stencil_desc = false;
                if ((rp_pl.depth_stencil.flags & NM_ATT_FLAG_HAS_SEPARATE_STENCIL) != 0u) {
                    if (resolve_off + sizeof(NmRenderPassAttachmentDesc) > cmd.payload_bytes) {
                        return fail_at(NM_EMIT_ERR_INVALID_ARGUMENT, __FILE__, __LINE__, ci, cmd.opcode, "short rp sep stencil");
                    }
                    std::memcpy(&sep_stencil_desc, payload_base + cmd.payload_offset + resolve_off,
                                sizeof(sep_stencil_desc));
                    if (sep_stencil_desc.pixel_format != NM_FMT_NONE && (sep_stencil_desc.va != 0ULL || (sep_stencil_desc.flags & NM_ATT_FLAG_MEMORYLESS) != 0u)) {
                        has_sep_stencil_desc = true;
                    }
                }
                if (rp_pl.has_depth_stencil && rp_pl.depth_stencil.pixel_format != NM_FMT_NONE) {
                    if (rp_pl.depth_stencil.layout == NM_LAYOUT_UBWC_4) {
                        return fail_at(NM_EMIT_ERR_UNSUPPORTED_FEATURE, __FILE__, __LINE__, ci, cmd.opcode, "ds UBWC unsupported");
                    }
                    populate_surface_from_att(rp_pl.depth_stencil, rp.sample_count, resources, hdr.resource_count, &dbo, &rp.depth_surface);
                    rp.depth_load_action = static_cast<nmv2_load_action_t>(rp_pl.depth_stencil.load_action);
                    rp.depth_store_action = static_cast<nmv2_store_action_t>(rp_pl.depth_stencil.store_action);
                    uint32_t dc = rp_pl.depth_stencil.clear_value[0];
                    float df = 1.0f;
                    std::memcpy(&df, &dc, 4u);
                    rp.clear_depth = static_cast<double>(df);
                    if (rp_pl.depth_stencil.pixel_format == NM_FMT_STENCIL8) {
                        sbo = dbo;
                        rp.stencil_surface = rp.depth_surface;
                        /* Memoryless standalone Stencil8 (va == 0) carries no BO: keep the
                         * nullptr so the encoder treats it as a GMEM plane, not a bogus BO ref. */
                        rp.stencil_surface.bo = (rp.depth_surface.bo != nullptr) ? &sbo : nullptr;
                        rp.depth_surface = {};
                        if ((rp_pl.depth_stencil.flags & NM_ATT_FLAG_HAS_STENCIL_ACTIONS) != 0u) {
                            rp.stencil_load_action = static_cast<nmv2_load_action_t>(
                                (rp_pl.depth_stencil.flags >> NM_ATT_FLAG_STENCIL_LOAD_SHIFT) & NM_ATT_FLAG_STENCIL_LOAD_MASK);
                            rp.stencil_store_action = static_cast<nmv2_store_action_t>(
                                (rp_pl.depth_stencil.flags >> NM_ATT_FLAG_STENCIL_STORE_SHIFT) & NM_ATT_FLAG_STENCIL_STORE_MASK);
                        } else {
                            rp.stencil_load_action = rp.depth_load_action;
                            rp.stencil_store_action = rp.depth_store_action;
                        }
                        rp.clear_stencil = rp_pl.stencil_clear_value;
                    } else if (has_sep_stencil_desc) {
                        if (sep_stencil_desc.layout == NM_LAYOUT_UBWC_4) {
                            return fail_at(NM_EMIT_ERR_UNSUPPORTED_FEATURE, __FILE__, __LINE__, ci, cmd.opcode, "sep stencil UBWC unsupported");
                        }
                        populate_surface_from_att(sep_stencil_desc, rp.sample_count, resources, hdr.resource_count,
                                                  &sbo, &rp.stencil_surface);
                        rp.stencil_load_action = static_cast<nmv2_load_action_t>(sep_stencil_desc.load_action);
                        rp.stencil_store_action = static_cast<nmv2_store_action_t>(sep_stencil_desc.store_action);
                        rp.clear_stencil = rp_pl.stencil_clear_value;
                    }
                }

                /* MAPS-B1: memoryless DS planes carry no BO (or carry NM_ATT_FLAG_MEMORYLESS) — flag them
                 * so per-draw depth/stencil state keeps tests enabled (emitter.cpp:1777-1790). */
                if ((rp.depth_surface.bo == nullptr || (rp_pl.depth_stencil.flags & NM_ATT_FLAG_MEMORYLESS) != 0u) &&
                    rp.depth_surface.format != NMV2_FMT_INVALID) {
                    rp.depth_surface_flags |= NMV2_SURFACE_FLAG_MEMORYLESS;
                }
                if ((rp.stencil_surface.bo == nullptr ||
                     (has_sep_stencil_desc
                          ? ((sep_stencil_desc.flags & NM_ATT_FLAG_MEMORYLESS) != 0u)
                          : ((rp_pl.depth_stencil.flags & NM_ATT_FLAG_MEMORYLESS) != 0u))) &&
                    rp.stencil_surface.format != NMV2_FMT_INVALID) {
                    rp.stencil_surface_flags |= NMV2_SURFACE_FLAG_MEMORYLESS;
                }

                bool pass_uses_fb_fetch = false;
                bool pass_uses_blend = false;
                bool pass_has_subpass_scissor = false;
                uint32_t pass_fb_fetch_mask = 0u;
                uint32_t cur_pso_write_mask = 0u;
                uint32_t pass_drawn_color_mask = 0u;
                uint32_t pass_draws = 0u;
                uint64_t pass_cmd_words_upper = 0ULL;
                for (uint32_t scan = ci + 1u; scan < end_ci; ++scan) {
                    const uint32_t sop = commands[scan].opcode;
                    if (sop == NM_CMD_SET_VIEWPORT_SCISSOR) {
                        pass_has_subpass_scissor = true;
                        pass_cmd_words_upper += 48ULL;
                    } else if (sop == NM_CMD_BIND_RENDER_PIPELINE) {
                        pass_cmd_words_upper += 192ULL;
                        cur_pso_write_mask = 0u;
                        if (commands[scan].payload_bytes >= sizeof(NmRenderPipelinePayload)) {
                            NmRenderPipelinePayload spl{};
                            const uint8_t *pptr = payload_base + commands[scan].payload_offset;
                            std::memcpy(&spl, pptr, sizeof(spl));
                            const uint32_t fbm = (spl.fs_flags >> 8u) & 0xFFu;
                            if (fbm != 0u) {
                                pass_uses_fb_fetch = true;
                                pass_fb_fetch_mask |= fbm;
                            }
                            if (spl.blend_enable != 0u) {
                                pass_uses_blend = true;
                            }
                            const size_t off_mrt_ext = sizeof(NmRenderPipelinePayload);
                            const size_t off_link_ext = off_mrt_ext + sizeof(NmRenderPipelineMrtExtPayload);
                            const size_t off_ext2 = off_link_ext + sizeof(NmRenderPipelineLinkageExtPayload);
                            uint32_t raw_cm = 0u;
                            if (commands[scan].payload_bytes >= off_ext2 + sizeof(NmRenderPipelineExt2Payload)) {
                                NmRenderPipelineExt2Payload sext2{};
                                std::memcpy(&sext2, pptr + off_ext2, sizeof(sext2));
                                raw_cm = sext2.reserved0;
                            }
                            if (commands[scan].payload_bytes >= off_link_ext) {
                                NmRenderPipelineMrtExtPayload smrt{};
                                std::memcpy(&smrt, pptr + off_mrt_ext, sizeof(smrt));
                                const uint32_t mc = std::min<uint32_t>(smrt.mrt_count, 8u);
                                for (uint32_t mi = 0u; mi < mc; ++mi) {
                                    if (smrt.mrts[mi].blend_enable != 0u) {
                                        pass_uses_blend = true;
                                    }
                                    const uint32_t cm_i = (raw_cm >> (mi * 4u)) & 0xFu;
                                    if (smrt.mrts[mi].pixel_format != NM_FMT_NONE &&
                                        (smrt.mrts[mi].color_write_mask & 0xFu) != 0u &&
                                        (smrt.mrts[mi].ps_output_regid != 0xFCu || cm_i != 0u)) {
                                        cur_pso_write_mask |= (1u << mi);
                                    }
                                }
                            } else if ((spl.color_write_mask & 0xFu) != 0u &&
                                       ((spl.ps_output_regid & 0xFFu) != 0xFCu || (raw_cm & 0xFu) != 0u)) {
                                cur_pso_write_mask |= 1u;
                            }
                        }
                    } else if (sop == NM_CMD_DRAW_PRIMITIVES ||
                               sop == NM_CMD_DRAW_INDEXED_PRIMITIVES ||
                               sop == NM_CMD_DRAW_PRIMITIVES_INDIRECT ||
                               sop == NM_CMD_DRAW_INDEXED_PRIMITIVES_INDIRECT) {
                        uint32_t cmd_draws = 1u;
                        if (sop == NM_CMD_DRAW_PRIMITIVES_INDIRECT) {
                            cmd_draws = static_cast<uint32_t>(commands[scan].inline_args[1] >> 32u);
                        } else if (sop == NM_CMD_DRAW_INDEXED_PRIMITIVES_INDIRECT) {
                            cmd_draws = static_cast<uint32_t>(commands[scan].inline_args[3] >> 32u);
                        }
                        if (cmd_draws == 0u) cmd_draws = 1u;
                        pass_draws += cmd_draws;
                        pass_drawn_color_mask |= cur_pso_write_mask;
                        pass_cmd_words_upper += static_cast<uint64_t>(cmd_draws) * 384ULL;
                    } else {
                        pass_cmd_words_upper +=
                            (static_cast<uint64_t>(commands[scan].payload_bytes) + 3ULL) / 4ULL + 32ULL;
                    }
                }
                if (pass_uses_fb_fetch) {
                    rp.rp_flags |= NMV2_RP_FLAG_USES_FB_FETCH;
                }
                /* G-P1-2: 6-condition sparse-slot pruning of unused MTLStorageModeMemoryless color MRTs
                 * (after pass dimensions & sample_count are locked in rp.render_width/height/sample_count):
                 * 1) NM_ATT_FLAG_MEMORYLESS (or color_surface_flags & NMV2_SURFACE_FLAG_MEMORYLESS);
                 * 2) store_action == DONT_CARE && no MSAA resolve target;
                 * 3) (pass_fb_fetch_mask & (1 << i)) == 0;
                 * 4) (pass_drawn_color_mask & (1 << i)) == 0;
                 * 5) Keep sparse MRT slot indices unchanged (clear slot i in-place without shifting);
                 * 6) Never prune the sole attachment of a pass unless another color or DS attachment remains. */
                if (a830_prune_memoryless_enabled()) {
                    const bool has_live_ds = rp_pl.has_depth_stencil &&
                                             rp_pl.depth_stencil.pixel_format != NM_FMT_NONE;
                    uint32_t active_color_slots = 0u;
                    for (uint32_t i = 0u; i < rp.color_count; ++i) {
                        if (rp_pl.colors[i].pixel_format != NM_FMT_NONE) ++active_color_slots;
                    }
                    for (uint32_t i = 0u; i < rp.color_count; ++i) {
                        const bool is_memless = (rp.color_surface_flags[i] & NMV2_SURFACE_FLAG_MEMORYLESS) != 0u;
                        const bool has_res = (rp_pl.colors[i].flags & NM_ATT_FLAG_HAS_RESOLVE_TARGET) != 0u ||
                                             rp.color_resolve[i].bo != nullptr;
                        if (is_memless &&
                            rp_pl.colors[i].pixel_format != NM_FMT_NONE &&
                            rp.color[i].store_action == NMV2_STORE_DONT_CARE &&
                            !has_res &&
                            (pass_fb_fetch_mask & (1u << i)) == 0u &&
                            (pass_drawn_color_mask & (1u << i)) == 0u &&
                            (has_live_ds || active_color_slots > 1u)) {
                            rp_pl.colors[i] = NmRenderPassAttachmentDesc{};
                            rp.color[i] = nmv2_color_attachment_desc_t{};
                            rp.color_surface_flags[i] = 0u;
                            cbo[i] = nmv2_bo_t{};
                            --active_color_slots;
                        }
                    }
                }
                const uint64_t tile_replay_budget = pass_cmd_words_upper + 512ULL;
                bool pass_has_memoryless = false;
                for (uint32_t i = 0u; i < rp.color_count; ++i) {
                    if (((rp.color_surface_flags[i] & NMV2_SURFACE_FLAG_MEMORYLESS) != 0u ||
                         rp.color[i].surface.bo == nullptr) &&
                        rp_pl.colors[i].pixel_format != NM_FMT_NONE) {
                        pass_has_memoryless = true;
                    }
                }
                if (rp_pl.has_depth_stencil && rp_pl.depth_stencil.pixel_format != NM_FMT_NONE &&
                    ((rp.depth_surface_flags & NMV2_SURFACE_FLAG_MEMORYLESS) != 0u ||
                     (rp.stencil_surface_flags & NMV2_SURFACE_FLAG_MEMORYLESS) != 0u ||
                     (rp.depth_surface.bo == nullptr && rp.stencil_surface.bo == nullptr))) {
                    pass_has_memoryless = true;
                }
                static const bool sFlexRender = []() {
                    const char *e = std::getenv("NATIVE_METAL_FLEX_RENDER");
                    return !(e && e[0] == '0');
                }();
                const uint32_t max_samples = rp.sample_count ? rp.sample_count : 1u;
                const bool has_msaa_resolve = (rp.rp_flags & NMV2_RP_FLAG_HAS_RESOLVE) != 0u;
                const bool has_fb_fetch = pass_uses_fb_fetch;
                (void)pass_uses_blend;
                const bool has_depth_stencil = rp_pl.has_depth_stencil &&
                                               rp_pl.depth_stencil.pixel_format != NM_FMT_NONE;
                bool any_clear = false;
                for (uint32_t i = 0u; i < rp.color_count; ++i) {
                    if (rp_pl.colors[i].pixel_format != NM_FMT_NONE &&
                        rp.color[i].load_action == NMV2_LOAD_CLEAR) {
                        any_clear = true;
                        break;
                    }
                }
                if (!any_clear && has_depth_stencil &&
                    (rp.depth_load_action == NMV2_LOAD_CLEAR ||
                     rp.stencil_load_action == NMV2_LOAD_CLEAR)) {
                    any_clear = true;
                }
                if (rp.use_gmem != 0u) {
                    if (!pass_has_memoryless && rp.sample_count <= 1u) {
                        auto is_linear_gmem_16x4_safe = [&](const nmv2_surface_desc_t &s,
                                                            uint64_t declared_sz,
                                                            bool needs_4row_pad) -> bool {
                            if (!s.bo || s.bo->iova == 0ULL || s.tiled != 0u || s.width == 0u || s.height == 0u) {
                                return true;
                            }
                            nmv2_a830_format_info_t finfo{};
                            if (nmv2_a830_map_pixel_format(s.format, &finfo) != NMV2_OK || finfo.bpp == 0u) {
                                return false;
                            }
                            const uint32_t sc = s.sample_count ? s.sample_count : rp.sample_count;
                            const uint32_t cpp = finfo.bpp * (sc ? sc : 1u);
                            const uint32_t req_stride = needs_4row_pad
                                ? (((s.width + 15u) & ~15u) * cpp)
                                : (s.width * cpp);
                            if ((s.stride_bytes & 63u) != 0u || s.stride_bytes < req_stride) {
                                return false;
                            }
                            /* G-P0-10: 1x color DontCare/Clear attachments use exact pixel-clipped A2D
                             * CP_BLIT store (emit_gmem_store_cp_blit_a830) when unpadded to 16x4. */
                            const uint64_t eff_rows = needs_4row_pad
                                ? ((static_cast<uint64_t>(s.height) + 3ULL) & ~3ULL)
                                : static_cast<uint64_t>(s.height);
                            const uint64_t req_bytes = static_cast<uint64_t>(s.stride_bytes) * eff_rows;
                            if (declared_sz > 0ULL && declared_sz < req_bytes) {
                                return false;
                            }
                            const uint64_t va = s.bo->iova + s.offset;
                            for (uint32_t bi = 0u; bi < hdr.resource_count; ++bi) {
                                const uint64_t bva = resources[bi].gpu_addr.va;
                                const uint64_t bsz = resources[bi].gpu_addr.size_bytes;
                                if (bva != 0ULL && bsz > 0ULL && va >= bva && va < bva + bsz) {
                                    if ((va - bva) + req_bytes > bsz) {
                                        return false;
                                    }
                                    break;
                                }
                            }
                            return true;
                        };
                        bool gmem_linear_safe = true;
                        for (uint32_t i = 0u; i < rp.color_count && gmem_linear_safe; ++i) {
                            const bool color_needs_4row = (rp.color[i].load_action == NMV2_LOAD_LOAD);
                            if (!is_linear_gmem_16x4_safe(rp.color[i].surface, rp_pl.colors[i].size_bytes, color_needs_4row)) {
                                gmem_linear_safe = false;
                            }
                        }
                        if (gmem_linear_safe && rp.depth_surface.bo != nullptr) {
                            if (!is_linear_gmem_16x4_safe(rp.depth_surface, rp_pl.depth_stencil.size_bytes, true)) {
                                gmem_linear_safe = false;
                            }
                        }
                        if (gmem_linear_safe && rp.stencil_surface.bo != nullptr) {
                            const uint64_t sep_sz = has_sep_stencil_desc ? sep_stencil_desc.size_bytes
                                                                        : rp_pl.depth_stencil.size_bytes;
                            if (!is_linear_gmem_16x4_safe(rp.stencil_surface, sep_sz, true)) {
                                gmem_linear_safe = false;
                            }
                        }
                        if (!gmem_linear_safe) {
                            rp.use_gmem = 0u;
                            gFlexStats.by_16x4.fetch_add(1ULL, std::memory_order_relaxed);
                        }
                    }
                }
                if (rp_pl.render_mode != NM_RENDER_MODE_GMEM) {
                    gFlexStats.by_plan_sysmem.fetch_add(1ULL, std::memory_order_relaxed);
                }
                static const bool sFlexLegacyLlcc = []() {
                    const char *e = std::getenv("NMV2_FLEX_LEGACY_LLCC");
                    return e && e[0] == '1';
                }();
                if (sFlexRender && rp.use_gmem != 0u && !pass_has_memoryless) {
                    if (pass_draws == 0u && !has_msaa_resolve) {
                        rp.use_gmem = 0u;
                        gFlexStats.by_zero_draw.fetch_add(1ULL, std::memory_order_relaxed);
                    } else if (!(max_samples > 1u || has_depth_stencil)) {
                        uint64_t target_bytes = 0ULL;
                        bool any_load = false;
                        bool all_color_linear = true;
                        for (uint32_t i = 0u; i < rp.color_count; ++i) {
                            if (rp_pl.colors[i].pixel_format == NM_FMT_NONE) continue;
                            if (rp.color[i].load_action == NMV2_LOAD_LOAD) any_load = true;
                            if (rp_pl.colors[i].layout != NM_LAYOUT_LINEAR) all_color_linear = false;
                            nmv2_a830_format_info_t finfo{};
                            if (nmv2_a830_map_pixel_format(rp.color[i].surface.format, &finfo) == NMV2_OK && finfo.bpp > 0u) {
                                const uint64_t w = rp.color[i].surface.width ? rp.color[i].surface.width : rp.render_width;
                                const uint64_t h = rp.color[i].surface.height ? rp.color[i].surface.height : rp.render_height;
                                target_bytes += w * h * static_cast<uint64_t>(finfo.bpp);
                            }
                        }
                        static const bool sLinearMultiTileSysmem = []() {
                            const char *e = std::getenv("NM_A830_LINEAR_MULTI_TILE_SYSMEM");
                            return !(e && e[0] == '0' && e[1] == '\0');
                        }();
                        static const bool sLargeLinearFbfSysmem = []() {
                            const char *e = std::getenv("NM_A830_LARGE_LINEAR_FBF_SYSMEM");
                            return !(e && e[0] == '0' && e[1] == '\0');
                        }();
                        const uint64_t render_pixels =
                            static_cast<uint64_t>(rp.render_width) * static_cast<uint64_t>(rp.render_height);
                        const bool fbf_route_sysmem =
                            has_fb_fetch && sLargeLinearFbfSysmem && all_color_linear &&
                            (render_pixels >= 2000000ULL);
                        const bool keep_gmem_for_fbf = has_fb_fetch && !fbf_route_sysmem;
                        if (sFlexLegacyLlcc) {
                            constexpr uint64_t kLlccHotBytes = 5ULL * 512ULL * 1024ULL; /* 2.5 MiB */
                            if (!any_load) {
                                const bool keep_gmem = keep_gmem_for_fbf ||
                                    ((target_bytes <= kLlccHotBytes)
                                         ? (pass_draws >= 16u)
                                         : (pass_draws >= 4u || (any_clear && pass_draws >= 2u)));
                                if (!keep_gmem) {
                                    rp.use_gmem = 0u;
                                    if (fbf_route_sysmem) rp.rp_flags &= ~NMV2_RP_FLAG_USES_FB_FETCH;
                                    gFlexStats.by_small_rt.fetch_add(1ULL, std::memory_order_relaxed);
                                }
                            } else {
                                const bool keep_gmem = keep_gmem_for_fbf ||
                                    (target_bytes >= (4ULL << 20) && pass_draws >= 8u) ||
                                    (pass_draws >= 24u);
                                if (!keep_gmem) {
                                    rp.use_gmem = 0u;
                                    if (fbf_route_sysmem) rp.rp_flags &= ~NMV2_RP_FLAG_USES_FB_FETCH;
                                    gFlexStats.by_load_low_draw.fetch_add(1ULL, std::memory_order_relaxed);
                                }
                            }
                        } else if (fbf_route_sysmem) {
                            /* Large (>= 2MP) multi-tile Linear framebuffer-fetch passes (e.g. 3200x2136
                             * compositor glass or Weather backdrops) avoid 20-bin no-VSC GMEM Load+Store
                             * replay by executing directly in SYSMEM with CCU/UCHE feedback drain. */
                            rp.use_gmem = 0u;
                            rp.rp_flags &= ~NMV2_RP_FLAG_USES_FB_FETCH;
                            if (any_load) {
                                gFlexStats.by_load_low_draw.fetch_add(1ULL, std::memory_order_relaxed);
                            } else {
                                gFlexStats.by_small_rt.fetch_add(1ULL, std::memory_order_relaxed);
                            }
                        } else if (!any_load) {
                            /* 1x Clear/DontCare GMEM admission calibrated for A830 without HW VSC:
                             * - Small/medium RTs (< 4 MiB, e.g. 800x534 blur/glass quads) enter GMEM
                             *   at >= 2 draws or (Clear + blend + >= 1 draw).
                             * - Large multi-tile Linear RTs (>= 4 MiB, e.g. 3200x2136 20-bin scanout)
                             *   require enough draws (>= 16, or >= 8 blended clears) to amortize 20x
                             *   tile geometry replay without HW VSC. */
                            const bool large_linear = sLinearMultiTileSysmem && all_color_linear &&
                                                      (target_bytes >= (4ULL << 20));
                            const bool keep_gmem = keep_gmem_for_fbf ||
                                (large_linear
                                     ? (pass_draws >= 16u || (any_clear && pass_uses_blend && pass_draws >= 8u))
                                     : (pass_draws >= 2u || (any_clear && pass_uses_blend && pass_draws >= 1u)));
                            if (!keep_gmem) {
                                rp.use_gmem = 0u;
                                gFlexStats.by_small_rt.fetch_add(1ULL, std::memory_order_relaxed);
                            }
                        } else {
                            /* Load+Store passes: without HW VSC/UBWC4, large (>= 4 MiB) Linear
                             * scanout targets (3200x2136 = 27.3 MiB, 20 bins) pay 54.7 MiB full-screen
                             * DDR Load+Store plus 20x replay in GMEM; require >= 24 draws to enter
                             * GMEM while keeping smaller/tiled RTs at >= 16 draws. */
                            const bool large_linear = sLinearMultiTileSysmem && all_color_linear &&
                                                      (target_bytes >= (4ULL << 20));
                            const bool keep_gmem = keep_gmem_for_fbf ||
                                (large_linear
                                     ? (pass_draws >= 24u)
                                     : ((target_bytes >= (4ULL << 20) && pass_uses_blend && pass_draws >= 4u) ||
                                        (target_bytes >= (4ULL << 20) && pass_draws >= 8u) ||
                                        (pass_draws >= 16u)));
                            if (!keep_gmem) {
                                rp.use_gmem = 0u;
                                gFlexStats.by_load_low_draw.fetch_add(1ULL, std::memory_order_relaxed);
                            }
                        }
                    }
                }
                static const bool sGmemPassKeep = []() {
                    const char *e = std::getenv("NATIVE_METAL_GMEM_PASS_KEEP");
                    return !(e && e[0] == '0');
                }();
                bool use_gmem_pass_keep = sGmemPassKeep;
                static constexpr uint32_t kGmemPassBeginWords = 256u;
                static constexpr uint32_t kGmemTileBookendWords = 384u;
                static constexpr uint32_t kGmemPassEndReserveWords = 96u;
                static constexpr uint32_t kIbPreambleAndTailGuard = 256u;
                if (sGmemPassKeep && rp.use_gmem != 0u) {
                    const uint64_t single_tile_budget =
                        static_cast<uint64_t>(kGmemPassBeginWords) +
                        static_cast<uint64_t>(kGmemTileBookendWords) +
                        tile_replay_budget +
                        static_cast<uint64_t>(kGmemPassEndReserveWords);
                    const uint64_t usable_ib_words =
                        (ctx.max_dwords_per_ib > kIbPreambleAndTailGuard)
                            ? static_cast<uint64_t>(ctx.max_dwords_per_ib - kIbPreambleAndTailGuard)
                            : 0ULL;
                    if (single_tile_budget > usable_ib_words) {
                        if (pass_has_memoryless || rp.sample_count > 1u ||
                            (rp.rp_flags & NMV2_RP_FLAG_HAS_RESOLVE) != 0u) {
                            use_gmem_pass_keep = false;
                        } else {
                            rp.use_gmem = 0u;
                            gFlexStats.by_ib_cap.fetch_add(1ULL, std::memory_order_relaxed);
                        }
                    }
                }
                const bool gmem_requested_before_plan = (rp.use_gmem != 0u);
                nmv2_gmem_plan_t gplan{};
                nmv2_status_t pst = nmv2_pm4_plan_gmem_pass(&rp, &gplan);
                if (pst != NMV2_OK) {
                    return fail_at(map_nmv2_status(pst), __FILE__, __LINE__, ci, cmd.opcode, "plan_gmem_pass");
                }
                if (gmem_requested_before_plan && !gplan.use_gmem) {
                    gFlexStats.by_plan_gmem.fetch_add(1ULL, std::memory_order_relaxed);
                }
                rp.use_gmem = gplan.use_gmem ? 1u : 0u;
                static const uint32_t sFlexMaxBins = []() -> uint32_t {
                    const char *names[2] = {"NATIVE_METAL_FLEX_MAX_BINS", "NMV2_FLEX_MAX_BINS"};
                    for (const char *name : names) {
                        const char *e = std::getenv(name);
                        if (e && e[0] != '\0') {
                            unsigned long v = std::strtoul(e, nullptr, 10);
                            if (v > 0UL && v <= 4096UL) return static_cast<uint32_t>(v);
                        }
                    }
                    return 32u;
                }();
                static const uint32_t sFlexMaxReplayDraws = []() -> uint32_t {
                    const char *e = std::getenv("NMV2_FLEX_MAX_REPLAY_DRAWS");
                    if (e && e[0] != '\0') {
                        unsigned long v = std::strtoul(e, nullptr, 10);
                        if (v > 0UL && v <= 100000000UL) return static_cast<uint32_t>(v);
                    }
                    return 2400u;
                }();
                if (sFlexRender && gplan.use_gmem && !pass_has_memoryless && max_samples == 1u) {
                    const uint32_t total_bins = gplan.nbins_x * gplan.nbins_y;
                    const bool bins_over = total_bins > sFlexMaxBins;
                    const bool replay_over =
                        (static_cast<uint64_t>(total_bins) * static_cast<uint64_t>(pass_draws)) >
                        static_cast<uint64_t>(sFlexMaxReplayDraws);
                    if (bins_over || replay_over) {
                        gplan.use_gmem = 0u;
                        rp.use_gmem = 0u;
                        if (bins_over) {
                            gFlexStats.by_max_bins.fetch_add(1ULL, std::memory_order_relaxed);
                        } else {
                            gFlexStats.by_replay_cap.fetch_add(1ULL, std::memory_order_relaxed);
                        }
                    }
                }
                /* fix14 §1B B3a -> fix15a 变更1: the whole `1x` DS demotion is now OFF by default.
                 * WindowServer's rounded-corner / Liquid Glass masks hammer `1x` Stencil/DS (many
                 * Memoryless / DontCare): forcing them to SYSMEM both made the pass ask the BO pool
                 * for a 3200x2136 DDR buffer and pushed on-chip traffic onto the 12.45 GB/s DDR wall
                 * (33 FPS stalls, GB7 -15%). The fix14 rule stays available through
                 * `NM_V2_FORCE_1X_DS_SYSMEM=1`:
                 *   if (rp.sample_count <= 1u && rp.has_depth_stencil &&
                 *       (ds_load_or_store || plan.total_bins > sFlexMaxBins)) force_sysmem;
                 * A830 has no hardware VSC: a *transient* 1x depth/stencil attachment (DontCare in /
                 * DontCare out) never leaves the pass, so GMEM stays cheapest either way. MSAA
                 * (`max_samples > 1`) is untouched. */
                if (force_1x_ds_sysmem_enabled() && sFlexRender && rp.use_gmem != 0u &&
                    !pass_has_memoryless && max_samples <= 1u && has_depth_stencil) {
                    const bool ds_load_or_store =
                        (rp.depth_load_action == NMV2_LOAD_LOAD) ||
                        (rp.stencil_load_action == NMV2_LOAD_LOAD) ||
                        (rp.depth_store_action == NMV2_STORE_STORE) ||
                        (rp.depth_store_action == NMV2_STORE_STORE_AND_RESOLVE) ||
                        (rp.stencil_store_action == NMV2_STORE_STORE);
                    const uint32_t ds_total_bins = gplan.nbins_x * gplan.nbins_y;
                    const bool ds_bins_over = ds_total_bins > sFlexMaxBins;
                    if (ds_load_or_store || ds_bins_over) {
                        rp.use_gmem = 0u;
                        gplan.use_gmem = 0u;
                        gFlexStats.by_ds_persist.fetch_add(1ULL, std::memory_order_relaxed);
                    }
                }
                if (gplan.use_gmem) {
                    gFlexStats.gmem.fetch_add(1ULL, std::memory_order_relaxed);
                } else {
                    gFlexStats.sysmem.fetch_add(1ULL, std::memory_order_relaxed);
                }
                {
                    const uint64_t flex_pass_no = gFlexPassSeq.fetch_add(1ULL, std::memory_order_relaxed) + 1ULL;
                    static const bool sLogFlex = []() {
                        const char *e = std::getenv("NMV2_LOG_FLEX");
                        return e && e[0] == '1';
                    }();
                    if (sLogFlex || (flex_pass_no % 512ULL) == 0ULL) {
                        std::fprintf(stderr,
                                     "[nmv2-flex] passes=%llu gmem=%llu sysmem=%llu by_zero_draw=%llu by_16x4=%llu by_small_rt=%llu by_load_low_draw=%llu by_max_bins=%llu by_replay_cap=%llu by_ds_persist=%llu by_plan_sysmem=%llu by_ib_cap=%llu by_plan_gmem=%llu\n",
                                     (unsigned long long)flex_pass_no,
                                     (unsigned long long)gFlexStats.gmem.load(std::memory_order_relaxed),
                                     (unsigned long long)gFlexStats.sysmem.load(std::memory_order_relaxed),
                                     (unsigned long long)gFlexStats.by_zero_draw.load(std::memory_order_relaxed),
                                     (unsigned long long)gFlexStats.by_16x4.load(std::memory_order_relaxed),
                                     (unsigned long long)gFlexStats.by_small_rt.load(std::memory_order_relaxed),
                                     (unsigned long long)gFlexStats.by_load_low_draw.load(std::memory_order_relaxed),
                                     (unsigned long long)gFlexStats.by_max_bins.load(std::memory_order_relaxed),
                                     (unsigned long long)gFlexStats.by_replay_cap.load(std::memory_order_relaxed),
                                     (unsigned long long)gFlexStats.by_ds_persist.load(std::memory_order_relaxed),
                                     (unsigned long long)gFlexStats.by_plan_sysmem.load(std::memory_order_relaxed),
                                     (unsigned long long)gFlexStats.by_ib_cap.load(std::memory_order_relaxed),
                                     (unsigned long long)gFlexStats.by_plan_gmem.load(std::memory_order_relaxed));
                    }
                }
                static const bool sDeferSysmemEndFlush = []() {
                    const char *e = std::getenv("NATIVE_METAL_DEFER_SYSMEM_END_FLUSH");
                    return !(e && e[0] == '0');
                }();
                const bool defer_this_sysmem_end = (gplan.use_gmem == 0u) && sDeferSysmemEndFlush;
                if (defer_this_sysmem_end) {
                    rp.rp_flags |= NMV2_RP_FLAG_DEFER_SYSMEM_END_FLUSH;
                }
                /* 4 Carbon §2d-2: estimate pass capacity before entry to eliminate status=-11 */
                uint32_t num_tiles = 1u;
                if (gplan.use_gmem && gplan.active_bin_x1 > gplan.active_bin_x0 &&
                    gplan.active_bin_y1 > gplan.active_bin_y0) {
                    num_tiles = (gplan.active_bin_x1 - gplan.active_bin_x0) *
                                (gplan.active_bin_y1 - gplan.active_bin_y0);
                }
                const bool want_gmem_ib2 =
                    gplan.use_gmem != 0u &&
                    use_gmem_pass_keep &&
                    config != nullptr &&
                    (config->flags & NM_PM4_EMIT_FLAG_GMEM_IB2) != 0u &&
                    a830_gmem_ib2_enabled() &&
                    num_tiles >= 2u &&
                    pass_draws >= 1u &&
                    !pass_uses_fb_fetch &&
                    !pass_has_subpass_scissor;
                uint64_t est_dw = gplan.use_gmem
                    ? (want_gmem_ib2
                           ? (512ULL + static_cast<uint64_t>(num_tiles) * 256ULL)
                           : (static_cast<uint64_t>(num_tiles) * (256ULL + static_cast<uint64_t>(pass_draws) * 320ULL)))
                    : (512ULL + static_cast<uint64_t>(pass_draws) * 384ULL);
                /* MT-B4: a SYSMEM MSAA pass pre-clears through GMEM inside rp_begin (up to
                 * 86+ tiles ~7,500+ dw on mega-surfaces) — force a fresh segment up front so
                 * the pre-clear never starts near the 16,384-dword IB1 tail. */
                bool any_load_clear = false;
                for (uint32_t i = 0u; i < rp.color_count && i < 8u; ++i) {
                    if (rp.color[i].load_action == NMV2_LOAD_CLEAR) { any_load_clear = true; break; }
                }
                if (!any_load_clear && (rp.depth_load_action == NMV2_LOAD_CLEAR ||
                                        rp.stencil_load_action == NMV2_LOAD_CLEAR)) {
                    any_load_clear = true;
                }
                const bool msaa_sysmem_clear =
                    (gplan.use_gmem == 0u) && (rp.sample_count > 1u) && any_load_clear;
                if (ctx.stream.word_count > 128u &&
                    (msaa_sysmem_clear ||
                     static_cast<uint64_t>(ctx.stream.word_count) + est_dw > static_cast<uint64_t>(ctx.max_dwords_per_ib))) {
                    const NmEmitStatus fst = flush_segment(ctx);
                    if (fst != NM_EMIT_OK) {
                        return fail_at(fst, __FILE__, __LINE__, ci, cmd.opcode, "rp pre-split");
                    }
                    const nmv2_status_t bst = begin_segment(ctx);
                    if (bst != NMV2_OK) {
                        return fail_at(map_nmv2_status(bst), __FILE__, __LINE__, ci, cmd.opcode, "rp pre-split");
                    }
                }
                PassFbFetchInfo fb_info{};
                if (pass_uses_fb_fetch && rp.color_count > 0u) {
                    fb_info.active = true;
                    fb_info.color_count = rp.color_count;
                    for (uint32_t rt = 0u; rt < rp.color_count && rt < 8u; ++rt) {
                        if (gplan.use_gmem != 0u) {
                            nmv2_status_t fst = nmv2_pm4_build_fbfetch_tex_desc_for_rp(&gplan, &rp, rt, fb_info.tex_desc[rt]);
                            if (fst != NMV2_OK) {
                                return fail_at(map_nmv2_status(fst), __FILE__, __LINE__, ci, cmd.opcode, "fb_fetch gmem desc");
                            }
                            fb_info.valid_mask |= (1u << rt);
                        } else {
                            const auto &att = rp_pl.colors[rt];
                            const uint64_t rt_va = (rp.color[rt].surface.bo ? rp.color[rt].surface.bo->iova : att.va) + rp.color[rt].surface.offset;
                            if (att.pixel_format == NM_FMT_NONE || rt_va == 0ULL) continue;
                            NmA830TextureDescParams tp{};
                            tp.gpu_va = rt_va;
                            tp.width = att.width ? att.width : rp.render_width;
                            tp.height = att.height ? att.height : rp.render_height;
                            tp.depth_or_layers = 1u;
                            tp.stride_bytes = rp.color[rt].surface.stride_bytes ? rp.color[rt].surface.stride_bytes : att.stride_bytes;
                            tp.array_pitch_bytes = 0u;
                            tp.mip_levels = 1u;
                            tp.sample_count = rp.sample_count;
                            tp.pixel_format = att.pixel_format;
                            tp.layout = att.layout;
                            tp.tex_type = (rp.sample_count > 1u) ? NM_A740_TEX_2D_MS : NM_A740_TEX_2D;
                            NmEmitStatus tst = nm_a830_pack_texture_descriptor(&tp, fb_info.tex_desc[rt]);
                            if (tst != NM_EMIT_OK) {
                                return fail_at(tst, __FILE__, __LINE__, ci, cmd.opcode, "fb_fetch sysmem desc");
                            }
                            fb_info.valid_mask |= (1u << rt);
                        }
                    }
                    if (fb_info.valid_mask != 0u) {
                        uint32_t fallback_rt = 0u;
                        for (uint32_t frt = 0u; frt < 8u; ++frt) {
                            if ((fb_info.valid_mask & (1u << frt)) != 0u) {
                                fallback_rt = frt;
                                break;
                            }
                        }
                        for (uint32_t rt = 0u; rt < 8u; ++rt) {
                            if ((fb_info.valid_mask & (1u << rt)) == 0u) {
                                std::memcpy(fb_info.tex_desc[rt], fb_info.tex_desc[fallback_rt],
                                            sizeof(fb_info.tex_desc[rt]));
                            }
                        }
                        fb_info.ib2_base_off = static_cast<uint32_t>(ctx.ib2_words.size());
                        ctx.ib2_words.insert(ctx.ib2_words.end(),
                                             &fb_info.tex_desc[0][0],
                                             &fb_info.tex_desc[0][0] + 8u * 16u);
                    } else {
                        fb_info.active = false;
                    }
                }
                const uint32_t pass_idx = ctx.pass_seq++;
                std::memcpy(ctx.gfx.bl_va, ctx.bl_gfx_va, sizeof(ctx.gfx.bl_va));
                ctx.gfx.bl_dirty_mask = 0xFFu;
                ctx.gfx.vs_const = StageConstShadow{};
                ctx.gfx.fs_const = StageConstShadow{};
                ctx.gfx.vs_ubo_mask = 0u;
                ctx.gfx.fs_ubo_mask = 0u;
                /* G-P0-3: Only settle deferred SYSMEM render-pass end flush when entering GMEM or fb_fetch
                 * (true RB->TPL1 dependencies between SYSMEM passes already emit NM_CMD_BARRIER via metal-plan!). */
                if ((gplan.use_gmem != 0u || pass_uses_fb_fetch) && ctx.sysmem_end_flush_deferred) {
                    const NmEmitStatus dfst = flush_deferred_sysmem_if_needed(ctx);
                    if (dfst != NM_EMIT_OK) {
                        return fail_at(dfst, __FILE__, __LINE__, ci, cmd.opcode, "defer sysmem flush predraw");
                    }
                }
                /* Publish only genuine un-barriered A2D blit, compute UCHE, ME write, or SYSMEM fb_fetch
                 * writes — never nuke 3 MiB UCHE + drain all 3 slices between independent SYSMEM passes! */
                const bool need_prepass_sync =
                    ctx.a2d_uche_sync_needed || ctx.cs_uche_dirty || ctx.cp_mem_write_dirty ||
                    (!gplan.use_gmem && pass_uses_fb_fetch &&
                     (ctx.has_gpu_writes || !ctx.barrier_uche_invalidated || !ctx.barrier_wfi_done));
                if (need_prepass_sync) {
                    const NmEmitStatus sst = ensure_room_or_split(ctx, 24u, 0u);
                    if (sst != NM_EMIT_OK) {
                        return fail_at(sst, __FILE__, __LINE__, ci, cmd.opcode, "prepass sync room");
                    }
                    if (ctx.a2d_uche_sync_needed || ctx.cs_uche_dirty || ctx.cp_mem_write_dirty ||
                        (!gplan.use_gmem && pass_uses_fb_fetch &&
                         (ctx.has_gpu_writes || !ctx.barrier_uche_invalidated || !ctx.barrier_wfi_done))) {
                        const bool clean_c = ctx.a2d_uche_sync_needed || ctx.ccu_or_a2d_dirty ||
                                             (!gplan.use_gmem && pass_uses_fb_fetch);
                        const bool clean_d = ctx.ccu_depth_dirty;
                        const bool clean_u = ctx.cs_uche_dirty || ctx.cp_mem_write_dirty || clean_c || clean_d;
                        const nmv2_status_t bst = nmv2_pm4_emit_rb_to_tpl1_barrier(
                            &ctx.stream, clean_c, clean_d, clean_u, true);
                        if (bst != NMV2_OK) {
                            return fail_at(map_nmv2_status(bst), __FILE__, __LINE__, ci, cmd.opcode, "prepass sync barrier");
                        }
                        ctx.cur_seg_flags |= NM_IB_SEG_HAS_POST_BARRIER;
                        ctx.ccu_or_a2d_dirty = false;
                        ctx.a2d_uche_sync_needed = false;
                        ctx.ccu_depth_dirty = false;
                        ctx.cs_uche_dirty = false;
                        ctx.cp_mem_write_dirty = false;
                        ctx.has_gpu_writes = false;
                        ctx.sysmem_end_flush_deferred = false;
                        ctx.barrier_ccu_cleaned = ctx.barrier_ccu_cleaned || clean_c;
                        ctx.barrier_uche_cleaned = ctx.barrier_uche_cleaned || clean_u;
                        ctx.barrier_uche_invalidated = true;
                        ctx.barrier_cche_invalidated = true;
                        ctx.barrier_wfi_done = true;
                    }
                }
                const GfxStateShadow pass_entry_gfx = ctx.gfx;
                ctx.cur_seg_flags |= NM_IB_SEG_CONTAINS_RENDER_PASS;
                if (gplan.use_gmem) {
                    g_gmem_emitted.fetch_add(1ULL, std::memory_order_relaxed);
                    if (rp.sample_count > 1u) g_msaa_gmem_emitted.fetch_add(1ULL, std::memory_order_relaxed);
                    if (pass_uses_fb_fetch) g_fb_gmem_kept.fetch_add(1ULL, std::memory_order_relaxed);
                    if (gplan.active_bin_x1 <= gplan.active_bin_x0 ||
                        gplan.active_bin_y1 <= gplan.active_bin_y0) {
                        if (!ensure_stream_scratch_capacity(ctx, 512u)) {
                            return fail_at(NM_EMIT_ERR_OUT_OF_CAPACITY, __FILE__, __LINE__, ci, cmd.opcode, "rp_begin cap");
                        }
                        pst = nmv2_pm4_emit_render_pass_begin_planned(&ctx.stream, &rp, &gplan);
                        if (pst != NMV2_OK) return fail_at(map_nmv2_status(pst), __FILE__, __LINE__, ci, cmd.opcode, "rp_begin");
                        pst = nmv2_pm4_emit_render_pass_end_planned(&ctx.stream, &rp, &gplan);
                        if (pst != NMV2_OK) return fail_at(map_nmv2_status(pst), __FILE__, __LINE__, ci, cmd.opcode, "rp_end");
                    } else if (use_gmem_pass_keep) {
                        /* G-P1-1: Record pass draw-body ONCE into ctx.ib2_words and invoke via
                         * 4-dword CP_INDIRECT_BUFFER (0x3F) across all N GMEM tiles! */
                        bool use_recorded_ib2 = false;
                        uint32_t gmem_ib2_off = 0u;
                        uint32_t gmem_ib2_cnt = 0u;
                        GfxStateShadow post_ib2_gfx = pass_entry_gfx;
                        if (want_gmem_ib2) {
                            const nmv2_pm4_stream_t saved_ib1_stream = ctx.stream;
                            const uint64_t saved_sds_va = ctx.active_sds_va;
                            const uint32_t saved_sds_dw = ctx.active_sds_dwords;
                            if (ctx.gmem_ib2_body.size() < kInitialScratchDwords) {
                                ctx.gmem_ib2_body.resize(kInitialScratchDwords);
                            }
                            ctx.recording_gmem_ib2 = true;
                            ctx.active_sds_va = 0ULL;
                            ctx.active_sds_dwords = 0u;
                            nmv2_pm4_init(&ctx.stream, ctx.gmem_ib2_body.data(),
                                          static_cast<uint32_t>(ctx.gmem_ib2_body.size()),
                                          &ctx.cmd_bo, ctx.cmd_bo.iova);
                            ctx.gfx = pass_entry_gfx;
                            ctx.gfx.bl_dirty_mask = 0xFFu;
                            const NmEmitStatus ib2_rst = replay_pass_commands(
                                ctx, rp_pl, rp, commands, ci, end_ci, payload_base,
                                resources, hdr.resource_count, relocs, hdr.reloc_count,
                                &fb_info, pass_idx, nullptr);
                            nmv2_status_t ib2_dis_st = NMV2_OK;
                            if (ib2_rst == NM_EMIT_OK && ctx.active_sds_va != 0ULL) {
                                if (ensure_stream_scratch_capacity(ctx, 8u)) {
                                    const uint32_t dis_ds[3] = { PM4_A830_CP_SET_DRAW_STATE_DISABLE_ALL, 0u, 0u };
                                    ib2_dis_st = nmv2_pm4_emit_pkt7(&ctx.stream, NMV2_CP_SET_DRAW_STATE, dis_ds, 3u);
                                } else {
                                    ib2_dis_st = NMV2_ERR_CAPACITY;
                                }
                                ctx.active_sds_va = 0ULL;
                                ctx.active_sds_dwords = 0u;
                            }
                            const uint32_t rec_cnt = ctx.stream.word_count;
                            post_ib2_gfx = ctx.gfx;
                            ctx.recording_gmem_ib2 = false;
                            ctx.stream = saved_ib1_stream;
                            ctx.active_sds_va = saved_sds_va;
                            ctx.active_sds_dwords = saved_sds_dw;
                            if (ib2_rst != NM_EMIT_OK) return ib2_rst;
                            if (ib2_dis_st != NMV2_OK) {
                                return fail_at(map_nmv2_status(ib2_dis_st), __FILE__, __LINE__, ci, cmd.opcode, "ib2 sds dis");
                            }
                            if (rec_cnt <= 0x000FFFFFu &&
                                rec_cnt + kGmemPassBeginWords + kGmemTileBookendWords + kGmemPassEndReserveWords + 64u <=
                                    ctx.max_dwords_per_ib) {
                                use_recorded_ib2 = true;
                                gmem_ib2_cnt = rec_cnt;
                                if (rec_cnt > 0u) {
                                    gmem_ib2_off = static_cast<uint32_t>(ctx.ib2_words.size());
                                    ctx.ib2_words.insert(ctx.ib2_words.end(),
                                                         ctx.gmem_ib2_body.data(),
                                                         ctx.gmem_ib2_body.data() + rec_cnt);
                                }
                            }
                        }
                        bool gmem_pass_open = false;
                        bool seg_charged_ib2 = false;
                        for (uint32_t ty = gplan.active_bin_y0; ty < gplan.active_bin_y1; ++ty) {
                            for (uint32_t tx = gplan.active_bin_x0; tx < gplan.active_bin_x1; ++tx) {
                                const uint64_t per_tile_body = use_recorded_ib2
                                    ? (16ULL + (seg_charged_ib2 ? 0ULL : static_cast<uint64_t>(gmem_ib2_cnt + 16u)))
                                    : tile_replay_budget;
                                const uint64_t ib1_tile_words =
                                    static_cast<uint64_t>(gmem_pass_open ? 0u : kGmemPassBeginWords) +
                                    static_cast<uint64_t>(kGmemTileBookendWords) +
                                    (use_recorded_ib2 ? 16ULL : tile_replay_budget) +
                                    static_cast<uint64_t>(kGmemPassEndReserveWords) + 24ULL;
                                const uint64_t need64 =
                                    static_cast<uint64_t>(gmem_pass_open ? 0u : kGmemPassBeginWords) +
                                    static_cast<uint64_t>(kGmemTileBookendWords) +
                                    per_tile_body +
                                    static_cast<uint64_t>(kGmemPassEndReserveWords) + 24ULL;
                                if (static_cast<uint64_t>(ctx.stream.word_count) + need64 >
                                    static_cast<uint64_t>(ctx.max_dwords_per_ib)) {
                                    if (gmem_pass_open) {
                                        if (!ensure_stream_scratch_capacity(ctx, kGmemPassEndReserveWords + 24u)) {
                                            return fail_at(NM_EMIT_ERR_OUT_OF_CAPACITY, __FILE__, __LINE__, ci, cmd.opcode, "gmem_end_split cap");
                                        }
                                        pst = nmv2_pm4_emit_gmem_pass_end(&ctx.stream, &rp, &gplan);
                                        if (pst != NMV2_OK) return fail_at(map_nmv2_status(pst), __FILE__, __LINE__, ci, cmd.opcode, "gmem_pass_end_split");
                                        gmem_pass_open = false;
                                    }
                                    const uint32_t split_need = static_cast<uint32_t>(
                                        static_cast<uint64_t>(kGmemPassBeginWords) +
                                        static_cast<uint64_t>(kGmemTileBookendWords) +
                                        (use_recorded_ib2 ? 16ULL : tile_replay_budget) +
                                        static_cast<uint64_t>(kGmemPassEndReserveWords));
                                    const NmEmitStatus sst = ensure_room_or_split(ctx, split_need, 0u);
                                    if (sst != NM_EMIT_OK) {
                                        return fail_at(sst, __FILE__, __LINE__, ci, cmd.opcode, "tile split");
                                    }
                                    ctx.cur_seg_flags |= NM_IB_SEG_CONTAINS_RENDER_PASS;
                                    seg_charged_ib2 = false;
                                    if (use_recorded_ib2 && !ctx.skip_reloc_tables) {
                                        for (uint32_t rci = ci; rci < end_ci; ++rci) {
                                            add_cmd_refs(ctx, commands[rci], resources, hdr.resource_count);
                                        }
                                    }
                                }
                                if (!ensure_stream_scratch_capacity(ctx, static_cast<uint32_t>(ib1_tile_words))) {
                                    return fail_at(NM_EMIT_ERR_OUT_OF_CAPACITY, __FILE__, __LINE__, ci, cmd.opcode, "gmem_tile cap");
                                }
                                if (!gmem_pass_open) {
                                    pst = nmv2_pm4_emit_gmem_pass_begin(&ctx.stream, &rp, &gplan);
                                    if (pst != NMV2_OK) return fail_at(map_nmv2_status(pst), __FILE__, __LINE__, ci, cmd.opcode, "gmem_pass_begin");
                                    gmem_pass_open = true;
                                }
                                const size_t seg_cnt_before = ctx.segments.size();
                                pst = nmv2_pm4_emit_gmem_tile_begin_fast(&ctx.stream, &rp, &gplan, tx, ty);
                                if (pst != NMV2_OK) return fail_at(map_nmv2_status(pst), __FILE__, __LINE__, ci, cmd.opcode, "tile_begin_fast");
                                if (use_recorded_ib2) {
                                    if (gmem_ib2_cnt > 0u) {
                                        const uint32_t ib2_patch_off = ctx.stream.word_count + 1u;
                                        const uint32_t ib_pkt[3] = { 0u, 0u, gmem_ib2_cnt };
                                        pst = nmv2_pm4_emit_pkt7(&ctx.stream, NMV2_CP_INDIRECT_BUFFER, ib_pkt, 3u);
                                        if (pst != NMV2_OK) return fail_at(map_nmv2_status(pst), __FILE__, __LINE__, ci, cmd.opcode, "gmem_ib2_pkt");
                                        NmPm4Ib2Patch p{};
                                        p.segment_index = ctx.ib_index;
                                        p.ib1_word_offset = ib2_patch_off;
                                        p.ib2_word_offset = gmem_ib2_off;
                                        p.ib2_word_count = gmem_ib2_cnt;
                                        ctx.ib2_patches.push_back(p);
                                        seg_charged_ib2 = true;
                                    }
                                    ctx.gfx = post_ib2_gfx;
                                } else {
                                    ctx.gfx = pass_entry_gfx;
                                    ctx.gfx.bl_dirty_mask = 0xFFu;
                                    TileClipRect tclip{};
                                    tclip.active = true;
                                    tclip.x0 = tx * gplan.tile_w;
                                    tclip.y0 = ty * gplan.tile_h;
                                    tclip.x1 = (tx + 1u) * gplan.tile_w;
                                    tclip.y1 = (ty + 1u) * gplan.tile_h;
                                    const NmEmitStatus rst = replay_pass_commands(
                                        ctx, rp_pl, rp, commands, ci, end_ci, payload_base,
                                        resources, hdr.resource_count, relocs, hdr.reloc_count, &fb_info, pass_idx, &tclip);
                                    if (rst != NM_EMIT_OK) return rst;
                                }
                                if (ctx.segments.size() != seg_cnt_before) {
                                    return fail_at(NM_EMIT_ERR_OUT_OF_CAPACITY, __FILE__, __LINE__, ci, cmd.opcode, "mid_tile_split");
                                }
                                pst = nmv2_pm4_emit_gmem_tile_end_fast(&ctx.stream, &rp, &gplan, tx, ty);
                                if (pst != NMV2_OK) return fail_at(map_nmv2_status(pst), __FILE__, __LINE__, ci, cmd.opcode, "tile_end_fast");
                            }
                        }
                        if (gmem_pass_open) {
                            if (!ensure_stream_scratch_capacity(ctx, kGmemPassEndReserveWords + 24u)) {
                                return fail_at(NM_EMIT_ERR_OUT_OF_CAPACITY, __FILE__, __LINE__, ci, cmd.opcode, "gmem_end cap");
                            }
                            pst = nmv2_pm4_emit_gmem_pass_end(&ctx.stream, &rp, &gplan);
                            if (pst != NMV2_OK) return fail_at(map_nmv2_status(pst), __FILE__, __LINE__, ci, cmd.opcode, "gmem_pass_end");
                            gmem_pass_open = false;
                        }
                    } else {
                        for (uint32_t ty = gplan.active_bin_y0; ty < gplan.active_bin_y1; ++ty) {
                            for (uint32_t tx = gplan.active_bin_x0; tx < gplan.active_bin_x1; ++tx) {
                                const uint32_t max_seg = (ctx.max_dwords_per_ib > 512u)
                                                             ? (ctx.max_dwords_per_ib - 384u)
                                                             : ctx.max_dwords_per_ib;
                                const uint64_t tile_est64 = 512ULL + static_cast<uint64_t>(pass_draws) * 384ULL;
                                const uint32_t tile_need = static_cast<uint32_t>(
                                    std::min<uint64_t>(tile_est64, static_cast<uint64_t>(max_seg)));
                                if (ctx.stream.word_count > 128u &&
                                    ctx.stream.word_count + tile_need + 24u > ctx.max_dwords_per_ib) {
                                    const NmEmitStatus sst = ensure_room_or_split(ctx, tile_need, 0u);
                                    if (sst != NM_EMIT_OK) {
                                        return fail_at(sst, __FILE__, __LINE__, ci, cmd.opcode, "tile split");
                                    }
                                    ctx.cur_seg_flags |= NM_IB_SEG_CONTAINS_RENDER_PASS;
                                }
                                if (!ensure_stream_scratch_capacity(ctx, tile_need + 24u)) {
                                    return fail_at(NM_EMIT_ERR_OUT_OF_CAPACITY, __FILE__, __LINE__, ci, cmd.opcode, "tile_begin cap");
                                }
                                pst = nmv2_pm4_emit_gmem_tile_begin(&ctx.stream, &rp, &gplan, tx, ty);
                                if (pst != NMV2_OK) return fail_at(map_nmv2_status(pst), __FILE__, __LINE__, ci, cmd.opcode, "tile_begin");
                                ctx.gfx = pass_entry_gfx;
                                ctx.gfx.bl_dirty_mask = 0xFFu;
                                TileClipRect tclip{};
                                tclip.active = true;
                                tclip.x0 = tx * gplan.tile_w;
                                tclip.y0 = ty * gplan.tile_h;
                                tclip.x1 = (tx + 1u) * gplan.tile_w;
                                tclip.y1 = (ty + 1u) * gplan.tile_h;
                                const NmEmitStatus rst = replay_pass_commands(
                                    ctx, rp_pl, rp, commands, ci, end_ci, payload_base,
                                    resources, hdr.resource_count, relocs, hdr.reloc_count, &fb_info, pass_idx, &tclip);
                                if (rst != NM_EMIT_OK) return rst;
                                if (!ensure_stream_scratch_capacity(ctx, 256u)) {
                                    return fail_at(NM_EMIT_ERR_OUT_OF_CAPACITY, __FILE__, __LINE__, ci, cmd.opcode, "tile_end cap");
                                }
                                pst = nmv2_pm4_emit_gmem_tile_end(&ctx.stream, &rp, &gplan, tx, ty);
                                if (pst != NMV2_OK) return fail_at(map_nmv2_status(pst), __FILE__, __LINE__, ci, cmd.opcode, "tile_end");
                            }
                        }
                    }
                } else {
                    g_sysmem_emitted.fetch_add(1ULL, std::memory_order_relaxed);
                    const uint32_t max_rem = (ctx.max_dwords_per_ib > ctx.stream.word_count)
                        ? (ctx.max_dwords_per_ib - ctx.stream.word_count)
                        : 0u;
                    const uint32_t rp_beg_need = msaa_sysmem_clear
                        ? std::min<uint32_t>(max_rem, 32768u)
                        : 512u;
                    if (!ensure_stream_scratch_capacity(ctx, rp_beg_need)) {
                        return fail_at(NM_EMIT_ERR_OUT_OF_CAPACITY, __FILE__, __LINE__, ci, cmd.opcode, "sysmem rp_begin cap");
                    }
                    pst = nmv2_pm4_emit_render_pass_begin_planned(&ctx.stream, &rp, &gplan);
                    if (pst != NMV2_OK) return fail_at(map_nmv2_status(pst), __FILE__, __LINE__, ci, cmd.opcode, "rp_begin");
                    /* Re-apply Gen8 sysmem invariant at pass entry (sysmem_vpc_pos_buf_size=65536). */
                    pst = nmv2_pm4_emit_reg(&ctx.stream, PM4_A830_REG_PC_POS_BUF_GMEM_SIZE, PM4_A830_SYSMEM_VPC_POS_BUF_SIZE);
                    if (pst != NMV2_OK) return fail_at(map_nmv2_status(pst), __FILE__, __LINE__, ci, cmd.opcode, "vpc_pos");
                    ctx.gfx.bl_dirty_mask = 0xFFu;
                    const NmEmitStatus rst = replay_pass_commands(
                        ctx, rp_pl, rp, commands, ci, end_ci, payload_base,
                        resources, hdr.resource_count, relocs, hdr.reloc_count, &fb_info, pass_idx, nullptr);
                    if (rst != NM_EMIT_OK) return rst;
                    if (!ensure_stream_scratch_capacity(ctx, 128u)) {
                        return fail_at(NM_EMIT_ERR_OUT_OF_CAPACITY, __FILE__, __LINE__, ci, cmd.opcode, "sysmem rp_end cap");
                    }
                    pst = nmv2_pm4_emit_render_pass_end_planned(&ctx.stream, &rp, &gplan);
                    if (pst != NMV2_OK) return fail_at(map_nmv2_status(pst), __FILE__, __LINE__, ci, cmd.opcode, "rp_end");
                }
                if (ctx.active_sds_va != 0ULL) {
                    if (ensure_stream_scratch_capacity(ctx, 8u)) {
                        const uint32_t dis_ds[3] = { PM4_A830_CP_SET_DRAW_STATE_DISABLE_ALL, 0u, 0u };
                        (void)nmv2_pm4_emit_pkt7(&ctx.stream, NMV2_CP_SET_DRAW_STATE, dis_ds, 3u);
                    }
                    ctx.active_sds_va = 0ULL;
                    ctx.active_sds_dwords = 0u;
                }
                if (defer_this_sysmem_end) {
                    const bool had_ds = (rp.depth_surface.bo != nullptr) || (rp.stencil_surface.bo != nullptr);
                    ctx.ccu_or_a2d_dirty = true;
                    ctx.ccu_depth_dirty = ctx.ccu_depth_dirty || had_ds;
                    ctx.has_gpu_writes = true;
                    ctx.sysmem_end_flush_deferred = true;
                    ctx.in_compute_mode = false;
                    if (cur_cs.valid) cur_cs.pipeline_dirty = true;
                    ctx.barrier_ccu_cleaned = false;
                    ctx.barrier_uche_cleaned = false;
                    ctx.barrier_uche_invalidated = false;
                    ctx.barrier_cche_invalidated = false;
                    ctx.barrier_wfi_done = false;
                } else {
                    /* fix8: emit_rp_end_internal already emitted CCU_CLEAN_COLOR (+DEPTH) + EV_CACHE_CLEAN + EV_CACHE_INVALIDATE7 + WMW + WFI. */
                    ctx.ccu_or_a2d_dirty = false;
                    ctx.ccu_depth_dirty = false;
                    ctx.cs_uche_dirty = false;
                    ctx.has_gpu_writes = false;
                    ctx.sysmem_end_flush_deferred = false;
                    ctx.in_compute_mode = false;
                    if (cur_cs.valid) cur_cs.pipeline_dirty = true;
                    ctx.barrier_ccu_cleaned = true;
                    ctx.barrier_uche_cleaned = true;
                    ctx.barrier_uche_invalidated = true;
                    ctx.barrier_cche_invalidated = true;
                    ctx.barrier_wfi_done = true;
                }
                std::memcpy(ctx.bl_gfx_va, ctx.gfx.bl_va, sizeof(ctx.bl_gfx_va));
                ctx.gfx.vs_const = StageConstShadow{};
                ctx.gfx.fs_const = StageConstShadow{};
                ctx.gfx.vs_ubo_mask = 0u;
                ctx.gfx.fs_ubo_mask = 0u;
                ci = end_ci;
                break;
            }
            case NM_CMD_BLIT_FILL_BUFFER: {
                if (ctx.sysmem_end_flush_deferred) {
                    const NmEmitStatus dfst = flush_deferred_sysmem_if_needed(ctx);
                    if (dfst != NM_EMIT_OK) return fail_at(dfst, __FILE__, __LINE__, ci, cmd.opcode, "defer sysmem flush");
                }
                ctx.cur_seg_flags |= NM_IB_SEG_CONTAINS_BLIT;
                const NmEmitStatus st = emit_mem_write_u32_ctx(
                    ctx, cmd.inline_args[0], cmd.inline_args[1],
                    static_cast<uint32_t>(cmd.inline_args[2]));
                if (st != NM_EMIT_OK) return fail_at(st, __FILE__, __LINE__, ci, cmd.opcode, "fill_buf");
                reset_barrier_satisfied(ctx);
                break;
            }
            case NM_CMD_BLIT_COPY_BUFFER: {
                if (ctx.sysmem_end_flush_deferred) {
                    const NmEmitStatus dfst = flush_deferred_sysmem_if_needed(ctx);
                    if (dfst != NM_EMIT_OK) return fail_at(dfst, __FILE__, __LINE__, ci, cmd.opcode, "defer sysmem flush");
                }
                ctx.cur_seg_flags |= NM_IB_SEG_CONTAINS_BLIT;
                const NmEmitStatus st = emit_mem_copy_ctx(
                    ctx, cmd.inline_args[0], cmd.inline_args[1], cmd.inline_args[2]);
                if (st != NM_EMIT_OK) return fail_at(st, __FILE__, __LINE__, ci, cmd.opcode, "copy_buf");
                reset_barrier_satisfied(ctx);
                break;
            }
            case NM_CMD_BLIT_CLEAR_TEXTURE: {
                if (ctx.sysmem_end_flush_deferred) {
                    const NmEmitStatus dfst = flush_deferred_sysmem_if_needed(ctx);
                    if (dfst != NM_EMIT_OK) return fail_at(dfst, __FILE__, __LINE__, ci, cmd.opcode, "defer sysmem flush");
                }
                ctx.cur_seg_flags |= NM_IB_SEG_CONTAINS_BLIT;
                const uint16_t layout = static_cast<uint16_t>((cmd.inline_args[2] >> 48u) & 0xFFFFu);
                if (layout == NM_LAYOUT_UBWC_4) {
                    return fail_at(NM_EMIT_ERR_UNSUPPORTED_FEATURE, __FILE__, __LINE__, ci, cmd.opcode, "clear tex UBWC");
                }
                nmv2_pixel_format_t pf = NMV2_FMT_RGBA8_UNORM;
                const uint16_t nm_fmt = static_cast<uint16_t>((cmd.inline_args[2] >> 32u) & 0xFFFFu);
                if (!map_nm_to_nmv2_pixel_format(nm_fmt, &pf)) {
                    return fail_at(NM_EMIT_ERR_UNSUPPORTED_FEATURE, __FILE__, __LINE__, ci, cmd.opcode, "clear fmt");
                }
                {
                    const NmEmitStatus ust = flush_uche_before_a2d(ctx);
                    if (ust != NM_EMIT_OK) return fail_at(ust, __FILE__, __LINE__, ci, cmd.opcode, "clear uche sync");
                }
                if (ensure_room_or_split(ctx, 96u, 1u) != NM_EMIT_OK) {
                    return fail_at(NM_EMIT_ERR_OUT_OF_CAPACITY, __FILE__, __LINE__, ci, cmd.opcode, "clear budget");
                }
                nmv2_bo_t dbo{};
                dbo.handle = 1ULL;
                dbo.iova = cmd.inline_args[0];
                nmv2_surface_desc_t surf{};
                surf.bo = &dbo;
                surf.width = static_cast<uint32_t>(cmd.inline_args[1] & 0xFFFFFFFFu);
                surf.height = static_cast<uint32_t>(cmd.inline_args[1] >> 32u);
                surf.stride_bytes = static_cast<uint32_t>(cmd.inline_args[2] & 0xFFFFFFFFu);
                surf.format = pf;
                surf.sample_count = 1u;
                surf.tiled = (layout == NM_LAYOUT_TILED_6_3) ? 1u : 0u;
                nmv2_rect_t rect{0u, 0u, surf.width, surf.height};
                uint32_t cw[4] = {
                    static_cast<uint32_t>(cmd.inline_args[3] & 0xFFFFFFFFu),
                    static_cast<uint32_t>(cmd.inline_args[3] >> 32u),
                    static_cast<uint32_t>(cmd.inline_args[4] & 0xFFFFFFFFu),
                    static_cast<uint32_t>(cmd.inline_args[4] >> 32u),
                };
                float cf[4]{};
                std::memcpy(cf, cw, sizeof(cf));
                const nmv2_status_t st = nmv2_pm4_emit_clear_2d(&ctx.stream, &surf, &rect, cf);
                if (st != NMV2_OK) return fail_at(map_nmv2_status(st), __FILE__, __LINE__, ci, cmd.opcode, "clear_tex");
                ctx.ccu_or_a2d_dirty = true;
                ctx.a2d_uche_sync_needed = true;
                ctx.has_gpu_writes = true;
                ctx.in_compute_mode = false;
                reset_barrier_satisfied(ctx);
                break;
            }
            case NM_CMD_BLIT_COPY_TEXTURE: {
                if (ctx.sysmem_end_flush_deferred) {
                    const NmEmitStatus dfst = flush_deferred_sysmem_if_needed(ctx);
                    if (dfst != NM_EMIT_OK) return fail_at(dfst, __FILE__, __LINE__, ci, cmd.opcode, "defer sysmem flush");
                }
                ctx.cur_seg_flags |= NM_IB_SEG_CONTAINS_BLIT;
                const uint16_t src_layout = static_cast<uint16_t>((cmd.inline_args[4] >> 32u) & 0xFFFFu);
                const uint16_t dst_layout = static_cast<uint16_t>((cmd.inline_args[4] >> 48u) & 0xFFFFu);
                if (src_layout == NM_LAYOUT_UBWC_4 || dst_layout == NM_LAYOUT_UBWC_4) {
                    return fail_at(NM_EMIT_ERR_UNSUPPORTED_FEATURE, __FILE__, __LINE__, ci, cmd.opcode, "copy tex UBWC");
                }
                auto alias_a2d_depth_fmt = [](nmv2_pixel_format_t fmt) -> nmv2_pixel_format_t {
                    if (fmt == NMV2_FMT_DEPTH16_UNORM) return NMV2_FMT_R16_UINT;
                    if (fmt == NMV2_FMT_DEPTH32_FLOAT) return NMV2_FMT_R32_UINT;
                    if (fmt == NMV2_FMT_STENCIL8) return NMV2_FMT_R8_UINT;
                    return fmt;
                };
                nmv2_pixel_format_t spf{}, dpf{};
                if (!map_nm_to_nmv2_pixel_format(static_cast<uint16_t>(cmd.inline_args[4] & 0xFFFFu), &spf) ||
                    !map_nm_to_nmv2_pixel_format(static_cast<uint16_t>((cmd.inline_args[4] >> 16u) & 0xFFFFu), &dpf)) {
                    return fail_at(NM_EMIT_ERR_UNSUPPORTED_FEATURE, __FILE__, __LINE__, ci, cmd.opcode, "copy tex fmt");
                }
                spf = alias_a2d_depth_fmt(spf);
                dpf = alias_a2d_depth_fmt(dpf);
                {
                    const NmEmitStatus ust = flush_uche_before_a2d(ctx);
                    if (ust != NM_EMIT_OK) return fail_at(ust, __FILE__, __LINE__, ci, cmd.opcode, "copy tex uche sync");
                }
                if (ensure_room_or_split(ctx, 112u, 2u) != NM_EMIT_OK) {
                    return fail_at(NM_EMIT_ERR_OUT_OF_CAPACITY, __FILE__, __LINE__, ci, cmd.opcode, "copy tex budget");
                }
                nmv2_bo_t sbo{}, dbo{};
                sbo.handle = 1ULL; sbo.iova = cmd.inline_args[0];
                dbo.handle = 2ULL; dbo.iova = cmd.inline_args[1];
                const uint32_t w = static_cast<uint32_t>(cmd.inline_args[2] & 0xFFFFFFFFu);
                const uint32_t h = static_cast<uint32_t>(cmd.inline_args[2] >> 32u);
                nmv2_surface_desc_t ss{}, ds{};
                ss.bo = &sbo; ss.width = w; ss.height = h; ss.stride_bytes = static_cast<uint32_t>(cmd.inline_args[3] & 0xFFFFFFFFu); ss.format = spf; ss.sample_count = 1u;
                ss.tiled = (src_layout == NM_LAYOUT_TILED_6_3) ? 1u : 0u;
                ds.bo = &dbo; ds.width = w; ds.height = h; ds.stride_bytes = static_cast<uint32_t>(cmd.inline_args[3] >> 32u); ds.format = dpf; ds.sample_count = 1u;
                ds.tiled = (dst_layout == NM_LAYOUT_TILED_6_3) ? 1u : 0u;
                nmv2_rect_t r{0u, 0u, w, h};
                const nmv2_status_t st = nmv2_pm4_emit_blit_2d_surfaces(&ctx.stream, &ss, &r, &ds, &r, false);
                if (st != NMV2_OK) return fail_at(map_nmv2_status(st), __FILE__, __LINE__, ci, cmd.opcode, "copy_tex");
                ctx.ccu_or_a2d_dirty = true;
                ctx.a2d_uche_sync_needed = true;
                ctx.has_gpu_writes = true;
                ctx.in_compute_mode = false;
                reset_barrier_satisfied(ctx);
                break;
            }
            case NM_CMD_BLIT_COPY_BUFFER_TO_TEXTURE:
            case NM_CMD_BLIT_COPY_TEXTURE_TO_BUFFER: {
                if (ctx.sysmem_end_flush_deferred) {
                    const NmEmitStatus dfst = flush_deferred_sysmem_if_needed(ctx);
                    if (dfst != NM_EMIT_OK) return fail_at(dfst, __FILE__, __LINE__, ci, cmd.opcode, "defer sysmem flush");
                }
                ctx.cur_seg_flags |= NM_IB_SEG_CONTAINS_BLIT;
                if (cmd.payload_bytes < sizeof(NmBufferTextureCopyPayload)) {
                    return fail_at(NM_EMIT_ERR_INVALID_ARGUMENT, __FILE__, __LINE__, ci, cmd.opcode, "short b2t");
                }
                NmBufferTextureCopyPayload cp{};
                std::memcpy(&cp, payload_base + cmd.payload_offset, sizeof(cp));
                if (cp.tex_layout == NM_LAYOUT_UBWC_4) {
                    return fail_at(NM_EMIT_ERR_UNSUPPORTED_FEATURE, __FILE__, __LINE__, ci, cmd.opcode, "b2t UBWC");
                }
                nmv2_pixel_format_t pf{};
                uint32_t b2t_bw = 1u, b2t_bh = 1u, b2t_block_bytes = 0u;
                if (!map_nm_to_nmv2_pixel_format(cp.pixel_format, &pf)) {
                    if (!resolve_b2t_copy_format(cp.pixel_format, &pf, &b2t_bw, &b2t_bh, &b2t_block_bytes)) {
                        return fail_at(NM_EMIT_ERR_UNSUPPORTED_FEATURE, __FILE__, __LINE__, ci, cmd.opcode, "b2t fmt");
                    }
                }
                if (pf == NMV2_FMT_DEPTH16_UNORM) pf = NMV2_FMT_R16_UINT;
                else if (pf == NMV2_FMT_DEPTH32_FLOAT) pf = NMV2_FMT_R32_UINT;
                else if (pf == NMV2_FMT_STENCIL8) pf = NMV2_FMT_R8_UINT;
                if ((cp.origin_x % b2t_bw) != 0u || (cp.origin_y % b2t_bh) != 0u) {
                    return fail_at(NM_EMIT_ERR_INVALID_ALIGNMENT, __FILE__, __LINE__, ci, cmd.opcode, "b2t block origin");
                }
                const uint32_t tx_origin_x = cp.origin_x / b2t_bw;
                const uint32_t tx_origin_y = cp.origin_y / b2t_bh;
                const uint32_t tx_copy_w = (cp.copy_width + b2t_bw - 1u) / b2t_bw;
                const uint32_t tx_copy_h = (cp.copy_height + b2t_bh - 1u) / b2t_bh;
                const uint32_t tx_tex_w = (cp.tex_width + b2t_bw - 1u) / b2t_bw;
                const uint32_t tx_tex_h = (cp.tex_height + b2t_bh - 1u) / b2t_bh;
                nmv2_a830_format_info_t finfo{};
                if (nmv2_a830_map_pixel_format(pf, &finfo) != NMV2_OK || finfo.bpp == 0u) {
                    return fail_at(NM_EMIT_ERR_UNSUPPORTED_FEATURE, __FILE__, __LINE__, ci, cmd.opcode, "b2t finfo");
                }
                const bool a2d_aligned =
                    ((cp.buf_va & 63ULL) == 0ULL) &&
                    ((cp.tex_va & 63ULL) == 0ULL) &&
                    ((cp.buf_bytes_per_row & 63u) == 0u) &&
                    ((cp.tex_bytes_per_row & 63u) == 0u);
                const uint64_t cpp64 = static_cast<uint64_t>(finfo.bpp);
                const bool tex_64b_aligned =
                    ((cp.tex_va | static_cast<uint64_t>(cp.tex_bytes_per_row)) & 63ULL) == 0ULL;
                const bool buf_pixel_aligned =
                    (cpp64 > 0ULL) && ((cpp64 & (cpp64 - 1ULL)) == 0ULL) &&
                    (((cp.buf_va | static_cast<uint64_t>(cp.buf_bytes_per_row)) & (cpp64 - 1ULL)) == 0ULL);
                if (!a2d_aligned &&
                    (cp.tex_layout == NM_LAYOUT_TILED_6_3 ||
                     (cp.tex_layout == NM_LAYOUT_LINEAR && tex_64b_aligned && buf_pixel_aligned))) {
                    if (!tex_64b_aligned) {
                        return fail_at(NM_EMIT_ERR_INVALID_ALIGNMENT, __FILE__, __LINE__, ci, cmd.opcode, "b2t t63 tex align");
                    }
                    const NmEmitStatus ust = flush_uche_before_a2d(ctx);
                    if (ust != NM_EMIT_OK) return fail_at(ust, __FILE__, __LINE__, ci, cmd.opcode, "b2t row uche sync");
                    const uint32_t is_tiled = (cp.tex_layout == NM_LAYOUT_TILED_6_3) ? 1u : 0u;
                    for (uint32_t row = 0u; row < tx_copy_h; ++row) {
                        const uint64_t row_va = cp.buf_va + static_cast<uint64_t>(row) * static_cast<uint64_t>(cp.buf_bytes_per_row);
                        if ((row_va & (cpp64 - 1ULL)) != 0ULL) {
                            return fail_at(NM_EMIT_ERR_INVALID_ALIGNMENT, __FILE__, __LINE__, ci, cmd.opcode, "b2t row va align");
                        }
                        if (ensure_room_or_split(ctx, 112u, 2u) != NM_EMIT_OK) {
                            return fail_at(NM_EMIT_ERR_OUT_OF_CAPACITY, __FILE__, __LINE__, ci, cmd.opcode, "b2t row budget");
                        }
                        const uint64_t aligned_va = row_va & ~63ULL;
                        const uint32_t src_x = static_cast<uint32_t>((row_va & 63ULL) / cpp64);
                        const uint32_t buf_pitch = static_cast<uint32_t>(
                            (((static_cast<uint64_t>(src_x + tx_copy_w) * cpp64) + 63ULL) & ~63ULL));
                        nmv2_bo_t rbbo{}, rtbo{};
                        rbbo.handle = 1ULL; rbbo.iova = aligned_va;
                        rtbo.handle = 2ULL; rtbo.iova = cp.tex_va;
                        nmv2_surface_desc_t rbs{}, rts{};
                        rbs.bo = &rbbo; rbs.width = src_x + tx_copy_w; rbs.height = 1u; rbs.stride_bytes = buf_pitch; rbs.format = pf; rbs.sample_count = 1u;
                        rts.bo = &rtbo; rts.width = tx_tex_w; rts.height = tx_tex_h; rts.stride_bytes = cp.tex_bytes_per_row; rts.format = pf; rts.sample_count = 1u; rts.tiled = is_tiled;
                        nmv2_rect_t rbr{src_x, 0u, tx_copy_w, 1u};
                        nmv2_rect_t rtr{tx_origin_x, tx_origin_y + row, tx_copy_w, 1u};
                        /* G-P0-3: Hoist post-blit WFI/cache sync out of the per-row loop to the final row! */
                        const bool is_last_row = (row + 1u == tx_copy_h);
                        const nmv2_status_t rst2 = (cmd.opcode == NM_CMD_BLIT_COPY_BUFFER_TO_TEXTURE)
                            ? nmv2_pm4_emit_blit_2d_surfaces_ex(&ctx.stream, &rbs, &rbr, &rts, &rtr, false, is_last_row)
                            : nmv2_pm4_emit_blit_2d_surfaces_ex(&ctx.stream, &rts, &rtr, &rbs, &rbr, false, is_last_row);
                        if (rst2 != NMV2_OK) return fail_at(map_nmv2_status(rst2), __FILE__, __LINE__, ci, cmd.opcode, "b2t row blit");
                    }
                    ctx.ccu_or_a2d_dirty = true;
                    ctx.a2d_uche_sync_needed = true;
                    ctx.has_gpu_writes = true;
                    ctx.in_compute_mode = false;
                    reset_barrier_satisfied(ctx);
                    break;
                }
                if (!a2d_aligned && cp.tex_layout == NM_LAYOUT_LINEAR) {
                    const uint64_t row_bytes = static_cast<uint64_t>(tx_copy_w) * finfo.bpp;
                    const uint64_t tex_x_off = static_cast<uint64_t>(tx_origin_x) * finfo.bpp;
                    if (((row_bytes | cp.buf_va | cp.tex_va | tex_x_off | cp.buf_bytes_per_row | cp.tex_bytes_per_row) & 3ULL) != 0ULL) {
                        return fail_at(NM_EMIT_ERR_INVALID_ALIGNMENT, __FILE__, __LINE__, ci, cmd.opcode, "b2t row align");
                    }
                    for (uint32_t row = 0u; row < tx_copy_h; ++row) {
                        const uint64_t b_row = cp.buf_va + static_cast<uint64_t>(row) * cp.buf_bytes_per_row;
                        const uint64_t t_row = cp.tex_va + static_cast<uint64_t>(tx_origin_y + row) * cp.tex_bytes_per_row + tex_x_off;
                        const NmEmitStatus rst = (cmd.opcode == NM_CMD_BLIT_COPY_BUFFER_TO_TEXTURE)
                            ? emit_mem_copy_ctx(ctx, b_row, t_row, row_bytes)
                            : emit_mem_copy_ctx(ctx, t_row, b_row, row_bytes);
                        if (rst != NM_EMIT_OK) return fail_at(rst, __FILE__, __LINE__, ci, cmd.opcode, "b2t linear row");
                    }
                    reset_barrier_satisfied(ctx);
                    break;
                }
                {
                    const NmEmitStatus ust = flush_uche_before_a2d(ctx);
                    if (ust != NM_EMIT_OK) return fail_at(ust, __FILE__, __LINE__, ci, cmd.opcode, "b2t uche sync");
                }
                if (ensure_room_or_split(ctx, 112u, 2u) != NM_EMIT_OK) {
                    return fail_at(NM_EMIT_ERR_OUT_OF_CAPACITY, __FILE__, __LINE__, ci, cmd.opcode, "b2t budget");
                }
                nmv2_bo_t bbo{}, tbo{};
                bbo.handle = 1ULL; bbo.iova = cp.buf_va;
                tbo.handle = 2ULL; tbo.iova = cp.tex_va;
                nmv2_surface_desc_t bs{}, ts{};
                bs.bo = &bbo; bs.width = tx_copy_w; bs.height = tx_copy_h; bs.stride_bytes = cp.buf_bytes_per_row; bs.format = pf; bs.sample_count = 1u;
                ts.bo = &tbo; ts.width = tx_tex_w; ts.height = tx_tex_h; ts.stride_bytes = cp.tex_bytes_per_row; ts.format = pf; ts.sample_count = 1u; ts.tiled = (cp.tex_layout == NM_LAYOUT_TILED_6_3) ? 1u : 0u;
                nmv2_rect_t br{0u, 0u, tx_copy_w, tx_copy_h};
                nmv2_rect_t tr{tx_origin_x, tx_origin_y, tx_copy_w, tx_copy_h};
                const nmv2_status_t st = (cmd.opcode == NM_CMD_BLIT_COPY_BUFFER_TO_TEXTURE)
                    ? nmv2_pm4_emit_blit_2d_surfaces(&ctx.stream, &bs, &br, &ts, &tr, false)
                    : nmv2_pm4_emit_blit_2d_surfaces(&ctx.stream, &ts, &tr, &bs, &br, false);
                if (st != NMV2_OK) return fail_at(map_nmv2_status(st), __FILE__, __LINE__, ci, cmd.opcode, "b2t/t2b");
                ctx.ccu_or_a2d_dirty = true;
                ctx.a2d_uche_sync_needed = true;
                ctx.has_gpu_writes = true;
                ctx.in_compute_mode = false;
                reset_barrier_satisfied(ctx);
                break;
            }
            case NM_CMD_BLIT_GENERATE_MIPMAPS: {
                if (ctx.sysmem_end_flush_deferred) {
                    const NmEmitStatus dfst = flush_deferred_sysmem_if_needed(ctx);
                    if (dfst != NM_EMIT_OK) return fail_at(dfst, __FILE__, __LINE__, ci, cmd.opcode, "defer sysmem flush");
                }
                ctx.cur_seg_flags |= NM_IB_SEG_CONTAINS_BLIT;
                if (cmd.payload_bytes < sizeof(NmMipmapGenPayload)) {
                    return fail_at(NM_EMIT_ERR_INVALID_ARGUMENT, __FILE__, __LINE__, ci, cmd.opcode, "short mip");
                }
                NmMipmapGenPayload mp{};
                std::memcpy(&mp, payload_base + cmd.payload_offset, sizeof(mp));
                if (mp.layout != NM_LAYOUT_LINEAR || mp.mip_levels < 2u || mp.mip_levels > NM_A740_MAX_MIP_LEVELS) {
                    return fail_at(NM_EMIT_ERR_UNSUPPORTED_FEATURE, __FILE__, __LINE__, ci, cmd.opcode, "mipgen layout");
                }
                nmv2_pixel_format_t pf{};
                if (!map_nm_to_nmv2_pixel_format(mp.pixel_format, &pf)) {
                    return fail_at(NM_EMIT_ERR_UNSUPPORTED_FEATURE, __FILE__, __LINE__, ci, cmd.opcode, "mipgen fmt");
                }
                NmA830LinearMipLayout ml{};
                const NmEmitStatus lst = nm_a830_compute_linear_mip_layout_ex(
                    mp.width0, mp.height0, mp.pixel_format, mp.mip_levels,
                    mp.array_layers ? mp.array_layers : 1u, mp.pitch0, &ml);
                if (lst != NM_EMIT_OK) return fail_at(lst, __FILE__, __LINE__, ci, cmd.opcode, "mipgen layout calc");
                {
                    const NmEmitStatus ust = flush_uche_before_a2d(ctx);
                    if (ust != NM_EMIT_OK) return fail_at(ust, __FILE__, __LINE__, ci, cmd.opcode, "mipgen uche sync");
                }
                const uint32_t layers = mp.array_layers ? mp.array_layers : 1u;
                const uint64_t layer_stride = mp.layer_size_bytes ? mp.layer_size_bytes : ml.layer_size_bytes;
                for (uint32_t layer = 0u; layer < layers; ++layer) {
                    uint32_t sw = mp.width0;
                    uint32_t sh = mp.height0;
                    for (uint32_t lvl = 0u; lvl + 1u < mp.mip_levels; ++lvl) {
                        const uint32_t dw = (sw > 1u) ? (sw >> 1u) : 1u;
                        const uint32_t dh = (sh > 1u) ? (sh >> 1u) : 1u;
                        if (ensure_room_or_split(ctx, 128u, 1u) != NM_EMIT_OK) {
                            return fail_at(NM_EMIT_ERR_OUT_OF_CAPACITY, __FILE__, __LINE__, ci, cmd.opcode, "mipgen budget");
                        }
                        nmv2_bo_t sbo{}, dbo{};
                        sbo.handle = 1ULL; sbo.iova = mp.base_va + layer * layer_stride + ml.level_offset[lvl];
                        dbo.handle = 2ULL; dbo.iova = mp.base_va + layer * layer_stride + ml.level_offset[lvl + 1u];
                        nmv2_surface_desc_t ss{}, ds{};
                        ss.bo = &sbo; ss.width = sw; ss.height = sh; ss.stride_bytes = ml.level_pitch[lvl]; ss.format = pf; ss.sample_count = 1u;
                        ds.bo = &dbo; ds.width = dw; ds.height = dh; ds.stride_bytes = ml.level_pitch[lvl + 1u]; ds.format = pf; ds.sample_count = 1u;
                        nmv2_rect_t sr{0u, 0u, sw, sh};
                        nmv2_rect_t dr{0u, 0u, dw, dh};
                        const nmv2_status_t bst = nmv2_pm4_emit_blit_2d_surfaces(&ctx.stream, &ss, &sr, &ds, &dr, true);
                        if (bst != NMV2_OK) return fail_at(map_nmv2_status(bst), __FILE__, __LINE__, ci, cmd.opcode, "mipgen blit");
                        const nmv2_status_t bar_st = nmv2_pm4_emit_gmem_sysmem_barrier(&ctx.stream, false, true, false, true);
                        if (bar_st != NMV2_OK) return fail_at(map_nmv2_status(bar_st), __FILE__, __LINE__, ci, cmd.opcode, "mipgen barrier");
                        sw = dw;
                        sh = dh;
                    }
                }
                ctx.ccu_or_a2d_dirty = true;
                ctx.a2d_uche_sync_needed = true;
                ctx.has_gpu_writes = true;
                ctx.in_compute_mode = false;
                reset_barrier_satisfied(ctx);
                break;
            }
            case NM_CMD_BARRIER: {
                const bool flush = (cmd.flags & NM_CMD_FLAG_REQUIRES_CACHE_FLUSH) != 0u;
                const bool inv = (cmd.flags & NM_CMD_FLAG_REQUIRES_CACHE_INVALIDATE) != 0u;
                const uint64_t src_s = cmd.inline_args[0];
                const uint64_t dst_s = cmd.inline_args[1];
                const uint32_t res_hints = static_cast<uint32_t>(cmd.inline_args[2] & 0xFFFFFFFFu);
                static const bool sDisableFastSync = []() {
                    const char *e = std::getenv("NM_V2_A830_DISABLE_FAST_SYNC");
                    return e && e[0] != '\0' && e[0] != '0';
                }();
                static const bool sDisableCoalesce = []() {
                    const char *e = std::getenv("NM_V2_A830_DISABLE_BARRIER_COALESCE");
                    return e && e[0] != '\0' && e[0] != '0';
                }();

                /* Stage B.3 (WS barrier coalesce B3 adapted for A830 Gen8):
                 * 1. Pure SYSMEM RB->RB auto-hazard (pass_id == 0, COLOR/DEPTH -> COLOR/DEPTH):
                 *    Coherent in on-chip CCU; emit 0 packets (keep dirty flags for segment end).
                 * 2. Pure SYSMEM RB->TPL1/UCHE auto-hazard (COLOR/DEPTH -> VERTEX/FRAGMENT/COMPUTE):
                 *    Use lightweight hot-CCU nmv2_pm4_emit_rb_to_tpl1_barrier (0 CCU_INVALIDATE,
                 *    0 redundant GMEM/VPC reloads), and coalesce to 0 packets if already satisfied.
                 */
                if (!sDisableCoalesce && cmd.pass_id == 0u && src_s != 0ULL && dst_s != 0ULL) {
                    constexpr uint64_t kRbSrc = static_cast<uint64_t>(NM_STAGE_COLOR_OUTPUT | NM_STAGE_DEPTH_STENCIL);
                    constexpr uint64_t kRbDst = static_cast<uint64_t>(NM_STAGE_COLOR_OUTPUT | NM_STAGE_DEPTH_STENCIL);
                    constexpr uint64_t kGfxDst = static_cast<uint64_t>(
                        NM_STAGE_VERTEX | NM_STAGE_FRAGMENT | NM_STAGE_COLOR_OUTPUT |
                        NM_STAGE_DEPTH_STENCIL | NM_STAGE_COMPUTE);
                    if ((src_s & ~kRbSrc) == 0ULL) {
                        if ((dst_s & ~kRbDst) == 0ULL &&
                            !ctx.ccu_or_a2d_dirty && !ctx.has_gpu_writes && !inv) {
                            break;
                        }
                        if ((dst_s & ~kGfxDst) == 0ULL) {
                            const bool clean_d = ((src_s & NM_STAGE_DEPTH_STENCIL) != 0ULL) || ctx.ccu_depth_dirty;
                            if (ctx.barrier_ccu_cleaned && ctx.barrier_uche_invalidated && ctx.barrier_cche_invalidated && ctx.barrier_wfi_done && !clean_d) {
                                break;
                            }
                            ctx.cur_seg_flags |= NM_IB_SEG_HAS_POST_BARRIER;
                            if (ensure_room_or_split(ctx, 24u, 0u) != NM_EMIT_OK) {
                                return fail_at(NM_EMIT_ERR_OUT_OF_CAPACITY, __FILE__, __LINE__, ci, cmd.opcode, "rb2tpl1 budget");
                            }
                            const bool need_ccu_c = !ctx.barrier_ccu_cleaned || ctx.ccu_or_a2d_dirty;
                            const bool need_uche_c = !ctx.barrier_uche_cleaned || ctx.cs_uche_dirty || need_ccu_c;
                            const nmv2_status_t st = nmv2_pm4_emit_rb_to_tpl1_barrier(
                                &ctx.stream, need_ccu_c, clean_d, need_uche_c, true);
                            if (st != NMV2_OK) return fail_at(map_nmv2_status(st), __FILE__, __LINE__, ci, cmd.opcode, "rb2tpl1");
                            ctx.ccu_or_a2d_dirty = false;
                            ctx.a2d_uche_sync_needed = false;
                            ctx.ccu_depth_dirty = false;
                            ctx.cs_uche_dirty = false;
                            ctx.barrier_ccu_cleaned = true;
                            ctx.barrier_uche_cleaned = true;
                            ctx.barrier_uche_invalidated = true;
                            ctx.barrier_cche_invalidated = true;
                            ctx.barrier_wfi_done = true;
                            ctx.sysmem_end_flush_deferred = false;
                            break;
                        }
                    }
                }

                const bool effective_inv = inv || ctx.has_gpu_writes || ctx.ccu_or_a2d_dirty;
                /* Coalesce back-to-back redundant barriers when cache state is already satisfied. */
                if (!sDisableCoalesce &&
                    !ctx.ccu_or_a2d_dirty && !ctx.has_gpu_writes && ctx.barrier_wfi_done &&
                    (!flush || ctx.barrier_uche_cleaned) &&
                    (!effective_inv || (ctx.barrier_uche_invalidated && ctx.barrier_cche_invalidated))) {
                    break;
                }

                ctx.cur_seg_flags |= NM_IB_SEG_HAS_POST_BARRIER;
                if (ensure_room_or_split(ctx, 32u, 0u) != NM_EMIT_OK) {
                    return fail_at(NM_EMIT_ERR_OUT_OF_CAPACITY, __FILE__, __LINE__, ci, cmd.opcode, "barrier budget");
                }
                /* Stage B.3 Full A830 FastSync (matches pm4-a740/src/ib_writer.cpp:1127-1186):
                 * On Adreno 830 (UBWC OFF), SP buffer writes (stg) AND SP storage-image writes
                 * (stib) share the coherent 3 MiB L2 UCHE with SP buffer reads (ldg) AND TP
                 * texture reads (sam/isam). SP->SP hazards (including res_hints & 1u storage
                 * image -> texture, & 4u buffers, & 8u heaps, and untyped SP->SP res_hints==0)
                 * require ONLY CP_WAIT_FOR_IDLE strictly followed by CP_CCHE_INVALIDATE (0x3A) —
                 * ZERO CCU flush, ZERO EV_CACHE_CLEAN (DRAM writeback), and ZERO EV_CACHE_INVALIDATE7
                 * (3 MiB UCHE wipe)! Preserves cs_uche_dirty/ccu_or_a2d_dirty for segment end.
                 */
                constexpr uint64_t kSpUcheStages = static_cast<uint64_t>(
                    NM_STAGE_COMPUTE | NM_STAGE_VERTEX | NM_STAGE_FRAGMENT);
                const bool sp_stages =
                    (src_s != 0ULL && ((src_s & ~kSpUcheStages) == 0ULL)) &&
                    (dst_s != 0ULL && ((dst_s & ~kSpUcheStages) == 0ULL));
                const bool is_explicit_untracked = (res_hints & 32u) != 0u;
                const bool ccu_ok_for_sp =
                    !ctx.ccu_or_a2d_dirty || (!is_explicit_untracked && !ctx.cp_mem_write_dirty);
                const bool legacy_pure_buf =
                    (src_s == 0ULL && dst_s == 0ULL) &&
                    !ctx.ccu_or_a2d_dirty && !ctx.cp_mem_write_dirty &&
                    ((res_hints & 4u) != 0u) && ((res_hints & 3u) == 0u) && ((res_hints & 16u) == 0u);
                const bool pure_uche_sp =
                    !sDisableFastSync &&
                    !ctx.cp_mem_write_dirty &&
                    ((res_hints & 16u) == 0u) &&
                    ((res_hints & 2u) == 0u) &&
                    (legacy_pure_buf ||
                     (sp_stages &&
                      ((((res_hints & 1u) == 0u) && ((res_hints & 4u) != 0u)) ||
                       (ccu_ok_for_sp && (((res_hints & (1u | 8u)) != 0u) || (res_hints == 0u))))));
                const bool indirect_clean_only =
                    !sDisableFastSync &&
                    !ctx.ccu_or_a2d_dirty && !ctx.cp_mem_write_dirty &&
                    ((res_hints & 16u) != 0u);
                if (pure_uche_sp) {
                    if (!sDisableCoalesce && !ctx.has_gpu_writes && !ctx.cs_uche_dirty &&
                        ctx.barrier_wfi_done && ctx.barrier_uche_invalidated && ctx.barrier_cche_invalidated) {
                        break;
                    }
                    /* fix14 §2 A4 -> fix15a 变更1: a pure SP (UAV / buffer) -> SP (UCHE) hazard needs
                     * the UCHE L2 clean + invalidate plus `CP_WAIT_MEM_WRITES`, and - fix15a ruling -
                     * still the whole-GPU `CP_WAIT_FOR_IDLE` by default (fix13 parity). Only
                     * `NM_V2_A830_BARRIER_DROP_WFI=1` omits it again; KEEP always overrides it. */
                    const bool keepWfi = barrier_wfi_kept();
                    const uint32_t ev_clean = nmv2_a8xx_cp_event_write7(NMV2_EV_CACHE_CLEAN);
                    nmv2_status_t st = nmv2_pm4_emit_pkt7(&ctx.stream, NMV2_CP_EVENT_WRITE7, &ev_clean, 1u);
                    if (st != NMV2_OK) return fail_at(map_nmv2_status(st), __FILE__, __LINE__, ci, cmd.opcode, "sp bar clean");
                    const uint32_t ev_inv = nmv2_a8xx_cp_event_write7(NMV2_EV_CACHE_INVALIDATE7);
                    st = nmv2_pm4_emit_pkt7(&ctx.stream, NMV2_CP_EVENT_WRITE7, &ev_inv, 1u);
                    if (st != NMV2_OK) return fail_at(map_nmv2_status(st), __FILE__, __LINE__, ci, cmd.opcode, "sp bar inv");
                    st = nmv2_pm4_emit_pkt7(&ctx.stream, NMV2_CP_WAIT_MEM_WRITES, nullptr, 0u);
                    if (st != NMV2_OK) return fail_at(map_nmv2_status(st), __FILE__, __LINE__, ci, cmd.opcode, "sp bar wmw");
                    if (keepWfi) {
                        st = nmv2_pm4_emit_pkt7(&ctx.stream, NMV2_CP_WAIT_FOR_IDLE, nullptr, 0u);
                        if (st != NMV2_OK) return fail_at(map_nmv2_status(st), __FILE__, __LINE__, ci, cmd.opcode, "sp bar wfi");
                    }
                    ctx.cs_uche_dirty = false;
                    ctx.has_gpu_writes = false;
                    ctx.barrier_uche_cleaned = true;
                    ctx.barrier_uche_invalidated = true;
                    ctx.barrier_cche_invalidated = true;
                    /* The CP pipeline was not drained, so never claim a full drain to the
                     * coalescer; only the UCHE side is known-clean now. */
                    ctx.barrier_wfi_done = keepWfi;
                    ctx.sysmem_end_flush_deferred = false;
                } else if (indirect_clean_only) {
                    /* CP PFP reads indirect dispatch/draw args outside UCHE: push dirty UCHE lines
                     * to DRAM/SLC without wiping the 3 MiB UCHE L2 (no EV_CACHE_INVALIDATE7!). */
                    nmv2_status_t st = nmv2_pm4_emit_pkt7(&ctx.stream, NMV2_CP_WAIT_FOR_IDLE, nullptr, 0u);
                    if (st != NMV2_OK) return fail_at(map_nmv2_status(st), __FILE__, __LINE__, ci, cmd.opcode, "ind bar wfi");
                    if (flush || ctx.cs_uche_dirty) {
                        const uint32_t ev_clean = nmv2_a8xx_cp_event_write7(NMV2_EV_CACHE_CLEAN);
                        st = nmv2_pm4_emit_pkt7(&ctx.stream, NMV2_CP_EVENT_WRITE7, &ev_clean, 1u);
                        if (st != NMV2_OK) return fail_at(map_nmv2_status(st), __FILE__, __LINE__, ci, cmd.opcode, "ind bar clean");
                        ctx.cs_uche_dirty = false;
                        ctx.barrier_uche_cleaned = true;
                    }
                    st = nmv2_pm4_emit_pkt7(&ctx.stream, NMV2_CP_WAIT_MEM_WRITES, nullptr, 0u);
                    if (st != NMV2_OK) return fail_at(map_nmv2_status(st), __FILE__, __LINE__, ci, cmd.opcode, "ind bar wmw");
                    st = nmv2_pm4_emit_pkt7(&ctx.stream, NMV2_CP_WAIT_FOR_ME, nullptr, 0u);
                    if (st != NMV2_OK) return fail_at(map_nmv2_status(st), __FILE__, __LINE__, ci, cmd.opcode, "ind bar wfme");
                    ctx.barrier_wfi_done = true;
                } else {
                    /* CRITICAL A830 invariant: NEVER emit EV_CACHE_INVALIDATE7 without preceding
                     * EV_CACHE_CLEAN while UCHE holds dirty writes (would discard uncommitted lines).
                     */
                    const bool need_clean = flush || ctx.cs_uche_dirty || effective_inv;
                    const bool need_ccu = ctx.ccu_or_a2d_dirty || ((res_hints & 1u) != 0u && flush);
                    if (need_ccu) {
                        /* Use lightweight hot-CCU barrier unless explicit invalidate is requested without graphics hints. */
                        const bool need_full_ccu_inv = ((res_hints & 16u) != 0u) || ((src_s | dst_s) & NM_STAGE_HOST) != 0ULL;
                        nmv2_status_t st;
                        if (need_full_ccu_inv) {
                            st = nmv2_pm4_emit_gmem_sysmem_barrier(
                                &ctx.stream, false, true, true, need_clean || effective_inv);
                        } else {
                            st = nmv2_pm4_emit_rb_to_tpl1_barrier(
                                &ctx.stream, true, ctx.ccu_depth_dirty || ((src_s & NM_STAGE_DEPTH_STENCIL) != 0ULL),
                                need_clean || effective_inv, effective_inv);
                        }
                        if (st != NMV2_OK) return fail_at(map_nmv2_status(st), __FILE__, __LINE__, ci, cmd.opcode, "barrier ccu");
                        ctx.ccu_or_a2d_dirty = false;
                        ctx.a2d_uche_sync_needed = false;
                        ctx.ccu_depth_dirty = false;
                        ctx.cs_uche_dirty = false;
                        if (effective_inv || need_full_ccu_inv) ctx.cp_mem_write_dirty = false;
                        ctx.barrier_ccu_cleaned = true;
                        ctx.has_gpu_writes = false;
                        ctx.barrier_uche_cleaned = true;
                        ctx.barrier_uche_invalidated = effective_inv || need_full_ccu_inv; ctx.barrier_cche_invalidated = effective_inv || need_full_ccu_inv;
                        ctx.barrier_wfi_done = true;
                        if (effective_inv || need_full_ccu_inv) {
                            ctx.sysmem_end_flush_deferred = false;
                        }
                    } else {
                        nmv2_status_t st = nmv2_pm4_emit_pkt7(&ctx.stream, NMV2_CP_WAIT_FOR_IDLE, nullptr, 0u);
                        if (st != NMV2_OK) return fail_at(map_nmv2_status(st), __FILE__, __LINE__, ci, cmd.opcode, "bar wfi");
                        if (need_clean) {
                            const uint32_t ev_clean = nmv2_a8xx_cp_event_write7(NMV2_EV_CACHE_CLEAN);
                            st = nmv2_pm4_emit_pkt7(&ctx.stream, NMV2_CP_EVENT_WRITE7, &ev_clean, 1u);
                            if (st != NMV2_OK) return fail_at(map_nmv2_status(st), __FILE__, __LINE__, ci, cmd.opcode, "bar clean");
                        }
                        if (effective_inv) {
                            const uint32_t ev_inv = nmv2_a8xx_cp_event_write7(NMV2_EV_CACHE_INVALIDATE7);
                            st = nmv2_pm4_emit_pkt7(&ctx.stream, NMV2_CP_EVENT_WRITE7, &ev_inv, 1u);
                            if (st != NMV2_OK) return fail_at(map_nmv2_status(st), __FILE__, __LINE__, ci, cmd.opcode, "bar inv");
                            ctx.cp_mem_write_dirty = false;
                        }
                        st = nmv2_pm4_emit_pkt7(&ctx.stream, NMV2_CP_WAIT_MEM_WRITES, nullptr, 0u);
                        if (st != NMV2_OK) return fail_at(map_nmv2_status(st), __FILE__, __LINE__, ci, cmd.opcode, "bar wmw");
                        st = nmv2_pm4_emit_pkt7(&ctx.stream, NMV2_CP_WAIT_FOR_IDLE, nullptr, 0u);
                        if (st != NMV2_OK) return fail_at(map_nmv2_status(st), __FILE__, __LINE__, ci, cmd.opcode, "bar wfi2");
                        ctx.cs_uche_dirty = false;
                        ctx.has_gpu_writes = false;
                        ctx.barrier_uche_cleaned = ctx.barrier_uche_cleaned || need_clean;
                        ctx.barrier_uche_invalidated = ctx.barrier_uche_invalidated || effective_inv; ctx.barrier_cche_invalidated = ctx.barrier_cche_invalidated || effective_inv;
                        ctx.barrier_wfi_done = true;
                        if (need_clean && effective_inv) {
                            ctx.sysmem_end_flush_deferred = false;
                        }
                    }
                }
                break;
            }
            case NM_CMD_WRITE_TIMESTAMP: {
                const uint64_t dst_va = cmd.inline_args[0];
                if (dst_va == 0ULL || (dst_va & 7ULL) != 0ULL) {
                    return fail_at(NM_EMIT_ERR_INVALID_ALIGNMENT, __FILE__, __LINE__, ci, cmd.opcode, "ts align");
                }
                if (ensure_room_or_split(ctx, 16u, 1u) != NM_EMIT_OK) {
                    return fail_at(NM_EMIT_ERR_OUT_OF_CAPACITY, __FILE__, __LINE__, ci, cmd.opcode, "ts budget");
                }
                const uint32_t pkt[3] = {
                    (PM4_A830_REG_CP_ALWAYS_ON_COUNTER & 0x3FFFFu) | (1u << 30u), /* 64-bit reg->mem */
                    static_cast<uint32_t>(dst_va & 0xFFFFFFFFULL),
                    static_cast<uint32_t>(dst_va >> 32u)
                };
                const nmv2_status_t st = nmv2_pm4_emit_pkt7(&ctx.stream, PM4_A830_PKT_CP_REG_TO_MEM, pkt, 3u);
                if (st != NMV2_OK) return fail_at(map_nmv2_status(st), __FILE__, __LINE__, ci, cmd.opcode, "timestamp");
                break;
            }
            case NM_CMD_SIGNAL_FENCE:
            case NM_CMD_WAIT_FENCE:
            case NM_CMD_PRESENT_SCANOUT: {
                if (ensure_room_or_split(ctx, 32u, 1u) != NM_EMIT_OK) {
                    return fail_at(NM_EMIT_ERR_OUT_OF_CAPACITY, __FILE__, __LINE__, ci, cmd.opcode, "fence/present budget");
                }
                ctx.cur_seg_flags |= NM_IB_SEG_HAS_POST_BARRIER;
                ctx.in_compute_mode = false;
                ctx.a2d_uche_sync_needed = false;
                const nmv2_status_t st = nmv2_pm4_emit_gmem_sysmem_barrier(
                    &ctx.stream, false, true, true, true);
                if (st != NMV2_OK) return fail_at(map_nmv2_status(st), __FILE__, __LINE__, ci, cmd.opcode, "fence/present");
                if (cmd.opcode == NM_CMD_SIGNAL_FENCE && cmd.inline_args[0] != 0ULL) {
                    const uint64_t ev_va = cmd.inline_args[0];
                    const uint64_t ev_val = cmd.inline_args[1];
                    const uint32_t mw[4] = {
                        static_cast<uint32_t>(ev_va & 0xFFFFFFFFULL),
                        static_cast<uint32_t>(ev_va >> 32u),
                        static_cast<uint32_t>(ev_val & 0xFFFFFFFFULL),
                        static_cast<uint32_t>(ev_val >> 32u),
                    };
                    const nmv2_status_t mst = nmv2_pm4_emit_pkt7(&ctx.stream, NMV2_CP_MEM_WRITE, mw, 4u);
                    if (mst != NMV2_OK) return fail_at(map_nmv2_status(mst), __FILE__, __LINE__, ci, cmd.opcode, "sig_mw");
                    const nmv2_status_t wst = nmv2_pm4_emit_pkt7(&ctx.stream, NMV2_CP_WAIT_MEM_WRITES, nullptr, 0u);
                    if (wst != NMV2_OK) return fail_at(map_nmv2_status(wst), __FILE__, __LINE__, ci, cmd.opcode, "sig_wmw");
                }
                break;
            }
            case NM_CMD_SET_GRAPHICS_CONSTANTS:
            case NM_CMD_SET_SHADER_UBO: {
                if (static_cast<uint32_t>(cmd.inline_args[0]) != 5u) {
                    return fail_at(NM_EMIT_ERR_INVALID_ARGUMENT, __FILE__, __LINE__, ci, cmd.opcode, "gfx outside pass");
                }
                ctx.cur_seg_flags |= NM_IB_SEG_CONTAINS_COMPUTE;
                const bool is_const = (cmd.opcode == NM_CMD_SET_GRAPHICS_CONSTANTS);
                const bool is_ind = is_const &&
                    (cmd.payload_bytes == 0u && cmd.inline_args[2] != 0ULL && cmd.inline_args[3] != 0ULL);
                const uint32_t need_dw = is_const
                    ? (is_ind ? 16u : (16u + ((cmd.payload_bytes + 15u) / 16u) * 4u))
                    : 16u;
                if (ensure_room_or_split_cs(need_dw, 1u, cmd) != NM_EMIT_OK) {
                    return fail_at(NM_EMIT_ERR_OUT_OF_CAPACITY, __FILE__, __LINE__, ci, cmd.opcode, "cs const budget");
                }
                if (cur_cs.valid) {
                    const NmEmitStatus fst = flush_cs_pipeline_and_pending();
                    if (fst != NM_EMIT_OK) {
                        return fail_at(fst, __FILE__, __LINE__, ci, cmd.opcode, "cs const flush");
                    }
                    const nmv2_status_t st = is_const
                        ? (is_ind
                            ? emit_load_state6_constants_indirect(
                                  &ctx.stream, 5u, static_cast<uint32_t>(cmd.inline_args[1]),
                                  cmd.inline_args[2], static_cast<uint32_t>(cmd.inline_args[3]))
                            : emit_load_state6_constants(
                                  &ctx.stream, 5u, static_cast<uint32_t>(cmd.inline_args[1]),
                                  payload_base + cmd.payload_offset, cmd.payload_bytes))
                        : emit_load_state6_ubo(&ctx.stream, 5u, static_cast<uint32_t>(cmd.inline_args[1]),
                                               cmd.inline_args[2], cmd.inline_args[3]);
                    if (st != NMV2_OK) return fail_at(map_nmv2_status(st), __FILE__, __LINE__, ci, cmd.opcode, "cs const/ubo");
                } else if (is_const) {
                    cur_cs.pending_consts.push_back({
                        static_cast<uint32_t>(cmd.inline_args[1]),
                        is_ind,
                        cmd.inline_args[2],
                        static_cast<uint32_t>(cmd.inline_args[3]),
                        cmd.payload_offset,
                        cmd.payload_bytes,
                    });
                } else {
                    cur_cs.pending_ubos.push_back({
                        static_cast<uint32_t>(cmd.inline_args[1]),
                        cmd.inline_args[2],
                        cmd.inline_args[3],
                    });
                }
                break;
            }
            default:
                return fail_at(NM_EMIT_ERR_INVALID_COMMAND_OPCODE, __FILE__, __LINE__, ci, cmd.opcode, "unknown opcode");
        }
    }

    if (!cur_cs.pending_bl.empty()) {
        const NmEmitStatus bl_st = flush_pending_bl_only();
        if (bl_st != NM_EMIT_OK) {
            return fail_at(bl_st, __FILE__, __LINE__, 0u, 0u, "final cs bl flush");
        }
    }

    if (ctx.sysmem_end_flush_deferred) {
        const NmEmitStatus dfst = flush_deferred_sysmem_if_needed(ctx);
        if (dfst != NM_EMIT_OK) {
            return fail_at(dfst, __FILE__, __LINE__, 0u, 0u, "final defer sysmem flush");
        }
    }

    const NmEmitStatus fl_st = flush_segment(ctx);
    if (fl_st != NM_EMIT_OK) {
        return fail_at(fl_st, __FILE__, __LINE__, 0u, 0u, "final flush/validate");
    }

    if (borrowed) {
        std::swap(t_borrowed_words, ctx.words);
        std::swap(t_borrowed_segs, ctx.segments);
        std::swap(t_borrowed_bos, ctx.bo_refs);
        std::swap(t_borrowed_relocs, ctx.relocs);
        std::swap(t_borrowed_fences, ctx.fences);
        std::swap(t_borrowed_ib2_words, ctx.ib2_words);
        std::swap(t_borrowed_ib2_patches, ctx.ib2_patches);
        t_borrowed_active = true;
        out_result->words = t_borrowed_words.empty() ? nullptr : t_borrowed_words.data();
        out_result->word_count = static_cast<uint32_t>(t_borrowed_words.size());
        out_result->segments = t_borrowed_segs.empty() ? nullptr : t_borrowed_segs.data();
        out_result->segment_count = static_cast<uint32_t>(t_borrowed_segs.size());
        out_result->bo_refs = t_borrowed_bos.empty() ? nullptr : t_borrowed_bos.data();
        out_result->bo_ref_count = static_cast<uint32_t>(t_borrowed_bos.size());
        out_result->relocs = t_borrowed_relocs.empty() ? nullptr : t_borrowed_relocs.data();
        out_result->reloc_count = static_cast<uint32_t>(t_borrowed_relocs.size());
        out_result->fences = t_borrowed_fences.empty() ? nullptr : t_borrowed_fences.data();
        out_result->fence_count = static_cast<uint32_t>(t_borrowed_fences.size());
        out_result->ib2_words = t_borrowed_ib2_words.empty() ? nullptr : t_borrowed_ib2_words.data();
        out_result->ib2_word_count = static_cast<uint32_t>(t_borrowed_ib2_words.size());
        out_result->ib2_patches = t_borrowed_ib2_patches.empty() ? nullptr : t_borrowed_ib2_patches.data();
        out_result->ib2_patch_count = static_cast<uint32_t>(t_borrowed_ib2_patches.size());
        return NM_EMIT_OK;
    }

    auto alloc_copy = [](const auto &vec, auto **out_ptr, uint32_t *out_cnt) -> bool {
        *out_cnt = static_cast<uint32_t>(vec.size());
        if (vec.empty()) {
            *out_ptr = nullptr;
            return true;
        }
        using Elem = typename std::decay<decltype(vec)>::type::value_type;
        void *mem = std::malloc(vec.size() * sizeof(Elem));
        if (!mem) return false;
        std::memcpy(mem, vec.data(), vec.size() * sizeof(Elem));
        *out_ptr = static_cast<Elem *>(mem);
        return true;
    };
    if (!alloc_copy(ctx.words, &out_result->words, &out_result->word_count) ||
        !alloc_copy(ctx.segments, &out_result->segments, &out_result->segment_count) ||
        !alloc_copy(ctx.bo_refs, &out_result->bo_refs, &out_result->bo_ref_count) ||
        !alloc_copy(ctx.relocs, &out_result->relocs, &out_result->reloc_count) ||
        !alloc_copy(ctx.fences, &out_result->fences, &out_result->fence_count) ||
        !alloc_copy(ctx.ib2_words, &out_result->ib2_words, &out_result->ib2_word_count) ||
        !alloc_copy(ctx.ib2_patches, &out_result->ib2_patches, &out_result->ib2_patch_count)) {
        nm_pm4_a830_result_free(out_result);
        return NM_EMIT_ERR_OUT_OF_CAPACITY;
    }
    return NM_EMIT_OK;
}

} // namespace

#if defined(NM_V2_HOST_TEST)
/* fix15a host seams: re-resolve the cached switches after setenv(), and probe the pure tables. */
extern "C" void nmv2_a830_test_reset_env_caches(void) {
    g_barrierWfiKept = -1;
    g_force1xDsSysmem = -1;
}
extern "C" int nmv2_a830_test_barrier_wfi_kept(void) { return barrier_wfi_kept() ? 1 : 0; }
extern "C" int nmv2_a830_test_force_1x_ds_sysmem(void) { return force_1x_ds_sysmem_enabled() ? 1 : 0; }
extern "C" int nmv2_a830_test_barrier_wfi_kept_from(const char *keep, const char *drop) {
    return nmv2_barrier_wfi_kept_from_env(keep, drop) ? 1 : 0;
}
extern "C" int nmv2_a830_test_force_1x_ds_sysmem_from(const char *force) {
    return nmv2_force_1x_ds_sysmem_from_env(force) ? 1 : 0;
}
#endif

extern "C" {

NmEmitStatus nm_pm4_a830_emit_batch(const uint8_t *batch_bytes, size_t batch_len,
                                    uint64_t expected_as_generation,
                                    const NmPm4EmitConfig *config,
                                    NmPm4SegmentedResult *out_result) {
    return emit_batch_impl(batch_bytes, batch_len, expected_as_generation, config,
                           nullptr, 1, false, out_result);
}

NmEmitStatus nm_pm4_a830_emit_batch_inprocess(const uint8_t *batch_bytes, size_t batch_len,
                                              uint64_t expected_as_generation,
                                              const NmPm4EmitConfig *config,
                                              NmPm4SegmentedResult *out_result) {
    return emit_batch_impl(batch_bytes, batch_len, expected_as_generation, config,
                           nullptr, 0, false, out_result);
}

NmEmitStatus nm_pm4_a830_emit_batch_inprocess_borrowed(const uint8_t *batch_bytes, size_t batch_len,
                                                       uint64_t expected_as_generation,
                                                       const NmPm4EmitConfig *config,
                                                       NmPm4SegmentedResult *out_result) {
    return emit_batch_impl(batch_bytes, batch_len, expected_as_generation, config,
                           nullptr, 0, true, out_result);
}

NmEmitStatus nm_pm4_a830_emit_batch_with_oq(const uint8_t *batch_bytes, size_t batch_len,
                                            uint64_t expected_as_generation,
                                            const NmPm4EmitConfig *config,
                                            const NmPm4OqConfig *oq_config,
                                            NmPm4SegmentedResult *out_result) {
    return emit_batch_impl(batch_bytes, batch_len, expected_as_generation, config,
                           oq_config, 1, false, out_result);
}

NmEmitStatus nm_pm4_a830_emit_batch_inprocess_with_oq(
    const uint8_t *batch_bytes, size_t batch_len, uint64_t expected_as_generation,
    const NmPm4EmitConfig *config, const NmPm4OqConfig *oq_config,
    NmPm4SegmentedResult *out_result) {
    return emit_batch_impl(batch_bytes, batch_len, expected_as_generation, config,
                           oq_config, 0, false, out_result);
}

NmEmitStatus nm_pm4_a830_emit_batch_inprocess_borrowed_with_oq(
    const uint8_t *batch_bytes, size_t batch_len, uint64_t expected_as_generation,
    const NmPm4EmitConfig *config, const NmPm4OqConfig *oq_config,
    NmPm4SegmentedResult *out_result) {
    return emit_batch_impl(batch_bytes, batch_len, expected_as_generation, config,
                           oq_config, 0, true, out_result);
}

void nm_pm4_a830_release_borrowed(void) {
    if (!t_borrowed_active) return;
    t_borrowed_active = false;
    t_borrowed_words.clear();
    if (t_borrowed_words.capacity() > kBorrowedMaxRetainedU32) {
        std::vector<uint32_t> shrunk;
        shrunk.reserve(kInitialScratchDwords);
        t_borrowed_words.swap(shrunk);
    }
    if (t_emit_ctx.scratch.capacity() > kBorrowedMaxRetainedU32) {
        std::vector<uint32_t> shrunk_s(kInitialScratchDwords);
        t_emit_ctx.scratch.swap(shrunk_s);
    }
    if (t_emit_ctx.gmem_ib2_body.capacity() > kBorrowedMaxRetainedU32) {
        std::vector<uint32_t> shrunk_ib2(kInitialScratchDwords);
        t_emit_ctx.gmem_ib2_body.swap(shrunk_ib2);
    }
    t_borrowed_segs.clear();
    t_borrowed_bos.clear();
    t_borrowed_relocs.clear();
    t_borrowed_fences.clear();
    t_borrowed_ib2_words.clear();
    if (t_borrowed_ib2_words.capacity() > kBorrowedMaxRetainedU32) {
        std::vector<uint32_t> shrunk2;
        shrunk2.reserve(kInitialScratchDwords);
        t_borrowed_ib2_words.swap(shrunk2);
    }
    t_borrowed_ib2_patches.clear();
}

const char *nm_pm4_a830_last_error_detail(void) {
    return t_fail.detail;
}

void nm_pm4_a830_result_free(NmPm4SegmentedResult *result) {
    if (!result) return;
    std::free(result->words);
    std::free(result->segments);
    std::free(result->bo_refs);
    std::free(result->relocs);
    std::free(result->fences);
    std::free(result->ib2_words);
    std::free(result->ib2_patches);
    std::memset(result, 0, sizeof(*result));
}

int nm_pm4_a830_take_last_failure(char *site_out, size_t site_cap,
                                  uint32_t *cmd_index_out, uint32_t *opcode_out) {
    if (!t_fail.file) return 0;
    if (site_out && site_cap > 0u) {
        std::snprintf(site_out, site_cap, "%s:%d", t_fail.file, t_fail.line);
    }
    if (cmd_index_out) *cmd_index_out = t_fail.cmd_index;
    if (opcode_out) *opcode_out = t_fail.opcode;
    t_fail = FailSiteState{};
    return 1;
}

NmEmitStatus nm_pm4_a830_write_rd(const NmPm4SegmentedResult *result, uint64_t base_ib_va,
                                  const char *out_path) {
    if (!result || !out_path) return NM_EMIT_ERR_INVALID_ARGUMENT;
    std::FILE *fp = std::fopen(out_path, "wb");
    if (!fp) return NM_EMIT_ERR_INVALID_ARGUMENT;
    const uint32_t magic[2] = { UINT32_C(0x52444138), static_cast<uint32_t>(base_ib_va & 0xFFFFFFFFu) };
    std::fwrite(magic, sizeof(uint32_t), 2u, fp);
    if (result->words && result->word_count > 0u) {
        std::fwrite(result->words, sizeof(uint32_t), result->word_count, fp);
    }
    std::fclose(fp);
    return NM_EMIT_OK;
}

NmEmitStatus nm_pm4_a830_compile_pso_draw_state(
    const NmRenderPipelinePayload *pl,
    const NmRenderPipelineMrtExtPayload *mrt_ext,
    const NmRenderPipelineLinkageExtPayload *link_ext,
    const NmRenderPipelineExt2Payload *ext2,
    uint32_t *out_words, uint32_t out_capacity_words, uint32_t *out_word_count) {
    (void)mrt_ext;
    if (!pl || !out_words || !out_word_count) return NM_EMIT_ERR_INVALID_ARGUMENT;
    /* Gen8 invariant: NEVER put SP_UPDATE_CNTL or SP_*_CONST_CONFIG inside CP_SET_DRAW_STATE
     * group 0 — CP executes group 0 lazily at CP_DRAW_* time AFTER per-draw CP_LOAD_STATE6
     * constants/UBOs, so SP_UPDATE_CNTL inside SDS would wipe uploaded constants! */
    nmv2_ir3_shader_t vs{}, fs{};
    fill_shader_from_render_payload(*pl, ext2, &vs, &fs);
    uint32_t tmp[64]{};
    nmv2_bo_t bo{1ULL, UINT64_C(0x20000000), 256u, nullptr, 0u, 0u, 0ULL};
    nmv2_pm4_stream_t st_s{};
    nmv2_pm4_init(&st_s, tmp, 64u, &bo, bo.iova);
    const uint32_t vs_instrlen = pl->vs_instrlen ? pl->vs_instrlen : 1u;
    (void)nmv2_pm4_emit_reg(&st_s, NMV2_REG_A6XX_SP_VS_CNTL_0,
                            nmv2_a8xx_sp_vs_cntl_0(pl->vs_half_regs, pl->vs_full_regs,
                                                   (pl->vs_branchstack + 1u) & ~1u,
                                                   1u /* merged_regs */, 0u /* early_preamble=0 */));
    (void)nmv2_pm4_emit_reg(&st_s, NMV2_REG_A6XX_SP_VS_INSTR_SIZE, vs_instrlen);
    (void)nmv2_pm4_emit_reg(&st_s, NMV2_REG_A6XX_SP_VS_PROGRAM_COUNTER_OFFSET, 0u);
    (void)nmv2_pm4_emit_reg64(&st_s, NMV2_REG_A6XX_SP_VS_BASE, pl->vs_va);
    (void)nmv2_pm4_emit_reg(&st_s, NMV2_REG_A7XX_SP_VS_VGS_CNTL, 0u);
    if (pl->fs_va != 0ULL) {
        const uint32_t fs_instrlen = pl->fs_instrlen ? pl->fs_instrlen : 1u;
        const uint32_t has_var = (pl->num_nonpos_var > 0u) ? 1u : 0u;
        const uint32_t full_q = (link_ext && ((link_ext->flags & NM_LINK_FLAG_NEED_FULL_QUAD) != 0u)) ? 1u : 0u;
        const uint32_t pixlod = (link_ext && ((link_ext->flags & NM_LINK_FLAG_NEED_PIXLOD) != 0u)) ? 1u : 0u;
        (void)nmv2_pm4_emit_reg(&st_s, NMV2_REG_A6XX_SP_PS_CNTL_0,
                                nmv2_a8xx_sp_ps_cntl_0(pl->fs_half_regs, pl->fs_full_regs,
                                                       (pl->fs_branchstack + 1u) & ~1u,
                                                       0u /* THREAD64 */, has_var,
                                                       full_q, pixlod, 0u, 1u /* merged_regs */));
        (void)nmv2_pm4_emit_reg(&st_s, NMV2_REG_A8XX_RB_PS_CNTL,
                                (pixlod ? 1u : 0u) | (full_q ? (1u << 1u) : 0u));
        (void)nmv2_pm4_emit_reg(&st_s, NMV2_REG_A6XX_SP_PS_INSTR_SIZE, fs_instrlen);
        (void)nmv2_pm4_emit_reg(&st_s, NMV2_REG_A6XX_SP_PS_PROGRAM_COUNTER_OFFSET, 0u);
        (void)nmv2_pm4_emit_reg64(&st_s, NMV2_REG_A6XX_SP_PS_BASE, pl->fs_va);
        (void)nmv2_pm4_emit_reg(&st_s, NMV2_REG_A7XX_SP_SP_VGS_CNTL_PS, 0u);
        (void)nmv2_pm4_emit_reg(&st_s, NMV2_REG_A7XX_SP_RENDER_CNTL, 0u);
    } else {
        (void)nmv2_pm4_emit_reg(&st_s, NMV2_REG_A6XX_SP_PS_CNTL_0, 0u);
        (void)nmv2_pm4_emit_reg(&st_s, NMV2_REG_A8XX_RB_PS_CNTL, 0u);
        (void)nmv2_pm4_emit_reg(&st_s, NMV2_REG_A7XX_SP_RENDER_CNTL, 1u);
    }
    *out_word_count = st_s.word_count;
    if (st_s.word_count > out_capacity_words) return NM_EMIT_ERR_OUT_OF_CAPACITY;
    std::memcpy(out_words, tmp, static_cast<size_t>(st_s.word_count) * sizeof(uint32_t));
    return NM_EMIT_OK;
}

NmEmitStatus nm_pm4_a830_compile_pso_draw_state_binning(
    const NmRenderPipelinePayload *pl,
    const NmRenderPipelineMrtExtPayload *mrt_ext,
    const NmRenderPipelineLinkageExtPayload *link_ext,
    const NmRenderPipelineExt2Payload *ext2,
    uint32_t *out_words, uint32_t out_capacity_words, uint32_t *out_word_count) {
    return nm_pm4_a830_compile_pso_draw_state(
        pl, mrt_ext, link_ext, ext2, out_words, out_capacity_words, out_word_count);
}

void nm_pm4_a830_get_fb_guard_stats(NmPm4FbGuardStats *out_stats) {
    if (!out_stats) return;
    std::memset(out_stats, 0, sizeof(*out_stats));
    out_stats->gmem_kept = g_fb_gmem_kept.load(std::memory_order_relaxed);
    out_stats->sysmem_demoted = g_fb_sysmem_demoted.load(std::memory_order_relaxed);
}

void nm_pm4_a830_get_pass_emit_stats(NmPm4PassEmitStats *out_stats) {
    if (!out_stats) return;
    std::memset(out_stats, 0, sizeof(*out_stats));
    out_stats->gmem_emitted = g_gmem_emitted.load(std::memory_order_relaxed);
    out_stats->sysmem_emitted = g_sysmem_emitted.load(std::memory_order_relaxed);
}

void nm_pm4_a830_get_flex_stats(NmPm4FlexStats *out_stats) {
    if (!out_stats) return;
    std::memset(out_stats, 0, sizeof(*out_stats));
    out_stats->gmem = gFlexStats.gmem.load(std::memory_order_relaxed);
    out_stats->sysmem = gFlexStats.sysmem.load(std::memory_order_relaxed);
    out_stats->by_zero_draw = gFlexStats.by_zero_draw.load(std::memory_order_relaxed);
    out_stats->by_16x4 = gFlexStats.by_16x4.load(std::memory_order_relaxed);
    out_stats->by_small_rt = gFlexStats.by_small_rt.load(std::memory_order_relaxed);
    out_stats->by_load_low_draw = gFlexStats.by_load_low_draw.load(std::memory_order_relaxed);
    out_stats->by_max_bins = gFlexStats.by_max_bins.load(std::memory_order_relaxed);
    out_stats->by_replay_cap = gFlexStats.by_replay_cap.load(std::memory_order_relaxed);
    out_stats->by_ds_persist = gFlexStats.by_ds_persist.load(std::memory_order_relaxed);
    out_stats->by_plan_sysmem = gFlexStats.by_plan_sysmem.load(std::memory_order_relaxed);
    out_stats->by_ib_cap = gFlexStats.by_ib_cap.load(std::memory_order_relaxed);
    out_stats->by_plan_gmem = gFlexStats.by_plan_gmem.load(std::memory_order_relaxed);
}

uint64_t nm_pm4_a830_get_msaa_gmem_emitted(void) {
    return g_msaa_gmem_emitted.load(std::memory_order_relaxed);
}

void nm_pm4_a830_reset_pass_emit_stats(void) {
    g_gmem_emitted.store(0ULL, std::memory_order_relaxed);
    g_sysmem_emitted.store(0ULL, std::memory_order_relaxed);
    g_msaa_gmem_emitted.store(0ULL, std::memory_order_relaxed);
    g_fb_gmem_kept.store(0ULL, std::memory_order_relaxed);
    g_fb_sysmem_demoted.store(0ULL, std::memory_order_relaxed);
    gFlexStats.gmem.store(0ULL, std::memory_order_relaxed);
    gFlexStats.sysmem.store(0ULL, std::memory_order_relaxed);
    gFlexStats.by_zero_draw.store(0ULL, std::memory_order_relaxed);
    gFlexStats.by_16x4.store(0ULL, std::memory_order_relaxed);
    gFlexStats.by_small_rt.store(0ULL, std::memory_order_relaxed);
    gFlexStats.by_load_low_draw.store(0ULL, std::memory_order_relaxed);
    gFlexStats.by_max_bins.store(0ULL, std::memory_order_relaxed);
    gFlexStats.by_replay_cap.store(0ULL, std::memory_order_relaxed);
    gFlexStats.by_ds_persist.store(0ULL, std::memory_order_relaxed);
    gFlexStats.by_plan_sysmem.store(0ULL, std::memory_order_relaxed);
    gFlexStats.by_ib_cap.store(0ULL, std::memory_order_relaxed);
    gFlexStats.by_plan_gmem.store(0ULL, std::memory_order_relaxed);
    gFlexPassSeq.store(0ULL, std::memory_order_relaxed);
}

void nm_pm4_a830_profile_arm(uint64_t ts_bo_va, uint32_t max_slots) {
    (void)ts_bo_va; (void)max_slots;
}

uint32_t nm_pm4_a830_profile_take(NmPm4PassProfileEntry *out_entries, uint32_t max_entries,
                                  uint32_t *out_total_slots, uint32_t *out_batch_start_slot,
                                  uint32_t *out_batch_end_slot) {
    (void)out_entries; (void)max_entries;
    if (out_total_slots) *out_total_slots = 0u;
    if (out_batch_start_slot) *out_batch_start_slot = UINT32_MAX;
    if (out_batch_end_slot) *out_batch_end_slot = UINT32_MAX;
    return 0u;
}

/* --- Drop-in nm_pm4_a740_* C ABI aliases for rust/native-metal-v2-ffi & NativeAdrenoMetalV2 --- */
NmEmitStatus nm_pm4_a740_emit_batch(const uint8_t *batch_bytes, size_t batch_len,
                                    uint64_t expected_as_generation,
                                    const NmPm4EmitConfig *config,
                                    NmPm4SegmentedResult *out_result) {
    return nm_pm4_a830_emit_batch(batch_bytes, batch_len, expected_as_generation, config, out_result);
}

NmEmitStatus nm_pm4_a740_emit_batch_inprocess(const uint8_t *batch_bytes, size_t batch_len,
                                              uint64_t expected_as_generation,
                                              const NmPm4EmitConfig *config,
                                              NmPm4SegmentedResult *out_result) {
    return nm_pm4_a830_emit_batch_inprocess(batch_bytes, batch_len, expected_as_generation, config, out_result);
}

NmEmitStatus nm_pm4_a740_emit_batch_inprocess_borrowed(const uint8_t *batch_bytes, size_t batch_len,
                                                       uint64_t expected_as_generation,
                                                       const NmPm4EmitConfig *config,
                                                       NmPm4SegmentedResult *out_result) {
    return nm_pm4_a830_emit_batch_inprocess_borrowed(batch_bytes, batch_len, expected_as_generation, config, out_result);
}

NmEmitStatus nm_pm4_a740_emit_batch_with_oq(const uint8_t *batch_bytes, size_t batch_len,
                                            uint64_t expected_as_generation,
                                            const NmPm4EmitConfig *config,
                                            const NmPm4OqConfig *oq_config,
                                            NmPm4SegmentedResult *out_result) {
    return nm_pm4_a830_emit_batch_with_oq(batch_bytes, batch_len, expected_as_generation, config, oq_config, out_result);
}

NmEmitStatus nm_pm4_a740_emit_batch_inprocess_with_oq(
    const uint8_t *batch_bytes, size_t batch_len, uint64_t expected_as_generation,
    const NmPm4EmitConfig *config, const NmPm4OqConfig *oq_config,
    NmPm4SegmentedResult *out_result) {
    return nm_pm4_a830_emit_batch_inprocess_with_oq(batch_bytes, batch_len, expected_as_generation, config, oq_config, out_result);
}

NmEmitStatus nm_pm4_a740_emit_batch_inprocess_borrowed_with_oq(
    const uint8_t *batch_bytes, size_t batch_len, uint64_t expected_as_generation,
    const NmPm4EmitConfig *config, const NmPm4OqConfig *oq_config,
    NmPm4SegmentedResult *out_result) {
    return nm_pm4_a830_emit_batch_inprocess_borrowed_with_oq(batch_bytes, batch_len, expected_as_generation, config, oq_config, out_result);
}

void nm_pm4_a740_release_borrowed(void) { nm_pm4_a830_release_borrowed(); }
const char *nm_pm4_a740_last_error_detail(void) { return nm_pm4_a830_last_error_detail(); }
void nm_pm4_a740_result_free(NmPm4SegmentedResult *result) { nm_pm4_a830_result_free(result); }
int nm_pm4_a740_take_last_failure(char *site_out, size_t site_cap,
                                  uint32_t *cmd_index_out, uint32_t *opcode_out) {
    return nm_pm4_a830_take_last_failure(site_out, site_cap, cmd_index_out, opcode_out);
}
NmEmitStatus nm_pm4_a740_write_rd(const NmPm4SegmentedResult *result, uint64_t base_ib_va,
                                  const char *out_path) {
    return nm_pm4_a830_write_rd(result, base_ib_va, out_path);
}
NmEmitStatus nm_pm4_a740_compile_pso_draw_state(
    const NmRenderPipelinePayload *pl, const NmRenderPipelineMrtExtPayload *mrt_ext,
    const NmRenderPipelineLinkageExtPayload *link_ext, const NmRenderPipelineExt2Payload *ext2,
    uint32_t *out_words, uint32_t out_capacity_words, uint32_t *out_word_count) {
    return nm_pm4_a830_compile_pso_draw_state(pl, mrt_ext, link_ext, ext2, out_words, out_capacity_words, out_word_count);
}
NmEmitStatus nm_pm4_a740_compile_pso_draw_state_binning(
    const NmRenderPipelinePayload *pl, const NmRenderPipelineMrtExtPayload *mrt_ext,
    const NmRenderPipelineLinkageExtPayload *link_ext, const NmRenderPipelineExt2Payload *ext2,
    uint32_t *out_words, uint32_t out_capacity_words, uint32_t *out_word_count) {
    return nm_pm4_a830_compile_pso_draw_state_binning(pl, mrt_ext, link_ext, ext2, out_words, out_capacity_words, out_word_count);
}
void nm_pm4_a740_get_fb_guard_stats(NmPm4FbGuardStats *out_stats) { nm_pm4_a830_get_fb_guard_stats(out_stats); }
void nm_pm4_a740_get_pass_emit_stats(NmPm4PassEmitStats *out_stats) { nm_pm4_a830_get_pass_emit_stats(out_stats); }
void nm_pm4_a740_get_flex_stats(NmPm4FlexStats *out_stats) { nm_pm4_a830_get_flex_stats(out_stats); }
uint64_t nm_pm4_a740_get_msaa_gmem_emitted(void) { return nm_pm4_a830_get_msaa_gmem_emitted(); }
void nm_pm4_a740_reset_pass_emit_stats(void) { nm_pm4_a830_reset_pass_emit_stats(); }
void nm_pm4_a740_set_a740_gmem_clear_ubwc_override(int state) { (void)state; }
void nm_pm4_a740_set_a740_3d_sysmem_1x_override(int state) { (void)state; }
void nm_pm4_a740_set_a740_prefer_sysmem_1x_override(int state) { (void)state; }
void nm_pm4_a740_profile_arm(uint64_t ts_bo_va, uint32_t max_slots) { nm_pm4_a830_profile_arm(ts_bo_va, max_slots); }
uint32_t nm_pm4_a740_profile_take(NmPm4PassProfileEntry *out_entries, uint32_t max_entries,
                                  uint32_t *out_total_slots, uint32_t *out_batch_start_slot,
                                  uint32_t *out_batch_end_slot) {
    return nm_pm4_a830_profile_take(out_entries, max_entries, out_total_slots, out_batch_start_slot, out_batch_end_slot);
}

} // extern "C"
