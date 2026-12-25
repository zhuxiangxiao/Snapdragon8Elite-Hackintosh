/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * PianoCdspService.cpp: IOKit service (PianoCdsp), GLINK FastRPC mux, Root PD
 * apps_std reverse RPC listener, zero-copy User PD / SMMU UserClient, and
 * ANEDriver / H11ANEIn bridge for Qualcomm SM8750 Hexagon V79 CDSP.
 *
 * ZERO static SYSCTL_* macros (enforced by tooling/k27/check-kext-sysctls.py).
 * Status & controls are exposed via IORegistry properties + UserClient methods
 * (PianoCdspMethodBootPas / SetConfig / GetStats).
 */
#include "PianoCdspService.h"
#include "PianoCdspPas.h"

#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOSubMemoryDescriptor.h>
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <mach/kmod.h>
#include <mach/mach_time.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/proc.h>
#include <sys/systm.h>

extern "C" {
#include "QcomGlink.h"
#include "PianoCdspCore.h"
#include "PianoFastRpcCore.h"
void thread_set_thread_name(thread_t th, const char *name);
int native_ufs_part_find(const char *name, uint32_t *lun, uint64_t *first, uint64_t *blocks);
int native_ufs_part_read(uint32_t lun, uint64_t lba, uint32_t blocks, void *dst);
}

class IOSurface;
extern "C" {
uint32_t pianoCdspSurfID(const IOSurface *) __asm("__ZNK9IOSurface12getSurfaceIDEv");
IOMemoryDescriptor *pianoCdspSurfMemory(const IOSurface *) __asm("__ZNK9IOSurface19getMemoryDescriptorEv");
uint64_t pianoCdspSurfAllocSize(const IOSurface *) __asm("__ZNK9IOSurface12getAllocSizeEv");
uint64_t pianoCdspSurfBaseOffset(const IOSurface *) __asm("__ZNK9IOSurface13getBaseOffsetEv");
uint64_t pianoCdspSurfBytesPerRow(const IOSurface *) __asm("__ZNK9IOSurface14getBytesPerRowEv");
uint64_t pianoCdspSurfHeight(const IOSurface *) __asm("__ZNK9IOSurface9getHeightEv");
uint32_t pianoCdspSurfPlaneCount(const IOSurface *) __asm("__ZNK9IOSurface13getPlaneCountEv");
OSObject *pianoSharedEventRetainFromTask(task_t, uint32_t) __asm("__ZN20IOSurfaceSharedEvent14retainFromTaskEP4taskj");
uint64_t pianoSharedEventCompleted(const OSObject *) __asm("__ZNK20IOSurfaceSharedEvent17getCompletedValueEv");
void pianoSharedEventSignalCompleted(OSObject *, uint64_t) __asm("__ZN20IOSurfaceSharedEvent15signalCompletedEy");
}

namespace {

static constexpr uint32_t kMaxPendingRpcs       = 64u;
static constexpr uint32_t kMaxConcurrentUserPds = 4u;
static constexpr uint32_t kInlineMaxBytes       = 120u * 1024u;
static constexpr uint32_t kListenerDmaBytes     = 256u * 1024u;
static constexpr uint32_t kListenerInWireCap    = 16384u;
static constexpr uint32_t kListenerOutWireCap   = 65536u;
static constexpr uint32_t kListenerMaxFds       = 32u;
static constexpr int32_t  kRootPdClientId       = 1;

static constexpr const char *kDspSearchDirs[] = {
    "/var/run/piano-cdsp/dsp",
    "/usr/local/lib/dsp",
};

struct PendingInvoke {
    volatile uint32_t used;
    volatile uint32_t done;
    int32_t           ownerClientId;
    uint64_t          ctx;
    PianoCdspRsp      rsp;
};

struct MuxState {
    IOLock           *lock = nullptr;
    PendingInvoke     slots[kMaxPendingRpcs]{};
    uint64_t          nextSeq = 1ULL;
    int32_t           nextUserClientId = 100;
    volatile uint32_t activeForeground = 0u;
    volatile uint32_t activeUserPds = 0u;
    volatile uint32_t activePerfCount = 0u;
    volatile uint32_t pollEpoch = 0u;
    volatile bool     pollerStarted = false;
    volatile bool     stopPoller = false;

    uint64_t          invokeOk = 0ULL;
    uint64_t          invokeErr = 0ULL;
    uint64_t          invokeTimeout = 0ULL;
    uint64_t          rxCount = 0ULL;
    uint64_t          txCount = 0ULL;
    uint64_t          iosurfImports = 0ULL;
};

struct AneTraceEntry {
    int32_t  pid;
    uint32_t ucType;
    uint32_t selector;
    uint32_t scalarInCnt;
    uint32_t structInSz;
    uint32_t structOutSz;
    uint8_t  isAsync;
};

struct AneTraceState {
    IOLock       *lock = nullptr;
    uint32_t      opens = 0u;
    uint32_t      closes = 0u;
    uint32_t      calls = 0u;
    uint32_t      wrIdx = 0u;
    AneTraceEntry ring[32]{};
};

static AneTraceState    gAneTrace{};
static volatile int32_t gCdspCoherent = 0;
static uint64_t         gSurfCleanNs = 0ULL;
static uint64_t         gSurfCleanCount = 0ULL;
static uint64_t         gGraphInputNs[3]{};
static uint64_t         gGraphInputCount[3]{};

enum {
    ANE_SLOT_FREE      = 0u,
    ANE_SLOT_PENDING   = 1u,
    ANE_SLOT_INFLIGHT  = 2u,
    ANE_SLOT_DONE      = 3u,
    ANE_SLOT_PREPARING = 4u,
    ANE_SLOT_ABANDONED = 5u,
};

#define PIANO_ANE_BRIDGE_SLOTS 32u

struct AneEvents {
    static constexpr uint32_t capacity = 64u;
    uint32_t waits = 0, signals = 0, completed = 0;
    OSObject *objects[capacity]{};
    uint64_t values[capacity]{};

    ~AneEvents() {
        for (auto *obj : objects) if (obj) obj->release();
    }

    IOReturn prepare(uint64_t addr, task_t task, uint64_t deadline) {
        if (!addr) return kIOReturnSuccess;
        uint32_t counts[2]{};
        if (!task || addr > UINT64_MAX - sizeof(counts) - 2 * capacity * 48u ||
            copyin(addr, counts, sizeof(counts))) return kIOReturnVMError;
        if (counts[0] > capacity || counts[1] > capacity) return kIOReturnBadArgument;
        waits = counts[0];
        signals = counts[1];
        for (uint32_t i = 0; i < waits + signals; ++i) {
            const uint32_t index = i < waits ? i : capacity + i - waits;
            struct { uint32_t port, reserved; uint64_t value; } entry{};
            if (copyin(addr + sizeof(counts) + index * 48u, &entry, sizeof(entry)))
                return kIOReturnVMError;
            OSObject *obj = pianoSharedEventRetainFromTask(task, entry.port);
            if (!obj) return kIOReturnBadArgument;
            if (i >= waits) {
                objects[i - waits] = obj;
                values[i - waits] = entry.value;
                continue;
            }
            while (pianoSharedEventCompleted(obj) < entry.value) {
                if (mach_absolute_time() >= deadline) {
                    obj->release();
                    return kIOReturnTimeout;
                }
                IOSleep(1);
            }
            obj->release();
        }
        return kIOReturnSuccess;
    }

    void signal() {
        for (uint32_t i = 0; i < signals; ++i) {
            pianoSharedEventSignalCompleted(objects[i], values[i]);
            ++completed;
        }
    }
};

struct AneBridgeSlot {
    uint32_t             state;
    uint8_t              doneEvt;
    PianoCdspUserClient *worker;
    PianoCdspAneReq      req;
    PianoCdspAneResp     resp;
};

struct AneBridgeState {
    IOLock       *lock;
    uint32_t      activeWorkers;
    uint64_t      nextReqId;
    uint8_t       pendingEvt;
    AneBridgeSlot slots[PIANO_ANE_BRIDGE_SLOTS];
};

static AneBridgeState   *gAneBridge = nullptr;
static volatile uint32_t gAneBridgeInit = 0u;

static AneBridgeState *ensureAneBridge()
{
    if (__atomic_load_n(&gAneBridgeInit, __ATOMIC_ACQUIRE) == 2u)
        return gAneBridge;
    uint32_t expected = 0u;
    if (__atomic_compare_exchange_n(&gAneBridgeInit, &expected, 1u, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        auto *st = static_cast<AneBridgeState *>(IOMalloc(sizeof(AneBridgeState)));
        if (st) {
            bzero(st, sizeof(*st));
            st->lock = IOLockAlloc();
            st->nextReqId = 1ULL;
            if (st->lock) {
                gAneBridge = st;
                __atomic_store_n(&gAneBridgeInit, 2u, __ATOMIC_RELEASE);
                return gAneBridge;
            }
            IOFree(st, sizeof(AneBridgeState));
        }
        __atomic_store_n(&gAneBridgeInit, 0u, __ATOMIC_RELEASE);
        return nullptr;
    }
    while (__atomic_load_n(&gAneBridgeInit, __ATOMIC_ACQUIRE) == 1u) {
        IOSleep(1);
    }
    return gAneBridge;
}

struct ListenerOpenFd {
    bool     used;
    uint8_t  kind; /* 1=vfs_ro, 2=const_mem */
    void    *vfsHandle;
    uint64_t size;
    uint64_t pos;
    const uint8_t *constPtr;
};

struct ListenerState {
    volatile bool     started = false;
    volatile bool     running = false;
    int32_t           stage = 0; /* 0=idle, 1=smmu, 2=attached, 3=reg, 4=init2, 5=loop */
    int32_t           lastErr = 0;
    uint32_t          calls = 0u;
    uint32_t          opensOk = 0u;
    uint32_t          opensMiss = 0u;
    char              lastPath[96]{};
    char              firstMiss[96]{};

    piano_cdsp_smmu::CdspSmmuContext smmu{};
    IOBufferMemoryDescriptor *ctrlMd = nullptr;
    uint8_t          *ctrlVa = nullptr;
    uint64_t          ctrlIova = 0ULL;
    uint8_t          *inWire = nullptr;
    uint8_t          *outWire = nullptr;
    ListenerOpenFd   *fds = nullptr;
};

static MuxState      gMux{};
static ListenerState gListener{};
static PianoCdsp    *gPublishedSvc = nullptr;
static uint32_t      gBootMode = 0u;

static void kickPoller()
{
    __atomic_fetch_add(&gMux.pollEpoch, 1u, __ATOMIC_RELEASE);
    thread_wakeup(reinterpret_cast<event_t>(const_cast<uint32_t *>(&gMux.pollEpoch)));
}

static void onGlinkState(void *, QcomGlinkChannel *, int up)
{
    piano_cdsp_pas::gPas.glinkChanUp = (up != 0);
    IOLog("[piano-cdsp] GLINK channel fastrpcglink-apps-dsp -> %s\n", up ? "UP" : "DOWN");
    if (gPublishedSvc) gPublishedSvc->publishStatusProperties();
    kickPoller();
}

static void onGlinkRx(void *, QcomGlinkChannel *, const uint8_t *data, uint32_t length)
{
    __atomic_fetch_add(&gMux.rxCount, 1ULL, __ATOMIC_RELAXED);
    PianoCdspRsp rsp{};
    if (piano_cdsp_parse_rsp(data, length, &rsp) != 0)
        return;

    for (uint32_t i = 0; i < kMaxPendingRpcs; ++i) {
        PendingInvoke &s = gMux.slots[i];
        if (__atomic_load_n(&s.used, __ATOMIC_ACQUIRE) && s.ctx == rsp.ctx) {
            s.rsp = rsp;
            __atomic_store_n(&s.done, 1u, __ATOMIC_RELEASE);
            thread_wakeup(reinterpret_cast<event_t>(const_cast<uint32_t *>(&s.done)));
            return;
        }
    }
}

static const QcomGlinkClient kCdspGlinkClient = {
    onGlinkState,
    onGlinkRx,
};

static void glinkPollerThread(void *, wait_result_t)
{
    thread_set_thread_name(current_thread(), "piano-cdsp-glink");
    IOLog("[piano-cdsp] GLINK poller thread started\n");
    uint32_t activeLoops = 0u;

    while (!__atomic_load_n(&gMux.stopPoller, __ATOMIC_ACQUIRE)) {
        bool pumped = false;
        if (piano_cdsp_pas::gPas.glinkChanUp && gMux.lock) {
            IOLockLock(gMux.lock);
            int did = 0;
            for (int i = 0; i < 16; ++i) {
                int r = qcom_glink_poll(&piano_cdsp_pas::gPas.glink);
                if (r <= 0) break;
                did += r;
            }
            IOLockUnlock(gMux.lock);
            pumped = (did > 0);
        }

        const uint32_t fg = __atomic_load_n(&gMux.activeForeground, __ATOMIC_ACQUIRE);
        if (fg > 0u) {
            if (pumped) {
                activeLoops = 0u;
                continue;
            }
            if (activeLoops < 100u) {
                IODelay(20);
                ++activeLoops;
                continue;
            }
            IOSleep(1);
            continue;
        }

        activeLoops = 0u;
        uint64_t dl = 0;
        clock_interval_to_deadline(5u, NSEC_PER_MSEC, &dl);
        assert_wait_deadline(reinterpret_cast<event_t>(const_cast<uint32_t *>(&gMux.pollEpoch)),
                             THREAD_UNINT, dl);
        if (__atomic_load_n(&gMux.activeForeground, __ATOMIC_ACQUIRE) > 0u ||
            __atomic_load_n(&gMux.stopPoller, __ATOMIC_ACQUIRE)) {
            clear_wait(current_thread(), THREAD_AWAKENED);
        } else {
            thread_block(THREAD_CONTINUE_NULL);
        }
    }

    __atomic_store_n(&gMux.pollerStarted, false, __ATOMIC_RELEASE);
}

static void ensurePollerStarted()
{
    if (__atomic_exchange_n(&gMux.pollerStarted, true, __ATOMIC_ACQ_REL))
        return;
    __atomic_store_n(&gMux.stopPoller, false, __ATOMIC_RELEASE);
    thread_t th = THREAD_NULL;
    if (kernel_thread_start(glinkPollerThread, nullptr, &th) == KERN_SUCCESS && th != THREAD_NULL)
        thread_deallocate(th);
    else
        __atomic_store_n(&gMux.pollerStarted, false, __ATOMIC_RELEASE);
}

static inline int32_t currentFastRpcTid()
{
    const uintptr_t th = reinterpret_cast<uintptr_t>(current_thread());
    const int32_t tid = static_cast<int32_t>((th >> 4) & 0x7FFFFFFFu);
    return (tid != 0) ? tid : 1;
}

static int muxSubmitInvoke(bool isForeground, bool stopOnRootExit,
                           uint32_t pdMode, int32_t tid,
                           uint8_t *ctrlVa, uint64_t ctrlIova, uint32_t ctrlCap,
                           int32_t clientId, uint32_t handle, uint32_t sc,
                           const PianoCdspPackArg *args,
                           uint32_t timeoutMs,
                           int32_t *outDspRet)
{
    if (!gMux.lock || !piano_cdsp_pas::gPas.glinkChanUp || !piano_cdsp_pas::gPas.frpcChan)
        return -ENOTCONN;

    if (isForeground)
        __atomic_fetch_add(&gMux.activeForeground, 1u, __ATOMIC_RELEASE);

    int slotIdx = -1;
    uint64_t ctx = 0ULL;
    IOLockLock(gMux.lock);
    for (uint32_t i = 0; i < kMaxPendingRpcs; ++i) {
        if (__atomic_load_n(&gMux.slots[i].used, __ATOMIC_ACQUIRE) == 0u) {
            slotIdx = static_cast<int>(i);
            const uint64_t seq = gMux.nextSeq++;
            ctx = (seq << 16)
                | ((static_cast<uint64_t>(i + 1u) & 0xFFULL) << 8)
                | (static_cast<uint64_t>(pdMode) & 0xFFULL);
            gMux.slots[i].ctx = ctx;
            gMux.slots[i].ownerClientId = clientId;
            __atomic_store_n(&gMux.slots[i].done, 0u, __ATOMIC_RELEASE);
            __atomic_store_n(&gMux.slots[i].used, 1u, __ATOMIC_RELEASE);
            break;
        }
    }
    if (slotIdx < 0) {
        IOLockUnlock(gMux.lock);
        if (isForeground)
            __atomic_fetch_sub(&gMux.activeForeground, 1u, __ATOMIC_RELEASE);
        return -EBUSY;
    }

    PianoCdspPackLayout layout{};
    PianoCdspMsg msg{};
    const int prc = piano_cdsp_pack_invoke(ctrlVa, ctrlIova, ctrlCap,
                                           clientId, (tid != 0) ? tid : 1, ctx,
                                           handle, sc, args, &layout, &msg);
    if (prc != 0) {
        __atomic_store_n(&gMux.slots[slotIdx].used, 0u, __ATOMIC_RELEASE);
        IOLockUnlock(gMux.lock);
        if (isForeground)
            __atomic_fetch_sub(&gMux.activeForeground, 1u, __ATOMIC_RELEASE);
        return prc;
    }

    if (__atomic_load_n(&gCdspCoherent, __ATOMIC_ACQUIRE) != 0) {
        __asm__ volatile("dsb ish" ::: "memory");
    } else {
        piano_cdsp_smmu::cleanDcache(ctrlVa, layout.aligned_size);
    }

    int sendRc = QcomGlinkAgain;
    for (unsigned attempt = 0; attempt < 200u; ++attempt) {
        sendRc = qcom_glink_send(&piano_cdsp_pas::gPas.glink, piano_cdsp_pas::gPas.frpcChan,
                                 &msg, sizeof(msg));
        if (sendRc != QcomGlinkAgain)
            break;
        (void)qcom_glink_poll(&piano_cdsp_pas::gPas.glink);
        IOLockUnlock(gMux.lock);
        IOSleep(2);
        if (!piano_cdsp_pas::gPas.glinkChanUp) {
            IOLockLock(gMux.lock);
            break;
        }
        IOLockLock(gMux.lock);
    }
    if (sendRc == QcomGlinkOk) {
        __atomic_fetch_add(&gMux.txCount, 1ULL, __ATOMIC_RELAXED);
        (void)qcom_glink_poll(&piano_cdsp_pas::gPas.glink);
    }
    IOLockUnlock(gMux.lock);

    if (sendRc != QcomGlinkOk) {
        __atomic_store_n(&gMux.slots[slotIdx].used, 0u, __ATOMIC_RELEASE);
        if (isForeground)
            __atomic_fetch_sub(&gMux.activeForeground, 1u, __ATOMIC_RELEASE);
        __atomic_fetch_add(&gMux.invokeErr, 1ULL, __ATOMIC_RELAXED);
        return -EIO;
    }

    kickPoller();

    PendingInvoke &slot = gMux.slots[slotIdx];
    uint64_t endAbs = 0ULL;
    if (timeoutMs > 0u) {
        uint64_t waitNs = static_cast<uint64_t>(timeoutMs) * 1000000ULL;
        uint64_t ticks = 0;
        nanoseconds_to_absolutetime(waitNs, &ticks);
        endAbs = mach_absolute_time() + ticks;
    }

    bool timedOut = false;
    for (;;) {
        if (__atomic_load_n(&slot.done, __ATOMIC_ACQUIRE) != 0u)
            break;
        if (stopOnRootExit && !__atomic_load_n(&gListener.running, __ATOMIC_ACQUIRE)) {
            timedOut = true;
            break;
        }
        if (timeoutMs > 0u && mach_absolute_time() >= endAbs) {
            timedOut = true;
            break;
        }

        uint64_t dl = 0;
        if (timeoutMs > 0u) {
            dl = endAbs;
        } else {
            clock_interval_to_deadline(200u, NSEC_PER_MSEC, &dl);
        }
        assert_wait_deadline(reinterpret_cast<event_t>(const_cast<uint32_t *>(&slot.done)),
                             THREAD_UNINT, dl);
        if (__atomic_load_n(&slot.done, __ATOMIC_ACQUIRE) != 0u) {
            clear_wait(current_thread(), THREAD_AWAKENED);
            break;
        }
        thread_block(THREAD_CONTINUE_NULL);
    }

    int rc = 0;
    if (!timedOut) {
        __asm__ volatile("dsb sy" ::: "memory");
        piano_cdsp_unpack_outputs(ctrlVa, &layout, args);
        if (outDspRet) *outDspRet = slot.rsp.retval;
        __atomic_fetch_add(&gMux.invokeOk, 1ULL, __ATOMIC_RELAXED);
    } else {
        rc = -ETIMEDOUT;
        __atomic_fetch_add(&gMux.invokeTimeout, 1ULL, __ATOMIC_RELAXED);
    }

    __atomic_store_n(&slot.used, 0u, __ATOMIC_RELEASE);
    if (isForeground)
        __atomic_fetch_sub(&gMux.activeForeground, 1u, __ATOMIC_RELEASE);
    return rc;
}

// ==================== Root PD apps_std Reverse RPC Support ====================

static const char *lookupSoc0Virtual(const char *path)
{
    if (!path) return nullptr;
    if (strcmp(path, "/sys/devices/soc0/soc_id") == 0)        return "618\n";
    if (strcmp(path, "/sys/devices/soc0/family") == 0)        return "Snapdragon\n";
    if (strcmp(path, "/sys/devices/soc0/machine") == 0)       return "SM8750\n";
    if (strcmp(path, "/sys/devices/soc0/serial_number") == 0) return "0x12345678\n";
    if (strcmp(path, "/sys/devices/soc0/revision") == 0)      return "2.0\n";
    return nullptr;
}

static bool resolveCdspDspFile(const char *reqPath, void **outVh, uint64_t *outSz)
{
    if (!reqPath || !*reqPath) return false;

    if (strncmp(reqPath, "/var/run/piano-cdsp/dsp/", 24) == 0 ||
        strncmp(reqPath, "/usr/local/lib/dsp/", 19) == 0) {
        if (piano_cdsp_fw_open(reqPath, outVh, outSz) == 0)
            return true;
    }

    char clean[128];
    strlcpy(clean, reqPath, sizeof(clean));
    if (char *semi = strchr(clean, ';')) *semi = '\0';
    const char *base = strrchr(clean, '/');
    base = base ? (base + 1) : clean;
    if (!*base || strcmp(base, ".") == 0 || strcmp(base, "..") == 0)
        return false;

    char cand[256];
    for (size_t i = 0; i < sizeof(kDspSearchDirs) / sizeof(kDspSearchDirs[0]); ++i) {
        snprintf(cand, sizeof(cand), "%s/%s", kDspSearchDirs[i], base);
        if (piano_cdsp_fw_open(cand, outVh, outSz) == 0)
            return true;
    }
    return false;
}

static int lstAllocFd()
{
    for (uint32_t i = 1; i < kListenerMaxFds; ++i) {
        if (!gListener.fds[i].used) {
            bzero(&gListener.fds[i], sizeof(gListener.fds[i]));
            gListener.fds[i].used = true;
            return static_cast<int>(i);
        }
    }
    return -1;
}

static int lstOpenFile(void *, const char *path, const char *mode)
{
    if (!path || !mode) return -1;
    strlcpy(gListener.lastPath, path, sizeof(gListener.lastPath));
    if (strchr(mode, 'w') || strchr(mode, 'a') || strchr(mode, '+')) {
        gListener.opensMiss++;
        return -1;
    }

    if (const char *v = lookupSoc0Virtual(path)) {
        int fd = lstAllocFd();
        if (fd < 0) return -1;
        gListener.fds[fd].kind = 2u;
        gListener.fds[fd].constPtr = reinterpret_cast<const uint8_t *>(v);
        gListener.fds[fd].size = strlen(v);
        gListener.opensOk++;
        return fd;
    }

    void *vh = nullptr;
    uint64_t sz = 0;
    if (resolveCdspDspFile(path, &vh, &sz) && vh) {
        int fd = lstAllocFd();
        if (fd < 0) { piano_cdsp_fw_close(vh); return -1; }
        gListener.fds[fd].kind = 1u;
        gListener.fds[fd].vfsHandle = vh;
        gListener.fds[fd].size = sz;
        gListener.opensOk++;
        return fd;
    }

    gListener.opensMiss++;
    if (!gListener.firstMiss[0]) strlcpy(gListener.firstMiss, path, sizeof(gListener.firstMiss));
    return -1;
}

static int lstCloseFile(void *, int fd)
{
    if (fd <= 0 || fd >= static_cast<int>(kListenerMaxFds) || !gListener.fds[fd].used) return -1;
    if (gListener.fds[fd].kind == 1u && gListener.fds[fd].vfsHandle)
        piano_cdsp_fw_close(gListener.fds[fd].vfsHandle);
    bzero(&gListener.fds[fd], sizeof(gListener.fds[fd]));
    return 0;
}

static int lstReadFile(void *, int fd, uint8_t *dst, uint32_t cap, uint32_t *outRead, int *outEof)
{
    if (fd <= 0 || fd >= static_cast<int>(kListenerMaxFds) || !gListener.fds[fd].used || !outRead || !outEof)
        return -1;
    ListenerOpenFd &f = gListener.fds[fd];
    if (f.pos >= f.size) {
        *outRead = 0u;
        *outEof = 1;
        return 0;
    }
    const uint64_t avail = f.size - f.pos;
    const uint32_t want = (avail < cap) ? static_cast<uint32_t>(avail) : cap;
    if (want > 0u) {
        if (f.kind == 1u) {
            if (piano_cdsp_fw_read(f.vfsHandle, f.pos, dst, want) != 0) return -1;
        } else if (f.kind == 2u) {
            memcpy(dst, f.constPtr + f.pos, want);
        }
        f.pos += want;
    }
    *outRead = want;
    *outEof = (f.pos >= f.size) ? 1 : 0;
    return 0;
}

static int lstSeekFile(void *, int fd, int32_t off, uint32_t whence)
{
    if (fd <= 0 || fd >= static_cast<int>(kListenerMaxFds) || !gListener.fds[fd].used) return -1;
    ListenerOpenFd &f = gListener.fds[fd];
    int64_t base = (whence == 0u) ? 0 : (whence == 1u ? static_cast<int64_t>(f.pos) : static_cast<int64_t>(f.size));
    if (whence > 2u) return -1;
    int64_t np = base + off;
    if (np < 0) np = 0;
    f.pos = static_cast<uint64_t>(np);
    return 0;
}

static int lstTellFile(void *, int fd, int32_t *outPos)
{
    if (fd <= 0 || fd >= static_cast<int>(kListenerMaxFds) || !gListener.fds[fd].used || !outPos) return -1;
    *outPos = static_cast<int32_t>(gListener.fds[fd].pos);
    return 0;
}

static int lstLenFile(void *, int fd, uint64_t *outLen)
{
    if (fd <= 0 || fd >= static_cast<int>(kListenerMaxFds) || !gListener.fds[fd].used || !outLen) return -1;
    *outLen = gListener.fds[fd].size;
    return 0;
}

static int lstEofFile(void *, int fd, int *outEof)
{
    if (fd <= 0 || fd >= static_cast<int>(kListenerMaxFds) || !gListener.fds[fd].used || !outEof) return -1;
    *outEof = (gListener.fds[fd].pos >= gListener.fds[fd].size) ? 1 : 0;
    return 0;
}

static int lstStatPath(void *, const char *path, PianoFrpcStat *outSt)
{
    if (!path || !outSt) return -1;
    strlcpy(gListener.lastPath, path, sizeof(gListener.lastPath));
    bzero(outSt, sizeof(*outSt));
    if (const char *v = lookupSoc0Virtual(path)) {
        outSt->size = strlen(v);
        outSt->mode = 0100444u;
        outSt->ino = 10u;
        return 0;
    }
    void *vh = nullptr;
    uint64_t sz = 0;
    if (resolveCdspDspFile(path, &vh, &sz) && vh) {
        piano_cdsp_fw_close(vh);
        outSt->size = sz;
        outSt->mode = 0100444u;
        outSt->ino = 50u;
        return 0;
    }
    return -1;
}

static void lstLogCall(void *, uint32_t, uint32_t, uint32_t, const char *, uint32_t) {}

static void rootPdListenerThread(void *, wait_result_t)
{
    thread_set_thread_name(current_thread(), "piano-cdsp-rootpd");
    IOLog("[piano-cdsp] Root PD reverse listener starting\n");

    if (!gListener.inWire)  gListener.inWire  = static_cast<uint8_t *>(IOMallocZero(kListenerInWireCap));
    if (!gListener.outWire) gListener.outWire = static_cast<uint8_t *>(IOMallocZero(kListenerOutWireCap));
    if (!gListener.fds)     gListener.fds     = static_cast<ListenerOpenFd *>(IOMallocZero(sizeof(ListenerOpenFd) * kListenerMaxFds));
    if (!gListener.inWire || !gListener.outWire || !gListener.fds) {
        gListener.lastErr = -ENOMEM;
        gListener.running = false;
        gListener.started = false;
        return;
    }

    if (!gListener.smmu.setup(0)) { /* compute-cb@1 dedicated to Root PD */
        gListener.lastErr = -ENODEV;
        gListener.running = false;
        gListener.started = false;
        IOLog("[piano-cdsp] Root PD SMMU setup failed\n");
        return;
    }

    if (!gListener.ctrlMd) {
        gListener.ctrlMd = IOBufferMemoryDescriptor::inTaskWithOptions(
            kernel_task,
            static_cast<IOOptionBits>(kIODirectionInOut) | kIOMemoryKernelUserShared,
            kListenerDmaBytes, 4096ULL);
        if (!gListener.ctrlMd || gListener.ctrlMd->prepare(kIODirectionInOut) != kIOReturnSuccess) {
            gListener.lastErr = -ENOMEM;
            gListener.running = false;
            gListener.started = false;
            return;
        }
        gListener.ctrlVa = static_cast<uint8_t *>(gListener.ctrlMd->getBytesNoCopy());
        if (!gListener.ctrlVa) {
            gListener.lastErr = -ENOMEM;
            gListener.running = false;
            gListener.started = false;
            return;
        }
        bzero(gListener.ctrlVa, kListenerDmaBytes);
        piano_cdsp_smmu::cleanDcache(gListener.ctrlVa, kListenerDmaBytes);
        uint64_t aligned = 0;
        if (gListener.smmu.mapDescriptor(gListener.ctrlMd, kListenerDmaBytes, 4096u, &gListener.ctrlIova, &aligned) != 0) {
            gListener.lastErr = -EIO;
            gListener.running = false;
            gListener.started = false;
            return;
        }
    }
    gListener.stage = 1;

    int32_t cidArg = kRootPdClientId;
    PianoCdspPackArg attachArgs[1]{};
    attachArgs[0].ptr = &cidArg;
    attachArgs[0].len = sizeof(cidArg);

    int rc = -EIO;
    int32_t dspRet = -1;
    const int32_t rootTid = currentFastRpcTid();
    for (unsigned attempt = 0; attempt < 15u && gListener.running; ++attempt) {
        dspRet = -1;
        rc = muxSubmitInvoke(false, true, PianoCdspPdRoot, rootTid,
                             gListener.ctrlVa, gListener.ctrlIova, kListenerDmaBytes,
                             0, PIANO_CDSP_HANDLE_INIT,
                             piano_cdsp_scalars(0u, PIANO_CDSP_RMID_INIT_ATTACH, 1u, 0u, 0u, 0u),
                             attachArgs, 3000u, &dspRet);
        if (rc == 0 && dspRet == 0) {
            IOLog("[piano-cdsp] INIT_ATTACH(ROOT_PD) OK (attempt %u)\n", attempt + 1u);
            break;
        }
        IOLog("[piano-cdsp] INIT_ATTACH(ROOT_PD) attempt=%u rc=%d dsp=%d (0x%x) fsr=0x%x\n",
              attempt + 1u, rc, dspRet, static_cast<uint32_t>(dspRet), gListener.smmu.readFsr());
        IOSleep(150);
    }
    if (rc != 0 || dspRet != 0) {
        gListener.lastErr = rc ? rc : dspRet;
        gListener.running = false;
        gListener.started = false;
        if (gPublishedSvc) gPublishedSvc->publishStatusProperties();
        return;
    }
    gListener.stage = 2;

    const char kDefMod[] = "adsp_default_listener";
    uint32_t openIn0[2]  = { static_cast<uint32_t>(sizeof(kDefMod)), 128u };
    uint32_t openOut0[2] = { 0u, 0u };
    char dlErr[128]{};
    PianoCdspPackArg openArgs[4]{};
    openArgs[0] = { openIn0, sizeof(openIn0), 0, 0, 0, 0, 0 };
    openArgs[1] = { const_cast<char *>(kDefMod), sizeof(kDefMod), 0, 0, 0, 0, 0 };
    openArgs[2] = { openOut0, sizeof(openOut0), 0, 0, 0, 0, 0 };
    openArgs[3] = { dlErr, sizeof(dlErr), 0, 0, 0, 0, 0 };

    rc = muxSubmitInvoke(false, true, PianoCdspPdRoot, rootTid,
                         gListener.ctrlVa, gListener.ctrlIova, kListenerDmaBytes,
                         kRootPdClientId, PIANO_CDSP_HANDLE_REMOTECTL,
                         piano_cdsp_scalars(0u, 0u, 2u, 2u, 0u, 0u),
                         openArgs, 3000u, &dspRet);
    IOLog("[piano-cdsp] remotectl_open(default_listener) rc=%d dsp=%d h=%u dl=%d\n",
          rc, dspRet, openOut0[0], static_cast<int32_t>(openOut0[1]));
    if (rc == 0 && dspRet == 0 && openOut0[1] == 0u) {
        const uint32_t regHandle = openOut0[0];
        rc = muxSubmitInvoke(false, true, PianoCdspPdRoot, rootTid,
                             gListener.ctrlVa, gListener.ctrlIova, kListenerDmaBytes,
                             kRootPdClientId, regHandle,
                             piano_cdsp_scalars(0u, 0u, 0u, 0u, 0u, 0u),
                             nullptr, 3000u, &dspRet);
        IOLog("[piano-cdsp] adsp_default_listener_register rc=%d dsp=%d\n", rc, dspRet);
        uint32_t clsIn0[2]  = { regHandle, 128u };
        uint32_t clsOut0[1] = { 0u };
        PianoCdspPackArg clsArgs[3]{};
        clsArgs[0] = { clsIn0, sizeof(clsIn0), 0, 0, 0, 0, 0 };
        clsArgs[1] = { clsOut0, sizeof(clsOut0), 0, 0, 0, 0, 0 };
        clsArgs[2] = { dlErr, sizeof(dlErr), 0, 0, 0, 0, 0 };
        (void)muxSubmitInvoke(false, true, PianoCdspPdRoot, rootTid,
                              gListener.ctrlVa, gListener.ctrlIova, kListenerDmaBytes,
                              kRootPdClientId, PIANO_CDSP_HANDLE_REMOTECTL,
                              piano_cdsp_scalars(0u, 1u, 1u, 2u, 0u, 0u),
                              clsArgs, 2000u, &dspRet);
    }
    gListener.stage = 3;

    rc = muxSubmitInvoke(false, true, PianoCdspPdRoot, rootTid,
                         gListener.ctrlVa, gListener.ctrlIova, kListenerDmaBytes,
                         kRootPdClientId, PIANO_CDSP_HANDLE_LISTENER,
                         piano_cdsp_scalars(0u, PIANO_FRPC_LISTENER_INIT2, 0u, 0u, 0u, 0u),
                         nullptr, 3000u, &dspRet);
    IOLog("[piano-cdsp] adsp_listener_init2 rc=%d dsp=%d\n", rc, dspRet);
    if (rc != 0 || dspRet != 0) {
        gListener.lastErr = rc ? rc : dspRet;
        gListener.running = false;
        gListener.started = false;
        if (gPublishedSvc) gPublishedSvc->publishStatusProperties();
        return;
    }
    gListener.stage = 4;

    PianoAppsStdOps ops{};
    ops.open_file  = lstOpenFile;
    ops.close_file = lstCloseFile;
    ops.read_file  = lstReadFile;
    ops.seek_file  = lstSeekFile;
    ops.tell_file  = lstTellFile;
    ops.len_file   = lstLenFile;
    ops.eof_file   = lstEofFile;
    ops.stat_path  = lstStatPath;
    ops.log_call   = lstLogCall;

    uint32_t retRctx = 0u;
    uint32_t retRes = 0xFFFFFFFFu;
    uint32_t retOutLen = 0u;
    gListener.stage = 5;
    if (gPublishedSvc) gPublishedSvc->publishStatusProperties();
    IOLog("[piano-cdsp] *** SM8750 ROOT PD LISTENER LOOP ACTIVE (apps_std ready) ***\n");

    while (gListener.running && piano_cdsp_pas::gPas.glinkChanUp) {
        uint32_t nextIn0[4]  = { retRctx, retRes, retOutLen, kListenerInWireCap };
        uint32_t nextOut0[4] = { 0u, 0u, 0u, 0u };
        PianoCdspPackArg nextArgs[4]{};
        nextArgs[0] = { nextIn0, sizeof(nextIn0), 0, 0, 0, 0, 0 };
        nextArgs[1] = { gListener.outWire, retOutLen, 0, 0, 0, 0, 0 };
        nextArgs[2] = { nextOut0, sizeof(nextOut0), 0, 0, 0, 0, 0 };
        nextArgs[3] = { gListener.inWire, kListenerInWireCap, 0, 0, 0, 0, 0 };

        rc = muxSubmitInvoke(false, true, PianoCdspPdRoot, rootTid,
                             gListener.ctrlVa, gListener.ctrlIova, kListenerDmaBytes,
                             kRootPdClientId, PIANO_CDSP_HANDLE_LISTENER,
                             piano_cdsp_scalars(0u, PIANO_FRPC_LISTENER_NEXT2, 2u, 2u, 0u, 0u),
                             nextArgs, 0u, &dspRet);
        if (rc != 0 || dspRet != 0) {
            gListener.lastErr = rc ? rc : dspRet;
            break;
        }
        const uint32_t rctx    = nextOut0[0];
        const uint32_t rhandle = nextOut0[1];
        const uint32_t rsc     = nextOut0[2];
        const uint32_t rinLen  = nextOut0[3];
        gListener.calls++;

        uint32_t outLen = 0u;
        if (rinLen <= kListenerInWireCap) {
            retRes = piano_frpc_dispatch_reverse(&ops, rhandle, rsc,
                                                 gListener.inWire, rinLen,
                                                 gListener.outWire, kListenerOutWireCap, &outLen);
        } else {
            retRes = PIANO_FRPC_AEE_ENOMEMORY;
        }
        retRctx = rctx;
        retOutLen = outLen;
    }

    gListener.running = false;
    gListener.started = false;
    IOLog("[piano-cdsp] Root PD listener exited (calls=%u ok=%u miss=%u)\n",
          gListener.calls, gListener.opensOk, gListener.opensMiss);
}

static void startRootPdListener()
{
    if (__atomic_exchange_n(&gListener.started, true, __ATOMIC_ACQ_REL))
        return;
    gListener.running = true;
    thread_t th = THREAD_NULL;
    if (kernel_thread_start(rootPdListenerThread, nullptr, &th) == KERN_SUCCESS && th != THREAD_NULL)
        thread_deallocate(th);
    else {
        gListener.running = false;
        gListener.started = false;
    }
}

static int performBringup()
{
    if (__atomic_exchange_n(&piano_cdsp_pas::gPas.running, 1, __ATOMIC_ACQ_REL) != 0)
        return EBUSY;
    ensurePollerStarted();
    int rc = piano_cdsp_pas::bringupSync(&kCdspGlinkClient, nullptr);
    __atomic_store_n(&piano_cdsp_pas::gPas.running, 0, __ATOMIC_RELEASE);
    if (rc == 0)
        startRootPdListener();
    if (gPublishedSvc) gPublishedSvc->publishStatusProperties();
    return rc;
}

static void bootModeWorker(void *, wait_result_t)
{
    thread_set_thread_name(current_thread(), "piano-cdsp-boot");
    IOSleep(2500); /* Let NativeUfs and PianoPower finish early init first */
    if (gBootMode == 1u) {
        (void)piano_cdsp_pas::runSurveyOnly();
        if (gPublishedSvc) gPublishedSvc->publishStatusProperties();
    } else if (gBootMode >= 2u) {
        (void)performBringup();
    }
}

static size_t formatStats(char *buf, size_t cap)
{
    if (!buf || cap == 0u) return 0u;
    int n = snprintf(
        buf, cap,
        "stage=%d glinkUp=%d poller=%d tx=%llu rx=%llu invOk=%llu invErr=%llu invTo=%llu "
        "rootPdStage=%d calls=%u opensOk=%u opensMiss=%u userPds=%u perfCnt=%u cbMask=0x%x "
        "last=\"%s\" miss=\"%s\" iosurfImports=%llu aneOpens=%u aneCalls=%u coherent=%d "
        "planCleanNs=%llu wtCleanNs=%llu surfCleanNs=%llu",
        static_cast<int>(__atomic_load_n(&piano_cdsp_pas::gPas.stage, __ATOMIC_ACQUIRE)),
        piano_cdsp_pas::gPas.glinkChanUp ? 1 : 0,
        __atomic_load_n(&gMux.pollerStarted, __ATOMIC_ACQUIRE) ? 1 : 0,
        static_cast<unsigned long long>(__atomic_load_n(&gMux.txCount, __ATOMIC_RELAXED)),
        static_cast<unsigned long long>(__atomic_load_n(&gMux.rxCount, __ATOMIC_RELAXED)),
        static_cast<unsigned long long>(__atomic_load_n(&gMux.invokeOk, __ATOMIC_RELAXED)),
        static_cast<unsigned long long>(__atomic_load_n(&gMux.invokeErr, __ATOMIC_RELAXED)),
        static_cast<unsigned long long>(__atomic_load_n(&gMux.invokeTimeout, __ATOMIC_RELAXED)),
        static_cast<int>(gListener.stage),
        gListener.calls,
        gListener.opensOk,
        gListener.opensMiss,
        __atomic_load_n(&gMux.activeUserPds, __ATOMIC_RELAXED),
        __atomic_load_n(&gMux.activePerfCount, __ATOMIC_RELAXED),
        piano_cdsp_smmu::gSmmuGlobal.cbUsedMask,
        gListener.lastPath,
        gListener.firstMiss,
        static_cast<unsigned long long>(__atomic_load_n(&gMux.iosurfImports, __ATOMIC_RELAXED)),
        __atomic_load_n(&gAneTrace.opens, __ATOMIC_RELAXED),
        __atomic_load_n(&gAneTrace.calls, __ATOMIC_RELAXED),
        static_cast<int>(__atomic_load_n(&gCdspCoherent, __ATOMIC_ACQUIRE)),
        static_cast<unsigned long long>(__atomic_load_n(&gGraphInputNs[0], __ATOMIC_RELAXED)),
        static_cast<unsigned long long>(__atomic_load_n(&gGraphInputNs[1], __ATOMIC_RELAXED)),
        static_cast<unsigned long long>(__atomic_load_n(&gSurfCleanNs, __ATOMIC_RELAXED)));
    if (n < 0) { buf[0] = '\0'; return 0u; }
    return static_cast<size_t>(n) >= cap ? cap - 1u : static_cast<size_t>(n);
}

static IOService *gIoSurfaceRoot = nullptr;

/* macOS 27.3 IOSurfaceRoot table lookup (same verified offsets as PianoVideoVTHost.cpp: +0xd0/+0xd8/+0x140). */
static OSObject *retainKernelIOSurfaceById(uint32_t surfaceId)
{
    if (!surfaceId) return nullptr;
    IOService *root = __atomic_load_n(&gIoSurfaceRoot, __ATOMIC_ACQUIRE);
    if (!root) {
        OSDictionary *m = IOService::nameMatching("IOSurfaceRoot");
        IOService *cand = m ? IOService::waitForMatchingService(m, 1000000000ULL) : nullptr;
        OSSafeReleaseNULL(m);
        if (!cand) return nullptr;
        IOService *expected = nullptr;
        if (!__atomic_compare_exchange_n(&gIoSurfaceRoot, &expected, cand, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            cand->release();
            root = expected;
        } else {
            root = cand;
        }
    }
    if (!root || root->isInactive() || !root->metaCast("IOSurfaceRoot")) return nullptr;

    const uint8_t *r = reinterpret_cast<const uint8_t *>(root);
    OSObject *found = nullptr;
    IOLock *lock = *reinterpret_cast<IOLock *const *>(r + 0x140u);
    if (lock) {
        IOLockLock(lock);
        OSObject *const *table = *reinterpret_cast<OSObject *const *const *>(r + 0xd0u);
        const uint32_t count = *reinterpret_cast<const uint32_t *>(r + 0xd8u);
        if (table && surfaceId < count) {
            OSObject *o = table[surfaceId];
            if (o && o->metaCast("IOSurface")) {
                const IOSurface *s = reinterpret_cast<const IOSurface *>(o);
                if (pianoCdspSurfID(s) == surfaceId && pianoCdspSurfMemory(s) != nullptr) {
                    o->retain();
                    found = o;
                }
            }
        }
        IOLockUnlock(lock);
    }
    return found;
}

static uint64_t alignUp4k(uint64_t v) { return (v + 4095ULL) & ~4095ULL; }

static void cleanMdCache(IOMemoryDescriptor *md, uint64_t len)
{
    if (!md || !len) return;
    IOMemoryMap *m = md->createMappingInTask(kernel_task, 0, kIOMapAnywhere);
    if (!m) return;
    if (const void *va = reinterpret_cast<const void *>(m->getVirtualAddress())) {
        const uint64_t n = (m->getLength() < len) ? m->getLength() : len;
        piano_cdsp_smmu::cleanDcache(va, static_cast<size_t>(n));
    }
    m->release();
}

static bool cleanMdCacheRange(IOMemoryDescriptor *md, uint64_t offset, uint64_t len)
{
    if (!md || !len) return false;
    IOMemoryMap *map = md->createMappingInTask(kernel_task, 0, kIOMapAnywhere);
    if (!map) return false;
    const auto *base = reinterpret_cast<const uint8_t *>(map->getVirtualAddress());
    const uint64_t bytes = map->getLength();
    const bool valid = base && offset <= bytes && len <= bytes - offset;
    if (valid) {
        const uint64_t line = offset & ~63ULL;
        piano_cdsp_smmu::cleanDcache(base + line, static_cast<size_t>(offset - line + len));
    }
    map->release();
    return valid;
}

} // namespace

// ==================== PianoCdsp IOService ====================

OSDefineMetaClassAndStructors(PianoCdsp, IOService)

void PianoCdsp::publishStatusProperties()
{
    char pasBuf[512]{};
    char statsBuf[1024]{};
    (void)piano_cdsp_pas::formatStatus(pasBuf, sizeof(pasBuf));
    (void)formatStats(statsBuf, sizeof(statsBuf));
    setProperty("PianoCdspPasStatus", pasBuf);
    setProperty("PianoCdspStats", statsBuf);
    setProperty("PianoCdspStage", static_cast<uint64_t>(static_cast<uint32_t>(__atomic_load_n(&piano_cdsp_pas::gPas.stage, __ATOMIC_ACQUIRE))), 32);
    setProperty("PianoCdspGlinkUp", piano_cdsp_pas::gPas.glinkChanUp ? 1ULL : 0ULL, 32);
    setProperty("PianoCdspRootPdStage", static_cast<uint64_t>(static_cast<uint32_t>(gListener.stage)), 32);
}

bool PianoCdsp::start(IOService *provider)
{
    if (!IOService::start(provider))
        return false;

    if (!gMux.lock) gMux.lock = IOLockAlloc();
    piano_cdsp_smmu::initGlobal();

    PE_parse_boot_argn("piano-cdsp", &gBootMode, sizeof(gBootMode));
    uint32_t cohArg = 0u;
    if (PE_parse_boot_argn("piano-cdsp-coherent", &cohArg, sizeof(cohArg)))
        __atomic_store_n(&gCdspCoherent, cohArg ? 1 : 0, __ATOMIC_RELEASE);

    setName("PianoCdsp");
    setProperty("IOClass", "PianoCdsp");
    setProperty("PianoCdspAbiVersion", PIANO_CDSP_ABI_VERSION, 32);
    setProperty("PianoCdspBootMode", gBootMode, 32);
    if (gBootMode == 0u) {
        setProperty("PianoCdspStatus", "disabled (piano-cdsp=0)");
        IOLog("[piano-cdsp] piano-cdsp=0: staying inert (not registering service)\n");
        return true;
    }

    gPublishedSvc = this;
    publishStatusProperties();
    registerService();

    thread_t th = THREAD_NULL;
    if (kernel_thread_start(bootModeWorker, nullptr, &th) == KERN_SUCCESS && th != THREAD_NULL)
        thread_deallocate(th);

    IOLog("[piano-cdsp] PianoCdsp registered on IOResources (SM8750 V79, ABI v%u, piano-cdsp=%u)\n",
          PIANO_CDSP_ABI_VERSION, gBootMode);
    return true;
}

void PianoCdsp::stop(IOService *provider)
{
    if (gPublishedSvc == this) gPublishedSvc = nullptr;
    IOService::stop(provider);
}

IOReturn PianoCdsp::newUserClient(task_t owningTask, void *securityID, UInt32 type,
                                  OSDictionary *properties, IOUserClient **handler)
{
    if (!handler) return kIOReturnBadArgument;
    *handler = nullptr;
    if (gBootMode == 0u) return kIOReturnOffline;
    auto *uc = new PianoCdspUserClient;
    if (!uc) return kIOReturnNoMemory;
    if (!uc->initWithTask(owningTask, securityID, type, properties)) {
        uc->release();
        return kIOReturnError;
    }
    if (!uc->attach(this)) {
        uc->release();
        return kIOReturnError;
    }
    if (!uc->start(this)) {
        uc->detach(this);
        uc->release();
        return kIOReturnError;
    }
    *handler = uc;
    return kIOReturnSuccess;
}

IOReturn PianoCdsp::newUserClient(task_t owningTask, void *securityID, UInt32 type,
                                  IOUserClient **handler)
{
    return newUserClient(owningTask, securityID, type, nullptr, handler);
}

// ==================== PianoCdspUserClient ====================

OSDefineMetaClassAndStructors(PianoCdspUserClient, IOUserClient)

bool PianoCdspUserClient::initWithTask(task_t owningTask, void *securityID, UInt32 type,
                                       OSDictionary *properties)
{
    if (!IOUserClient::initWithTask(owningTask, securityID, type, properties))
        return false;
    fTask = owningTask;
    fLock = IOLockAlloc();
    fBufs = static_cast<ClientBuf *>(IOMallocZero(sizeof(ClientBuf) * kMaxClientBufs));
    return (fLock != nullptr && fBufs != nullptr);
}

bool PianoCdspUserClient::start(IOService *provider)
{
    return IOUserClient::start(provider);
}

bool PianoCdspUserClient::ensureClientSmmu()
{
    if (fSmmuReady) return true;
    /* Reserve compute-cb@2..8,12..14 (skip idx 0 which belongs to Root PD listener) */
    int chosen = -1;
    for (int idx = 1; idx < static_cast<int>(piano_cdsp_smmu::kNumComputeCbs); ++idx) {
        if (fSmmu.setup(idx)) {
            chosen = idx;
            break;
        }
    }
    if (chosen < 0) {
        IOLog("[piano-cdsp] UserClient SMMU setup failed\n");
        return false;
    }

    fCtrlMd = IOBufferMemoryDescriptor::inTaskWithOptions(
        kernel_task,
        static_cast<IOOptionBits>(kIODirectionInOut) | kIOMemoryKernelUserShared,
        kCtrlDmaBytes, 4096ULL);
    if (!fCtrlMd || fCtrlMd->prepare(kIODirectionInOut) != kIOReturnSuccess) {
        fSmmu.teardown();
        return false;
    }
    fCtrlVa = static_cast<uint8_t *>(fCtrlMd->getBytesNoCopy());
    if (!fCtrlVa) {
        fCtrlMd->complete(kIODirectionInOut);
        fCtrlMd->release();
        fCtrlMd = nullptr;
        fSmmu.teardown();
        return false;
    }
    bzero(fCtrlVa, kCtrlDmaBytes);
    piano_cdsp_smmu::cleanDcache(fCtrlVa, kCtrlDmaBytes);

    if (fSmmu.mapDescriptor(fCtrlMd, kCtrlDmaBytes, 4096u, &fCtrlIova, &fCtrlAligned) != 0) {
        fCtrlMd->complete(kIODirectionInOut);
        fCtrlMd->release();
        fCtrlMd = nullptr;
        fCtrlVa = nullptr;
        fSmmu.teardown();
        return false;
    }
    fSmmuReady = true;
    return true;
}

PianoCdspUserClient::ClientBuf *PianoCdspUserClient::allocBufSlotLocked()
{
    for (uint32_t i = 0; i < kMaxClientBufs; ++i) {
        if (!fBufs[i].inUse) return &fBufs[i];
    }
    return nullptr;
}

PianoCdspUserClient::ClientBuf *PianoCdspUserClient::findBufLocked(uint32_t bufId)
{
    if (!bufId) return nullptr;
    for (uint32_t i = 0; i < kMaxClientBufs; ++i) {
        if (fBufs[i].inUse && fBufs[i].bufId == bufId) return &fBufs[i];
    }
    return nullptr;
}

PianoCdspUserClient::ClientBuf *PianoCdspUserClient::findBufByTokenLocked(uint32_t token)
{
    if (!token) return nullptr;
    for (uint32_t i = 0; i < kMaxClientBufs; ++i) {
        if (fBufs[i].inUse && !fBufs[i].imported && fBufs[i].cpuToken == token) return &fBufs[i];
    }
    return nullptr;
}

void PianoCdspUserClient::releaseBufLocked(ClientBuf *buf)
{
    if (!buf || !buf->inUse) return;
    if (buf->dspIova && buf->alignedBytes) {
        fSmmu.unmapIova(buf->dspIova, buf->alignedBytes);
        if (fMappedBytes >= buf->alignedBytes) fMappedBytes -= buf->alignedBytes;
        else fMappedBytes = 0ULL;
    }
    if (buf->md) {
        buf->md->complete(buf->readOnly ? kIODirectionOut : kIODirectionInOut);
        buf->md->release();
        buf->md = nullptr;
    }
    if (buf->retainedSurf) {
        buf->retainedSurf->release();
        buf->retainedSurf = nullptr;
    }
    bzero(buf, sizeof(*buf));
}

int PianoCdspUserClient::acquireCtrlSlot(uint8_t **outVa, uint64_t *outIova)
{
    if (!fLock || !fCtrlVa || !fCtrlIova) return -1;
    for (unsigned attempt = 0; attempt < 2000u; ++attempt) {
        IOLockLock(fLock);
        for (uint32_t i = 0; i < kCtrlSlotCount; ++i) {
            if ((fCtrlSlotMask & (1u << i)) == 0u) {
                fCtrlSlotMask |= (1u << i);
                IOLockUnlock(fLock);
                const uint64_t off = static_cast<uint64_t>(i) * kCtrlSlotBytes;
                if (outVa) *outVa = fCtrlVa + off;
                if (outIova) *outIova = fCtrlIova + off;
                return static_cast<int>(i);
            }
        }
        IOLockUnlock(fLock);
        IOSleep(1);
    }
    return -1;
}

void PianoCdspUserClient::releaseCtrlSlot(int slotIdx)
{
    if (!fLock || slotIdx < 0 || static_cast<uint32_t>(slotIdx) >= kCtrlSlotCount) return;
    IOLockLock(fLock);
    fCtrlSlotMask &= ~(1u << static_cast<uint32_t>(slotIdx));
    IOLockUnlock(fLock);
}

bool PianoCdspUserClient::enterCall()
{
    if (!fLock) return false;
    IOLockLock(fLock);
    if (fClosing || fCleanedUp) {
        IOLockUnlock(fLock);
        return false;
    }
    ++fInFlightCalls;
    IOLockUnlock(fLock);
    return true;
}

void PianoCdspUserClient::leaveCall()
{
    if (!fLock) return;
    IOLockLock(fLock);
    if (fInFlightCalls > 0u) {
        --fInFlightCalls;
        if (fInFlightCalls == 0u)
            IOLockWakeup(fLock, &fInFlightCalls, true);
    }
    IOLockUnlock(fLock);
}

struct CdspCallGuard {
    PianoCdspUserClient *uc;
    bool entered;
    explicit CdspCallGuard(PianoCdspUserClient *c) : uc(c), entered(c->enterCall()) {}
    ~CdspCallGuard() { if (entered) uc->leaveCall(); }
};

void PianoCdspUserClient::cleanupClient()
{
    if (!fLock) return;
    IOLockLock(fLock);
    if (fCleanedUp) {
        IOLockUnlock(fLock);
        return;
    }
    fClosing = true;
    __atomic_store_n(&fWorkerClosed, true, __ATOMIC_RELEASE);
    const int32_t wakeCid = fClientId;
    IOLockUnlock(fLock);

    /* Wake any blocked callers BEFORE waiting for fInFlightCalls == 0 to avoid deadlock. */
    if (wakeCid != 0 && gMux.lock) {
        IOLockLock(gMux.lock);
        for (uint32_t i = 0; i < kMaxPendingRpcs; ++i) {
            PendingInvoke &s = gMux.slots[i];
            if (__atomic_load_n(&s.used, __ATOMIC_ACQUIRE) != 0u &&
                __atomic_load_n(&s.done, __ATOMIC_ACQUIRE) == 0u &&
                s.ownerClientId == wakeCid) {
                s.rsp.ctx = s.ctx;
                s.rsp.retval = -ECONNRESET;
                __atomic_store_n(&s.done, 1u, __ATOMIC_RELEASE);
                thread_wakeup(reinterpret_cast<event_t>(const_cast<uint32_t *>(&s.done)));
            }
        }
        IOLockUnlock(gMux.lock);
    }

    if (__atomic_load_n(&gAneBridgeInit, __ATOMIC_ACQUIRE) == 2u) {
        AneBridgeState *br = gAneBridge;
        IOLockLock(br->lock);
        if (fIsAneWorker) {
            fIsAneWorker = false;
            --br->activeWorkers;
            for (auto &slot : br->slots) {
                if (slot.worker == this) {
                    slot.worker = nullptr;
                    if (slot.state == ANE_SLOT_ABANDONED) {
                        slot.state = ANE_SLOT_FREE;
                        continue;
                    }
                } else if (br->activeWorkers || slot.state != ANE_SLOT_PENDING) {
                    continue;
                }
                bzero(&slot.resp, sizeof(slot.resp));
                slot.resp.reqId = slot.req.reqId;
                slot.resp.kr = kIOReturnAborted;
                slot.state = ANE_SLOT_DONE;
                IOLockWakeup(br->lock, &slot.doneEvt, true);
            }
        }
        IOLockWakeup(br->lock, &br->pendingEvt, true);
        IOLockUnlock(br->lock);
    }

    IOLockLock(fLock);
    while (fInFlightCalls > 0u) {
        IOLockSleep(fLock, &fInFlightCalls, THREAD_UNINT);
    }
    if (fCleanedUp) {
        IOLockUnlock(fLock);
        return;
    }
    fCleanedUp = true;
    const bool dropPerf = fPerfVoted;
    fPerfVoted = false;
    IOLockUnlock(fLock);

    if (dropPerf) {
        uint32_t prev = __atomic_load_n(&gMux.activePerfCount, __ATOMIC_ACQUIRE);
        while (prev > 0u) {
            if (__atomic_compare_exchange_n(&gMux.activePerfCount, &prev, prev - 1u,
                                            true, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                if (prev == 1u)
                    piano_cdsp_pas::voteNspPerf(false, 0u);
                break;
            }
        }
    }

    if (fHasPd && fClientId != 0 && piano_cdsp_pas::gPas.glinkChanUp && fCtrlVa && fCtrlIova) {
        const int32_t relCid = fClientId;
        if (fPdMode == PianoCdspPdUser) {
            uint8_t *slotVa = nullptr;
            uint64_t slotIova = 0ULL;
            const int cslot = acquireCtrlSlot(&slotVa, &slotIova);
            if (cslot >= 0) {
                int32_t relArgVal = relCid;
                int32_t dspRet = 0;
                PianoCdspPackArg relArg = { &relArgVal, sizeof(relArgVal), 0, 0, 0, 0, 0 };
                const int rc = muxSubmitInvoke(true, false, fPdMode, currentFastRpcTid(),
                                               slotVa, slotIova, kCtrlSlotBytes,
                                               0, PIANO_CDSP_HANDLE_INIT,
                                               piano_cdsp_scalars(0u, PIANO_CDSP_RMID_INIT_RELEASE, 1u, 0u, 0u, 0u),
                                               &relArg, 2000u, &dspRet);
                IOLog("[piano-cdsp] INIT_RELEASE cid=%d pd=%u rc=%d dsp=%d (0x%x)\n",
                      relCid, fPdMode, rc, dspRet, static_cast<uint32_t>(dspRet));
                releaseCtrlSlot(cslot);
            }
        }
        if (gMux.lock) {
            IOLockLock(gMux.lock);
            for (uint32_t i = 0; i < kMaxPendingRpcs; ++i) {
                PendingInvoke &s = gMux.slots[i];
                if (__atomic_load_n(&s.used, __ATOMIC_ACQUIRE) != 0u &&
                    __atomic_load_n(&s.done, __ATOMIC_ACQUIRE) == 0u &&
                    s.ownerClientId == relCid) {
                    s.rsp.ctx = s.ctx;
                    s.rsp.retval = -ECONNRESET;
                    __atomic_store_n(&s.done, 1u, __ATOMIC_RELEASE);
                    thread_wakeup(reinterpret_cast<event_t>(const_cast<uint32_t *>(&s.done)));
                }
            }
            IOLockUnlock(gMux.lock);
        }
        fHasPd = false;
        fClientId = 0;
    }

    if (fCountsUserPd) {
        fCountsUserPd = false;
        __atomic_fetch_sub(&gMux.activeUserPds, 1u, __ATOMIC_ACQ_REL);
    }

    for (unsigned w = 0; w < 100u; ++w) {
        IOLockLock(fLock);
        const uint32_t mask = fCtrlSlotMask;
        IOLockUnlock(fLock);
        if (mask == 0u) break;
        IOSleep(5);
    }

    if (fBufs) {
        IOLockLock(fLock);
        for (uint32_t i = 0; i < kMaxClientBufs; ++i) {
            if (fBufs[i].inUse) releaseBufLocked(&fBufs[i]);
        }
        IOLockUnlock(fLock);
    }

    if (fInitIova && fInitAligned) { fSmmu.unmapIova(fInitIova, fInitAligned); fInitIova = 0ULL; }
    if (fInitMd) { fInitMd->complete(kIODirectionInOut); fInitMd->release(); fInitMd = nullptr; }

    if (fShellIova && fShellAligned) { fSmmu.unmapIova(fShellIova, fShellAligned); fShellIova = 0ULL; }
    if (fShellMd) {
        fShellMd->complete(fShellRo ? kIODirectionOut : kIODirectionInOut);
        fShellMd->release();
        fShellMd = nullptr;
    }

    if (fCtrlIova && fCtrlAligned) { fSmmu.unmapIova(fCtrlIova, fCtrlAligned); fCtrlIova = 0ULL; }
    if (fCtrlMd) { fCtrlMd->complete(kIODirectionInOut); fCtrlMd->release(); fCtrlMd = nullptr; }
    fCtrlVa = nullptr;

    if (fSmmuReady) {
        fSmmu.teardown();
        fSmmuReady = false;
    }
}

void PianoCdspUserClient::stop(IOService *provider)
{
    cleanupClient();
    if (fBufs) { IOFree(fBufs, sizeof(ClientBuf) * kMaxClientBufs); fBufs = nullptr; }
    if (fLock) { IOLockFree(fLock); fLock = nullptr; }
    IOUserClient::stop(provider);
}

IOReturn PianoCdspUserClient::clientClose()
{
    cleanupClient();
    terminate();
    return kIOReturnSuccess;
}

IOReturn PianoCdspUserClient::clientMemoryForType(UInt32 type, IOOptionBits *options,
                                                  IOMemoryDescriptor **memory)
{
    if (!options || !memory) return kIOReturnBadArgument;
    if (!fLock || !fBufs) return kIOReturnNotReady;

    CdspCallGuard guard(this);
    if (!guard.entered) return kIOReturnNotOpen;

    IOLockLock(fLock);
    ClientBuf *buf = findBufByTokenLocked(type);
    if (!buf || !buf->md) {
        IOLockUnlock(fLock);
        return kIOReturnNotFound;
    }
    buf->md->retain();
    *memory = buf->md;
    *options = kIOMapCopybackCache;
    IOLockUnlock(fLock);
    return kIOReturnSuccess;
}

IOReturn PianoCdspUserClient::handleGetInfo(IOExternalMethodArguments *args)
{
    if (!args->structureOutput || args->structureOutputSize < sizeof(PianoCdspInfo))
        return kIOReturnBadArgument;
    auto *out = static_cast<PianoCdspInfo *>(args->structureOutput);
    bzero(out, sizeof(*out));
    out->abiVersion  = PIANO_CDSP_ABI_VERSION;
    out->cdspReady   = (__atomic_load_n(&piano_cdsp_pas::gPas.stage, __ATOMIC_ACQUIRE) == piano_cdsp_pas::StGlinkUp) ? 1u : 0u;
    out->glinkUp     = piano_cdsp_pas::gPas.glinkChanUp ? 1u : 0u;
    out->cbReg       = fSmmu.cbReg;
    out->smmuBank    = fSmmu.bank;
    out->sid         = fSmmu.primarySid;
    out->pdMode      = fPdMode;
    out->clientId    = fClientId;
    out->invokeCount = __atomic_load_n(&gMux.invokeOk, __ATOMIC_RELAXED);
    out->mappedBytes = fMappedBytes;
    args->structureOutputSize = sizeof(*out);
    return kIOReturnSuccess;
}

IOReturn PianoCdspUserClient::handleInitAttach(IOExternalMethodArguments *args)
{
    if (args->structureInputSize != sizeof(PianoCdspAttachArgs) ||
        args->structureOutputSize < sizeof(PianoCdspAttachArgs) ||
        !args->structureInput || !args->structureOutput)
        return kIOReturnBadArgument;
    if (fHasPd) return kIOReturnBusy;
    if (!piano_cdsp_pas::gPas.glinkChanUp) return kIOReturnNotReady;
    if (!ensureClientSmmu()) return kIOReturnNoResources;

    const auto *in = static_cast<const PianoCdspAttachArgs *>(args->structureInput);
    auto *out = static_cast<PianoCdspAttachArgs *>(args->structureOutput);
    bzero(out, sizeof(*out));
    out->pd = in->pd;

    if (in->pd == PianoCdspPdRoot) {
        int32_t cid = kRootPdClientId;
        out->clientId = cid;
        out->dspRet = 0;
        fClientId = cid;
        fPdMode = PianoCdspPdRoot;
        fHasPd = true;
        args->structureOutputSize = sizeof(*out);
        return kIOReturnSuccess;
    }
    return kIOReturnUnsupported;
}

IOReturn PianoCdspUserClient::handleInitCreate(IOExternalMethodArguments *args)
{
    if (current_task() != fTask ||
        clientHasPrivilege((void *)fTask, kIOClientPrivilegeAdministrator) != kIOReturnSuccess)
        return kIOReturnNotPrivileged;
    if (args->structureInputSize != sizeof(PianoCdspCreateArgs) ||
        args->structureOutputSize < sizeof(PianoCdspCreateArgs) ||
        !args->structureInput || !args->structureOutput)
        return kIOReturnBadArgument;
    if (fHasPd) return kIOReturnBusy;
    if (!piano_cdsp_pas::gPas.glinkChanUp) return kIOReturnNotReady;

    const auto *in = static_cast<const PianoCdspCreateArgs *>(args->structureInput);
    auto *out = static_cast<PianoCdspCreateArgs *>(args->structureOutput);
    *out = *in;

    if (!in->shellUserVa || !in->shellLen || in->shellLen > 8u * 1024u * 1024u)
        return kIOReturnBadArgument;

    /* Enforce concurrent User PD limit (<= 4) */
    uint32_t curPds = __atomic_load_n(&gMux.activeUserPds, __ATOMIC_ACQUIRE);
    for (;;) {
        if (curPds >= kMaxConcurrentUserPds) return kIOReturnNoResources;
        if (__atomic_compare_exchange_n(&gMux.activeUserPds, &curPds, curPds + 1u,
                                        true, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            break;
    }
    auto releasePdQuota = [&]() {
        __atomic_fetch_sub(&gMux.activeUserPds, 1u, __ATOMIC_ACQ_REL);
    };

    if (!ensureClientSmmu()) {
        releasePdQuota();
        return kIOReturnNoResources;
    }

    const uint64_t shellAligned = alignUp4k(in->shellLen);
    bool shellRo = true;
    IOMemoryDescriptor *smd = IOMemoryDescriptor::withAddressRange(
        static_cast<mach_vm_address_t>(in->shellUserVa),
        static_cast<mach_vm_size_t>(shellAligned),
        kIODirectionOut, fTask);
    if (!smd || smd->prepare(kIODirectionOut) != kIOReturnSuccess) {
        if (smd) smd->release();
        smd = IOMemoryDescriptor::withAddressRange(
            static_cast<mach_vm_address_t>(in->shellUserVa),
            static_cast<mach_vm_size_t>(shellAligned),
            kIODirectionInOut, fTask);
        if (!smd || smd->prepare(kIODirectionInOut) != kIOReturnSuccess) {
            if (smd) smd->release();
            releasePdQuota();
            return kIOReturnVMError;
        }
        shellRo = false;
    }
    cleanMdCache(smd, shellAligned);

    uint64_t sIova = 0, sAl = 0;
    if (fSmmu.mapDescriptor(smd, shellAligned, 4096u, &sIova, &sAl) != 0) {
        smd->complete(shellRo ? kIODirectionOut : kIODirectionInOut);
        smd->release();
        releasePdQuota();
        return kIOReturnNoMemory;
    }

    uint64_t initReq = in->initMemBytes;
    const uint64_t minInit = (static_cast<uint64_t>(in->shellLen) * 4ULL > (4ULL << 20))
                           ? (static_cast<uint64_t>(in->shellLen) * 4ULL) : (4ULL << 20);
    if (initReq < minInit) initReq = minInit;
    if (initReq > (32ULL << 20)) initReq = (32ULL << 20);
    const uint64_t initAligned = (initReq + 0xFFFFFULL) & ~0xFFFFFULL;

    IOBufferMemoryDescriptor *imd = IOBufferMemoryDescriptor::inTaskWithOptions(
        TASK_NULL,
        static_cast<IOOptionBits>(kIODirectionInOut) | kIOMemoryMapperNone | kIOMemoryPageable,
        initAligned, 4096ULL);
    if (!imd || imd->prepare(kIODirectionInOut) != kIOReturnSuccess) {
        if (imd) imd->release();
        fSmmu.unmapIova(sIova, sAl);
        smd->complete(shellRo ? kIODirectionOut : kIODirectionInOut);
        smd->release();
        releasePdQuota();
        return kIOReturnNoMemory;
    }
    cleanMdCache(imd, initAligned);

    uint64_t iIova = 0, iAl = 0;
    if (fSmmu.mapDescriptor(imd, initAligned, 0x200000u, &iIova, &iAl) != 0) {
        imd->complete(kIODirectionInOut);
        imd->release();
        fSmmu.unmapIova(sIova, sAl);
        smd->complete(shellRo ? kIODirectionOut : kIODirectionInOut);
        smd->release();
        releasePdQuota();
        return kIOReturnNoMemory;
    }

    IOLockLock(gMux.lock);
    const int32_t cid = gMux.nextUserClientId++;
    if (gMux.nextUserClientId > 0x7FFF0000) gMux.nextUserClientId = 100;
    IOLockUnlock(gMux.lock);

    char commBuf[32]{};
    if (in->comm[0]) strlcpy(commBuf, in->comm, sizeof(commBuf));
    else proc_selfname(commBuf, sizeof(commBuf));
    const uint32_t nameLen = static_cast<uint32_t>(strnlen(commBuf, 31)) + 1u;

    struct __attribute__((packed)) {
        int32_t  client_id;
        uint32_t namelen;
        uint32_t filelen;
        uint32_t pageslen;
        uint32_t attrs;
        uint32_t siglen;
    } initHdr = {
        cid,
        nameLen,
        in->shellLen,
        1u,
        in->attrs,
        in->sigLen,
    };

    struct __attribute__((packed)) {
        uint64_t addr;
        uint64_t size;
    } initPage = { iIova, iAl };

    PianoCdspPackArg createArgs[4]{};
    createArgs[0] = { &initHdr, sizeof(initHdr), 0, 0, 0, 0, 0 };
    createArgs[1] = { commBuf, nameLen, 0, 0, 0, 0, 0 };
    createArgs[2] = { nullptr, in->shellLen, sIova, sAl, 0, 0, 1 };
    createArgs[3] = { &initPage, sizeof(initPage), 0, 0, 0, 0, 0 };

    uint8_t *slotVa = nullptr;
    uint64_t slotIova = 0ULL;
    const int cslot = acquireCtrlSlot(&slotVa, &slotIova);
    int rc = -EBUSY;
    int32_t dspRet = -1;
    if (cslot >= 0) {
        rc = muxSubmitInvoke(true, false, PianoCdspPdUser, currentFastRpcTid(),
                             slotVa, slotIova, kCtrlSlotBytes,
                             0, PIANO_CDSP_HANDLE_INIT,
                             piano_cdsp_scalars(0u, PIANO_CDSP_RMID_INIT_CREATE_ATTR, 4u, 0u, 0u, 0u),
                             createArgs, 8000u, &dspRet);
        releaseCtrlSlot(cslot);
    }

    if (rc != 0 || dspRet != 0) {
        IOLog("[piano-cdsp] INIT_CREATE_ATTR failed cid=%d comm=%s rc=%d dsp=0x%x fsr=0x%x\n",
              cid, commBuf, rc, static_cast<uint32_t>(dspRet), fSmmu.readFsr());
        fSmmu.unmapIova(iIova, iAl);
        imd->complete(kIODirectionInOut);
        imd->release();
        fSmmu.unmapIova(sIova, sAl);
        smd->complete(shellRo ? kIODirectionOut : kIODirectionInOut);
        smd->release();
        releasePdQuota();
        out->dspRet = (rc != 0) ? rc : dspRet;
        out->clientId = 0;
        args->structureOutputSize = sizeof(*out);
        return (rc != 0) ? kIOReturnTimeout : kIOReturnSuccess;
    }

    fShellMd      = smd;
    fShellIova    = sIova;
    fShellAligned = sAl;
    fShellRo      = shellRo;
    fInitMd       = imd;
    fInitIova     = iIova;
    fInitAligned  = iAl;
    fHasPd        = true;
    fCountsUserPd = true;
    fPdMode       = PianoCdspPdUser;
    fClientId     = cid;

    out->dspRet   = 0;
    out->clientId = cid;
    args->structureOutputSize = sizeof(*out);
    IOLog("[piano-cdsp] User PD created cid=%d comm=%s cb=%u primarySid=0x%x\n",
          cid, commBuf, fSmmu.cbReg, fSmmu.primarySid);
    return kIOReturnSuccess;
}

IOReturn PianoCdspUserClient::handleBufAlloc(IOExternalMethodArguments *args)
{
    if (args->structureInputSize != sizeof(PianoCdspBufAllocIn) ||
        args->structureOutputSize < sizeof(PianoCdspBufAllocOut) ||
        !args->structureInput || !args->structureOutput)
        return kIOReturnBadArgument;
    if (!ensureClientSmmu()) return kIOReturnNoResources;

    const auto *in = static_cast<const PianoCdspBufAllocIn *>(args->structureInput);
    auto *out = static_cast<PianoCdspBufAllocOut *>(args->structureOutput);
    if ((in->flags & PIANO_CDSP_MEM_FLAG_STATIC_RO) && (in->flags & PIANO_CDSP_MEM_FLAG_DSP_ONLY))
        return kIOReturnBadArgument;
    if (!in->size || in->size > 512ULL * 1024ULL * 1024ULL)
        return kIOReturnBadArgument;

    const uint64_t aligned = alignUp4k(in->size);
    const bool wantContig = (in->flags & PIANO_CDSP_MEM_FLAG_CONTIG) != 0u;
    IOBufferMemoryDescriptor *bmd = nullptr;

    if (wantContig) {
        IOOptionBits opts = static_cast<IOOptionBits>(kIODirectionInOut) |
                            kIOMemoryMapperNone | kIOMemoryKernelUserShared |
                            kIOMemoryPhysicallyContiguous;
        bmd = IOBufferMemoryDescriptor::withOptions(opts, aligned, (aligned >= 0x200000ULL) ? 0x200000ULL : 4096ULL);
    }
    if (!bmd) {
        IOOptionBits opts = static_cast<IOOptionBits>(kIODirectionInOut) |
                            kIOMemoryMapperNone | kIOMemoryPageable;
        bmd = IOBufferMemoryDescriptor::inTaskWithOptions(TASK_NULL, opts, aligned, 4096ULL);
    }
    if (!bmd || bmd->prepare(kIODirectionInOut) != kIOReturnSuccess) {
        if (bmd) bmd->release();
        return kIOReturnNoMemory;
    }

    if (wantContig) {
        if (IOMemoryMap *zm = bmd->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapCopybackCache)) {
            bzero(reinterpret_cast<void *>(zm->getVirtualAddress()), static_cast<size_t>(aligned));
            piano_cdsp_smmu::cleanDcache(reinterpret_cast<const void *>(zm->getVirtualAddress()), static_cast<size_t>(aligned));
            zm->release();
        }
    }

    uint64_t dspIova = 0ULL, mappedBytes = 0ULL;
    if (fSmmu.mapDescriptor(bmd, aligned, (aligned >= 0x200000ULL) ? 0x200000u : 4096u, &dspIova, &mappedBytes) != 0) {
        bmd->complete(kIODirectionInOut);
        bmd->release();
        return kIOReturnNoMemory;
    }

    IOLockLock(fLock);
    ClientBuf *slot = allocBufSlotLocked();
    if (!slot) {
        IOLockUnlock(fLock);
        fSmmu.unmapIova(dspIova, mappedBytes);
        bmd->complete(kIODirectionInOut);
        bmd->release();
        return kIOReturnNoResources;
    }
    slot->inUse        = true;
    slot->imported     = false;
    slot->readOnly     = false;
    slot->memFlags     = in->flags;
    slot->cleanSynced  = false;
    slot->bufId        = fNextBufId++;
    slot->cpuToken     = fNextCpuToken++;
    slot->reqBytes     = in->size;
    slot->alignedBytes = mappedBytes;
    slot->dspIova      = dspIova;
    slot->md           = bmd;
    fMappedBytes += mappedBytes;

    out->bufId       = slot->bufId;
    out->cpuToken    = slot->cpuToken;
    out->dspIova     = dspIova;
    out->alignedSize = mappedBytes;
    IOLockUnlock(fLock);

    args->structureOutputSize = sizeof(*out);
    return kIOReturnSuccess;
}

IOReturn PianoCdspUserClient::handleBufImport(IOExternalMethodArguments *args)
{
    if (args->structureInputSize != sizeof(PianoCdspBufImportIn) ||
        args->structureOutputSize < sizeof(PianoCdspBufImportOut) ||
        !args->structureInput || !args->structureOutput)
        return kIOReturnBadArgument;
    if (!ensureClientSmmu()) return kIOReturnNoResources;

    const auto *in = static_cast<const PianoCdspBufImportIn *>(args->structureInput);
    auto *out = static_cast<PianoCdspBufImportOut *>(args->structureOutput);

    IOMemoryDescriptor *imd = nullptr;
    OSObject *surfObj = nullptr;
    bool readOnly = false;
    bool isSurf = ((in->flags & PIANO_CDSP_IMPORT_IOSURFACE) != 0u);
    uint64_t reqBytes = in->size;
    uint64_t aligned = 0ULL;

    if (isSurf) {
        const uint32_t sid = static_cast<uint32_t>(in->userVaOrSurfaceId);
        surfObj = retainKernelIOSurfaceById(sid);
        if (!surfObj) return kIOReturnNotFound;

        const IOSurface *surf = reinterpret_cast<const IOSurface *>(surfObj);
        IOMemoryDescriptor *smd = pianoCdspSurfMemory(surf);
        if (!smd) {
            surfObj->release();
            return kIOReturnBadArgument;
        }
        const uint64_t smdLen = smd->getLength();
        const uint64_t baseOff = pianoCdspSurfBaseOffset(surf);
        if (baseOff >= smdLen || (baseOff & 4095ULL) != 0ULL) {
            surfObj->release();
            return kIOReturnBadArgument;
        }
        const uint64_t avail = smdLen - baseOff;
        const uint64_t allocSz = pianoCdspSurfAllocSize(surf);
        const uint64_t bpr = pianoCdspSurfBytesPerRow(surf);
        const uint64_t h = pianoCdspSurfHeight(surf);
        const uint32_t planes = pianoCdspSurfPlaneCount(surf);
        const uint64_t geomSz = (planes <= 1u && bpr > 0ULL && h > 0ULL && bpr <= avail / h) ? (bpr * h) : 0ULL;

        if (in->size > 0ULL && in->size <= avail) reqBytes = in->size;
        else if (geomSz > 0ULL) reqBytes = geomSz;
        else if (allocSz > 0ULL && allocSz <= avail) reqBytes = allocSz;
        else reqBytes = avail;

        aligned = alignUp4k(reqBytes);
        if (!reqBytes || reqBytes > 1024ULL * 1024ULL * 1024ULL ||
            reqBytes > avail || aligned > alignUp4k(avail)) {
            surfObj->release();
            return kIOReturnBadArgument;
        }
        if (baseOff > 0ULL || reqBytes < smdLen) {
            const uint64_t subLen = (aligned <= avail) ? aligned : avail;
            IOMemoryDescriptor *subMd = IOSubMemoryDescriptor::withSubRange(
                smd, static_cast<IOByteCount>(baseOff), static_cast<IOByteCount>(subLen), kIODirectionInOut);
            if (!subMd) {
                surfObj->release();
                return kIOReturnNoMemory;
            }
            if (subMd->prepare(kIODirectionInOut) != kIOReturnSuccess) {
                subMd->release();
                surfObj->release();
                return kIOReturnVMError;
            }
            imd = subMd;
        } else {
            smd->retain();
            if (smd->prepare(kIODirectionInOut) != kIOReturnSuccess) {
                smd->release();
                surfObj->release();
                return kIOReturnVMError;
            }
            imd = smd;
        }
    } else {
        const uint64_t uaddr = in->userVaOrSurfaceId;
        if (!uaddr || (uaddr & 4095ULL) || !in->size || in->size > 1024ULL * 1024ULL * 1024ULL)
            return kIOReturnBadArgument;

        aligned = alignUp4k(in->size);
        imd = IOMemoryDescriptor::withAddressRange(
            static_cast<mach_vm_address_t>(uaddr), static_cast<mach_vm_size_t>(aligned),
            kIODirectionInOut, fTask);
        if (!imd || imd->prepare(kIODirectionInOut) != kIOReturnSuccess) {
            if (imd) imd->release();
            imd = IOMemoryDescriptor::withAddressRange(
                static_cast<mach_vm_address_t>(uaddr), static_cast<mach_vm_size_t>(aligned),
                kIODirectionOut, fTask);
            if (!imd || imd->prepare(kIODirectionOut) != kIOReturnSuccess) {
                if (imd) imd->release();
                return kIOReturnVMError;
            }
            readOnly = true;
        }
    }

    uint64_t dspIova = 0ULL, mappedBytes = 0ULL;
    if (fSmmu.mapDescriptor(imd, aligned, (aligned >= 0x200000ULL) ? 0x200000u : 4096u, &dspIova, &mappedBytes) != 0) {
        imd->complete(readOnly ? kIODirectionOut : kIODirectionInOut);
        imd->release();
        if (surfObj) surfObj->release();
        return kIOReturnNoMemory;
    }

    IOLockLock(fLock);
    ClientBuf *slot = allocBufSlotLocked();
    if (!slot) {
        IOLockUnlock(fLock);
        fSmmu.unmapIova(dspIova, mappedBytes);
        imd->complete(readOnly ? kIODirectionOut : kIODirectionInOut);
        imd->release();
        if (surfObj) surfObj->release();
        return kIOReturnNoResources;
    }
    const uint32_t importMemFlags = isSurf ? 0u : (in->flags & (PIANO_CDSP_MEM_FLAG_STATIC_RO | PIANO_CDSP_MEM_FLAG_DSP_ONLY));
    slot->inUse        = true;
    slot->imported     = true;
    slot->readOnly     = readOnly;
    slot->memFlags     = importMemFlags;
    slot->cleanSynced  = false;
    slot->bufId        = fNextBufId++;
    slot->cpuToken     = 0u;
    slot->reqBytes     = reqBytes;
    slot->alignedBytes = mappedBytes;
    slot->dspIova      = dspIova;
    slot->md           = imd;
    slot->retainedSurf = surfObj;
    fMappedBytes += mappedBytes;
    if (isSurf)
        __atomic_fetch_add(&gMux.iosurfImports, 1ULL, __ATOMIC_RELAXED);

    out->bufId       = slot->bufId;
    out->reserved    = 0u;
    out->dspIova     = dspIova;
    out->alignedSize = mappedBytes;
    IOLockUnlock(fLock);

    args->structureOutputSize = sizeof(*out);
    return kIOReturnSuccess;
}

IOReturn PianoCdspUserClient::handleBufFree(IOExternalMethodArguments *args)
{
    if (args->structureInputSize != sizeof(PianoCdspBufFreeIn) || !args->structureInput)
        return kIOReturnBadArgument;
    const auto *in = static_cast<const PianoCdspBufFreeIn *>(args->structureInput);
    IOLockLock(fLock);
    ClientBuf *buf = findBufLocked(in->bufId);
    if (!buf) {
        IOLockUnlock(fLock);
        return kIOReturnNotFound;
    }
    releaseBufLocked(buf);
    IOLockUnlock(fLock);
    return kIOReturnSuccess;
}

IOReturn PianoCdspUserClient::handleInvoke(IOExternalMethodArguments *args)
{
    if (args->structureInputSize != sizeof(PianoCdspInvokeIn) ||
        args->structureOutputSize < sizeof(PianoCdspInvokeOut) ||
        !args->structureInput || !args->structureOutput)
        return kIOReturnBadArgument;
    if (!fHasPd || !piano_cdsp_pas::gPas.glinkChanUp)
        return kIOReturnNotReady;

    const auto *in = static_cast<const PianoCdspInvokeIn *>(args->structureInput);
    auto *out = static_cast<PianoCdspInvokeOut *>(args->structureOutput);

    const uint32_t inBufs     = piano_cdsp_sc_inbufs(in->sc);
    const uint32_t outBufs    = piano_cdsp_sc_outbufs(in->sc);
    const uint32_t inHandles  = piano_cdsp_sc_inhandles(in->sc);
    const uint32_t outHandles = piano_cdsp_sc_outhandles(in->sc);
    const uint32_t nbufs      = inBufs + outBufs;
    const uint32_t total      = nbufs + inHandles + outHandles;
    if (total > PIANO_CDSP_MAX_INVOKE_ARGS)
        return kIOReturnBadArgument;

    uint32_t inlineNeed = 0u;
    for (uint32_t i = 0; i < total; ++i) {
        if (in->args[i].bufId == 0u && in->args[i].length > 0u) {
            if (in->args[i].length > kInlineMaxBytes ||
                inlineNeed > kInlineMaxBytes - static_cast<uint32_t>(in->args[i].length))
                return kIOReturnBadArgument;
            inlineNeed += static_cast<uint32_t>(in->args[i].length);
        }
    }

    uint8_t *bounce = inlineNeed ? static_cast<uint8_t *>(IOMallocZero(inlineNeed)) : nullptr;
    if (inlineNeed && !bounce)
        return kIOReturnNoMemory;

    PianoCdspPackArg packArgs[PIANO_CDSP_MAX_INVOKE_ARGS]{};
    IOMemoryDescriptor *zcMds[PIANO_CDSP_MAX_INVOKE_ARGS]{};
    uint64_t zcOffs[PIANO_CDSP_MAX_INVOKE_ARGS]{};
    uint64_t zcArgLens[PIANO_CDSP_MAX_INVOKE_ARGS]{};
    bool firstSync[PIANO_CDSP_MAX_INVOKE_ARGS]{};
    bool zcNeedCleanOut[PIANO_CDSP_MAX_INVOKE_ARGS]{};
    uint32_t bOff = 0u;

    for (uint32_t i = 0; i < total; ++i) {
        const PianoCdspInvokeArg &a = in->args[i];
        packArgs[i].len = a.length;
        if (a.bufId == 0u && a.length > 0u) {
            packArgs[i].is_mapped = 0u;
            packArgs[i].ptr = bounce + bOff;
            bOff += static_cast<uint32_t>(a.length);
            if (i < inBufs && copyin(static_cast<user_addr_t>(a.ptr), packArgs[i].ptr, static_cast<size_t>(a.length)) != 0) {
                if (bounce) IOFree(bounce, inlineNeed);
                return kIOReturnVMError;
            }
        }
    }

    auto releaseZcMds = [&]() {
        for (uint32_t j = 0; j < PIANO_CDSP_MAX_INVOKE_ARGS; ++j) {
            if (zcMds[j]) {
                zcMds[j]->release();
                zcMds[j] = nullptr;
            }
        }
    };

    IOLockLock(fLock);
    for (uint32_t i = 0; i < total; ++i) {
        const PianoCdspInvokeArg &a = in->args[i];
        if (a.bufId != 0u) {
            ClientBuf *cb = findBufLocked(a.bufId);
            if (!cb || a.ptr > cb->alignedBytes || a.length > cb->alignedBytes - a.ptr) {
                IOLockUnlock(fLock);
                releaseZcMds();
                if (bounce) IOFree(bounce, inlineNeed);
                return kIOReturnNotFound;
            }
            packArgs[i].is_mapped        = 1u;
            packArgs[i].mapped_iova      = cb->dspIova;
            packArgs[i].mapped_page_size = cb->alignedBytes;
            packArgs[i].offset           = a.ptr;
            packArgs[i].dmabuf_fd        = static_cast<int32_t>(cb->bufId);
            if (!cb->md || !a.length || i >= nbufs) continue;
            const bool staticRo = (cb->memFlags & PIANO_CDSP_MEM_FLAG_STATIC_RO) != 0u;
            const bool dspOnly = (cb->memFlags & PIANO_CDSP_MEM_FLAG_DSP_ONLY) != 0u;
            if (staticRo && i >= inBufs) {
                IOLockUnlock(fLock);
                releaseZcMds();
                if (bounce) IOFree(bounce, inlineNeed);
                return kIOReturnBadArgument;
            }
            if ((staticRo || dspOnly) && cb->cleanSynced) continue;
            cb->md->retain();
            zcMds[i] = cb->md;
            firstSync[i] = staticRo || dspOnly;
            zcOffs[i] = firstSync[i] ? 0 : a.ptr;
            zcArgLens[i] = firstSync[i] ? cb->md->getLength() : a.length;
            zcNeedCleanOut[i] = i >= inBufs && !dspOnly;
        }
    }
    IOLockUnlock(fLock);

    const uint32_t mid = (in->sc >> 24) & 0x1Fu;
    const bool useCoherent = (__atomic_load_n(&gCdspCoherent, __ATOMIC_ACQUIRE) != 0);
    if (useCoherent) {
        __asm__ volatile("dsb ish" ::: "memory");
    } else {
        for (uint32_t i = 0; i < nbufs; ++i) {
            if (!zcMds[i] || zcNeedCleanOut[i]) continue;
            const bool measure = mid == 10u && inBufs >= 3u && i < 3u;
            const uint64_t start = mach_absolute_time();
            if (!cleanMdCacheRange(zcMds[i], zcOffs[i], zcArgLens[i])) {
                releaseZcMds();
                if (bounce) IOFree(bounce, inlineNeed);
                return kIOReturnVMError;
            }
            uint64_t ns = 0;
            absolutetime_to_nanoseconds(mach_absolute_time() - start, &ns);
            if (measure) {
                __atomic_fetch_add(&gGraphInputNs[i], ns, __ATOMIC_RELAXED);
                __atomic_fetch_add(&gGraphInputCount[i], 1ULL, __ATOMIC_RELAXED);
            } else {
                __atomic_fetch_add(&gSurfCleanNs, ns, __ATOMIC_RELAXED);
                __atomic_fetch_add(&gSurfCleanCount, 1ULL, __ATOMIC_RELAXED);
            }
            if (firstSync[i]) {
                IOLockLock(fLock);
                ClientBuf *cb = findBufLocked(in->args[i].bufId);
                const bool valid = cb && cb->md == zcMds[i];
                if (valid) cb->cleanSynced = true;
                IOLockUnlock(fLock);
                if (!valid) {
                    releaseZcMds();
                    if (bounce) IOFree(bounce, inlineNeed);
                    return kIOReturnNotFound;
                }
            }
        }
    }

    uint8_t *slotVa = nullptr;
    uint64_t slotIova = 0ULL;
    const int cslot = acquireCtrlSlot(&slotVa, &slotIova);
    if (cslot < 0) {
        releaseZcMds();
        if (bounce) IOFree(bounce, inlineNeed);
        return kIOReturnBusy;
    }

    const bool isLst = ((in->handle == PIANO_CDSP_HANDLE_LISTENER && mid == 4u) ||
                        (in->handle == 7u && mid == 6u));
    int32_t dspRet = -1;
    const uint32_t tout = in->timeoutMs ? in->timeoutMs : 15000u;
    const int rc = muxSubmitInvoke(!isLst, false, fPdMode, currentFastRpcTid(),
                                   slotVa, slotIova, kCtrlSlotBytes,
                                   fClientId, in->handle, in->sc, packArgs, tout, &dspRet);
    releaseCtrlSlot(cslot);

    IOReturn ret = kIOReturnSuccess;
    if (rc != 0) {
        ret = (rc == -ETIMEDOUT) ? kIOReturnTimeout : kIOReturnError;
    } else {
        if (useCoherent) {
            __asm__ volatile("dsb ish" ::: "memory");
        }
        for (uint32_t i = inBufs; i < nbufs; ++i) {
            if (!useCoherent && zcNeedCleanOut[i]) {
                const uint64_t start = mach_absolute_time();
                if (!cleanMdCacheRange(zcMds[i], zcOffs[i], zcArgLens[i])) {
                    ret = kIOReturnVMError;
                    break;
                }
                uint64_t ns = 0;
                absolutetime_to_nanoseconds(mach_absolute_time() - start, &ns);
                __atomic_fetch_add(&gSurfCleanNs, ns, __ATOMIC_RELAXED);
                __atomic_fetch_add(&gSurfCleanCount, 1ULL, __ATOMIC_RELAXED);
            }
            const PianoCdspInvokeArg &a = in->args[i];
            if (a.bufId == 0u && a.length > 0u && packArgs[i].ptr) {
                if (copyout(packArgs[i].ptr, static_cast<user_addr_t>(a.ptr), static_cast<size_t>(a.length)) != 0) {
                    ret = kIOReturnVMError;
                    break;
                }
            }
        }
    }

    releaseZcMds();
    if (bounce) IOFree(bounce, inlineNeed);
    out->dspRet = dspRet;
    out->reserved = 0u;
    args->structureOutputSize = sizeof(*out);
    return ret;
}

IOReturn PianoCdspUserClient::handlePerfVote(IOExternalMethodArguments *args)
{
    if (args->structureInputSize != sizeof(PianoCdspPerfVoteIn) || !args->structureInput)
        return kIOReturnBadArgument;
    const auto *in = static_cast<const PianoCdspPerfVoteIn *>(args->structureInput);
    const bool want = (in->enable != 0u);

    enum PerfAction { kPerfNone, kPerfAdd, kPerfDrop, kPerfUpdate };
    PerfAction act = kPerfNone;
    IOLockLock(fLock);
    if (want && !fPerfVoted) {
        fPerfVoted = true;
        act = kPerfAdd;
    } else if (!want && fPerfVoted) {
        fPerfVoted = false;
        act = kPerfDrop;
    } else if (want && fPerfVoted) {
        act = kPerfUpdate;
    }
    IOLockUnlock(fLock);

    if (act == kPerfAdd) {
        __atomic_fetch_add(&gMux.activePerfCount, 1u, __ATOMIC_ACQ_REL);
        piano_cdsp_pas::voteNspPerf(true, in->nspLevel);
    } else if (act == kPerfDrop) {
        uint32_t prev = __atomic_load_n(&gMux.activePerfCount, __ATOMIC_ACQUIRE);
        while (prev > 0u) {
            if (__atomic_compare_exchange_n(&gMux.activePerfCount, &prev, prev - 1u,
                                            true, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                if (prev == 1u)
                    piano_cdsp_pas::voteNspPerf(false, 0u);
                break;
            }
        }
    } else if (act == kPerfUpdate) {
        piano_cdsp_pas::voteNspPerf(true, in->nspLevel);
    }
    return kIOReturnSuccess;
}

IOReturn PianoCdspUserClient::handleAneDequeue(IOExternalMethodArguments *args)
{
    if (current_task() != fTask ||
        clientHasPrivilege((void *)fTask, kIOClientPrivilegeAdministrator) != kIOReturnSuccess)
        return kIOReturnNotPrivileged;
    if (!args || (!args->structureOutput && !args->structureOutputDescriptor) ||
        args->structureOutputSize < sizeof(PianoCdspAneReq))
        return kIOReturnBadArgument;

    AneBridgeState *br = ensureAneBridge();
    if (!br || !br->lock) return kIOReturnNoMemory;

    uint32_t timeoutMs = 2000u;
    if (args->structureInput && args->structureInputSize >= sizeof(PianoCdspAneDequeueIn)) {
        const auto *in = static_cast<const PianoCdspAneDequeueIn *>(args->structureInput);
        if (in->timeoutMs > 0u) timeoutMs = in->timeoutMs;
    } else if (args->structureInputDescriptor && args->structureInputSize >= sizeof(PianoCdspAneDequeueIn)) {
        PianoCdspAneDequeueIn in{};
        if (args->structureInputDescriptor->readBytes(0, &in, sizeof(in)) == sizeof(in) && in.timeoutMs > 0u)
            timeoutMs = in.timeoutMs;
    }
    if (timeoutMs > 5000u) timeoutMs = 5000u;

    uint64_t ticks = 0ULL;
    nanoseconds_to_absolutetime(static_cast<uint64_t>(timeoutMs) * 1000000ULL, &ticks);
    const uint64_t endAbs = mach_absolute_time() + ticks;

    IOReturn ret = kIOReturnTimeout;
    IOLockLock(br->lock);
    if (__atomic_load_n(&fWorkerClosed, __ATOMIC_ACQUIRE)) {
        IOLockUnlock(br->lock);
        return kIOReturnAborted;
    }
    if (!fIsAneWorker) {
        fIsAneWorker = true;
        ++br->activeWorkers;
    }
    for (;;) {
        if (!fIsAneWorker) {
            ret = kIOReturnAborted;
            break;
        }
        int found = -1;
        for (uint32_t i = 0u; i < PIANO_ANE_BRIDGE_SLOTS; ++i) {
            if (br->slots[i].state == ANE_SLOT_PENDING) {
                found = static_cast<int>(i);
                break;
            }
        }
        if (found >= 0) {
            AneBridgeSlot &slot = br->slots[found];
            if (args->structureOutput) {
                memcpy(args->structureOutput, &slot.req, sizeof(PianoCdspAneReq));
            } else if (args->structureOutputDescriptor->writeBytes(0, &slot.req, sizeof(slot.req)) != sizeof(slot.req)) {
                ret = kIOReturnVMError;
                break;
            }
            slot.worker = this;
            slot.state = ANE_SLOT_INFLIGHT;
            args->structureOutputSize = sizeof(PianoCdspAneReq);
            ret = kIOReturnSuccess;
            break;
        }
        if (mach_absolute_time() >= endAbs) {
            ret = kIOReturnTimeout;
            break;
        }
        int w = IOLockSleepDeadline(br->lock, &br->pendingEvt, endAbs, THREAD_INTERRUPTIBLE);
        if (w == THREAD_INTERRUPTED) {
            ret = kIOReturnAborted;
            break;
        }
    }
    IOLockUnlock(br->lock);
    return ret;
}

IOReturn PianoCdspUserClient::handleAneComplete(IOExternalMethodArguments *args)
{
    if (current_task() != fTask ||
        clientHasPrivilege((void *)fTask, kIOClientPrivilegeAdministrator) != kIOReturnSuccess)
        return kIOReturnNotPrivileged;
    if (!args || (!args->structureInput && !args->structureInputDescriptor) ||
        args->structureInputSize < sizeof(PianoCdspAneResp))
        return kIOReturnBadArgument;

    if (__atomic_load_n(&gAneBridgeInit, __ATOMIC_ACQUIRE) != 2u) return kIOReturnNotReady;
    AneBridgeState *br = gAneBridge;

    PianoCdspAneResp *localResp = IOMallocType(PianoCdspAneResp);
    if (!localResp) return kIOReturnNoMemory;
    if (args->structureInput) {
        memcpy(localResp, args->structureInput, sizeof(*localResp));
    } else if (args->structureInputDescriptor->readBytes(0, localResp, sizeof(*localResp)) != sizeof(*localResp)) {
        IOFreeType(localResp, PianoCdspAneResp);
        return kIOReturnBadArgument;
    }

    IOReturn ret = kIOReturnNotFound;
    IOLockLock(br->lock);
    for (uint32_t i = 0u; i < PIANO_ANE_BRIDGE_SLOTS; ++i) {
        AneBridgeSlot &slot = br->slots[i];
        if (slot.worker != this || slot.req.reqId != localResp->reqId) continue;
        slot.worker = nullptr;
        if (slot.state == ANE_SLOT_ABANDONED) {
            slot.state = ANE_SLOT_FREE;
        } else {
            memcpy(&slot.resp, localResp, sizeof(*localResp));
            slot.state = ANE_SLOT_DONE;
            IOLockWakeup(br->lock, &slot.doneEvt, true);
        }
        ret = kIOReturnSuccess;
        break;
    }
    IOLockUnlock(br->lock);
    IOFreeType(localResp, PianoCdspAneResp);
    return ret;
}

IOReturn PianoCdspUserClient::handleSurfaceRW(IOExternalMethodArguments *args)
{
    if (current_task() != fTask || clientHasPrivilege((void *)fTask, kIOClientPrivilegeAdministrator) != kIOReturnSuccess)
        return kIOReturnNotPrivileged;
    if (!args || !args->structureInput || !args->structureOutput ||
        args->structureInputSize != sizeof(PianoCdspSurfaceRWIn) ||
        args->structureOutputSize < sizeof(PianoCdspSurfaceRWOut))
        return kIOReturnBadArgument;

    const auto *in = static_cast<const PianoCdspSurfaceRWIn *>(args->structureInput);
    auto *out = static_cast<PianoCdspSurfaceRWOut *>(args->structureOutput);
    if (!in->surfaceId || in->op > 1u || !in->userVa || in->len > 256ULL * 1024ULL * 1024ULL)
        return kIOReturnBadArgument;

    OSObject *surfObj = retainKernelIOSurfaceById(in->surfaceId);
    if (!surfObj) return kIOReturnNotFound;

    const IOSurface *surf = reinterpret_cast<const IOSurface *>(surfObj);
    IOMemoryDescriptor *smd = pianoCdspSurfMemory(surf);
    if (!smd) {
        surfObj->release();
        return kIOReturnBadArgument;
    }
    const uint64_t smdLen = smd->getLength();
    const uint64_t baseOff = pianoCdspSurfBaseOffset(surf);
    if (baseOff >= smdLen) {
        surfObj->release();
        return kIOReturnBadArgument;
    }
    const uint64_t allocation = pianoCdspSurfAllocSize(surf);
    const uint64_t avail = allocation < smdLen - baseOff ? allocation : smdLen - baseOff;
    if (in->offset > avail || in->len > avail - in->offset) {
        surfObj->release();
        return kIOReturnBadArgument;
    }

    IOReturn ret = kIOReturnSuccess;
    if (in->len > 0ULL) {
        IOMemoryMap *map = smd->createMappingInTask(kernel_task, 0, kIOMapAnywhere);
        if (!map) {
            surfObj->release();
            return kIOReturnNoMemory;
        }
        uint8_t *kva = reinterpret_cast<uint8_t *>(map->getVirtualAddress());
        const uint64_t mapLen = map->getLength();
        if (!kva || baseOff + in->offset + in->len > mapLen) {
            map->release();
            surfObj->release();
            return kIOReturnVMError;
        }
        uint8_t *ptr = kva + baseOff + in->offset;
        if (in->op == 0u) {
            if (copyout(ptr, static_cast<user_addr_t>(in->userVa), static_cast<size_t>(in->len)) != 0)
                ret = kIOReturnVMError;
        } else {
            if (copyin(static_cast<user_addr_t>(in->userVa), ptr, static_cast<size_t>(in->len)) != 0)
                ret = kIOReturnVMError;
            else
                piano_cdsp_smmu::cleanDcache(ptr, static_cast<size_t>(in->len));
        }
        map->release();
    }
    surfObj->release();
    if (ret == kIOReturnSuccess) {
        out->bytesDone = in->len;
        out->surfaceCap = avail;
        args->structureOutputSize = sizeof(*out);
    }
    return ret;
}

static void ensureAneDeviceTreeNode(void)
{
    static int sAneNodePublished = 0;
    if (__atomic_exchange_n(&sAneNodePublished, 1, __ATOMIC_ACQ_REL) != 0)
        return;
    IORegistryEntry *existing = IORegistryEntry::fromPath("IODeviceTree:/arm-io/ane");
    if (!existing) existing = IORegistryEntry::fromPath("/device-tree/arm-io/ane", gIODTPlane);
    if (existing) {
        existing->release();
        return;
    }
    IORegistryEntry *armIo = IORegistryEntry::fromPath("IODeviceTree:/arm-io");
    if (!armIo) armIo = IORegistryEntry::fromPath("/device-tree/arm-io", gIODTPlane);
    if (!armIo) {
        IOLog("[piano-ane] arm-io not found in gIODTPlane\n");
        __atomic_store_n(&sAneNodePublished, 0, __ATOMIC_RELEASE);
        return;
    }
    IORegistryEntry *dtRoot = armIo->copyParentEntry(gIODTPlane);
    if (dtRoot) {
        if (!dtRoot->getProperty("platform-name")) {
            static const char kPlatformName[] = "t8132";
            OSData *dPlat = OSData::withBytes(kPlatformName, sizeof(kPlatformName));
            if (dPlat) {
                dtRoot->setProperty("platform-name", dPlat);
                dPlat->release();
                IOLog("[piano-ane] published IODeviceTree:/ platform-name=t8132\n");
            }
        }
        dtRoot->release();
    }
    if (!armIo->getProperty("compatible")) {
        static const char kArmIoCompat[] = "arm-io,t8132";
        OSData *dArmCompat = OSData::withBytes(kArmIoCompat, sizeof(kArmIoCompat));
        if (dArmCompat) {
            armIo->setProperty("compatible", dArmCompat);
            dArmCompat->release();
            IOLog("[piano-ane] published IODeviceTree:/arm-io compatible=arm-io,t8132\n");
        }
    }
    IOService *aneNode = new IOService;
    if (aneNode && aneNode->init()) {
        aneNode->setName("ane");
        aneNode->setName("ane", gIODTPlane);
        static const char kName[] = "ane";
        static const char kCompat[] = "ane,t8132";
        const uint32_t kAneType = 0x000000d0u;
        OSData *dName   = OSData::withBytes(kName, sizeof(kName));
        OSData *dType   = OSData::withBytes(kName, sizeof(kName));
        OSData *dCompat = OSData::withBytes(kCompat, sizeof(kCompat));
        OSData *dAneTy  = OSData::withBytes(&kAneType, sizeof(kAneType));
        if (dName)   { aneNode->setProperty("name", dName); dName->release(); }
        if (dType)   { aneNode->setProperty("device_type", dType); dType->release(); }
        if (dCompat) { aneNode->setProperty("compatible", dCompat); dCompat->release(); }
        if (dAneTy)  { aneNode->setProperty("ane-type", dAneTy); dAneTy->release(); }
        aneNode->attachToParent(armIo, gIODTPlane);
        if (IOService *armIoSvc = OSDynamicCast(IOService, armIo)) {
            aneNode->attach(armIoSvc);
        }
        aneNode->registerService();
        IOLog("[piano-ane] published IODeviceTree:/arm-io/ane (ane,t8132 ane-type=0xd0)\n");
    }
    if (aneNode) aneNode->release();
    armIo->release();
}

IOReturn PianoCdspUserClient::handleBootPas(IOExternalMethodArguments *args)
{
    if (!args || !args->structureInput || !args->structureOutput ||
        args->structureInputSize != sizeof(PianoCdspPasCtlIn) ||
        args->structureOutputSize < sizeof(PianoCdspPasCtlOut))
        return kIOReturnBadArgument;

    const auto *in = static_cast<const PianoCdspPasCtlIn *>(args->structureInput);
    auto *out = static_cast<PianoCdspPasCtlOut *>(args->structureOutput);
    bzero(out, sizeof(*out));

    if (in->op >= 1u &&
        (current_task() != fTask ||
         clientHasPrivilege((void *)fTask, kIOClientPrivilegeAdministrator) != kIOReturnSuccess))
        return kIOReturnNotPrivileged;

    if (in->op == 1u) {
        (void)piano_cdsp_pas::runSurveyOnly();
    } else if (in->op == 2u) {
        (void)performBringup();
        if (__atomic_load_n(&piano_cdsp_pas::gPas.stage, __ATOMIC_ACQUIRE) >= piano_cdsp_pas::StReady)
            ensureAneDeviceTreeNode();
    } else if (in->op == 3u) {
        __atomic_store_n(&piano_cdsp_pas::gPas.refused, 0, __ATOMIC_RELEASE);
        if (__atomic_load_n(&piano_cdsp_pas::gPas.stage, __ATOMIC_ACQUIRE) == piano_cdsp_pas::StRefused)
            __atomic_store_n(&piano_cdsp_pas::gPas.stage, piano_cdsp_pas::StIdle, __ATOMIC_RELEASE);
    } else if (in->op != 0u) {
        return kIOReturnBadArgument;
    }

    if (gPublishedSvc) gPublishedSvc->publishStatusProperties();
    out->stage       = __atomic_load_n(&piano_cdsp_pas::gPas.stage, __ATOMIC_ACQUIRE);
    out->lastErr     = piano_cdsp_pas::gPas.lastErr;
    out->glinkUp     = piano_cdsp_pas::gPas.glinkChanUp ? 1u : 0u;
    out->rootPdStage = static_cast<uint32_t>(gListener.stage);
    (void)piano_cdsp_pas::formatStatus(out->summary, sizeof(out->summary));
    args->structureOutputSize = sizeof(*out);
    return kIOReturnSuccess;
}

IOReturn PianoCdspUserClient::handleSetConfig(IOExternalMethodArguments *args)
{
    if (current_task() != fTask ||
        clientHasPrivilege((void *)fTask, kIOClientPrivilegeAdministrator) != kIOReturnSuccess)
        return kIOReturnNotPrivileged;
    if (!args || !args->structureInput || args->structureInputSize != sizeof(PianoCdspConfigIn))
        return kIOReturnBadArgument;
    const auto *in = static_cast<const PianoCdspConfigIn *>(args->structureInput);
    __atomic_store_n(&gCdspCoherent, in->coherent ? 1 : 0, __ATOMIC_RELEASE);
    if (gPublishedSvc) gPublishedSvc->publishStatusProperties();
    return kIOReturnSuccess;
}

IOReturn PianoCdspUserClient::handleGetStats(IOExternalMethodArguments *args)
{
    if (!args || !args->structureOutput || args->structureOutputSize < sizeof(PianoCdspStatsOut))
        return kIOReturnBadArgument;
    auto *out = static_cast<PianoCdspStatsOut *>(args->structureOutput);
    bzero(out, sizeof(*out));
    (void)formatStats(out->text, sizeof(out->text));
    args->structureOutputSize = sizeof(*out);
    return kIOReturnSuccess;
}

IOReturn PianoCdspUserClient::handleReadDspPart(IOExternalMethodArguments *args)
{
    if (current_task() != fTask ||
        clientHasPrivilege((void *)fTask, kIOClientPrivilegeAdministrator) != kIOReturnSuccess)
        return kIOReturnNotPrivileged;
    if (!args || !args->structureInput || !args->structureOutput ||
        args->structureInputSize != sizeof(PianoCdspDspPartReadIn) ||
        args->structureOutputSize < sizeof(PianoCdspDspPartReadOut))
        return kIOReturnBadArgument;

    const auto *in = static_cast<const PianoCdspDspPartReadIn *>(args->structureInput);
    auto *out = static_cast<PianoCdspDspPartReadOut *>(args->structureOutput);
    bzero(out, sizeof(*out));
    if (in->slot > 1u || in->blockCount > 64u)
        return kIOReturnBadArgument;

    const char *partName = (in->slot == 0u) ? "dsp_a" : "dsp_b";
    uint32_t lun = 0u;
    uint64_t first = 0ULL, totalBlocks = 0ULL;
    if (!native_ufs_part_find(partName, &lun, &first, &totalBlocks))
        return kIOReturnNotFound;

    out->totalBlocks = totalBlocks;
    out->lun = lun;
    out->blocksRead = 0u;

    if (in->blockCount > 0u) {
        if (!in->userVa || in->lba >= totalBlocks || in->blockCount > totalBlocks - in->lba)
            return kIOReturnBadArgument;
        const size_t bytes = static_cast<size_t>(in->blockCount) * 4096u;
        uint8_t *buf = static_cast<uint8_t *>(IOMallocData(bytes));
        if (!buf) return kIOReturnNoMemory;
        IOReturn rc = kIOReturnSuccess;
        if (!native_ufs_part_read(lun, first + in->lba, in->blockCount, buf)) {
            rc = kIOReturnIOError;
        } else if (copyout(buf, static_cast<user_addr_t>(in->userVa), bytes) != 0) {
            rc = kIOReturnVMError;
        } else {
            out->blocksRead = in->blockCount;
        }
        IOFreeData(buf, bytes);
        if (rc != kIOReturnSuccess) return rc;
    }

    args->structureOutputSize = sizeof(*out);
    return kIOReturnSuccess;
}

IOReturn PianoCdspUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                                             IOExternalMethodDispatch *, OSObject *, void *)
{
    if (!args) return kIOReturnBadArgument;
    if (gBootMode == 0u) return kIOReturnOffline;
    CdspCallGuard guard(this);
    if (!guard.entered) return kIOReturnNotOpen;
    switch (selector) {
    case PianoCdspMethodGetInfo:     return handleGetInfo(args);
    case PianoCdspMethodInitAttach:  return handleInitAttach(args);
    case PianoCdspMethodInitCreate:  return handleInitCreate(args);
    case PianoCdspMethodBufAlloc:    return handleBufAlloc(args);
    case PianoCdspMethodBufImport:   return handleBufImport(args);
    case PianoCdspMethodBufFree:     return handleBufFree(args);
    case PianoCdspMethodInvoke:      return handleInvoke(args);
    case PianoCdspMethodPerfVote:    return handlePerfVote(args);
    case PianoCdspMethodAneDequeue:  return handleAneDequeue(args);
    case PianoCdspMethodAneComplete: return handleAneComplete(args);
    case PianoCdspMethodSurfaceRW:   return handleSurfaceRW(args);
    case PianoCdspMethodBootPas:     return handleBootPas(args);
    case PianoCdspMethodSetConfig:   return handleSetConfig(args);
    case PianoCdspMethodGetStats:    return handleGetStats(args);
    case PianoCdspMethodReadDspPart: return handleReadDspPart(args);
    default:                         return kIOReturnUnsupported;
    }
}

// ==================== H11ANEIn + ANEDriver IOService & Generic Tunnel UserClient ====================

static IOReturn createAneUserClient(IOService *owner, task_t owningTask, void *securityID,
                                    UInt32 type, OSDictionary *properties, IOUserClient **handler)
{
    if (!handler) return kIOReturnBadArgument;
    *handler = nullptr;
    if (gBootMode == 0u) return kIOReturnOffline;
    H11ANEInUserClient *uc = (type == 1u) ? new H11ANEInDirectPathClient : new H11ANEInUserClient;
    if (!uc) return kIOReturnNoMemory;
    if (!uc->initWithTask(owningTask, securityID, type, properties)) {
        uc->release();
        return kIOReturnError;
    }
    if (!uc->attach(owner)) {
        uc->release();
        return kIOReturnError;
    }
    if (!uc->start(owner)) {
        uc->detach(owner);
        uc->release();
        return kIOReturnError;
    }
    __atomic_fetch_add(&gAneTrace.opens, 1u, __ATOMIC_RELAXED);
    *handler = uc;
    return kIOReturnSuccess;
}

static void initAneServiceCommon(IOService *svc, const char *name)
{
    if (!gAneTrace.lock)
        gAneTrace.lock = IOLockAlloc();
    ensureAneBridge();

    svc->setName(name);
    svc->setProperty("IOClass", name);
    svc->setProperty("IOUserClientClass", "H11ANEInUserClient");
    svc->setProperty("ANEDeviceID", 0ULL, 32);

    OSDictionary *dp = OSDictionary::withCapacity(4);
    if (dp) {
        OSNumber *numAnes = OSNumber::withNumber(1ULL, 32);
        OSNumber *numCores = OSNumber::withNumber(16ULL, 32);
        if (numAnes) { dp->setObject("ANEDeviceCount", numAnes); numAnes->release(); }
        if (numCores) { dp->setObject("ANECoreCount", numCores); numCores->release(); }
        svc->setProperty("DeviceProperties", dp);
        dp->release();
    }

    svc->registerService();
    IOLog("[piano-ane] %s nub registered on IOResources\n", name);
}

OSDefineMetaClassAndStructors(ANEDriver, IOService)

bool ANEDriver::start(IOService *provider)
{
    if (!IOService::start(provider))
        return false;
    uint32_t mode = 0u;
    PE_parse_boot_argn("piano-cdsp", &mode, sizeof(mode));
    if (mode == 0u) {
        IOLog("[piano-ane] piano-cdsp=0: ANEDriver staying inert (not registering service)\n");
        return true;
    }
    initAneServiceCommon(this, "ANEDriver");
    return true;
}

void ANEDriver::stop(IOService *provider) { IOService::stop(provider); }

IOReturn ANEDriver::newUserClient(task_t owningTask, void *securityID, UInt32 type,
                                  OSDictionary *properties, IOUserClient **handler)
{
    return createAneUserClient(this, owningTask, securityID, type, properties, handler);
}

IOReturn ANEDriver::newUserClient(task_t owningTask, void *securityID, UInt32 type,
                                  IOUserClient **handler)
{
    return createAneUserClient(this, owningTask, securityID, type, nullptr, handler);
}

OSDefineMetaClassAndStructors(H11ANEIn, IOService)

bool H11ANEIn::start(IOService *provider)
{
    if (!IOService::start(provider))
        return false;
    uint32_t mode = 0u;
    PE_parse_boot_argn("piano-cdsp", &mode, sizeof(mode));
    if (mode == 0u) {
        IOLog("[piano-ane] piano-cdsp=0: H11ANEIn staying inert (not registering service)\n");
        return true;
    }
    initAneServiceCommon(this, "H11ANEIn");
    return true;
}

void H11ANEIn::stop(IOService *provider) { IOService::stop(provider); }

IOReturn H11ANEIn::newUserClient(task_t owningTask, void *securityID, UInt32 type,
                                 OSDictionary *properties, IOUserClient **handler)
{
    return createAneUserClient(this, owningTask, securityID, type, properties, handler);
}

IOReturn H11ANEIn::newUserClient(task_t owningTask, void *securityID, UInt32 type,
                                 IOUserClient **handler)
{
    return createAneUserClient(this, owningTask, securityID, type, nullptr, handler);
}

OSDefineMetaClassAndStructors(H11ANEInUserClient, IOUserClient)
OSDefineMetaClassAndStructors(H11ANEInDirectPathClient, H11ANEInUserClient)

bool H11ANEInUserClient::initWithTask(task_t owningTask, void *securityID, UInt32 type,
                                      OSDictionary *properties)
{
    if (!IOUserClient::initWithTask(owningTask, securityID, type, properties))
        return false;
    fTask = owningTask;
    fType = type;
    return true;
}

bool H11ANEInUserClient::start(IOService *provider) { return IOUserClient::start(provider); }
void H11ANEInUserClient::stop(IOService *provider)  { IOUserClient::stop(provider); }

IOReturn H11ANEInUserClient::clientClose()
{
    __atomic_fetch_add(&gAneTrace.closes, 1u, __ATOMIC_RELAXED);
    terminate();
    return kIOReturnSuccess;
}

IOReturn H11ANEInUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                                            IOExternalMethodDispatch *, OSObject *, void *)
{
    const int32_t callerPid = proc_selfpid();
    const uint32_t scInCnt  = args ? args->scalarInputCount : 0u;
    const uint32_t stInSz   = args ? args->structureInputSize : 0u;
    const uint32_t stOutCap = args ? args->structureOutputSize : 0u;
    const uint8_t  isAsync  = (args && args->asyncWakePort != MACH_PORT_NULL) ? 1u : 0u;

    if (gAneTrace.lock) {
        IOLockLock(gAneTrace.lock);
        uint32_t idx = gAneTrace.wrIdx++;
        AneTraceEntry &e = gAneTrace.ring[idx & 31u];
        e.pid         = callerPid;
        e.ucType      = fType;
        e.selector    = selector;
        e.scalarInCnt = scInCnt;
        e.structInSz  = stInSz;
        e.structOutSz = stOutCap;
        e.isAsync     = isAsync;
        IOLockUnlock(gAneTrace.lock);
    }
    const uint32_t callSeq = __atomic_fetch_add(&gAneTrace.calls, 1u, __ATOMIC_RELAXED);
    if (callSeq < 32u) {
        IOLog("[piano-ane] uc pid=%d type=%u sel=%u async=%u scIn=%u stIn=%u stOut=%u\n",
              callerPid, fType, selector, isAsync, scInCnt, stInSz, stOutCap);
    }

    if (__atomic_load_n(&gAneBridgeInit, __ATOMIC_ACQUIRE) != 2u) return kIOReturnUnsupported;
    AneBridgeState *br = gAneBridge;
    if (!args || stInSz > PIANO_ANE_MAX_STRUCT || scInCnt > 16u || (scInCnt && !args->scalarInput))
        return kIOReturnBadArgument;

    uint64_t ticks = 0ULL;
    nanoseconds_to_absolutetime(15000ULL * 1000000ULL, &ticks);
    const uint64_t endAbs = mach_absolute_time() + ticks;

    IOLockLock(br->lock);
    if (!br->activeWorkers) {
        IOLockUnlock(br->lock);
        return kIOReturnUnsupported;
    }
    int slotIdx = -1;
    for (uint32_t i = 0u; i < PIANO_ANE_BRIDGE_SLOTS; ++i) {
        if (br->slots[i].state == ANE_SLOT_FREE) {
            slotIdx = static_cast<int>(i);
            break;
        }
    }
    if (slotIdx < 0) {
        IOLockUnlock(br->lock);
        return kIOReturnNoResources;
    }

    AneBridgeSlot &slot = br->slots[slotIdx];
    slot.state = ANE_SLOT_PREPARING;
    const uint64_t requestId = br->nextReqId++;
    IOLockUnlock(br->lock);
    auto discard = [&](IOReturn error) {
        IOLockLock(br->lock);
        slot.state = ANE_SLOT_FREE;
        IOLockUnlock(br->lock);
        return error;
    };
    bzero(&slot.req, sizeof(slot.req));
    bzero(&slot.resp, sizeof(slot.resp));
    slot.req.reqId        = requestId;
    slot.req.pid          = static_cast<uint32_t>(callerPid);
    slot.req.ucType       = fType;
    slot.req.selector     = selector;
    slot.req.isAsync      = isAsync;
    slot.req.scalarInCnt  = (scInCnt <= 16u) ? scInCnt : 16u;
    slot.req.structInSz   = stInSz;
    slot.req.structOutCap = stOutCap;
    for (uint32_t i = 0u; i < slot.req.scalarInCnt; ++i) {
        slot.req.scalarIn[i] = args->scalarInput[i];
    }
    const uint32_t copyIn = (stInSz <= PIANO_ANE_MAX_STRUCT) ? stInSz : PIANO_ANE_MAX_STRUCT;
    if (copyIn > 0u) {
        if (args->structureInput) {
            memcpy(slot.req.structIn, args->structureInput, copyIn);
        } else if (!args->structureInputDescriptor ||
                   args->structureInputDescriptor->readBytes(0, slot.req.structIn, copyIn) != copyIn) {
            return discard(kIOReturnVMError);
        }
    }

    AneEvents events;
    if (selector == 2u && copyIn >= 0xc38u) {
        uint64_t addr = 0;
        memcpy(&addr, slot.req.structIn + 0xc30u, sizeof(addr));
        if (addr && current_task() != fTask) return discard(kIOReturnNotPrivileged);
        IOReturn status = events.prepare(addr, fTask, endAbs);
        if (status != kIOReturnSuccess) return discard(status);
    }

    IOLockLock(br->lock);
    if (!br->activeWorkers || mach_absolute_time() >= endAbs) {
        slot.state = ANE_SLOT_FREE;
        const IOReturn error = br->activeWorkers ? kIOReturnTimeout : kIOReturnAborted;
        IOLockUnlock(br->lock);
        return error;
    }
    if (selector == 0u && copyIn >= 24u) {
        memcpy(&fFrameDoneFunc, slot.req.structIn + 8u, sizeof(fFrameDoneFunc));
        memcpy(&fFrameDoneRefcon, slot.req.structIn + 16u, sizeof(fFrameDoneRefcon));
    }
    const auto callback = fFrameDoneFunc;
    const auto refcon = fFrameDoneRefcon;
    slot.state = ANE_SLOT_PENDING;
    IOLockWakeup(br->lock, &br->pendingEvt, false);

    IOReturn waitErr = kIOReturnSuccess;
    while (slot.state == ANE_SLOT_PENDING || slot.state == ANE_SLOT_INFLIGHT) {
        if (mach_absolute_time() >= endAbs) {
            waitErr = kIOReturnTimeout;
            break;
        }
        int w = IOLockSleepDeadline(br->lock, &slot.doneEvt, endAbs, THREAD_INTERRUPTIBLE);
        if (w == THREAD_INTERRUPTED) {
            waitErr = kIOReturnAborted;
            break;
        }
    }

    PianoCdspAneResp *localResp = IOMallocType(PianoCdspAneResp);
    if (!localResp) {
        slot.state = slot.state == ANE_SLOT_INFLIGHT ? ANE_SLOT_ABANDONED : ANE_SLOT_FREE;
        IOLockUnlock(br->lock);
        return kIOReturnNoMemory;
    }
    if (slot.state == ANE_SLOT_DONE) {
        waitErr = kIOReturnSuccess;
        memcpy(localResp, &slot.resp, sizeof(*localResp));
    }
    slot.state = slot.state == ANE_SLOT_INFLIGHT ? ANE_SLOT_ABANDONED : ANE_SLOT_FREE;
    IOLockUnlock(br->lock);

    if (waitErr != kIOReturnSuccess) {
        IOFreeType(localResp, PianoCdspAneResp);
        return waitErr;
    }

    if (args) {
        const uint32_t scOut = (localResp->scalarOutCnt <= args->scalarOutputCount && localResp->scalarOutCnt <= 16u)
                             ? localResp->scalarOutCnt
                             : ((args->scalarOutputCount <= 16u) ? args->scalarOutputCount : 16u);
        for (uint32_t i = 0u; i < scOut; ++i) {
            args->scalarOutput[i] = localResp->scalarOut[i];
        }
        args->scalarOutputCount = scOut;

        const uint32_t stOut = (localResp->structOutSz <= args->structureOutputSize &&
                                localResp->structOutSz <= PIANO_ANE_MAX_STRUCT)
                             ? localResp->structOutSz : 0u;
        if (stOut > 0u) {
            if (args->structureOutput) {
                memcpy(args->structureOutput, localResp->structOut, stOut);
            } else if (!args->structureOutputDescriptor ||
                       args->structureOutputDescriptor->writeBytes(0, localResp->structOut, stOut) != stOut) {
                IOFreeType(localResp, PianoCdspAneResp);
                return kIOReturnVMError;
            }
            args->structureOutputSize = stOut;
        }

        if (localResp->kr == KERN_SUCCESS) events.signal();

        IOReturn asyncKr = kIOReturnSuccess;
        if (isAsync && localResp->sendAsync != 0u) {
            OSAsyncReference64 ref{};
            bzero(ref, sizeof(ref));
            if (args->asyncReference)
                memcpy(ref, args->asyncReference, sizeof(ref));
            if (callback != 0ULL) {
                ref[kIOAsyncCalloutFuncIndex]   = callback;
                ref[kIOAsyncCalloutRefconIndex] = refcon;
            }
            const uint32_t refCnt = (localResp->asyncRefCnt <= 16u) ? localResp->asyncRefCnt : 16u;
            asyncKr = sendAsyncResult64(ref,
                                        static_cast<IOReturn>(localResp->asyncStatus),
                                        reinterpret_cast<io_user_reference_t *>(localResp->asyncRefs),
                                        refCnt);
        }
        if (callSeq < 32u) {
            IOLog("[piano-ane] done pid=%d sel=%u shEv(w=%u s=%u ok=%u) asyncKr=0x%x\n",
                  callerPid, selector, events.waits, events.signals, events.completed, asyncKr);
        }
    }
    const IOReturn kr = static_cast<IOReturn>(localResp->kr);
    IOFreeType(localResp, PianoCdspAneResp);
    return kr;
}
