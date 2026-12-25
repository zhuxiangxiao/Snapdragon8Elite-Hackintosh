/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Adreno 830 (Gen8, 0x44050001) Bindless Descriptor & Uncompressed Layout Packer.
 * Enforces:
 *   - A8XX_TEX_MEMOBJ DESC_BUFFER for up to 2 GiB SSBOs (DW2=NUM_ELEMENTS, DW4..15=0)
 *   - A6XX_UBO 2-dword constant descriptor (DW0..1, DW2..15=0)
 *   - A8XX shifted texture swizzle table (IDENTITY=0, ZERO=1, ONE=2, X=3..W=6)
 *   - TILE6_LINEAR scanout + uncompressed macrotiled TILE6_3 (ubwc = false)
 */

#include "pm4_a830/descriptors_a830.h"
#include "pm4_a830/layout_a830.h"
#include "pm4_a830/pm4_a830_regs_ext.h"

#define NMV2_PM4_NO_ADRENO_ALIASES 1
#include "nmv2_a830_regs.h"

#include <cmath>
#include <cstddef>
#include <cstdlib>
#include <cstring>

namespace {

static inline uint32_t align_up_u32(uint32_t v, uint32_t align) {
    return (v + align - 1u) & ~(align - 1u);
}

static inline uint64_t align_up_u64(uint64_t v, uint64_t align) {
    return (v + align - 1ULL) & ~(align - 1ULL);
}

static inline uint32_t ceil_div_u32(uint32_t a, uint32_t b) {
    return (a + b - 1u) / b;
}

static inline uint32_t ctz_u32(uint32_t v) {
    return v ? static_cast<uint32_t>(__builtin_ctz(v)) : 0u;
}

static inline uint32_t ufixed_from_float(float val, uint32_t int_bits, uint32_t frac_bits) {
    if (!std::isfinite(val) || val <= 0.0f) return 0u;
    const float max_val = static_cast<float>((1u << int_bits) - 1u);
    const float clamped = (val > max_val) ? max_val : val;
    const float scaled = clamped * static_cast<float>(1u << frac_bits);
    const uint32_t mask = (1u << (int_bits + frac_bits)) - 1u;
    return static_cast<uint32_t>(scaled + 0.5f) & mask;
}

struct A830FmtMapping {
    uint32_t hw_fmt;
    enum nmv2_a3xx_color_swap swap;
    uint32_t cpp;
    uint8_t bw;
    uint8_t bh;
    bool srgb;
    bool is_bc;
    bool is_ycbcr_2plane;
    bool is_depth;
    bool is_r8g8;
};

static inline A830FmtMapping make_fmt(uint32_t hw_fmt,
                                      enum nmv2_a3xx_color_swap swap,
                                      uint32_t cpp,
                                      uint8_t bw,
                                      uint8_t bh,
                                      bool srgb,
                                      bool is_bc,
                                      bool is_ycbcr,
                                      bool is_depth,
                                      bool is_r8g8) {
    return A830FmtMapping{hw_fmt, swap, cpp, bw, bh, srgb, is_bc, is_ycbcr, is_depth, is_r8g8};
}

static bool map_pixel_format_a830(uint16_t fmt, uint16_t layout, A830FmtMapping *out) {
    if (!out) return false;
    *out = make_fmt(PM4_A830_FMT_NONE, NMV2_SWAP_WZYX, 0u, 1u, 1u, false, false, false, false, false);
    switch (fmt) {
        case NM_FMT_A8_UNORM:          *out = make_fmt(PM4_A830_FMT_A8_UNORM, NMV2_SWAP_WZYX, 1u, 1u, 1u, false, false, false, false, false); return true;
        case NM_FMT_R8_UNORM:          *out = make_fmt(PM4_A830_FMT_8_UNORM, NMV2_SWAP_WZYX, 1u, 1u, 1u, false, false, false, false, false); return true;
        case NM_FMT_R8_UNORM_SRGB:     *out = make_fmt(PM4_A830_FMT_8_UNORM, NMV2_SWAP_WZYX, 1u, 1u, 1u, true,  false, false, false, false); return true;
        case NM_FMT_R8_SNORM:          *out = make_fmt(PM4_A830_FMT_8_SNORM, NMV2_SWAP_WZYX, 1u, 1u, 1u, false, false, false, false, false); return true;
        case NM_FMT_R8_UINT:           *out = make_fmt(PM4_A830_FMT_8_UINT,  NMV2_SWAP_WZYX, 1u, 1u, 1u, false, false, false, false, false); return true;
        case NM_FMT_R8_SINT:           *out = make_fmt(PM4_A830_FMT_8_SINT,  NMV2_SWAP_WZYX, 1u, 1u, 1u, false, false, false, false, false); return true;
        case NM_FMT_STENCIL8:          *out = make_fmt(PM4_A830_FMT_8_UINT,  NMV2_SWAP_WZYX, 1u, 1u, 1u, false, false, false, true,  false); return true;

        case NM_FMT_DEPTH16_UNORM:     *out = make_fmt(PM4_A830_FMT_16_UNORM, NMV2_SWAP_WZYX, 2u, 1u, 1u, false, false, false, true,  false); return true;
        case NM_FMT_R16_UNORM:         *out = make_fmt(PM4_A830_FMT_16_UNORM, NMV2_SWAP_WZYX, 2u, 1u, 1u, false, false, false, false, false); return true;
        case NM_FMT_R16_SNORM:         *out = make_fmt(PM4_A830_FMT_16_SNORM, NMV2_SWAP_WZYX, 2u, 1u, 1u, false, false, false, false, false); return true;
        case NM_FMT_R16_UINT:          *out = make_fmt(PM4_A830_FMT_16_UINT,  NMV2_SWAP_WZYX, 2u, 1u, 1u, false, false, false, false, false); return true;
        case NM_FMT_R16_SINT:          *out = make_fmt(PM4_A830_FMT_16_SINT,  NMV2_SWAP_WZYX, 2u, 1u, 1u, false, false, false, false, false); return true;
        case NM_FMT_R16_FLOAT:         *out = make_fmt(PM4_A830_FMT_16_FLOAT, NMV2_SWAP_WZYX, 2u, 1u, 1u, false, false, false, false, false); return true;

        case NM_FMT_RG8_UNORM:         *out = make_fmt(PM4_A830_FMT_8_8_UNORM, NMV2_SWAP_WZYX, 2u, 1u, 1u, false, false, false, false, true); return true;
        case NM_FMT_RG8_UNORM_SRGB:    *out = make_fmt(PM4_A830_FMT_8_8_UNORM, NMV2_SWAP_WZYX, 2u, 1u, 1u, true,  false, false, false, true); return true;
        case NM_FMT_RG8_SNORM:         *out = make_fmt(PM4_A830_FMT_8_8_SNORM, NMV2_SWAP_WZYX, 2u, 1u, 1u, false, false, false, false, true); return true;
        case NM_FMT_RG8_UINT:          *out = make_fmt(PM4_A830_FMT_8_8_UINT,  NMV2_SWAP_WZYX, 2u, 1u, 1u, false, false, false, false, true); return true;
        case NM_FMT_RG8_SINT:          *out = make_fmt(PM4_A830_FMT_8_8_SINT,  NMV2_SWAP_WZYX, 2u, 1u, 1u, false, false, false, false, true); return true;

        case NM_FMT_B5G6R5_UNORM:      *out = make_fmt(PM4_A830_FMT_5_6_5_UNORM, NMV2_SWAP_WXYZ, 2u, 1u, 1u, false, false, false, false, false); return true;
        case NM_FMT_A1BGR5_UNORM:
            *out = (layout == NM_LAYOUT_LINEAR)
                ? make_fmt(PM4_A830_FMT_1_5_5_5_UNORM, NMV2_SWAP_WXYZ, 2u, 1u, 1u, false, false, false, false, false)
                : make_fmt(PM4_A830_FMT_5_5_5_1_UNORM, NMV2_SWAP_XYZW, 2u, 1u, 1u, false, false, false, false, false);
            return true;
        case NM_FMT_ABGR4_UNORM:       *out = make_fmt(PM4_A830_FMT_4_4_4_4_UNORM, NMV2_SWAP_XYZW, 2u, 1u, 1u, false, false, false, false, false); return true;
        case NM_FMT_BGR5A1_UNORM:      *out = make_fmt(PM4_A830_FMT_5_5_5_1_UNORM, NMV2_SWAP_WXYZ, 2u, 1u, 1u, false, false, false, false, false); return true;

        case NM_FMT_R32_UINT:          *out = make_fmt(PM4_A830_FMT_32_UINT,  NMV2_SWAP_WZYX, 4u, 1u, 1u, false, false, false, false, false); return true;
        case NM_FMT_R32_SINT:          *out = make_fmt(PM4_A830_FMT_32_SINT,  NMV2_SWAP_WZYX, 4u, 1u, 1u, false, false, false, false, false); return true;
        case NM_FMT_R32_FLOAT:         *out = make_fmt(PM4_A830_FMT_32_FLOAT, NMV2_SWAP_WZYX, 4u, 1u, 1u, false, false, false, false, false); return true;
        case NM_FMT_DEPTH32_FLOAT:     *out = make_fmt(PM4_A830_FMT_32_FLOAT, NMV2_SWAP_WZYX, 4u, 1u, 1u, false, false, false, true,  false); return true;
        case NM_FMT_DEPTH32_FLOAT_STENCIL8:
            *out = make_fmt(PM4_A830_FMT_32_FLOAT, NMV2_SWAP_WZYX, 4u, 1u, 1u, false, false, false, true, false); return true;

        case NM_FMT_RG16_UNORM:        *out = make_fmt(PM4_A830_FMT_16_16_UNORM, NMV2_SWAP_WZYX, 4u, 1u, 1u, false, false, false, false, false); return true;
        case NM_FMT_RG16_SNORM:        *out = make_fmt(PM4_A830_FMT_16_16_SNORM, NMV2_SWAP_WZYX, 4u, 1u, 1u, false, false, false, false, false); return true;
        case NM_FMT_RG16_UINT:         *out = make_fmt(PM4_A830_FMT_16_16_UINT,  NMV2_SWAP_WZYX, 4u, 1u, 1u, false, false, false, false, false); return true;
        case NM_FMT_RG16_SINT:         *out = make_fmt(PM4_A830_FMT_16_16_SINT,  NMV2_SWAP_WZYX, 4u, 1u, 1u, false, false, false, false, false); return true;
        case NM_FMT_RG16_FLOAT:        *out = make_fmt(PM4_A830_FMT_16_16_FLOAT, NMV2_SWAP_WZYX, 4u, 1u, 1u, false, false, false, false, false); return true;

        case NM_FMT_RGBA8_UNORM:       *out = make_fmt(PM4_A830_FMT_8_8_8_8_UNORM, NMV2_SWAP_WZYX, 4u, 1u, 1u, false, false, false, false, false); return true;
        case NM_FMT_RGBA8_UNORM_SRGB:  *out = make_fmt(PM4_A830_FMT_8_8_8_8_UNORM, NMV2_SWAP_WZYX, 4u, 1u, 1u, true,  false, false, false, false); return true;
        case NM_FMT_RGBA8_SNORM:       *out = make_fmt(PM4_A830_FMT_8_8_8_8_SNORM, NMV2_SWAP_WZYX, 4u, 1u, 1u, false, false, false, false, false); return true;
        case NM_FMT_RGBA8_UINT:        *out = make_fmt(PM4_A830_FMT_8_8_8_8_UINT,  NMV2_SWAP_WZYX, 4u, 1u, 1u, false, false, false, false, false); return true;
        case NM_FMT_RGBA8_SINT:        *out = make_fmt(PM4_A830_FMT_8_8_8_8_SINT,  NMV2_SWAP_WZYX, 4u, 1u, 1u, false, false, false, false, false); return true;
        case NM_FMT_BGRA8_UNORM:       *out = make_fmt(PM4_A830_FMT_8_8_8_8_UNORM, NMV2_SWAP_WXYZ, 4u, 1u, 1u, false, false, false, false, false); return true;
        case NM_FMT_BGRA8_UNORM_SRGB:  *out = make_fmt(PM4_A830_FMT_8_8_8_8_UNORM, NMV2_SWAP_WXYZ, 4u, 1u, 1u, true,  false, false, false, false); return true;
        case NM_FMT_RGB10A2_UNORM:     *out = make_fmt(PM4_A830_FMT_10_10_10_2_UNORM, NMV2_SWAP_WZYX, 4u, 1u, 1u, false, false, false, false, false); return true;
        case NM_FMT_RGB10A2_UINT:      *out = make_fmt(PM4_A830_FMT_10_10_10_2_UINT,  NMV2_SWAP_WZYX, 4u, 1u, 1u, false, false, false, false, false); return true;
        case NM_FMT_BGR10A2_UNORM:     *out = make_fmt(PM4_A830_FMT_10_10_10_2_UNORM, NMV2_SWAP_WXYZ, 4u, 1u, 1u, false, false, false, false, false); return true;
        case NM_FMT_RG11B10_FLOAT:     *out = make_fmt(PM4_A830_FMT_11_11_10_FLOAT, NMV2_SWAP_WZYX, 4u, 1u, 1u, false, false, false, false, false); return true;
        case NM_FMT_RGB9E5_FLOAT:      *out = make_fmt(PM4_A830_FMT_9_9_9_E5_FLOAT, NMV2_SWAP_WZYX, 4u, 1u, 1u, false, false, false, false, false); return true;
        case NM_FMT_GBGR422:           *out = make_fmt(PM4_A830_FMT_G8R8B8R8_422_UNORM, NMV2_SWAP_WZYX, 4u, 2u, 1u, false, false, false, false, false); return true;
        case NM_FMT_BGRG422:           *out = make_fmt(PM4_A830_FMT_R8G8R8B8_422_UNORM, NMV2_SWAP_WZYX, 4u, 2u, 1u, false, false, false, false, false); return true;

        case NM_FMT_RG32_UINT:         *out = make_fmt(PM4_A830_FMT_32_32_UINT,  NMV2_SWAP_WZYX, 8u, 1u, 1u, false, false, false, false, false); return true;
        case NM_FMT_RG32_SINT:         *out = make_fmt(PM4_A830_FMT_32_32_SINT,  NMV2_SWAP_WZYX, 8u, 1u, 1u, false, false, false, false, false); return true;
        case NM_FMT_RG32_FLOAT:        *out = make_fmt(PM4_A830_FMT_32_32_FLOAT, NMV2_SWAP_WZYX, 8u, 1u, 1u, false, false, false, false, false); return true;
        case NM_FMT_RGBA16_UNORM:      *out = make_fmt(PM4_A830_FMT_16_16_16_16_UNORM, NMV2_SWAP_WZYX, 8u, 1u, 1u, false, false, false, false, false); return true;
        case NM_FMT_RGBA16_SNORM:      *out = make_fmt(PM4_A830_FMT_16_16_16_16_SNORM, NMV2_SWAP_WZYX, 8u, 1u, 1u, false, false, false, false, false); return true;
        case NM_FMT_RGBA16_UINT:       *out = make_fmt(PM4_A830_FMT_16_16_16_16_UINT,  NMV2_SWAP_WZYX, 8u, 1u, 1u, false, false, false, false, false); return true;
        case NM_FMT_RGBA16_SINT:       *out = make_fmt(PM4_A830_FMT_16_16_16_16_SINT,  NMV2_SWAP_WZYX, 8u, 1u, 1u, false, false, false, false, false); return true;
        case NM_FMT_RGBA16_FLOAT:      *out = make_fmt(PM4_A830_FMT_16_16_16_16_FLOAT, NMV2_SWAP_WZYX, 8u, 1u, 1u, false, false, false, false, false); return true;

        case NM_FMT_RGBA32_UINT:       *out = make_fmt(PM4_A830_FMT_32_32_32_32_UINT,  NMV2_SWAP_WZYX, 16u, 1u, 1u, false, false, false, false, false); return true;
        case NM_FMT_RGBA32_SINT:       *out = make_fmt(PM4_A830_FMT_32_32_32_32_SINT,  NMV2_SWAP_WZYX, 16u, 1u, 1u, false, false, false, false, false); return true;
        case NM_FMT_RGBA32_FLOAT:      *out = make_fmt(PM4_A830_FMT_32_32_32_32_FLOAT, NMV2_SWAP_WZYX, 16u, 1u, 1u, false, false, false, false, false); return true;

        case NM_FMT_BC1_RGBA:          *out = make_fmt(PM4_A830_FMT_DXT1,            NMV2_SWAP_WZYX, 8u,  4u, 4u, false, true, false, false, false); return true;
        case NM_FMT_BC1_RGBA_SRGB:     *out = make_fmt(PM4_A830_FMT_DXT1,            NMV2_SWAP_WZYX, 8u,  4u, 4u, true,  true, false, false, false); return true;
        case NM_FMT_BC2_RGBA:          *out = make_fmt(PM4_A830_FMT_DXT3,            NMV2_SWAP_WZYX, 16u, 4u, 4u, false, true, false, false, false); return true;
        case NM_FMT_BC2_RGBA_SRGB:     *out = make_fmt(PM4_A830_FMT_DXT3,            NMV2_SWAP_WZYX, 16u, 4u, 4u, true,  true, false, false, false); return true;
        case NM_FMT_BC3_RGBA:          *out = make_fmt(PM4_A830_FMT_DXT5,            NMV2_SWAP_WZYX, 16u, 4u, 4u, false, true, false, false, false); return true;
        case NM_FMT_BC3_RGBA_SRGB:     *out = make_fmt(PM4_A830_FMT_DXT5,            NMV2_SWAP_WZYX, 16u, 4u, 4u, true,  true, false, false, false); return true;
        case NM_FMT_BC4_R_UNORM:       *out = make_fmt(PM4_A830_FMT_RGTC1_UNORM_FAST, NMV2_SWAP_WZYX, 8u,  4u, 4u, false, true, false, false, false); return true;
        case NM_FMT_BC4_R_SNORM:       *out = make_fmt(PM4_A830_FMT_RGTC1_SNORM_FAST, NMV2_SWAP_WZYX, 8u,  4u, 4u, false, true, false, false, false); return true;
        case NM_FMT_BC5_RG_UNORM:      *out = make_fmt(PM4_A830_FMT_RGTC2_UNORM_FAST, NMV2_SWAP_WZYX, 16u, 4u, 4u, false, true, false, false, false); return true;
        case NM_FMT_BC5_RG_SNORM:      *out = make_fmt(PM4_A830_FMT_RGTC2_SNORM_FAST, NMV2_SWAP_WZYX, 16u, 4u, 4u, false, true, false, false, false); return true;
        case NM_FMT_BC6H_RGB_FLOAT:    *out = make_fmt(PM4_A830_FMT_BPTC_FLOAT,      NMV2_SWAP_WZYX, 16u, 4u, 4u, false, true, false, false, false); return true;
        case NM_FMT_BC6H_RGB_UFLOAT:   *out = make_fmt(PM4_A830_FMT_BPTC_UFLOAT,     NMV2_SWAP_WZYX, 16u, 4u, 4u, false, true, false, false, false); return true;
        case NM_FMT_BC7_RGBA_UNORM:    *out = make_fmt(PM4_A830_FMT_BPTC,            NMV2_SWAP_WZYX, 16u, 4u, 4u, false, true, false, false, false); return true;
        case NM_FMT_BC7_RGBA_UNORM_SRGB:*out= make_fmt(PM4_A830_FMT_BPTC,            NMV2_SWAP_WZYX, 16u, 4u, 4u, true,  true, false, false, false); return true;

        case NM_FMT_EAC_R11_UNORM:     *out = make_fmt(PM4_A830_FMT_ETC2_R11_UNORM,  NMV2_SWAP_WZYX, 8u,  4u, 4u, false, true, false, false, false); return true;
        case NM_FMT_EAC_R11_SNORM:     *out = make_fmt(PM4_A830_FMT_ETC2_R11_SNORM,  NMV2_SWAP_WZYX, 8u,  4u, 4u, false, true, false, false, false); return true;
        case NM_FMT_EAC_RG11_UNORM:    *out = make_fmt(PM4_A830_FMT_ETC2_RG11_UNORM, NMV2_SWAP_WZYX, 16u, 4u, 4u, false, true, false, false, false); return true;
        case NM_FMT_EAC_RG11_SNORM:    *out = make_fmt(PM4_A830_FMT_ETC2_RG11_SNORM, NMV2_SWAP_WZYX, 16u, 4u, 4u, false, true, false, false, false); return true;
        case NM_FMT_EAC_RGBA8:         *out = make_fmt(PM4_A830_FMT_ETC2_RGBA8,      NMV2_SWAP_WZYX, 16u, 4u, 4u, false, true, false, false, false); return true;
        case NM_FMT_EAC_RGBA8_SRGB:    *out = make_fmt(PM4_A830_FMT_ETC2_RGBA8,      NMV2_SWAP_WZYX, 16u, 4u, 4u, true,  true, false, false, false); return true;
        case NM_FMT_ETC2_RGB8:         *out = make_fmt(PM4_A830_FMT_ETC2_RGB8,       NMV2_SWAP_WZYX, 8u,  4u, 4u, false, true, false, false, false); return true;
        case NM_FMT_ETC2_RGB8_SRGB:    *out = make_fmt(PM4_A830_FMT_ETC2_RGB8,       NMV2_SWAP_WZYX, 8u,  4u, 4u, true,  true, false, false, false); return true;
        case NM_FMT_ETC2_RGB8A1:       *out = make_fmt(PM4_A830_FMT_ETC2_RGB8A1,     NMV2_SWAP_WZYX, 8u,  4u, 4u, false, true, false, false, false); return true;
        case NM_FMT_ETC2_RGB8A1_SRGB:  *out = make_fmt(PM4_A830_FMT_ETC2_RGB8A1,     NMV2_SWAP_WZYX, 8u,  4u, 4u, true,  true, false, false, false); return true;

        case NM_FMT_ASTC_4X4_SRGB:     *out = make_fmt(PM4_A830_FMT_ASTC_4x4,   NMV2_SWAP_WZYX, 16u, 4u,  4u,  true, true, false, false, false); return true;
        case NM_FMT_ASTC_5X4_SRGB:     *out = make_fmt(PM4_A830_FMT_ASTC_5x4,   NMV2_SWAP_WZYX, 16u, 5u,  4u,  true, true, false, false, false); return true;
        case NM_FMT_ASTC_5X5_SRGB:     *out = make_fmt(PM4_A830_FMT_ASTC_5x5,   NMV2_SWAP_WZYX, 16u, 5u,  5u,  true, true, false, false, false); return true;
        case NM_FMT_ASTC_6X5_SRGB:     *out = make_fmt(PM4_A830_FMT_ASTC_6x5,   NMV2_SWAP_WZYX, 16u, 6u,  5u,  true, true, false, false, false); return true;
        case NM_FMT_ASTC_6X6_SRGB:     *out = make_fmt(PM4_A830_FMT_ASTC_6x6,   NMV2_SWAP_WZYX, 16u, 6u,  6u,  true, true, false, false, false); return true;
        case NM_FMT_ASTC_8X5_SRGB:     *out = make_fmt(PM4_A830_FMT_ASTC_8x5,   NMV2_SWAP_WZYX, 16u, 8u,  5u,  true, true, false, false, false); return true;
        case NM_FMT_ASTC_8X6_SRGB:     *out = make_fmt(PM4_A830_FMT_ASTC_8x6,   NMV2_SWAP_WZYX, 16u, 8u,  6u,  true, true, false, false, false); return true;
        case NM_FMT_ASTC_8X8_SRGB:     *out = make_fmt(PM4_A830_FMT_ASTC_8x8,   NMV2_SWAP_WZYX, 16u, 8u,  8u,  true, true, false, false, false); return true;
        case NM_FMT_ASTC_10X5_SRGB:    *out = make_fmt(PM4_A830_FMT_ASTC_10x5,  NMV2_SWAP_WZYX, 16u, 10u, 5u,  true, true, false, false, false); return true;
        case NM_FMT_ASTC_10X6_SRGB:    *out = make_fmt(PM4_A830_FMT_ASTC_10x6,  NMV2_SWAP_WZYX, 16u, 10u, 6u,  true, true, false, false, false); return true;
        case NM_FMT_ASTC_10X8_SRGB:    *out = make_fmt(PM4_A830_FMT_ASTC_10x8,  NMV2_SWAP_WZYX, 16u, 10u, 8u,  true, true, false, false, false); return true;
        case NM_FMT_ASTC_10X10_SRGB:   *out = make_fmt(PM4_A830_FMT_ASTC_10x10, NMV2_SWAP_WZYX, 16u, 10u, 10u, true, true, false, false, false); return true;
        case NM_FMT_ASTC_12X10_SRGB:   *out = make_fmt(PM4_A830_FMT_ASTC_12x10, NMV2_SWAP_WZYX, 16u, 12u, 10u, true, true, false, false, false); return true;
        case NM_FMT_ASTC_12X12_SRGB:   *out = make_fmt(PM4_A830_FMT_ASTC_12x12, NMV2_SWAP_WZYX, 16u, 12u, 12u, true, true, false, false, false); return true;

        case NM_FMT_ASTC_4X4_LDR: case NM_FMT_ASTC_4X4_HDR:     *out = make_fmt(PM4_A830_FMT_ASTC_4x4,   NMV2_SWAP_WZYX, 16u, 4u,  4u,  false, true, false, false, false); return true;
        case NM_FMT_ASTC_5X4_LDR: case NM_FMT_ASTC_5X4_HDR:     *out = make_fmt(PM4_A830_FMT_ASTC_5x4,   NMV2_SWAP_WZYX, 16u, 5u,  4u,  false, true, false, false, false); return true;
        case NM_FMT_ASTC_5X5_LDR: case NM_FMT_ASTC_5X5_HDR:     *out = make_fmt(PM4_A830_FMT_ASTC_5x5,   NMV2_SWAP_WZYX, 16u, 5u,  5u,  false, true, false, false, false); return true;
        case NM_FMT_ASTC_6X5_LDR: case NM_FMT_ASTC_6X5_HDR:     *out = make_fmt(PM4_A830_FMT_ASTC_6x5,   NMV2_SWAP_WZYX, 16u, 6u,  5u,  false, true, false, false, false); return true;
        case NM_FMT_ASTC_6X6_LDR: case NM_FMT_ASTC_6X6_HDR:     *out = make_fmt(PM4_A830_FMT_ASTC_6x6,   NMV2_SWAP_WZYX, 16u, 6u,  6u,  false, true, false, false, false); return true;
        case NM_FMT_ASTC_8X5_LDR: case NM_FMT_ASTC_8X5_HDR:     *out = make_fmt(PM4_A830_FMT_ASTC_8x5,   NMV2_SWAP_WZYX, 16u, 8u,  5u,  false, true, false, false, false); return true;
        case NM_FMT_ASTC_8X6_LDR: case NM_FMT_ASTC_8X6_HDR:     *out = make_fmt(PM4_A830_FMT_ASTC_8x6,   NMV2_SWAP_WZYX, 16u, 8u,  6u,  false, true, false, false, false); return true;
        case NM_FMT_ASTC_8X8_LDR: case NM_FMT_ASTC_8X8_HDR:     *out = make_fmt(PM4_A830_FMT_ASTC_8x8,   NMV2_SWAP_WZYX, 16u, 8u,  8u,  false, true, false, false, false); return true;
        case NM_FMT_ASTC_10X5_LDR: case NM_FMT_ASTC_10X5_HDR:   *out = make_fmt(PM4_A830_FMT_ASTC_10x5,  NMV2_SWAP_WZYX, 16u, 10u, 5u,  false, true, false, false, false); return true;
        case NM_FMT_ASTC_10X6_LDR: case NM_FMT_ASTC_10X6_HDR:   *out = make_fmt(PM4_A830_FMT_ASTC_10x6,  NMV2_SWAP_WZYX, 16u, 10u, 6u,  false, true, false, false, false); return true;
        case NM_FMT_ASTC_10X8_LDR: case NM_FMT_ASTC_10X8_HDR:   *out = make_fmt(PM4_A830_FMT_ASTC_10x8,  NMV2_SWAP_WZYX, 16u, 10u, 8u,  false, true, false, false, false); return true;
        case NM_FMT_ASTC_10X10_LDR: case NM_FMT_ASTC_10X10_HDR: *out = make_fmt(PM4_A830_FMT_ASTC_10x10, NMV2_SWAP_WZYX, 16u, 10u, 10u, false, true, false, false, false); return true;
        case NM_FMT_ASTC_12X10_LDR: case NM_FMT_ASTC_12X10_HDR: *out = make_fmt(PM4_A830_FMT_ASTC_12x10, NMV2_SWAP_WZYX, 16u, 12u, 10u, false, true, false, false, false); return true;
        case NM_FMT_ASTC_12X12_LDR: case NM_FMT_ASTC_12X12_HDR: *out = make_fmt(PM4_A830_FMT_ASTC_12x12, NMV2_SWAP_WZYX, 16u, 12u, 12u, false, true, false, false, false); return true;

        case NM_FMT_YCBCR_420V:
        case NM_FMT_YCBCR_420F:
            *out = make_fmt(PM4_A830_FMT_R8_G8B8_2PLANE_420_UNORM, NMV2_SWAP_WZYX, 1u, 1u, 1u, false, false, true, false, false); return true;
        case NM_FMT_YCBCR_P010:
            *out = make_fmt(PM4_A830_FMT_P010, NMV2_SWAP_WZYX, 2u, 1u, 1u, false, false, true, false, false); return true;
        default:
            return false;
    }
}

static void format_default_swizzle_a830(uint16_t fmt, enum nmv2_a8xx_tex_swiz base[4]) {
    /* Exact match to Mesa 85fda3b36405 fdl6_format_swiz() & descriptors_a740.cpp:600-672:
     * Force SWIZ_W = ONE on all non-alpha formats (R*, RG*, B5G6R5, RG11B10, RGB9E5,
     * Depth/Stencil, BC4/5/6H, EAC_R11/RG11, ETC2_RGB8*), and (Z, X, Y, ONE) on 4:2:2.
     */
    base[0] = NMV2_A8XX_SWIZ_X;
    base[1] = NMV2_A8XX_SWIZ_Y;
    base[2] = NMV2_A8XX_SWIZ_Z;
    base[3] = NMV2_A8XX_SWIZ_W;
    switch (fmt) {
        case NM_FMT_R8_UNORM:
        case NM_FMT_R8_UNORM_SRGB:
        case NM_FMT_R8_SNORM:
        case NM_FMT_R8_UINT:
        case NM_FMT_R8_SINT:
        case NM_FMT_STENCIL8:
        case NM_FMT_R16_UNORM:
        case NM_FMT_R16_SNORM:
        case NM_FMT_DEPTH16_UNORM:
        case NM_FMT_R16_UINT:
        case NM_FMT_R16_SINT:
        case NM_FMT_R16_FLOAT:
        case NM_FMT_B5G6R5_UNORM:
        case NM_FMT_R32_UINT:
        case NM_FMT_R32_SINT:
        case NM_FMT_R32_FLOAT:
        case NM_FMT_DEPTH32_FLOAT:
        case NM_FMT_DEPTH32_FLOAT_STENCIL8:
        case NM_FMT_RG8_UNORM:
        case NM_FMT_RG8_UNORM_SRGB:
        case NM_FMT_RG8_SNORM:
        case NM_FMT_RG8_UINT:
        case NM_FMT_RG8_SINT:
        case NM_FMT_RG16_UNORM:
        case NM_FMT_RG16_SNORM:
        case NM_FMT_RG16_UINT:
        case NM_FMT_RG16_SINT:
        case NM_FMT_RG16_FLOAT:
        case NM_FMT_RG32_UINT:
        case NM_FMT_RG32_SINT:
        case NM_FMT_RG32_FLOAT:
        case NM_FMT_RG11B10_FLOAT:
        case NM_FMT_RGB9E5_FLOAT:
        case NM_FMT_BC4_R_UNORM:
        case NM_FMT_BC4_R_SNORM:
        case NM_FMT_BC5_RG_UNORM:
        case NM_FMT_BC5_RG_SNORM:
        case NM_FMT_BC6H_RGB_FLOAT:
        case NM_FMT_BC6H_RGB_UFLOAT:
        case NM_FMT_EAC_R11_UNORM:
        case NM_FMT_EAC_R11_SNORM:
        case NM_FMT_EAC_RG11_UNORM:
        case NM_FMT_EAC_RG11_SNORM:
        case NM_FMT_ETC2_RGB8:
        case NM_FMT_ETC2_RGB8_SRGB:
            base[3] = NMV2_A8XX_SWIZ_ONE;
            break;
        case NM_FMT_GBGR422:
        case NM_FMT_BGRG422:
            base[0] = NMV2_A8XX_SWIZ_Z;
            base[1] = NMV2_A8XX_SWIZ_X;
            base[2] = NMV2_A8XX_SWIZ_Y;
            base[3] = NMV2_A8XX_SWIZ_ONE;
            break;
        default:
            break;
    }
}

static enum nmv2_a8xx_tex_swiz map_tex_swizzle_a830(uint8_t s,
                                                    const enum nmv2_a8xx_tex_swiz base[4],
                                                    uint32_t channel) {
    switch (s) {
        case NM_A740_SWIZ_ZERO:  return NMV2_A8XX_SWIZ_ZERO;
        case NM_A740_SWIZ_ONE:   return NMV2_A8XX_SWIZ_ONE;
        case NM_A740_SWIZ_RED:   return base[0];
        case NM_A740_SWIZ_GREEN: return base[1];
        case NM_A740_SWIZ_BLUE:  return base[2];
        case NM_A740_SWIZ_ALPHA: return base[3];
        case NM_A740_SWIZ_DEFAULT:
        default:
            return base[channel & 3u];
    }
}

static float clamp_f32(float v, float lo, float hi) {
    if (!std::isfinite(v)) return lo;
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static enum nmv2_a6xx_tex_type map_tex_type_a830(uint32_t t, bool *is_cube_out) {
    if (is_cube_out) *is_cube_out = (t == NM_A740_TEX_CUBE);
    switch (t) {
        case NM_A740_TEX_1D:       return NMV2_TEX_1D;
        case NM_A740_TEX_CUBE:     return NMV2_TEX_CUBE;
        case NM_A740_TEX_3D:       return NMV2_TEX_3D;
        case NM_A740_TEX_BUFFER:   return NMV2_TEX_BUFFER;
        case NM_A740_TEX_2D:
        case NM_A740_TEX_2D_ARRAY:
        case NM_A740_TEX_2D_MS:
        default:                   return NMV2_TEX_2D;
    }
}

static enum nmv2_a6xx_tex_clamp map_addr_mode_a830(uint32_t m) {
    switch (m) {
        case NM_A740_ADDR_REPEAT:          return NMV2_TEX_REPEAT;
        case NM_A740_ADDR_MIRROR_REPEAT:   return NMV2_TEX_MIRROR_REPEAT;
        case NM_A740_ADDR_CLAMP_TO_BORDER: return NMV2_TEX_CLAMP_TO_BORDER;
        case NM_A740_ADDR_MIRROR_CLAMP:    return NMV2_TEX_MIRROR_CLAMP;
        default:                           return NMV2_TEX_CLAMP_TO_EDGE;
    }
}

static enum nmv2_a6xx_tex_aniso map_aniso_a830(uint32_t max_aniso) {
    if (max_aniso >= 16u) return NMV2_TEX_ANISO_16;
    if (max_aniso >= 8u)  return NMV2_TEX_ANISO_8;
    if (max_aniso >= 4u)  return NMV2_TEX_ANISO_4;
    if (max_aniso >= 2u)  return NMV2_TEX_ANISO_2;
    return NMV2_TEX_ANISO_1;
}

static enum nmv2_adreno_compare_func map_compare_a830(uint32_t fn) {
    switch (fn) {
        case NM_COMPARE_NEVER:         return NMV2_FUNC_NEVER;
        case NM_COMPARE_LESS:          return NMV2_FUNC_LESS;
        case NM_COMPARE_EQUAL:         return NMV2_FUNC_EQUAL;
        case NM_COMPARE_LESS_EQUAL:    return NMV2_FUNC_LEQUAL;
        case NM_COMPARE_GREATER:       return NMV2_FUNC_GREATER;
        case NM_COMPARE_NOT_EQUAL:     return NMV2_FUNC_NOTEQUAL;
        case NM_COMPARE_GREATER_EQUAL: return NMV2_FUNC_GEQUAL;
        default:                       return NMV2_FUNC_ALWAYS;
    }
}

static enum nmv2_a3xx_msaa_samples map_samples_a830(uint32_t s) {
    switch (s) {
        case 0u:
        case 1u: return NMV2_MSAA_ONE;
        case 2u: return NMV2_MSAA_TWO;
        case 4u: return NMV2_MSAA_FOUR;
        case 8u: return NMV2_MSAA_EIGHT;
        default: return NMV2_MSAA_ONE;
    }
}

} // namespace

extern "C" {

NmEmitStatus nm_a830_pack_buffer_descriptor(uint64_t gpu_va, uint64_t size_bytes,
                                            uint32_t out_dwords[16]) {
    if (!out_dwords || gpu_va == 0ULL || size_bytes == 0ULL) {
        return NM_EMIT_ERR_INVALID_ARGUMENT;
    }
    /* a8xx_descriptors.xml: A8XX_TEX_MEMOBJ DESC_BUFFER supports 2 GiB (0x40000000 16-bit elements),
     * storage_16bit=true, and zeroed DW4..DW15 (no A7xx DW7/8/11/12 emulation words).
     * Match descriptors_a740.cpp:794: round up to 4-byte granularity when 4B-aligned so 8/16-bit
     * lowered 32-bit SSBO atomic RMW on non-4B-multiple tail buffers never clips.
     */
    const uint64_t max_elems = UINT64_C(0x40000000);
    const uint64_t raw_elems = ((gpu_va & 3ULL) == 0ULL)
        ? (((size_bytes + 3ULL) / 4ULL) * 2ULL)
        : ((size_bytes + 1ULL) / 2ULL);
    const uint32_t num_elements = static_cast<uint32_t>(raw_elems > max_elems ? max_elems : raw_elems);

    std::memset(out_dwords, 0, sizeof(uint32_t) * 16u);
    out_dwords[0] = pm4_a830_pack_memobj_buf_dw0(gpu_va);
    out_dwords[1] = pm4_a830_pack_memobj_buf_dw1(gpu_va, 1u);
    out_dwords[2] = num_elements;
    out_dwords[3] = pm4_a830_pack_memobj_buf_dw3(
        PM4_A830_FMT_16_UINT,
        static_cast<uint32_t>(NMV2_SWAP_WZYX),
        PM4_A830_SWIZ_X, PM4_A830_SWIZ_Y, PM4_A830_SWIZ_Z, PM4_A830_SWIZ_W);
    return NM_EMIT_OK;
}

NmEmitStatus nm_a830_pack_ubo_descriptor(uint64_t gpu_va, uint64_t size_bytes,
                                         uint32_t out_dwords[16]) {
    if (!out_dwords || gpu_va == 0ULL || (gpu_va & 0xFULL) != 0ULL || size_bytes == 0ULL) {
        return NM_EMIT_ERR_INVALID_ARGUMENT;
    }
    const uint64_t vec4s_64 = (size_bytes + 15ULL) / 16ULL;
    const uint32_t vec4s = (vec4s_64 > 0x7FFFULL) ? 0x7FFFu : static_cast<uint32_t>(vec4s_64);
    std::memset(out_dwords, 0, sizeof(uint32_t) * 16u);
    out_dwords[0] = pm4_a830_pack_ubo_dw0(gpu_va);
    out_dwords[1] = pm4_a830_pack_ubo_dw1(gpu_va, vec4s);
    return NM_EMIT_OK;
}

NmEmitStatus nm_a830_compute_linear_mip_layout(uint32_t width0, uint32_t height0,
                                               uint16_t pixel_format, uint32_t mip_levels,
                                               uint32_t array_layers,
                                               NmA830LinearMipLayout *out_layout) {
    return nm_a830_compute_linear_mip_layout_ex(
        width0, height0, pixel_format, mip_levels, array_layers, 0u, out_layout);
}

NmEmitStatus nm_a830_compute_linear_mip_layout_ex(uint32_t width0, uint32_t height0,
                                                  uint16_t pixel_format, uint32_t mip_levels,
                                                  uint32_t array_layers, uint32_t pitch0_override,
                                                  NmA830LinearMipLayout *out_layout) {
    if (!out_layout || width0 == 0u || height0 == 0u ||
        mip_levels == 0u || mip_levels > NM_A740_MAX_MIP_LEVELS || array_layers == 0u) {
        return NM_EMIT_ERR_INVALID_ARGUMENT;
    }
    A830FmtMapping fm{};
    if (!map_pixel_format_a830(pixel_format, NM_LAYOUT_LINEAR, &fm) || fm.is_ycbcr_2plane) {
        return NM_EMIT_ERR_UNSUPPORTED_FEATURE;
    }
    if (pitch0_override != 0u) {
        const uint32_t nbx0 = fm.is_bc ? ceil_div_u32(width0, fm.bw) : width0;
        const uint64_t min_row = align_up_u64(static_cast<uint64_t>(nbx0) * fm.cpp, 64ULL);
        if ((pitch0_override & 63u) != 0u || static_cast<uint64_t>(pitch0_override) < min_row) {
            return NM_EMIT_ERR_INVALID_ALIGNMENT;
        }
    }

    std::memset(out_layout, 0, sizeof(*out_layout));
    out_layout->width0 = width0;
    out_layout->height0 = height0;
    out_layout->mip_levels = mip_levels;
    out_layout->array_layers = array_layers;
    out_layout->cpp = fm.cpp;
    out_layout->pitchalign_shift = 6u;

    uint64_t cur_off = 0ULL;
    uint32_t w = width0;
    uint32_t h = height0;
    for (uint32_t lvl = 0u; lvl < mip_levels; ++lvl) {
        const uint32_t nbx = fm.is_bc ? ceil_div_u32(w, fm.bw) : w;
        const uint32_t nby = fm.is_bc ? ceil_div_u32(h, fm.bh) : h;
        uint64_t pitch = align_up_u64(static_cast<uint64_t>(nbx) * fm.cpp, 64ULL);
        if (lvl == 0u && pitch0_override != 0u) {
            pitch = pitch0_override;
        }
        const uint64_t lvl_bytes = pitch * static_cast<uint64_t>(nby);
        if (pitch > UINT32_MAX || cur_off > UINT32_MAX || lvl_bytes > UINT32_MAX) {
            return NM_EMIT_ERR_BOUNDS_OVERFLOW;
        }
        out_layout->level_offset[lvl] = static_cast<uint32_t>(cur_off);
        out_layout->level_pitch[lvl] = static_cast<uint32_t>(pitch);
        out_layout->level_size[lvl] = static_cast<uint32_t>(lvl_bytes);
        cur_off += lvl_bytes;
        w = (w > 1u) ? (w >> 1u) : 1u;
        h = (h > 1u) ? (h >> 1u) : 1u;
    }

    const uint64_t layer_aligned = (array_layers > 1u)
        ? align_up_u64(cur_off, 4096ULL)
        : cur_off;
    if (layer_aligned > UINT32_MAX) {
        return NM_EMIT_ERR_BOUNDS_OVERFLOW;
    }
    out_layout->layer_size_bytes = static_cast<uint32_t>(layer_aligned);
    out_layout->total_bo_bytes = layer_aligned * static_cast<uint64_t>(array_layers);
    return NM_EMIT_OK;
}

/* UBWC 4.0 explicitly disabled (`ubwc = false`) for Stages A-B on Adreno 830. */
NmEmitStatus nm_a830_compute_ubwc4_layout(uint32_t width, uint32_t height,
                                          uint16_t pixel_format, uint32_t sample_count,
                                          uint32_t mip_levels, uint32_t layers,
                                          NmA830Ubwc4Layout *out_layout) {
    (void)width; (void)height; (void)pixel_format;
    (void)sample_count; (void)mip_levels; (void)layers;
    if (out_layout) std::memset(out_layout, 0, sizeof(*out_layout));
    return NM_EMIT_ERR_UNSUPPORTED_FEATURE;
}

NmEmitStatus nm_a830_validate_ubwc4_surface(uint64_t bo_va, uint64_t size_bytes,
                                            uint32_t check_size, uint32_t width,
                                            uint32_t height, uint32_t stride_bytes,
                                            uint16_t pixel_format, uint32_t sample_count,
                                            uint32_t mip_levels, uint32_t layers,
                                            NmA830Ubwc4Layout *out_layout) {
    (void)bo_va; (void)size_bytes; (void)check_size;
    (void)width; (void)height; (void)stride_bytes;
    (void)pixel_format; (void)sample_count; (void)mip_levels; (void)layers;
    if (out_layout) std::memset(out_layout, 0, sizeof(*out_layout));
    return NM_EMIT_ERR_UNSUPPORTED_FEATURE;
}

NmEmitStatus nm_a830_compute_tiled63_layout(uint32_t width, uint32_t height,
                                            uint16_t pixel_format, uint32_t sample_count,
                                            uint32_t layers, NmA830Tiled63Layout *out_layout) {
    if (!out_layout || width == 0u || height == 0u) {
        return NM_EMIT_ERR_INVALID_ARGUMENT;
    }
    const uint32_t samples = sample_count ? sample_count : 1u;
    const uint32_t nlayers = layers ? layers : 1u;
    if (samples != 1u && samples != 2u && samples != 4u && samples != 8u) {
        return NM_EMIT_ERR_INVALID_ARGUMENT;
    }
    A830FmtMapping fm{};
    if (!map_pixel_format_a830(pixel_format, NM_LAYOUT_TILED_6_3, &fm) || fm.is_ycbcr_2plane) {
        return NM_EMIT_ERR_UNSUPPORTED_FEATURE;
    }
    if (fm.is_bc && samples > 1u) {
        return NM_EMIT_ERR_UNSUPPORTED_FEATURE;
    }

    const uint32_t cpp = fm.cpp * samples;
    const uint32_t cpp_shift = ctz_u32(cpp);
    uint32_t pitchalign_rel = cpp_shift;
    uint32_t height_align = 16u;
    if ((fm.is_r8g8 && samples == 1u) || cpp == 1u) {
        pitchalign_rel = 1u;
        height_align = 32u;
    } else if (cpp == 2u) {
        pitchalign_rel = 2u;
    }
    const uint32_t pitch_align_bytes = 1u << (pitchalign_rel + 6u);
    const uint32_t nbx = fm.is_bc ? ceil_div_u32(width, fm.bw) : width;
    const uint32_t nby = fm.is_bc ? ceil_div_u32(height, fm.bh) : height;
    const uint64_t pitch_64 = align_up_u64(static_cast<uint64_t>(nbx) * cpp, pitch_align_bytes);
    if (pitch_64 > 0x3FFFC0ULL) {
        return NM_EMIT_ERR_BOUNDS_OVERFLOW;
    }
    const uint32_t pitch = static_cast<uint32_t>(pitch_64);
    const uint32_t h_aligned = align_up_u32(align_up_u32(nby, height_align), 4u);
    uint64_t layer_size = align_up_u64(
        static_cast<uint64_t>(h_aligned) * pitch,
        NM_A830_SURFACE_BASE_ALIGN);
    if (pixel_format == NM_FMT_DEPTH32_FLOAT_STENCIL8) {
        NmA830Tiled63Layout st_l{};
        NmEmitStatus sst = nm_a830_compute_tiled63_layout(width, height, NM_FMT_STENCIL8, samples, 1u, &st_l);
        if (sst != NM_EMIT_OK) return sst;
        layer_size += static_cast<uint64_t>(st_l.layer_size);
    }
    if (layer_size > UINT32_MAX) {
        return NM_EMIT_ERR_BOUNDS_OVERFLOW;
    }

    out_layout->cpp = cpp;
    out_layout->pitchalign_rel = pitchalign_rel;
    out_layout->pitch_align_bytes = pitch_align_bytes;
    out_layout->height_align = height_align;
    out_layout->pixel_pitch = pitch;
    out_layout->pixel_height_aligned = h_aligned;
    out_layout->layer_size = static_cast<uint32_t>(layer_size);
    out_layout->total_bo_bytes = layer_size * static_cast<uint64_t>(nlayers);
    return NM_EMIT_OK;
}

NmEmitStatus nm_a830_validate_tiled63_surface(uint64_t bo_va, uint64_t size_bytes,
                                              uint32_t check_size, uint32_t width,
                                              uint32_t height, uint32_t stride_bytes,
                                              uint16_t pixel_format, uint32_t sample_count,
                                              uint32_t layers, NmA830Tiled63Layout *out_layout) {
    if (bo_va == 0ULL || (bo_va & (NM_A830_SURFACE_BASE_ALIGN - 1u)) != 0ULL) {
        return NM_EMIT_ERR_INVALID_ALIGNMENT;
    }
    NmA830Tiled63Layout tmp{};
    NmA830Tiled63Layout *dst = out_layout ? out_layout : &tmp;
    NmEmitStatus st = nm_a830_compute_tiled63_layout(
        width, height, pixel_format, sample_count, layers, dst);
    if (st != NM_EMIT_OK) return st;
    if (stride_bytes < dst->pixel_pitch || (stride_bytes % dst->pitch_align_bytes) != 0u) {
        return NM_EMIT_ERR_INVALID_ALIGNMENT;
    }
    uint64_t effective_layer = align_up_u64(
        static_cast<uint64_t>(dst->pixel_height_aligned) * stride_bytes,
        NM_A830_SURFACE_BASE_ALIGN);
    if (pixel_format == NM_FMT_DEPTH32_FLOAT_STENCIL8) {
        NmA830Tiled63Layout st_l{};
        NmEmitStatus sst = nm_a830_compute_tiled63_layout(width, height, NM_FMT_STENCIL8, sample_count, 1u, &st_l);
        if (sst != NM_EMIT_OK) return sst;
        effective_layer += static_cast<uint64_t>(st_l.layer_size);
    }
    if (effective_layer > UINT32_MAX) return NM_EMIT_ERR_BOUNDS_OVERFLOW;
    const uint32_t nlayers = layers ? layers : 1u;
    const uint64_t total_req = effective_layer * static_cast<uint64_t>(nlayers);
    dst->pixel_pitch = stride_bytes;
    dst->layer_size = static_cast<uint32_t>(effective_layer);
    dst->total_bo_bytes = total_req;
    if (check_size != 0u && size_bytes < total_req) {
        return NM_EMIT_ERR_BOUNDS_OVERFLOW;
    }
    return NM_EMIT_OK;
}

NmEmitStatus nm_a830_compute_d32s8_stencil_plane(uint32_t width, uint32_t height,
                                                 uint32_t depth_stride_bytes, uint32_t sample_count,
                                                 uint64_t *out_stencil_offset,
                                                 NmA830Tiled63Layout *out_stencil_layout) {
    if (!out_stencil_offset || width == 0u || height == 0u) {
        return NM_EMIT_ERR_INVALID_ARGUMENT;
    }
    NmA830Tiled63Layout d_layout{};
    NmEmitStatus st = nm_a830_compute_tiled63_layout(
        width, height, NM_FMT_DEPTH32_FLOAT, sample_count, 1u, &d_layout);
    if (st != NM_EMIT_OK) return st;
    if (depth_stride_bytes != 0u) {
        if (depth_stride_bytes < d_layout.pixel_pitch ||
            (depth_stride_bytes % d_layout.pitch_align_bytes) != 0u) {
            return NM_EMIT_ERR_INVALID_ALIGNMENT;
        }
    } else {
        depth_stride_bytes = d_layout.pixel_pitch;
    }
    const uint64_t depth_plane_bytes = align_up_u64(
        static_cast<uint64_t>(d_layout.pixel_height_aligned) * depth_stride_bytes,
        NM_A830_SURFACE_BASE_ALIGN);
    NmA830Tiled63Layout s_layout{};
    st = nm_a830_compute_tiled63_layout(width, height, NM_FMT_STENCIL8, sample_count, 1u, &s_layout);
    if (st != NM_EMIT_OK) return st;
    *out_stencil_offset = depth_plane_bytes;
    if (out_stencil_layout) *out_stencil_layout = s_layout;
    return NM_EMIT_OK;
}

NmEmitStatus nm_a830_pack_texture_descriptor(const NmA830TextureDescParams *params,
                                             uint32_t out_dwords[16]) {
    return nm_a830_pack_texture_descriptor_ex(params, nullptr, 0.0f, out_dwords);
}

NmEmitStatus nm_a830_pack_texture_descriptor_ex(const NmA830TextureDescParams *params,
                                                const uint8_t swizzle_rgba[4],
                                                float min_lod_clamp,
                                                uint32_t out_dwords[16]) {
    if (!params || !out_dwords || params->gpu_va == 0ULL) {
        return NM_EMIT_ERR_INVALID_ARGUMENT;
    }
    /* Enforce Gen8 Stages A-B: UBWC 4.0 explicitly disabled. */
    if (params->layout == NM_LAYOUT_UBWC_4) {
        return NM_EMIT_ERR_UNSUPPORTED_FEATURE;
    }
    if (params->layout != NM_LAYOUT_LINEAR && params->layout != NM_LAYOUT_TILED_6_3) {
        return NM_EMIT_ERR_INVALID_ARGUMENT;
    }
    A830FmtMapping fm{};
    if (!map_pixel_format_a830(params->pixel_format, params->layout, &fm)) {
        return NM_EMIT_ERR_UNSUPPORTED_FEATURE;
    }

    enum nmv2_a8xx_tex_swiz base_swiz[4];
    format_default_swizzle_a830(params->pixel_format, base_swiz);
    /* fix9 (4 Carbon Q3 / SnapMetal a750_3d.cpp:1163-1176):
     * On Adreno Gen7/Gen8 TPL1, sampling native FMT6_A8_UNORM (0x02) can return 0 in .w.
     * Remap TPL1 texture sampling of A8_UNORM to FMT6_8_UNORM (0x03) + WZYX + base swizzle
     * (ZERO, ZERO, ZERO, X) before composing upper TextureView swizzles (ALPHA -> X).
     * Escape hatch: NATIVE_METAL_A8_NATIVE_FMT=1 restores FMT6_A8_UNORM.
     */
    static const bool sA8NativeFmt = []() {
        const char *e = std::getenv("NATIVE_METAL_A8_NATIVE_FMT");
        return e && e[0] != '\0' && e[0] != '0';
    }();
    if (!sA8NativeFmt && params->pixel_format == NM_FMT_A8_UNORM) {
        fm.hw_fmt = PM4_A830_FMT_8_UNORM;
        fm.swap = NMV2_SWAP_WZYX;
        base_swiz[0] = NMV2_A8XX_SWIZ_ZERO;
        base_swiz[1] = NMV2_A8XX_SWIZ_ZERO;
        base_swiz[2] = NMV2_A8XX_SWIZ_ZERO;
        base_swiz[3] = NMV2_A8XX_SWIZ_X;
    }
    const uint8_t default_swiz[4] = {0u, 0u, 0u, 0u};
    const uint8_t *swz = swizzle_rgba ? swizzle_rgba : default_swiz;
    const enum nmv2_a8xx_tex_swiz sx = map_tex_swizzle_a830(swz[0], base_swiz, 0u);
    const enum nmv2_a8xx_tex_swiz sy = map_tex_swizzle_a830(swz[1], base_swiz, 1u);
    const enum nmv2_a8xx_tex_swiz sz = map_tex_swizzle_a830(swz[2], base_swiz, 2u);
    const enum nmv2_a8xx_tex_swiz sw = map_tex_swizzle_a830(swz[3], base_swiz, 3u);

    /* Typed texture buffer (MTLTextureTypeTextureBuffer) -> A8XX_TEX_MEMOBJ DESC_BUFFER:
     * a8xx_descriptors.xml:47-69 uses byte-aligned INSTANCE_DESC_BASE_LO/HI (DW0..1),
     * TYPE=TEX_BUFFER & STRUCTSIZETEXELS=1 (DW1), contiguous 32-bit NUM_ELEMENTS (DW2),
     * FMT/SWAP/SWIZ (DW3), and zeroed DW4..15.
     */
    if (params->tex_type == NM_A740_TEX_BUFFER) {
        const uint32_t samples = params->sample_count ? params->sample_count : 1u;
        const uint32_t mips = params->mip_levels ? params->mip_levels : 1u;
        if (fm.is_ycbcr_2plane || fm.is_bc || fm.cpp == 0u ||
            params->layout != NM_LAYOUT_LINEAR || samples > 1u || mips > 1u) {
            return NM_EMIT_ERR_UNSUPPORTED_FEATURE;
        }
        if ((params->gpu_va % fm.cpp) != 0ULL) {
            return NM_EMIT_ERR_INVALID_ALIGNMENT;
        }
        const uint32_t elements = params->width;
        if (elements == 0u) {
            return NM_EMIT_ERR_INVALID_ARGUMENT;
        }
        std::memset(out_dwords, 0, sizeof(uint32_t) * 16u);
        out_dwords[0] = pm4_a830_pack_memobj_buf_dw0(params->gpu_va);
        out_dwords[1] = pm4_a830_pack_memobj_buf_dw1(params->gpu_va, 1u);
        out_dwords[2] = elements;
        out_dwords[3] = pm4_a830_pack_memobj_buf_dw3(
            fm.hw_fmt, static_cast<uint32_t>(fm.swap),
            static_cast<uint32_t>(sx), static_cast<uint32_t>(sy),
            static_cast<uint32_t>(sz), static_cast<uint32_t>(sw));
        return NM_EMIT_OK;
    }

    if (params->width == 0u || params->height == 0u || params->width > 16384u ||
        params->height > 16384u || params->depth_or_layers == 0u || params->mip_levels == 0u ||
        params->mip_levels > NM_A740_MAX_MIP_LEVELS) {
        return NM_EMIT_ERR_INVALID_ARGUMENT;
    }
    if ((params->gpu_va & 63ULL) != 0ULL) {
        return NM_EMIT_ERR_INVALID_ALIGNMENT;
    }

    uint32_t pitch = params->stride_bytes;
    uint32_t pitchalign = 0u; /* log2(align_bytes) - 6: 0 => 64B linear alignment */
    uint32_t min_slice_sz = 0u;
    uint32_t array_pitch = params->array_pitch_bytes;
    const enum nmv2_a6xx_tile_mode tile_mode =
        (params->layout == NM_LAYOUT_TILED_6_3) ? NMV2_TILE6_3 : NMV2_TILE6_LINEAR;

    bool is_cube = false;
    const enum nmv2_a6xx_tex_type hw_type = map_tex_type_a830(params->tex_type, &is_cube);
    if (is_cube && (params->depth_or_layers % 6u) != 0u) {
        return NM_EMIT_ERR_INVALID_ARGUMENT;
    }
    const uint32_t hw_depth = is_cube
        ? ((params->depth_or_layers / 6u) > 0u ? (params->depth_or_layers / 6u) : 1u)
        : params->depth_or_layers;
    const bool single_layer_2d =
        params->depth_or_layers <= 1u &&
        params->tex_type != NM_A740_TEX_3D && params->tex_type != NM_A740_TEX_CUBE;
    if (array_pitch != 0u && (array_pitch & 0xFFFu) != 0u) {
        if (single_layer_2d) {
            array_pitch = 0u;
        } else {
            return NM_EMIT_ERR_INVALID_ALIGNMENT;
        }
    }

    if (params->layout == NM_LAYOUT_TILED_6_3) {
        NmA830Tiled63Layout t63{};
        NmEmitStatus st = nm_a830_validate_tiled63_surface(
            params->gpu_va, 0ULL, 0u, params->width, params->height, params->stride_bytes,
            params->pixel_format, params->sample_count, params->depth_or_layers, &t63);
        if (st != NM_EMIT_OK) return st;
        pitch = t63.pixel_pitch;
        pitchalign = t63.pitchalign_rel;
        if (array_pitch == 0u) array_pitch = t63.layer_size;
        /* Mesa fd6_view.cc:415-417: MIN_ARRAY_SLICE_OFFSET is only set for 3D views. */
        min_slice_sz = (hw_type == NMV2_TEX_3D) ? 4096u : 0u;
    } else {
        if (pitch == 0u) {
            const uint32_t nbx = fm.is_bc ? ceil_div_u32(params->width, fm.bw) : params->width;
            pitch = align_up_u32(nbx * fm.cpp, 64u);
        }
        if ((pitch & 63u) != 0u) {
            return NM_EMIT_ERR_INVALID_ALIGNMENT;
        }
        if (array_pitch == 0u) {
            if (!fm.is_ycbcr_2plane && params->mip_levels > 1u) {
                NmA830LinearMipLayout mip_l{};
                if (nm_a830_compute_linear_mip_layout_ex(
                        params->width, params->height, params->pixel_format,
                        params->mip_levels, params->depth_or_layers, pitch, &mip_l) == NM_EMIT_OK) {
                    array_pitch = mip_l.layer_size_bytes;
                }
            }
            if (array_pitch == 0u) {
                const uint32_t nby = fm.is_bc ? ceil_div_u32(params->height, fm.bh) : params->height;
                array_pitch = align_up_u32(pitch * nby, 4096u);
            }
        }
        /* Mesa fd6_view.cc:415-417: MIN_ARRAY_SLICE_OFFSET is only set for 3D views. */
        min_slice_sz = (hw_type == NMV2_TEX_3D) ? 4096u : 0u;
    }

    /* Mesa fd6_format_table.c:392-397 (fd6_pipe2swap): CCU/A2D always uses WZYX when tiled,
     * so TPL1 MUST also use WZYX on TILE6_3 to prevent R<->B swap on BGRA8 textures.
     */
    const enum nmv2_a3xx_color_swap eff_swap =
        (tile_mode != NMV2_TILE6_LINEAR) ? NMV2_SWAP_WZYX : fm.swap;
    /* Mesa fd6_layout.c:163-173 & freedreno_layout.h:266-273: compute_tiled63_layout never
     * falls back to linear for narrow textures or mip tails, so TILE_ALL must be 1 for every
     * TILE6_3 surface (both color and depth) to prevent TPL1 sampling narrow levels as LINEAR. */
    const uint32_t tile_all = (tile_mode == NMV2_TILE6_3) ? 1u : 0u;
    /* Mesa a8xx_descriptors.xml:96 & fd6_gmem.cc:464: TEX_LINE_OFFSET is in BITS (pitch * 8)! */
    const uint32_t tex_line_offset_bits = pitch * 8u;

    std::memset(out_dwords, 0, sizeof(uint32_t) * 16u);
    out_dwords[0] = nmv2_a8xx_tex_memobj_0(params->gpu_va);
    out_dwords[1] = nmv2_a8xx_tex_memobj_1(params->gpu_va, hw_type, hw_depth);
    out_dwords[2] = nmv2_a8xx_tex_memobj_2(
        params->width, params->height, map_samples_a830(params->sample_count));
    out_dwords[3] = nmv2_a8xx_tex_memobj_3(
        static_cast<enum nmv2_a6xx_format>(fm.hw_fmt), eff_swap, sx, sy, sz, sw);
    out_dwords[4] = nmv2_a8xx_tex_memobj_4(
        tile_mode, 0u /* flag_en = false */, 0u, tile_all, fm.srgb ? 1u : 0u,
        fm.is_ycbcr_2plane ? params->plane1_gpu_va : 0ULL);

    if (fm.is_ycbcr_2plane) {
        if (params->plane1_gpu_va == 0ULL || (params->plane1_gpu_va & 63ULL) != 0ULL ||
            params->plane1_stride_bytes == 0u || (params->plane1_stride_bytes & 63u) != 0u) {
            return NM_EMIT_ERR_INVALID_ALIGNMENT;
        }
        /* DW5: BASE_U_HI for multiplanar (UV_PITCH is in DW9[26:17]) */
        out_dwords[5] = static_cast<uint32_t>((params->plane1_gpu_va >> 32u) & 0x1FFFFULL);
        out_dwords[6] = nmv2_a8xx_tex_memobj_6(tex_line_offset_bits, pitchalign, 0u);
        out_dwords[7] =
            ((params->chroma_midpoint_x & 0x3u) << 24u) |
            ((params->chroma_midpoint_y & 0x3u) << 26u);
        out_dwords[8] = static_cast<uint32_t>(((params->plane1_gpu_va >> 6u) & 0x03FFFFFFULL) << 6u);
        out_dwords[9] =
            static_cast<uint32_t>((params->plane1_gpu_va >> 32u) & 0x1FFFFULL) |
            (((params->plane1_stride_bytes >> 6u) & 0x3FFu) << 17u);
    } else {
        out_dwords[5] = 0u;
        out_dwords[6] = nmv2_a8xx_tex_memobj_6(
            tex_line_offset_bits, pitchalign, params->mip_levels - 1u);
        out_dwords[7] = nmv2_a8xx_tex_memobj_7(array_pitch, 0u, min_slice_sz);
        out_dwords[8] = 0u;
        const uint32_t min_lod_bits = ufixed_from_float(min_lod_clamp, 4u, 8u);
        out_dwords[9] = (min_lod_bits & 0xFFFu) << 19u;
    }
    return NM_EMIT_OK;
}

NmEmitStatus nm_a830_pack_sampler_descriptor(const NmA830SamplerDescParams *params,
                                             uint32_t out_dwords[16]) {
    if (!params || !out_dwords) {
        return NM_EMIT_ERR_INVALID_ARGUMENT;
    }
    std::memset(out_dwords, 0, sizeof(uint32_t) * 16u);
    const bool use_aniso = (params->max_anisotropy > 1u && !params->unnormalized_coords);
    const enum nmv2_a6xx_tex_filter mag = use_aniso
        ? NMV2_TEX_ANISO
        : ((params->mag_filter == NM_A740_FILTER_LINEAR) ? NMV2_TEX_LINEAR : NMV2_TEX_NEAREST);
    const enum nmv2_a6xx_tex_filter min = use_aniso
        ? NMV2_TEX_ANISO
        : ((params->min_filter == NM_A740_FILTER_LINEAR) ? NMV2_TEX_LINEAR : NMV2_TEX_NEAREST);
    const uint32_t mip_linear = (params->mip_filter == NM_A740_MIP_LINEAR) ? 1u : 0u;
    const uint32_t mip_dis = (params->mip_filter == NM_A740_MIP_NONE) ? 1u : 0u;
    const enum nmv2_a6xx_fast_border_color fbc =
        (params->border_color == NM_A740_BORDER_OPAQUE_WHITE) ? NMV2_BORDER_COLOR_1_1_1_1 :
        (params->border_color == NM_A740_BORDER_OPAQUE_BLACK) ? NMV2_BORDER_COLOR_0_0_0_1 :
                                                                NMV2_BORDER_COLOR_0_0_0_0;

    /* Clamp LOD fields strictly to 12-bit 4.8 ufixed [0, 4095/256] and 13-bit s4.8 [-16, 4095/256]
     * (Mesa tu_sampler.cc:110-111); without clamping, 16.0f/FLT_MAX wraps to 0!
     * For MIP_NONE or unnormalized coordinates, clamp [min_lod, max_lod] to [0.0, 0.25]
     * (Snapintosh a8xx_sampler.c:91-93 & descriptors_a740.cpp:1234).
     */
    constexpr float kMaxLodU48 = 4095.0f / 256.0f;
    float lod_min = clamp_f32(params->lod_min_clamp, 0.0f, kMaxLodU48);
    float lod_max = clamp_f32(params->lod_max_clamp, 0.0f, kMaxLodU48);
    if (params->mip_filter == NM_A740_MIP_NONE || params->unnormalized_coords != 0u) {
        lod_min = 0.0f;
        lod_max = 0.25f;
    } else if (lod_max < lod_min) {
        lod_max = lod_min;
    }
    const float lod_bias = clamp_f32(params->lod_bias, -16.0f, kMaxLodU48);

    out_dwords[0] = nmv2_a8xx_tex_samp_0(
        mip_linear, mip_dis, mag, min,
        map_addr_mode_a830(params->addr_s),
        map_addr_mode_a830(params->addr_t),
        map_addr_mode_a830(params->addr_r),
        lod_bias,
        use_aniso ? map_aniso_a830(params->max_anisotropy) : NMV2_TEX_ANISO_1);
    out_dwords[1] = nmv2_a8xx_tex_samp_1(
        lod_max, lod_min,
        NMV2_REDUCTION_MODE_AVERAGE,
        params->compare_enable ? map_compare_a830(params->compare_func) : NMV2_FUNC_NEVER,
        params->chroma_linear ? 1u : 0u,
        0u,
        params->unnormalized_coords ? 1u : 0u);
    out_dwords[2] = nmv2_a8xx_tex_samp_2(1u, fbc, 0u);
    out_dwords[3] = nmv2_a8xx_tex_samp_3();
    return NM_EMIT_OK;
}

/* --- Drop-in nm_a740_* C ABI aliases for UniXNU-NativeMetal integration --- */
NmEmitStatus nm_a740_pack_buffer_descriptor(uint64_t gpu_va, uint64_t size_bytes,
                                            uint32_t out_dwords[16]) {
    return nm_a830_pack_buffer_descriptor(gpu_va, size_bytes, out_dwords);
}

NmEmitStatus nm_a740_pack_ubo_descriptor(uint64_t gpu_va, uint64_t size_bytes,
                                         uint32_t out_dwords[16]) {
    return nm_a830_pack_ubo_descriptor(gpu_va, size_bytes, out_dwords);
}

NmEmitStatus nm_a740_compute_linear_mip_layout(uint32_t width0, uint32_t height0,
                                               uint16_t pixel_format, uint32_t mip_levels,
                                               uint32_t array_layers,
                                               NmA740LinearMipLayout *out_layout) {
    return nm_a830_compute_linear_mip_layout(width0, height0, pixel_format, mip_levels,
                                             array_layers, out_layout);
}

NmEmitStatus nm_a740_compute_linear_mip_layout_ex(uint32_t width0, uint32_t height0,
                                                  uint16_t pixel_format, uint32_t mip_levels,
                                                  uint32_t array_layers, uint32_t pitch0_override,
                                                  NmA740LinearMipLayout *out_layout) {
    return nm_a830_compute_linear_mip_layout_ex(width0, height0, pixel_format, mip_levels,
                                                array_layers, pitch0_override, out_layout);
}

NmEmitStatus nm_a740_compute_ubwc4_layout(uint32_t width, uint32_t height,
                                          uint16_t pixel_format, uint32_t sample_count,
                                          uint32_t mip_levels, uint32_t layers,
                                          NmA740Ubwc4Layout *out_layout) {
    return nm_a830_compute_ubwc4_layout(width, height, pixel_format, sample_count,
                                        mip_levels, layers, out_layout);
}

NmEmitStatus nm_a740_validate_ubwc4_surface(uint64_t bo_va, uint64_t size_bytes,
                                            uint32_t check_size, uint32_t width,
                                            uint32_t height, uint32_t stride_bytes,
                                            uint16_t pixel_format, uint32_t sample_count,
                                            uint32_t mip_levels, uint32_t layers,
                                            NmA740Ubwc4Layout *out_layout) {
    return nm_a830_validate_ubwc4_surface(bo_va, size_bytes, check_size, width, height,
                                          stride_bytes, pixel_format, sample_count,
                                          mip_levels, layers, out_layout);
}

NmEmitStatus nm_a740_compute_tiled63_layout(uint32_t width, uint32_t height,
                                            uint16_t pixel_format, uint32_t sample_count,
                                            uint32_t layers, NmA740Tiled63Layout *out_layout) {
    return nm_a830_compute_tiled63_layout(width, height, pixel_format, sample_count,
                                          layers, out_layout);
}

NmEmitStatus nm_a740_validate_tiled63_surface(uint64_t bo_va, uint64_t size_bytes,
                                              uint32_t check_size, uint32_t width,
                                              uint32_t height, uint32_t stride_bytes,
                                              uint16_t pixel_format, uint32_t sample_count,
                                              uint32_t layers, NmA740Tiled63Layout *out_layout) {
    return nm_a830_validate_tiled63_surface(bo_va, size_bytes, check_size, width, height,
                                            stride_bytes, pixel_format, sample_count,
                                            layers, out_layout);
}

NmEmitStatus nm_a740_compute_d32s8_stencil_plane(uint32_t width, uint32_t height,
                                                 uint32_t depth_stride_bytes, uint32_t sample_count,
                                                 uint64_t *out_stencil_offset,
                                                 NmA740Tiled63Layout *out_stencil_layout) {
    return nm_a830_compute_d32s8_stencil_plane(width, height, depth_stride_bytes, sample_count,
                                               out_stencil_offset, out_stencil_layout);
}

NmEmitStatus nm_a740_pack_texture_descriptor(const NmA740TextureDescParams *params,
                                             uint32_t out_dwords[16]) {
    return nm_a830_pack_texture_descriptor(params, out_dwords);
}

NmEmitStatus nm_a740_pack_texture_descriptor_ex(const NmA740TextureDescParams *params,
                                                const uint8_t swizzle_rgba[4],
                                                float min_lod_clamp,
                                                uint32_t out_dwords[16]) {
    return nm_a830_pack_texture_descriptor_ex(params, swizzle_rgba, min_lod_clamp, out_dwords);
}

NmEmitStatus nm_a830_pack_null_texture_descriptor(uint32_t out_dwords[16]) {
    if (!out_dwords) {
        return NM_EMIT_ERR_INVALID_ARGUMENT;
    }
    std::memset(out_dwords, 0, sizeof(uint32_t) * 16u);
    // Gen8 A8XX_TEX_MEMOBJ DESC_BUFFER null descriptor (a8xx_descriptors.xml:44-70):
    // BASE=0, TYPE=TEX_BUFFER, STRUCTSIZETEXELS=1, NUM_ELEMENTS=0, FMT_8_8_8_8_UNORM,
    // SWAP=WZYX, A8XX shifted SWIZ_ZERO (1) x4 -> returns (0,0,0,0) & resinfo=0 with 0 memory reads.
    out_dwords[0] = pm4_a830_pack_memobj_buf_dw0(0ULL);
    out_dwords[1] = pm4_a830_pack_memobj_buf_dw1(0ULL, 1u);
    out_dwords[2] = 0u;
    out_dwords[3] = pm4_a830_pack_memobj_buf_dw3(
        PM4_A830_FMT_8_8_8_8_UNORM,
        static_cast<uint32_t>(NMV2_SWAP_WZYX),
        PM4_A830_SWIZ_ZERO, PM4_A830_SWIZ_ZERO,
        PM4_A830_SWIZ_ZERO, PM4_A830_SWIZ_ZERO);
    return NM_EMIT_OK;
}

NmEmitStatus nm_a740_pack_null_texture_descriptor(uint32_t out_dwords[16]) {
    return nm_a830_pack_null_texture_descriptor(out_dwords);
}

NmEmitStatus nm_a740_pack_sampler_descriptor(const NmA740SamplerDescParams *params,
                                             uint32_t out_dwords[16]) {
    return nm_a830_pack_sampler_descriptor(params, out_dwords);
}

} // extern "C"
