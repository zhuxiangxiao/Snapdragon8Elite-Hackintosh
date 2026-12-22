/* SPDX-License-Identifier: MIT */
/*
 * nmv2_pvtmem.h — Stage C C.5: Large Shadow-Blur Private Memory (16 KiB/fiber)
 * pure-C isolation layer for NativeAdrenoMetalV2 (Adreno 830 / Gen8 / A8XX).
 *
 * Per AGX-SPEC-StageC-Wave1.md §4 MERGED WITH AGX-RULING-StageC-C5.md (ruling
 * supersedes on conflict; ruling point: STACK_OFFSET uses a6xx.xml OFFSET[18:0]
 * shr=11, i.e. per_sp_size >> 11, NOT the spec's erroneous >> 12).
 *
 * Hardware truth (read-only verified before implementation):
 *   - v0016-stage/mesa .../registers/adreno/a6xx.xml L3792-3816:
 *       a6xx_sp_xs_pvt_mem_param.MEMSIZEPERITEM  [7:0]  shr=9   (512 B units)
 *       a6xx_sp_xs_pvt_mem_size.TOTALPVTMEMSIZE  [17:0] shr=12  (4 KiB units)
 *       a6xx_sp_xs_pvt_mem_size.PERWAVEMEMLAYOUT pos=31
 *       a6xx_sp_xs_pvt_mem_stack_offset.OFFSET   [18:0] shr=11  (2 KiB units)
 *   - Adreno 830 (chip_id 0x44050001): num_sp_cores=6, fibers_per_sp=4096,
 *     QCTDD10982019_double_pvtmem_size=false (no doubling).
 *   - air2ir3 BINDING-ABI.md §3.10: per_fiber = next_pow2(align(pvtmem,512)),
 *     per_sp = align(per_fiber*4096, 4096), grow-only pool.
 *
 * Header-only static-inline, ZERO dependencies (no Mesa NIR, no Apple SDK), so
 * it is 100% host-testable and usable by ir3_gen8, pm4_a830 and metal_spi
 * without any build-system or cross-module source changes (AGX-SPEC §0.2:
 * "Host 上仅通过纯 C 隔离层单测覆盖逻辑").
 */
#ifndef NMV2_PVTMEM_H
#define NMV2_PVTMEM_H

#include <stdbool.h>
#include <stdint.h>

#include "nmv2_contract.h" /* nmv2_status_t, nmv2_stage_t */

#ifdef __cplusplus
extern "C" {
#endif

/* -------------------------------------------------------------------------- */
/* Adreno 830 private-memory hardware constants                                */
/* -------------------------------------------------------------------------- */

#define NMV2_A830_NUM_SP_CORES         8u    /* Gen8 physical SP index ceiling (>= 6 active SPs) */
#define NMV2_A830_FIBERS_PER_SP        4096u /* 64 * 2 * 32 */
/* QCTDD10982019 (Adreno 830 / a8xx_gen1 silicon erratum): hardware computes per-wave
 * private-memory offsets assuming wave128 stride even under wave64 execution, so per-SP
 * pvtmem span must be doubled (8192 fiber slots/SP) to prevent SP_k waves clobbering SP_{k+1}. */
#define NMV2_A830_PVTMEM_SLOTS_PER_SP  (NMV2_A830_FIBERS_PER_SP * 2u)
#define NMV2_A830_MAX_PVTMEM_PER_FIBER 16384u /* 16 KiB design cap (ir3 gate) */
#define NMV2_A830_PVTMEM_POOL_BUDGET   (512u * 1024u * 1024u) /* 512 MiB ceiling */

/* MEMSIZEPERITEM / TOTALPVTMEMSIZE / OFFSET field upper bounds (ruling §2). */
#define NMV2_PVTMEM_MEMSIZEPERITEM_MAX 0xFFu    /* [7:0]   */
#define NMV2_PVTMEM_TOTALSIZE_MAX      0x3FFFFu /* [17:0]  */
#define NMV2_PVTMEM_STACKOFF_MAX       0x7FFFFu /* [18:0]  */

/* -------------------------------------------------------------------------- */
/* Helpers                                                                     */
/* -------------------------------------------------------------------------- */

static inline uint64_t nmv2_pvtmem_align(uint64_t value, uint64_t align) {
    return (value + align - 1ULL) & ~(align - 1ULL);
}

/* Round up to a power of two (v >= 1). v == 0 returns 1 (callers guard 0). */
static inline uint64_t nmv2_pvtmem_next_pow2(uint64_t v) {
    uint64_t p = 1ULL;
    while (p < v) p <<= 1;
    return p;
}

/* -------------------------------------------------------------------------- */
/* Budget: per_fiber / per_sp / total (64-bit, overflow-safe)                  */
/* -------------------------------------------------------------------------- */

/*
 * per_fiber_size = next_pow2(align(pvtmem_size, 512))
 * per_sp_size    = align(per_fiber_size * 8192, 4096)   (QCTDD10982019 2x wave128 span)
 * total_size     = 8 * per_sp_size                      (Gen8 physical SP ceiling)
 *
 * pvtmem_size == 0 yields all-zero. No status: the capacity gates are
 * nmv2_pvtmem_check_capacity (ir3) and the field bounds in *_encode.
 */
static inline void nmv2_pvtmem_budget(uint32_t pvtmem_size,
                                      uint32_t *out_per_fiber,
                                      uint64_t *out_per_sp,
                                      uint64_t *out_total) {
    uint64_t per_fiber = 0ULL, per_sp = 0ULL, total = 0ULL;
    if (pvtmem_size != 0u) {
        per_fiber = nmv2_pvtmem_next_pow2(nmv2_pvtmem_align(pvtmem_size, 512ULL));
        per_sp = nmv2_pvtmem_align(per_fiber * (uint64_t)NMV2_A830_PVTMEM_SLOTS_PER_SP, 4096ULL);
        total = (uint64_t)NMV2_A830_NUM_SP_CORES * per_sp;
    }
    if (out_per_fiber) *out_per_fiber = (uint32_t)per_fiber;
    if (out_per_sp) *out_per_sp = per_sp;
    if (out_total) *out_total = total;
}

/*
 * ir3_gen8 compile-time / deserialize-time gate (AGX-SPEC §4.2): reject any
 * pvtmem_size above the 16 KiB/fiber design cap. Returns NMV2_ERR_CAPACITY.
 */
static inline nmv2_status_t nmv2_pvtmem_check_capacity(uint32_t pvtmem_size) {
    return (pvtmem_size > NMV2_A830_MAX_PVTMEM_PER_FIBER)
               ? NMV2_ERR_CAPACITY
               : NMV2_OK;
}

/* -------------------------------------------------------------------------- */
/* 4-register encoding (AGX-RULING-StageC-C5 §2)                               */
/* -------------------------------------------------------------------------- */

/*
 * Encode SP_xS_PVT_MEM_{PARAM,BASE,SIZE,STACK_OFFSET}.
 *
 * Zero-disable (pvtmem_size == 0 || scratch_iova == 0): all four registers 0.
 * Otherwise per ruling §2:
 *   PARAM        = (per_fiber_size >> 9) & 0xFF            (bits[31:8] stay 0)
 *   BASE         = scratch_iova                            (64-bit, emit_reg64)
 *   SIZE         = ((per_sp_size >> 12) & 0x3FFFF)
 *                  | (stage==COMPUTE && per_wave ? (1u<<31) : 0)
 *   STACK_OFFSET = (per_sp_size >> 11) & 0x7FFFF
 *
 * Field-bound checks (ruling §2): MEMSIZEPERITEM 8-bit, TOTALPVTMEMSIZE 18-bit,
 * OFFSET 19-bit; out-of-range returns NMV2_ERR_CAPACITY (refuse to emit).
 */
static inline nmv2_status_t nmv2_pvtmem_encode(uint32_t pvtmem_size,
                                               bool pvtmem_per_wave,
                                               nmv2_stage_t stage,
                                               uint64_t scratch_iova,
                                               uint32_t *out_param,
                                               uint64_t *out_base,
                                               uint32_t *out_size,
                                               uint32_t *out_stack) {
    if (pvtmem_size == 0u || scratch_iova == 0ULL) {
        if (out_param) *out_param = 0u;
        if (out_base) *out_base = 0ULL;
        if (out_size) *out_size = 0u;
        if (out_stack) *out_stack = 0u;
        return NMV2_OK;
    }

    uint32_t per_fiber = 0u;
    uint64_t per_sp = 0ULL, total = 0ULL;
    nmv2_pvtmem_budget(pvtmem_size, &per_fiber, &per_sp, &total);

    if (((uint32_t)(per_fiber >> 9)) > NMV2_PVTMEM_MEMSIZEPERITEM_MAX)
        return NMV2_ERR_CAPACITY;
    if ((per_sp >> 12) > NMV2_PVTMEM_TOTALSIZE_MAX)
        return NMV2_ERR_CAPACITY;
    if ((per_sp >> 11) > NMV2_PVTMEM_STACKOFF_MAX)
        return NMV2_ERR_CAPACITY;

    uint32_t param = ((uint32_t)(per_fiber >> 9)) & NMV2_PVTMEM_MEMSIZEPERITEM_MAX;
    uint64_t base = (uint64_t)scratch_iova;
    uint32_t size = (((uint32_t)(per_sp >> 12)) & NMV2_PVTMEM_TOTALSIZE_MAX) |
                    ((stage == NMV2_STAGE_COMPUTE && pvtmem_per_wave) ? (1u << 31) : 0u);
    uint32_t stack = ((uint32_t)(per_sp >> 11)) & NMV2_PVTMEM_STACKOFF_MAX;

    if (out_param) *out_param = param;
    if (out_base) *out_base = base;
    if (out_size) *out_size = size;
    if (out_stack) *out_stack = stack;
    return NMV2_OK;
}

/* -------------------------------------------------------------------------- */
/* Grow-only scratch pool (AGX-SPEC §4.2 point 4)                              */
/* -------------------------------------------------------------------------- */

typedef struct nmv2_pvtmem_scratch_pool {
    uint64_t current_bytes; /* 0 = not yet allocated */
} nmv2_pvtmem_scratch_pool_t;

/*
 * Lazily grow the scratch pool for a given pvtmem_size. pool_alloc is aligned
 * to 2 MiB; the pool only ever grows (new = max(current, pool_alloc)), never
 * shrinks. pvtmem_size == 0 does not trigger allocation. Returns
 * NMV2_ERR_CAPACITY when pool_alloc exceeds the 512 MiB budget.
 *
 * The actual BO allocation / deferred free-after-fence lives in
 * metal_spi (NMV2CommandBuffer.mm / NMV2Device) and is a 204 integration step;
 * this pure-C layer carries the grow-only decision logic that is host-tested.
 */
static inline nmv2_status_t nmv2_pvtmem_pool_acquire(nmv2_pvtmem_scratch_pool_t *pool,
                                                     uint32_t pvtmem_size,
                                                     uint64_t *out_bytes) {
    if (!pool) return NMV2_ERR_INVALID_ARG;
    if (pvtmem_size == 0u) {
        if (out_bytes) *out_bytes = pool->current_bytes;
        return NMV2_OK;
    }
    uint32_t per_fiber = 0u;
    uint64_t per_sp = 0ULL, total = 0ULL;
    nmv2_pvtmem_budget(pvtmem_size, &per_fiber, &per_sp, &total);
    uint64_t pool_alloc = nmv2_pvtmem_align(total, 2ULL * 1024ULL * 1024ULL);
    if (pool_alloc > NMV2_A830_PVTMEM_POOL_BUDGET)
        return NMV2_ERR_CAPACITY;
    uint64_t new_bytes = pool->current_bytes;
    if (pool_alloc > new_bytes) new_bytes = pool_alloc; /* grow-only */
    pool->current_bytes = new_bytes;
    if (out_bytes) *out_bytes = new_bytes;
    return NMV2_OK;
}

#ifdef __cplusplus
}
#endif

#endif /* NMV2_PVTMEM_H */
