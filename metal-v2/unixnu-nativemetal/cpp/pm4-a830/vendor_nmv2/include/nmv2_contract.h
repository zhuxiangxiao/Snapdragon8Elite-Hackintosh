/* SPDX-License-Identifier: MIT */
/*
 * nmv2_contract.h — Canonical cross-module ABI for NativeAdrenoMetalV2
 *
 * Shared contract across:
 *   1. air_to_nir  (Apple AIR / metallib -> NIR + reflection metadata)
 *   2. ir3_gen8    (NIR -> Adreno Gen8 A830 ir3 machine code + register metadata)
 *   3. pm4_a830    (Direct PM4 Type4/Type7 command stream + PianoA830 ABI v2)
 *   4. metal_spi   (Objective-C++ ARC Metal SPI + M1 CLI / M3 GPUBundle)
 *
 * Target Hardware: Qualcomm Snapdragon 8 Elite (SM8750) Adreno 830 Gen8
 *   chip_id: 0x44050001 / 0xFFFF44050000 ("qcom,adreno-gpu-gen8-0-1")
 *   OS:      macOS 27.3 (26C5035r) arm64e / PianoA830 UserClient ABI v2 (0x4147)
 */

#ifndef NMV2_CONTRACT_H
#define NMV2_CONTRACT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* -------------------------------------------------------------------------- */
/* Hardware, ABI & Capacity Constants                                         */
/* -------------------------------------------------------------------------- */

#define NMV2_A830_CHIP_ID      0x44050001ULL
#define NMV2_A830_CHIP_ID_ALT  0xFFFF44050000ULL
#define NMV2_A830_GEN          8u
#define NMV2_ABI_VERSION       2u
#define NMV2_IOKIT_OPEN_TYPE          0x4147u
#define NMV2_IOKIT_HANDOFF_OPEN_TYPE  0x4148u /* display-hold service connection */
#define NMV2_IOKIT_SEL_DISPLAY_HOLD   17u     /* AGXAccelerator selector 17 */
#define NMV2_IOKIT_FENCE_PAGE_TYPE    0x464Eu /* 'FN' retired-fence memstore */
#define NMV2_FENCE_PAGE_MAGIC         0x464E4331u /* 'FNC1' */
#define NMV2_FENCE_PAGE_VERSION       2u
#define NMV2_TUNNEL_MAGIC             0x4E544E4Cu /* 'NTNL' */

#define NMV2_DISPLAY_HOLD_RELEASE     0u
#define NMV2_DISPLAY_HOLD_ACQUIRE     1u
#define NMV2_DISPLAY_HOLD_PING        2u

#define NMV2_MAX_BINDINGS      32u
#define NMV2_MAX_IO            34u
#define NMV2_MAX_COLOR_RTS     8u
#define NMV2_MAX_UBO_RANGES    32u
#define NMV2_UBO_BINDING_DRIVER_PARAMS 0xFFFFFFFFu /* Mesa ir3 driver_params_ubo range (not an app buffer) */
#define NMV2_MAX_VERTEX_BUFS   8u
#define NMV2_MAX_STAGE_BUFFERS 31u
#define NMV2_MAX_STAGE_TEXTURES 16u
#define NMV2_MAX_FUNC_CONSTANTS 64u
#define NMV2_A830_GMEM_BYTES   (12u * 1024u * 1024u) /* 12 MiB Adreno 830 GMEM */
#define NMV2_CONTRACT_REVISION  4u
#define NMV2_MAX_STAGE_SAMPLERS 16u
#define NMV2_BARRIER_BUFFERS    (1u << 0)
#define NMV2_BARRIER_TEXTURES   (1u << 1)
#define NMV2_BARRIER_FB_FETCH    (1u << 2) /* Stage C-C3 2b (Q3): fb_fetch read-after-write CCU color barrier */
#define NMV2_MAX_ERROR_MSG     256u

/* Surface / attachment flags (additive M3; bit 0 reserved for UBWC in pm4_a830) */
#define NMV2_SURFACE_FLAG_MEMORYLESS (1u << 1) /* MTLStorageModeMemoryless (no backing BO) */
#define NMV2_SURFACE_FLAG_TRANSIENT  (1u << 2) /* transient render target */

/* Render pass flags (additive M3) */
#define NMV2_RP_FLAG_ALLOW_GMEM      (1u << 0) /* enable GMEM binning planner */
#define NMV2_RP_FLAG_TILE_CULL       (1u << 1) /* enable A8XX render-area tile cull */
#define NMV2_RP_FLAG_HAS_RESOLVE     (1u << 2) /* pass contains MSAA resolve */
#define NMV2_RP_FLAG_HAS_QUERIES     (1u << 3) /* pass contains occlusion/timestamp queries */
#define NMV2_RP_FLAG_SECONDARY       (1u << 4) /* secondary / non-primary command buffer */
#define NMV2_RP_FLAG_USES_FB_FETCH   (1u << 5) /* Stage C-C3: framebuffer fetch (WS) forces GMEM binning */
#define NMV2_RP_FLAG_DEFER_SYSMEM_END_FLUSH (1u << 6) /* fix10 Q3b: defer SYSMEM rp_end UCHE clean/inv+WMW+WFI */

/* -------------------------------------------------------------------------- */
/* Status & Core Enumerations                                                 */
/* -------------------------------------------------------------------------- */

typedef enum nmv2_status {
    NMV2_OK              = 0,
    NMV2_ERR_INVALID_ARG = 1,
    NMV2_ERR_UNSUPPORTED = 2,
    NMV2_ERR_PARSE       = 3,
    NMV2_ERR_COMPILE     = 4,
    NMV2_ERR_OOM         = 5,
    NMV2_ERR_CAPACITY    = 6,
    NMV2_ERR_TRANSPORT   = 7,
    NMV2_ERR_TIMEOUT     = 8,
    NMV2_ERR_GPU_FAULT   = 9,
    NMV2_ERR_NOT_READY   = 10
} nmv2_status_t;

typedef enum nmv2_stage {
    NMV2_STAGE_VERTEX   = 0,
    NMV2_STAGE_FRAGMENT = 1,
    NMV2_STAGE_COMPUTE  = 2
} nmv2_stage_t;

/* Values match Apple MTLPixelFormat constants for supported formats. */
typedef enum nmv2_pixel_format {
    NMV2_FMT_INVALID         = 0,
    NMV2_FMT_A8_UNORM        = 1,
    NMV2_FMT_R8_UNORM        = 10,
    NMV2_FMT_R8_SNORM        = 12,
    NMV2_FMT_R8_UINT         = 13,
    NMV2_FMT_R8_SINT         = 14,
    NMV2_FMT_R16_UNORM       = 20,
    NMV2_FMT_R16_SNORM       = 22,
    NMV2_FMT_R16_UINT        = 23,
    NMV2_FMT_R16_SINT        = 24,
    NMV2_FMT_R16_FLOAT       = 25,
    NMV2_FMT_RG8_UNORM       = 30,
    NMV2_FMT_RG8_SNORM       = 32,
    NMV2_FMT_RG8_UINT        = 33,
    NMV2_FMT_RG8_SINT        = 34,
    NMV2_FMT_R32_UINT        = 53,
    NMV2_FMT_R32_SINT        = 54,
    NMV2_FMT_R32_FLOAT       = 55,
    NMV2_FMT_RG16_UNORM      = 60,
    NMV2_FMT_RG16_SNORM      = 62,
    NMV2_FMT_RG16_UINT       = 63,
    NMV2_FMT_RG16_SINT       = 64,
    NMV2_FMT_RG16_FLOAT      = 65,
    NMV2_FMT_RGBA8_UNORM     = 70,
    NMV2_FMT_RGBA8_SRGB      = 71,
    NMV2_FMT_RGBA8_SNORM     = 72,
    NMV2_FMT_RGBA8_UINT      = 73,
    NMV2_FMT_RGBA8_SINT      = 74,
    NMV2_FMT_BGRA8_UNORM     = 80,
    NMV2_FMT_BGRA8_SRGB      = 81,
    NMV2_FMT_RGB10A2_UNORM   = 90,
    NMV2_FMT_RGB10A2_UINT    = 91,
    NMV2_FMT_RG11B10_FLOAT   = 92,
    NMV2_FMT_BGR10A2_UNORM   = 94,
    NMV2_FMT_RG32_UINT       = 103,
    NMV2_FMT_RG32_SINT       = 104,
    NMV2_FMT_RG32_FLOAT      = 105,
    NMV2_FMT_RGBA16_UNORM    = 110,
    NMV2_FMT_RGBA16_SNORM    = 112,
    NMV2_FMT_RGBA16_UINT     = 113,
    NMV2_FMT_RGBA16_SINT     = 114,
    NMV2_FMT_RGBA16_FLOAT    = 115,
    NMV2_FMT_RGBA32_UINT     = 123,
    NMV2_FMT_RGBA32_SINT     = 124,
    NMV2_FMT_RGBA32_FLOAT    = 125,
    NMV2_FMT_DEPTH16_UNORM   = 250,
    NMV2_FMT_DEPTH32_FLOAT   = 252,
    NMV2_FMT_STENCIL8        = 253,
    NMV2_FMT_DEPTH32_STENCIL8 = 260,
    /* Stage C C.4 (§3.2): XR10 extended-range formats (Apple MTLPixelFormat
     * parity). Tail-append; existing values untouched. */
    NMV2_FMT_BGRA10_XR        = 552,
    NMV2_FMT_BGRA10_XR_SRGB   = 553,
    NMV2_FMT_BGR10_XR         = 554,
    NMV2_FMT_BGR10_XR_SRGB    = 555,
    /* fix14 §1A.2: Adreno 830 TPL1 native ASTC 2D (LDR / sRGB / HDR), all 14 standard block
     * sizes. Values keep exact `MTLPixelFormat` / `NM_FMT_ASTC_*` parity (186..200 sRGB,
     * 204..218 LDR, 222..236 HDR) so the same numeric format id flows through ObjC -> Rust ->
     * pm4-a830 without a second translation table. Every ASTC block is 16 bytes. */
    NMV2_FMT_ASTC_4X4_SRGB    = 186,
    NMV2_FMT_ASTC_5X4_SRGB    = 187,
    NMV2_FMT_ASTC_5X5_SRGB    = 188,
    NMV2_FMT_ASTC_6X5_SRGB    = 189,
    NMV2_FMT_ASTC_6X6_SRGB    = 190,
    NMV2_FMT_ASTC_8X5_SRGB    = 192,
    NMV2_FMT_ASTC_8X6_SRGB    = 193,
    NMV2_FMT_ASTC_8X8_SRGB    = 194,
    NMV2_FMT_ASTC_10X5_SRGB   = 195,
    NMV2_FMT_ASTC_10X6_SRGB   = 196,
    NMV2_FMT_ASTC_10X8_SRGB   = 197,
    NMV2_FMT_ASTC_10X10_SRGB  = 198,
    NMV2_FMT_ASTC_12X10_SRGB  = 199,
    NMV2_FMT_ASTC_12X12_SRGB  = 200,
    NMV2_FMT_ASTC_4X4_LDR     = 204,
    NMV2_FMT_ASTC_5X4_LDR     = 205,
    NMV2_FMT_ASTC_5X5_LDR     = 206,
    NMV2_FMT_ASTC_6X5_LDR     = 207,
    NMV2_FMT_ASTC_6X6_LDR     = 208,
    NMV2_FMT_ASTC_8X5_LDR     = 210,
    NMV2_FMT_ASTC_8X6_LDR     = 211,
    NMV2_FMT_ASTC_8X8_LDR     = 212,
    NMV2_FMT_ASTC_10X5_LDR    = 213,
    NMV2_FMT_ASTC_10X6_LDR    = 214,
    NMV2_FMT_ASTC_10X8_LDR    = 215,
    NMV2_FMT_ASTC_10X10_LDR   = 216,
    NMV2_FMT_ASTC_12X10_LDR   = 217,
    NMV2_FMT_ASTC_12X12_LDR   = 218,
    NMV2_FMT_ASTC_4X4_HDR     = 222,
    NMV2_FMT_ASTC_5X4_HDR     = 223,
    NMV2_FMT_ASTC_5X5_HDR     = 224,
    NMV2_FMT_ASTC_6X5_HDR     = 225,
    NMV2_FMT_ASTC_6X6_HDR     = 226,
    NMV2_FMT_ASTC_8X5_HDR     = 228,
    NMV2_FMT_ASTC_8X6_HDR     = 229,
    NMV2_FMT_ASTC_8X8_HDR     = 230,
    NMV2_FMT_ASTC_10X5_HDR    = 231,
    NMV2_FMT_ASTC_10X6_HDR    = 232,
    NMV2_FMT_ASTC_10X8_HDR    = 233,
    NMV2_FMT_ASTC_10X10_HDR   = 234,
    NMV2_FMT_ASTC_12X10_HDR   = 235,
    NMV2_FMT_ASTC_12X12_HDR   = 236
} nmv2_pixel_format_t;

/* Stage C C.4 (§3.2): XR10 lowering class (air2ir3 FORMATS.md §2/§3 parity).
 * 0 = native (no XR lowering), 1 = BGR32 (554), 2 = BGRA64 (552),
 * 5 = sRGB XR (553/555: compiler refuses direct NIR lowering -> RGBA16Float
 * shadow + conversion blit). */
typedef enum nmv2_xr_class {
    NMV2_XR_CLASS_NATIVE = 0,
    NMV2_XR_CLASS_BGR32  = 1,
    NMV2_XR_CLASS_BGRA64 = 2,
    NMV2_XR_CLASS_SRGB   = 5
} nmv2_xr_class_t;

typedef enum nmv2_load_action {
    NMV2_LOAD_DONT_CARE = 0,
    NMV2_LOAD_LOAD      = 1,
    NMV2_LOAD_CLEAR     = 2
} nmv2_load_action_t;

typedef enum nmv2_store_action {
    NMV2_STORE_DONT_CARE           = 0,
    NMV2_STORE_STORE               = 1,
    NMV2_STORE_MULTISAMPLE_RESOLVE = 2,
    NMV2_STORE_STORE_AND_RESOLVE   = 3
} nmv2_store_action_t;

typedef enum nmv2_primitive_type {
    NMV2_PRIM_POINT          = 0,
    NMV2_PRIM_LINE           = 1,
    NMV2_PRIM_LINE_STRIP     = 2,
    NMV2_PRIM_TRIANGLE       = 3,
    NMV2_PRIM_TRIANGLE_STRIP = 4
} nmv2_primitive_type_t;

typedef enum nmv2_cull_mode {
    NMV2_CULL_NONE  = 0,
    NMV2_CULL_FRONT = 1,
    NMV2_CULL_BACK  = 2
} nmv2_cull_mode_t;

typedef enum nmv2_winding {
    NMV2_WINDING_CW  = 0,
    NMV2_WINDING_CCW = 1
} nmv2_winding_t;

typedef enum nmv2_binding_kind {
    NMV2_BIND_CONST_BUFFER  = 0,
    NMV2_BIND_DEVICE_BUFFER = 1,
    NMV2_BIND_TEXTURE_2D    = 2,
    NMV2_BIND_SAMPLER       = 3,
    NMV2_BIND_VERTEX_ATTR   = 4
} nmv2_binding_kind_t;

typedef enum nmv2_io_semantic {
    NMV2_SEM_POSITION        = 0,
    NMV2_SEM_VARYING         = 1,
    NMV2_SEM_COLOR           = 2,
    NMV2_SEM_DEPTH           = 3,
    NMV2_SEM_VERTEX_ID       = 4,
    NMV2_SEM_INSTANCE_ID     = 5,
    NMV2_SEM_THREAD_POS_GRID = 6,
    NMV2_SEM_THREADGROUP_POS = 7,
    NMV2_SEM_THREAD_POS_TG   = 8
} nmv2_io_semantic_t;

typedef enum nmv2_interp_mode {
    NMV2_INTERP_SMOOTH        = 0,
    NMV2_INTERP_NOPERSPECTIVE = 1,
    NMV2_INTERP_FLAT          = 2
} nmv2_interp_mode_t;

typedef enum nmv2_filter {
    NMV2_FILTER_NEAREST = 0,
    NMV2_FILTER_LINEAR  = 1
} nmv2_filter_t;

typedef enum nmv2_mip_filter {
    NMV2_MIP_FILTER_NONE    = 0,
    NMV2_MIP_FILTER_NEAREST = 1,
    NMV2_MIP_FILTER_LINEAR  = 2
} nmv2_mip_filter_t;

typedef enum nmv2_address_mode {
    NMV2_ADDR_CLAMP_TO_EDGE = 0,
    NMV2_ADDR_REPEAT        = 1,
    NMV2_ADDR_MIRROR_REPEAT = 2,
    NMV2_ADDR_CLAMP_TO_ZERO = 3,
    /* Stage C C.2 (AGX-RULING-StageC-C2 ruling point 3): AIR address code 0 is
     * linked with w0[57:56] border_color. AIR address codes >= 4 are rejected
     * upstream (NMV2_ERR_UNSUPPORTED); MirrorClampToEdge is abolished. */
    NMV2_ADDR_CLAMP_TO_OPAQUE_BLACK = 4, /* border (0,0,0,1) -> A8XX fast-border 1 */
    NMV2_ADDR_CLAMP_TO_OPAQUE_WHITE = 5  /* border (1,1,1,1) -> A8XX fast-border 3 */
} nmv2_address_mode_t;

typedef enum nmv2_compare_func {
    NMV2_COMPARE_NEVER         = 0,
    NMV2_COMPARE_LESS          = 1,
    NMV2_COMPARE_EQUAL         = 2,
    NMV2_COMPARE_LESS_EQUAL    = 3,
    NMV2_COMPARE_GREATER       = 4,
    NMV2_COMPARE_NOT_EQUAL     = 5,
    NMV2_COMPARE_GREATER_EQUAL = 6,
    NMV2_COMPARE_ALWAYS        = 7
} nmv2_compare_func_t;

typedef enum nmv2_stencil_op {
    NMV2_STENCIL_KEEP      = 0,
    NMV2_STENCIL_ZERO      = 1,
    NMV2_STENCIL_REPLACE   = 2,
    NMV2_STENCIL_INC_CLAMP = 3,
    NMV2_STENCIL_DEC_CLAMP = 4,
    NMV2_STENCIL_INVERT    = 5,
    NMV2_STENCIL_INC_WRAP  = 6,
    NMV2_STENCIL_DEC_WRAP  = 7
} nmv2_stencil_op_t;

typedef enum nmv2_blend_op {
    NMV2_BLEND_OP_ADD              = 0,
    NMV2_BLEND_OP_SUBTRACT         = 1,
    NMV2_BLEND_OP_REVERSE_SUBTRACT = 2,
    NMV2_BLEND_OP_MIN              = 3,
    NMV2_BLEND_OP_MAX              = 4
} nmv2_blend_op_t;

typedef enum nmv2_blend_factor {
    NMV2_BLEND_ZERO                    = 0,
    NMV2_BLEND_ONE                     = 1,
    NMV2_BLEND_SRC_COLOR               = 2,
    NMV2_BLEND_ONE_MINUS_SRC_COLOR     = 3,
    NMV2_BLEND_SRC_ALPHA               = 4,
    NMV2_BLEND_ONE_MINUS_SRC_ALPHA     = 5,
    NMV2_BLEND_DST_COLOR               = 6,
    NMV2_BLEND_ONE_MINUS_DST_COLOR     = 7,
    NMV2_BLEND_DST_ALPHA               = 8,
    NMV2_BLEND_ONE_MINUS_DST_ALPHA     = 9,
    NMV2_BLEND_SRC_ALPHA_SATURATED     = 10,
    NMV2_BLEND_CONSTANT_COLOR          = 11,
    NMV2_BLEND_ONE_MINUS_CONST_COLOR   = 12,
    NMV2_BLEND_CONSTANT_ALPHA          = 13,
    NMV2_BLEND_ONE_MINUS_CONST_ALPHA   = 14,
    /* fix16: SRC1 (dual-source) factors — parity with NmBlendFactor 15..18
     * (schema command_batch.h) and A830's NMV2_FACTOR_SRC1_* (20..23). The
     * Metal layer and pm4_a830 cabi already pass these through; the encoder
     * used to reject them, failing whole batches (QQ/ANGLE, MyGo Music). */
    NMV2_BLEND_SRC1_COLOR              = 15,
    NMV2_BLEND_ONE_MINUS_SRC1_COLOR    = 16,
    NMV2_BLEND_SRC1_ALPHA              = 17,
    NMV2_BLEND_ONE_MINUS_SRC1_ALPHA    = 18
} nmv2_blend_factor_t;

/* -------------------------------------------------------------------------- */
/* AIR -> NIR Module & Reflection Descriptors                                 */
/* -------------------------------------------------------------------------- */

typedef struct nmv2_binding_desc {
    nmv2_binding_kind_t kind;
    uint32_t metal_index;
    uint32_t addr_space;   /* 1=device, 2=constant, 3=threadgroup */
    uint32_t size_bytes;
    uint32_t align_bytes;
    uint32_t access_mask;  /* bit0=read, bit1=write */
} nmv2_binding_desc_t;

typedef struct nmv2_io_desc {
    nmv2_io_semantic_t semantic;
    uint32_t location;
    uint32_t components;
    nmv2_interp_mode_t interp;
} nmv2_io_desc_t;

/* Stage C C.2: inline constexpr sampler reflection (AIR w0/w1 -> decoded
 * sampler state + pre-encoded A8XX_TEX_SAMP_0..3). The a8xx_tex_samp[4] slot
 * is filled at bind time by pm4_a830 / metal_spi via
 * nmv2_pm4_pack_samp_desc_a830 (air_to_nir does not depend on pm4_a830). */
typedef struct nmv2_constexpr_sampler_desc {
    uint32_t slot;             /* assigned S# slot in 0..15 */
    uint64_t air_word0;        /* raw AIR 64-bit sampler word0 */
    uint64_t air_word1;        /* raw AIR 64-bit sampler word1 (0 for 1-word form) */
    uint64_t unique_id;        /* big-endian first 8B of SHA-256("AIRSAMP1"||w0||w1) */
    uint32_t a8xx_tex_samp[4]; /* pre-encoded A8XX_TEX_SAMP_0..3 */
    uint8_t  present;          /* 1 if valid */
    uint8_t  reserved[3];
} nmv2_constexpr_sampler_desc_t;

typedef struct nmv2_nir_module {
    void *nir_shader; /* struct nir_shader* (Mesa NIR) or NULL in reflection-only mode */
    nmv2_stage_t stage;
    char entry_name[128];
    nmv2_binding_desc_t bindings[NMV2_MAX_BINDINGS];
    uint32_t binding_count;
    nmv2_io_desc_t inputs[NMV2_MAX_IO];
    uint32_t input_count;
    nmv2_io_desc_t outputs[NMV2_MAX_COLOR_RTS + 8u];
    uint32_t output_count;
    uint32_t workgroup_size[3];
    uint32_t shared_mem_bytes;
    char error[NMV2_MAX_ERROR_MSG];
    /* Stage C C.2 additive tail: inline constexpr sampler reflection */
    nmv2_constexpr_sampler_desc_t constexpr_samplers[NMV2_MAX_STAGE_SAMPLERS];
    uint32_t constexpr_sampler_count;
    uint32_t constexpr_sampler_mask; /* bitmask (1u << slot) of allocated constexpr slots */
    uint64_t constexpr_set_id;       /* first 8B of SHA-256(big-endian unique_id || u8 slot) */
    /* Stage C C.4 (§3.2): draw-time XR10 format classes (tail-append after
     * the C.2 fields). tex_class[i] = class of texture T# i (0 = native);
     * rt_class[i] = class of colour attachment i (0 = native). Mirrors the
     * air2ir3 CACHE-FORMAT key material (tex_class[16] / rt blend classes). */
    uint8_t tex_classes[NMV2_MAX_STAGE_TEXTURES];
    uint8_t rt_classes[NMV2_MAX_COLOR_RTS];
    /* Stage C-C3 (AGX-RULING-StageC-C3 §3.1): air.render_target framebuffer-fetch
     * reflection. Bit n of fb_fetch_mask = color(n) read via WS fb-fetch. */
    uint8_t uses_fb_fetch;
    uint8_t fb_fetch_mask;
} nmv2_nir_module_t;

/* -------------------------------------------------------------------------- */
/* NIR -> ir3 Gen8 Compiled Shader Contract                                   */
/* -------------------------------------------------------------------------- */

typedef struct nmv2_ir3_const_range {
    uint32_t binding;
    uint32_t src_begin_bytes;
    uint32_t src_end_bytes;
    uint32_t dst_vec4_offset;
} nmv2_ir3_const_range_t;

typedef struct nmv2_ir3_io_reg {
    uint32_t slot;
    uint32_t regid;
    uint32_t compmask;
    uint32_t inloc;
    bool sysval;
    bool half_precision;
} nmv2_ir3_io_reg_t;

typedef struct nmv2_ir3_shader {
    uint64_t chip_id;
    uint32_t gen;
    nmv2_stage_t stage;
    char entry_name[128];

    uint32_t *binary_dwords;
    uint32_t binary_bytes;
    uint32_t code_dwords;
    uint32_t instrlen;
    uint32_t constlen_vec4;

    int32_t max_full_reg;
    int32_t max_half_reg;
    uint32_t branchstack;
    uint32_t branchstack_hw;
    uint32_t pvtmem_size;
    uint32_t subgroup_size;
    bool pvtmem_per_wave;
    bool merged_regs;
    bool double_threadsize;
    bool early_preamble;
    bool writes_pos;
    bool need_full_quad;
    bool need_pixlod;

    nmv2_ir3_const_range_t ubo_ranges[NMV2_MAX_UBO_RANGES];
    uint32_t ubo_range_count;
    uint32_t imm_offset_vec4;
    uint32_t *imm_values;
    uint32_t imm_words;
    uint32_t driver_params_vec4_offset;
    uint32_t driver_params_words;

    nmv2_ir3_io_reg_t inputs[NMV2_MAX_IO];
    uint32_t input_count;
    nmv2_ir3_io_reg_t outputs[NMV2_MAX_IO];
    uint32_t output_count;
    uint32_t total_in;
    uint32_t output_size;

    uint32_t workgroup_size[3];
    uint32_t shared_mem_bytes;

    uint32_t num_textures;
    uint32_t num_samplers;
    uint32_t num_ssbos;
    uint32_t num_images;
    bool uses_bindless;
    bool uses_fb_fetch;      /* Stage C-C3: framebuffer fetch consumer (ir3) */
    uint8_t fb_fetch_mask;   /* Stage C-C3: bit n = color(n) fb-read */
    bool per_sample_shading; /* Stage C-C3: set when uses_fb_fetch && MSAA (air2ir3 library.cpp:330-337) */
    uint32_t cs_const_local_size_vec4;
    uint32_t cs_const_num_workgroups_vec4;

    char *disasm;
    char error[NMV2_MAX_ERROR_MSG];
} nmv2_ir3_shader_t;

/* -------------------------------------------------------------------------- */
/* Buffer Object (BO) & Memory Contract                                       */
/* -------------------------------------------------------------------------- */

#define NMV2_BO_FLAG_CPU_READ      (1u << 0)
#define NMV2_BO_FLAG_CPU_WRITE     (1u << 1)
#define NMV2_BO_FLAG_GPU_READ      (1u << 2)
#define NMV2_BO_FLAG_GPU_WRITE     (1u << 3)
#define NMV2_BO_FLAG_WRITE_COMBINE (1u << 4)
#define NMV2_BO_FLAG_CONTIGUOUS    (1u << 5)
#define NMV2_BO_FLAG_IMPORTED      (1u << 6)
#define NMV2_BO_FLAG_GPU_PRIVATE   (1u << 7)
#define NMV2_BO_FLAG_CMDSTREAM     (1u << 8)
#define NMV2_BO_FLAG_SHADER        (1u << 9)

typedef struct nmv2_bo {
    uint64_t handle;         /* NativeAdreno ABI handle (nonzero when live) */
    uint64_t iova;           /* Mapped GPU SMMU VA (4 KiB aligned) */
    uint64_t size;           /* Page-aligned byte size */
    void *cpu_ptr;           /* CPU mapping (or imported caller pointer) */
    uint32_t cpu_map_token;  /* BoCpuMap token when kernel-allocated & CPU-mapped */
    uint32_t flags;          /* NMV2_BO_FLAG_* */
    uint64_t last_fence;     /* Last submitted CP fence referencing this BO */
} nmv2_bo_t;

/* -------------------------------------------------------------------------- */
/* Geometry, Surface, RenderPass, Draw, Blit & PM4 Stream Contracts           */
/* -------------------------------------------------------------------------- */

typedef struct nmv2_rect {
    uint32_t x;
    uint32_t y;
    uint32_t width;
    uint32_t height;
} nmv2_rect_t;

typedef struct nmv2_viewport {
    double origin_x;
    double origin_y;
    double width;
    double height;
    double znear;
    double zfar;
} nmv2_viewport_t;

typedef struct nmv2_surface_desc {
    const nmv2_bo_t *bo;
    uint64_t offset;              /* Byte offset within BO (e.g. IOSurface plane offset) */
    uint32_t width;
    uint32_t height;
    uint32_t depth;
    uint32_t stride_bytes;        /* Row stride in bytes */
    nmv2_pixel_format_t format;   /* Pixel format */
    uint32_t sample_count;        /* 1 for M1 */
    uint32_t mip_levels;
    uint32_t array_layers;
    uint32_t tiled;               /* 0=linear (M1), 1=tiled/UBWC (M3+) */
    uint32_t flags;
} nmv2_surface_desc_t;

typedef struct nmv2_color_attachment_desc {
    nmv2_surface_desc_t surface;
    nmv2_load_action_t load_action;
    nmv2_store_action_t store_action;
    float clear_color[4];
} nmv2_color_attachment_desc_t;

typedef enum nmv2_const_type {
    NMV2_CONST_INVALID = 0,
    NMV2_CONST_BOOL    = 1,
    NMV2_CONST_I32     = 2,
    NMV2_CONST_U32     = 3,
    NMV2_CONST_F32     = 4,
    NMV2_CONST_F16     = 5
} nmv2_const_type_t;

typedef struct nmv2_func_constant {
    uint32_t index;
    nmv2_const_type_t type;
    uint32_t size;
    union {
        uint32_t b;
        int32_t i32;
        uint32_t u32;
        float f32;
        uint16_t f16;
        uint64_t u64;
        uint8_t bytes[16];
    } value;
    char name[64];
} nmv2_func_constant_t;

typedef struct nmv2_gmem_plan {
    uint32_t valid;
    uint32_t use_gmem;
    uint32_t tile_cull_enabled;
    uint32_t tile_w;
    uint32_t tile_h;
    uint32_t nbins_x;
    uint32_t nbins_y;
    uint32_t active_bin_x0;
    uint32_t active_bin_y0;
    uint32_t active_bin_x1;
    uint32_t active_bin_y1;
    uint32_t color_gmem_offset[NMV2_MAX_COLOR_RTS];
    uint32_t color_gmem_cpp[NMV2_MAX_COLOR_RTS];
    uint32_t depth_gmem_offset;
    uint32_t depth_gmem_cpp;
    uint32_t stencil_gmem_offset;
    uint32_t stencil_gmem_cpp;
    uint32_t gmem_bytes_used;
    uint32_t sysmem_fallback_reason;
    nmv2_rect_t render_area;
} nmv2_gmem_plan_t;

typedef struct nmv2_transport_stats {
    uint64_t bo_alloc_count;
    uint64_t bo_free_count;
    uint64_t bo_cache_hits;
    uint64_t bo_cache_misses;
    uint64_t bo_cache_evictions;
    uint64_t bo_async_retired;
    uint64_t bo_cached_bytes;
    uint32_t bo_cached_count;
    uint32_t fence_page_mapped;
    uint32_t last_fence_epoch;
    uint32_t last_retired_fence;
    uint64_t fence_fast_polls;
    uint64_t fence_iokit_waits;
    uint64_t fence_epoch_resyncs;
    uint64_t display_hold_acquires;
    uint64_t display_hold_releases;
    uint64_t display_hold_abandons;
    uint64_t display_hold_tickets_issued;
} nmv2_transport_stats_t;

typedef struct nmv2_render_pass_desc {
    nmv2_color_attachment_desc_t color[NMV2_MAX_COLOR_RTS];
    uint32_t color_count;
    nmv2_surface_desc_t depth_surface;
    nmv2_load_action_t depth_load_action;
    nmv2_store_action_t depth_store_action;
    double clear_depth;
    nmv2_surface_desc_t stencil_surface;
    nmv2_load_action_t stencil_load_action;
    nmv2_store_action_t stencil_store_action;
    uint32_t clear_stencil;
    uint32_t render_width;
    uint32_t render_height;
    uint32_t use_gmem;            /* 0=sysmem direct (M1), 1=GMEM binning (M3+) */
    /* M3 additive tail fields (zero-init preserves M1/M2 defaults): */
    uint32_t rp_flags;            /* NMV2_RP_FLAG_* */
    uint32_t color_surface_flags[NMV2_MAX_COLOR_RTS]; /* NMV2_SURFACE_FLAG_* */
    uint32_t depth_surface_flags;   /* NMV2_SURFACE_FLAG_* */
    uint32_t stencil_surface_flags; /* NMV2_SURFACE_FLAG_* */
    nmv2_surface_desc_t color_resolve[NMV2_MAX_COLOR_RTS];
    uint32_t has_render_area;     /* 1 = clamp GMEM binning / tile cull to render_area */
    nmv2_rect_t render_area;
    uint32_t sample_count;        /* 0 or 1 = 1x, >1 = MSAA */
    /* Stage C-C3 2b (AGX-RULING-StageC-C3-2b Q4) additive tail (zero-init = 0ULL):
     * IOVA of the 4096B fb-fetch bindless descriptor BO; 0 = caller supplied none. */
    uint64_t fbfetch_desc_bo_iova;
} nmv2_render_pass_desc_t;

typedef struct nmv2_bound_buffer {
    uint64_t iova;
    uint64_t size;
    const void *inline_data;      /* Optional inline bytes (setVertexBytes/setFragmentBytes) */
    uint32_t inline_size;
    uint32_t flags;
} nmv2_bound_buffer_t;

typedef struct nmv2_bound_texture {
    nmv2_surface_desc_t surface;
    uint32_t sampler_index;
    uint32_t flags;
} nmv2_bound_texture_t;

typedef struct nmv2_sampler_desc {
    nmv2_filter_t min_filter;
    nmv2_filter_t mag_filter;
    nmv2_mip_filter_t mip_filter;
    nmv2_address_mode_t s_addr;
    nmv2_address_mode_t t_addr;
    nmv2_address_mode_t r_addr;
    uint32_t max_anisotropy;
    uint32_t normalized_coords; /* 1=normalized [0,1] (default), 0=unnormalized */
    float lod_min_clamp;
    float lod_max_clamp;
    nmv2_compare_func_t compare_func;
    /* Stage C C.2 additive tail (AGX-RULING-StageC-C2 ruling point 1): inline
     * constexpr sampler / compare / fast-border state. Zero-init preserves the
     * pre-C.2 API-sampler behaviour (lod_bias=0, reduction=average, border=(0,0,0,0)). */
    uint8_t border_color;     /* 0=transparent_black, 1=opaque_black, 2=opaque_white */
    uint8_t unnorm_coords;    /* 0=normalized, 1=pixel */
    uint8_t compare_enable;   /* 0=off, 1=compare_func active */
    uint8_t reduction_mode;   /* 0=weighted_avg, 1=min, 2=max */
    float   lod_bias;         /* IEEE fp16->f32 from AIR w1[15:0]; 0.0f for 1-word sampler */
} nmv2_sampler_desc_t;

typedef struct nmv2_stencil_face_desc {
    nmv2_compare_func_t compare_func;
    nmv2_stencil_op_t stencil_fail_op;
    nmv2_stencil_op_t depth_fail_op;
    nmv2_stencil_op_t depth_stencil_pass_op;
    uint32_t read_mask;
    uint32_t write_mask;
} nmv2_stencil_face_desc_t;

typedef struct nmv2_depth_stencil_desc {
    uint32_t depth_test_enable;
    uint32_t depth_write_enable;
    nmv2_compare_func_t depth_compare_func;
    uint32_t stencil_test_enable;
    nmv2_stencil_face_desc_t front;
    nmv2_stencil_face_desc_t back;
} nmv2_depth_stencil_desc_t;

typedef struct nmv2_color_blend_desc {
    uint32_t blend_enable;
    nmv2_blend_op_t rgb_op;
    nmv2_blend_op_t alpha_op;
    nmv2_blend_factor_t src_rgb;
    nmv2_blend_factor_t dst_rgb;
    nmv2_blend_factor_t src_alpha;
    nmv2_blend_factor_t dst_alpha;
    uint32_t write_mask; /* RGBA bitmask [0..15]; 0 defaults to 0xF when color_blend_mask bit unset */
} nmv2_color_blend_desc_t;

typedef struct nmv2_draw_desc {
    nmv2_primitive_type_t primitive_type;
    uint32_t vertex_start;
    uint32_t vertex_count;
    uint32_t instance_count;
    uint32_t base_instance;
    int32_t base_vertex;
    uint32_t indexed;             /* 0=non-indexed, 1=indexed */
    uint32_t index_type;          /* 0=uint16, 1=uint32 */
    const nmv2_bo_t *index_bo;
    uint64_t index_offset;
    nmv2_cull_mode_t cull_mode;
    nmv2_winding_t winding;
    nmv2_viewport_t viewport;
    nmv2_rect_t scissor;
    const nmv2_ir3_shader_t *vs;
    const nmv2_ir3_shader_t *fs;
    uint64_t vs_iova;             /* Mapped GPU VA of VS machine code */
    uint64_t fs_iova;             /* Mapped GPU VA of FS machine code */
    nmv2_bound_buffer_t vs_buffers[NMV2_MAX_STAGE_BUFFERS];
    uint32_t vs_buffer_mask;
    nmv2_bound_buffer_t fs_buffers[NMV2_MAX_STAGE_BUFFERS];
    uint32_t fs_buffer_mask;
    nmv2_bound_texture_t fs_textures[NMV2_MAX_STAGE_TEXTURES];
    uint32_t fs_texture_mask;
    nmv2_sampler_desc_t fs_samplers[NMV2_MAX_STAGE_SAMPLERS];
    uint32_t fs_sampler_mask;
    nmv2_depth_stencil_desc_t depth_stencil;
    uint32_t stencil_ref_front;
    uint32_t stencil_ref_back;
    nmv2_color_blend_desc_t color_blend[NMV2_MAX_COLOR_RTS];
    uint32_t color_blend_mask; /* bit i = color_blend[i] explicitly configured */
    float blend_color[4];
    uint64_t descriptor_bo_iova; /* optional 64B-aligned GPU VA for A8xx TEX_MEMOBJ/TEX_SAMP */
    void *descriptor_bo_cpu;     /* optional CPU mapping of descriptor_bo_iova */
    uint32_t descriptor_bo_size;
    /* M3 additive tail fields: */
    uint32_t draw_flags;
    float depth_bias;
    float depth_bias_slope_scale;
    float depth_bias_clamp;
    uint32_t is_indirect;
    uint64_t indirect_iova;
    uint64_t indirect_offset;
    uint32_t memory_barrier_mask; /* NMV2_BARRIER_* before draw */
    uint32_t visibility_mode;     /* 0=disabled, 1=boolean, 2=counting */
    uint64_t visibility_iova;
    uint64_t visibility_offset;
    /* Wave 4 additive tail fields (zero-init preserves baseline defaults): */
    uint32_t guardband_horz;          /* 0 = compute from viewport.width; else 9-bit adj */
    uint32_t guardband_vert;          /* 0 = compute from viewport.height; else 9-bit adj */
    uint8_t  has_explicit_guardband;  /* 1 = use guardband_horz / guardband_vert */
    uint8_t  prim_restart_explicit;   /* 1 = use prim_restart_enable / prim_restart_index */
    uint8_t  prim_restart_enable;     /* 0 = disabled, 1 = enabled */
    uint8_t  prim_restart_has_custom; /* 1 = use prim_restart_custom_index */
    uint32_t prim_restart_custom_index;
    uint32_t indirect_draw_count;     /* >0 = emit single CP_DRAW_INDIRECT_MULTI when VS uses dp */
    uint32_t indirect_stride;
} nmv2_draw_desc_t;

typedef struct nmv2_compute_dispatch_desc {
    const nmv2_ir3_shader_t *cs;
    uint64_t cs_iova;
    nmv2_bound_buffer_t buffers[NMV2_MAX_STAGE_BUFFERS];
    uint32_t buffer_mask;
    nmv2_bound_texture_t textures[NMV2_MAX_STAGE_TEXTURES];
    uint32_t texture_mask;
    nmv2_sampler_desc_t samplers[NMV2_MAX_STAGE_SAMPLERS];
    uint32_t sampler_mask;
    uint32_t threadgroups[3];
    uint32_t threads_per_tg[3];
    uint32_t threadgroup_mem_bytes;
    uint64_t descriptor_bo_iova;
    void *descriptor_bo_cpu;
    uint32_t descriptor_bo_size;
    uint32_t memory_barrier_mask; /* NMV2_BARRIER_* before dispatch */
    /* M3 additive tail fields: */
    uint32_t is_indirect;
    uint64_t indirect_iova;
    uint64_t indirect_offset;
    uint32_t threads_per_grid[3];
} nmv2_compute_dispatch_desc_t;

typedef enum nmv2_blit_op {
    NMV2_BLIT_FILL_BUFFER        = 0,
    NMV2_BLIT_COPY_BUFFER        = 1,
    NMV2_BLIT_COPY_BUFFER_TO_TEX = 2,
    NMV2_BLIT_COPY_TEX_TO_BUFFER = 3,
    NMV2_BLIT_COPY_TEX           = 4
} nmv2_blit_op_t;

typedef struct nmv2_blit_desc {
    nmv2_blit_op_t op;
    const nmv2_bo_t *src_bo;
    uint64_t src_offset;
    uint32_t src_stride;
    const nmv2_bo_t *dst_bo;
    uint64_t dst_offset;
    uint32_t dst_stride;
    uint64_t size_bytes;
    nmv2_rect_t src_rect;
    nmv2_rect_t dst_rect;
    uint32_t fill_value;
    uint32_t flags;
} nmv2_blit_desc_t;

/* B6-3a barrier coalescing: five-state barrier tracking bits stored in
 * nmv2_pm4_stream_t::barrier_state (additive tail field). Zero-init means
 * "nothing proven coherent" which is exactly the pre-B6-3a baseline behavior.
 * CCU_GMEM_REGION is an implementation addition (current RB_CCU_CACHE_CNTL
 * region) needed to skip region switches; the five upstream states are the
 * other bits (air2ir3 IbWriter barrier_coalesce semantics). */
#define NMV2_BARRIER_STATE_CCU_FLUSHED      (1u << 0)
#define NMV2_BARRIER_STATE_UCHE_FLUSHED     (1u << 1)
#define NMV2_BARRIER_STATE_CCU_INVALIDATED  (1u << 2)
#define NMV2_BARRIER_STATE_UCHE_INVALIDATED (1u << 3)
#define NMV2_BARRIER_STATE_WFI_DONE         (1u << 4)
#define NMV2_BARRIER_STATE_CCU_GMEM_REGION  (1u << 5)

typedef struct nmv2_pm4_stream {
    uint32_t *words;
    uint32_t word_count;
    uint32_t word_capacity;
    uint64_t iova;                /* Mapped GPU VA if backed by cmdstream BO */
    const nmv2_bo_t *bo;
    uint32_t packet_count;
    uint32_t flags;
    /* B6-3a additive tail fields (zero-init = baseline behavior): */
    uint32_t barrier_state;       /* NMV2_BARRIER_STATE_* five-state tracking */
    uint32_t mrt_zero_mask;       /* MRT slots known-zero (B4 dirty-mask skip) */
} nmv2_pm4_stream_t;

#ifdef __cplusplus
}
#endif

#endif /* NMV2_CONTRACT_H */
