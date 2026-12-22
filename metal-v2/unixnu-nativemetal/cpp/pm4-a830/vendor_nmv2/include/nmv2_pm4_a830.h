/* SPDX-License-Identifier: MIT */
/*
 * nmv2_pm4_a830.h — Direct Adreno 830 (Gen8, 0x44050001) PM4 packet
 * encoder, AdrenoPM4Type4/Type7 odd-parity framing & validator, and
 * render pass / draw / 2D blit emitters built directly on nmv2_contract.h.
 */

#ifndef NMV2_PM4_A830_H
#define NMV2_PM4_A830_H

#include "nmv2_contract.h"
#include "nmv2_a830_regs.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Optional surface flags stored in nmv2_surface_desc_t.flags */
#define NMV2_SURFACE_FLAG_UBWC   (1u << 0)

/* Mesa compiler/shader_enums.h slot IDs stored in nmv2_ir3_io_reg_t.slot */
#define NMV2_IR3_VERT_ATTRIB_GENERIC0       15u
#define NMV2_IR3_VARYING_SLOT_POS           0u
#define NMV2_IR3_VARYING_SLOT_PSIZ          12u
#define NMV2_IR3_VARYING_SLOT_VAR0          32u
#define NMV2_IR3_FRAG_RESULT_DEPTH          0u
#define NMV2_IR3_FRAG_RESULT_STENCIL        1u
#define NMV2_IR3_FRAG_RESULT_COLOR          2u
#define NMV2_IR3_FRAG_RESULT_SAMPLE_MASK    3u
#define NMV2_IR3_FRAG_RESULT_DATA0          4u
#define NMV2_IR3_SYSVAL_VERTEX_ID           9u
#define NMV2_IR3_SYSVAL_INSTANCE_ID         10u
#define NMV2_IR3_SYSVAL_INSTANCE_INDEX      11u
#define NMV2_IR3_SYSVAL_VERTEX_ID_ZERO_BASE 12u
#define NMV2_IR3_SYSVAL_BASE_VERTEX         13u
#define NMV2_IR3_SYSVAL_FIRST_VERTEX        14u
#define NMV2_IR3_SYSVAL_BASE_INSTANCE       16u
#define NMV2_IR3_SYSVAL_FRAG_COORD                   19u
#define NMV2_IR3_SYSVAL_FRONT_FACE                   27u
#define NMV2_IR3_SYSVAL_SAMPLE_ID                    29u
#define NMV2_IR3_SYSVAL_SAMPLE_MASK_IN               32u
#define NMV2_IR3_SYSVAL_LOCAL_INVOCATION_ID 42u
#define NMV2_IR3_SYSVAL_LOCAL_INVOCATION_INDEX 43u
#define NMV2_IR3_SYSVAL_WORKGROUP_ID        47u
#define NMV2_IR3_SYSVAL_BARYCENTRIC_PERSP_PIXEL      59u
#define NMV2_IR3_SYSVAL_BARYCENTRIC_PERSP_SAMPLE     60u
#define NMV2_IR3_SYSVAL_BARYCENTRIC_PERSP_CENTROID   61u
#define NMV2_IR3_SYSVAL_BARYCENTRIC_PERSP_CENTER_RHW 62u
#define NMV2_IR3_SYSVAL_BARYCENTRIC_LINEAR_PIXEL     63u
#define NMV2_IR3_SYSVAL_BARYCENTRIC_LINEAR_CENTROID  64u
#define NMV2_IR3_SYSVAL_BARYCENTRIC_LINEAR_SAMPLE    65u
#define NMV2_IR3_SYSVAL_FRAG_SHADING_RATE            90u

/* Surface format mapping result for RB / SP / TPL1 / A2D programming */
typedef struct nmv2_a830_format_info {
    enum nmv2_a6xx_format fmt;
    enum nmv2_a3xx_color_swap swap;
    enum nmv2_a6xx_2d_ifmt r2d_ifmt;
    enum nmv2_a6xx_sp_a2d_ifmt_type a2d_out_type;
    uint32_t bpp;
    bool is_srgb;
    bool is_float;
    bool is_depth;
} nmv2_a830_format_info_t;

/* Embedded MIT AdrenoPM4 packet decoder plan */
typedef struct nmv2_pm4_packet_info {
    bool is_type7;
    uint32_t header;
    uint32_t reg_or_opcode;
    uint32_t payload_words;
    uint32_t total_words;
} nmv2_pm4_packet_info_t;

/* Odd-parity Type-4 / Type-7 header encoders and structural packet plan */
bool nmv2_pm4_type4_header(uint32_t reg, uint32_t count, uint32_t *out_header);
bool nmv2_pm4_type7_header(uint32_t opcode, uint32_t count, uint32_t *out_header);
bool nmv2_pm4_plan(const uint32_t *words, size_t word_count, nmv2_pm4_packet_info_t *out_info);

/* Clean MIT AdrenoPM4 compat aliases unless caller provides Kits/AdrenoPM4 */
#ifndef NMV2_PM4_NO_ADRENO_ALIASES
#ifndef ADRENO_PM4_H
typedef struct AdrenoPM4PacketInfo {
    bool is_type7;
    uint32_t header;
    uint32_t reg_or_opcode;
    uint32_t payload_words;
    uint32_t total_words;
} AdrenoPM4PacketInfo;

static inline bool AdrenoPM4Type4(uint32_t reg, uint32_t count, uint32_t *header) {
    return nmv2_pm4_type4_header(reg, count, header);
}

static inline bool AdrenoPM4Type7(uint32_t opcode, uint32_t count, uint32_t *header) {
    return nmv2_pm4_type7_header(opcode, count, header);
}

static inline bool AdrenoPM4Plan(const uint32_t *words, size_t word_count, AdrenoPM4PacketInfo *info) {
    nmv2_pm4_packet_info_t tmp;
    if (!nmv2_pm4_plan(words, word_count, &tmp)) {
        return false;
    }
    if (info) {
        info->is_type7 = tmp.is_type7;
        info->header = tmp.header;
        info->reg_or_opcode = tmp.reg_or_opcode;
        info->payload_words = tmp.payload_words;
        info->total_words = tmp.total_words;
    }
    return true;
}
#endif /* ADRENO_PM4_H */
#endif /* NMV2_PM4_NO_ADRENO_ALIASES */

/* Pixel format mapping helper */
nmv2_status_t nmv2_a830_map_pixel_format(uint32_t pixel_format, nmv2_a830_format_info_t *out_info);

/* fix14 §1A.2 ②: block-compressed geometry helper. Returns true for ASTC formats and reports the
 * texel block footprint + bytes per block; for every other format returns false with 1x1/0. */
bool nmv2_a830_format_block_size(uint32_t pixel_format, uint32_t *out_block_w,
                                 uint32_t *out_block_h, uint32_t *out_bytes_per_block);

/* PM4 stream lifecycle & core packet emission */
nmv2_status_t nmv2_pm4_init(nmv2_pm4_stream_t *stream,
                            uint32_t *words,
                            uint32_t word_capacity,
                            const nmv2_bo_t *bo,
                            uint64_t iova);

nmv2_status_t nmv2_pm4_emit_pkt4(nmv2_pm4_stream_t *stream,
                                 uint32_t reg,
                                 const uint32_t *values,
                                 uint32_t count);

nmv2_status_t nmv2_pm4_emit_reg(nmv2_pm4_stream_t *stream,
                                uint32_t reg,
                                uint32_t value);

nmv2_status_t nmv2_pm4_emit_reg64(nmv2_pm4_stream_t *stream,
                                  uint32_t reg_lo,
                                  uint64_t value);

nmv2_status_t nmv2_pm4_emit_pkt7(nmv2_pm4_stream_t *stream,
                                 uint32_t opcode,
                                 const uint32_t *payload,
                                 uint32_t count);

nmv2_status_t nmv2_pm4_validate(const uint32_t *words,
                                uint32_t word_count,
                                uint32_t *out_packet_count);

/* A830 high-level GPU state & command encoders */
nmv2_status_t nmv2_pm4_emit_preamble_a830(nmv2_pm4_stream_t *stream,
                                          uint64_t border_color_iova,
                                          uint64_t tess_iova);

nmv2_status_t nmv2_pm4_emit_gmem_sysmem_barrier(nmv2_pm4_stream_t *stream,
                                                bool to_gmem,
                                                bool flush_color,
                                                bool flush_depth,
                                                bool flush_uche);

nmv2_status_t nmv2_pm4_emit_clear_2d(nmv2_pm4_stream_t *stream,
                                     const nmv2_surface_desc_t *surface,
                                     const nmv2_rect_t *rect,
                                     const float clear_color[4]);

nmv2_status_t nmv2_pm4_emit_render_pass_begin(nmv2_pm4_stream_t *stream,
                                              const nmv2_render_pass_desc_t *desc);

nmv2_status_t nmv2_pm4_emit_render_pass_end(nmv2_pm4_stream_t *stream,
                                            const nmv2_render_pass_desc_t *desc);

nmv2_status_t nmv2_pm4_emit_draw(nmv2_pm4_stream_t *stream,
                                 const nmv2_draw_desc_t *draw);
/* fix5 (AGX-VERDICT-fix5-carbon-spec §3/§5): internal cabi draw-state for
 * nmv2_pm4_emit_draw_with_cabi_state — staged user constants / UBOs / fb_fetch
 * textures emitted strictly after SP_UPDATE_CNTL + SP_*_CONFIG + shader load and
 * before CP_DRAW_*. Zero nmv2_contract.h / ABI change (SKIP_RUST=1 safe). */
typedef struct nmv2_pm4_cabi_const_span {
    uint32_t dst_vec4;
    uint32_t count_vec4;
    const uint32_t *dwords;
    uint64_t indirect_va; /* 0 = SS6_DIRECT via dwords; non-zero = SS6_INDIRECT from GPU VA */
} nmv2_pm4_cabi_const_span_t;

typedef struct nmv2_pm4_cabi_draw_state {
    const nmv2_pm4_cabi_const_span_t *vs_const_spans;
    uint32_t vs_const_span_count;
    uint32_t vs_const_max_vec4;
    const nmv2_pm4_cabi_const_span_t *fs_const_spans;
    uint32_t fs_const_span_count;
    uint32_t fs_const_max_vec4;
    uint16_t vs_ubo_mask;
    uint32_t vs_ubo_desc[16][2];
    uint16_t fs_ubo_mask;
    uint32_t fs_ubo_desc[16][2];
    uint32_t fb_fetch_ntex;
    uint32_t fb_fetch_tex_desc[8][16];
    /* fix7: SS6_INDIRECT + real 64B-aligned SP_PS_TEXMEMOBJ_BASE via backend ib2_patches */
    uint8_t  fb_fetch_use_indirect;
    uint32_t *out_fb_base_patch_off;
    uint32_t *out_fb_load_patch_off;
    uint32_t ib1_draw_breadcrumb;
    /* fix6 (AGX-VERDICT-fix6-spec-review): full A830 3D linkage / MRT / VFD / PVT_MEM */
    uint8_t  has_cabi_linkage;
    uint8_t  has_cabi_mrt;
    uint8_t  has_cabi_vfd;
    uint8_t  has_cabi_pvtmem;
    /* VS -> VPC -> PS linkage (pre-packed per NmRenderPipelinePayload + LinkageExt + Ext2) */
    uint32_t vs_out_count;
    uint32_t sp_out_reg_count;
    uint32_t sp_vpc_dst_count;
    uint32_t vs_out_reg[16];
    uint32_t vs_vpc_dst[8];
    uint32_t vpc_stride;
    uint32_t pos_loc;
    uint32_t psize_loc;
    uint32_t num_nonpos_var;
    uint32_t clip_mask;
    uint32_t clip_dist_03_loc;
    uint32_t clip_dist_47_loc;
    uint32_t layer_loc;
    uint32_t viewport_loc;
    uint32_t primid_loc;
    uint32_t viewid_loc;
    uint32_t fill_mode;
    uint32_t vpc_interp_mode[8];
    uint32_t vpc_ps_repl_mode[8];
    uint32_t varmask[4];
    uint32_t ij_regid[7];
    uint32_t face_regid;
    uint32_t samp_id_regid;
    uint32_t smask_in_regid;
    uint32_t coord_xy_regid;
    uint32_t coord_zw_regid;
    uint32_t fragcoord_compmask;
    uint32_t ps_sysval_regs;
    uint32_t vfd_vertex_regid;
    uint32_t vfd_instance_regid;
    uint8_t  has_varmask;
    uint8_t  has_psize;
    uint8_t  raster_discard;
    uint8_t  depth_clip_neg1_to_1;
    /* MAPS-B5: dynamic GL clip state (NM_CMD_SET_DEPTH_BIAS APPLY_CLIP_MODE / viewport
     * flags), OR-ed over the PSO template per draw; a6xx_gras_cl_cntl bit positions. */
    uint8_t  vp_xform_disable;     /* GRAS_CL_CNTL.VP_XFORM_DISABLE (bit 8) */
    uint8_t  znear_clip_disable;   /* GRAS_CL_CNTL.ZNEAR_CLIP_DISABLE (bit 1) */
    uint8_t  zfar_clip_disable;    /* GRAS_CL_CNTL.ZFAR_CLIP_DISABLE (bit 2) */
    uint8_t  has_varyings;
    uint8_t  frag_face;
    uint8_t  sample_shading;
    uint8_t  post_depth_cov;
    uint8_t  need_pixlod;
    uint8_t  need_full_quad;
    uint8_t  force_late_z;
    uint8_t  prefetch_eoq;
    uint8_t  alpha_to_coverage;
    uint8_t  alpha_to_one;
    uint8_t  blend_dual_src;
    uint8_t  fs_dual_src_blend;
    /* Multi-MRT outputs (0..7) + depth/smask/stencilref + const output */
    uint32_t mrt_count;
    uint32_t frag_out_reg[8];
    uint32_t out_mask;
    uint32_t out_const_mask;
    uint32_t fs_depth_regid;
    uint32_t fs_smask_regid;
    uint32_t fs_stencilref_regid;
    /* VFD vertex buffer bindings & fetch/dest instructions */
    uint32_t vfd_binding_count;
    uint32_t vfd_attr_count;
    uint64_t vfd_vb_va[16];
    uint32_t vfd_vb_size[16];
    uint32_t vfd_vb_stride[16];
    uint32_t vfd_fetch_instr[16];
    uint32_t vfd_fetch_step_rate[16];
    uint32_t vfd_dest_cntl[16];
    /* VS/FS PVT_MEM scratch BOs from NmRenderPipelineExt2Payload */
    uint64_t vs_pvtmem_va;
    uint32_t vs_pvtmem_size_per_item;
    uint32_t vs_pvtmem_total_size;
    uint8_t  vs_pvtmem_per_wave;
    uint64_t fs_pvtmem_va;
    uint32_t fs_pvtmem_size_per_item;
    uint32_t fs_pvtmem_total_size;
    uint8_t  fs_pvtmem_per_wave;
    /* fix9 (4 Carbon Q2/Q3): pass-level MSAA sample count & GMEM mode for draw emission */
    uint8_t rp_sample_count;    /* 0 or 1 = 1x, 2/4 = MSAA */
    uint8_t rp_use_gmem;        /* 0 = SYSMEM, 1 = GMEM */
    uint8_t fs_uses_uav_store;  /* 1 = FS performs UAV/image store (forces SINGLE_PRIM_MODE=1) */
    uint8_t skip_pso_immutable; /* 1 = immutable VS/FS/VPC/PS/MRT regs already active (SDS or same PSO) */
    uint8_t skip_sp_config;     /* 1 = same PSO as previous draw in pass/IB2 (skip SP_UPDATE_CNTL + CONST_CONFIG) */
} nmv2_pm4_cabi_draw_state_t;

nmv2_status_t nmv2_pm4_emit_draw_with_cabi_state(nmv2_pm4_stream_t *stream,
                                                 const nmv2_draw_desc_t *draw,
                                                 const nmv2_pm4_cabi_draw_state_t *cabi);

/* fix5 thin wrapper: build the fb_fetch texture descriptor for render-pass RT rt_idx
 * (looks up rt_info[NMV2_MAX_COLOR_RTS] + eff_samples internally, then calls
 * nmv2_pm4_build_fbfetch_tex_desc). Lets checkpoint-2 pm4_a830_cabi.cpp call it
 * without exposing the internal format-lookup details. Zero nmv2_contract.h change. */
nmv2_status_t nmv2_pm4_build_fbfetch_tex_desc_for_rp(const nmv2_gmem_plan_t *plan,
                                                     const nmv2_render_pass_desc_t *desc,
                                                     uint32_t rt_idx,
                                                     uint32_t out_dw[16]);

nmv2_status_t nmv2_pm4_emit_blit_2d(nmv2_pm4_stream_t *stream,
                                    const nmv2_blit_desc_t *blit);

nmv2_status_t nmv2_pm4_pack_tex_desc_a830(const nmv2_surface_desc_t *surf,
                                           uint32_t out_dw[NMV2_A830_TEX_DESC_DWORDS]);

nmv2_status_t nmv2_pm4_pack_samp_desc_a830(const nmv2_sampler_desc_t *samp,
                                            uint32_t out_dw[NMV2_A830_SAMP_DESC_DWORDS]);

nmv2_status_t nmv2_pm4_emit_blit_2d_surfaces_ex(nmv2_pm4_stream_t *stream,
                                                const nmv2_surface_desc_t *src,
                                                const nmv2_rect_t *src_rect,
                                                const nmv2_surface_desc_t *dst,
                                                const nmv2_rect_t *dst_rect,
                                                bool linear_filter,
                                                bool emit_post_sync);

nmv2_status_t nmv2_pm4_emit_blit_2d_surfaces(nmv2_pm4_stream_t *stream,
                                             const nmv2_surface_desc_t *src,
                                             const nmv2_rect_t *src_rect,
                                             const nmv2_surface_desc_t *dst,
                                             const nmv2_rect_t *dst_rect,
                                             bool linear_filter);

/* M3 GMEM binning planner & planned render-pass / per-tile emission.
 * active_bin_x0..x1 / y0..y1 are half-open bin indices [x0, x1) x [y0, y1).
 * Usable GMEM attachment budget is capped at NMV2_A830_GMEM_DEPTH_CCU_OFFSET (0x9CC000).
 * Sysmem fallback reasons: 0 = GMEM active, 1 = GMEM not requested, 2 = exceeds usable GMEM. */
nmv2_status_t nmv2_pm4_plan_gmem_pass(const nmv2_render_pass_desc_t *desc,
                                      nmv2_gmem_plan_t *out_plan);

/* Stage C-C3 2a (AGX-RULING-StageC-C3-MEMOBJ.md §1): GMEM fb-fetch bindless
 * texture descriptor (A8XX_TEX_MEMOBJ_0..7 + desc[8..15]=0) + descriptor-table
 * build (63 slots * 64B = 4032B, fb-read slot 55+rt at (55+rt)*64) +
 * SP_GFX_BINDLESS_BASE(4)=0xAB12 / SP_GFX_BINDLESS_INVALIDATE=0xAB08 emission.
 * A8XX TILE6_2: base_addr = color_gmem_offset (gmem_base_iova NOT added). */
void nmv2_pm4_build_fbfetch_tex_desc(const nmv2_gmem_plan_t *plan,
                                     const nmv2_render_pass_desc_t *desc,
                                     const nmv2_a830_format_info_t *rt_info,
                                     uint32_t eff_samples, uint32_t rt_idx,
                                     uint32_t out_dw[16]);
nmv2_status_t nmv2_pm4_build_fbfetch_desc_table(const nmv2_gmem_plan_t *plan,
                                                const nmv2_render_pass_desc_t *desc,
                                                const nmv2_a830_format_info_t *rt_info,
                                                uint32_t eff_samples,
                                                uint32_t out_table_dwords[1008u]);
nmv2_status_t nmv2_pm4_emit_fbfetch_bindless(nmv2_pm4_stream_t *stream,
                                             uint64_t desc_bo_iova);

nmv2_status_t nmv2_pm4_emit_render_pass_begin_planned(nmv2_pm4_stream_t *stream,
                                                      const nmv2_render_pass_desc_t *desc,
                                                      const nmv2_gmem_plan_t *plan);

nmv2_status_t nmv2_pm4_emit_render_pass_end_planned(nmv2_pm4_stream_t *stream,
                                                    const nmv2_render_pass_desc_t *desc,
                                                    const nmv2_gmem_plan_t *plan);

nmv2_status_t nmv2_pm4_emit_gmem_tile_begin(nmv2_pm4_stream_t *stream,
                                            const nmv2_render_pass_desc_t *desc,
                                            const nmv2_gmem_plan_t *plan,
                                            uint32_t tile_x,
                                            uint32_t tile_y);

nmv2_status_t nmv2_pm4_emit_gmem_tile_end(nmv2_pm4_stream_t *stream,
                                          const nmv2_render_pass_desc_t *desc,
                                          const nmv2_gmem_plan_t *plan,
                                          uint32_t tile_x,
                                          uint32_t tile_y);

nmv2_status_t nmv2_pm4_emit_gmem_pass_begin(nmv2_pm4_stream_t *stream,
                                            const nmv2_render_pass_desc_t *desc,
                                            const nmv2_gmem_plan_t *plan);

nmv2_status_t nmv2_pm4_emit_gmem_tile_begin_fast(nmv2_pm4_stream_t *stream,
                                                 const nmv2_render_pass_desc_t *desc,
                                                 const nmv2_gmem_plan_t *plan,
                                                 uint32_t tile_x,
                                                 uint32_t tile_y);

nmv2_status_t nmv2_pm4_emit_gmem_tile_end_fast(nmv2_pm4_stream_t *stream,
                                               const nmv2_render_pass_desc_t *desc,
                                               const nmv2_gmem_plan_t *plan,
                                               uint32_t tile_x,
                                               uint32_t tile_y);

nmv2_status_t nmv2_pm4_emit_gmem_pass_end(nmv2_pm4_stream_t *stream,
                                          const nmv2_render_pass_desc_t *desc,
                                          const nmv2_gmem_plan_t *plan);

nmv2_status_t nmv2_pm4_emit_compute_dispatch(nmv2_pm4_stream_t *stream,
                                             const nmv2_compute_dispatch_desc_t *disp);

/* Stage B.3: Lightweight Adreno 830 SYSMEM RB->TPL1 / fb-fetch barrier that cleans
 * CCU color/depth + optionally cleans/invalidates UCHE WITHOUT invalidating CCU
 * (keeping the 3 MiB CCU hot) and WITHOUT redundant GMEM/VPC carveout register reloads. */
nmv2_status_t nmv2_pm4_emit_rb_to_tpl1_barrier(nmv2_pm4_stream_t *stream,
                                               bool clean_color,
                                               bool clean_depth,
                                               bool clean_uche,
                                               bool inv_uche);

/* Stage B.3: Top-level IB1 segment-end CCU + UCHE clean (Turnip vkEndCommandBuffer
 * parity; prevents next segment's CCU_INVALIDATE_COLOR/DEPTH preamble from discarding
 * out-of-pass A2D blit or SYSMEM render writes). */
nmv2_status_t nmv2_pm4_emit_segment_end_clean(nmv2_pm4_stream_t *stream,
                                              bool clean_ccu_color,
                                              bool clean_ccu_depth,
                                              bool clean_uche);

/* B6-3a barrier coalescing & live mode (additive; see REPORT.md):
 * Five-state barrier tracking lives in nmv2_pm4_stream_t::barrier_state.
 * Mode 0..9 hot-switchable: env NMV2_WS_GMEM_MODE (live) > file
 * /Library/GPUBundles/nmv2_ws_gmem_mode (2s cache) > default 9.
 * 0..6 = baseline bytes; 7 = B3 state-aware barrier; 8..9 = B3+B4. */
bool nmv2_pm4_barrier_rb_to_tpl1_satisfied(const nmv2_pm4_stream_t *stream);
bool nmv2_pm4_barrier_pass_begin_satisfied(const nmv2_pm4_stream_t *stream,
                                           bool use_gmem);
uint32_t nmv2_pm4_ws_gmem_mode(void);

/* fix15a 变更1 (B2): post-blit `CP_WAIT_FOR_IDLE` switch - default OFF (fix13 parity),
 * `NM_V2_POST_BLIT_WFI=1` restores the fix14 per-blit fence. The pure table is public so the host
 * suite can pin it; reset/query entry points exist only in host-test builds. */
bool nmv2_pm4_post_blit_wfi_from_env(const char *value);
#if defined(NM_V2_HOST_TEST)
void nmv2_pm4_test_reset_env_caches(void);
bool nmv2_pm4_test_post_blit_wfi_enabled(void);
#endif

#ifdef __cplusplus
}
#endif

#endif /* NMV2_PM4_A830_H */
