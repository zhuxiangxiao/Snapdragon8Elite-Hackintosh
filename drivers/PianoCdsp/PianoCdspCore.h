/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * PianoCdspCore.h: Pure-C, allocation-free FastRPC SMQ v2 multi-buffer / zero-copy
 * packet encoder & SM8750 CDSP 32-bit IOVA + ARMv8 Stage-1 SMMU page-table helpers.
 */
#ifndef PIANO_CDSP_CORE_H
#define PIANO_CDSP_CORE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PIANO_CDSP_ALIGN         128u
#define PIANO_CDSP_MAX_FDLIST    16u
#define PIANO_CDSP_MAX_CRCLIST   64u
#define PIANO_CDSP_MAX_ARGS      16u

#define PIANO_CDSP_HANDLE_REMOTECTL  0u
#define PIANO_CDSP_HANDLE_INIT       1u
#define PIANO_CDSP_HANDLE_UTILITIES  2u
#define PIANO_CDSP_HANDLE_LISTENER   3u

#define PIANO_CDSP_RMID_INIT_ATTACH       0u
#define PIANO_CDSP_RMID_INIT_RELEASE      1u
#define PIANO_CDSP_RMID_INIT_MMAP         4u
#define PIANO_CDSP_RMID_INIT_MUNMAP       5u
#define PIANO_CDSP_RMID_INIT_CREATE       6u
#define PIANO_CDSP_RMID_INIT_CREATE_ATTR  7u
#define PIANO_CDSP_RMID_INIT_MEM_MAP      10u
#define PIANO_CDSP_RMID_INIT_MEM_UNMAP    11u

static inline uint32_t piano_cdsp_scalars(uint32_t attr, uint32_t method,
                                          uint32_t in_bufs, uint32_t out_bufs,
                                          uint32_t in_handles, uint32_t out_handles) {
    return ((attr & 0x7u) << 29)
         | ((method & 0x1Fu) << 24)
         | ((in_bufs & 0xFFu) << 16)
         | ((out_bufs & 0xFFu) << 8)
         | ((in_handles & 0xFu) << 4)
         | (out_handles & 0xFu);
}

static inline uint32_t piano_cdsp_sc_inbufs(uint32_t sc)     { return (sc >> 16) & 0xFFu; }
static inline uint32_t piano_cdsp_sc_outbufs(uint32_t sc)    { return (sc >> 8)  & 0xFFu; }
static inline uint32_t piano_cdsp_sc_inhandles(uint32_t sc)  { return (sc >> 4)  & 0xFu; }
static inline uint32_t piano_cdsp_sc_outhandles(uint32_t sc) { return sc & 0xFu; }
static inline uint32_t piano_cdsp_sc_total(uint32_t sc) {
    return piano_cdsp_sc_inbufs(sc) + piano_cdsp_sc_outbufs(sc)
         + piano_cdsp_sc_inhandles(sc) + piano_cdsp_sc_outhandles(sc);
}

typedef struct {
    int32_t  client_id;
    int32_t  tid;
    uint64_t ctx;
    uint32_t handle;
    uint32_t sc;
    uint64_t addr;
    uint64_t size;
} PianoCdspMsg;

typedef struct {
    uint64_t ctx;
    int32_t  retval;
    uint32_t pad;
} PianoCdspRsp;

typedef struct {
    void    *ptr;
    uint64_t len;
    uint64_t mapped_iova;
    uint64_t mapped_page_size;
    int32_t  dmabuf_fd;
    uint64_t offset;
    uint8_t  is_mapped;
} PianoCdspPackArg;

typedef struct {
    uint32_t in_bufs;
    uint32_t out_bufs;
    uint32_t in_handles;
    uint32_t out_handles;
    uint32_t total_count;
    uint32_t pkt_size;
    uint32_t aligned_size;
    uint32_t arg_off[PIANO_CDSP_MAX_ARGS];
    uint64_t arg_len[PIANO_CDSP_MAX_ARGS];
    uint8_t  is_mapped[PIANO_CDSP_MAX_ARGS];
} PianoCdspPackLayout;

int piano_cdsp_pack_invoke(uint8_t *ctrl_va, uint64_t ctrl_iova, uint32_t ctrl_cap,
                           int32_t client_id, int32_t tid, uint64_t ctx,
                           uint32_t handle, uint32_t sc,
                           const PianoCdspPackArg *args,
                           PianoCdspPackLayout *out_layout,
                           PianoCdspMsg *out_msg);

void piano_cdsp_unpack_outputs(const uint8_t *ctrl_va, const PianoCdspPackLayout *layout,
                               const PianoCdspPackArg *args);

int piano_cdsp_parse_rsp(const uint8_t *buf, uint32_t len, PianoCdspRsp *out);

/* ==================== CDSP 32-bit IOVA & Stage-1 Page Table ==================== */

#define PIANO_CDSP_IOVA_MAX_SLOTS 256u

typedef struct {
    uint32_t start;
    uint32_t size;
    uint8_t  used;
} PianoCdspIovaSlot;

typedef struct {
    uint32_t base;
    uint32_t limit;
    PianoCdspIovaSlot slots[PIANO_CDSP_IOVA_MAX_SLOTS];
} PianoCdspIovaAlloc;

void piano_cdsp_iova_init(PianoCdspIovaAlloc *a, uint32_t base, uint32_t size);
uint32_t piano_cdsp_iova_alloc(PianoCdspIovaAlloc *a, uint32_t size, uint32_t align);
void piano_cdsp_iova_free(PianoCdspIovaAlloc *a, uint32_t addr);

/* Stage-1 ARMv8 4K-granule (T0SZ=28 -> 64 GiB, L1 covers 1 GiB/entry, L2 2 MiB/entry, L3 4 KiB/entry).
 * MAIR0 = 0xF404FF44 (matches SM8750 VideoSmmu.h / Linux io-pgtable-arm):
 *   AttrIdx 0 = 0x44 (NC), AttrIdx 1 = 0xFF (WB-RWA), AttrIdx 2 = 0x04 (Device), AttrIdx 3 = 0xF4.
 * Use AttrIdx 1 (bit 2 = 1) + AF=1 + SH=ISH(3) + AP=RW_EL1/0(1) for dma-coherent SM8750 CDSP.
 */
#define PIANO_CDSP_PT_PTE_VALID    0x3ULL
#define PIANO_CDSP_PT_BLK_VALID    0x1ULL
#define PIANO_CDSP_PT_ATTR_WB_IS   ((1ULL << 10) | (3ULL << 8) | (1ULL << 6) | (1ULL << 2))
#define PIANO_CDSP_PT_PAGE_WB_IS   (PIANO_CDSP_PT_ATTR_WB_IS | PIANO_CDSP_PT_PTE_VALID)
#define PIANO_CDSP_PT_BLOCK_WB_IS  (PIANO_CDSP_PT_ATTR_WB_IS | PIANO_CDSP_PT_BLK_VALID)

typedef struct {
    void *ctx;
    int (*alloc_pt_page)(void *ctx, uint64_t **out_va, uint64_t *out_pa);
    void (*clean_cache)(void *ctx, const void *va, size_t len);
} PianoCdspPtOps;

typedef struct {
    uint64_t *l1_va;
    uint64_t  l1_pa;
    uint64_t *l2_va[4];
    uint64_t  l2_pa[4];
    uint64_t **l3_va[4];
    uint64_t  *l3_pa[4];
    PianoCdspPtOps ops;
} PianoCdspPt;

int piano_cdsp_pt_map_contig_run(PianoCdspPt *pt, uint32_t iova, uint64_t pa, uint64_t run_bytes);
int piano_cdsp_pt_unmap_range(PianoCdspPt *pt, uint32_t iova, uint64_t bytes);

#ifdef __cplusplus
}
#endif

#endif /* PIANO_CDSP_CORE_H */
