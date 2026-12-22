/* SPDX-License-Identifier: MIT */
/*
 * nmv2_transport.h — Self-contained PianoA830 UserClient ABI v2 wire structs
 * and transport API (IOKit 'NTNL' tunnel backend + deterministic Linux mock).
 *
 * Wire definitions match Package PianoA830/adreno830/NativeAdrenoABI.h v2
 * (NativeAdrenoAbiVersion == 2, MaxBuffers == 128, Submit == 3104 bytes).
 */

#ifndef NMV2_TRANSPORT_H
#define NMV2_TRANSPORT_H

#include "nmv2_contract.h"

#ifdef __cplusplus
extern "C" {
#endif

#define NMV2_TUNNEL_MAGIC_WORD   0x4E544E4Cu /* 'NTNL' */
#define NMV2_TUNNEL_PROBE_METHOD 0xFFFFFFFFu
#define NMV2_TUNNEL_MAX_PROBE    32u
#define NMV2_ABI_SUBMIT_V1_BYTES 416u        /* 32 + 24 * 16: must be rejected */

/* B6-3a: BO-cache budget knobs (shared by the transport cache and host tests).
 * Baseline 0051 async BO cache budget vs the WindowServer transient pool
 * (upstream patch-ws-gmem-ab.py: 96 MiB pool, MaxBo 16 MiB, Count 256). */
#define NMV2_BO_CACHE_MAX_ENTRIES  128u
#define NMV2_BO_CACHE_MAX_BYTES    (UINT64_C(64) * 1024u * 1024u)
#define NMV2_BO_CACHE_WS_MAX_BYTES    (UINT64_C(96) * 1024u * 1024u)
#define NMV2_BO_CACHE_WS_MAX_ENTRIES  256u
#define NMV2_BO_CACHE_WS_MAX_BO       (UINT64_C(16) * 1024u * 1024u)

enum NativeAdrenoFenceFlags {
    NativeAdrenoFenceFlagLost       = (1u << 0),
    NativeAdrenoFenceFlagPolling    = (1u << 1),
    NativeAdrenoFenceFlagRecovering = (1u << 2)
};

enum NativeAdrenoDisplayHoldWireOp {
    NativeAdrenoDisplayHoldOpTakeOrEnd = 0u,
    NativeAdrenoDisplayHoldOpAbandon   = 1u,
    NativeAdrenoDisplayHoldOpNoteSync  = 2u
};

typedef struct NativeAdrenoAbiFencePage {
    uint32_t magic;    /* 'FNC1' = 0x464E4331u */
    uint32_t version;  /* 2u */
    uint32_t retired;  /* latest hardware retired fence */
    uint32_t flags;    /* NativeAdrenoFenceFlag* */
    uint32_t epoch;    /* recovery/fault generation */
    uint32_t reserved;
} NativeAdrenoAbiFencePage;

typedef struct NativeAdrenoAbiDisplayHold {
    uint64_t ticket;
    uint32_t op;
    uint32_t reserved;
} NativeAdrenoAbiDisplayHold;

typedef struct NativeAdrenoAbiDisplayHoldReply {
    uint64_t ticket;
} NativeAdrenoAbiDisplayHoldReply;

/* -------------------------------------------------------------------------- */
/* Canonical PianoA830 UserClient ABI v2 Wire Definitions                     */
/* -------------------------------------------------------------------------- */

#ifndef NATIVE_ADRENO_ABI_H
#define NATIVE_ADRENO_ABI_H

enum {
    NativeAdrenoAbiVersion         = 2,
    NativeAdrenoAbiMaxBuffers      = 128,
    NativeAdrenoAbiMaxBoBytesShift = 28,
    NativeAdrenoMethodQuery        = 1,
    NativeAdrenoMethodBoAlloc      = 2,
    NativeAdrenoMethodBoMap        = 3,
    NativeAdrenoMethodBoFree       = 4,
    NativeAdrenoMethodSubmit       = 5,
    NativeAdrenoMethodWaitFence    = 6,
    NativeAdrenoMethodGetTimestamp = 7,
    NativeAdrenoMethodGetStatus    = 8,
    NativeAdrenoMethodSetMetadata  = 9,
    NativeAdrenoMethodGetMetadata  = 10,
    NativeAdrenoMethodCreateQueue  = 11,
    NativeAdrenoMethodCloseQueue   = 12,
    NativeAdrenoMethodBoCpuMap     = 13,
    NativeAdrenoMethodBoCpuUnmap   = 14,
    NativeAdrenoMethodGetDeviceInfo= 15,
    NativeAdrenoMethodBoImport     = 16,
    NativeAdrenoAbiMetadataBytes   = 64,
    NativeAdrenoAbiMaxQueues       = 8
};

enum {
    NativeAdrenoParamsHostImport     = 1,
    NativeAdrenoParamsOwnedCoherent  = 2, /* v1 legacy; never set on A830 v2 */
    NativeAdrenoParamsGpuPrivate     = 4
};

enum {
    NativeAdrenoBoAllocGpuPrivate    = 4
};

enum {
    NativeAdrenoDeviceClientIova     = 1,
    NativeAdrenoDeviceCachedCoherent = 2
};

typedef struct NativeAdrenoAbiParams {
    uint32_t abi_version;
    uint32_t input_bits;
    uint32_t output_bits;
    uint32_t flags;
    uint64_t max_bo_bytes;
} NativeAdrenoAbiParams;

typedef struct NativeAdrenoAbiBoAlloc {
    uint64_t bytes;
    uint32_t align_log2;
    uint32_t contiguous;
} NativeAdrenoAbiBoAlloc;

typedef struct NativeAdrenoAbiBoAllocReply {
    uint64_t handle;
} NativeAdrenoAbiBoAllocReply;

typedef struct NativeAdrenoAbiBoImport {
    uint64_t address;
    uint64_t bytes;
} NativeAdrenoAbiBoImport;

typedef struct NativeAdrenoAbiBoMap {
    uint64_t handle;
    uint64_t iova;
    uint32_t permissions;
    uint32_t writeback;
    uint32_t shareability;
    uint32_t reserved;
} NativeAdrenoAbiBoMap;

typedef struct NativeAdrenoAbiBoMapReply {
    uint64_t iova;
} NativeAdrenoAbiBoMapReply;

typedef struct NativeAdrenoAbiBoFree {
    uint64_t handle;
} NativeAdrenoAbiBoFree;

typedef struct NativeAdrenoAbiSubmitBuffer {
    uint64_t handle;
    uint64_t iova;
    uint64_t bytes;
} NativeAdrenoAbiSubmitBuffer;

typedef struct NativeAdrenoAbiSubmit {
    uint32_t buffer_count;
    uint32_t reserved;
    uint64_t queue;
    uint64_t wait_fence;
    uint64_t wait_timeout_ns;
    NativeAdrenoAbiSubmitBuffer buffers[NativeAdrenoAbiMaxBuffers];
} NativeAdrenoAbiSubmit;

typedef struct NativeAdrenoAbiMetadata {
    uint64_t handle;
    uint32_t bytes;
    uint32_t reserved;
    char text[NativeAdrenoAbiMetadataBytes];
} NativeAdrenoAbiMetadata;

typedef struct NativeAdrenoAbiSubmitReply {
    uint64_t fence;
} NativeAdrenoAbiSubmitReply;

typedef struct NativeAdrenoAbiWaitFence {
    uint64_t fence;
    uint64_t timeout_ns;
} NativeAdrenoAbiWaitFence;

typedef struct NativeAdrenoAbiTimestamp {
    uint64_t ticks;
} NativeAdrenoAbiTimestamp;

typedef struct NativeAdrenoAbiBoCpuMap {
    uint64_t handle;
} NativeAdrenoAbiBoCpuMap;

typedef struct NativeAdrenoAbiBoCpuMapReply {
    uint32_t token;
    uint32_t reserved;
    uint64_t bytes;
} NativeAdrenoAbiBoCpuMapReply;

typedef struct NativeAdrenoAbiBoCpuUnmap {
    uint64_t handle;
    uint32_t token;
    uint32_t reserved;
} NativeAdrenoAbiBoCpuUnmap;

typedef struct NativeAdrenoAbiQueue {
    uint64_t queue;
} NativeAdrenoAbiQueue;

typedef struct NativeAdrenoAbiQueueReply {
    uint64_t queue;
} NativeAdrenoAbiQueueReply;

typedef struct NativeAdrenoAbiStatus {
    uint64_t faults;
    uint64_t suspends;
} NativeAdrenoAbiStatus;

typedef struct NativeAdrenoAbiDeviceInfo {
    uint32_t chip_id;
    uint32_t gmem_bytes;
    uint64_t gmem_base;
    uint64_t uche_trap_base;
    uint64_t va_start;
    uint64_t va_size;
    uint32_t highest_bank_bit;
    uint32_t ubwc_swizzle;
    uint32_t macrotile_mode;
    uint32_t ubwc_version;
    uint32_t flags;
    uint32_t reserved;
} NativeAdrenoAbiDeviceInfo;

#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
_Static_assert(sizeof(NativeAdrenoAbiDeviceInfo) == 64, "ABI DeviceInfo layout");
_Static_assert(sizeof(NativeAdrenoAbiParams) == 24, "ABI Params layout");
_Static_assert(sizeof(NativeAdrenoAbiBoAlloc) == 16, "ABI BoAlloc layout");
_Static_assert(sizeof(NativeAdrenoAbiBoAllocReply) == 8, "ABI BoAllocReply layout");
_Static_assert(sizeof(NativeAdrenoAbiBoImport) == 16, "ABI BoImport layout");
_Static_assert(sizeof(NativeAdrenoAbiBoMap) == 32, "ABI BoMap layout");
_Static_assert(sizeof(NativeAdrenoAbiBoMapReply) == 8, "ABI BoMapReply layout");
_Static_assert(sizeof(NativeAdrenoAbiBoFree) == 8, "ABI BoFree layout");
_Static_assert(sizeof(NativeAdrenoAbiSubmitBuffer) == 24, "ABI SubmitBuffer layout");
_Static_assert(sizeof(NativeAdrenoAbiSubmit) == 3104, "ABI v2 Submit layout");
_Static_assert(sizeof(NativeAdrenoAbiBoCpuMap) == 8, "ABI BoCpuMap layout");
_Static_assert(sizeof(NativeAdrenoAbiBoCpuMapReply) == 16, "ABI BoCpuMapReply layout");
_Static_assert(sizeof(NativeAdrenoAbiBoCpuUnmap) == 16, "ABI BoCpuUnmap layout");
_Static_assert(sizeof(NativeAdrenoAbiQueue) == 8, "ABI Queue layout");
_Static_assert(sizeof(NativeAdrenoAbiQueueReply) == 8, "ABI QueueReply layout");
_Static_assert(sizeof(NativeAdrenoAbiMetadata) == 80, "ABI Metadata layout");
_Static_assert(sizeof(NativeAdrenoAbiSubmitReply) == 8, "ABI SubmitReply layout");
_Static_assert(sizeof(NativeAdrenoAbiWaitFence) == 16, "ABI WaitFence layout");
_Static_assert(sizeof(NativeAdrenoAbiTimestamp) == 8, "ABI Timestamp layout");
_Static_assert(sizeof(NativeAdrenoAbiStatus) == 16, "ABI Status layout");
_Static_assert(sizeof(NativeAdrenoAbiFencePage) == 24, "ABI FencePage layout");
_Static_assert(sizeof(NativeAdrenoAbiDisplayHold) == 16, "ABI DisplayHold layout");
_Static_assert(sizeof(NativeAdrenoAbiDisplayHoldReply) == 8, "ABI DisplayHoldReply layout");
#endif

#endif /* NATIVE_ADRENO_ABI_H */

/* -------------------------------------------------------------------------- */
/* Transport Device Handle & Backend Ops                                      */
/* -------------------------------------------------------------------------- */

typedef struct nmv2_transport nmv2_transport_t;
struct nmv2_transport_m3;

typedef struct nmv2_transport_ops {
    void (*destroy)(nmv2_transport_t *t);
    nmv2_status_t (*raw_call)(nmv2_transport_t *t,
                              uint32_t method,
                              const void *in_buf,
                              size_t in_size,
                              void *out_buf,
                              size_t out_size);
    nmv2_status_t (*cpu_map_region)(nmv2_transport_t *t,
                                    uint64_t handle,
                                    uint32_t token,
                                    uint64_t bytes,
                                    void **out_ptr);
    void (*cpu_unmap_region)(nmv2_transport_t *t,
                             uint64_t handle,
                             uint32_t token,
                             void *ptr,
                             uint64_t bytes);
    void (*flush_before_submit)(nmv2_transport_t *t,
                                const nmv2_bo_t *bos,
                                uint32_t bo_count);
    nmv2_status_t (*display_hold_call)(nmv2_transport_t *t,
                                       uint32_t abi_op,
                                       uint64_t ticket,
                                       uint64_t *out_ticket);
} nmv2_transport_ops_t;

#define NMV2_IOVA_MAX_RANGES 1024u

typedef struct nmv2_iova_range {
    uint64_t start;
    uint64_t size;
} nmv2_iova_range_t;

typedef struct nmv2_iova_allocator {
    uint64_t va_start;
    uint64_t va_end;
    nmv2_iova_range_t free_ranges[NMV2_IOVA_MAX_RANGES];
    uint32_t free_count;
} nmv2_iova_allocator_t;

struct nmv2_transport {
    const nmv2_transport_ops_t *ops;
    NativeAdrenoAbiParams params;
    NativeAdrenoAbiDeviceInfo info;
    nmv2_iova_allocator_t iova_alloc;
    uint64_t default_queue;
    uint32_t tunnel_selector;
    bool uses_tunnel;
    bool is_mock;
    void *impl;
    const volatile NativeAdrenoAbiFencePage *fence_page;
    uint32_t last_fence_epoch;
    uint32_t fence_page_mapped;
    struct nmv2_transport_m3 *m3;
};

/* Backend constructors / teardown */
nmv2_status_t nmv2_transport_open_iokit(nmv2_transport_t **out_transport);
nmv2_status_t nmv2_transport_open_mock(nmv2_transport_t **out_transport);
nmv2_status_t nmv2_transport_init_m3_state(nmv2_transport_t *t);
uint32_t nmv2_transport_m3_pooled_count(const nmv2_transport_t *t, uint32_t *out_pending);
/* Retryable close. A timeout or outstanding BO leaves the transport, queue, cache, pending BOs, and backing ownership intact in
 * CLOSING state. Call again after the fence completes. While CLOSING, new alloc/import/submit/free operations return NOT_READY.
 * A successful close destroys the transport and invalidates t. */
nmv2_status_t nmv2_transport_close_ex(nmv2_transport_t *transport, uint64_t timeout_ns);
/* Compatibility wrapper with the historical bounded wait. On failure it preserves the live transport rather than freeing it. */
void nmv2_transport_close(nmv2_transport_t *transport);

/* Low-level ABI method dispatch & validation hooks */
nmv2_status_t nmv2_transport_query(nmv2_transport_t *t, NativeAdrenoAbiParams *out_params);
nmv2_status_t nmv2_transport_get_device_info(nmv2_transport_t *t, NativeAdrenoAbiDeviceInfo *out_info);
nmv2_status_t nmv2_transport_create_queue(nmv2_transport_t *t, uint64_t *out_queue);
nmv2_status_t nmv2_transport_close_queue(nmv2_transport_t *t, uint64_t queue);

/* GPU IOVA allocator over [va_start, va_start + va_size) */
void nmv2_iova_allocator_init(nmv2_iova_allocator_t *a, uint64_t va_start, uint64_t va_size);
nmv2_status_t nmv2_iova_alloc(nmv2_transport_t *t, uint64_t size, uint64_t align, uint64_t *out_iova);
nmv2_status_t nmv2_iova_free(nmv2_transport_t *t, uint64_t iova, uint64_t size);

/* High-level BO lifecycle */
nmv2_status_t nmv2_transport_bo_alloc(nmv2_transport_t *t,
                                      uint64_t size_bytes,
                                      uint32_t flags,
                                      nmv2_bo_t *out_bo);

nmv2_status_t nmv2_transport_bo_import(nmv2_transport_t *t,
                                       void *host_ptr,
                                       uint64_t size_bytes,
                                       uint32_t flags,
                                       nmv2_bo_t *out_bo);

/* OK transfers BO ownership to the transport and clears bo. A non-OK result does not transfer ownership: preserve the valid handle
 * and IOVA for reconciliation/retry. A failed attempt may already have removed the CPU mapping, in which case cpu_ptr is null. */
nmv2_status_t nmv2_transport_bo_free(nmv2_transport_t *t, nmv2_bo_t *bo);
nmv2_status_t nmv2_transport_bo_free_async(nmv2_transport_t *t,
                                            nmv2_bo_t *bo,
                                            uint64_t last_use_fence);
void nmv2_transport_trim_bo_cache(nmv2_transport_t *t, uint64_t max_age_ns);

/* B6-3a: BO-cache budget decision (pure). WindowServer -> 96 MiB / MaxBo
 * 16 MiB / Count 256 transient pool; others -> baseline 64 MiB / Count 128.
 * Exposed for host unit testing of the WS transient-BO-pool budget. */
void nmv2_bo_cache_budget(bool is_ws, uint64_t *out_max_bytes,
                          uint32_t *out_max_entries, uint64_t *out_max_bo);
/* B6-3a: override the WindowServer flag on a transport (diagnostics / host
 * tests). Pass t == NULL or is_ws < 0 to leave unchanged. */
void nmv2_transport_set_ws_process(nmv2_transport_t *t, int is_ws);

/* Low-level BO ops (exposed for granular testing) */
nmv2_status_t nmv2_transport_bo_map(nmv2_transport_t *t, nmv2_bo_t *bo, uint64_t iova, bool read_only);
nmv2_status_t nmv2_transport_bo_cpu_map(nmv2_transport_t *t, nmv2_bo_t *bo);
nmv2_status_t nmv2_transport_bo_cpu_unmap(nmv2_transport_t *t, nmv2_bo_t *bo);

/* Submission & synchronization */
nmv2_status_t nmv2_transport_submit(nmv2_transport_t *t,
                                    uint64_t queue,
                                    const nmv2_pm4_stream_t *streams,
                                    uint32_t stream_count,
                                    uint64_t wait_fence,
                                    uint64_t wait_timeout_ns,
                                    uint64_t *out_fence);

nmv2_status_t nmv2_transport_wait_fence(nmv2_transport_t *t, uint64_t fence, uint64_t timeout_ns);
nmv2_status_t nmv2_transport_get_timestamp(nmv2_transport_t *t, uint64_t *out_ticks);
nmv2_status_t nmv2_transport_get_status(nmv2_transport_t *t, NativeAdrenoAbiStatus *out_status);
nmv2_status_t nmv2_transport_raw_call(nmv2_transport_t *t,
                                      uint32_t method,
                                      const void *in_buf,
                                      size_t in_size,
                                      void *out_buf,
                                      size_t out_size);

/* L1 amendment A1 (Lead, 2026-12-20, Carbon Round 4 R4-New-1/R4-New-2): helpers the A830 FFI bridge
 * uses around its raw BoFree path. Not part of NativeAdreno ABI v2; no struct layout change.
 * nmv2_transport_handle_fence: under the M3 cache lock, reports the transport-level effective fence of
 *   `handle` (its fence tag if present, else the conservative last submitted fence) and whether the
 *   transport is CLOSING. NMV2_ERR_INVALID_ARG for a NULL argument or handle 0; NMV2_ERR_OOM if M3
 *   state cannot be initialized.
 * nmv2_transport_clear_fence_tag: after a successful synchronous kernel BoFree of `handle`, drops its
 *   fence tag and counts the free. No-op for NULL, handle 0 or uninitialized M3 state. */
nmv2_status_t nmv2_transport_handle_fence(nmv2_transport_t *t, uint64_t handle,
                                          uint64_t *out_fence, bool *out_closing);
void nmv2_transport_clear_fence_tag(nmv2_transport_t *t, uint64_t handle);

nmv2_status_t nmv2_transport_display_hold_acquire(nmv2_transport_t *t, uint64_t *out_ticket);
nmv2_status_t nmv2_transport_display_hold_release(nmv2_transport_t *t, uint64_t ticket);
nmv2_status_t nmv2_transport_display_hold_ping(nmv2_transport_t *t, uint64_t ticket);
nmv2_status_t nmv2_transport_display_hold_abandon(nmv2_transport_t *t, uint64_t ticket);
nmv2_status_t nmv2_transport_get_m3_stats(const nmv2_transport_t *t,
                                          nmv2_transport_stats_t *out_stats);

/* Mock telemetry & M3 test helpers (returns NMV2_ERR_INVALID_ARG if called on real IOKit handle) */
nmv2_status_t nmv2_transport_mock_stats(const nmv2_transport_t *t,
                                        uint32_t *out_live_bos,
                                        uint32_t *out_submit_count,
                                        uint32_t *out_validated_ib_packets,
                                        uint64_t *out_last_completed_fence);

nmv2_status_t nmv2_transport_mock_set_fence_page_state(nmv2_transport_t *t,
                                                       uint32_t retired,
                                                       uint32_t flags,
                                                       uint32_t epoch,
                                                       bool auto_retire_on_submit);

nmv2_status_t nmv2_transport_mock_set_fence_page_mapped(nmv2_transport_t *t, bool mapped);

nmv2_status_t nmv2_transport_mock_set_display_hold_supported(nmv2_transport_t *t, bool supported);

nmv2_status_t nmv2_transport_mock_m3_inspect(const nmv2_transport_t *t,
                                             uint32_t *out_kernel_live_bos,
                                             uint32_t *out_pending_reap_count,
                                             uint32_t *out_display_hold_sync_count,
                                             uint32_t *out_bo_alloc_syscalls,
                                             uint32_t *out_bo_free_syscalls);

#ifdef __cplusplus
}
#endif

#endif /* NMV2_TRANSPORT_H */
