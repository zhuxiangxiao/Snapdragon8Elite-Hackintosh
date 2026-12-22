/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* C ABI wrapper matching UniXNU-NativeMetal pm4_a740_cabi.h at the command_batch.h seam,
 * backed by W2's Adreno 830 (Gen8, 0x44050001) nmv2_pm4_encoder.c.
 */
#ifndef NATIVE_METAL_PM4_A830_CABI_H
#define NATIVE_METAL_PM4_A830_CABI_H

#include <stddef.h>
#include <stdint.h>

#include "native_metal/command_batch.h"
#include "native_metal/fence_contract.h"
#include "native_metal/resource_contract.h"

#ifdef __cplusplus
extern "C" {
#endif

#ifndef NATIVE_METAL_PM4_A740_CABI_H
#define NM_PM4_EMIT_FLAG_GMEM_IB2 (1u << 0)
#define NM_PM4_EMIT_FLAG_NO_RELOC_TABLES (1u << 1)

#define NM_PM4_LRZ_MAX_SLOTS 12u
#define NM_PM4_LRZ_TRACKER_FLAG_DISABLE_CROSS_PASS (1u << 0)

typedef struct NmPm4LrzSlot {
    uint64_t depth_va;
    uint64_t lrz_buf_va;
    uint64_t last_use_seq;
    uint32_t width;
    uint32_t height;
    uint32_t pixel_format;
    uint32_t clear_depth_bits;
    uint8_t valid;
    uint8_t prev_dir;
    uint8_t disable_write_for_rp;
    uint8_t color_written_with_z_test;
    uint32_t reserved;
} NmPm4LrzSlot;

typedef struct NmPm4LrzTracker {
    uint64_t seq;
    uint32_t slot_bytes;
    uint32_t flags;
    NmPm4LrzSlot slots[NM_PM4_LRZ_MAX_SLOTS];
} NmPm4LrzTracker;

typedef struct NmPm4EmitConfig {
    uint32_t max_dwords_per_ib;
    uint32_t max_bo_refs_per_ib;
    uint32_t max_relocs_per_ib;
    uint32_t max_segments;
    uint32_t chip_id;
    uint32_t flags;
    uint64_t lrz_scratch_va;
    uint32_t lrz_scratch_bytes;
    uint32_t reserved_lrz;
    NmPm4LrzTracker *lrz_tracker;
    uint64_t vsc_bo_va;
    uint32_t vsc_bo_bytes;
    uint32_t reserved_vsc;
} NmPm4EmitConfig;

typedef struct NmPm4OqConfig {
    uint64_t scratch_va;
    uint32_t scratch_bytes;
    uint32_t reserved;
    NmResourceToken scratch_token;
} NmPm4OqConfig;

typedef struct NmPm4Ib2Patch {
    uint32_t segment_index;
    uint32_t ib1_word_offset;
    uint32_t ib2_word_offset;
    uint32_t ib2_word_count;
} NmPm4Ib2Patch;

typedef struct NmPm4SegmentedResult {
    uint32_t *words;
    uint32_t word_count;
    NmIbSegmentDesc *segments;
    uint32_t segment_count;
    NmResourceToken *bo_refs;
    uint32_t bo_ref_count;
    NmRelocEntry *relocs;
    uint32_t reloc_count;
    NmFenceDependency *fences;
    uint32_t fence_count;
    uint32_t *ib2_words;
    uint32_t ib2_word_count;
    NmPm4Ib2Patch *ib2_patches;
    uint32_t ib2_patch_count;
} NmPm4SegmentedResult;

typedef struct NmPm4FbGuardStats {
    uint64_t gmem_kept;
    uint64_t sysmem_demoted;
    uint64_t max_tiles_seen;
    uint64_t max_draws_seen;
    uint64_t max_barriers_seen;
} NmPm4FbGuardStats;

typedef struct NmPm4PassEmitStats {
    uint64_t gmem_emitted;
    uint64_t sysmem_emitted;
    uint64_t a740_high_tile_demoted;
} NmPm4PassEmitStats;

typedef struct NmPm4FlexStats {
    uint64_t gmem;
    uint64_t sysmem;
    uint64_t by_zero_draw;
    uint64_t by_16x4;
    uint64_t by_small_rt;
    uint64_t by_load_low_draw;
    uint64_t by_max_bins;
    uint64_t by_replay_cap;
    uint64_t by_ds_persist;
    uint64_t by_plan_sysmem;
    uint64_t by_ib_cap;
    uint64_t by_plan_gmem;
} NmPm4FlexStats;

typedef struct NmPm4PassProfileEntry {
    uint32_t kind;
    uint32_t width;
    uint32_t height;
    uint16_t draws;
    uint16_t mrt;
    uint16_t tiles;
    uint16_t flags;
    uint16_t c0_fmt;
    uint16_t ds_fmt;
    uint32_t ts_start_slot;
    uint32_t ts_end_slot;
    uint32_t barriers_before;
    uint32_t fs_stats;
} NmPm4PassProfileEntry;
#endif /* NATIVE_METAL_PM4_A740_CABI_H */

/* Native Gen8 (A830) C ABI entry points */
NmEmitStatus nm_pm4_a830_emit_batch(const uint8_t *batch_bytes, size_t batch_len,
                                    uint64_t expected_as_generation,
                                    const NmPm4EmitConfig *config,
                                    NmPm4SegmentedResult *out_result);
NmEmitStatus nm_pm4_a830_emit_batch_inprocess(const uint8_t *batch_bytes, size_t batch_len,
                                              uint64_t expected_as_generation,
                                              const NmPm4EmitConfig *config,
                                              NmPm4SegmentedResult *out_result);
NmEmitStatus nm_pm4_a830_emit_batch_inprocess_borrowed(const uint8_t *batch_bytes, size_t batch_len,
                                                       uint64_t expected_as_generation,
                                                       const NmPm4EmitConfig *config,
                                                       NmPm4SegmentedResult *out_result);
NmEmitStatus nm_pm4_a830_emit_batch_with_oq(const uint8_t *batch_bytes, size_t batch_len,
                                            uint64_t expected_as_generation,
                                            const NmPm4EmitConfig *config,
                                            const NmPm4OqConfig *oq_config,
                                            NmPm4SegmentedResult *out_result);
NmEmitStatus nm_pm4_a830_emit_batch_inprocess_with_oq(
    const uint8_t *batch_bytes, size_t batch_len, uint64_t expected_as_generation,
    const NmPm4EmitConfig *config, const NmPm4OqConfig *oq_config,
    NmPm4SegmentedResult *out_result);
NmEmitStatus nm_pm4_a830_emit_batch_inprocess_borrowed_with_oq(
    const uint8_t *batch_bytes, size_t batch_len, uint64_t expected_as_generation,
    const NmPm4EmitConfig *config, const NmPm4OqConfig *oq_config,
    NmPm4SegmentedResult *out_result);
void nm_pm4_a830_release_borrowed(void);
const char *nm_pm4_a830_last_error_detail(void);
void nm_pm4_a830_result_free(NmPm4SegmentedResult *result);
int nm_pm4_a830_take_last_failure(char *site_out, size_t site_cap,
                                  uint32_t *cmd_index_out, uint32_t *opcode_out);
NmEmitStatus nm_pm4_a830_write_rd(const NmPm4SegmentedResult *result, uint64_t base_ib_va,
                                  const char *out_path);
NmEmitStatus nm_pm4_a830_compile_pso_draw_state(
    const NmRenderPipelinePayload *pl,
    const NmRenderPipelineMrtExtPayload *mrt_ext,
    const NmRenderPipelineLinkageExtPayload *link_ext,
    const NmRenderPipelineExt2Payload *ext2,
    uint32_t *out_words, uint32_t out_capacity_words, uint32_t *out_word_count);
NmEmitStatus nm_pm4_a830_compile_pso_draw_state_binning(
    const NmRenderPipelinePayload *pl,
    const NmRenderPipelineMrtExtPayload *mrt_ext,
    const NmRenderPipelineLinkageExtPayload *link_ext,
    const NmRenderPipelineExt2Payload *ext2,
    uint32_t *out_words, uint32_t out_capacity_words, uint32_t *out_word_count);
void nm_pm4_a830_get_fb_guard_stats(NmPm4FbGuardStats *out_stats);
void nm_pm4_a830_get_pass_emit_stats(NmPm4PassEmitStats *out_stats);
void nm_pm4_a830_get_flex_stats(NmPm4FlexStats *out_stats);
uint64_t nm_pm4_a830_get_msaa_gmem_emitted(void);
void nm_pm4_a830_reset_pass_emit_stats(void);
void nm_pm4_a830_profile_arm(uint64_t ts_bo_va, uint32_t max_slots);
uint32_t nm_pm4_a830_profile_take(NmPm4PassProfileEntry *out_entries, uint32_t max_entries,
                                  uint32_t *out_total_slots, uint32_t *out_batch_start_slot,
                                  uint32_t *out_batch_end_slot);

/* Drop-in C ABI aliases expected by rust/native-metal-v2-ffi and NativeAdrenoMetalV2.mm */
NmEmitStatus nm_pm4_a740_emit_batch(const uint8_t *batch_bytes, size_t batch_len,
                                    uint64_t expected_as_generation,
                                    const NmPm4EmitConfig *config,
                                    NmPm4SegmentedResult *out_result);
NmEmitStatus nm_pm4_a740_emit_batch_inprocess(const uint8_t *batch_bytes, size_t batch_len,
                                              uint64_t expected_as_generation,
                                              const NmPm4EmitConfig *config,
                                              NmPm4SegmentedResult *out_result);
NmEmitStatus nm_pm4_a740_emit_batch_inprocess_borrowed(const uint8_t *batch_bytes, size_t batch_len,
                                                       uint64_t expected_as_generation,
                                                       const NmPm4EmitConfig *config,
                                                       NmPm4SegmentedResult *out_result);
NmEmitStatus nm_pm4_a740_emit_batch_with_oq(const uint8_t *batch_bytes, size_t batch_len,
                                            uint64_t expected_as_generation,
                                            const NmPm4EmitConfig *config,
                                            const NmPm4OqConfig *oq_config,
                                            NmPm4SegmentedResult *out_result);
NmEmitStatus nm_pm4_a740_emit_batch_inprocess_with_oq(
    const uint8_t *batch_bytes, size_t batch_len, uint64_t expected_as_generation,
    const NmPm4EmitConfig *config, const NmPm4OqConfig *oq_config,
    NmPm4SegmentedResult *out_result);
NmEmitStatus nm_pm4_a740_emit_batch_inprocess_borrowed_with_oq(
    const uint8_t *batch_bytes, size_t batch_len, uint64_t expected_as_generation,
    const NmPm4EmitConfig *config, const NmPm4OqConfig *oq_config,
    NmPm4SegmentedResult *out_result);
void nm_pm4_a740_release_borrowed(void);
const char *nm_pm4_a740_last_error_detail(void);
void nm_pm4_a740_result_free(NmPm4SegmentedResult *result);
int nm_pm4_a740_take_last_failure(char *site_out, size_t site_cap,
                                  uint32_t *cmd_index_out, uint32_t *opcode_out);
NmEmitStatus nm_pm4_a740_write_rd(const NmPm4SegmentedResult *result, uint64_t base_ib_va,
                                  const char *out_path);
NmEmitStatus nm_pm4_a740_compile_pso_draw_state(
    const NmRenderPipelinePayload *pl,
    const NmRenderPipelineMrtExtPayload *mrt_ext,
    const NmRenderPipelineLinkageExtPayload *link_ext,
    const NmRenderPipelineExt2Payload *ext2,
    uint32_t *out_words, uint32_t out_capacity_words, uint32_t *out_word_count);
NmEmitStatus nm_pm4_a740_compile_pso_draw_state_binning(
    const NmRenderPipelinePayload *pl,
    const NmRenderPipelineMrtExtPayload *mrt_ext,
    const NmRenderPipelineLinkageExtPayload *link_ext,
    const NmRenderPipelineExt2Payload *ext2,
    uint32_t *out_words, uint32_t out_capacity_words, uint32_t *out_word_count);
void nm_pm4_a740_get_fb_guard_stats(NmPm4FbGuardStats *out_stats);
void nm_pm4_a740_get_pass_emit_stats(NmPm4PassEmitStats *out_stats);
void nm_pm4_a740_get_flex_stats(NmPm4FlexStats *out_stats);
uint64_t nm_pm4_a740_get_msaa_gmem_emitted(void);
void nm_pm4_a740_reset_pass_emit_stats(void);
void nm_pm4_a740_set_a740_gmem_clear_ubwc_override(int state);
void nm_pm4_a740_set_a740_3d_sysmem_1x_override(int state);
void nm_pm4_a740_set_a740_prefer_sysmem_1x_override(int state);
void nm_pm4_a740_profile_arm(uint64_t ts_bo_va, uint32_t max_slots);
uint32_t nm_pm4_a740_profile_take(NmPm4PassProfileEntry *out_entries, uint32_t max_entries,
                                  uint32_t *out_total_slots, uint32_t *out_batch_start_slot,
                                  uint32_t *out_batch_end_slot);

#ifdef __cplusplus
}
#endif

#endif /* NATIVE_METAL_PM4_A830_CABI_H */
