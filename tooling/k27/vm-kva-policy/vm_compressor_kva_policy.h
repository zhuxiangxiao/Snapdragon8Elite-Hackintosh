/* SPDX-License-Identifier: APSL-2.0 */
/*
 * Runtime kernel-VA budget policy for compressor_map sizing
 * (osfmk/vm/vm_compressor.c, vm_compressor_fit_kva), written in plain inline C
 * so host unit tests compile the exact same logic; the copy embedded in
 * k27/patches/k273/0020-vm-desktop-sizing-and-kva-bounded-compressor.patch is
 * byte for byte this file.
 */
#ifndef _VM_VM_COMPRESSOR_KVA_POLICY_H_
#define _VM_VM_COMPRESSOR_KVA_POLICY_H_

#include <stdbool.h>
#include <stdint.h>

static inline uint64_t
vm_compressor_kva_round_page(uint64_t val, uint64_t map_page_size)
{
	uint64_t mask = map_page_size - 1ULL;
	if (val > UINT64_MAX - mask) {
		return UINT64_MAX;
	}
	return (val + mask) & ~mask;
}

static inline uint64_t
vm_compressor_kva_total_size(uint32_t segments, uint32_t seg_allocsize,
    uint32_t entry_size, uint64_t fixed_overhead, uint64_t map_page_size)
{
	uint64_t arr;
	uint64_t bufs;
	uint64_t sum;

	if (map_page_size == 0 || (map_page_size & (map_page_size - 1ULL)) != 0) {
		return UINT64_MAX;
	}
	arr = vm_compressor_kva_round_page((uint64_t)entry_size * (uint64_t)segments, map_page_size);
	bufs = vm_compressor_kva_round_page((uint64_t)seg_allocsize * (uint64_t)segments, map_page_size);
	if (arr > UINT64_MAX - bufs) {
		return UINT64_MAX;
	}
	sum = arr + bufs;
	if (sum > UINT64_MAX - fixed_overhead) {
		return UINT64_MAX;
	}
	return sum + fixed_overhead;
}

/*
 * The VA budget the compressor submap may claim out of the kernel VA left
 * after every other claim. With swap active the claim is half of what is
 * left, the same split kmem_add_extra_claims() gives kmem_ptr and kmem_data.
 * Without swap (vm_compressor=2) compressed segments can never be written
 * out, so a full segment is dead weight: keep a 2 GiB floor for the
 * kmem_ptr/kmem_data ranges and cap the claim at 6 GiB, never below half.
 */
static inline uint64_t
vm_compressor_kva_budget(uint64_t avail_va, bool swap_active)
{
	const uint64_t kmem_floor = 2ULL << 30;
	const uint64_t noswap_cap = 6ULL << 30;
	const uint64_t half = avail_va / 2ULL;
	uint64_t candidate;

	if (swap_active) {
		return half;
	}
	if (avail_va <= (4ULL << 30)) {
		return half;
	}
	candidate = avail_va - kmem_floor;
	if (candidate > noswap_cap) {
		candidate = noswap_cap;
	}
	return candidate > half ? candidate : half;
}

/*
 * The largest segment count whose compressor submap (segment array + segment
 * buffers + fixed overhead) fits the VA budget, never growing past
 * current_segments. Returns 0 when the budget cannot cover the fixed overhead.
 */
static inline uint32_t
vm_compressor_kva_cap_segments(uint64_t avail_va, bool swap_active,
    uint32_t current_segments, uint32_t seg_allocsize, uint32_t entry_size,
    uint64_t fixed_overhead, uint64_t map_page_size)
{
	uint64_t budget = vm_compressor_kva_budget(avail_va, swap_active);
	uint64_t per_seg;
	uint64_t est;
	uint32_t capped;

	if (current_segments == 0 || seg_allocsize == 0 ||
	    map_page_size == 0 || (map_page_size & (map_page_size - 1ULL)) != 0) {
		return 0;
	}
	if (vm_compressor_kva_total_size(current_segments, seg_allocsize,
	    entry_size, fixed_overhead, map_page_size) <= budget) {
		return current_segments;
	}
	if (budget <= fixed_overhead) {
		return 0;
	}
	per_seg = (uint64_t)seg_allocsize + (uint64_t)entry_size;
	est = (budget - fixed_overhead) / per_seg;
	capped = (est > (uint64_t)current_segments) ? current_segments : (uint32_t)est;
	while (capped > 0 && vm_compressor_kva_total_size(capped, seg_allocsize,
	    entry_size, fixed_overhead, map_page_size) > budget) {
		capped--;
	}
	return capped;
}

#endif /* _VM_VM_COMPRESSOR_KVA_POLICY_H_ */
