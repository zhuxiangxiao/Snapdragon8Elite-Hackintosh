/* SPDX-License-Identifier: MIT */
/*
 * nmv2_transport_iokit.c — PianoA830 UserClient ABI v2 transport layer,
 * GPU IOVA free-list allocator, 'NTNL' tunnel handshake, and macOS IOKit
 * backend (compiled natively for arm64e macOS 27.3 and host-checked cleanly).
 */

#if !defined(__APPLE__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "nmv2_transport.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef __APPLE__
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <libkern/OSCacheControl.h>
#include <libproc.h>
#include <mach/mach.h>
#include <stdio.h>
#include <unistd.h>
#endif

/* -------------------------------------------------------------------------- */
/* M3 Transport State: 0050 Fence Memstore, 0051 Async BO Cache, DisplayHold  */
/* -------------------------------------------------------------------------- */

#define NMV2_BO_CACHE_BUCKETS      20u /* 4 KiB (1<<12) .. 2 GiB */
#define NMV2_BO_CACHE_BUCKET_CAP   16u
#define NMV2_BO_CACHE_SMALL_BYTES  (UINT64_C(1) * 1024u * 1024u)
#define NMV2_BO_PENDING_MAX        128u
#define NMV2_BO_ACTIVE_FENCE_SLOTS 256u
/* B6-3a: the BO-cache budget knobs (baseline 64 MiB / Count 128 and the
 * WindowServer transient pool 96 MiB / MaxBo 16 MiB / Count 256) live in
 * nmv2_transport.h so the transport cache and host tests share them. */

typedef struct nmv2_bo_cache_entry {
    bool occupied;
    bool want_mapping;
    bool gpu_private;
    bool contig;
    bool read_only;
    bool claimed;   /* reap in progress outside cache_lock: other reapers must skip */
    bool evicting;  /* trim in progress outside cache_lock: alloc/eviction must skip */
    uint32_t reserved;
    uint64_t last_alloc_ns;
    uint64_t last_used_ns;
    uint64_t retire_fence;
    nmv2_bo_t bo;
} nmv2_bo_cache_entry_t;

typedef struct nmv2_bo_fence_tag {
    bool in_use;
    uint64_t handle;
    uint64_t fence;
    uint64_t stamp_ns;
} nmv2_bo_fence_tag_t;

typedef struct nmv2_transport_m3 {
    pthread_mutex_t cache_lock;
    pthread_mutex_t iova_lock;
    nmv2_bo_cache_entry_t buckets[NMV2_BO_CACHE_BUCKETS][NMV2_BO_CACHE_BUCKET_CAP];
    nmv2_bo_cache_entry_t pending[NMV2_BO_PENDING_MAX];
    uint32_t pending_count;
    nmv2_bo_fence_tag_t fence_tags[NMV2_BO_ACTIVE_FENCE_SLOTS];
    uint64_t cached_bytes;
    uint32_t cached_count;
    uint64_t last_submitted_fence;
    bool closing; /* close_ex in progress: alloc/import/submit/free rejected, wait/reap allowed */
    /* Unbounded overflow for kernel-free failures when pending/cache are full: every record is
     * preserved here (heap, grown on demand) instead of falling out of a fixed array. */
    nmv2_bo_cache_entry_t *overflow;
    uint32_t overflow_count;
    uint32_t overflow_cap;
    uint32_t overflow_reserved; /* earmarked overflow slots for an in-flight batch; plain pushes may not consume them */
    uint32_t ws_process; /* B6-3a: 1 = WindowServer -> WS transient BO pool budget */
    nmv2_transport_stats_t stats;
} nmv2_transport_m3_t;

static uint64_t m3_now_ns(void) {
    struct timespec ts;
#ifdef __APPLE__
    if (clock_gettime(CLOCK_UPTIME_RAW, &ts) == 0) {
        return (uint64_t)ts.tv_sec * UINT64_C(1000000000) + (uint64_t)ts.tv_nsec;
    }
#else
    if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0) {
        return (uint64_t)ts.tv_sec * UINT64_C(1000000000) + (uint64_t)ts.tv_nsec;
    }
#endif
    return 0u;
}

static void m3_sleep_us(uint32_t us) {
    struct timespec ts;
    ts.tv_sec = (time_t)(us / 1000000u);
    ts.tv_nsec = (long)((us % 1000000u) * 1000u);
    nanosleep(&ts, NULL);
}

static uint32_t bo_size_class(uint64_t size_bytes) {
    uint64_t sz = 4096u;
    for (uint32_t cls = 0u; cls + 1u < NMV2_BO_CACHE_BUCKETS; cls++) {
        if (size_bytes <= sz) {
            return cls;
        }
        sz <<= 1;
    }
    return NMV2_BO_CACHE_BUCKETS - 1u;
}

/* B6-3a: BO-cache budget decision (pure; host-unit-tested). WindowServer gets
 * the 96 MiB / MaxBo 16 MiB / Count 256 transient pool; everyone else keeps the
 * baseline 0051 64 MiB / Count 128 budget (MaxBo == MAX_BYTES, i.e. unchanged). */
void nmv2_bo_cache_budget(bool is_ws, uint64_t *out_max_bytes,
                          uint32_t *out_max_entries, uint64_t *out_max_bo) {
    if (is_ws) {
        if (out_max_bytes) *out_max_bytes = NMV2_BO_CACHE_WS_MAX_BYTES;
        if (out_max_entries) *out_max_entries = NMV2_BO_CACHE_WS_MAX_ENTRIES;
        if (out_max_bo) *out_max_bo = NMV2_BO_CACHE_WS_MAX_BO;
    } else {
        if (out_max_bytes) *out_max_bytes = NMV2_BO_CACHE_MAX_BYTES;
        if (out_max_entries) *out_max_entries = NMV2_BO_CACHE_MAX_ENTRIES;
        if (out_max_bo) *out_max_bo = NMV2_BO_CACHE_MAX_BYTES;
    }
}

/* B6-3a: WindowServer process detection (cached). proc_name() is macOS-only;
 * on other hosts (and in unit tests) this returns false -> baseline budget. */
static bool nmv2_transport_is_window_server_cached(void) {
    static int cached = -1;
    if (cached >= 0) return cached != 0;
#if defined(__APPLE__) && defined(__MACH__)
    char name[64]; /* WindowServer is 12 chars; proc_name truncates safely */
    int n = proc_name(getpid(), name, sizeof(name));
    cached = (n > 0 && strcmp(name, "WindowServer") == 0) ? 1 : 0;
#else
    cached = 0;
#endif
    return cached != 0;
}

void nmv2_transport_set_ws_process(nmv2_transport_t *t, int is_ws) {
    nmv2_transport_m3_t *m3 = t ? __atomic_load_n(&t->m3, __ATOMIC_ACQUIRE) : NULL;
    if (!m3 || is_ws < 0) return;
    pthread_mutex_lock(&m3->cache_lock);
    m3->ws_process = (uint32_t)(is_ws ? 1 : 0);
    pthread_mutex_unlock(&m3->cache_lock);
}

/* Serializes lazy M3 creation (open paths already initialize before publishing t). */
static pthread_mutex_t m3_init_lock = PTHREAD_MUTEX_INITIALIZER;

/* Caller holds m3_init_lock (or is single-threaded in open). Publishes t->m3 with RELEASE
 * only after every field and both mutexes are initialized. */
static nmv2_status_t init_m3_state_locked(nmv2_transport_t *t) {
    if (!t) return NMV2_ERR_INVALID_ARG;
    if (!__atomic_load_n(&t->m3, __ATOMIC_ACQUIRE)) {
        nmv2_transport_m3_t *m3 = (nmv2_transport_m3_t *)calloc(1u, sizeof(*m3));
        if (!m3) return NMV2_ERR_OOM;
        if (pthread_mutex_init(&m3->cache_lock, NULL) != 0) {
            free(m3);
            return NMV2_ERR_OOM;
        }
        if (pthread_mutex_init(&m3->iova_lock, NULL) != 0) {
            pthread_mutex_destroy(&m3->cache_lock);
            free(m3);
            return NMV2_ERR_OOM;
        }
        /* B6-3a: WindowServer -> WS transient BO pool budget (96/16/256). */
        m3->ws_process = nmv2_transport_is_window_server_cached() ? 1u : 0u;
        __atomic_store_n(&t->m3, m3, __ATOMIC_RELEASE);
    }
    nmv2_transport_m3_t *m3 = __atomic_load_n(&t->m3, __ATOMIC_ACQUIRE);
    pthread_mutex_lock(&m3->cache_lock);
    m3->stats.fence_page_mapped = t->fence_page_mapped;
    m3->stats.last_fence_epoch = t->last_fence_epoch;
    if (t->fence_page &&
        __atomic_load_n(&t->fence_page->magic, __ATOMIC_ACQUIRE) == NMV2_FENCE_PAGE_MAGIC &&
        __atomic_load_n(&t->fence_page->version, __ATOMIC_ACQUIRE) == NMV2_FENCE_PAGE_VERSION) {
        m3->stats.last_retired_fence =
            __atomic_load_n(&t->fence_page->retired, __ATOMIC_ACQUIRE);
    }
    pthread_mutex_unlock(&m3->cache_lock);
    return NMV2_OK;
}


static bool fence_after(uint64_t a, uint64_t b) {
    if (a == 0u || b == 0u || a > 0xFFFFFFFFULL || b > 0xFFFFFFFFULL) return false;
    return (int32_t)((uint32_t)a - (uint32_t)b) > 0;
}
/* Max over the zero-skipped 32-bit sequence: zero is the not-issued sentinel, never a fence. */
static uint64_t fence_max(uint64_t a, uint64_t b) {
    if (a > 0xFFFFFFFFULL) a = 0u; /* out-of-range operands ignored, order-independent */
    if (b > 0xFFFFFFFFULL) b = 0u;
    if (a == 0u) return b;
    if (b == 0u) return a;
    return fence_after(a, b) ? a : b;
}
nmv2_status_t nmv2_transport_init_m3_state(nmv2_transport_t *t) {
    if (!t) return NMV2_ERR_INVALID_ARG;
    pthread_mutex_lock(&m3_init_lock);
    nmv2_status_t st = init_m3_state_locked(t);
    pthread_mutex_unlock(&m3_init_lock);
    return st;
}

static nmv2_transport_m3_t *ensure_m3(nmv2_transport_t *t) {
    if (!t) return NULL;
    nmv2_transport_m3_t *m3 = __atomic_load_n(&t->m3, __ATOMIC_ACQUIRE);
    if (m3) return m3;
    pthread_mutex_lock(&m3_init_lock);
    m3 = __atomic_load_n(&t->m3, __ATOMIC_ACQUIRE);
    if (!m3 && init_m3_state_locked(t) != NMV2_OK) {
        pthread_mutex_unlock(&m3_init_lock);
        return NULL;
    }
    m3 = __atomic_load_n(&t->m3, __ATOMIC_ACQUIRE);
    pthread_mutex_unlock(&m3_init_lock);
    return m3;
}

/* Returns: 1 = retired on 0050 fast-path, 0 = healthy memstore not yet retired,
 * -1 = unmapped / invalid / seqlock unstable / flags!=0 / epoch mismatch / retired==0 / out of quarter-ring */
static int m3_fence_page_poll(nmv2_transport_t *t,
                                uint64_t fence,
                                uint32_t *out_retired,
                                uint32_t *out_epoch) {
    if (!t || !t->fence_page || !t->fence_page_mapped || !__atomic_load_n(&t->m3, __ATOMIC_ACQUIRE) ||
        fence == 0u || fence > 0xFFFFFFFFULL) {
        return -1;
    }
    nmv2_transport_m3_t *m3 = __atomic_load_n(&t->m3, __ATOMIC_ACQUIRE);
    uint64_t last_submitted = 0u;
    pthread_mutex_lock(&m3->cache_lock);
    last_submitted = m3->last_submitted_fence;
    pthread_mutex_unlock(&m3->cache_lock);
    if (last_submitted == 0u) {
        return -1;
    }

    const volatile NativeAdrenoAbiFencePage *fp = t->fence_page;
    uint32_t magic = __atomic_load_n(&fp->magic, __ATOMIC_ACQUIRE);
    uint32_t ver = __atomic_load_n(&fp->version, __ATOMIC_ACQUIRE);
    if (magic != NMV2_FENCE_PAGE_MAGIC || ver != NMV2_FENCE_PAGE_VERSION) {
        return -1;
    }

    /* Turnip 0050 seqlock double-read of flags/epoch around retired fence load */
    uint32_t flags1 = 0u, epoch1 = 0u, retired = 0u, flags2 = 0u, epoch2 = 0u;
    bool stable = false;
    for (uint32_t attempt = 0u; attempt < 4u; attempt++) {
        flags1 = __atomic_load_n(&fp->flags, __ATOMIC_ACQUIRE);
        epoch1 = __atomic_load_n(&fp->epoch, __ATOMIC_ACQUIRE);
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        retired = __atomic_load_n(&fp->retired, __ATOMIC_ACQUIRE);
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        flags2 = __atomic_load_n(&fp->flags, __ATOMIC_ACQUIRE);
        epoch2 = __atomic_load_n(&fp->epoch, __ATOMIC_ACQUIRE);
        if (flags1 == flags2 && epoch1 == epoch2) {
            stable = true;
            break;
        }
    }
    if (!stable) {
        return -1;
    }
    if (out_retired) *out_retired = retired;
    if (out_epoch) *out_epoch = epoch1;

    if (flags1 != 0u || retired == 0u || epoch1 != t->last_fence_epoch) {
        return -1;
    }

    pthread_mutex_lock(&m3->cache_lock);
    m3->stats.last_retired_fence = retired;
    pthread_mutex_unlock(&m3->cache_lock);

    uint32_t f32 = (uint32_t)fence;
    int32_t diff = (int32_t)(retired - f32);
    if (diff >= 0 && (uint32_t)diff < 0x40000000u) {
        return 1;
    }
    if ((uint32_t)(f32 - retired) >= 0x40000000u) {
        return -1;
    }
    return 0;
}

/* Caller holds m3->cache_lock. */
static void record_fence_tag_locked(nmv2_transport_m3_t *m3, uint64_t handle, uint64_t fence) {
    if (!m3 || handle == 0u || fence == 0u) return;
    uint64_t now = m3_now_ns();
    int32_t free_idx = -1;
    int32_t oldest_idx = 0;
    uint64_t oldest_ts = UINT64_MAX;
    for (uint32_t i = 0u; i < NMV2_BO_ACTIVE_FENCE_SLOTS; i++) {
        if (m3->fence_tags[i].in_use) {
            if (m3->fence_tags[i].handle == handle) {
                m3->fence_tags[i].fence = fence_max(fence, m3->fence_tags[i].fence);
                m3->fence_tags[i].stamp_ns = now;
                return;
            }
            if (m3->fence_tags[i].stamp_ns < oldest_ts) {
                oldest_ts = m3->fence_tags[i].stamp_ns;
                oldest_idx = (int32_t)i;
            }
        } else if (free_idx < 0) {
            free_idx = (int32_t)i;
        }
    }
    uint32_t slot = (free_idx >= 0) ? (uint32_t)free_idx : (uint32_t)oldest_idx;
    m3->fence_tags[slot].in_use = true;
    m3->fence_tags[slot].handle = handle;
    m3->fence_tags[slot].fence = fence;
    m3->fence_tags[slot].stamp_ns = now;
}

static void record_fence_tag(nmv2_transport_t *t, uint64_t handle, uint64_t fence) {
    nmv2_transport_m3_t *m3 = ensure_m3(t);
    if (!m3) return;
    pthread_mutex_lock(&m3->cache_lock);
    record_fence_tag_locked(m3, handle, fence);
    pthread_mutex_unlock(&m3->cache_lock);
}


static nmv2_status_t direct_bo_free_unlocked(nmv2_transport_t *t, nmv2_bo_t *bo) {
    if (!t || !bo || bo->handle == 0u) {
        return NMV2_ERR_INVALID_ARG;
    }
    if (bo->cpu_ptr && !(bo->flags & NMV2_BO_FLAG_IMPORTED)) {
        (void)nmv2_transport_bo_cpu_unmap(t, bo);
    }
    NativeAdrenoAbiBoFree freq = { .handle = bo->handle };
    nmv2_status_t st = nmv2_transport_raw_call(t, NativeAdrenoMethodBoFree,
                                               &freq, sizeof(freq), NULL, 0u);
    /* Release client SMMU IOVA only if the kernel actually tore down the BO mapping */
    if (st == NMV2_OK) {
        if (bo->iova != 0u) {
            (void)nmv2_iova_free(t, bo->iova, bo->size);
        }
        memset(bo, 0, sizeof(*bo));
    }
    return st;
}

/* Victims must already be retirement-proven. On kernel-free failure the BO record is
 * requeued (cache preserving retire_fence, then pending, then heap overflow) and the
 * first failure is returned; a victim is never silently dropped. */
/* Caller holds cache_lock. Grow the heap overflow list so at least `extra` more entries fit.
 * On malloc failure the existing list is left intact and false is returned. */
/* Caller holds cache_lock. Earmark `extra` overflow slots for one batch (tracked in
 * overflow_reserved so concurrent plain pushes cannot consume them). On malloc
 * failure the existing list and reservation are left intact and false is returned. */
static bool overflow_reserve_locked(nmv2_transport_m3_t *m3, uint32_t extra) {
    uint64_t need64 = (uint64_t)m3->overflow_count + m3->overflow_reserved + extra;
    if (need64 > 0xFFFFFFFFu) return false;
    uint32_t need = (uint32_t)need64;
    if (m3->overflow_cap < need) {
        uint32_t new_cap = m3->overflow_cap ? m3->overflow_cap : 64u;
        while (new_cap < need) {
            if (new_cap > 0x7FFFFFFFu) return false; /* doubling 0x80000000 would wrap to 0 */
            new_cap *= 2u;
        }
        if ((uint64_t)new_cap * sizeof(nmv2_bo_cache_entry_t) > (uint64_t)SIZE_MAX) return false;
        nmv2_bo_cache_entry_t *grown = (nmv2_bo_cache_entry_t *)malloc((size_t)new_cap * sizeof(*grown));
        if (!grown) return false;
        if (m3->overflow_count)
            memcpy(grown, m3->overflow, (size_t)m3->overflow_count * sizeof(*grown));
        free(m3->overflow);
        m3->overflow = grown;
        m3->overflow_cap = new_cap;
    }
    m3->overflow_reserved += extra;
    return true;
}

/* Caller holds cache_lock. Release exactly `n` earmarked slots. */
static void overflow_release_locked(nmv2_transport_m3_t *m3, uint32_t n) {
    m3->overflow_reserved = (m3->overflow_reserved > n) ? m3->overflow_reserved - n : 0u;
}

/* Caller holds cache_lock. Append; consume_reserved uses an earmarked slot (guaranteed
 * room, never grows). Plain pushes never consume earmarked slots and grow if needed. */
static bool overflow_push_locked(nmv2_transport_m3_t *m3, const nmv2_bo_cache_entry_t *victim,
                                 bool consume_reserved) {
    if (consume_reserved) {
        if (!m3->overflow_reserved || m3->overflow_count >= m3->overflow_cap) return false;
        m3->overflow[m3->overflow_count++] = *victim;
        m3->overflow[m3->overflow_count - 1u].occupied = true;
        m3->overflow_reserved--;
        return true;
    }
    if (m3->overflow_count + m3->overflow_reserved >= m3->overflow_cap) {
        if (!overflow_reserve_locked(m3, 1u)) return false;
        overflow_release_locked(m3, 1u); /* consume the reservation just made */
    }
    m3->overflow[m3->overflow_count++] = *victim;
    m3->overflow[m3->overflow_count - 1u].occupied = true;
    return true;
}

/* Caller holds cache_lock. Requeue a failed-free victim: pending, then cache (non-closing
 * only, preserving retire_fence), then heap overflow. False only on malloc failure. */
static bool requeue_failed_locked(nmv2_transport_m3_t *m3, const nmv2_bo_cache_entry_t *victim,
                                  uint64_t rb_max_bytes, uint64_t rb_max_bo, uint32_t rb_max_entries,
                                  bool consume_reserved) {
    if (m3->pending_count < NMV2_BO_PENDING_MAX) {
        m3->pending[m3->pending_count++] = *victim;
        m3->pending[m3->pending_count - 1u].occupied = true;
        if (consume_reserved) overflow_release_locked(m3, 1u);
        return true;
    }
    if (!m3->closing && (victim->bo.flags & NMV2_BO_FLAG_IMPORTED) == 0u &&
        victim->bo.size > 0u && victim->bo.size <= rb_max_bo &&
        m3->cached_count < rb_max_entries &&
        m3->cached_bytes + victim->bo.size <= rb_max_bytes) {
        uint32_t cls = bo_size_class(victim->bo.size);
        for (uint32_t s = 0u; s < NMV2_BO_CACHE_BUCKET_CAP; s++) {
            if (!m3->buckets[cls][s].occupied) {
                m3->buckets[cls][s] = *victim;
                m3->buckets[cls][s].occupied = true;
                m3->buckets[cls][s].want_mapping = (victim->bo.cpu_ptr != NULL);
                m3->buckets[cls][s].retire_fence = victim->retire_fence;
                m3->cached_count++;
                m3->cached_bytes += victim->bo.size;
                m3->stats.bo_cached_count = m3->cached_count;
                m3->stats.bo_cached_bytes = m3->cached_bytes;
                if (consume_reserved) overflow_release_locked(m3, 1u);
                return true;
            }
        }
    }
    if (overflow_push_locked(m3, victim, consume_reserved)) return true;
    if (consume_reserved) overflow_release_locked(m3, 1u);
    return false;
}

/* Free victims (already removed from their owning structure by the caller, which must have
 * guaranteed requeue capacity first). Overflow room for the whole batch is reserved BEFORE
 * the first free; if reservation fails, no victim is freed and the array is left untouched
 * so the caller can restore every record. On failure each victim is requeued (pending,
 * cache, or the reserved overflow) and the first failure is returned. */
/* pre_reserved: the caller already earmarked `count` overflow slots (bound reserved before
 * source mutation, slack released); evict consumes/releases exactly those. Otherwise evict
 * reserves `count` itself before the first free. */
static nmv2_status_t evict_victims_unlocked(nmv2_transport_t *t,
                                   nmv2_bo_cache_entry_t *victims,
                                   uint32_t count,
                                   bool pre_reserved) {
    if (!t || !victims || count == 0u) return NMV2_OK;
    uint32_t evicted = 0u;
    nmv2_status_t first = NMV2_OK;
    uint64_t rb_max_bytes = 0u, rb_max_bo = 0u;
    uint32_t rb_max_entries = 0u;
    nmv2_transport_m3_t *m3 = __atomic_load_n(&t->m3, __ATOMIC_ACQUIRE);
    bool ws = false;
    if (m3) {
        pthread_mutex_lock(&m3->cache_lock);
        ws = m3->ws_process != 0u;
        pthread_mutex_unlock(&m3->cache_lock);
    }
    nmv2_bo_cache_budget(ws, &rb_max_bytes, &rb_max_entries, &rb_max_bo);
    if (m3 && !pre_reserved) {
        pthread_mutex_lock(&m3->cache_lock);
        bool reserved = overflow_reserve_locked(m3, count);
        pthread_mutex_unlock(&m3->cache_lock);
        if (!reserved) return NMV2_ERR_OOM;
    }
    for (uint32_t i = 0u; i < count; i++) {
        nmv2_status_t st = direct_bo_free_unlocked(t, &victims[i].bo);
        if (st == NMV2_OK) {
            evicted++;
            if (m3) {
                pthread_mutex_lock(&m3->cache_lock);
                overflow_release_locked(m3, 1u);
                pthread_mutex_unlock(&m3->cache_lock);
            }
            continue;
        }
        if (!first) first = st;
        if (m3 && victims[i].bo.handle != 0u) {
            pthread_mutex_lock(&m3->cache_lock);
            (void)requeue_failed_locked(m3, &victims[i], rb_max_bytes, rb_max_bo, rb_max_entries, true);
            pthread_mutex_unlock(&m3->cache_lock);
        } else if (m3) {
            pthread_mutex_lock(&m3->cache_lock);
            overflow_release_locked(m3, 1u);
            pthread_mutex_unlock(&m3->cache_lock);
        }
    }
    if (m3 && evicted > 0u) {
        pthread_mutex_lock(&m3->cache_lock);
        m3->stats.bo_cache_evictions += evicted;
        pthread_mutex_unlock(&m3->cache_lock);
    }
    return first;
}

static uint32_t pop_oldest_cache_entry_locked(nmv2_transport_m3_t *m3,
                                              nmv2_bo_cache_entry_t *out_victim) {
    int32_t best_cls = -1;
    int32_t best_idx = -1;
    uint64_t oldest_ts = UINT64_MAX;
    for (uint32_t c = 0u; c < NMV2_BO_CACHE_BUCKETS; c++) {
        for (uint32_t i = 0u; i < NMV2_BO_CACHE_BUCKET_CAP; i++) {
            if (m3->buckets[c][i].occupied && !m3->buckets[c][i].evicting && m3->buckets[c][i].last_used_ns <= oldest_ts) {
                oldest_ts = m3->buckets[c][i].last_used_ns;
                best_cls = (int32_t)c;
                best_idx = (int32_t)i;
            }
        }
    }
    if (best_cls < 0) return 0u;
    nmv2_bo_cache_entry_t *e = &m3->buckets[best_cls][best_idx];
    *out_victim = *e;
    memset(e, 0, sizeof(*e));
    if (m3->cached_count > 0u) m3->cached_count--;
    if (m3->cached_bytes >= out_victim->bo.size) {
        m3->cached_bytes -= out_victim->bo.size;
    } else {
        m3->cached_bytes = 0u;
    }
    m3->stats.bo_cached_count = m3->cached_count;
    m3->stats.bo_cached_bytes = m3->cached_bytes;
    return 1u;
}

/* Returns 0 on insert (victims[] holds evicted entries, count via out_vcount) or
 * -1 when the insert is refused (no counts mutated; popped victims remain in victims[]). */
static int32_t cache_insert_or_collect_locked(nmv2_transport_m3_t *m3,
                                               const nmv2_bo_cache_entry_t *in_entry,
                                               nmv2_bo_cache_entry_t *victims,
                                               uint32_t victim_cap,
                                               uint32_t *out_vcount) {
    uint32_t vcount = 0u;
    uint64_t sz = in_entry->bo.size;
    uint64_t max_bytes = 0u, max_bo = 0u;
    uint32_t max_entries = 0u;
    nmv2_bo_cache_budget(m3->ws_process != 0u, &max_bytes, &max_entries, &max_bo);
    if (sz > max_bo) {
        if (vcount < victim_cap) victims[vcount++] = *in_entry;
        *out_vcount = vcount;
        return 0;
    }
    uint32_t cls = bo_size_class(sz);
    while ((m3->cached_count >= max_entries ||
            m3->cached_bytes + sz > max_bytes) &&
           vcount < victim_cap) {
        if (!pop_oldest_cache_entry_locked(m3, &victims[vcount])) {
            break;
        }
        vcount++;
    }

    int32_t free_slot = -1;
    int32_t oldest_slot = -1; /* invalid until a non-evicting occupied slot is seen */
    uint64_t oldest_ts = UINT64_MAX;
    for (uint32_t i = 0u; i < NMV2_BO_CACHE_BUCKET_CAP; i++) {
        if (!m3->buckets[cls][i].occupied) {
            free_slot = (int32_t)i;
            break;
        }
        if (m3->buckets[cls][i].evicting) continue;
        if (m3->buckets[cls][i].last_used_ns < oldest_ts) {
            oldest_ts = m3->buckets[cls][i].last_used_ns;
            oldest_slot = (int32_t)i;
        }
    }
    if (free_slot < 0) {
        if (oldest_slot < 0) {
            /* Fully claimed bucket: do not touch slot 0 or an evicting entry. List the
             * new (already retired) entry itself as a victim, or refuse the insert. */
            if (vcount < victim_cap) {
                victims[vcount++] = *in_entry;
                *out_vcount = vcount;
                return 0;
            }
            *out_vcount = vcount; /* popped victims remain in victims[] for the caller */
            return -1;
        }
        if (vcount >= victim_cap) { *out_vcount = vcount; return -1; } /* no mutation: counts stay paired */
        victims[vcount++] = m3->buckets[cls][oldest_slot];
        if (m3->cached_count > 0u) m3->cached_count--;
        uint64_t evsz = m3->buckets[cls][oldest_slot].bo.size;
        m3->cached_bytes = (m3->cached_bytes >= evsz) ? (m3->cached_bytes - evsz) : 0u;
        free_slot = oldest_slot;
    }

    m3->buckets[cls][free_slot] = *in_entry;
    m3->buckets[cls][free_slot].occupied = true;
    m3->cached_count++;
    m3->cached_bytes += sz;
    m3->stats.bo_cached_count = m3->cached_count;
    m3->stats.bo_cached_bytes = m3->cached_bytes;
    *out_vcount = vcount;
    return 0;
}

static bool probe_fence_nonblocking(nmv2_transport_t *t, uint64_t fence) {
    if (fence == 0u) return true;
    int p = m3_fence_page_poll(t, fence, NULL, NULL);
    if (p == 1) return true;
    if (p == 0) return false;
    NativeAdrenoAbiWaitFence req = { .fence = fence, .timeout_ns = 0u };
    nmv2_status_t st = nmv2_transport_raw_call(t, NativeAdrenoMethodWaitFence,
                                               &req, sizeof(req), NULL, 0u);
    return (st == NMV2_OK);
}

static void reap_pending_async_bos(nmv2_transport_t *t, bool force_drain) {
    nmv2_transport_m3_t *m3 = t ? __atomic_load_n(&t->m3, __ATOMIC_ACQUIRE) : NULL;
    if (!m3) return;

    /* Overflow drain: hold one earmarked token through pop -> free/reinsert, so a
     * concurrent push cannot steal the reinsertion slot. Re-reserved per entry. */
    pthread_mutex_lock(&m3->cache_lock);
    uint32_t overflow_drain = m3->overflow_count;
    pthread_mutex_unlock(&m3->cache_lock);

    for (uint32_t d = 0u; d < overflow_drain; d++) {
        nmv2_bo_cache_entry_t ent;
        pthread_mutex_lock(&m3->cache_lock);
        if (!overflow_reserve_locked(m3, 1u)) {
            pthread_mutex_unlock(&m3->cache_lock);
            break; /* retryable: this entry was not removed */
        }
        if (m3->overflow_count == 0u) {
            overflow_release_locked(m3, 1u); /* token unused: nothing to drain */
            pthread_mutex_unlock(&m3->cache_lock); break;
        }
        ent = m3->overflow[0];
        if (m3->overflow_count > 1u)
            memmove(&m3->overflow[0], &m3->overflow[1],
                    (size_t)(m3->overflow_count - 1u) * sizeof(*m3->overflow));
        m3->overflow_count--; /* token stays held until reinsertion or evict handoff */
        pthread_mutex_unlock(&m3->cache_lock);
        if (force_drain || probe_fence_nonblocking(t, ent.retire_fence)) {
            /* Transfer the held token to evict: it consumes/releases exactly one
             * reservation. Releasing first would strand ent if evict's reservation failed. */
            (void)evict_victims_unlocked(t, &ent, 1u, true);
        } else {
            pthread_mutex_lock(&m3->cache_lock);
            if (m3->pending_count < NMV2_BO_PENDING_MAX) {
                m3->pending[m3->pending_count++] = ent;
                overflow_release_locked(m3, 1u);
            } else if (!overflow_push_locked(m3, &ent, true)) {
                /* Token still held but push refused (defensive): restore at front. */
                if (m3->overflow_count < m3->overflow_cap) {
                    memmove(&m3->overflow[1], &m3->overflow[0],
                            (size_t)m3->overflow_count * sizeof(*m3->overflow));
                    m3->overflow[0] = ent;
                    m3->overflow_count++;
                }
                overflow_release_locked(m3, 1u);
            }
            pthread_mutex_unlock(&m3->cache_lock);
        }
    }

    /* Pending phase: snapshot, probe, then free-then-commit per entry. Each entry is
     * claimed (claimed=true) under cache_lock before the free outside the lock, so a
     * concurrent reaper skips it; identity is handle+fence+claimed (fences are shared). */
    uint64_t probe_fences[NMV2_BO_PENDING_MAX];
    uint64_t probe_handles[NMV2_BO_PENDING_MAX];
    bool probe_ready[NMV2_BO_PENDING_MAX];
    uint32_t n_pending = 0u;
    pthread_mutex_lock(&m3->cache_lock);
    n_pending = m3->pending_count;
    for (uint32_t i = 0u; i < n_pending; i++) {
        probe_fences[i] = m3->pending[i].retire_fence;
        probe_handles[i] = m3->pending[i].bo.handle;
        probe_ready[i] = force_drain;
    }
    pthread_mutex_unlock(&m3->cache_lock);
    if (n_pending == 0u) return;
    if (!force_drain) {
        for (uint32_t i = 0u; i < n_pending; i++)
            probe_ready[i] = probe_fence_nonblocking(t, probe_fences[i]);
    }

    uint64_t now = m3_now_ns();
    for (uint32_t i = 0u; i < n_pending; i++) {
        nmv2_bo_cache_entry_t ent;
        pthread_mutex_lock(&m3->cache_lock);
        uint32_t at = NMV2_BO_PENDING_MAX;
        for (uint32_t j = 0u; j < m3->pending_count; j++) {
            if (m3->pending[j].bo.handle == probe_handles[i] && !m3->pending[j].claimed &&
                m3->pending[j].retire_fence == probe_fences[i]) { at = j; break; }
        }
        if (at >= m3->pending_count) { pthread_mutex_unlock(&m3->cache_lock); continue; }
        m3->pending[at].claimed = true;
        ent = m3->pending[at];
        pthread_mutex_unlock(&m3->cache_lock);
        bool retired = force_drain || probe_ready[i];
        if (!retired) {
            pthread_mutex_lock(&m3->cache_lock);
            for (uint32_t j = 0u; j < m3->pending_count; j++) {
                if (m3->pending[j].claimed && m3->pending[j].bo.handle == ent.bo.handle &&
                    m3->pending[j].retire_fence == probe_fences[i]) {
                    m3->pending[j].claimed = false;
                    m3->pending[j].last_alloc_ns = now;
                    m3->pending[j].last_used_ns = now;
                    break;
                }
            }
            pthread_mutex_unlock(&m3->cache_lock);
            continue;
        }
        if (force_drain || (ent.bo.flags & NMV2_BO_FLAG_IMPORTED) != 0u ||
            ent.bo.size == 0u || (ent.bo.size & 4095u) != 0u) {
            nmv2_bo_t bo = ent.bo;
            if (direct_bo_free_unlocked(t, &bo) == NMV2_OK) {
                pthread_mutex_lock(&m3->cache_lock);
                for (uint32_t j = 0u; j < m3->pending_count; j++) {
                    if (m3->pending[j].claimed && m3->pending[j].bo.handle == ent.bo.handle &&
                        m3->pending[j].retire_fence == probe_fences[i]) {
                        memmove(&m3->pending[j], &m3->pending[j + 1],
                                (size_t)(m3->pending_count - j - 1u) * sizeof(*m3->pending));
                        m3->pending_count--;
                        break;
                    }
                }
                if (!force_drain) m3->stats.bo_async_retired++;
                pthread_mutex_unlock(&m3->cache_lock);
            } else {
                /* Failed free: write back unmap state so reuse never sees a stale cpu_ptr. */
                pthread_mutex_lock(&m3->cache_lock);
                for (uint32_t j = 0u; j < m3->pending_count; j++) {
                    if (m3->pending[j].claimed && m3->pending[j].bo.handle == ent.bo.handle &&
                        m3->pending[j].retire_fence == probe_fences[i]) {
                        m3->pending[j].claimed = false;
                        if (bo.cpu_ptr == NULL) {
                            m3->pending[j].bo.cpu_ptr = NULL;
                            m3->pending[j].bo.cpu_map_token = 0u;
                        }
                        break;
                    }
                }
                pthread_mutex_unlock(&m3->cache_lock);
            }
        } else {
            nmv2_bo_cache_entry_t victims[NMV2_BO_PENDING_MAX + NMV2_BO_CACHE_WS_MAX_ENTRIES];
            uint32_t vcount = 0u;
            ent.retire_fence = 0u;
            ent.claimed = false;
            ent.last_used_ns = now;
            pthread_mutex_lock(&m3->cache_lock);
            /* Reserve requeue room for the worst-case victim batch BEFORE mutating
             * cache/pending; on failure the claimed entry stays pending (retryable). */
            if (!overflow_reserve_locked(m3, (uint32_t)(sizeof(victims) / sizeof(victims[0])))) {
                for (uint32_t j = 0u; j < m3->pending_count; j++) {
                    if (m3->pending[j].claimed && m3->pending[j].bo.handle == ent.bo.handle) {
                        m3->pending[j].claimed = false;
                        break;
                    }
                }
                pthread_mutex_unlock(&m3->cache_lock);
                continue;
            }
            int32_t ins = cache_insert_or_collect_locked(m3, &ent, victims,
                (uint32_t)(sizeof(victims) / sizeof(victims[0])), &vcount);
            if (ins != 0) {
                /* Insert refused: popped victims are already in victims[]; evict them,
                 * then unclaim and leave the entry pending (retryable). */
                overflow_release_locked(m3, (uint32_t)(sizeof(victims) / sizeof(victims[0])) - vcount);
                for (uint32_t j = 0u; j < m3->pending_count; j++) {
                    if (m3->pending[j].claimed && m3->pending[j].bo.handle == probe_handles[i] &&
                        m3->pending[j].retire_fence == probe_fences[i]) {
                        m3->pending[j].claimed = false;
                        break;
                    }
                }
                pthread_mutex_unlock(&m3->cache_lock);
                (void)evict_victims_unlocked(t, victims, vcount, true);
                continue;
            }
            overflow_release_locked(m3, (uint32_t)(sizeof(victims) / sizeof(victims[0])) - vcount);
            for (uint32_t j = 0u; j < m3->pending_count; j++) {
                if (m3->pending[j].claimed && m3->pending[j].bo.handle == ent.bo.handle &&
                    m3->pending[j].retire_fence == probe_fences[i]) {
                    memmove(&m3->pending[j], &m3->pending[j + 1],
                            (size_t)(m3->pending_count - j - 1u) * sizeof(*m3->pending));
                    m3->pending_count--;
                    break;
                }
            }
            m3->stats.bo_async_retired++;
            pthread_mutex_unlock(&m3->cache_lock);
            (void)evict_victims_unlocked(t, victims, vcount, true);
        }
    }
}

/* -------------------------------------------------------------------------- */
/* Common IOVA Coalescing Allocator ([va_start, va_start + va_size))          */
/* -------------------------------------------------------------------------- */

static uint64_t align_up_u64(uint64_t val, uint64_t align) {
    uint64_t mask = align - 1u;
    if (val > UINT64_MAX - mask) return 0u;
    return (val + mask) & ~mask;
}

static bool is_power_of_two_u64(uint64_t v) {
    return v != 0u && (v & (v - 1u)) == 0u;
}

void nmv2_iova_allocator_init(nmv2_iova_allocator_t *a, uint64_t va_start, uint64_t va_size) {
    if (!a) return;
    memset(a, 0, sizeof(*a));
    uint64_t s = align_up_u64(va_start, 4096u);
    if (s == 0u) s = 4096u; /* guard null page */
    uint64_t end = (va_size > UINT64_MAX - va_start) ? UINT64_MAX : (va_start + va_size);
    end &= ~UINT64_C(4095);
    if (end <= s) {
        a->va_start = 0u;
        a->va_end = 0u;
        a->free_count = 0u;
        return;
    }
    a->va_start = s;
    a->va_end = end;
    a->free_ranges[0].start = s;
    a->free_ranges[0].size = end - s;
    a->free_count = 1u;
}

nmv2_status_t nmv2_iova_alloc(nmv2_transport_t *t, uint64_t size, uint64_t align, uint64_t *out_iova) {
    if (!t || !out_iova || size == 0u) {
        return NMV2_ERR_INVALID_ARG;
    }
    if (align < 4096u) align = 4096u;
    if (!is_power_of_two_u64(align)) {
        return NMV2_ERR_INVALID_ARG;
    }
    uint64_t req_size = align_up_u64(size, 4096u);
    if (req_size == 0u) {
        return NMV2_ERR_INVALID_ARG;
    }

    nmv2_iova_allocator_t *a = &t->iova_alloc;
    nmv2_status_t st = NMV2_ERR_OOM;
    nmv2_transport_m3_t *m3 = ensure_m3(t);
    if (!m3) return NMV2_ERR_OOM;
    pthread_mutex_lock(&m3->iova_lock);
    for (uint32_t i = 0; i < a->free_count; i++) {
        uint64_t r_start = a->free_ranges[i].start;
        uint64_t r_end = r_start + a->free_ranges[i].size;
        uint64_t aligned = align_up_u64(r_start, align);
        if (aligned == 0u || aligned > r_end || (r_end - aligned) < req_size) {
            continue;
        }
        /* Adreno Gen8 CP/SP 32-bit offset rollover guard: prevent any <= 4 GiB BO
         * from straddling a 2^32 boundary inside multi-4G client windows (512 GiB VA). */
        if (req_size <= (UINT64_C(1) << 32) &&
            (aligned >> 32) != ((aligned + req_size - 1u) >> 32)) {
            uint64_t next_4g = (aligned | UINT64_C(0xFFFFFFFF)) + 1u;
            if (next_4g == 0u) {
                continue;
            }
            aligned = align_up_u64(next_4g, align);
            if (aligned == 0u || aligned > r_end || (r_end - aligned) < req_size) {
                continue;
            }
        }
        uint64_t head = aligned - r_start;
        uint64_t tail = r_end - (aligned + req_size);

        if (head == 0u && tail == 0u) {
            for (uint32_t j = i; j + 1u < a->free_count; j++) {
                a->free_ranges[j] = a->free_ranges[j + 1u];
            }
            a->free_count--;
        } else if (head == 0u) {
            a->free_ranges[i].start = aligned + req_size;
            a->free_ranges[i].size = tail;
        } else if (tail == 0u) {
            a->free_ranges[i].size = head;
        } else {
            if (a->free_count >= NMV2_IOVA_MAX_RANGES) {
                st = NMV2_ERR_CAPACITY;
                break;
            }
            for (uint32_t j = a->free_count; j > i + 1u; j--) {
                a->free_ranges[j] = a->free_ranges[j - 1u];
            }
            a->free_ranges[i].size = head;
            a->free_ranges[i + 1u].start = aligned + req_size;
            a->free_ranges[i + 1u].size = tail;
            a->free_count++;
        }

        *out_iova = aligned;
        st = NMV2_OK;
        break;
    }
    pthread_mutex_unlock(&m3->iova_lock);
    return st;
}

nmv2_status_t nmv2_iova_free(nmv2_transport_t *t, uint64_t iova, uint64_t size) {
    if (!t || size == 0u || (iova & 4095u) != 0u) {
        return NMV2_ERR_INVALID_ARG;
    }
    uint64_t req_size = align_up_u64(size, 4096u);
    if (req_size == 0u || req_size > UINT64_MAX - iova) {
        return NMV2_ERR_INVALID_ARG;
    }
    nmv2_iova_allocator_t *a = &t->iova_alloc;
    nmv2_transport_m3_t *m3 = ensure_m3(t);
    if (!m3) return NMV2_ERR_OOM;
    pthread_mutex_lock(&m3->iova_lock);
    nmv2_status_t st = NMV2_OK;
    if (iova < a->va_start || iova + req_size > a->va_end) {
        st = NMV2_ERR_INVALID_ARG;
        goto out_unlock;
    }

    uint32_t ins = 0u;
    while (ins < a->free_count && a->free_ranges[ins].start < iova) {
        ins++;
    }
    if (ins > 0u && a->free_ranges[ins - 1u].start + a->free_ranges[ins - 1u].size > iova) {
        st = NMV2_ERR_INVALID_ARG; /* Double free / overlap */
        goto out_unlock;
    }
    if (ins < a->free_count && iova + req_size > a->free_ranges[ins].start) {
        st = NMV2_ERR_INVALID_ARG;
        goto out_unlock;
    }

    bool merge_prev = (ins > 0u &&
                       a->free_ranges[ins - 1u].start + a->free_ranges[ins - 1u].size == iova);
    bool merge_next = (ins < a->free_count && iova + req_size == a->free_ranges[ins].start);

    if (merge_prev && merge_next) {
        a->free_ranges[ins - 1u].size += req_size + a->free_ranges[ins].size;
        for (uint32_t j = ins; j + 1u < a->free_count; j++) {
            a->free_ranges[j] = a->free_ranges[j + 1u];
        }
        a->free_count--;
    } else if (merge_prev) {
        a->free_ranges[ins - 1u].size += req_size;
    } else if (merge_next) {
        a->free_ranges[ins].start = iova;
        a->free_ranges[ins].size += req_size;
    } else {
        if (a->free_count >= NMV2_IOVA_MAX_RANGES) {
            st = NMV2_ERR_CAPACITY;
            goto out_unlock;
        }
        for (uint32_t j = a->free_count; j > ins; j--) {
            a->free_ranges[j] = a->free_ranges[j - 1u];
        }
        a->free_ranges[ins].start = iova;
        a->free_ranges[ins].size = req_size;
        a->free_count++;
    }

out_unlock:
    pthread_mutex_unlock(&m3->iova_lock);
    return st;
}

/* -------------------------------------------------------------------------- */
/* Common High-Level Transport Methods (shared by IOKit and Mock)             */
/* -------------------------------------------------------------------------- */

/* Retryable close: on timeout or unretired BOs the transport, queue, M3 state and BO records
 * stay live in CLOSING state; only a fully drained close destroys them. */
nmv2_status_t nmv2_transport_close_ex(nmv2_transport_t *transport, uint64_t timeout_ns) {
    if (!transport) return NMV2_ERR_INVALID_ARG;
    nmv2_transport_m3_t *m3 = __atomic_load_n(&transport->m3, __ATOMIC_ACQUIRE);
    if (!m3) {
        if (transport->default_queue != 0u && transport->ops && transport->ops->raw_call) {
            (void)nmv2_transport_close_queue(transport, transport->default_queue);
        }
        if (transport->ops && transport->ops->destroy) {
            transport->ops->destroy(transport);
        } else {
            free(transport);
        }
        return NMV2_OK;
    }
    uint64_t last_fence = 0u;
    pthread_mutex_lock(&m3->cache_lock);
    m3->closing = true;
    /* Latest effective watermark: merge transport watermark with pending/overflow fences
     * (FFI raw submits do not publish the transport watermark). */
    last_fence = m3->last_submitted_fence;
    for (uint32_t i = 0u; i < m3->pending_count; i++)
        last_fence = fence_max(last_fence, m3->pending[i].retire_fence);
    for (uint32_t i = 0u; i < m3->overflow_count; i++)
        last_fence = fence_max(last_fence, m3->overflow[i].retire_fence);
    pthread_mutex_unlock(&m3->cache_lock);

    if (last_fence != 0u && transport->ops && transport->ops->raw_call) {
        if (nmv2_transport_wait_fence(transport, last_fence, timeout_ns) != NMV2_OK) {
            return NMV2_ERR_TIMEOUT;
        }
    }
    /* Drain transport-owned cached BOs before the final empty check (never TIMEOUT on
     * cached_count before trim has run). */
    reap_pending_async_bos(transport, false);
    nmv2_transport_trim_bo_cache(transport, 0u);
    reap_pending_async_bos(transport, false);
    pthread_mutex_lock(&m3->cache_lock);
    bool drained = m3->pending_count == 0u && m3->overflow_count == 0u &&
                   m3->cached_count == 0u && m3->overflow_reserved == 0u;
    for (uint32_t i = 0u; i < m3->pending_count; i++)
        if (m3->pending[i].claimed) drained = false;
    for (uint32_t c = 0u; c < NMV2_BO_CACHE_BUCKETS && drained; c++)
        for (uint32_t i = 0u; i < NMV2_BO_CACHE_BUCKET_CAP; i++)
            if (m3->buckets[c][i].evicting) drained = false;
    pthread_mutex_unlock(&m3->cache_lock);
    if (!drained) return NMV2_ERR_TIMEOUT;
    if (transport->default_queue != 0u && transport->ops && transport->ops->raw_call) {
        (void)nmv2_transport_close_queue(transport, transport->default_queue);
        transport->default_queue = 0u;
    }
    __atomic_store_n(&transport->m3, NULL, __ATOMIC_RELEASE);
    free(m3->overflow);
    pthread_mutex_destroy(&m3->cache_lock);
    pthread_mutex_destroy(&m3->iova_lock);
    free(m3);
    if (transport->ops && transport->ops->destroy) {
        transport->ops->destroy(transport);
    } else {
        free(transport);
    }
    return NMV2_OK;
}

void nmv2_transport_close(nmv2_transport_t *transport) {
    (void)nmv2_transport_close_ex(transport, UINT64_C(2000000000));
}

/* Backend dispatch without the closing gate. Callers holding cache_lock (nmv2_transport_submit,
 * which already checked closing under that lock) must use this; public raw_call keeps the gate. */
static nmv2_status_t raw_call_unlocked(nmv2_transport_t *t,
                                      uint32_t method,
                                      const void *in_buf,
                                      size_t in_size,
                                      void *out_buf,
                                      size_t out_size) {
    if (!t || !t->ops || !t->ops->raw_call) {
        return NMV2_ERR_INVALID_ARG;
    }
    return t->ops->raw_call(t, method, in_buf, in_size, out_buf, out_size);
}

/* Transport-level effective fence for a handle: its fence_tags entry if present, else the
 * conservative last_submitted_fence. Also reports m3->closing. Declared by the FFI bridge. */
nmv2_status_t nmv2_transport_handle_fence(nmv2_transport_t *t, uint64_t handle,
                                          uint64_t *out_fence, bool *out_closing) {
    if (!t || !out_fence || !out_closing || handle == 0u) return NMV2_ERR_INVALID_ARG;
    nmv2_transport_m3_t *m3 = ensure_m3(t);
    if (!m3) return NMV2_ERR_OOM;
    pthread_mutex_lock(&m3->cache_lock);
    uint64_t fence = m3->last_submitted_fence;
    for (uint32_t i = 0u; i < NMV2_BO_ACTIVE_FENCE_SLOTS; i++) {
        if (m3->fence_tags[i].in_use && m3->fence_tags[i].handle == handle) {
            fence = fence_max(m3->fence_tags[i].fence, fence);
            break;
        }
    }
    *out_fence = fence;
    *out_closing = m3->closing;
    pthread_mutex_unlock(&m3->cache_lock);
    return NMV2_OK;
}

/* Clear a handle's fence tag and count a synchronous free (used by the FFI raw-BoFree path). */
void nmv2_transport_clear_fence_tag(nmv2_transport_t *t, uint64_t handle) {
    if (!t || handle == 0u) return;
    nmv2_transport_m3_t *m3 = __atomic_load_n(&t->m3, __ATOMIC_ACQUIRE);
    if (!m3) return;
    pthread_mutex_lock(&m3->cache_lock);
    for (uint32_t i = 0u; i < NMV2_BO_ACTIVE_FENCE_SLOTS; i++) {
        if (m3->fence_tags[i].in_use && m3->fence_tags[i].handle == handle) {
            m3->fence_tags[i].in_use = false;
            m3->fence_tags[i].handle = 0u;
            m3->fence_tags[i].fence = 0u;
            break;
        }
    }
    m3->stats.bo_free_count++;
    pthread_mutex_unlock(&m3->cache_lock);
}

nmv2_status_t nmv2_transport_raw_call(nmv2_transport_t *t,
                                      uint32_t method,
                                      const void *in_buf,
                                      size_t in_size,
                                      void *out_buf,
                                      size_t out_size) {
    if (method == NativeAdrenoMethodSubmit) {
        /* Serialize check + dispatch under cache_lock: close cannot latch closing and pass
         * the gate until an already-started direct/FFI submit finishes. nmv2_transport_submit
         * does not use this path; it holds cache_lock and calls raw_call_unlocked directly. */
        nmv2_transport_m3_t *m3 = ensure_m3(t);
        if (!m3) return NMV2_ERR_OOM;
        pthread_mutex_lock(&m3->cache_lock);
        if (m3->closing) {
            pthread_mutex_unlock(&m3->cache_lock);
            return NMV2_ERR_NOT_READY;
        }
        nmv2_status_t st = raw_call_unlocked(t, method, in_buf, in_size, out_buf, out_size);
        if (st == NMV2_OK && in_buf && in_size >= sizeof(NativeAdrenoAbiSubmit) &&
            out_buf && out_size >= sizeof(NativeAdrenoAbiSubmitReply)) {
            /* Publish like nmv2_transport_submit: watermark + stream tags under cache_lock.
             * An OK reply with an invalid fence is a transport error, never unpublished. */
            const NativeAdrenoAbiSubmit *sub = (const NativeAdrenoAbiSubmit *)in_buf;
            const NativeAdrenoAbiSubmitReply *rep = (const NativeAdrenoAbiSubmitReply *)out_buf;
            if (rep->fence == 0u || rep->fence > 0xFFFFFFFFULL) {
                pthread_mutex_unlock(&m3->cache_lock);
                return NMV2_ERR_TRANSPORT;
            }
            m3->last_submitted_fence = fence_max(rep->fence, m3->last_submitted_fence);
            for (uint32_t i = 0u; i < sub->buffer_count && i < NativeAdrenoAbiMaxBuffers; i++)
                record_fence_tag_locked(m3, sub->buffers[i].handle, rep->fence);
        }
        pthread_mutex_unlock(&m3->cache_lock);
        return st;
    }
    return raw_call_unlocked(t, method, in_buf, in_size, out_buf, out_size);
}

nmv2_status_t nmv2_transport_query(nmv2_transport_t *t, NativeAdrenoAbiParams *out_params) {
    NativeAdrenoAbiParams params;
    memset(&params, 0, sizeof(params));
    nmv2_status_t st = nmv2_transport_raw_call(t, NativeAdrenoMethodQuery,
                                               NULL, 0u, &params, sizeof(params));
    if (st != NMV2_OK) return st;

    if (params.abi_version != NativeAdrenoAbiVersion ||
        params.max_bo_bytes == 0u ||
        (params.flags & NativeAdrenoParamsOwnedCoherent) != 0u) {
        return NMV2_ERR_UNSUPPORTED;
    }
    if (out_params) *out_params = params;
    return NMV2_OK;
}

static bool a830_device_chip_id_ok(uint32_t chip_id) {
    uint64_t chip_id64 = (uint64_t)chip_id;
    return chip_id64 == NMV2_A830_CHIP_ID ||
           chip_id64 == NMV2_A830_CHIP_ID_ALT ||
           chip_id == (uint32_t)(NMV2_A830_CHIP_ID_ALT & UINT64_C(0xFFFFFFFF));
}

nmv2_status_t nmv2_transport_get_device_info(nmv2_transport_t *t, NativeAdrenoAbiDeviceInfo *out_info) {
    NativeAdrenoAbiDeviceInfo info;
    memset(&info, 0, sizeof(info));
    nmv2_status_t st = nmv2_transport_raw_call(t, NativeAdrenoMethodGetDeviceInfo,
                                               NULL, 0u, &info, sizeof(info));
    if (st != NMV2_OK) return st;

    if (!a830_device_chip_id_ok(info.chip_id) || info.va_size == 0u) {
        return NMV2_ERR_UNSUPPORTED;
    }
    if (out_info) *out_info = info;
    return NMV2_OK;
}

nmv2_status_t nmv2_transport_create_queue(nmv2_transport_t *t, uint64_t *out_queue) {
    if (!out_queue) return NMV2_ERR_INVALID_ARG;
    NativeAdrenoAbiQueue req = { .queue = 0u };
    NativeAdrenoAbiQueueReply rep = { .queue = 0u };
    nmv2_status_t st = nmv2_transport_raw_call(t, NativeAdrenoMethodCreateQueue,
                                               &req, sizeof(req), &rep, sizeof(rep));
    if (st != NMV2_OK) return st;
    if (rep.queue == 0u) return NMV2_ERR_TRANSPORT;
    *out_queue = rep.queue;
    return NMV2_OK;
}

nmv2_status_t nmv2_transport_close_queue(nmv2_transport_t *t, uint64_t queue) {
    if (queue == 0u) return NMV2_ERR_INVALID_ARG;
    NativeAdrenoAbiQueue req = { .queue = queue };
    return nmv2_transport_raw_call(t, NativeAdrenoMethodCloseQueue,
                                   &req, sizeof(req), NULL, 0u);
}

nmv2_status_t nmv2_transport_bo_map(nmv2_transport_t *t, nmv2_bo_t *bo, uint64_t iova, bool read_only) {
    if (!t || !bo || bo->handle == 0u || iova == 0u || (iova & 4095u) != 0u) {
        return NMV2_ERR_INVALID_ARG;
    }
    NativeAdrenoAbiBoMap req = {
        .handle = bo->handle,
        .iova = iova,
        .permissions = read_only ? 1u : 3u,
        .writeback = 0u,
        .shareability = 3u,
        .reserved = 0u
    };
    NativeAdrenoAbiBoMapReply rep = { .iova = 0u };
    nmv2_status_t st = nmv2_transport_raw_call(t, NativeAdrenoMethodBoMap,
                                               &req, sizeof(req), &rep, sizeof(rep));
    if (st != NMV2_OK) return st;
    if (rep.iova != iova) return NMV2_ERR_TRANSPORT;
    bo->iova = rep.iova;
    return NMV2_OK;
}

nmv2_status_t nmv2_transport_bo_cpu_map(nmv2_transport_t *t, nmv2_bo_t *bo) {
    if (!t || !bo || bo->handle == 0u || (bo->flags & NMV2_BO_FLAG_IMPORTED) != 0u ||
        (bo->flags & NMV2_BO_FLAG_GPU_PRIVATE) != 0u) {
        return NMV2_ERR_INVALID_ARG;
    }
    if (bo->cpu_ptr != NULL) {
        return NMV2_OK;
    }
    NativeAdrenoAbiBoCpuMap req = { .handle = bo->handle };
    NativeAdrenoAbiBoCpuMapReply rep = { 0u, 0u, 0u };
    nmv2_status_t st = nmv2_transport_raw_call(t, NativeAdrenoMethodBoCpuMap,
                                               &req, sizeof(req), &rep, sizeof(rep));
    if (st != NMV2_OK) return st;

    void *ptr = NULL;
    st = t->ops->cpu_map_region(t, bo->handle, rep.token, rep.bytes, &ptr);
    if (st != NMV2_OK) {
        NativeAdrenoAbiBoCpuUnmap ureq = { .handle = bo->handle, .token = rep.token, .reserved = 0u };
        (void)nmv2_transport_raw_call(t, NativeAdrenoMethodBoCpuUnmap, &ureq, sizeof(ureq), NULL, 0u);
        return st;
    }
    bo->cpu_ptr = ptr;
    bo->cpu_map_token = rep.token;
    return NMV2_OK;
}

nmv2_status_t nmv2_transport_bo_cpu_unmap(nmv2_transport_t *t, nmv2_bo_t *bo) {
    if (!t || !bo || bo->handle == 0u || (bo->flags & NMV2_BO_FLAG_IMPORTED) != 0u) {
        return NMV2_ERR_INVALID_ARG;
    }
    if (!bo->cpu_ptr) {
        return NMV2_OK;
    }
    if (t->ops->cpu_unmap_region) {
        t->ops->cpu_unmap_region(t, bo->handle, bo->cpu_map_token, bo->cpu_ptr, bo->size);
    }
    NativeAdrenoAbiBoCpuUnmap ureq = {
        .handle = bo->handle,
        .token = bo->cpu_map_token,
        .reserved = 0u
    };
    nmv2_status_t st = nmv2_transport_raw_call(t, NativeAdrenoMethodBoCpuUnmap,
                                               &ureq, sizeof(ureq), NULL, 0u);
    bo->cpu_ptr = NULL;
    bo->cpu_map_token = 0u;
    return st;
}

nmv2_status_t nmv2_transport_bo_alloc(nmv2_transport_t *t,
                                      uint64_t size_bytes,
                                      uint32_t flags,
                                      nmv2_bo_t *out_bo) {
    if (!t || !out_bo || size_bytes == 0u) {
        return NMV2_ERR_INVALID_ARG;
    }
    uint64_t aligned = align_up_u64(size_bytes, 4096u);
    if (aligned == 0u || aligned > t->params.max_bo_bytes) {
        return NMV2_ERR_INVALID_ARG;
    }

    bool gpu_priv = ((flags & NMV2_BO_FLAG_GPU_PRIVATE) != 0u);
    bool contig_flag = (!gpu_priv && ((flags & NMV2_BO_FLAG_CONTIGUOUS) != 0u));
    bool read_only = ((flags & NMV2_BO_FLAG_GPU_READ) != 0u) && ((flags & NMV2_BO_FLAG_GPU_WRITE) == 0u);
    bool want_mapping = (!gpu_priv &&
                         ((flags & (NMV2_BO_FLAG_CPU_READ | NMV2_BO_FLAG_CPU_WRITE |
                                    NMV2_BO_FLAG_CMDSTREAM | NMV2_BO_FLAG_SHADER)) != 0u));

    nmv2_transport_m3_t *m3 = ensure_m3(t);
    if (!m3) return NMV2_ERR_OOM;
    {
        pthread_mutex_lock(&m3->cache_lock);
        bool closing = m3->closing;
        pthread_mutex_unlock(&m3->cache_lock);
        if (closing) return NMV2_ERR_NOT_READY;
    }
    if (m3) {
        reap_pending_async_bos(t, false);

        uint32_t cls = bo_size_class(aligned);
        bool hit = false;
        nmv2_bo_cache_entry_t reused;
        memset(&reused, 0, sizeof(reused));

        pthread_mutex_lock(&m3->cache_lock);
        m3->stats.bo_alloc_count++;
        int32_t match_idx = -1;
        for (int pass = 0; pass < 2 && match_idx < 0; pass++) {
            for (uint32_t i = 0u; i < NMV2_BO_CACHE_BUCKET_CAP; i++) {
                nmv2_bo_cache_entry_t *e = &m3->buckets[cls][i];
                if (!e->occupied || e->retire_fence != 0u || e->evicting) continue; /* never reuse an unretired or claimed victim */
                if (e->bo.size != aligned || e->gpu_private != gpu_priv ||
                    e->contig != contig_flag || e->read_only != read_only) {
                    continue;
                }
                if (pass == 0 && e->want_mapping != want_mapping) {
                    continue;
                }
                match_idx = (int32_t)i;
                break;
            }
        }
        if (match_idx >= 0) {
            reused = m3->buckets[cls][match_idx];
            memset(&m3->buckets[cls][match_idx], 0, sizeof(m3->buckets[cls][match_idx]));
            if (m3->cached_count > 0u) m3->cached_count--;
            m3->cached_bytes = (m3->cached_bytes >= reused.bo.size)
                                   ? (m3->cached_bytes - reused.bo.size)
                                   : 0u;
            m3->stats.bo_cached_count = m3->cached_count;
            m3->stats.bo_cached_bytes = m3->cached_bytes;
            m3->stats.bo_cache_hits++;
            hit = true;
        } else {
            m3->stats.bo_cache_misses++;
        }
        pthread_mutex_unlock(&m3->cache_lock);

        if (hit) {
            reused.bo.flags = flags;
            if (want_mapping && !reused.bo.cpu_ptr) {
                nmv2_status_t mst = nmv2_transport_bo_cpu_map(t, &reused.bo);
                if (mst != NMV2_OK) {
                    (void)direct_bo_free_unlocked(t, &reused.bo);
                    return mst;
                }
            } else if (!want_mapping && reused.bo.cpu_ptr) {
                (void)nmv2_transport_bo_cpu_unmap(t, &reused.bo);
            }
            *out_bo = reused.bo;
            return NMV2_OK;
        }
    }

    uint32_t contig = 0u;
    if (gpu_priv) {
        contig = NativeAdrenoBoAllocGpuPrivate;
    } else if (contig_flag) {
        contig = 1u;
    }

    NativeAdrenoAbiBoAlloc areq = {
        .bytes = aligned,
        .align_log2 = 12u,
        .contiguous = contig
    };
    NativeAdrenoAbiBoAllocReply arep = { .handle = 0u };
    nmv2_status_t st = nmv2_transport_raw_call(t, NativeAdrenoMethodBoAlloc,
                                               &areq, sizeof(areq), &arep, sizeof(arep));
    if (st != NMV2_OK) return st;
    if (arep.handle == 0u) return NMV2_ERR_TRANSPORT;

    uint64_t iova = 0u;
    st = nmv2_iova_alloc(t, aligned, 4096u, &iova);
    if (st != NMV2_OK) {
        NativeAdrenoAbiBoFree freq = { .handle = arep.handle };
        (void)nmv2_transport_raw_call(t, NativeAdrenoMethodBoFree, &freq, sizeof(freq), NULL, 0u);
        return st;
    }

    nmv2_bo_t bo;
    memset(&bo, 0, sizeof(bo));
    bo.handle = arep.handle;
    bo.size = aligned;
    bo.flags = flags;

    st = nmv2_transport_bo_map(t, &bo, iova, read_only);
    if (st != NMV2_OK) {
        (void)nmv2_iova_free(t, iova, aligned);
        NativeAdrenoAbiBoFree freq = { .handle = arep.handle };
        (void)nmv2_transport_raw_call(t, NativeAdrenoMethodBoFree, &freq, sizeof(freq), NULL, 0u);
        return st;
    }

    if (want_mapping) {
        st = nmv2_transport_bo_cpu_map(t, &bo);
        if (st != NMV2_OK) {
            (void)direct_bo_free_unlocked(t, &bo);
            return st;
        }
    }

    *out_bo = bo;
    return NMV2_OK;
}

nmv2_status_t nmv2_transport_bo_import(nmv2_transport_t *t,
                                       void *host_ptr,
                                       uint64_t size_bytes,
                                       uint32_t flags,
                                       nmv2_bo_t *out_bo) {
    if (!t || !host_ptr || !out_bo || size_bytes == 0u) {
        return NMV2_ERR_INVALID_ARG;
    }
    if ((t->params.flags & NativeAdrenoParamsHostImport) == 0u) {
        return NMV2_ERR_UNSUPPORTED;
    }
    {
        nmv2_transport_m3_t *m3 = ensure_m3(t);
        if (!m3) return NMV2_ERR_OOM;
        pthread_mutex_lock(&m3->cache_lock);
        bool closing = m3->closing;
        pthread_mutex_unlock(&m3->cache_lock);
        if (closing) return NMV2_ERR_NOT_READY;
    }
    uintptr_t addr = (uintptr_t)host_ptr;
    if ((addr & 4095u) != 0u || (size_bytes & 4095u) != 0u || size_bytes > t->params.max_bo_bytes) {
        return NMV2_ERR_INVALID_ARG;
    }

    NativeAdrenoAbiBoImport ireq = {
        .address = (uint64_t)addr,
        .bytes = size_bytes
    };
    NativeAdrenoAbiBoAllocReply irep = { .handle = 0u };
    nmv2_status_t st = nmv2_transport_raw_call(t, NativeAdrenoMethodBoImport,
                                               &ireq, sizeof(ireq), &irep, sizeof(irep));
    if (st != NMV2_OK) return st;
    if (irep.handle == 0u) return NMV2_ERR_TRANSPORT;

    uint64_t iova = 0u;
    st = nmv2_iova_alloc(t, size_bytes, 4096u, &iova);
    if (st != NMV2_OK) {
        NativeAdrenoAbiBoFree freq = { .handle = irep.handle };
        (void)nmv2_transport_raw_call(t, NativeAdrenoMethodBoFree, &freq, sizeof(freq), NULL, 0u);
        return st;
    }

    nmv2_bo_t bo;
    memset(&bo, 0, sizeof(bo));
    bo.handle = irep.handle;
    bo.size = size_bytes;
    bo.cpu_ptr = host_ptr;
    bo.flags = flags | NMV2_BO_FLAG_IMPORTED;

    st = nmv2_transport_bo_map(t, &bo, iova, false);
    if (st != NMV2_OK) {
        (void)nmv2_iova_free(t, iova, size_bytes);
        NativeAdrenoAbiBoFree freq = { .handle = irep.handle };
        (void)nmv2_transport_raw_call(t, NativeAdrenoMethodBoFree, &freq, sizeof(freq), NULL, 0u);
        return st;
    }

    *out_bo = bo;
    return NMV2_OK;
}

nmv2_status_t nmv2_transport_bo_free_async(nmv2_transport_t *t,
                                            nmv2_bo_t *bo,
                                            uint64_t last_use_fence) {
    if (!t || !bo || bo->handle == 0u) {
        return NMV2_ERR_INVALID_ARG;
    }
    nmv2_transport_m3_t *m3 = ensure_m3(t);
    if (!m3) {
        /* No retirement state: retain caller ownership and retry; never bypass retirement. */
        return NMV2_ERR_OOM;
    }
    bool is_imported = ((bo->flags & NMV2_BO_FLAG_IMPORTED) != 0u);

    /* One locked snapshot of caller fence, handle tag and conservative latest-submit fallback. */
    uint64_t eff_fence = 0u;
    pthread_mutex_lock(&m3->cache_lock);
    /* Uniform CLOSING contract (L1 Invariants 7-8): reject before touching the tag. */
    if (m3->closing) {
        pthread_mutex_unlock(&m3->cache_lock);
        return NMV2_ERR_NOT_READY;
    }
    uint64_t tagged = 0u;
    for (uint32_t i = 0u; i < NMV2_BO_ACTIVE_FENCE_SLOTS; i++) {
        if (m3->fence_tags[i].in_use && m3->fence_tags[i].handle == bo->handle) {
            tagged = m3->fence_tags[i].fence;
            m3->fence_tags[i].in_use = false;
            m3->fence_tags[i].handle = 0u;
            m3->fence_tags[i].fence = 0u;
            break;
        }
    }
    eff_fence = fence_max(last_use_fence, tagged);
    if (eff_fence == 0u) {
        /* Auxiliary BOs referenced inside a command stream are not in streams[]; guard with latest submit fence */
        eff_fence = m3->last_submitted_fence;
    }
    pthread_mutex_unlock(&m3->cache_lock);

    bool retired = (eff_fence == 0u) ? true : probe_fence_nonblocking(t, eff_fence);
    pthread_mutex_lock(&m3->cache_lock);
    bool closing_now = m3->closing;
    pthread_mutex_unlock(&m3->cache_lock);
    if (closing_now) {
        record_fence_tag(t, bo->handle, eff_fence);
        return NMV2_ERR_NOT_READY;
    }
    reap_pending_async_bos(t, false);

    if (is_imported && retired) {
        nmv2_status_t dst = direct_bo_free_unlocked(t, bo);
        if (dst == NMV2_OK) {
            pthread_mutex_lock(&m3->cache_lock);
            m3->stats.bo_free_count++;
            pthread_mutex_unlock(&m3->cache_lock);
        }
        return dst;
    }

    uint64_t now = m3_now_ns();
    nmv2_bo_cache_entry_t entry;
    memset(&entry, 0, sizeof(entry));
    entry.occupied = true;
    entry.want_mapping = (bo->cpu_ptr != NULL);
    entry.gpu_private = ((bo->flags & NMV2_BO_FLAG_GPU_PRIVATE) != 0u);
    entry.contig = (!entry.gpu_private && ((bo->flags & NMV2_BO_FLAG_CONTIGUOUS) != 0u));
    entry.read_only = ((bo->flags & NMV2_BO_FLAG_GPU_READ) != 0u) &&
                      ((bo->flags & NMV2_BO_FLAG_GPU_WRITE) == 0u);
    entry.last_alloc_ns = now;
    entry.last_used_ns = now;
    entry.retire_fence = retired ? 0u : eff_fence;
    entry.bo = *bo;

    /* agy Must-Fix #2 (2026-12-16): the WS cache holds up to 256 entries; a
     * 128-victim stack array leaked BOs when the cache held 129-256. */
    nmv2_bo_cache_entry_t victims[NMV2_BO_CACHE_WS_MAX_ENTRIES];
    uint32_t vcount = 0u;

    if (retired && (bo->size == 0u || (bo->size & 4095u) != 0u)) {
        /* Sub-page / zero-sized BOs are never cacheable: free directly, count only on success. */
        nmv2_status_t dst = direct_bo_free_unlocked(t, bo);
        if (dst == NMV2_OK) {
            pthread_mutex_lock(&m3->cache_lock);
            m3->stats.bo_free_count++;
            pthread_mutex_unlock(&m3->cache_lock);
        }
        return dst;
    }
    pthread_mutex_lock(&m3->cache_lock);
    /* Re-check closing after reacquiring the lock (it may have latched during probe/reap). */
    if (m3->closing) {
        pthread_mutex_unlock(&m3->cache_lock);
        record_fence_tag(t, bo->handle, eff_fence);
        return NMV2_ERR_NOT_READY;
    }
    if (retired && !overflow_reserve_locked(m3, NMV2_BO_CACHE_WS_MAX_ENTRIES)) {
        /* Cannot guarantee requeue room for eviction victims: retain caller ownership. */
        pthread_mutex_unlock(&m3->cache_lock);
        record_fence_tag(t, bo->handle, eff_fence);
        return NMV2_ERR_OOM;
    }
    int32_t ins = 0;
    if (retired) {
        ins = cache_insert_or_collect_locked(m3, &entry, victims, NMV2_BO_CACHE_WS_MAX_ENTRIES, &vcount);
        if (ins != 0) {
            /* Insert refused: evict popped victims, release slack, retain caller ownership. */
            overflow_release_locked(m3, NMV2_BO_CACHE_WS_MAX_ENTRIES - vcount);
            pthread_mutex_unlock(&m3->cache_lock);
            (void)evict_victims_unlocked(t, victims, vcount, true);
            record_fence_tag(t, bo->handle, eff_fence);
            return NMV2_ERR_NOT_READY;
        }
        overflow_release_locked(m3, NMV2_BO_CACHE_WS_MAX_ENTRIES - vcount); /* release unused slack */
    } else if (m3->pending_count < NMV2_BO_PENDING_MAX) {
        m3->pending[m3->pending_count++] = entry;
    } else {
        pthread_mutex_unlock(&m3->cache_lock);
        /* Pending full: retain caller ownership and the BO record; never free an unretired victim. */
        record_fence_tag(t, bo->handle, eff_fence);
        return NMV2_ERR_NOT_READY;
    }
    m3->stats.bo_free_count++; /* only on successful transfer to cache/pending */
    pthread_mutex_unlock(&m3->cache_lock);
    memset(bo, 0, sizeof(*bo));
    (void)evict_victims_unlocked(t, victims, vcount, true);
    return NMV2_OK;
}

nmv2_status_t nmv2_transport_bo_free(nmv2_transport_t *t, nmv2_bo_t *bo) {
    return nmv2_transport_bo_free_async(t, bo, 0u);
}

void nmv2_transport_trim_bo_cache(nmv2_transport_t *t, uint64_t max_age_ns) {
    nmv2_transport_m3_t *m3 = t ? __atomic_load_n(&t->m3, __ATOMIC_ACQUIRE) : NULL;
    if (!t || !m3) return;
    reap_pending_async_bos(t, false);
    /* Collect descriptors only; the owning bucket record stays in place until its
     * kernel free succeeds, so a failure never loses the BO/IOVA record. */
    struct trim_desc { uint32_t cls, idx; uint64_t handle; };
    struct trim_desc desc[NMV2_BO_CACHE_WS_MAX_ENTRIES];
    uint32_t dcount = 0u;
    uint64_t now = m3_now_ns();

    pthread_mutex_lock(&m3->cache_lock);
    for (uint32_t c = 0u; c < NMV2_BO_CACHE_BUCKETS; c++) {
        for (uint32_t i = 0u; i < NMV2_BO_CACHE_BUCKET_CAP; i++) {
            nmv2_bo_cache_entry_t *e = &m3->buckets[c][i];
            if (!e->occupied || e->evicting || dcount >= NMV2_BO_CACHE_WS_MAX_ENTRIES) continue;
            bool evict = false;
            if (max_age_ns == 0u) {
                evict = true;
            } else {
                uint64_t idle_ns = (now >= e->last_used_ns) ? (now - e->last_used_ns) : 0u;
                uint64_t alloc_age = (now >= e->last_alloc_ns) ? (now - e->last_alloc_ns) : 0u;
                if (e->bo.size <= NMV2_BO_CACHE_SMALL_BYTES) {
                    evict = (idle_ns >= max_age_ns && alloc_age >= max_age_ns);
                } else {
                    evict = (idle_ns >= max_age_ns);
                }
            }
            if (evict) {
                e->evicting = true; /* claimed until free completes: alloc/eviction must skip */
                desc[dcount].cls = c;
                desc[dcount].idx = i;
                desc[dcount].handle = e->bo.handle;
                dcount++;
            }
        }
    }
    pthread_mutex_unlock(&m3->cache_lock);

    for (uint32_t d = 0u; d < dcount; d++) {
        nmv2_bo_cache_entry_t victim;
        pthread_mutex_lock(&m3->cache_lock);
        victim = m3->buckets[desc[d].cls][desc[d].idx];
        bool still = victim.occupied && victim.evicting && victim.bo.handle == desc[d].handle;
        pthread_mutex_unlock(&m3->cache_lock);
        if (!still) continue; /* stale selection: never free a record we do not still own */
        uint64_t sz = victim.bo.size; /* save before direct free zeroes the local copy */
        if (direct_bo_free_unlocked(t, &victim.bo) != NMV2_OK) {
            /* Record stays in its bucket; write back unmap state so reuse never sees a stale cpu_ptr. */
            pthread_mutex_lock(&m3->cache_lock);
            if (m3->buckets[desc[d].cls][desc[d].idx].evicting &&
                m3->buckets[desc[d].cls][desc[d].idx].bo.handle == desc[d].handle) {
                m3->buckets[desc[d].cls][desc[d].idx].evicting = false;
                if (victim.bo.cpu_ptr == NULL) {
                    m3->buckets[desc[d].cls][desc[d].idx].bo.cpu_ptr = NULL;
                    m3->buckets[desc[d].cls][desc[d].idx].bo.cpu_map_token = 0u;
                }
            }
            pthread_mutex_unlock(&m3->cache_lock);
            continue;
        }
        pthread_mutex_lock(&m3->cache_lock);
        if (m3->buckets[desc[d].cls][desc[d].idx].evicting &&
            m3->buckets[desc[d].cls][desc[d].idx].bo.handle == desc[d].handle) {
            if (m3->cached_count > 0u) m3->cached_count--;
            if (m3->cached_bytes >= sz) m3->cached_bytes -= sz;
            else m3->cached_bytes = 0u;
            memset(&m3->buckets[desc[d].cls][desc[d].idx], 0,
                   sizeof(m3->buckets[desc[d].cls][desc[d].idx]));
            m3->stats.bo_cache_evictions++;
        }
        m3->stats.bo_cached_count = m3->cached_count;
        m3->stats.bo_cached_bytes = m3->cached_bytes;
        pthread_mutex_unlock(&m3->cache_lock);
    }
}

nmv2_status_t nmv2_transport_submit(nmv2_transport_t *t,
                                    uint64_t queue,
                                    const nmv2_pm4_stream_t *streams,
                                    uint32_t stream_count,
                                    uint64_t wait_fence,
                                    uint64_t wait_timeout_ns,
                                    uint64_t *out_fence) {
    if (!t || !streams || stream_count == 0u || stream_count > NativeAdrenoAbiMaxBuffers) {
        return NMV2_ERR_INVALID_ARG;
    }
    uint64_t q = queue ? queue : t->default_queue;
    if (q == 0u) {
        return NMV2_ERR_NOT_READY;
    }

    NativeAdrenoAbiSubmit req;
    memset(&req, 0, sizeof(req));
    req.buffer_count = stream_count;
    req.queue = q;
    req.wait_fence = wait_fence;
    req.wait_timeout_ns = wait_timeout_ns;

    nmv2_bo_t flush_list[NativeAdrenoAbiMaxBuffers];
    uint32_t flush_count = 0u;

    for (uint32_t i = 0; i < stream_count; i++) {
        if (!streams[i].bo || streams[i].bo->handle == 0u ||
            streams[i].iova == 0u || streams[i].word_count == 0u) {
            return NMV2_ERR_INVALID_ARG;
        }
        uint64_t bytes = (uint64_t)streams[i].word_count * 4u;
        if (bytes > (0xFFFFFu * 4u)) {
            return NMV2_ERR_CAPACITY;
        }
        req.buffers[i].handle = streams[i].bo->handle;
        req.buffers[i].iova = streams[i].iova;
        req.buffers[i].bytes = bytes;
        flush_list[flush_count++] = *streams[i].bo;
    }

    if (t->ops && t->ops->flush_before_submit) {
        t->ops->flush_before_submit(t, flush_list, flush_count);
    }

    nmv2_transport_m3_t *m3 = ensure_m3(t);
    if (!m3) return NMV2_ERR_OOM;
    /* Publish atomically: cache_lock is held across the backend call (a leaf; backend/mock must not
     * re-enter transport state) so a concurrent free can never read a stale watermark or missing tags. */
    pthread_mutex_lock(&m3->cache_lock);
    if (m3->closing) {
        pthread_mutex_unlock(&m3->cache_lock);
        return NMV2_ERR_NOT_READY;
    }
    NativeAdrenoAbiSubmitReply rep = { .fence = 0u };
    /* Closing was already checked under cache_lock above; use the unlocked dispatch so the
     * publish lock is never re-acquired (cache_lock is non-recursive). */
    nmv2_status_t st = raw_call_unlocked(t, NativeAdrenoMethodSubmit,
                                               &req, sizeof(req), &rep, sizeof(rep));
    if (st != NMV2_OK) {
        pthread_mutex_unlock(&m3->cache_lock);
        return st;
    }
    if (rep.fence == 0u || rep.fence > 0xFFFFFFFFULL) {
        pthread_mutex_unlock(&m3->cache_lock);
        return NMV2_ERR_TRANSPORT;
    }
    m3->last_submitted_fence = fence_max(rep.fence, m3->last_submitted_fence);
    for (uint32_t i = 0u; i < flush_count; i++) {
        record_fence_tag_locked(m3, flush_list[i].handle, rep.fence);
    }
    pthread_mutex_unlock(&m3->cache_lock);
    if (out_fence) *out_fence = rep.fence;
    return NMV2_OK;
}

nmv2_status_t nmv2_transport_wait_fence(nmv2_transport_t *t, uint64_t fence, uint64_t timeout_ns) {
    if (!t || fence == 0u) {
        return NMV2_ERR_INVALID_ARG;
    }
    nmv2_transport_m3_t *m3 = ensure_m3(t);

    /* 0050 fast-path: lockless memstore poll when valid, flags==0, epoch matches, quarter-ring */
    if (m3_fence_page_poll(t, fence, NULL, NULL) == 1) {
        if (m3) {
            pthread_mutex_lock(&m3->cache_lock);
            m3->stats.fence_fast_polls++;
            pthread_mutex_unlock(&m3->cache_lock);
        }
        reap_pending_async_bos(t, false);
        return NMV2_OK;
    }

    if (m3) {
        pthread_mutex_lock(&m3->cache_lock);
        m3->stats.fence_iokit_waits++;
        pthread_mutex_unlock(&m3->cache_lock);
    }

    const uint64_t slice_ns = UINT64_C(100000000); /* 100 ms slicing per tu_knl_darwin */
    uint64_t start_ns = m3_now_ns();
    uint64_t deadline_ns = (timeout_ns == UINT64_MAX || timeout_ns > UINT64_MAX - start_ns)
                               ? UINT64_MAX
                               : (start_ns + timeout_ns);
    uint32_t mock_retries = 0u;

    for (;;) {
        uint64_t now = m3_now_ns();
        uint64_t rem_ns = (deadline_ns == UINT64_MAX)
                              ? slice_ns
                              : ((deadline_ns > now) ? (deadline_ns - now) : 0ULL);
        uint64_t step = (timeout_ns == 0u) ? 0u : ((rem_ns > slice_ns) ? slice_ns : rem_ns);
        NativeAdrenoAbiWaitFence req = { .fence = fence, .timeout_ns = step };
        nmv2_status_t st = nmv2_transport_raw_call(t, NativeAdrenoMethodWaitFence,
                                                   &req, sizeof(req), NULL, 0u);
        if (st == NMV2_OK) {
            if (t->fence_page && t->fence_page_mapped) {
                const volatile NativeAdrenoAbiFencePage *fp = t->fence_page;
                uint32_t magic = __atomic_load_n(&fp->magic, __ATOMIC_ACQUIRE);
                uint32_t ver = __atomic_load_n(&fp->version, __ATOMIC_ACQUIRE);
                if (magic == NMV2_FENCE_PAGE_MAGIC && ver == NMV2_FENCE_PAGE_VERSION) {
                    uint32_t epoch = __atomic_load_n(&fp->epoch, __ATOMIC_ACQUIRE);
                    uint32_t retired = __atomic_load_n(&fp->retired, __ATOMIC_ACQUIRE);
                    if (epoch != t->last_fence_epoch) {
                        t->last_fence_epoch = epoch;
                        if (m3) {
                            pthread_mutex_lock(&m3->cache_lock);
                            m3->stats.last_fence_epoch = epoch;
                            m3->stats.fence_epoch_resyncs++;
                            pthread_mutex_unlock(&m3->cache_lock);
                        }
                    }
                    if (m3) {
                        pthread_mutex_lock(&m3->cache_lock);
                        m3->stats.last_retired_fence = retired;
                        pthread_mutex_unlock(&m3->cache_lock);
                    }
                }
            }
            reap_pending_async_bos(t, false);
            return NMV2_OK;
        }
        if (st != NMV2_ERR_TIMEOUT || timeout_ns == 0u) {
            return st;
        }
        if (m3_fence_page_poll(t, fence, NULL, NULL) == 1) {
            reap_pending_async_bos(t, false);
            return NMV2_OK;
        }
        now = m3_now_ns();
        if (deadline_ns != UINT64_MAX && now >= deadline_ns) {
            return NMV2_ERR_TIMEOUT;
        }
        if (t->is_mock) {
            if (deadline_ns == UINT64_MAX || ++mock_retries >= 64u) {
                return NMV2_ERR_TIMEOUT;
            }
        }
        uint32_t sleep_us = 1000u;
        if (deadline_ns != UINT64_MAX && deadline_ns > now) {
            uint64_t left_ns = deadline_ns - now;
            if (left_ns < UINT64_C(1000000)) {
                sleep_us = (uint32_t)((left_ns + 999u) / 1000u);
                if (sleep_us == 0u) sleep_us = 1u;
            }
        }
        m3_sleep_us(sleep_us);
    }
}

nmv2_status_t nmv2_transport_display_hold_acquire(nmv2_transport_t *t, uint64_t *out_ticket) {
    if (!t || !out_ticket) return NMV2_ERR_INVALID_ARG;
    *out_ticket = 0u;
    if (!t->ops || !t->ops->display_hold_call) return NMV2_ERR_UNSUPPORTED;

    uint64_t ticket = 0u;
    nmv2_status_t st = t->ops->display_hold_call(t, NativeAdrenoDisplayHoldOpTakeOrEnd, 0u, &ticket);
    if (st != NMV2_OK) return st;
    if (ticket == 0u) return NMV2_ERR_TRANSPORT;

    *out_ticket = ticket;
    nmv2_transport_m3_t *m3 = ensure_m3(t);
    if (m3) {
        pthread_mutex_lock(&m3->cache_lock);
        m3->stats.display_hold_acquires++;
        m3->stats.display_hold_tickets_issued++;
        pthread_mutex_unlock(&m3->cache_lock);
    }
    return NMV2_OK;
}

nmv2_status_t nmv2_transport_display_hold_release(nmv2_transport_t *t, uint64_t ticket) {
    if (!t || ticket == 0u) return NMV2_ERR_INVALID_ARG;
    if (!t->ops || !t->ops->display_hold_call) return NMV2_ERR_UNSUPPORTED;

    uint64_t reply_ticket = 0u;
    nmv2_status_t st = t->ops->display_hold_call(
        t, NativeAdrenoDisplayHoldOpTakeOrEnd, ticket, &reply_ticket);
    if (st != NMV2_OK) return st;

    nmv2_transport_m3_t *m3 = ensure_m3(t);
    if (m3) {
        pthread_mutex_lock(&m3->cache_lock);
        m3->stats.display_hold_releases++;
        pthread_mutex_unlock(&m3->cache_lock);
    }
    return NMV2_OK;
}

nmv2_status_t nmv2_transport_display_hold_abandon(nmv2_transport_t *t, uint64_t ticket) {
    if (!t || ticket == 0u) return NMV2_ERR_INVALID_ARG;
    if (!t->ops || !t->ops->display_hold_call) return NMV2_ERR_UNSUPPORTED;

    uint64_t reply_ticket = 0u;
    nmv2_status_t st = t->ops->display_hold_call(
        t, NativeAdrenoDisplayHoldOpAbandon, ticket, &reply_ticket);
    if (st != NMV2_OK) return st;

    nmv2_transport_m3_t *m3 = ensure_m3(t);
    if (m3) {
        pthread_mutex_lock(&m3->cache_lock);
        m3->stats.display_hold_abandons++;
        pthread_mutex_unlock(&m3->cache_lock);
    }
    return NMV2_OK;
}

nmv2_status_t nmv2_transport_display_hold_ping(nmv2_transport_t *t, uint64_t ticket) {
    if (!t) return NMV2_ERR_INVALID_ARG;
    if (!t->ops || !t->ops->display_hold_call) return NMV2_ERR_UNSUPPORTED;

    uint64_t reply_ticket = 0u;
    return t->ops->display_hold_call(t, NativeAdrenoDisplayHoldOpNoteSync, ticket, &reply_ticket);
}

nmv2_status_t nmv2_transport_get_m3_stats(const nmv2_transport_t *t,
                                          nmv2_transport_stats_t *out_stats) {
    if (!t || !out_stats) return NMV2_ERR_INVALID_ARG;
    memset(out_stats, 0, sizeof(*out_stats));
    nmv2_transport_m3_t *m3 = __atomic_load_n(&t->m3, __ATOMIC_ACQUIRE);
    if (!m3) {
        out_stats->fence_page_mapped = t->fence_page_mapped;
        out_stats->last_fence_epoch = t->last_fence_epoch;
        return NMV2_OK;
    }
    pthread_mutex_lock(&m3->cache_lock);
    *out_stats = m3->stats;
    out_stats->fence_page_mapped = t->fence_page_mapped;
    out_stats->last_fence_epoch = t->last_fence_epoch;
    if (t->fence_page && t->fence_page_mapped &&
        __atomic_load_n(&t->fence_page->magic, __ATOMIC_ACQUIRE) == NMV2_FENCE_PAGE_MAGIC &&
        __atomic_load_n(&t->fence_page->version, __ATOMIC_ACQUIRE) == NMV2_FENCE_PAGE_VERSION) {
        out_stats->last_retired_fence =
            __atomic_load_n(&t->fence_page->retired, __ATOMIC_ACQUIRE);
    }
    pthread_mutex_unlock(&m3->cache_lock);
    return NMV2_OK;
}

uint32_t nmv2_transport_m3_pooled_count(const nmv2_transport_t *t, uint32_t *out_pending) {
    if (out_pending) *out_pending = 0u;
    nmv2_transport_m3_t *m3 = t ? __atomic_load_n(&t->m3, __ATOMIC_ACQUIRE) : NULL;
    if (!t || !m3) return 0u;
    pthread_mutex_lock(&m3->cache_lock);
    uint32_t cached = m3->cached_count;
    uint32_t pend = m3->pending_count;
    pthread_mutex_unlock(&m3->cache_lock);
    if (out_pending) *out_pending = pend;
    return cached + pend;
}

nmv2_status_t nmv2_transport_get_timestamp(nmv2_transport_t *t, uint64_t *out_ticks) {
    if (!out_ticks) return NMV2_ERR_INVALID_ARG;
    NativeAdrenoAbiTimestamp rep = { .ticks = 0u };
    nmv2_status_t st = nmv2_transport_raw_call(t, NativeAdrenoMethodGetTimestamp,
                                               NULL, 0u, &rep, sizeof(rep));
    if (st == NMV2_OK) *out_ticks = rep.ticks;
    return st;
}

nmv2_status_t nmv2_transport_get_status(nmv2_transport_t *t, NativeAdrenoAbiStatus *out_status) {
    if (!out_status) return NMV2_ERR_INVALID_ARG;
    NativeAdrenoAbiStatus rep = { 0u, 0u };
    nmv2_status_t st = nmv2_transport_raw_call(t, NativeAdrenoMethodGetStatus,
                                               NULL, 0u, &rep, sizeof(rep));
    if (st == NMV2_OK) *out_status = rep;
    return st;
}

/* -------------------------------------------------------------------------- */
/* macOS Live IOKit Backend Implementation                                    */
/* -------------------------------------------------------------------------- */

#ifdef __APPLE__

typedef struct nmv2_iokit_impl {
    io_connect_t conn;
    io_connect_t handoff_conn;
    bool handoff_attempted;
    mach_vm_address_t fence_page_addr;
    mach_vm_size_t fence_page_size;
    kern_return_t last_kr;
} nmv2_iokit_impl_t;

static nmv2_status_t iokit_map_kr(kern_return_t kr) {
    switch (kr) {
    case kIOReturnSuccess:       return NMV2_OK;
    case kIOReturnBadArgument:
    case kIOReturnNotFound:      return NMV2_ERR_INVALID_ARG;
    case kIOReturnUnsupported:
    case kIOReturnNotPrivileged: return NMV2_ERR_UNSUPPORTED;
    case kIOReturnNoMemory:
    case kIOReturnNoResources:   return NMV2_ERR_OOM;
    case kIOReturnTimeout:       return NMV2_ERR_TIMEOUT;
    case kIOReturnBusy:
    case kIOReturnNotReady:      return NMV2_ERR_NOT_READY;
    default:                     return NMV2_ERR_TRANSPORT;
    }
}

static void iokit_destroy(nmv2_transport_t *t) {
    if (!t) return;
    nmv2_iokit_impl_t *impl = (nmv2_iokit_impl_t *)t->impl;
    if (impl) {
        if (impl->handoff_conn != IO_OBJECT_NULL) {
            IOServiceClose(impl->handoff_conn);
            impl->handoff_conn = IO_OBJECT_NULL;
        }
        if (impl->conn != IO_OBJECT_NULL) {
            if (impl->fence_page_addr != 0) {
                IOConnectUnmapMemory64(impl->conn, NMV2_IOKIT_FENCE_PAGE_TYPE,
                                       mach_task_self(), impl->fence_page_addr);
                impl->fence_page_addr = 0;
                impl->fence_page_size = 0;
            }
            IOServiceClose(impl->conn);
            impl->conn = IO_OBJECT_NULL;
        }
        free(impl);
    }
    t->fence_page = NULL;
    t->fence_page_mapped = 0u;
    free(t);
}

static nmv2_status_t iokit_raw_call(nmv2_transport_t *t,
                                    uint32_t method,
                                    const void *in_buf,
                                    size_t in_size,
                                    void *out_buf,
                                    size_t out_size) {
    nmv2_iokit_impl_t *impl = (nmv2_iokit_impl_t *)t->impl;
    if (!impl || impl->conn == IO_OBJECT_NULL) {
        return NMV2_ERR_NOT_READY;
    }
    impl->last_kr = KERN_SUCCESS;

    uint8_t tunnel_buf[8u + sizeof(NativeAdrenoAbiSubmit)];
    const void *wire_in = in_buf;
    size_t wire_in_sz = in_size;
    uint32_t selector = method;

    if (t->uses_tunnel) {
        if (in_size > sizeof(NativeAdrenoAbiSubmit)) {
            return NMV2_ERR_CAPACITY;
        }
        uint32_t hdr[2] = { NMV2_TUNNEL_MAGIC_WORD, method };
        memcpy(tunnel_buf, hdr, 8u);
        if (in_size > 0u && in_buf) {
            memcpy(tunnel_buf + 8u, in_buf, in_size);
        }
        wire_in = tunnel_buf;
        wire_in_sz = 8u + in_size;
        selector = t->tunnel_selector;
    }

    size_t wire_out_sz = out_buf ? out_size : 0u;
    for (uint32_t attempt = 0; attempt < 64u; attempt++) {
        wire_out_sz = out_buf ? out_size : 0u;
        kern_return_t kr = IOConnectCallStructMethod(
            impl->conn, selector, wire_in, wire_in_sz,
            out_buf, out_buf ? &wire_out_sz : NULL);
        impl->last_kr = kr;
        if (kr == kIOReturnBusy &&
            (method == NativeAdrenoMethodSubmit || method == NativeAdrenoMethodBoFree)) {
            usleep(200);
            continue;
        }
        if (kr != kIOReturnSuccess) {
            return iokit_map_kr(kr);
        }
        if (out_buf && wire_out_sz != out_size) {
            return NMV2_ERR_TRANSPORT;
        }
        return NMV2_OK;
    }
    return NMV2_ERR_TIMEOUT;
}

static nmv2_status_t iokit_cpu_map_region(nmv2_transport_t *t,
                                          uint64_t handle,
                                          uint32_t token,
                                          uint64_t bytes,
                                          void **out_ptr) {
    (void)handle;
    nmv2_iokit_impl_t *impl = (nmv2_iokit_impl_t *)t->impl;
    if (!impl || impl->conn == IO_OBJECT_NULL || !out_ptr) {
        return NMV2_ERR_INVALID_ARG;
    }
    IOOptionBits map_opts = kIOMapAnywhere |
        ((t->info.flags & NativeAdrenoDeviceCachedCoherent) != 0u
             ? kIOMapDefaultCache
             : kIOMapWriteCombineCache);
    mach_vm_address_t addr = 0;
    mach_vm_size_t len = 0;
    kern_return_t kr = IOConnectMapMemory64(
        impl->conn, token, mach_task_self(), &addr, &len, map_opts);
    if (kr != kIOReturnSuccess && map_opts != kIOMapAnywhere) {
        addr = 0;
        len = 0;
        kr = IOConnectMapMemory64(
            impl->conn, token, mach_task_self(), &addr, &len, kIOMapAnywhere);
    }
    impl->last_kr = kr;
    if (!(kr == kIOReturnSuccess && addr != 0 &&
          (bytes == 0u || len >= (mach_vm_size_t)bytes))) {
        if (kr == kIOReturnSuccess && addr != 0) {
            IOConnectUnmapMemory64(impl->conn, token, mach_task_self(), addr);
        }
        return iokit_map_kr(kr != kIOReturnSuccess ? kr : kIOReturnNoMemory);
    }
    *out_ptr = (void *)(uintptr_t)addr;
    return NMV2_OK;
}

static void iokit_cpu_unmap_region(nmv2_transport_t *t,
                                   uint64_t handle,
                                   uint32_t token,
                                   void *ptr,
                                   uint64_t bytes) {
    (void)handle;
    (void)bytes;
    nmv2_iokit_impl_t *impl = (nmv2_iokit_impl_t *)t->impl;
    if (impl && impl->conn != IO_OBJECT_NULL && ptr) {
        IOConnectUnmapMemory64(impl->conn, token, mach_task_self(), (mach_vm_address_t)(uintptr_t)ptr);
    }
}

static void iokit_flush_before_submit(nmv2_transport_t *t,
                                      const nmv2_bo_t *bos,
                                      uint32_t bo_count) {
    (void)t;
    for (uint32_t i = 0; i < bo_count; i++) {
        if ((bos[i].flags & NMV2_BO_FLAG_IMPORTED) != 0u && bos[i].cpu_ptr && bos[i].size > 0u) {
            sys_dcache_flush(bos[i].cpu_ptr, (size_t)bos[i].size);
        }
    }
#if defined(__aarch64__)
    __asm__ volatile("dsb sy" ::: "memory");
#endif
}

static io_connect_t open_agx_handoff_service(kern_return_t *out_kr) {
    if (out_kr) *out_kr = KERN_SUCCESS;
    CFMutableDictionaryRef match = IOServiceMatching("AGXAccelerator");
    if (!match) {
        if (out_kr) *out_kr = kIOReturnUnsupported;
        return IO_OBJECT_NULL;
    }
    io_iterator_t iter = IO_OBJECT_NULL;
    kern_return_t kr = IOServiceGetMatchingServices(kIOMainPortDefault, match, &iter);
    if (kr != KERN_SUCCESS) {
        if (out_kr) *out_kr = kr;
        return IO_OBJECT_NULL;
    }
    kern_return_t last_kr = kIOReturnUnsupported;
    io_service_t svc = IO_OBJECT_NULL;
    while ((svc = IOIteratorNext(iter)) != IO_OBJECT_NULL) {
        io_connect_t conn = IO_OBJECT_NULL;
        kr = IOServiceOpen(svc, mach_task_self(), NMV2_IOKIT_HANDOFF_OPEN_TYPE, &conn);
        IOObjectRelease(svc);
        if (kr == KERN_SUCCESS && conn != IO_OBJECT_NULL) {
            IOObjectRelease(iter);
            if (out_kr) *out_kr = KERN_SUCCESS;
            return conn;
        }
        last_kr = (kr != KERN_SUCCESS) ? kr : kIOReturnError;
    }
    IOObjectRelease(iter);
    if (out_kr) *out_kr = last_kr;
    return IO_OBJECT_NULL;
}

static nmv2_status_t iokit_display_hold_call(nmv2_transport_t *t,
                                             uint32_t abi_op,
                                             uint64_t ticket,
                                             uint64_t *out_ticket) {
    nmv2_iokit_impl_t *impl = t ? (nmv2_iokit_impl_t *)t->impl : NULL;
    if (!impl) return NMV2_ERR_NOT_READY;

    if (impl->handoff_conn == IO_OBJECT_NULL && !impl->handoff_attempted) {
        kern_return_t okr = KERN_SUCCESS;
        impl->handoff_conn = open_agx_handoff_service(&okr);
        impl->handoff_attempted = true;
        impl->last_kr = okr;
        if (impl->handoff_conn == IO_OBJECT_NULL) {
            return iokit_map_kr(okr != KERN_SUCCESS ? okr : kIOReturnUnsupported);
        }
    }
    if (impl->handoff_conn == IO_OBJECT_NULL) {
        return NMV2_ERR_UNSUPPORTED;
    }

    /* Call selector 17 directly on the 0x4148 handoff connection (NOT 'NTNL' tunnel) */
    NativeAdrenoAbiDisplayHold in = {
        .ticket = ticket,
        .op = abi_op,
        .reserved = 0u
    };
    NativeAdrenoAbiDisplayHoldReply out = { .ticket = 0u };
    size_t out_sz = sizeof(out);
    kern_return_t kr = IOConnectCallStructMethod(
        impl->handoff_conn, NMV2_IOKIT_SEL_DISPLAY_HOLD,
        &in, sizeof(in), &out, &out_sz);
    impl->last_kr = kr;
    if (kr != kIOReturnSuccess) {
        return iokit_map_kr(kr);
    }
    if (out_sz != sizeof(out)) {
        return NMV2_ERR_TRANSPORT;
    }
    if (out_ticket) *out_ticket = out.ticket;
    return NMV2_OK;
}

static const nmv2_transport_ops_t g_iokit_ops = {
    .destroy = iokit_destroy,
    .raw_call = iokit_raw_call,
    .cpu_map_region = iokit_cpu_map_region,
    .cpu_unmap_region = iokit_cpu_unmap_region,
    .flush_before_submit = iokit_flush_before_submit,
    .display_hold_call = iokit_display_hold_call
};

static io_connect_t open_adreno_service(bool *out_try_tunnel,
                                        const char **out_matched_class,
                                        const char **out_last_class,
                                        kern_return_t *out_last_kr) {
    static const char *const classes[4] = {
        "AGXAccelerator",
        "IOAcceleratorES",
        "NativeAdrenoGpuPublished",
        "IOAccelerator"
    };
    const char *last_class = NULL;
    kern_return_t last_kr = KERN_SUCCESS;

    if (out_try_tunnel) *out_try_tunnel = false;
    if (out_matched_class) *out_matched_class = NULL;
    if (out_last_class) *out_last_class = NULL;
    if (out_last_kr) *out_last_kr = KERN_SUCCESS;

    for (size_t idx = 0; idx < 4u; idx++) {
        CFMutableDictionaryRef match = IOServiceMatching(classes[idx]);
        if (!match) continue;
        io_iterator_t iter = IO_OBJECT_NULL;
        kern_return_t kr = IOServiceGetMatchingServices(kIOMainPortDefault, match, &iter);
        if (kr != KERN_SUCCESS) {
            last_class = classes[idx];
            last_kr = kr;
            continue;
        }
        io_service_t svc = IO_OBJECT_NULL;
        while ((svc = IOIteratorNext(iter)) != IO_OBJECT_NULL) {
            io_connect_t conn = IO_OBJECT_NULL;
            kr = IOServiceOpen(svc, mach_task_self(), NMV2_IOKIT_OPEN_TYPE, &conn);
            IOObjectRelease(svc);
            if (kr == KERN_SUCCESS && conn != IO_OBJECT_NULL) {
                IOObjectRelease(iter);
                if (out_try_tunnel) *out_try_tunnel = true;
                if (out_matched_class) *out_matched_class = classes[idx];
                if (out_last_class) *out_last_class = classes[idx];
                if (out_last_kr) *out_last_kr = KERN_SUCCESS;
                return conn;
            }
            last_class = classes[idx];
            if (kr != KERN_SUCCESS) {
                last_kr = kr;
            } else {
                last_kr = kIOReturnError;
            }
        }
        IOObjectRelease(iter);
    }
    if (out_last_class) *out_last_class = last_class;
    if (out_last_kr) *out_last_kr = last_kr;
    return IO_OBJECT_NULL;
}

nmv2_status_t nmv2_transport_open_iokit(nmv2_transport_t **out_transport) {
    if (!out_transport) return NMV2_ERR_INVALID_ARG;

    bool try_tunnel = false;
    const char *matched_class = NULL;
    const char *tried_class = NULL;
    kern_return_t open_kr = KERN_SUCCESS;
    io_connect_t conn = open_adreno_service(
        &try_tunnel, &matched_class, &tried_class, &open_kr);
    if (conn == IO_OBJECT_NULL) {
        fprintf(stderr,
                "nmv2_transport_open_iokit: open_adreno_service failed "
                "(class=%s, kr=0x%x, uses_tunnel=%d, tunnel_selector=%u, status=%d)\n",
                tried_class ? tried_class : "none",
                (unsigned int)open_kr,
                0,
                0u,
                (int)NMV2_ERR_TRANSPORT);
        return NMV2_ERR_TRANSPORT;
    }

    nmv2_transport_t *t = (nmv2_transport_t *)calloc(1u, sizeof(*t));
    nmv2_iokit_impl_t *impl = (nmv2_iokit_impl_t *)calloc(1u, sizeof(*impl));
    if (!t || !impl) {
        fprintf(stderr,
                "nmv2_transport_open_iokit: alloc failed "
                "(class=%s, kr=0x%x, uses_tunnel=%d, tunnel_selector=%u, status=%d)\n",
                matched_class ? matched_class : "unknown",
                (unsigned int)KERN_SUCCESS,
                0,
                0u,
                (int)NMV2_ERR_OOM);
        free(t);
        free(impl);
        IOServiceClose(conn);
        return NMV2_ERR_OOM;
    }
    impl->conn = conn;
    impl->last_kr = KERN_SUCCESS;
    t->ops = &g_iokit_ops;
    t->impl = impl;

    if (try_tunnel) {
        uint32_t probe[2] = { NMV2_TUNNEL_MAGIC_WORD, NMV2_TUNNEL_PROBE_METHOD };
        for (uint32_t sel = 0; sel < NMV2_TUNNEL_MAX_PROBE; sel++) {
            kern_return_t probe_kr = IOConnectCallStructMethod(
                conn, sel, probe, sizeof(probe), NULL, NULL);
            if (probe_kr == KERN_SUCCESS) {
                t->uses_tunnel = true;
                t->tunnel_selector = sel;
                impl->last_kr = KERN_SUCCESS;
                break;
            }
            impl->last_kr = probe_kr;
        }
    }

    const char *fail_fn = NULL;
    nmv2_status_t st = nmv2_transport_query(t, &t->params);
    if (st != NMV2_OK) {
        fail_fn = "nmv2_transport_query";
    } else {
        st = nmv2_transport_get_device_info(t, &t->info);
        if (st != NMV2_OK) {
            fail_fn = "nmv2_transport_get_device_info";
        } else {
            nmv2_iova_allocator_init(&t->iova_alloc, t->info.va_start, t->info.va_size);
            st = nmv2_transport_create_queue(t, &t->default_queue);
            if (st != NMV2_OK) {
                fail_fn = "nmv2_transport_create_queue";
            }
        }
    }
    if (st != NMV2_OK) {
        fprintf(stderr,
                "nmv2_transport_open_iokit: %s failed "
                "(class=%s, kr=0x%x, uses_tunnel=%d, tunnel_selector=%u, status=%d)\n",
                fail_fn,
                matched_class ? matched_class : "unknown",
                (unsigned int)impl->last_kr,
                t->uses_tunnel ? 1 : 0,
                (unsigned int)t->tunnel_selector,
                (int)st);
        nmv2_transport_close(t);
        return st;
    }

    /* 0050: opportunistically map retired-fence memstore page type 0x464E */
    mach_vm_address_t fp_addr = 0;
    mach_vm_size_t fp_size = 0;
    kern_return_t fp_kr = IOConnectMapMemory64(
        impl->conn, NMV2_IOKIT_FENCE_PAGE_TYPE, mach_task_self(),
        &fp_addr, &fp_size, kIOMapAnywhere | kIOMapReadOnly);
    if (fp_kr == KERN_SUCCESS && fp_addr != 0 &&
        fp_size >= (mach_vm_size_t)sizeof(NativeAdrenoAbiFencePage)) {
        const volatile NativeAdrenoAbiFencePage *fp =
            (const volatile NativeAdrenoAbiFencePage *)(uintptr_t)fp_addr;
        uint32_t magic = __atomic_load_n(&fp->magic, __ATOMIC_ACQUIRE);
        uint32_t ver = __atomic_load_n(&fp->version, __ATOMIC_ACQUIRE);
        if (magic == NMV2_FENCE_PAGE_MAGIC && ver == NMV2_FENCE_PAGE_VERSION) {
            impl->fence_page_addr = fp_addr;
            impl->fence_page_size = fp_size;
            t->fence_page = fp;
            t->fence_page_mapped = 1u;
            t->last_fence_epoch = __atomic_load_n(&fp->epoch, __ATOMIC_ACQUIRE);
        } else {
            IOConnectUnmapMemory64(impl->conn, NMV2_IOKIT_FENCE_PAGE_TYPE,
                                   mach_task_self(), fp_addr);
        }
    }

    st = nmv2_transport_init_m3_state(t);
    if (st != NMV2_OK) {
        nmv2_transport_close(t);
        return st;
    }

    *out_transport = t;
    return NMV2_OK;
}

#else

nmv2_status_t nmv2_transport_open_iokit(nmv2_transport_t **out_transport) {
    (void)out_transport;
    return NMV2_ERR_UNSUPPORTED;
}

#endif /* __APPLE__ */
