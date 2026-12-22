/* Active-F1 BO/fence lifetime regressions (TASK-BO-LIFETIME-001 correction).
 * Exercises the real vendor nmv2_transport_iokit.c and nmv2_transport_a830_ffi.c
 * through a test-only ops backend. Not production code. */
#include "harness_backend.h"
#include "nmv2_transport_a830_ffi.h"
#include "nmv2_pm4_a830.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <execinfo.h>
#include <unistd.h>
#include <signal.h>
extern volatile int harness_fail_next_calloc;
extern volatile int harness_fail_next_malloc;

static int failures;
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); failures++; } } while (0)

static nmv2_bo_t alloc_size(nmv2_transport_t *t, uint64_t size, uint32_t flags) {
    nmv2_bo_t bo;
    memset(&bo, 0, sizeof(bo));
    if (nmv2_transport_bo_alloc(t, size, flags, &bo) != NMV2_OK) bo.handle = 0;
    return bo;
}
static nmv2_bo_t alloc_cmd(nmv2_transport_t *t) {
    return alloc_size(t, 4096u, NMV2_BO_FLAG_CPU_READ | NMV2_BO_FLAG_CPU_WRITE |
        NMV2_BO_FLAG_GPU_READ | NMV2_BO_FLAG_CMDSTREAM);
}
static uint64_t submit_cmd(nmv2_transport_t *t, nmv2_bo_t *bo) {
    nmv2_pm4_stream_t s; uint64_t f = 0;
    if (nmv2_pm4_init(&s, (uint32_t *)bo->cpu_ptr, 1024u, bo, bo->iova) != NMV2_OK) return 0;
    if (nmv2_pm4_emit_pkt7(&s, NMV2_CP_NOP, NULL, 0u) != NMV2_OK) return 0;
    if (nmv2_transport_submit(t, 0u, &s, 1u, 0u, 0u, &f) != NMV2_OK) return 0;
    return f;
}
static uint64_t raw_submit_handle(nmv2_transport_t *t, uint64_t handle, uint64_t iova) {
    NativeAdrenoAbiSubmit req; memset(&req, 0, sizeof(req));
    req.buffer_count = 1u; req.queue = 1u;
    req.buffers[0].handle = handle; req.buffers[0].iova = iova; req.buffers[0].bytes = 256u;
    NativeAdrenoAbiSubmitReply rep;
    if (nmv2_transport_raw_call(t, NativeAdrenoMethodSubmit, &req, sizeof(req), &rep, sizeof(rep)) != NMV2_OK)
        return 0u;
    return rep.fence;
}
static uint32_t pending_count(nmv2_transport_t *t) {
    uint32_t p = UINT32_MAX;
    (void)nmv2_transport_m3_pooled_count(t, &p);
    return p;
}
static nmv2_transport_stats_t get_stats(nmv2_transport_t *t) {
    nmv2_transport_stats_t st; memset(&st, 0, sizeof(st));
    (void)nmv2_transport_get_m3_stats(t, &st);
    return st;
}
static void check_serial_once(uint32_t serial) {
    CHECK(serial != 0u);
    CHECK(harness_serial_free_successes(serial) == 1u);
    CHECK(harness_serial_free_attempts(serial) >= 1u);
}

/* Invariant 2/4 (deterministic publication gate): once a submit has
 * published, a free of the submitted BO must pend until the fence retires.
 * A concurrent alloc/free of a *different* BO exercises cache_lock use
 * without use-after-free (the target BO is never in the submitted stream). */
typedef struct { nmv2_transport_t *t; pthread_barrier_t *bar; nmv2_bo_t bo; bool ok; } conc_arg_t;
static void *conc_alloc(void *arg) {
    conc_arg_t *a = (conc_arg_t *)arg;
    pthread_barrier_wait(a->bar);
    a->bo = alloc_cmd(a->t);
    a->ok = (a->bo.handle != 0u);
    return NULL;
}
static void *conc_free(void *arg) {
    conc_arg_t *a = (conc_arg_t *)arg;
    pthread_barrier_wait(a->bar);
    a->ok = (nmv2_transport_bo_free(a->t, &a->bo) == NMV2_OK);
    return NULL;
}
static void test_publication_race(void) {
    nmv2_transport_t *t = NULL;
    CHECK(harness_open(&t) == NMV2_OK);
    harness_set_auto_retire(t, false);
    nmv2_bo_t bo = alloc_cmd(t);
    CHECK(bo.handle != 0u);
    uint64_t f = raw_submit_handle(t, bo.handle, bo.iova);
    CHECK(f != 0u);
    CHECK(nmv2_transport_bo_free_async(t, &bo, 0u) == NMV2_OK);
    CHECK(pending_count(t) == 1u && harness_live_bos(t) == 1u);
    pthread_barrier_t bar; pthread_barrier_init(&bar, NULL, 2);
    conc_arg_t a1 = { t, &bar, {0}, false }, a2 = { t, &bar, {0}, false };
    a1.bo = alloc_cmd(t);
    pthread_t t1, t2;
    pthread_create(&t1, NULL, conc_alloc, &a1);
    pthread_create(&t2, NULL, conc_free, &a2);
    a2.bo = alloc_cmd(t);
    pthread_join(t1, NULL); pthread_join(t2, NULL);
    pthread_barrier_destroy(&bar);
    CHECK(a1.ok);
    harness_set_retired(t, (uint32_t)f);
    nmv2_transport_trim_bo_cache(t, 0u);
    CHECK(pending_count(t) == 0u);
    nmv2_transport_close_ex(t, UINT64_C(1000000000));
}

/* Invariant 6: the 129th pending BO is retained (NOT_READY), never evicted to free. */
static void test_pending_129th(void) {
    nmv2_transport_t *t = NULL;
    CHECK(harness_open(&t) == NMV2_OK);
    harness_set_auto_retire(t, false);
    nmv2_bo_t first = alloc_cmd(t);
    uint64_t f = submit_cmd(t, &first);
    CHECK(f != 0u);
    nmv2_bo_t bos[129];
    for (int i = 0; i < 129; i++) bos[i] = alloc_cmd(t);
    for (int i = 0; i < 129; i++) CHECK(bos[i].handle != 0u);
    for (int i = 0; i < 128; i++) CHECK(nmv2_transport_bo_free_async(t, &bos[i], f) == NMV2_OK);
    CHECK(pending_count(t) == 128u);
    nmv2_bo_t saved = bos[128];
    CHECK(nmv2_transport_bo_free_async(t, &bos[128], f) == NMV2_ERR_NOT_READY);
    CHECK(bos[128].handle == saved.handle && harness_live_bos(t) >= 2u); /* 129th retained */
    harness_set_retired(t, (uint32_t)f);
    nmv2_transport_trim_bo_cache(t, 0u);
    CHECK(pending_count(t) == 0u);
    nmv2_transport_close_ex(t, UINT64_C(1000000000));
}

/* Invariant 5: after tag eviction (>256 submissions), free falls back to the
 * latest-submit fence conservatively and pends. */
static void test_tag_eviction(void) {
    nmv2_transport_t *t = NULL;
    CHECK(harness_open(&t) == NMV2_OK);
    harness_set_auto_retire(t, false);
    nmv2_bo_t first = alloc_cmd(t);
    CHECK(submit_cmd(t, &first) != 0u);
    nmv2_bo_t scratch = alloc_cmd(t);
    for (int i = 0; i < 257; i++) { CHECK(submit_cmd(t, &scratch) != 0u); }
    uint64_t last = harness_last_fence(t);
    CHECK(nmv2_transport_bo_free_async(t, &first, 0u) == NMV2_OK);
    CHECK(pending_count(t) == 1u && harness_live_bos(t) == 2u); /* not freed early */
    harness_set_retired(t, (uint32_t)last);
    nmv2_transport_trim_bo_cache(t, 0u);
    CHECK(pending_count(t) == 0u);
    nmv2_transport_close_ex(t, UINT64_C(1000000000));
}

/* Invariant 6: a failed kernel BoFree retains cache/pending ownership for retry. */
static void test_failed_kernel_free(void) {
    nmv2_transport_t *t = NULL;
    CHECK(harness_open(&t) == NMV2_OK);
    void *host = NULL;
    CHECK(posix_memalign(&host, 4096u, 4096u) == 0 && host != NULL);
    nmv2_bo_t bo;
    CHECK(nmv2_transport_bo_import(t, host, 4096u,
                                   NMV2_BO_FLAG_CPU_READ | NMV2_BO_FLAG_CPU_WRITE, &bo) == NMV2_OK);
    CHECK(bo.handle != 0u);
    uint32_t attempts_before = harness_free_attempts_total();
    uint32_t successes_before = harness_free_successes_total();
    harness_fail_next_bo_free(t);
    CHECK(nmv2_transport_bo_free(t, &bo) == NMV2_ERR_NOT_READY);
    CHECK(bo.handle != 0u && harness_live_bos(t) == 1u);
    CHECK(harness_free_attempts_total() == attempts_before + 1u);
    CHECK(harness_free_successes_total() == successes_before);
    CHECK(nmv2_transport_bo_free(t, &bo) == NMV2_OK);
    CHECK(harness_live_bos(t) == 0u);
    free(host);
    nmv2_transport_close_ex(t, UINT64_C(1000000000));
}

/* Invariant 7 / locked CLOSING contract: hand the submitted BO over before
 * close; a timeout leaves CLOSING live; public free/alloc/submit in CLOSING
 * return NOT_READY and preserve caller records; retry close directly (no
 * caller manual free/trim) after retirement. */
static void test_retryable_close(void) {
    nmv2_transport_t *t = NULL;
    CHECK(harness_open(&t) == NMV2_OK);
    harness_set_auto_retire(t, false);
    nmv2_bo_t bo = alloc_cmd(t);
    uint64_t f = submit_cmd(t, &bo);
    CHECK(f != 0u);
    uint32_t serial = harness_bo_serial(t, bo.handle);
    CHECK(nmv2_transport_bo_free_async(t, &bo, f) == NMV2_OK); /* handed over */
    CHECK(bo.handle == 0u && pending_count(t) == 1u);
    nmv2_bo_t caller = alloc_cmd(t);
    CHECK(caller.handle != 0u);
    CHECK(nmv2_transport_close_ex(t, 0u) == NMV2_ERR_TIMEOUT);
    NativeAdrenoAbiParams params;
    CHECK(nmv2_transport_query(t, &params) == NMV2_OK); /* still live */
    uint64_t saved = caller.handle;
    CHECK(nmv2_transport_bo_free(t, &caller) == NMV2_ERR_NOT_READY);
    CHECK(caller.handle == saved);
    CHECK(nmv2_transport_bo_free_async(t, &caller, f) == NMV2_ERR_NOT_READY);
    CHECK(caller.handle == saved);
    nmv2_bo_t extra = alloc_cmd(t);
    CHECK(extra.handle == 0u); /* alloc rejected in CLOSING */
    CHECK(submit_cmd(t, &caller) == 0u); /* submit rejected in CLOSING */
    CHECK(caller.handle == saved);
    harness_set_retired(t, (uint32_t)f);
    CHECK(nmv2_transport_close_ex(t, UINT64_C(1000000000)) == NMV2_OK);
    /* Transport destroyed: verify via the independent serial counter only. */
    check_serial_once(serial);
    CHECK(caller.handle == saved); /* caller record was never consumed */
}

/* Invariant 7: FFI free/close failure retains host backing until retry succeeds. */
static void test_ffi_backing_retention(void) {
    nmv2_transport_t *t = NULL;
    CHECK(harness_open(&t) == NMV2_OK);
    harness_set_auto_retire(t, false);
    nmv2_a830_ffi_ctx_t *ctx = NULL;
    CHECK(nmv2_a830_ffi_open_with_transport(t, false, &ctx) == NMV2_OK && ctx != NULL);
    nmv2_a830_ffi_alloc_req_t req = { .size_bytes = UINT64_C(1) << 20, .align_bytes = 4096u };
    nmv2_a830_ffi_alloc_rep_t rep;
    CHECK(nmv2_a830_ffi_alloc(ctx, &req, &rep) == NMV2_OK && rep.handle != 0u && rep.host_va != 0u);
    nmv2_a830_ffi_ib_entry_t ib = { .handle = rep.handle, .iova = rep.iova, .dword_count = 1u };
    nmv2_a830_ffi_submit_rep_t sr;
    CHECK(nmv2_a830_ffi_submit_ibs(ctx, 1u, &ib, 1u, 0u, 0u, &sr) == NMV2_OK && sr.last_fence != 0u);
    CHECK(nmv2_a830_ffi_free(ctx, &rep) != NMV2_OK); /* unretired: backing retained */
    CHECK(rep.host_va != 0u && harness_live_bos(t) == 1u);
    CHECK(nmv2_a830_ffi_close_ex(ctx, 0u) == NMV2_ERR_TIMEOUT); /* ctx + backing stay live */
    harness_set_retired(t, (uint32_t)sr.last_fence);
    CHECK(nmv2_a830_ffi_free(ctx, &rep) == NMV2_ERR_NOT_READY); /* ctx closing latched */
    CHECK(nmv2_a830_ffi_close_ex(ctx, UINT64_C(1000000000)) == NMV2_OK);
    CHECK(nmv2_transport_close_ex(t, UINT64_C(1000000000)) == NMV2_OK);
}

/* Invariant 6: non-page-aligned free must not bypass retirement. */
static void test_nonaligned_free(void) {
    nmv2_transport_t *t = NULL;
    CHECK(harness_open(&t) == NMV2_OK);
    harness_set_auto_retire(t, false);
    nmv2_bo_t bo = alloc_cmd(t);
    uint64_t f = submit_cmd(t, &bo);
    CHECK(f != 0u);
    bo.size = 4097u;
    CHECK(nmv2_transport_bo_free_async(t, &bo, f) == NMV2_OK);
    CHECK(pending_count(t) == 1u && harness_live_bos(t) == 1u);
    harness_set_retired(t, (uint32_t)f);
    nmv2_transport_trim_bo_cache(t, 0u);
    CHECK(pending_count(t) == 0u);
    nmv2_transport_close_ex(t, UINT64_C(1000000000));
}

/* Invariant 8: missing-M3 initialization failure must retain ownership;
 * the lazy init is retried on the next call. Injected via --wrap=calloc
 * failing the ensure_m3 allocation. harness_open() already materializes
 * M3, so if the first calloc hit is not the M3 allocation the case falls
 * back to asserting the unretired-free guard below. */
static void test_missing_m3(void) {
    nmv2_transport_t *t = NULL;
    CHECK(harness_open(&t) == NMV2_OK);
    harness_set_auto_retire(t, false);
    nmv2_bo_t bo = alloc_cmd(t);
    uint64_t f = submit_cmd(t, &bo);
    CHECK(f != 0u);
    harness_fail_next_calloc = 1;
    nmv2_status_t st = nmv2_transport_bo_free_async(t, &bo, f);
    if (st == NMV2_ERR_OOM) {
        CHECK(bo.handle != 0u && harness_live_bos(t) == 1u);
        CHECK(nmv2_transport_bo_free_async(t, &bo, f) == NMV2_OK);
    } else {
        CHECK(st == NMV2_OK && pending_count(t) == 1u && harness_live_bos(t) == 1u);
    }
    harness_fail_next_calloc = 0; /* never leak an armed injector into the next case */
    harness_set_retired(t, (uint32_t)f);
    nmv2_transport_trim_bo_cache(t, 0u);
    CHECK(pending_count(t) == 0u);
    nmv2_transport_close_ex(t, UINT64_C(1000000000));
}

/* malloc failure before eviction: overflow-reserve OOM must retain the
 * caller BO record (no eviction, no free attempt against it). */
static void test_malloc_failure_retains_ownership(void) {
    nmv2_transport_t *t = NULL;
    CHECK(harness_open(&t) == NMV2_OK);
    harness_set_auto_retire(t, false);
    nmv2_bo_t bo = alloc_cmd(t);
    uint64_t f = submit_cmd(t, &bo);
    CHECK(f != 0u);
    harness_set_retired(t, (uint32_t)f);
    uint32_t attempts_before = harness_free_attempts_total();
    uint32_t serial = harness_bo_serial(t, bo.handle);
    harness_fail_next_malloc = 1;
    CHECK(nmv2_transport_bo_free_async(t, &bo, f) == NMV2_ERR_OOM);
    CHECK(bo.handle != 0u && harness_live_bos(t) == 1u);
    CHECK(harness_free_attempts_total() == attempts_before);
    CHECK(harness_serial_free_successes(serial) == 0u);
    CHECK(nmv2_transport_bo_free_async(t, &bo, f) == NMV2_OK);
    CHECK(bo.handle == 0u);
    nmv2_transport_trim_bo_cache(t, 0u);
    CHECK(harness_live_bos(t) == 0u);
    check_serial_once(serial);
    nmv2_transport_close_ex(t, UINT64_C(1000000000));
}

/* CPU unmap then remap; a failed CPU map on a fresh alloc frees the kernel
 * BO and the retry alloc remaps cleanly. */
static void test_cpu_unmap_remap(void) {
    nmv2_transport_t *t = NULL;
    CHECK(harness_open(&t) == NMV2_OK); /* auto_retire on */
    nmv2_bo_t bo = alloc_cmd(t);
    CHECK(bo.handle != 0u && bo.cpu_ptr != NULL);
    CHECK(nmv2_transport_bo_cpu_unmap(t, &bo) == NMV2_OK);
    CHECK(bo.cpu_ptr == NULL);
    CHECK(nmv2_transport_bo_cpu_map(t, &bo) == NMV2_OK);
    CHECK(bo.cpu_ptr != NULL);
    harness_fail_next_cpu_map(t);
    nmv2_bo_t bad;
    CHECK(nmv2_transport_bo_alloc(t, 4096u, NMV2_BO_FLAG_CPU_READ | NMV2_BO_FLAG_CPU_WRITE |
                                  NMV2_BO_FLAG_GPU_READ | NMV2_BO_FLAG_CMDSTREAM, &bad) != NMV2_OK);
    CHECK(harness_live_bos(t) == 1u); /* failed alloc released its kernel BO */
    nmv2_bo_t good = alloc_cmd(t);
    CHECK(good.handle != 0u && good.cpu_ptr != NULL);
    CHECK(harness_live_bos(t) == 2u);
    CHECK(nmv2_transport_bo_free_async(t, &bo, 0u) == NMV2_OK);
    CHECK(nmv2_transport_bo_free_async(t, &good, 0u) == NMV2_OK);
    nmv2_transport_trim_bo_cache(t, 0u);
    CHECK(harness_live_bos(t) == 0u);
    nmv2_transport_close_ex(t, UINT64_C(1000000000));
}

/* After a successful trim, cached byte/count and pending all return to zero. */
static void test_trim_zeroes_counts(void) {
    nmv2_transport_t *t = NULL;
    CHECK(harness_open(&t) == NMV2_OK);
    harness_set_auto_retire(t, false);
    nmv2_bo_t first = alloc_cmd(t);
    uint64_t f = submit_cmd(t, &first);
    CHECK(f != 0u);
    harness_set_retired(t, (uint32_t)f);
    uint64_t total_bytes = 0;
    nmv2_bo_t bos[3];
    const uint64_t sizes[3] = { 4096u, 8192u, 16384u };
    for (int i = 0; i < 3; i++) {
        bos[i] = alloc_size(t, sizes[i], NMV2_BO_FLAG_CPU_READ | NMV2_BO_FLAG_CPU_WRITE |
                            NMV2_BO_FLAG_GPU_READ | NMV2_BO_FLAG_CMDSTREAM);
        CHECK(bos[i].handle != 0u);
        CHECK(nmv2_transport_bo_free_async(t, &bos[i], f) == NMV2_OK);
        CHECK(bos[i].handle == 0u);
        total_bytes += sizes[i];
    }
    nmv2_transport_stats_t st = get_stats(t);
    CHECK(st.bo_cached_count == 3u && st.bo_cached_bytes == total_bytes);
    nmv2_transport_trim_bo_cache(t, 0u);
    st = get_stats(t);
    CHECK(st.bo_cached_count == 0u && st.bo_cached_bytes == 0u);
    CHECK(pending_count(t) == 0u && harness_live_bos(t) == 1u);
    CHECK(nmv2_transport_bo_free_async(t, &first, f) == NMV2_OK);
    nmv2_transport_trim_bo_cache(t, 0u);
    CHECK(harness_live_bos(t) == 0u);
    nmv2_transport_close_ex(t, UINT64_C(1000000000));
}

/* Multiple handles sharing one fence are reaped independently (handle+fence
 * identity): each must be freed exactly once after retirement. */
static void test_same_fence_multi_handle(void) {
    nmv2_transport_t *t = NULL;
    CHECK(harness_open(&t) == NMV2_OK);
    harness_set_auto_retire(t, false);
    nmv2_bo_t bos[3];
    for (int i = 0; i < 3; i++) bos[i] = alloc_cmd(t);
    uint64_t f = submit_cmd(t, &bos[0]);
    CHECK(f != 0u);
    uint32_t serials[3];
    for (int i = 0; i < 3; i++) serials[i] = harness_bo_serial(t, bos[i].handle);
    for (int i = 0; i < 3; i++) CHECK(nmv2_transport_bo_free_async(t, &bos[i], f) == NMV2_OK);
    CHECK(pending_count(t) == 3u && harness_live_bos(t) == 3u);
    harness_set_retired(t, (uint32_t)f);
    nmv2_transport_trim_bo_cache(t, 0u); /* reaps pending into cache */
    CHECK(pending_count(t) == 0u);
    nmv2_transport_trim_bo_cache(t, 0u); /* drains cache */
    CHECK(harness_live_bos(t) == 0u);
    for (int i = 0; i < 3; i++) check_serial_once(serials[i]);
    nmv2_transport_close_ex(t, UINT64_C(1000000000));
}

/* BoFree-paused trim + same-class insert into a full 16-slot bucket: no
 * handle is freed early; after the pause lifts every handle frees once. */
static void test_full_bucket_insert_after_failed_trim(void) {
    nmv2_transport_t *t = NULL;
    CHECK(harness_open(&t) == NMV2_OK);
    harness_set_auto_retire(t, false);
    nmv2_bo_t first = alloc_cmd(t);
    uint64_t f = submit_cmd(t, &first);
    CHECK(f != 0u);
    harness_set_retired(t, (uint32_t)f);
    nmv2_bo_t bos[16];
    uint32_t serials[16];
    /* Alloc all 16 before freeing any: freeing first would let the next
     * alloc hit the cache and reuse the same kernel BO. */
    for (int i = 0; i < 16; i++) {
        bos[i] = alloc_cmd(t);
        CHECK(bos[i].handle != 0u);
        serials[i] = harness_bo_serial(t, bos[i].handle);
    }
    for (int i = 0; i < 16; i++) {
        CHECK(nmv2_transport_bo_free_async(t, &bos[i], f) == NMV2_OK);
        CHECK(bos[i].handle == 0u);
    }
    CHECK(get_stats(t).bo_cached_count == 16u && harness_live_bos(t) == 17u);
    uint32_t attempts_before = harness_free_attempts_total();
    harness_fail_all_bo_free(t, true);
    nmv2_transport_trim_bo_cache(t, 0u);
    CHECK(harness_free_attempts_total() > attempts_before); /* trim really tried */
    CHECK(harness_live_bos(t) == 17u && get_stats(t).bo_cached_count == 16u);
    /* 17th same-class BO: GPU-private flags force a kernel alloc (no cache
     * hit), then a retired free must hand it off without losing the victim. */
    nmv2_bo_t extra = alloc_size(t, 4096u, NMV2_BO_FLAG_GPU_PRIVATE | NMV2_BO_FLAG_CONTIGUOUS);
    CHECK(extra.handle != 0u);
    uint32_t extra_serial = harness_bo_serial(t, extra.handle);
    CHECK(harness_live_bos(t) == 18u);
    CHECK(nmv2_transport_bo_free_async(t, &extra, f) == NMV2_OK);
    CHECK(extra.handle == 0u);
    CHECK(harness_live_bos(t) == 18u);
    CHECK(get_stats(t).bo_cached_count == 16u && pending_count(t) == 1u);
    for (int i = 0; i < 16; i++) CHECK(harness_serial_free_successes(serials[i]) == 0u);
    CHECK(harness_serial_free_successes(extra_serial) == 0u);
    harness_fail_all_bo_free(t, false);
    nmv2_transport_trim_bo_cache(t, 0u);
    CHECK(harness_live_bos(t) == 1u); /* only caller-owned first remains */
    for (int i = 0; i < 16; i++) check_serial_once(serials[i]);
    check_serial_once(extra_serial);
    CHECK(nmv2_transport_bo_free_async(t, &first, f) == NMV2_OK);
    nmv2_transport_trim_bo_cache(t, 0u);
    CHECK(harness_live_bos(t) == 0u);
    nmv2_transport_close_ex(t, UINT64_C(1000000000));
}

static void dump_handler(int sig) {
    (void)sig;
    void *buf[32]; int n = backtrace(buf, 32);
    fprintf(stderr, "WATCHDOG: signal-handler stack:\n");
    backtrace_symbols_fd(buf, n, 2);
    _exit(124);
}
static void *watchdog(void *arg) {
    (void)arg;
    sleep(5);
    pthread_kill(*(pthread_t *)arg, SIGUSR1);
    sleep(2);
    _exit(124);
}
/* Invariant 6: a batch of >129 transport-owned cache victims with an
 * already-retired fence must never lose a BO ownership record when the
 * kernel BoFree fails during trim/close. The submit BO uses a 2 MiB size
 * class of its own, so it counts as 145 total but is NOT the 17th entry
 * in the 4 KiB bucket (9 size classes x 16 = 144, each bucket exactly
 * full). Only then is persistent BoFree failure enabled. */
static void test_trim_close_batch_failure(void) {
    nmv2_transport_t *t = NULL;
    CHECK(harness_open(&t) == NMV2_OK);
    nmv2_transport_set_ws_process(t, 1);
    harness_set_auto_retire(t, false);
    nmv2_bo_t first = alloc_size(t, UINT64_C(1) << 21, NMV2_BO_FLAG_CPU_READ | NMV2_BO_FLAG_CPU_WRITE |
                                 NMV2_BO_FLAG_GPU_READ | NMV2_BO_FLAG_CMDSTREAM);
    CHECK(first.handle != 0u);
    uint32_t first_serial = harness_bo_serial(t, first.handle);
    uint64_t f = submit_cmd(t, &first);
    CHECK(f != 0u);
    harness_set_retired(t, (uint32_t)f); /* fence already retired before any free */
    enum { SIZES = 9, PER = 16, N = SIZES * PER };
    nmv2_bo_t bos[N];
    uint32_t serials[N];
    uint64_t total_bytes = UINT64_C(1) << 21;
    for (int i = 0; i < N; i++) {
        uint64_t size = UINT64_C(4096) << (i / PER);
        total_bytes += size;
        CHECK(nmv2_transport_bo_alloc(t, size,
                                      NMV2_BO_FLAG_CPU_READ | NMV2_BO_FLAG_CPU_WRITE |
                                      NMV2_BO_FLAG_GPU_READ | NMV2_BO_FLAG_CMDSTREAM,
                                      &bos[i]) == NMV2_OK && bos[i].handle != 0u);
        serials[i] = harness_bo_serial(t, bos[i].handle);
    }
    uint32_t attempts_before = harness_free_attempts_total();
    /* Transfer all caller ownership into the transport cache (retired). */
    for (int i = 0; i < N; i++) {
        CHECK(nmv2_transport_bo_free_async(t, &bos[i], f) == NMV2_OK);
        CHECK(bos[i].handle == 0u); /* caller record consumed by transport */
    }
    CHECK(nmv2_transport_bo_free_async(t, &first, f) == NMV2_OK);
    CHECK(first.handle == 0u);
    nmv2_transport_stats_t st = get_stats(t);
    CHECK(st.bo_cached_count == (uint32_t)N + 1u && st.bo_cached_count > 129u);
    CHECK(st.bo_cached_bytes == total_bytes);
    CHECK(pending_count(t) == 0u);
    CHECK(harness_live_bos(t) == (uint32_t)N + 1u);
    CHECK(harness_free_attempts_total() == attempts_before); /* no early free */
    /* Enable failure only for the trim/close eviction batch. */
    harness_fail_all_bo_free(t, true);
    uint32_t fail_attempts_before = harness_free_attempts_total();
    nmv2_transport_trim_bo_cache(t, 0u);
    CHECK(harness_free_attempts_total() > fail_attempts_before); /* releases really attempted */
    CHECK(harness_live_bos(t) == (uint32_t)N + 1u); /* no early free, no record loss */
    CHECK(get_stats(t).bo_cached_count == (uint32_t)N + 1u);
    CHECK(nmv2_transport_close_ex(t, 0u) != NMV2_OK); /* close must not destroy state */
    CHECK(harness_live_bos(t) == (uint32_t)N + 1u);
    /* Stop injection and retry close directly: no caller manual trim. */
    harness_fail_all_bo_free(t, false);
    uint32_t successes_before = harness_free_successes_total();
    CHECK(nmv2_transport_close_ex(t, UINT64_C(1000000000)) == NMV2_OK);
    CHECK(harness_free_successes_total() == successes_before + (uint32_t)N + 1u);
    /* Transport destroyed: per-handle exactly-once via independent counters. */
    for (int i = 0; i < N; i++) check_serial_once(serials[i]);
    check_serial_once(first_serial);
}


/* Round 2 (Carbon A1): an already-retired non-page-aligned or zero-sized BO
 * is freed directly and never enters a cache bucket. */
static void test_retired_nonaligned_direct_free(void) {
    nmv2_transport_t *t = NULL;
    CHECK(harness_open(&t) == NMV2_OK);
    nmv2_bo_t bo = alloc_cmd(t);
    uint32_t serial = harness_bo_serial(t, bo.handle);
    bo.size = 4097u;
    CHECK(nmv2_transport_bo_free_async(t, &bo, 0u) == NMV2_OK);
    CHECK(bo.handle == 0u && harness_live_bos(t) == 0u);
    CHECK(get_stats(t).bo_cached_count == 0u && pending_count(t) == 0u);
    check_serial_once(serial);
    nmv2_bo_t zero = alloc_cmd(t);
    uint32_t zserial = harness_bo_serial(t, zero.handle);
    zero.size = 0u;
    CHECK(nmv2_transport_bo_free_async(t, &zero, 0u) == NMV2_OK);
    CHECK(zero.handle == 0u && harness_live_bos(t) == 0u);
    CHECK(get_stats(t).bo_cached_count == 0u);
    check_serial_once(zserial);
    nmv2_transport_close_ex(t, UINT64_C(1000000000));
}

/* Round 2 (Carbon A4): bo_free_count grows only on a successful transfer,
 * never on a NOT_READY / OOM retention. */
static void test_bo_free_count_only_on_success(void) {
    nmv2_transport_t *t = NULL;
    CHECK(harness_open(&t) == NMV2_OK);
    harness_set_auto_retire(t, false);
    nmv2_bo_t first = alloc_cmd(t);
    uint64_t f = submit_cmd(t, &first);
    CHECK(f != 0u);
    nmv2_bo_t bos[129];
    for (int i = 0; i < 129; i++) bos[i] = alloc_cmd(t);
    uint32_t before = get_stats(t).bo_free_count;
    for (int i = 0; i < 128; i++) CHECK(nmv2_transport_bo_free_async(t, &bos[i], f) == NMV2_OK);
    CHECK(get_stats(t).bo_free_count == before + 128u);
    CHECK(nmv2_transport_bo_free_async(t, &bos[128], f) == NMV2_ERR_NOT_READY);
    CHECK(get_stats(t).bo_free_count == before + 128u); /* retained: not counted */
    harness_set_retired(t, (uint32_t)f);
    nmv2_transport_trim_bo_cache(t, 0u);
    CHECK(pending_count(t) == 0u);
    nmv2_transport_close_ex(t, UINT64_C(1000000000));
}

/* Round 2 (Carbon B11/H1): a raw Submit publishes watermark + handle tags
 * under cache_lock, so a subsequent free pends; the closing gate rejects
 * raw submits in CLOSING. */
static void test_raw_submit_publication(void) {
    nmv2_transport_t *t = NULL;
    CHECK(harness_open(&t) == NMV2_OK);
    harness_set_auto_retire(t, false);
    nmv2_bo_t bo = alloc_cmd(t);
    NativeAdrenoAbiSubmit req; memset(&req, 0, sizeof(req));
    req.buffer_count = 1u; req.queue = 1u;
    req.buffers[0].handle = bo.handle; req.buffers[0].iova = bo.iova; req.buffers[0].bytes = 256u;
    NativeAdrenoAbiSubmitReply rep;
    CHECK(nmv2_transport_raw_call(t, NativeAdrenoMethodSubmit, &req, sizeof(req), &rep, sizeof(rep)) == NMV2_OK);
    CHECK(rep.fence != 0u);
    uint32_t fence = (uint32_t)rep.fence;
    CHECK(nmv2_transport_bo_free_async(t, &bo, 0u) == NMV2_OK);
    CHECK(pending_count(t) == 1u && harness_live_bos(t) == 1u); /* published tag: pends */
    CHECK(nmv2_transport_close_ex(t, 0u) == NMV2_ERR_TIMEOUT); /* CLOSING latched */
    CHECK(nmv2_transport_raw_call(t, NativeAdrenoMethodSubmit, &req, sizeof(req), &rep, sizeof(rep)) == NMV2_ERR_NOT_READY);
    harness_set_retired(t, fence);
    CHECK(nmv2_transport_close_ex(t, UINT64_C(1000000000)) == NMV2_OK);
}

/* Round 2 (Carbon B11): an FFI submit publishes the transport watermark
 * too: a transport-side free of the submitted handle pends. */
static void test_ffi_submit_publishes(void) {
    nmv2_transport_t *t = NULL;
    CHECK(harness_open(&t) == NMV2_OK);
    harness_set_auto_retire(t, false);
    nmv2_a830_ffi_ctx_t *ctx = NULL;
    CHECK(nmv2_a830_ffi_open_with_transport(t, false, &ctx) == NMV2_OK && ctx != NULL);
    nmv2_a830_ffi_alloc_req_t req = { .size_bytes = UINT64_C(1) << 20, .align_bytes = 4096u };
    nmv2_a830_ffi_alloc_rep_t rep;
    CHECK(nmv2_a830_ffi_alloc(ctx, &req, &rep) == NMV2_OK && rep.handle != 0u);
    nmv2_a830_ffi_ib_entry_t ib = { .handle = rep.handle, .iova = rep.iova, .dword_count = 1u };
    nmv2_a830_ffi_submit_rep_t sr;
    CHECK(nmv2_a830_ffi_submit_ibs(ctx, 1u, &ib, 1u, 0u, 0u, &sr) == NMV2_OK && sr.last_fence != 0u);
    nmv2_bo_t bo; memset(&bo, 0, sizeof(bo));
    bo.handle = rep.handle; bo.iova = rep.iova; bo.size = rep.size_bytes; bo.flags = rep.bo_flags & ~0x80000000u;
    CHECK(nmv2_transport_bo_free_async(t, &bo, 0u) == NMV2_OK);
    CHECK(pending_count(t) == 1u && harness_live_bos(t) == 1u);
    harness_set_retired(t, (uint32_t)sr.last_fence);
    CHECK(nmv2_a830_ffi_close_ex(ctx, UINT64_C(1000000000)) == NMV2_OK);
    nmv2_transport_close_ex(t, UINT64_C(1000000000));
}

/* Round 2 (Carbon B7/B8): slab slots are not reclaimed before a real
 * submit (no fabricated fence), and a non-owned close that times out
 * leaves ctx + transport live for retry. */
static void test_ffi_slab_no_fabricated_fence(void) {
    nmv2_transport_t *t = NULL;
    CHECK(harness_open(&t) == NMV2_OK);
    harness_set_auto_retire(t, false);
    nmv2_a830_ffi_ctx_t *ctx = NULL;
    CHECK(nmv2_a830_ffi_open_with_transport(t, false, &ctx) == NMV2_OK && ctx != NULL);
    nmv2_a830_ffi_alloc_req_t req = { .size_bytes = 4096u, .align_bytes = 4096u };
    nmv2_a830_ffi_alloc_rep_t a, b;
    CHECK(nmv2_a830_ffi_alloc(ctx, &req, &a) == NMV2_OK && a.route == NMV2_A830_ROUTE_HOST_IMPORT_SLAB);
    CHECK(nmv2_a830_ffi_free(ctx, &a) == NMV2_OK); /* pre-submit: slot reclaimed directly */
    CHECK(nmv2_a830_ffi_alloc(ctx, &req, &b) == NMV2_OK);
    CHECK(b.slab_offset == a.slab_offset); /* reclaimed, not leaked */
    nmv2_a830_ffi_ib_entry_t ib = { .handle = b.handle, .iova = b.iova, .dword_count = 1u };
    nmv2_a830_ffi_submit_rep_t sr;
    CHECK(nmv2_a830_ffi_submit_ibs(ctx, 1u, &ib, 1u, 0u, 0u, &sr) == NMV2_OK && sr.last_fence != 0u);
    CHECK(nmv2_a830_ffi_free(ctx, &b) == NMV2_OK);
    harness_set_retired(t, (uint32_t)sr.last_fence);
    nmv2_a830_ffi_alloc_rep_t c;
    CHECK(nmv2_a830_ffi_alloc(ctx, &req, &c) == NMV2_OK);
    /* b's slot reclaimed after real retirement; the ring head resets. */
    CHECK(c.slab_offset == 0u);
    CHECK(nmv2_a830_ffi_free(ctx, &c) == NMV2_OK);
    CHECK(nmv2_a830_ffi_close_ex(ctx, UINT64_C(1000000000)) == NMV2_OK);
    nmv2_transport_close_ex(t, UINT64_C(1000000000));
}

static void *init_m3_thread(void *arg) {
    nmv2_transport_t *t = (nmv2_transport_t *)arg;
    for (int i = 0; i < 4; i++) CHECK(nmv2_transport_init_m3_state(t) == NMV2_OK);
    nmv2_bo_t bo = alloc_cmd(t);
    CHECK(bo.handle != 0u);
    CHECK(nmv2_transport_bo_free_async(t, &bo, 0u) == NMV2_OK);
    return NULL;
}
/* Round 2 (Carbon B12): concurrent public init_m3_state calls serialize
 * and leave a usable transport. (Lazy-init m3==NULL is unreachable via
 * harness_open, which pre-initializes; this exercises the public entry.) */
static void test_concurrent_init_m3(void) {
    nmv2_transport_t *t = NULL;
    CHECK(harness_open(&t) == NMV2_OK);
    pthread_t th[8];
    for (int i = 0; i < 8; i++) pthread_create(&th[i], NULL, init_m3_thread, t);
    for (int i = 0; i < 8; i++) pthread_join(th[i], NULL);
    nmv2_transport_trim_bo_cache(t, 0u);
    CHECK(nmv2_transport_close_ex(t, UINT64_C(1000000000)) == NMV2_OK);
}

/* Round 2 (Carbon H1): harness WaitFence is wrap-safe: retired=1 after
 * the wrap completes UINT32_MAX. */
static void test_waitfence_wrap(void) {
    nmv2_transport_t *t = NULL;
    CHECK(harness_open(&t) == NMV2_OK);
    harness_seed_fence(t, UINT32_MAX, 1u);
    CHECK(nmv2_transport_wait_fence(t, UINT32_MAX, 0u) == NMV2_OK);
    CHECK(nmv2_transport_wait_fence(t, 1u, 0u) == NMV2_OK);
    CHECK(nmv2_transport_wait_fence(t, 2u, 0u) == NMV2_ERR_TIMEOUT);
    nmv2_transport_close_ex(t, UINT64_C(1000000000));
}


/* Round 3 (R1-7/R1-14): ffi_free when bo_free_async pends an imported BO
 * (returns OK) must not free host_va early; a retry must not double-free. */
static void test_ffi_free_pended_imported(void) {
    nmv2_transport_t *t = NULL;
    CHECK(harness_open(&t) == NMV2_OK);
    harness_set_auto_retire(t, false);
    nmv2_a830_ffi_ctx_t *ctx = NULL;
    CHECK(nmv2_a830_ffi_open_with_transport(t, false, &ctx) == NMV2_OK && ctx != NULL);
    nmv2_a830_ffi_alloc_req_t req = { .size_bytes = UINT64_C(1) << 20, .align_bytes = 4096u };
    nmv2_a830_ffi_alloc_rep_t rep;
    CHECK(nmv2_a830_ffi_alloc(ctx, &req, &rep) == NMV2_OK && rep.host_va != 0u);
    /* Submit via the transport (not FFI): ctx->last_submitted_fence stays 0,
     * while the transport tag holds the unretired fence. */
    nmv2_bo_t bo; memset(&bo, 0, sizeof(bo));
    bo.handle = rep.handle; bo.iova = rep.iova; bo.size = rep.size_bytes; bo.flags = rep.bo_flags & ~0x80000000u;
    uint64_t f = raw_submit_handle(t, bo.handle, bo.iova);
    CHECK(f != 0u);
    CHECK(nmv2_a830_ffi_free(ctx, &rep) != NMV2_OK); /* unretired: host_va retained */
    CHECK(pending_count(t) == 0u && harness_live_bos(t) == 1u);
    CHECK(nmv2_a830_ffi_free(ctx, &rep) != NMV2_OK); /* retry before retirement: still retained */
    harness_set_retired(t, (uint32_t)f);
    CHECK(nmv2_a830_ffi_free(ctx, &rep) == NMV2_OK);
    CHECK(harness_live_bos(t) == 0u);
    CHECK(nmv2_a830_ffi_close_ex(ctx, UINT64_C(1000000000)) == NMV2_OK);
    nmv2_transport_close_ex(t, UINT64_C(1000000000));
}

/* Round 3 (New-1a): pending already holds a retired old BO that gets
 * reaped on entry; close_ex must still not free slab_backing early. */
static void test_ffi_close_reaped_pending_slab(void) {
    nmv2_transport_t *t = NULL;
    CHECK(harness_open(&t) == NMV2_OK);
    harness_set_auto_retire(t, false);
    nmv2_bo_t old = alloc_cmd(t);
    uint64_t f1 = submit_cmd(t, &old);
    CHECK(f1 != 0u);
    CHECK(nmv2_transport_bo_free_async(t, &old, f1) == NMV2_OK); /* pending, retired below */
    harness_set_retired(t, (uint32_t)f1);
    nmv2_a830_ffi_ctx_t *ctx = NULL;
    CHECK(nmv2_a830_ffi_open_with_transport(t, false, &ctx) == NMV2_OK && ctx != NULL);
    nmv2_a830_ffi_alloc_req_t req = { .size_bytes = 4096u, .align_bytes = 4096u };
    nmv2_a830_ffi_alloc_rep_t rep;
    CHECK(nmv2_a830_ffi_alloc(ctx, &req, &rep) == NMV2_OK && rep.route == NMV2_A830_ROUTE_HOST_IMPORT_SLAB);
    /* Submit the slab BO via the transport: unretired fence on the shared transport. */
    nmv2_bo_t slab; memset(&slab, 0, sizeof(slab));
    slab.handle = rep.handle; slab.iova = rep.iova; slab.size = rep.size_bytes; slab.flags = rep.bo_flags;
    uint64_t f2 = raw_submit_handle(t, slab.handle, slab.iova);
    CHECK(f2 != 0u && f2 != f1);
    /* ctx->last_submitted_fence is 0 (transport submit), so close must
     * detect the slab pended even though the older pending entry is reaped. */
    CHECK(nmv2_a830_ffi_close_ex(ctx, UINT64_C(1000000000)) == NMV2_ERR_NOT_READY);
    nmv2_a830_ffi_device_caps_t caps;
    CHECK(nmv2_a830_ffi_get_caps(ctx, &caps) == NMV2_OK); /* ctx still live: backing not freed */
    harness_set_retired(t, (uint32_t)f2);
    CHECK(nmv2_a830_ffi_close_ex(ctx, UINT64_C(1000000000)) == NMV2_OK);
    nmv2_transport_close_ex(t, UINT64_C(1000000000));
}

/* Round 3 (New-2): 512+ slab alloc/free cycles before the first submit
 * must not exhaust the ring slab slots. */
static void test_ffi_slab_presubmit_cycles(void) {
    nmv2_transport_t *t = NULL;
    CHECK(harness_open(&t) == NMV2_OK);
    harness_set_auto_retire(t, false);
    nmv2_a830_ffi_ctx_t *ctx = NULL;
    CHECK(nmv2_a830_ffi_open_with_transport(t, false, &ctx) == NMV2_OK && ctx != NULL);
    nmv2_a830_ffi_alloc_req_t req = { .size_bytes = 4096u, .align_bytes = 4096u };
    for (int i = 0; i < 600; i++) {
        nmv2_a830_ffi_alloc_rep_t rep;
        CHECK(nmv2_a830_ffi_alloc(ctx, &req, &rep) == NMV2_OK && rep.route == NMV2_A830_ROUTE_HOST_IMPORT_SLAB);
        CHECK(nmv2_a830_ffi_free(ctx, &rep) == NMV2_OK);
    }
    nmv2_a830_ffi_alloc_rep_t last;
    CHECK(nmv2_a830_ffi_alloc(ctx, &req, &last) == NMV2_OK);
    CHECK(nmv2_a830_ffi_close_ex(ctx, UINT64_C(1000000000)) == NMV2_OK);
    nmv2_transport_close_ex(t, UINT64_C(1000000000));
}

/* Round 3 (R1-8(3)): while CLOSING, bo_free_async returns NOT_READY
 * uniformly and nothing goes back into the buckets. */
static void test_closing_free_uniform(void) {
    nmv2_transport_t *t = NULL;
    CHECK(harness_open(&t) == NMV2_OK);
    harness_set_auto_retire(t, false);
    nmv2_bo_t bo = alloc_cmd(t);
    uint64_t f = submit_cmd(t, &bo);
    CHECK(f != 0u);
    CHECK(nmv2_transport_bo_free_async(t, &bo, f) == NMV2_OK);
    CHECK(nmv2_transport_close_ex(t, 0u) == NMV2_ERR_TIMEOUT); /* CLOSING latched */
    harness_set_retired(t, (uint32_t)f);
    uint32_t cached_before = get_stats(t).bo_cached_count;
    nmv2_bo_t caller = alloc_cmd(t); /* alloc is rejected in CLOSING */
    CHECK(caller.handle == 0u);
    nmv2_bo_t fresh;
    memset(&fresh, 0, sizeof(fresh));
    fresh.handle = 999999u; fresh.size = 4096u;
    CHECK(nmv2_transport_bo_free_async(t, &fresh, 0u) == NMV2_ERR_NOT_READY);
    CHECK(get_stats(t).bo_cached_count == cached_before);
    CHECK(nmv2_transport_close_ex(t, UINT64_C(1000000000)) == NMV2_OK);
}

/* Round 3 (New-3): flags != 0 or epoch change must not report completion
 * falsely through the FFI fast poll. */
static void test_ffi_wait_flags_epoch(void) {
    nmv2_transport_t *t = NULL;
    CHECK(harness_open(&t) == NMV2_OK);
    harness_set_auto_retire(t, false);
    nmv2_a830_ffi_ctx_t *ctx = NULL;
    CHECK(nmv2_a830_ffi_open_with_transport(t, false, &ctx) == NMV2_OK && ctx != NULL);
    nmv2_a830_ffi_alloc_req_t req = { .size_bytes = UINT64_C(1) << 20, .align_bytes = 4096u };
    nmv2_a830_ffi_alloc_rep_t rep;
    CHECK(nmv2_a830_ffi_alloc(ctx, &req, &rep) == NMV2_OK && rep.handle != 0u);
    nmv2_a830_ffi_ib_entry_t ib = { .handle = rep.handle, .iova = rep.iova, .dword_count = 1u };
    nmv2_a830_ffi_submit_rep_t sr;
    CHECK(nmv2_a830_ffi_submit_ibs(ctx, 1u, &ib, 1u, 0u, 0u, &sr) == NMV2_OK && sr.last_fence != 0u);
    harness_set_retired(t, (uint32_t)sr.last_fence);
    CHECK(nmv2_a830_ffi_wait_fence(ctx, sr.last_fence, 0u) == NMV2_OK);
    harness_set_fence_page_flags_epoch(t, NativeAdrenoFenceFlagRecovering, 1u);
    CHECK(nmv2_a830_ffi_wait_fence(ctx, sr.last_fence, 0u) == NMV2_ERR_TIMEOUT);
    harness_set_fence_page_flags_epoch(t, 0u, 2u); /* epoch changed */
    CHECK(nmv2_a830_ffi_wait_fence(ctx, sr.last_fence, 0u) == NMV2_ERR_TIMEOUT);
    harness_set_fence_page_flags_epoch(t, 0u, 1u);
    CHECK(nmv2_a830_ffi_wait_fence(ctx, sr.last_fence, 0u) == NMV2_OK);
    CHECK(nmv2_a830_ffi_free(ctx, &rep) == NMV2_OK);
    CHECK(nmv2_a830_ffi_close_ex(ctx, UINT64_C(1000000000)) == NMV2_OK);
    nmv2_transport_close_ex(t, UINT64_C(1000000000));
}

static void *iova_churn_thread(void *arg) {
    nmv2_transport_t *t = (nmv2_transport_t *)arg;
    for (int i = 0; i < 200; i++) {
        uint64_t iova = 0;
        CHECK(nmv2_iova_alloc(t, 4096u, 4096u, &iova) == NMV2_OK);
        CHECK(nmv2_iova_free(t, iova, 4096u) == NMV2_OK);
    }
    return NULL;
}
/* Round 3 (New-4): concurrent iova_alloc/free and ensure_m3 init on one
 * transport (barrier-free churn; the iova_lock must serialize safely). */
static void test_concurrent_iova_churn(void) {
    nmv2_transport_t *t = NULL;
    CHECK(harness_open(&t) == NMV2_OK);
    pthread_t th[8];
    for (int i = 0; i < 8; i++) pthread_create(&th[i], NULL, iova_churn_thread, t);
    for (int i = 0; i < 8; i++) pthread_join(th[i], NULL);
    uint64_t iova = 0;
    CHECK(nmv2_iova_alloc(t, 4096u, 4096u, &iova) == NMV2_OK);
    CHECK(nmv2_iova_free(t, iova, 4096u) == NMV2_OK);
    nmv2_transport_close_ex(t, UINT64_C(1000000000));
}


static uint64_t iova_free_bytes(nmv2_transport_t *t) {
    uint64_t total = 0;
    for (uint32_t i = 0; i < t->iova_alloc.free_count; i++)
        total += t->iova_alloc.free_ranges[i].size;
    return total;
}
/* Round 4 (R4-New-1): ffi_free / unowned close_ex must reclaim the
 * transport iova window, not leak it. Free-range count must not decrease. */
static void test_ffi_free_iova_reclaim(void) {
    nmv2_transport_t *t = NULL;
    CHECK(harness_open(&t) == NMV2_OK);
    harness_set_auto_retire(t, false);
    nmv2_a830_ffi_ctx_t *ctx = NULL;
    CHECK(nmv2_a830_ffi_open_with_transport(t, false, &ctx) == NMV2_OK && ctx != NULL);
    uint64_t free_before = iova_free_bytes(t);
    nmv2_a830_ffi_alloc_req_t req = { .size_bytes = UINT64_C(1) << 20, .align_bytes = 4096u };
    nmv2_a830_ffi_alloc_rep_t rep;
    CHECK(nmv2_a830_ffi_alloc(ctx, &req, &rep) == NMV2_OK && rep.handle != 0u);
    CHECK(iova_free_bytes(t) < free_before); /* window consumed */
    nmv2_a830_ffi_ib_entry_t ib = { .handle = rep.handle, .iova = rep.iova, .dword_count = 1u };
    nmv2_a830_ffi_submit_rep_t sr;
    CHECK(nmv2_a830_ffi_submit_ibs(ctx, 1u, &ib, 1u, 0u, 0u, &sr) == NMV2_OK && sr.last_fence != 0u);
    harness_set_retired(t, (uint32_t)sr.last_fence);
    CHECK(nmv2_a830_ffi_free(ctx, &rep) == NMV2_OK);
    CHECK(iova_free_bytes(t) >= free_before); /* iova reclaimed, not leaked */
    CHECK(nmv2_a830_ffi_close_ex(ctx, UINT64_C(1000000000)) == NMV2_OK);
    nmv2_transport_close_ex(t, UINT64_C(1000000000));

    /* Unowned close_ex with a slab BO: the 16 MiB slab iova must come back. */
    CHECK(harness_open(&t) == NMV2_OK);
    harness_set_auto_retire(t, false);
    CHECK(nmv2_a830_ffi_open_with_transport(t, false, &ctx) == NMV2_OK && ctx != NULL);
    free_before = iova_free_bytes(t);
    nmv2_a830_ffi_alloc_req_t small = { .size_bytes = 4096u, .align_bytes = 4096u };
    nmv2_a830_ffi_alloc_rep_t slab_rep;
    CHECK(nmv2_a830_ffi_alloc(ctx, &small, &slab_rep) == NMV2_OK &&
          slab_rep.route == NMV2_A830_ROUTE_HOST_IMPORT_SLAB);
    CHECK(iova_free_bytes(t) < free_before); /* slab window consumed */
    CHECK(nmv2_a830_ffi_close_ex(ctx, UINT64_C(1000000000)) == NMV2_OK);
    CHECK(iova_free_bytes(t) >= free_before); /* slab iova reclaimed */
    nmv2_transport_close_ex(t, UINT64_C(1000000000));
}

/* Round 4 (R4-New-2): slab ffi_free on a shared transport must consult the
 * transport fence, not only ctx->last_submitted_fence; and while m3 is
 * closing, slab alloc/free return NOT_READY. */
static void test_slab_shared_transport_unretired(void) {
    nmv2_transport_t *t = NULL;
    CHECK(harness_open(&t) == NMV2_OK);
    harness_set_auto_retire(t, false);
    nmv2_a830_ffi_ctx_t *ctx = NULL;
    CHECK(nmv2_a830_ffi_open_with_transport(t, false, &ctx) == NMV2_OK && ctx != NULL);
    nmv2_a830_ffi_alloc_req_t req = { .size_bytes = 4096u, .align_bytes = 4096u };
    nmv2_a830_ffi_alloc_rep_t a;
    CHECK(nmv2_a830_ffi_alloc(ctx, &req, &a) == NMV2_OK &&
          a.route == NMV2_A830_ROUTE_HOST_IMPORT_SLAB);
    /* Submit through the transport only: ctx->last_submitted_fence stays 0. */
    uint64_t f = raw_submit_handle(t, a.handle, a.iova);
    CHECK(f != 0u);
    CHECK(nmv2_a830_ffi_free(ctx, &a) == NMV2_OK); /* stamped, not reclaimed yet */
    nmv2_a830_ffi_alloc_rep_t b;
    CHECK(nmv2_a830_ffi_alloc(ctx, &req, &b) == NMV2_OK);
    CHECK(b.slab_offset != a.slab_offset); /* slot not handed out while in flight */
    harness_set_retired(t, (uint32_t)f);
    CHECK(nmv2_a830_ffi_free(ctx, &b) == NMV2_OK); /* pre-submit: direct reclaim */
    nmv2_a830_ffi_alloc_rep_t c;
    CHECK(nmv2_a830_ffi_alloc(ctx, &req, &c) == NMV2_OK);
    CHECK(c.slab_offset == 0u); /* a's slot reclaimed after real retirement */
    /* m3 closing: slab alloc/free are rejected uniformly. */
    uint64_t f2 = raw_submit_handle(t, b.handle, b.iova);
    CHECK(f2 != 0u);
    CHECK(nmv2_transport_close_ex(t, 0u) == NMV2_ERR_TIMEOUT); /* latches m3 closing */
    CHECK(nmv2_a830_ffi_alloc(ctx, &req, &c) == NMV2_ERR_NOT_READY);
    CHECK(nmv2_a830_ffi_free(ctx, &b) == NMV2_ERR_NOT_READY);
    harness_set_retired(t, (uint32_t)f2);
    CHECK(nmv2_a830_ffi_close_ex(ctx, UINT64_C(1000000000)) == NMV2_OK);
    nmv2_transport_close_ex(t, UINT64_C(1000000000));
}

static void *lazy_bo_alloc_thread(void *arg) {
    nmv2_transport_t *t = (nmv2_transport_t *)arg;
    for (int i = 0; i < 100; i++) {
        nmv2_bo_t bo;
        if (nmv2_transport_bo_alloc(t, 4096u, NMV2_BO_FLAG_CPU_READ | NMV2_BO_FLAG_CPU_WRITE, &bo) == NMV2_OK) {
            (void)nmv2_transport_bo_free_async(t, &bo, 0u);
        }
        uint64_t iova = 0;
        if (nmv2_iova_alloc(t, 4096u, 4096u, &iova) == NMV2_OK)
            (void)nmv2_iova_free(t, iova, 4096u);
    }
    return NULL;
}
/* Round 4 (New-4 remainder): t->m3 == NULL at start; concurrent bo_alloc
 * (ensure_m3) vs iova_alloc/free must initialize exactly once and not crash. */
static void test_concurrent_lazy_m3(void) {
    nmv2_transport_t *t = NULL;
    CHECK(harness_open_lazy_m3(&t) == NMV2_OK);
    pthread_t th[8];
    for (int i = 0; i < 8; i++) pthread_create(&th[i], NULL, lazy_bo_alloc_thread, t);
    for (int i = 0; i < 8; i++) pthread_join(th[i], NULL);
    nmv2_transport_close_ex(t, UINT64_C(1000000000));
}

static const char *g_only = NULL;
#define RUN(name, fn) do { if (!g_only || strcmp(g_only, name) == 0) { fprintf(stderr, "case %s\n", name); fn(); } } while (0);
/* The 63.5 GiB WindowServer window: an 8 KiB BO after a near-line BO lands across the 4 GiB line,
 * never straddling it, and the preserved pre-boundary gap is still free. */
static void test_iova_no_32b_rollover(void) {
    nmv2_transport_t *t = NULL;
    CHECK(harness_open(&t) == NMV2_OK);
    nmv2_iova_allocator_init(&t->iova_alloc, UINT64_C(0x20000000), UINT64_C(0xFE0000000));
    uint64_t io1 = 0, io2 = 0, io3 = 0;
    CHECK(nmv2_iova_alloc(t, UINT64_C(0xDFFFF000), 4096u, &io1) == NMV2_OK && io1 == UINT64_C(0x20000000));
    CHECK(nmv2_iova_alloc(t, 8192u, 4096u, &io2) == NMV2_OK && io2 == UINT64_C(0x100000000));
    CHECK(nmv2_iova_alloc(t, 4096u, 4096u, &io3) == NMV2_OK && io3 == UINT64_C(0xFFFFF000));
    nmv2_transport_close_ex(t, UINT64_C(1000000000));
}

int main(int argc, char **argv) {
    if (argc > 1) g_only = argv[1];
    signal(SIGUSR1, dump_handler); pthread_t self = pthread_self(); pthread_t wd; pthread_create(&wd, NULL, watchdog, &self); pthread_detach(wd);
    RUN("publication_race", test_publication_race)
    RUN("iova_no_32b_rollover", test_iova_no_32b_rollover)
    RUN("pending_129th", test_pending_129th)
    RUN("tag_eviction", test_tag_eviction)
    RUN("failed_kernel_free", test_failed_kernel_free)
    RUN("retryable_close", test_retryable_close)
    RUN("ffi_backing", test_ffi_backing_retention)
    RUN("nonaligned", test_nonaligned_free)
    RUN("missing_m3", test_missing_m3)
    RUN("malloc_failure_retains_ownership", test_malloc_failure_retains_ownership)
    RUN("cpu_unmap_remap", test_cpu_unmap_remap)
    RUN("trim_zeroes_counts", test_trim_zeroes_counts)
    RUN("same_fence_multi_handle", test_same_fence_multi_handle)
    RUN("full_bucket_insert_after_failed_trim", test_full_bucket_insert_after_failed_trim)
    RUN("trim_close_batch_failure", test_trim_close_batch_failure)
    RUN("retired_nonaligned_direct_free", test_retired_nonaligned_direct_free)
    RUN("bo_free_count_only_on_success", test_bo_free_count_only_on_success)
    RUN("raw_submit_publication", test_raw_submit_publication)
    RUN("ffi_submit_publishes", test_ffi_submit_publishes)
    RUN("ffi_slab_no_fabricated_fence", test_ffi_slab_no_fabricated_fence)
    RUN("concurrent_init_m3", test_concurrent_init_m3)
    RUN("waitfence_wrap", test_waitfence_wrap)
    RUN("ffi_free_pended_imported", test_ffi_free_pended_imported)
    RUN("ffi_close_reaped_pending_slab", test_ffi_close_reaped_pending_slab)
    RUN("ffi_slab_presubmit_cycles", test_ffi_slab_presubmit_cycles)
    RUN("closing_free_uniform", test_closing_free_uniform)
    RUN("ffi_wait_flags_epoch", test_ffi_wait_flags_epoch)
    RUN("concurrent_iova_churn", test_concurrent_iova_churn)
    RUN("ffi_free_iova_reclaim", test_ffi_free_iova_reclaim)
    RUN("slab_shared_transport_unretired", test_slab_shared_transport_unretired)
    RUN("concurrent_lazy_m3", test_concurrent_lazy_m3)
    if (failures) { fprintf(stderr, "%d harness check(s) failed\n", failures); return 1; }
    printf("PASS: bo_lifetime_host (active F1 transport + FFI)\n");
    return 0;
}
