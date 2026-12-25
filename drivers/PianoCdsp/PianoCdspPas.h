/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * PianoCdspPas.h: SM8750 (Xiaomi Pad 8 Pro / piano) Hexagon V79 CDSP
 * (PAS 37 cdsp_dtb @ 0x9EB00000 512 KiB, PAS 18 cdsp @ 0x9D200000 25 MiB,
 * global_sync @ 0x82600000 1 MiB VMID 0x1E) PAS/SCM bring-up, AOSS QMP,
 * RPMh DRV-2 proxy/perf votes, SMP2P, and GLINK setup.
 *
 * Cross-kext serialization:
 *   - Secure world (SMC64): PianoScmLock (sm8750_scm_owner, tag PianoScmTagCdsp)
 *   - RPMh RSC DRV-2 (0x16520000): sm8750_rpmh_drv2_owner (tag 0x43445350u)
 *   - IPCC (0x00406000): WRITE-ONLY kIpccSend (0x000C); NEVER reads/clears
 *     kIpccRecvId (0x0010) so PianoPower's ADSP/AOP doorbells are untouched!
 */
#pragma once

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_time.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <stdint.h>
#include <string.h>

#include <PianoDspMemory.h>
#define PIANO_SCM_LOCK_KERNEL 1
#include <PianoScmLock.h>

extern "C" {
#include "QcomGlink.h"
#include "QcomMdt.h"
#include "QcomQmp.h"
#include "QcomRpmh.h"
#include "QcomSmem.h"
#include "QcomSmp2p.h"
#include "Sm8750Scm.h"
#include "PianoCdspFirmware.h"
extern volatile uint32_t sm8750_rpmh_drv2_owner;
}

namespace piano_cdsp_pas {

static constexpr uint64_t kSmemPhys       = 0x81D00000ULL;
static constexpr uint32_t kSmemSize       = 0x00200000u;
static constexpr uint64_t kTcsrMutex      = 0x01F43000ULL; /* HW mutex 3 */
static constexpr uint64_t kIpccPhys       = 0x00406000ULL;
static constexpr uint32_t kIpccSize       = 0x00010000u;
static constexpr uint64_t kAossPhys       = 0x0C300000ULL;
static constexpr uint32_t kAossSize       = 0x00000400u;
static constexpr uint64_t kRscDrv2Phys    = 0x16520000ULL;
static constexpr uint32_t kRscSize        = 0x00010000u;
static constexpr uint32_t kRscTcsOff      = 0x00000D00u;
static constexpr uint64_t kCmdDbPhys      = 0x81C60000ULL;
static constexpr uint32_t kCmdDbSize      = 0x00020000u;

static constexpr uint64_t kCdspBase       = PIANO_CDSP_FW_BASE;     /* 0x9D200000 */
static constexpr uint64_t kCdspSize       = PIANO_CDSP_FW_BYTES;    /* 25 MiB */
static constexpr uint64_t kDtbBase        = PIANO_CDSP_DTB_BASE;    /* 0x9EB00000 */
static constexpr uint64_t kDtbSize        = PIANO_CDSP_DTB_BYTES;   /* 512 KiB */
static constexpr uint64_t kGlobalSyncBase = 0x82600000ULL;
static constexpr uint64_t kGlobalSyncSize = 0x00100000ULL;          /* 1 MiB */

static constexpr uint32_t kVmidHlos       = 0x03u;
static constexpr uint32_t kVmidCdsp       = 0x1Eu;
static constexpr uint32_t kPermRw         = 0x06u;

static constexpr uint32_t kPasCdspMain    = 18u;
static constexpr uint32_t kPasCdspDtb     = 37u;
static constexpr uint32_t kDrv2TagCdsp    = 0x43445350u;            /* "CDSP" */

static constexpr uint16_t kRemotePid      = 5u; /* SMEM host CDSP */
static constexpr uint16_t kItemIn         = 94u;
static constexpr uint16_t kItemOut        = 432u;
static constexpr uint16_t kItemCrash      = 601u;
static constexpr uint16_t kItemGlinkDesc  = 478u;
static constexpr uint16_t kItemGlinkTx    = 479u;
static constexpr uint16_t kItemGlinkRx    = 480u;
static constexpr uint32_t kGlinkFifoBytes = 16384u;

static constexpr uint32_t kIpccClientAop  = 0u;
static constexpr uint32_t kIpccClientCdsp = 6u;
static constexpr uint32_t kIpccSigGlink   = 0u;
static constexpr uint32_t kIpccSigSmp2p   = 2u;
static constexpr uint32_t kIpccSendOff    = 0x000Cu;

static constexpr uint32_t kBitFatal       = 1u << 0;
static constexpr uint32_t kBitReady       = 1u << 1;
static constexpr uint32_t kBitHandover    = 1u << 2;

enum Stage : int32_t {
    StIdle     = 0,
    StSurveyed = 1,
    StFirmware = 2,
    StSmp2p    = 3,
    StQmp      = 4,
    StRails    = 5,
    StDtbLoad  = 6,
    StMainLoad = 7,
    StDtbAuth  = 8,
    StMainAuth = 9,
    StReady    = 10,
    StGlinkUp  = 11,
    StRefused  = -99,
};

struct Window {
    IOMemoryMap *map = nullptr;
    volatile uint8_t *va = nullptr;

    bool open(uint64_t phys, uint64_t size, IOOptionBits cache = kIOMapInhibitCache)
    {
        if (map) return true;
        IODeviceMemory *m = IODeviceMemory::withRange(phys, size);
        if (!m) return false;
        map = m->map(kIOMapAnywhere | cache);
        m->release();
        va = map ? reinterpret_cast<volatile uint8_t *>(map->getVirtualAddress()) : nullptr;
        return va != nullptr;
    }

    void close()
    {
        if (map) { map->release(); map = nullptr; va = nullptr; }
    }

    uint32_t rd32(uint64_t off) const
    {
        uint32_t v = *reinterpret_cast<volatile uint32_t *>(va + off);
        __asm__ volatile("dsb sy" ::: "memory");
        return v;
    }

    void wr32(uint64_t off, uint32_t val) const
    {
        *reinterpret_cast<volatile uint32_t *>(va + off) = val;
        __asm__ volatile("dsb sy" ::: "memory");
    }
};

struct Image {
    void *file = nullptr;
    uint64_t size = 0;
    QcomMdtImage mdt{};
    IOBufferMemoryDescriptor *meta = nullptr;
};

struct PasState {
    volatile int32_t running = 0;
    volatile int32_t stage = StIdle;
    volatile int32_t refused = 0;
    volatile int32_t lastErr = 0;
    char errClass[32] = "NONE";
    char detail[160] = "";
    char crashText[96] = "";

    uint32_t smemBits = 0;
    int32_t  preSlaveBits = -1;
    int32_t  postSlaveBits = -1;
    uint32_t aossInfo = 0;
    uint32_t qmpOk = 0;
    uint32_t cxAddr = 0, mxAddr = 0, nspAddr = 0;
    uint32_t co0Addr = 0, xoAddr = 0;
    uint32_t cxLvl = 0, mxLvl = 0, nspLvl = 0;
    uint32_t voteDone = 0;
    uint32_t dtbSize = 0, mainSize = 0;
    uint32_t readyMs = 0;
    uint32_t ssrAcks = 0;
    uint32_t handedOver = 0;

    int32_t  globalSyncStatus = -1;
    int64_t  globalSyncX0 = 0;
    uint64_t globalSyncX1 = 0;

    int64_t  pasSupX0[2] = {}; /* {18, 37} */
    uint64_t pasSupX1[2] = {};

    QcomGlink glink{};
    QcomGlinkChannel *frpcChan = nullptr;
    uint8_t rxStorage[16384] __attribute__((aligned(8)));
    volatile bool glinkChanUp = false;
    volatile uint32_t nspBoostRefs = 0;
};

static PasState gPas{};
static Image gDtbImg{}, gMainImg{};
static Window gSmemW{}, gMutexW{}, gIpccW{}, gAossW{}, gRscW{};
static QcomRpmhResource gCx{}, gMx{}, gNsp{};
static QcomRpmhResource gCo0{}, gSh0{}, gMc0{}, gXo{};
static uint32_t gCxMax = 0, gMxMax = 0, gNspMax = 0;
static bool gRailsLookedUp = false;

static volatile int32_t sGlobalSyncAssigned = 0;
static IOLock *gScmCallMutex = nullptr;
static Sm8750Scm gScm{};
static bool gScmInited = false;
static PIANO_SCM_KERNEL_LOCK(gCdspScmLock, PianoScmTagCdsp, "PianoCdsp");

static uint64_t scmNowUs(void *)
{
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000ULL;
}

static void scmSleepUs(void *, uint32_t us)
{
    if (us >= 1000u) IOSleep(us / 1000u);
    else if (us > 0u) IODelay(us);
}

static void scmLockCb(void *)
{
    if (gScmCallMutex) IOLockLock(gScmCallMutex);
    (void)piano_scm_kernel_take(&gCdspScmLock);
}

static void scmUnlockCb(void *)
{
    piano_scm_kernel_give(&gCdspScmLock);
    if (gScmCallMutex) IOLockUnlock(gScmCallMutex);
}

static const Sm8750ScmOps kCdspScmOps = {
    nullptr,
    Sm8750ScmSmcInstruction,
    scmNowUs,
    scmSleepUs,
    scmLockCb,
    scmUnlockCb,
    nullptr,
    nullptr,
};

static void ensureScmInit()
{
    if (gScmInited) return;
    if (!gScmCallMutex) gScmCallMutex = IOLockAlloc();
    Sm8750ScmInit(&gScm, &kCdspScmOps);
    gScm.budget_us = 5000000u; /* 5s budget for PAS auth_and_reset */
    gScmInited = true;
}

static inline uint32_t ipccId(uint32_t client, uint32_t sig)
{
    return ((client & 0xFFFFu) << 16) | (sig & 0xFFFFu);
}

static inline void kickIpcc(uint32_t client, uint32_t sig)
{
    if (gIpccW.va) gIpccW.wr32(kIpccSendOff, ipccId(client, sig));
}

static void kickAop(void *)       { kickIpcc(kIpccClientAop, kIpccSigGlink); }
static void kickSmp2p()           { kickIpcc(kIpccClientCdsp, kIpccSigSmp2p); }
static void kickCdspGlink(void *) { kickIpcc(kIpccClientCdsp, kIpccSigGlink); }

static void setFail(int32_t st, int32_t err, const char *cls, const char *msg, bool fuseRefuse = false)
{
    gPas.lastErr = err;
    gPas.stage = fuseRefuse ? StRefused : -st;
    if (fuseRefuse) __atomic_store_n(&gPas.refused, 1, __ATOMIC_RELEASE);
    strlcpy(gPas.errClass, cls ? cls : "ERR", sizeof(gPas.errClass));
    strlcpy(gPas.detail, msg ? msg : "", sizeof(gPas.detail));
    IOLog("[piano-cdsp-pas] FAIL stage=%d err=%d class=%s detail=%s refused=%d\n",
          st, err, gPas.errClass, gPas.detail, static_cast<int>(gPas.refused));
}

static bool lockSmem()
{
    for (unsigned i = 0; i < 1000u; ++i) {
        gMutexW.wr32(0, 1u);
        if (gMutexW.rd32(0) == 1u) return true;
        IODelay(10);
    }
    return false;
}

static void unlockSmem() { gMutexW.wr32(0, 0u); }

static int allocSmemItem(QcomSmem *smem, QcomSmemPartition *part, uint16_t itemId, uint32_t size)
{
    if (!lockSmem()) return -16;
    const int rc = qcom_smem_alloc(smem, part, itemId, size);
    unlockSmem();
    return (rc == QcomSmemExists) ? 0 : rc;
}

static volatile uint8_t *findSmemItem(QcomSmem *smem, const QcomSmemPartition *part, uint16_t id, uint32_t *outSize)
{
    uint32_t at = 0, bytes = 0;
    if (qcom_smem_find(smem, part, id, &at, &bytes) != 0) return nullptr;
    if (outSize) *outSize = bytes;
    return gSmemW.va + at;
}

static void readCrashReason(QcomSmem *smem)
{
    QcomSmemPartition global{};
    uint32_t at = 0, sz = 0;
    if (qcom_smem_partition(smem, QCOM_SMEM_HOST_GLOBAL, QCOM_SMEM_HOST_GLOBAL, &global) != 0 ||
        qcom_smem_find(smem, &global, kItemCrash, &at, &sz) != 0 || sz == 0u)
        return;
    size_t n = 0;
    for (; n + 1u < sizeof(gPas.crashText) && n < sz; ++n) {
        const char c = static_cast<char>(gSmemW.va[at + n]);
        if (!c) break;
        gPas.crashText[n] = (c >= 32 && c < 127) ? c : '.';
    }
    gPas.crashText[n] = '\0';
}

static bool mapBaseWindows()
{
    return gSmemW.open(kSmemPhys, kSmemSize) &&
           gMutexW.open(kTcsrMutex, 0x1000u) &&
           gIpccW.open(kIpccPhys, kIpccSize) &&
           gAossW.open(kAossPhys, kAossSize) &&
           gRscW.open(kRscDrv2Phys, kRscSize);
}

static int fwReadCb(void *ctx, uint64_t off, void *to, size_t len)
{
    return piano_cdsp_fw_read(ctx, off, to, len);
}

static void releaseImage(Image &img)
{
    if (img.file) { piano_cdsp_fw_close(img.file); img.file = nullptr; }
    if (img.meta) { img.meta->release(); img.meta = nullptr; }
    img.size = 0;
}

static int openAndParseImage(Image &img, const char *path)
{
    releaseImage(img);
    int rc = piano_cdsp_fw_open(path, &img.file, &img.size);
    if (rc != 0) return rc;
    int prc = qcom_mdt_parse(&img.mdt, img.size, fwReadCb, img.file);
    if (prc != 0) {
        releaseImage(img);
        return 1000 - prc;
    }
    return 0;
}

static bool drv2Acquire()
{
    for (unsigned step = 0; step < 200000u; ++step) {
        uint32_t expected = 0u;
        if (__atomic_compare_exchange_n(&sm8750_rpmh_drv2_owner, &expected, kDrv2TagCdsp,
                                        false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
            return true;
        IODelay(10);
    }
    IOLog("[piano-cdsp-pas] DRV-2 lock held by %#x for 2s\n",
          __atomic_load_n(&sm8750_rpmh_drv2_owner, __ATOMIC_ACQUIRE));
    return false;
}

static void drv2Release()
{
    uint32_t expected = kDrv2TagCdsp;
    (void)__atomic_compare_exchange_n(&sm8750_rpmh_drv2_owner, &expected, 0u,
                                      false, __ATOMIC_RELEASE, __ATOMIC_RELAXED);
}

static bool lookupRails()
{
    if (gRailsLookedUp) return true;
    Window dbW{};
    if (!dbW.open(kCmdDbPhys, kCmdDbSize)) return false;
    uint8_t *copy = static_cast<uint8_t *>(IOMalloc(kCmdDbSize));
    if (!copy) { dbW.close(); return false; }
    for (uint64_t i = 0; i < kCmdDbSize; i += 4u) {
        const uint32_t w = dbW.rd32(i);
        memcpy(copy + i, &w, 4u);
    }
    dbW.close();

    const bool ok = (qcom_cmd_db_find(copy, kCmdDbSize, "cx.lvl", &gCx) == 0 &&
                     qcom_cmd_db_find(copy, kCmdDbSize, "mxc.lvl", &gMx) == 0 &&
                     qcom_cmd_db_find(copy, kCmdDbSize, "nsp.lvl", &gNsp) == 0 &&
                     qcom_rpmh_level_index(&gCx, 0xFFFFFFFFu, &gCxMax) == 0 &&
                     qcom_rpmh_level_index(&gMx, 0xFFFFFFFFu, &gMxMax) == 0 &&
                     qcom_rpmh_level_index(&gNsp, 0xFFFFFFFFu, &gNspMax) == 0);
    (void)qcom_cmd_db_find(copy, kCmdDbSize, "CO0", &gCo0);
    (void)qcom_cmd_db_find(copy, kCmdDbSize, "SH0", &gSh0);
    (void)qcom_cmd_db_find(copy, kCmdDbSize, "MC0", &gMc0);
    (void)qcom_cmd_db_find(copy, kCmdDbSize, "xo.lvl", &gXo);
    IOFree(copy, kCmdDbSize);
    if (ok) {
        gPas.cxAddr  = gCx.address;  gPas.cxLvl  = gCxMax;
        gPas.mxAddr  = gMx.address;  gPas.mxLvl  = gMxMax;
        gPas.nspAddr = gNsp.address; gPas.nspLvl = gNspMax;
        gPas.co0Addr = gCo0.address;
        gPas.xoAddr  = gXo.address;
        gRailsLookedUp = true;
    }
    return ok;
}

static int rpmhSendLocked(const uint32_t *addrs, const uint32_t *vals, unsigned count, bool *outDone = nullptr)
{
    if (!gRscW.va || count == 0u || count > 4u) return -22;
    if (!drv2Acquire()) return -16;
    const QcomRscLayout layout = qcom_rsc_layout(gRscW.rd32(0));
    constexpr unsigned kTcs = 1u;
    const uint32_t irqBit = 1u << kTcs;
    QcomRpmhWrite writes[20]{};
    const unsigned n = qcom_rpmh_active_request(&layout, kTcs, addrs, vals, count, writes, 20u);
    if (!n) {
        drv2Release();
        return -22;
    }

    const uint32_t irqEn = gRscW.rd32(kRscTcsOff + 0u);
    if ((irqEn & irqBit) == 0u) gRscW.wr32(kRscTcsOff + 0u, irqEn | irqBit);
    gRscW.wr32(kRscTcsOff + layout.irq_clear, irqBit);
    for (unsigned i = 0; i < n; ++i)
        gRscW.wr32(kRscTcsOff + writes[i].offset, writes[i].value);

    bool done = false;
    for (unsigned t = 0; t < 200u; ++t) {
        if (gRscW.rd32(kRscTcsOff + layout.irq_status) & irqBit) { done = true; break; }
        IODelay(200);
    }
    const unsigned m = qcom_rpmh_finish(&layout, kTcs, writes, 20u);
    for (unsigned i = 0; i < m; ++i)
        gRscW.wr32(kRscTcsOff + writes[i].offset, writes[i].value);
    drv2Release();
    if (outDone) *outDone = done;
    return 0;
}

static int voteRails(uint32_t cxLvl, uint32_t mxLvl, uint32_t nspLvl)
{
    if (!gRscW.va || !lookupRails()) return -2;
    const uint32_t addrs[3] = { gCx.address, gMx.address, gNsp.address };
    const uint32_t vals[3]  = { cxLvl, mxLvl, nspLvl };
    bool done = false;
    const int rc = rpmhSendLocked(addrs, vals, 3u, &done);
    gPas.voteDone = done ? 1u : 0u;
    return rc;
}

static void releaseCdspProxyRails()
{
    /* Retain shared MXC (used by Iris VPU & DPU); release CX and NSP proxy votes. */
    const uint32_t addrs[2] = { gCx.address, gNsp.address };
    const uint32_t vals[2]  = { 0u, 0u };
    bool done = false;
    const int rc = rpmhSendLocked(addrs, vals, 2u, &done);
    gPas.voteDone = done ? 1u : 0u;
    IOLog("[piano-cdsp-pas] proxy rail release (retained MXC) rc=%d done=%u\n", rc, gPas.voteDone);
}

static void voteBusAndXo(bool enable)
{
    if (!gRscW.va || !lookupRails()) return;
    uint32_t addrs[4]{};
    uint32_t vals[4]{};
    unsigned cnt = 0u;
    if (enable) {
        if (gCo0.address) { addrs[cnt] = gCo0.address; vals[cnt++] = 0x6FFFFFFFu; }
        if (gSh0.address) { addrs[cnt] = gSh0.address; vals[cnt++] = 0x6FFFFFFFu; }
        if (gMc0.address) { addrs[cnt] = gMc0.address; vals[cnt++] = 0x6FFFFFFFu; }
        if (gXo.address)  { addrs[cnt] = gXo.address;  vals[cnt++] = 3u; }
    } else {
        if (gCo0.address) { addrs[cnt] = gCo0.address; vals[cnt++] = 0x40000000u; }
        if (gXo.address)  { addrs[cnt] = gXo.address;  vals[cnt++] = 0u; }
    }
    if (cnt > 0u) (void)rpmhSendLocked(addrs, vals, cnt);
}

static inline void voteNspPerf(bool enable, uint32_t level)
{
    if (!gRscW.va || !lookupRails()) return;
    uint32_t addrs[2]{};
    uint32_t vals[2]{};
    unsigned cnt = 0u;
    const uint32_t nspVal = enable ? ((level > 0u && level <= gNspMax) ? level : gNspMax) : 0u;
    if (gNsp.address) { addrs[cnt] = gNsp.address; vals[cnt++] = nspVal; }
    if (gCo0.address) { addrs[cnt] = gCo0.address; vals[cnt++] = enable ? 0x6FFFFFFFu : 0x40000000u; }
    if (cnt > 0u) (void)rpmhSendLocked(addrs, vals, cnt);
}

static inline void mmioWriteSafe(volatile uint8_t *dst, const uint8_t *src, size_t n)
{
    size_t i = 0;
    while (i < n && ((reinterpret_cast<uintptr_t>(dst + i) & 7u) != 0u)) { dst[i] = src[i]; i++; }
    while (i + 8u <= n) {
        uint64_t v = 0;
        memcpy(&v, src + i, 8u);
        *reinterpret_cast<volatile uint64_t *>(dst + i) = v;
        i += 8u;
    }
    while (i < n) { dst[i] = src[i]; i++; }
}

static inline void mmioZeroSafe(volatile uint8_t *dst, size_t n)
{
    size_t i = 0;
    while (i < n && ((reinterpret_cast<uintptr_t>(dst + i) & 7u) != 0u)) { dst[i] = 0; i++; }
    while (i + 8u <= n) { *reinterpret_cast<volatile uint64_t *>(dst + i) = 0ULL; i += 8u; }
    while (i < n) { dst[i] = 0; i++; }
}

/* Single-shot VMID assignment for global_sync@82600000 (1 MiB): HLOS -> {HLOS(RW), CDSP(RW)}. */
static void assignGlobalSyncOnce()
{
    int32_t expected = 0;
    if (!__atomic_compare_exchange_n(&sGlobalSyncAssigned, &expected, 1, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return;

    ensureScmInit();
    IOBufferMemoryDescriptor *page = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task,
        static_cast<IOOptionBits>(kIODirectionInOut) | kIOMemoryPhysicallyContiguous,
        4096u, 0x000000FFFFFFF000ULL);
    if (!page || page->prepare(kIODirectionInOut) != kIOReturnSuccess) {
        if (page) page->release();
        gPas.globalSyncStatus = -12;
        return;
    }
    IOMemoryMap *ncMap = page->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapInhibitCache);
    if (!ncMap) {
        page->complete(kIODirectionInOut);
        page->release();
        gPas.globalSyncStatus = -12;
        return;
    }
    IOByteCount segLen = 0;
    const uint64_t pa = page->getPhysicalSegment(0, &segLen);
    volatile uint8_t *va = reinterpret_cast<volatile uint8_t *>(ncMap->getVirtualAddress());
    if (!pa || !va || segLen < 4096u) {
        ncMap->release();
        page->complete(kIODirectionInOut);
        page->release();
        gPas.globalSyncStatus = -12;
        return;
    }

    uint8_t buf[512];
    bzero(buf, sizeof(buf));
    /* [0x000] struct qcom_scm_mem_map_info { le64 mem_addr, le64 mem_size } */
    uint64_t mapInfo[2] = { kGlobalSyncBase, kGlobalSyncSize };
    memcpy(buf + 0x000, mapInfo, sizeof(mapInfo));
    /* [0x040] src_vm = { le32 HLOS(0x03) } */
    uint32_t srcVm = kVmidHlos;
    memcpy(buf + 0x040, &srcVm, sizeof(srcVm));
    /* [0x080] dest[2] = struct qcom_scm_current_perm_info (24 B each = 48 B) */
    struct __attribute__((packed)) PermInfo {
        uint32_t vmid;
        uint32_t perm;
        uint64_t ctx;
        uint32_t ctx_size;
        uint32_t unused;
    } dest[2] = {
        { kVmidHlos, kPermRw, 0ULL, 0u, 0u },
        { kVmidCdsp, kPermRw, 0ULL, 0u, 0u },
    };
    memcpy(buf + 0x080, dest, sizeof(dest));
    /* [0x100] ext_args[7] = { src_sz=4, dest_phys, dest_sz=48, spare=0, 0, 0, 0 } */
    uint64_t extArgs[7] = { 4ULL, pa + 0x080ULL, sizeof(dest), 0ULL, 0ULL, 0ULL, 0ULL };
    memcpy(buf + 0x100, extArgs, sizeof(extArgs));

    mmioZeroSafe(va, 4096u);
    mmioWriteSafe(va, buf, sizeof(buf));
    __asm__ volatile("dsb sy" ::: "memory");

    Sm8750SmcResult res{};
    const Sm8750ScmStatus st = Sm8750ScmAssignMem(&gScm, pa + 0x000ULL, sizeof(mapInfo),
                                                  pa + 0x040ULL, pa + 0x100ULL, &res);
    gPas.globalSyncStatus = static_cast<int32_t>(st);
    gPas.globalSyncX0     = res.x0;
    gPas.globalSyncX1     = res.x1;

    ncMap->release();
    page->complete(kIODirectionInOut);
    page->release();

    IOLog("[piano-cdsp-pas] global_sync assign (0x%llx+0x%llx HLOS->HLOS+CDSP): st=%d x0=%lld x1=%#llx\n",
          static_cast<unsigned long long>(kGlobalSyncBase),
          static_cast<unsigned long long>(kGlobalSyncSize),
          static_cast<int>(st), static_cast<long long>(res.x0),
          static_cast<unsigned long long>(res.x1));
}

static int authenticateHeader(Image &img, uint32_t pasId, uint64_t base, Sm8750SmcResult *outRet)
{
    const uint64_t rawBytes = qcom_mdt_metadata_size(&img.mdt);
    if (rawBytes == 0u || rawBytes > 256u * 1024u) return -5;
    const uint64_t bytes = (rawBytes + 0xFFFu) & ~0xFFFULL;
    if (img.meta) { img.meta->release(); img.meta = nullptr; }
    img.meta = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task,
        static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous),
        bytes, 0x000000FFFFFFF000ULL);
    if (!img.meta || img.meta->prepare(kIODirectionInOut) != kIOReturnSuccess) return -12;
    IOMemoryMap *ncMap = img.meta->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapInhibitCache);
    if (!ncMap) return -12;
    uint8_t *tmp = static_cast<uint8_t *>(IOMalloc(static_cast<size_t>(rawBytes)));
    if (!tmp) { ncMap->release(); return -12; }
    if (qcom_mdt_metadata(&img.mdt, fwReadCb, img.file, tmp, rawBytes) != 0) {
        IOFree(tmp, static_cast<size_t>(rawBytes));
        ncMap->release();
        return -5;
    }
    volatile uint8_t *ncDst = reinterpret_cast<volatile uint8_t *>(ncMap->getVirtualAddress());
    mmioZeroSafe(ncDst, static_cast<size_t>(bytes));
    mmioWriteSafe(ncDst, tmp, static_cast<size_t>(rawBytes));
    __asm__ volatile("dsb sy" ::: "memory");
    IOFree(tmp, static_cast<size_t>(rawBytes));
    ncMap->release();

    IOByteCount segLen = 0;
    const uint64_t phys = img.meta->getPhysicalSegment(0, &segLen);
    if (!phys || segLen < rawBytes) return -12;

    Sm8750SmcResult r{};
    Sm8750ScmStatus st = Sm8750ScmPasInitImage(&gScm, pasId, phys, &r);
    if (outRet) *outRet = r;
    IOLog("[piano-cdsp-pas] PAS_INIT_IMAGE pas=%u phys=%#llx -> st=%d x0=%lld x1=%#llx\n",
          pasId, static_cast<unsigned long long>(phys), static_cast<int>(st),
          static_cast<long long>(r.x0), static_cast<unsigned long long>(r.x1));
    if (st != Sm8750ScmOk) return -1;

    if (img.mdt.relocatable) {
        const uint64_t span = qcom_mdt_span(&img.mdt);
        Sm8750SmcResult mr{};
        st = Sm8750ScmPasMemSetup(&gScm, pasId, base, span, &mr);
        if (outRet) *outRet = mr;
        IOLog("[piano-cdsp-pas] PAS_MEM_SETUP pas=%u base=%#llx span=%#llx -> st=%d x0=%lld x1=%#llx\n",
              pasId, static_cast<unsigned long long>(base), static_cast<unsigned long long>(span),
              static_cast<int>(st), static_cast<long long>(mr.x0), static_cast<unsigned long long>(mr.x1));
        if (st != Sm8750ScmOk) return -2;
    }
    return 0;
}

static int loadSegments(Image &img, uint64_t base, uint64_t size)
{
    Window region{};
    if (!region.open(base, size, kIOMapWriteCombineCache)) return -12;
    constexpr size_t kChunk = 256u * 1024u;
    uint8_t *bounce = static_cast<uint8_t *>(IOMalloc(kChunk));
    int rc = bounce ? 0 : -12;
    for (unsigned i = 0; !rc && i < img.mdt.count; ++i) {
        const QcomMdtSegment &s = img.mdt.segment[i];
        if (!s.load) continue;
        uint64_t at = 0;
        if (qcom_mdt_place(&img.mdt, i, base, size, &at) != 0) { rc = -7; break; }
        volatile uint8_t *to = region.va + at;
        for (uint64_t done = 0; !rc && done < s.file_size;) {
            const size_t n = (s.file_size - done < kChunk) ? static_cast<size_t>(s.file_size - done) : kChunk;
            if (piano_cdsp_fw_read(img.file, s.file_offset + done, bounce, n) != 0) { rc = -5; break; }
            mmioWriteSafe(to + done, bounce, n);
            done += n;
        }
        if (!rc && s.memory_size > s.file_size)
            mmioZeroSafe(to + s.file_size, static_cast<size_t>(s.memory_size - s.file_size));
    }
    __asm__ volatile("dsb sy" ::: "memory");
    if (bounce) IOFree(bounce, kChunk);
    region.close();
    return rc;
}

static int runSurveyOnly()
{
    ensureScmInit();
    gPas.crashText[0] = '\0';
    strlcpy(gPas.errClass, "NONE", sizeof(gPas.errClass));
    gPas.detail[0] = '\0';

    if (!mapBaseWindows()) {
        setFail(StSurveyed, -12, "MAP_FAILED", "mapBaseWindows");
        return ENOMEM;
    }

    QcomSmem smem = { gSmemW.va, kSmemSize };
    QcomSmemPartition part{};
    uint32_t bits = 0;
    if (qcom_smem_partition(&smem, QCOM_SMEM_HOST_APPS, kRemotePid, &part) == 0) {
        bits |= 1u << 8;
        const uint16_t ids[5] = { kItemIn, kItemOut, kItemGlinkDesc, kItemGlinkTx, kItemGlinkRx };
        for (unsigned i = 0; i < 5u; ++i) {
            if (findSmemItem(&smem, &part, ids[i], nullptr))
                bits |= 1u << i;
        }
    }
    QcomSmemPartition global{};
    if (qcom_smem_partition(&smem, QCOM_SMEM_HOST_GLOBAL, QCOM_SMEM_HOST_GLOBAL, &global) == 0)
        bits |= 1u << 9;
    gPas.smemBits = bits;
    gPas.preSlaveBits = -1;
    if (bits & (1u << 0)) {
        if (volatile uint8_t *in = findSmemItem(&smem, &part, kItemIn, nullptr)) {
            QcomSmp2p view{};
            view.in = reinterpret_cast<volatile uint32_t *>(in);
            view.local_pid = 0;
            view.remote_pid = kRemotePid;
            if (qcom_smp2p_check_in(view.in, 0, kRemotePid) == 0) {
                const int idx = qcom_smp2p_find_in(&view, "slave-kernel");
                if (idx >= 0) gPas.preSlaveBits = static_cast<int32_t>(qcom_smp2p_in_value(&view, idx));
            }
        }
    }
    readCrashReason(&smem);
    gPas.aossInfo = (gAossW.rd32(0) == 0x4D41494Cu) ? 1u : 0u;
    (void)lookupRails();

    const uint32_t pasIds[2] = { kPasCdspMain, kPasCdspDtb };
    for (unsigned i = 0; i < 2u; ++i) {
        int sup = 0;
        Sm8750SmcResult r{};
        (void)Sm8750ScmPasIsSupported(&gScm, pasIds[i], &sup, &r);
        gPas.pasSupX0[i] = r.x0;
        gPas.pasSupX1[i] = r.x1;
    }

    int rcDtb = openAndParseImage(gDtbImg, "modem:cdsp_dtb");
    int rcMain = openAndParseImage(gMainImg, "modem:cdsp");
    gPas.dtbSize = rcDtb == 0 ? static_cast<uint32_t>(gDtbImg.size) : 0u;
    gPas.mainSize = rcMain == 0 ? static_cast<uint32_t>(gMainImg.size) : 0u;
    releaseImage(gDtbImg);
    releaseImage(gMainImg);

    if (rcDtb != 0 || rcMain != 0) {
        snprintf(gPas.detail, sizeof(gPas.detail), "fw_missing dtb=%d main=%d", rcDtb, rcMain);
        strlcpy(gPas.errClass, "FW_MISSING", sizeof(gPas.errClass));
        gPas.lastErr = rcDtb ? rcDtb : rcMain;
    } else {
        snprintf(gPas.detail, sizeof(gPas.detail), "survey_ok dtb=%uB main=%uB smem=0x%x",
                 gPas.dtbSize, gPas.mainSize, gPas.smemBits);
        strlcpy(gPas.errClass, "OK", sizeof(gPas.errClass));
        gPas.lastErr = 0;
    }
    if (__atomic_load_n(&gPas.stage, __ATOMIC_ACQUIRE) != StGlinkUp &&
        __atomic_load_n(&gPas.refused, __ATOMIC_ACQUIRE) == 0) {
        gPas.stage = StSurveyed;
    }
    IOLog("[piano-cdsp-pas] %s\n", gPas.detail);
    return 0;
}

static bool sendQmpLoadState(bool on)
{
    if (!gAossW.va) return false;
    QcomQmp qmp{};
    qcom_qmp_init(&qmp, reinterpret_cast<volatile uint32_t *>(gAossW.va), kAossSize, kickAop, nullptr);
    for (unsigned t = 0; t < 200u && qcom_qmp_step(&qmp) > 0 && qmp.state != QcomQmpOpen; ++t) IOSleep(5);
    bool sentOk = false;
    if (qmp.state == QcomQmpOpen) {
        const char *msg = on ? "{class: image, res: load_state, name: cdsp, val: on}"
                             : "{class: image, res: load_state, name: cdsp, val: off}";
        if (qcom_qmp_send(&qmp, msg) == QcomQmpSending) {
            for (unsigned t = 0; t < 200u && qcom_qmp_step(&qmp) != QcomQmpOpen; ++t) IOSleep(5);
            if (qmp.state == QcomQmpOpen) sentOk = true;
            else qcom_qmp_abandon(&qmp);
        }
    }
    return sentOk;
}

static int bringupSync(const QcomGlinkClient *glinkClient, void *clientCtx)
{
    if (__atomic_load_n(&gPas.stage, __ATOMIC_ACQUIRE) == StGlinkUp) return 0;
    if (__atomic_load_n(&gPas.refused, __ATOMIC_ACQUIRE) != 0) {
        IOLog("[piano-cdsp-pas] refused fuse active; call op=3 to reset before retry\n");
        return EIO;
    }

    (void)runSurveyOnly();

    int rc = openAndParseImage(gDtbImg, "modem:cdsp_dtb");
    if (rc != 0) { setFail(StFirmware, rc, "FW_MISSING", "modem:cdsp_dtb"); return rc; }
    rc = openAndParseImage(gMainImg, "modem:cdsp");
    if (rc != 0) { releaseImage(gDtbImg); setFail(StFirmware, rc, "FW_MISSING", "modem:cdsp"); return rc; }
    gPas.stage = StFirmware;

    QcomSmem smem = { gSmemW.va, kSmemSize };
    QcomSmemPartition part{};
    if (qcom_smem_partition(&smem, QCOM_SMEM_HOST_APPS, kRemotePid, &part) != 0) {
        releaseImage(gDtbImg); releaseImage(gMainImg);
        setFail(StSmp2p, -2, "SMEM_NO_PART", "APPS-CDSP SMEM partition missing", true);
        return ENODEV;
    }

    rc = allocSmemItem(&smem, &part, kItemOut, QCOM_SMP2P_ITEM_BYTES);
    volatile uint8_t *outItem = findSmemItem(&smem, &part, kItemOut, nullptr);
    if (rc != 0 || !outItem) {
        releaseImage(gDtbImg); releaseImage(gMainImg);
        setFail(StSmp2p, rc ? rc : -2, "SMP2P_ALLOC", "item 432", true);
        return EIO;
    }
    (void)allocSmemItem(&smem, &part, kItemGlinkDesc, 16u);
    (void)allocSmemItem(&smem, &part, kItemGlinkTx, kGlinkFifoBytes);
    if (volatile uint8_t *descItem = findSmemItem(&smem, &part, kItemGlinkDesc, nullptr)) {
        volatile uint32_t *d = reinterpret_cast<volatile uint32_t *>(descItem);
        d[0] = 0u; d[1] = 0u; d[2] = 0u; d[3] = 0u;
        __asm__ volatile("dsb sy" ::: "memory");
    }

    QcomSmp2p p2p{};
    volatile uint32_t *outW = reinterpret_cast<volatile uint32_t *>(outItem);
    if (outW[0] != QCOM_SMP2P_MAGIC) {
        qcom_smp2p_init_out(&p2p, outW, 0, kRemotePid);
        (void)qcom_smp2p_add_entry(&p2p, "master-kernel");
    } else {
        p2p.out = outW;
        p2p.local_pid = 0;
        p2p.remote_pid = kRemotePid;
        p2p.ssr_acked = (outW[4] & QCOM_SMP2P_FLAG_RESTART_ACK) ? 1u : 0u;
    }
    kickSmp2p();
    gPas.stage = StSmp2p;

    /* 1. Vote CO0/SH0/MC0 + xo.lvl, send AOSS QMP cdsp=on, vote cx/mxc/nsp proxy rails HIGH */
    voteBusAndXo(true);
    gPas.qmpOk = sendQmpLoadState(true) ? 1u : 0u;
    gPas.stage = StQmp;

    const bool haveRails = (voteRails(gCxMax, gMxMax, gNspMax) == 0);
    gPas.stage = StRails;

    /* 2. Single-shot VMID assignment for global_sync@82600000 (HLOS -> HLOS+CDSP) */
    assignGlobalSyncOnce();

    /* 3. DTB (PAS 37): hold secure-call lock across init_image -> mem_setup -> load -> auth_and_reset */
    Sm8750SmcResult scmR{};
    (void)piano_scm_kernel_take(&gCdspScmLock);
    rc = authenticateHeader(gDtbImg, kPasCdspDtb, kDtbBase, &scmR);
    if (rc != 0) {
        piano_scm_kernel_give(&gCdspScmLock);
        setFail(StDtbLoad, rc, "PAS_DTB_INIT_FAIL", "CDSP DTB PAS 37 init failed", true);
        if (haveRails) releaseCdspProxyRails();
        voteBusAndXo(false);
        (void)sendQmpLoadState(false);
        releaseImage(gDtbImg); releaseImage(gMainImg);
        return EIO;
    }
    if ((rc = loadSegments(gDtbImg, kDtbBase, kDtbSize)) != 0) {
        (void)Sm8750ScmPasShutdown(&gScm, kPasCdspDtb, nullptr);
        piano_scm_kernel_give(&gCdspScmLock);
        setFail(StDtbLoad, rc, "SEG_LOAD_FAILED", "CDSP DTB segs", true);
        if (haveRails) releaseCdspProxyRails();
        voteBusAndXo(false);
        (void)sendQmpLoadState(false);
        releaseImage(gDtbImg); releaseImage(gMainImg);
        return EIO;
    }
    gPas.stage = StDtbLoad;

    Sm8750ScmStatus stDtb = Sm8750ScmPasAuthAndReset(&gScm, kPasCdspDtb, &scmR);
    IOLog("[piano-cdsp-pas] PAS_AUTH_AND_RESET(37 DTB) -> st=%d x0=%lld x1=%#llx\n",
          static_cast<int>(stDtb), static_cast<long long>(scmR.x0), static_cast<unsigned long long>(scmR.x1));
    if (stDtb != Sm8750ScmOk) {
        (void)Sm8750ScmPasShutdown(&gScm, kPasCdspDtb, nullptr);
        piano_scm_kernel_give(&gCdspScmLock);
        setFail(StDtbAuth, -3, "PAS_DTB_AUTH_FAIL", "CDSP DTB PAS 37 auth_and_reset failed", true);
        if (haveRails) releaseCdspProxyRails();
        voteBusAndXo(false);
        (void)sendQmpLoadState(false);
        releaseImage(gDtbImg); releaseImage(gMainImg);
        return EIO;
    }
    gPas.stage = StDtbAuth;

    /* 4. Main (PAS 18): init_image -> mem_setup -> load_segments -> auth_and_reset */
    rc = authenticateHeader(gMainImg, kPasCdspMain, kCdspBase, &scmR);
    if (rc != 0) {
        (void)Sm8750ScmPasShutdown(&gScm, kPasCdspDtb, nullptr);
        piano_scm_kernel_give(&gCdspScmLock);
        setFail(StMainLoad, rc, "PAS_MAIN_INIT_FAIL", "CDSP Main PAS 18 init failed", true);
        if (haveRails) releaseCdspProxyRails();
        voteBusAndXo(false);
        (void)sendQmpLoadState(false);
        releaseImage(gDtbImg); releaseImage(gMainImg);
        return EIO;
    }
    if ((rc = loadSegments(gMainImg, kCdspBase, kCdspSize)) != 0) {
        (void)Sm8750ScmPasShutdown(&gScm, kPasCdspMain, nullptr);
        (void)Sm8750ScmPasShutdown(&gScm, kPasCdspDtb, nullptr);
        piano_scm_kernel_give(&gCdspScmLock);
        setFail(StMainLoad, rc, "SEG_LOAD_FAILED", "CDSP Main segs", true);
        if (haveRails) releaseCdspProxyRails();
        voteBusAndXo(false);
        (void)sendQmpLoadState(false);
        releaseImage(gDtbImg); releaseImage(gMainImg);
        return EIO;
    }
    gPas.stage = StMainLoad;

    const uint64_t tBoot = mach_absolute_time();
    Sm8750ScmStatus stMain = Sm8750ScmPasAuthAndReset(&gScm, kPasCdspMain, &scmR);
    piano_scm_kernel_give(&gCdspScmLock);
    releaseImage(gDtbImg); releaseImage(gMainImg);
    IOLog("[piano-cdsp-pas] PAS_AUTH_AND_RESET(18 MAIN) -> st=%d x0=%lld x1=%#llx\n",
          static_cast<int>(stMain), static_cast<long long>(scmR.x0), static_cast<unsigned long long>(scmR.x1));
    if (stMain != Sm8750ScmOk) {
        (void)Sm8750ScmPasShutdown(&gScm, kPasCdspDtb, nullptr);
        setFail(StMainAuth, -3, "PAS_MAIN_AUTH_FAIL", "CDSP Main PAS 18 auth_and_reset failed", true);
        if (haveRails) releaseCdspProxyRails();
        voteBusAndXo(false);
        (void)sendQmpLoadState(false);
        return EIO;
    }
    gPas.stage = StMainAuth;

    /* 5. Wait for CDSP SMP2P slave-kernel READY / HANDOVER */
    uint32_t slaveVal = 0;
    bool sawReady = false, sawFatal = false;
    uint32_t lastSsrAck = p2p.ssr_acked;
    for (unsigned t = 0; t < 600u; ++t) {
        if (!p2p.in) {
            if (volatile uint8_t *inItem = findSmemItem(&smem, &part, kItemIn, nullptr))
                p2p.in = reinterpret_cast<volatile uint32_t *>(inItem);
        }
        if (p2p.in) {
            uint32_t val = 0, chg = 0;
            if (qcom_smp2p_service(&p2p, "slave-kernel", &val, &chg)) {
                kickSmp2p();
                if (p2p.ssr_acked != lastSsrAck) { lastSsrAck = p2p.ssr_acked; gPas.ssrAcks++; }
            }
            slaveVal = val;
            gPas.postSlaveBits = static_cast<int32_t>(val);
            if (val & kBitFatal) { sawFatal = true; break; }
            if ((val & kBitHandover) && !gPas.handedOver) {
                gPas.handedOver = 1u;
                if (haveRails) releaseCdspProxyRails();
                voteBusAndXo(false);
            }
            if (val & kBitReady) {
                sawReady = true;
                if (gPas.handedOver || t >= 50u) break;
            }
        }
        IOSleep(10);
    }
    if (!gPas.handedOver) {
        gPas.handedOver = 1u;
        if (haveRails) releaseCdspProxyRails();
        voteBusAndXo(false);
    }

    uint64_t dtNs = 0;
    absolutetime_to_nanoseconds(mach_absolute_time() - tBoot, &dtNs);
    gPas.readyMs = static_cast<uint32_t>(dtNs / 1000000ULL);
    if (sawFatal || !sawReady) {
        readCrashReason(&smem);
        setFail(StReady, sawFatal ? -5 : -60, sawFatal ? "SMP2P_FATAL" : "SMP2P_TIMEOUT",
                gPas.crashText[0] ? gPas.crashText : "CDSP slave-kernel not ready", true);
        (void)Sm8750ScmPasShutdown(&gScm, kPasCdspMain, nullptr);
        (void)Sm8750ScmPasShutdown(&gScm, kPasCdspDtb, nullptr);
        (void)sendQmpLoadState(false);
        return EIO;
    }
    gPas.stage = StReady;

    /* 6. Bind GLINK APPS(0) <-> CDSP(5) FIFOs and open fastrpcglink-apps-dsp */
    uint32_t descSz = 0, txSz = 0, rxSz = 0;
    volatile uint8_t *gDesc = findSmemItem(&smem, &part, kItemGlinkDesc, &descSz);
    volatile uint8_t *gTx   = findSmemItem(&smem, &part, kItemGlinkTx, &txSz);
    volatile uint8_t *gRx   = nullptr;
    for (unsigned t = 0; t < 100u; ++t) {
        gRx = findSmemItem(&smem, &part, kItemGlinkRx, &rxSz);
        if (gRx) break;
        IOSleep(10);
    }
    if (!gDesc || !gTx || descSz < 16u) {
        setFail(StGlinkUp, -2, "GLINK_NO_FIFO", "item 478/479 missing", true);
        return ENODEV;
    }
    volatile uint32_t *desc = reinterpret_cast<volatile uint32_t *>(gDesc);
    QcomGlinkFifo txFifo = { &desc[1], &desc[0], gTx, txSz };
    QcomGlinkFifo rxFifo = { &desc[3], &desc[2], gRx, gRx ? rxSz : 0u };
    qcom_glink_init(&gPas.glink, txFifo, rxFifo, kickCdspGlink, nullptr);
    gPas.frpcChan = qcom_glink_channel(&gPas.glink, "fastrpcglink-apps-dsp", 1024u, 16u,
                                       gPas.rxStorage, glinkClient, clientCtx, 1);
    if (!gPas.frpcChan) {
        setFail(StGlinkUp, -12, "GLINK_CHAN_FAIL", "fastrpcglink-apps-dsp", true);
        return ENOMEM;
    }

    for (unsigned t = 0; t < 300u; ++t) {
        if (!gRx) {
            gRx = findSmemItem(&smem, &part, kItemGlinkRx, &rxSz);
            if (gRx) qcom_glink_set_rx(&gPas.glink, gRx, rxSz);
        }
        while (qcom_glink_poll(&gPas.glink) > 0) {}
        if (gPas.glinkChanUp) break;
        IOSleep(10);
    }
    if (!gPas.glinkChanUp) {
        setFail(StGlinkUp, -60, "GLINK_OPEN_TIMEOUT", "fastrpcglink-apps-dsp not UP", true);
        return ETIMEDOUT;
    }

    gPas.lastErr = 0;
    strlcpy(gPas.errClass, "OK", sizeof(gPas.errClass));
    snprintf(gPas.detail, sizeof(gPas.detail), "cdsp_up readyMs=%u slave=0x%x rx=%uB gsync=%d/%lld",
             gPas.readyMs, slaveVal, rxSz, gPas.globalSyncStatus, static_cast<long long>(gPas.globalSyncX0));
    gPas.stage = StGlinkUp;
    IOLog("[piano-cdsp-pas] *** SM8750 CDSP BRINGUP COMPLETE: %s ***\n", gPas.detail);
    return 0;
}

static inline size_t formatStatus(char *buf, size_t cap)
{
    if (!buf || cap == 0u) return 0u;
    int n = snprintf(
        buf, cap,
        "st=%d run=%d ref=%d err=%d class=%s smem=0x%x preSlave=%d postSlave=%d aoss=0x%x qmpOk=%u "
        "gsync=%d(%lld/%#llx) cx=0x%x/%u mx=0x%x/%u nsp=0x%x/%u voteOk=%u readyMs=%u ho=%u glinkUp=%d "
        "pasSup=[18:%lld/%#llx 37:%lld/%#llx] detail=\"%s\" crash=\"%s\"",
        static_cast<int>(__atomic_load_n(&gPas.stage, __ATOMIC_ACQUIRE)),
        static_cast<int>(__atomic_load_n(&gPas.running, __ATOMIC_ACQUIRE)),
        static_cast<int>(__atomic_load_n(&gPas.refused, __ATOMIC_ACQUIRE)),
        static_cast<int>(gPas.lastErr),
        gPas.errClass,
        gPas.smemBits,
        gPas.preSlaveBits,
        gPas.postSlaveBits,
        gPas.aossInfo,
        gPas.qmpOk,
        gPas.globalSyncStatus, static_cast<long long>(gPas.globalSyncX0),
        static_cast<unsigned long long>(gPas.globalSyncX1),
        gPas.cxAddr, gPas.cxLvl,
        gPas.mxAddr, gPas.mxLvl,
        gPas.nspAddr, gPas.nspLvl,
        gPas.voteDone,
        gPas.readyMs,
        gPas.handedOver,
        gPas.glinkChanUp ? 1 : 0,
        static_cast<long long>(gPas.pasSupX0[0]), static_cast<unsigned long long>(gPas.pasSupX1[0]),
        static_cast<long long>(gPas.pasSupX0[1]), static_cast<unsigned long long>(gPas.pasSupX1[1]),
        gPas.detail,
        gPas.crashText);
    if (n < 0) { buf[0] = '\0'; return 0u; }
    return static_cast<size_t>(n) >= cap ? cap - 1u : static_cast<size_t>(n);
}

} // namespace piano_cdsp_pas
