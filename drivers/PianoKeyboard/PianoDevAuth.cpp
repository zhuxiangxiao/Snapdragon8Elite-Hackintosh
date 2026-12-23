// SPDX-License-Identifier: BSD-2-Clause-Patent
// SM8750 QTEE devauth Trusted Application host for Xiaomi Pad 8 Pro magnetic keyboard MiAuth (Online V2 + Offline).
#include <sys/errno.h>
#include <sys/sysctl.h>
#include <kern/thread.h>
#include <kern/sched_prim.h>
#include <mach/mach_time.h>
#include <pexpert/pexpert.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLocks.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#define PIANO_SCM_LOCK_KERNEL 1
#include <PianoScmLock.h>
#include "FatVolume.h"
#include "QcomMdt.h"
#include "PianoErofsSuper.h"
#include "PersistExt4Ro.h"
#include "PianoDevAuthSession.h"
#include "PianoDevAuth.h"

SYSCTL_DECL(_machdep);

extern "C" {
int native_ufs_part_find(const char *name, uint32_t *lun, uint64_t *first, uint64_t *blocks);
int native_ufs_part_read(uint32_t lun, uint64_t lba, uint32_t blocks, void *dst);
int native_ufs_rpmb_info(uint32_t *sectors512, uint32_t *relWrCount);
int native_ufs_rpmb_transfer(int toDevice, void *buf, uint32_t frames);
}

namespace {

constexpr uint32_t kInSize = 256u * 1024u;
constexpr uint32_t kOutSize = 16u * 1024u;
constexpr uint32_t kRpmbSize = 24u * 1024u;
constexpr uint32_t kFsSize = PIANO_FS_BUF_LEN;
constexpr size_t kMinElfBytes = 4096u;
constexpr size_t kMaxElfBytes = 240u * 1024u;
constexpr uint64_t kMasks[2] = {0xfffff000ull, 0xfffffffff000ull};

constexpr uint32_t kOwnerSip = 2u;
constexpr uint32_t kOwnerTrustedOs = 50u;
constexpr uint32_t kSvcInfo = 0x06u, kInfoIsCallAvail = 0x01u;
constexpr uint32_t kSvcMp = 0x0cu, kMpBridgeEnable = 0x1cu, kMpBridgeCreate = 0x1eu;
constexpr uint32_t kSvcListener = 0x02u, kListenerDeregister = 0x02u;
constexpr uint32_t kSvcSmcInvoke = 0x06u, kSmcInvokeCbRsp = 0x01u, kSmcInvokeInvoke = 0x02u;
constexpr uint32_t kSvcWaitq = 0x24u, kWaitqResume = 0x02u, kWaitqGetCtx = 0x03u;

constexpr int64_t kScmError = -1;
constexpr int64_t kScmInterrupted = 1;
constexpr int64_t kScmWaitqSleep = 2;
constexpr int64_t kScmEbusy = -12;

constexpr uint64_t kBridgeRw = 6u;
constexpr uint64_t kBridgeOneVm = 1ull << 9;
constexpr uint64_t kVmidHlos = 3u;
constexpr uint64_t kBridgeNotSupported = 4u;

constexpr unsigned kBusyTries = 20u;
constexpr unsigned kMaxResumes = 100000u;
constexpr unsigned kWaitqLimitMs = 5000u;
constexpr unsigned kWaitqPauseMs = 10u;
constexpr unsigned kWaitqPollRounds = 16u;
constexpr unsigned kFirmwarePauseMs = 250u;
constexpr unsigned kFirmwareTries = 120u;   // 30 s
constexpr uint32_t kMaxSleepMs = 1000u;

enum Stage : uint32_t {
  StNone = 0, StThread = 1, StSmcInvoke = 2, StMemory = 3, StOpen = 4, StFirmware = 5, StServing = 6, StStopped = 0x80u,
};
enum Step : uint32_t {
  StepNone = 0, StepSmcInvoke = 1, StepBridge = 2, StepMemory = 3, StepFirmware = 4, StepThread = 5, StepSession = 10,
};

constexpr uint32_t qcomScmFnCall(bool fast, uint32_t owner, uint32_t svc, uint32_t cmd) {
  return (fast ? 0x80000000u : 0u) | 0x40000000u | ((owner & 0x3fu) << 24) | ((svc & 0xffu) << 8) | (cmd & 0xffu);
}

constexpr uint32_t qcomScmArgs4(unsigned count, unsigned t0, unsigned t1, unsigned t2, unsigned t3) {
  return (count & 0xfu) | ((t0 & 3u) << 4) | ((t1 & 3u) << 6) | ((t2 & 3u) << 8) | ((t3 & 3u) << 10);
}

uint64_t nowMs() {
  uint64_t ns = 0;
  absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
  return ns / 1000000ull;
}

void wipe(void *p, size_t n) {
  volatile uint8_t *v = static_cast<volatile uint8_t *>(p);
  while (n--) *v++ = 0;
}

void cleanToPoc(const void *start, size_t length) {
  uint64_t ctr = 0;
  __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
  const uintptr_t line = static_cast<uintptr_t>(4) << ((ctr >> 16) & 15);
  const uintptr_t begin = reinterpret_cast<uintptr_t>(start) & ~(line - 1);
  const uintptr_t end = reinterpret_cast<uintptr_t>(start) + length;
  for (uintptr_t a = begin; a < end; a += line)
    __asm__ volatile("dc civac, %0" :: "r"(a) : "memory");
  __asm__ volatile("dsb sy" ::: "memory");
}

// ---- telemetry & sysctl ----------------------------------------------------------------------------------------
struct Stats {
  uint32_t stage, step;
  int32_t lastResult, lastScm, lastRc;
  uint32_t bridge, fwWaits, waitqSleeps, lastMs;
  uint32_t tokens, fails, callbacks, rpmbInits, rpmbReads, rpmbWrites, rpmbErrors;
  uint32_t ufsErrs, ufsLast;
  uint32_t deregTried, deregOk, preexisting;
  uint32_t lastCmd, taStatus, taWord1, rspSize, emptyTokens, checkStatus, verifyStatus;
  uint8_t tokNz, tailNz, persistPresent;
  int32_t persistRc;
  uint16_t persistSbState;
  uint32_t persistSbOrphan, persistIncompat, persistRoCompat;
  uint32_t persistFiles, onlineV2Bytes;
  uint8_t fsReg, onlineReady, offlineReady;
  int32_t fsRegRes;
  uint32_t fsOpens, fsReads, fsWrites, fsErrs;
  uint32_t keyverStatus;
  char keyver[12];
  uint16_t rpmbReq, rpmbAddr, rpmbRes, rpmbBlocks;
  char source[48];
};

Stats gStats;
struct sysctl_oid gOidDevAuth;
bool gOidRegistered;

void setStage(uint32_t s) { __atomic_store_n(&gStats.stage, s, __ATOMIC_RELEASE); }
void markStopped() { __atomic_or_fetch(&gStats.stage, StStopped, __ATOMIC_ACQ_REL); }
void recordFailure(uint32_t step, int32_t rc, int32_t res, int32_t scm) {
  gStats.step = step;
  gStats.lastRc = rc;
  gStats.lastResult = res;
  gStats.lastScm = scm;
}
void setSource(const char *s) {
  if (!s) return;
  strlcpy(gStats.source, s, sizeof(gStats.source));
}

int sysctlDevAuth(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
  char line[640];
  const int n = snprintf(line, sizeof(line),
                         "stage=%u ready=%u online=%u offline=%u src=%s persist=%u/%d psb=%x/%x/%x/%x files=%u online_v2=%u "
                         "fs_reg=%u/%d fs=%u/%u/%u/%u keyver=0x%x/%s bridge=%u tokens=%u fails=%u cb=%u rpmb=%u/%u/%u/%u "
                         "waitq=%u fw_waits=%u dereg=%u/%u pre=%u last_rc=%d last_res=%d last_scm=%d "
                         "cmd=0x%x ta=0x%x/0x%x/%u chk=0x%x vfy=0x%x nz=%u/%u empty=%u rframe=%x/%x/%x/%u ms=%u",
                         __atomic_load_n(&gStats.stage, __ATOMIC_ACQUIRE), piano_devauth_ready() ? 1u : 0u,
                         piano_devauth_online_ready() ? 1u : 0u, piano_devauth_offline_ready() ? 1u : 0u,
                         gStats.source[0] ? gStats.source : "none", gStats.persistPresent, gStats.persistRc,
                         gStats.persistSbState, gStats.persistSbOrphan, gStats.persistIncompat, gStats.persistRoCompat,
                         gStats.persistFiles, gStats.onlineV2Bytes, gStats.fsReg, gStats.fsRegRes,
                         gStats.fsOpens, gStats.fsReads, gStats.fsWrites, gStats.fsErrs,
                         gStats.keyverStatus, gStats.keyver[0] ? gStats.keyver : "none",
                         gStats.bridge, gStats.tokens, gStats.fails, gStats.callbacks, gStats.rpmbInits, gStats.rpmbReads,
                         gStats.rpmbWrites, gStats.rpmbErrors, gStats.waitqSleeps, gStats.fwWaits, gStats.deregTried,
                         gStats.deregOk, gStats.preexisting, gStats.lastRc, gStats.lastResult, gStats.lastScm,
                         gStats.lastCmd, gStats.taStatus, gStats.taWord1, gStats.rspSize, gStats.checkStatus,
                         gStats.verifyStatus, gStats.tokNz, gStats.tailNz, gStats.emptyTokens, gStats.rpmbReq,
                         gStats.rpmbAddr, gStats.rpmbRes, gStats.rpmbBlocks, gStats.lastMs);
  const size_t len = (n > 0 && static_cast<size_t>(n) < sizeof(line)) ? static_cast<size_t>(n) : (sizeof(line) - 1u);
  return SYSCTL_OUT(req, line, len + 1u);
}

void registerSysctl() {
  if (gOidRegistered) return;
  bzero(&gOidDevAuth, sizeof(gOidDevAuth));
  gOidDevAuth.oid_parent = &sysctl__machdep_children;
  gOidDevAuth.oid_number = OID_AUTO;
  gOidDevAuth.oid_kind = int(CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_OID2);
  gOidDevAuth.oid_arg1 = nullptr;
  gOidDevAuth.oid_arg2 = 0;
  gOidDevAuth.oid_name = "piano_devauth";
  gOidDevAuth.oid_handler = sysctlDevAuth;
  gOidDevAuth.oid_fmt = "A";
  gOidDevAuth.oid_descr = "PianoKeyboard QTEE devauth status";
  gOidDevAuth.oid_version = SYSCTL_OID_VERSION;
  sysctl_register_oid(&gOidDevAuth);
  gOidRegistered = true;
}

// ---- SM8750 SCM transport --------------------------------------------------------------------------------------
IOLock *gScmMutex;
PIANO_SCM_KERNEL_LOCK(gDevAuthScmShared, PianoScmTagDevAuth, "PianoKeyboard");

struct Smc {
  int64_t x0;
  uint64_t x1, x2, x3;
};

Smc smcOnce(uint64_t fn, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5) {
  uint64_t session = 0;
  for (unsigned resumes = 0;;) {
    register uint64_t x0 __asm__("x0") = fn, x1 __asm__("x1") = a1, x2 __asm__("x2") = a2, x3 __asm__("x3") = a3,
                      x4 __asm__("x4") = a4, x5 __asm__("x5") = a5, x6 __asm__("x6") = session, x7 __asm__("x7") = 0;
    __asm__ volatile("smc #0"
                     : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3), "+r"(x4), "+r"(x5), "+r"(x6), "+r"(x7)
                     :: "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory");
    if (static_cast<int64_t>(x0) != kScmInterrupted || ++resumes > kMaxResumes)
      return {static_cast<int64_t>(x0), x1, x2, x3};
    fn = static_cast<uint64_t>(kScmInterrupted);
    session = x6;
  }
}

void drainWaitqCtx() {
  const uint32_t fn = qcomScmFnCall(true, kOwnerSip, kSvcWaitq, kWaitqGetCtx);
  for (unsigned round = 0; round < kWaitqPollRounds; ++round) {
    const Smc wq = smcOnce(fn, 0, 0, 0, 0, 0);
    if (wq.x0 != 0 || static_cast<uint32_t>(wq.x3) == 0) break;
  }
}

Smc scm(uint32_t fn, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5) {
  Smc r = {kScmError, 0, 0, 0};
  const bool yielding = (fn & 0x80000000u) == 0;
  for (unsigned busy = 0; busy < kBusyTries; ++busy) {
    if (yielding) {
      if (gScmMutex) IOLockLock(gScmMutex);
      piano_scm_kernel_take(&gDevAuthScmShared);
    }
    r = smcOnce(fn, a1, a2, a3, a4, a5);
    const uint64_t began = nowMs();
    while (r.x0 == kScmWaitqSleep && nowMs() - began < kWaitqLimitMs) {
      ++gStats.waitqSleeps;
      IOSleep(kWaitqPauseMs);
      drainWaitqCtx();
      r = smcOnce(qcomScmFnCall(false, kOwnerSip, kSvcWaitq, kWaitqResume), qcomScmArgs4(1, 0, 0, 0, 0),
                  r.x2 & 0xffffffffu, 0, 0, 0);
    }
    if (yielding) {
      piano_scm_kernel_give(&gDevAuthScmShared);
      if (gScmMutex) IOLockUnlock(gScmMutex);
    }
    if (r.x0 != kScmEbusy) break;
    IOSleep(30);
  }
  return r;
}

Smc invokeSmc(uint64_t inPa, uint64_t inSize, uint64_t outPa, uint64_t outSize) {
  return scm(qcomScmFnCall(false, kOwnerTrustedOs, kSvcSmcInvoke, kSmcInvokeInvoke),
             qcomScmArgs4(4, 2, 0, 2, 0), inPa, inSize, outPa, outSize);
}

// ---- shared memory & QTEE session ------------------------------------------------------------------------------
struct Shm {
  IOBufferMemoryDescriptor *memory;
  uint8_t *va;
  uint64_t pa;
  uint32_t size;
};
Shm gIn, gOut, gRpmb, gFs;

bool allocateShm(Shm &s, uint32_t size) {
  for (uint64_t mask : kMasks) {
    IOBufferMemoryDescriptor *m = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task, IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryPhysicallyContiguous), size, mask);
    if (!m) continue;
    if (m->prepare() != kIOReturnSuccess) { m->release(); continue; }
    IOByteCount length = 0;
    const addr64_t pa = m->getPhysicalSegment(0, &length, kIOMemoryMapperNone);
    uint8_t *va = static_cast<uint8_t *>(m->getBytesNoCopy());
    if (!pa || (pa & 0xfffu) || length < size || !va) {
      m->complete();
      m->release();
      continue;
    }
    bzero(va, size);
    cleanToPoc(va, size);
    s = {m, va, pa, size};
    return true;
  }
  return false;
}

void releaseShm(Shm &s) {
  if (s.memory) {
    s.memory->complete();
    s.memory->release();
  }
  s = {};
}

void cleanAll() {
  cleanToPoc(gIn.va, gIn.size);
  cleanToPoc(gOut.va, gOut.size);
  cleanToPoc(gRpmb.va, gRpmb.size);
  cleanToPoc(gFs.va, gFs.size);
}

piano_devauth gDevauth;
IOLock *gSessionLock;
bool gRpmbKnown;
uint32_t gRpmbSectors, gRpmbRelWr;

int teeSmc(void *, int callbackResponse, uint64_t *type, int64_t *result) {
  cleanAll();
  const Smc r = callbackResponse
      ? scm(qcomScmFnCall(false, kOwnerTrustedOs, kSvcSmcInvoke, kSmcInvokeCbRsp),
            qcomScmArgs4(2, 2, 0, 0, 0), gOut.pa, gOut.size, 0, 0)
      : invokeSmc(gIn.pa, gIn.size, gOut.pa, gOut.size);
  cleanAll();
  if (r.x0 == kScmWaitqSleep) return -ETIMEDOUT;
  if (r.x0) return (r.x0 < 0 && r.x0 >= INT32_MIN) ? static_cast<int>(r.x0) : -EIO;
  *type = r.x1;
  *result = static_cast<int64_t>(r.x2);
  return 0;
}

int rpmbInfo(void *, uint32_t *sectors512, uint32_t *relWrCount) {
  if (!gRpmbKnown) {
    uint32_t sectors = 0, rel = 0;
    const int rc = native_ufs_rpmb_info(&sectors, &rel);
    if (rc) {
      ++gStats.ufsErrs;
      gStats.ufsLast = static_cast<uint32_t>(rc);
      return rc;
    }
    gRpmbSectors = sectors;
    gRpmbRelWr = rel;
    gRpmbKnown = true;
    IOLog("PianoKeyboard: devauth: RPMB of %u sectors, %u frames/cmd\n", sectors, rel);
  }
  *sectors512 = gRpmbSectors;
  *relWrCount = gRpmbRelWr;
  return 0;
}

int rpmbTransfer(void *, int toDevice, void *buf, uint32_t frames) {
  const int rc = native_ufs_rpmb_transfer(toDevice, buf, frames);
  if (rc) {
    ++gStats.ufsErrs;
    gStats.ufsLast = static_cast<uint32_t>(rc);
  }
  return rc;
}

void sleepMs(void *, uint32_t ms) { IOSleep(ms < kMaxSleepMs ? ms : kMaxSleepMs); }

unsigned gCallbacksLogged;

void logCallbacks() {
  const qtee_session &q = gDevauth.qtee;
  const unsigned have = q.callbacks < QTEE_CALLBACK_LOG ? q.callbacks : QTEE_CALLBACK_LOG;
  for (; gCallbacksLogged < have; ++gCallbacksLogged) {
    const qtee_callback_record &r = q.log[gCallbacksLogged];
    IOLog("PianoKeyboard: devauth: cb[%u] cxt=0x%x op=0x%x counts=0x%x ob=%u io=0x%x oo=0x%x ans=%d\n",
          gCallbacksLogged + 1u, r.cxt, r.op, r.counts, r.ob, r.io, r.oo, r.answer);
  }
}

void syncSessionStats() {
  logCallbacks();
  const piano_devauth &d = gDevauth;
  gStats.tokens = d.tokens;
  gStats.fails = d.token_failures;
  gStats.callbacks = d.qtee.callbacks;
  gStats.rpmbInits = d.rpmb_stats.inits;
  gStats.rpmbReads = d.rpmb_stats.reads;
  gStats.rpmbWrites = d.rpmb_stats.writes;
  gStats.rpmbErrors = d.rpmb_stats.errors;
  gStats.lastCmd = d.last_cmd;
  gStats.taStatus = d.last_ta_status;
  gStats.taWord1 = d.last_ta_word1;
  gStats.rspSize = d.last_rsp_size;
  gStats.emptyTokens = d.empty_tokens;
  gStats.checkStatus = d.last_check_status;
  gStats.verifyStatus = d.last_verify_status;
  gStats.tokNz = d.last_tok_nz;
  gStats.tailNz = d.last_tail_nz;
  gStats.fsReg = d.fs_registered;
  gStats.fsRegRes = d.fs_reg_result;
  gStats.fsOpens = d.fs.stats.opens;
  gStats.fsReads = d.fs.stats.reads;
  gStats.fsWrites = d.fs.stats.writes;
  gStats.fsErrs = d.fs.stats.errors;
  gStats.persistFiles = d.fs.stats.preloaded_files;
  gStats.onlineV2Bytes = d.fs.stats.online_v2_bytes;
  gStats.keyverStatus = d.keyver_status;
  strlcpy(gStats.keyver, d.keyver, sizeof(gStats.keyver));
  gStats.rpmbReq = d.rpmb_stats.last_req_type;
  gStats.rpmbAddr = d.rpmb_stats.last_addr;
  gStats.rpmbRes = d.rpmb_stats.last_rpmb_result;
  gStats.rpmbBlocks = d.rpmb_stats.last_blocks;
}

Smc deregisterPrebootListener(uint32_t lid) {
  const Smc r = scm(qcomScmFnCall(false, kOwnerTrustedOs, kSvcListener, kListenerDeregister),
                    qcomScmArgs4(1, 0, 0, 0, 0), lid, 0, 0, 0);
  IOLog("PianoKeyboard: devauth: TZ_OS_DEREGISTER_LISTENER(0x%x) -> scm=%lld r1=%lld r2=%lld\n",
        lid, static_cast<long long>(r.x0), static_cast<long long>(r.x1), static_cast<long long>(r.x2));
  return r;
}

// ---- multi-source devauth TA loader & read-only persist ext4 preloader ------------------------------------------
struct PartReader {
  uint32_t lun;
  uint64_t first;
  uint64_t blocks;
  uint64_t cachedLba;
  uint8_t *cache;   // 4096 bytes
};

int partReadBytes(void *ctx, uint64_t offset, void *to, size_t len) {
  PartReader *p = static_cast<PartReader *>(ctx);
  if (!p || !p->cache || p->blocks > UINT64_MAX / 4096ULL) return -1;
  const uint64_t totalBytes = p->blocks * 4096ULL;
  if (offset > totalBytes || len > totalBytes - offset) return -1;
  uint8_t *out = static_cast<uint8_t *>(to);
  while (len) {
    const uint64_t lba = offset / 4096ULL;
    const size_t within = static_cast<size_t>(offset % 4096ULL);
    if (!within && len >= 4096) {
      const uint32_t n = (len / 4096u) > 256u ? 256u : static_cast<uint32_t>(len / 4096u);
      if (!native_ufs_part_read(p->lun, p->first + lba, n, out)) return -1;
      out += static_cast<size_t>(n) * 4096u;
      offset += static_cast<uint64_t>(n) * 4096ULL;
      len -= static_cast<size_t>(n) * 4096u;
      continue;
    }
    if (p->cachedLba != lba) {
      p->cachedLba = UINT64_MAX;
      if (!native_ufs_part_read(p->lun, p->first + lba, 1, p->cache)) return -1;
      p->cachedLba = lba;
    }
    const size_t take = (4096u - within) < len ? (4096u - within) : len;
    memcpy(out, p->cache + within, take);
    out += take;
    offset += take;
    len -= take;
  }
  return 0;
}

bool ext4ReadBlocks(const void *ctx, uint64_t offset, size_t len, void *out) {
  return partReadBytes(const_cast<void *>(ctx), offset, out, len) == 0;
}

void preloadPersistDevauth(piano_qtee_fs *fs) {
  uint32_t lun = 0;
  uint64_t first = 0, blocks = 0;
  if (native_ufs_part_find("persist", &lun, &first, &blocks) && blocks && blocks <= UINT64_MAX / 4096ULL) {
    gStats.persistPresent = 1u;
    uint8_t *cache = static_cast<uint8_t *>(IOMallocData(4096));
    persist_ext4::Reader *reader = static_cast<persist_ext4::Reader *>(IOMallocData(sizeof(persist_ext4::Reader)));
    uint8_t *fbuf = static_cast<uint8_t *>(IOMallocData(PIANO_FS_MAX_FILE_BYTES));
    if (cache && reader && fbuf) {
      bzero(reader, sizeof(*reader));
      PartReader pr = {lun, first, blocks, UINT64_MAX, cache};
      if (ext4ReadBlocks(&pr, 1024, 1024, fbuf)) {
        gStats.persistSbState = static_cast<uint16_t>(fbuf[0x3a] | (uint16_t(fbuf[0x3b]) << 8));
        gStats.persistSbOrphan = uint32_t(fbuf[0xe8]) | (uint32_t(fbuf[0xe9]) << 8) |
                                 (uint32_t(fbuf[0xea]) << 16) | (uint32_t(fbuf[0xeb]) << 24);
        gStats.persistIncompat = uint32_t(fbuf[0x60]) | (uint32_t(fbuf[0x61]) << 8) |
                                 (uint32_t(fbuf[0x62]) << 16) | (uint32_t(fbuf[0x63]) << 24);
        gStats.persistRoCompat = uint32_t(fbuf[0x64]) | (uint32_t(fbuf[0x65]) << 8) |
                                 (uint32_t(fbuf[0x66]) << 16) | (uint32_t(fbuf[0x67]) << 24);
      }
      wipe(fbuf, 1024);
      persist_ext4::Result rc = reader->open(&pr, blocks * 4096ULL, ext4ReadBlocks, true);
      if (rc == persist_ext4::Result::Ok) {
        persist_ext4::Inode dir = {};
        rc = reader->lookup("/data/devauth", sizeof("/data/devauth") - 1u, dir);
        if (rc == persist_ext4::Result::NotFound) {
          rc = reader->lookup("/devauth", sizeof("/devauth") - 1u, dir);
        }
        if (rc == persist_ext4::Result::Ok && dir.directory()) {
          uint64_t cursor = 0;
          persist_ext4::DirEntry ent = {};
          for (;;) {
            const persist_ext4::Result nrc = reader->next(dir, cursor, ent);
            if (nrc == persist_ext4::Result::End) break;
            if (nrc != persist_ext4::Result::Ok) { rc = nrc; break; }
            persist_ext4::Inode fileIn = {};
            if (reader->inode(ent.inode, fileIn) != persist_ext4::Result::Ok || fileIn.directory()) continue;
            if (fileIn.size() > PIANO_FS_MAX_FILE_BYTES) continue;
            const uint32_t fsz = static_cast<uint32_t>(fileIn.size());
            if (fsz == 0 || reader->read(fileIn, 0, fsz, fbuf) == persist_ext4::Result::Ok) {
              (void)piano_qtee_fs_preload(fs, ent.name, fbuf, fsz);
            }
          }
          wipe(fbuf, PIANO_FS_MAX_FILE_BYTES);
        }
      }
      gStats.persistRc = static_cast<int32_t>(rc);
    } else {
      gStats.persistRc = -12;
    }
    if (fbuf) IOFreeData(fbuf, PIANO_FS_MAX_FILE_BYTES);
    if (reader) IOFreeData(reader, sizeof(persist_ext4::Reader));
    if (cache) IOFreeData(cache, 4096);
  }
  if (fs->stats.online_v2_bytes == 0) {
    uint8_t *vbuf = nullptr;
    size_t vsz = 0;
    if (piano_devauth_vfs_read("/private/var/piano/firmware/devauth-persist/" PIANO_FS_ONLINE_V2_FILE,
                               &vbuf, &vsz, PIANO_FS_MAX_FILE_BYTES) == 0 && vsz > 0) {
      (void)piano_qtee_fs_preload(fs, PIANO_FS_ONLINE_V2_FILE, vbuf, static_cast<uint32_t>(vsz));
      wipe(vbuf, vsz);
      IOFreeData(vbuf, vsz);
    }
  }
  IOLog("PianoKeyboard: devauth: persist ext4 present=%u rc=%d psb=0x%x/0x%x/0x%x/0x%x files=%u online_v2=%uB\n",
        gStats.persistPresent, gStats.persistRc, gStats.persistSbState, gStats.persistSbOrphan,
        gStats.persistIncompat, gStats.persistRoCompat, fs->stats.preloaded_files, fs->stats.online_v2_bytes);
}

bool validElf(const uint8_t *buf, size_t size) {
  return buf && size >= kMinElfBytes && size <= kMaxElfBytes &&
         buf[0] == 0x7fu && buf[1] == 'E' && buf[2] == 'L' && buf[3] == 'F';
}

bool tryVfsPath(const char *path, const char *label, uint8_t **out, size_t *outSize) {
  uint8_t *buf = nullptr;
  size_t sz = 0;
  if (piano_devauth_vfs_read(path, &buf, &sz, kMaxElfBytes) != 0) return false;
  if (!validElf(buf, sz)) { IOFreeData(buf, sz); return false; }
  setSource(label);
  *out = buf;
  *outSize = sz;
  return true;
}

bool tryFatSingle(FatVolume *v, const char *path, const char *label, uint8_t **out, size_t *outSize) {
  FatFile f = {};
  if (fat_open(v, path, &f) != FatOk || f.directory || f.size < kMinElfBytes || f.size > kMaxElfBytes) return false;
  uint8_t *buf = static_cast<uint8_t *>(IOMallocData(f.size));
  if (!buf) return false;
  if (fat_read(v, &f, 0, buf, f.size) != FatOk || !validElf(buf, f.size)) {
    IOFreeData(buf, f.size);
    return false;
  }
  setSource(label);
  *out = buf;
  *outSize = f.size;
  return true;
}

struct FatSplitCtx { FatVolume *v; FatFile piece[QCOM_MDT_MAX_SEGMENTS]; };

int fatPieceRead(void *ctx, unsigned piece, uint64_t off, void *to, size_t len) {
  FatSplitCtx *fc = static_cast<FatSplitCtx *>(ctx);
  return fat_read(fc->v, &fc->piece[piece], off, to, len) == FatOk ? 0 : -1;
}

bool tryFatSplit(FatVolume *v, const char *prefix, const char *label, uint8_t **out, size_t *outSize) {
  char path[96];
  FatFile hdr = {};
  snprintf(path, sizeof(path), "%s.b00", prefix);
  if (fat_open(v, path, &hdr) != FatOk) {
    snprintf(path, sizeof(path), "%s.mdt", prefix);
    if (fat_open(v, path, &hdr) != FatOk) return false;
  }
  if (hdr.directory || hdr.size < 52 || hdr.size > 65536u) return false;
  uint8_t *hbuf = static_cast<uint8_t *>(IOMallocData(hdr.size));
  QcomMdtSplit *split = static_cast<QcomMdtSplit *>(IOMallocData(sizeof(QcomMdtSplit)));
  FatSplitCtx *fc = static_cast<FatSplitCtx *>(IOMallocData(sizeof(FatSplitCtx)));
  if (!hbuf || !split || !fc) {
    if (hbuf) IOFreeData(hbuf, hdr.size);
    if (split) IOFreeData(split, sizeof(QcomMdtSplit));
    if (fc) IOFreeData(fc, sizeof(FatSplitCtx));
    return false;
  }
  bzero(split, sizeof(*split));
  bzero(fc, sizeof(*fc));
  fc->v = v;
  bool ok = fat_read(v, &hdr, 0, hbuf, hdr.size) == FatOk && qcom_mdt_split(split, hbuf, hdr.size) == QcomMdtOk &&
            split->size >= kMinElfBytes && split->size <= kMaxElfBytes;
  for (unsigned i = 0; ok && i < split->count; ++i) {
    if (!split->piece[i].size) continue;
    if (i == 0) { fc->piece[0] = hdr; continue; }
    snprintf(path, sizeof(path), "%s.b%02u", prefix, i);
    if (fat_open(v, path, &fc->piece[i]) != FatOk || fc->piece[i].size < split->piece[i].size) ok = false;
  }
  uint8_t *elf = nullptr;
  if (ok && (elf = static_cast<uint8_t *>(IOMallocData(split->size))) != nullptr) {
    if (qcom_mdt_split_read(split, fatPieceRead, fc, 0, elf, split->size) == 0 && validElf(elf, split->size)) {
      setSource(label);
      *out = elf;
      *outSize = split->size;
    } else {
      IOFreeData(elf, split->size);
      ok = false;
    }
  } else {
    ok = false;
  }
  IOFreeData(hbuf, hdr.size);
  IOFreeData(split, sizeof(*split));
  IOFreeData(fc, sizeof(*fc));
  return ok;
}

bool tryGptFat(const char *partName, const char *const *paths, unsigned count, bool trySplit, const char *label,
               bool *gptSeen, uint8_t **out, size_t *outSize) {
  uint32_t lun = 0;
  uint64_t first = 0, blocks = 0;
  if (!native_ufs_part_find(partName, &lun, &first, &blocks) || !blocks || blocks > UINT64_MAX / 4096ULL) return false;
  *gptSeen = true;
  uint8_t *cache = static_cast<uint8_t *>(IOMallocData(4096));
  FatVolume *vol = static_cast<FatVolume *>(IOMallocData(sizeof(FatVolume)));
  if (!cache || !vol) {
    if (cache) IOFreeData(cache, 4096);
    if (vol) IOFreeData(vol, sizeof(FatVolume));
    return false;
  }
  bzero(vol, sizeof(*vol));
  PartReader pr = {lun, first, blocks, UINT64_MAX, cache};
  bool found = false;
  if (fat_mount(vol, blocks * 4096ULL, partReadBytes, &pr) == FatOk) {
    for (unsigned i = 0; i < count && !found; ++i)
      found = tryFatSingle(vol, paths[i], label, out, outSize);
    if (!found && trySplit)
      found = tryFatSplit(vol, "image/devauth", label, out, outSize);
  }
  IOFreeData(cache, 4096);
  IOFreeData(vol, sizeof(*vol));
  return found;
}

void *lpAlloc(void *, size_t n) { return IOMallocData(n); }
void lpFree(void *, void *p, size_t n) { if (p) IOFreeData(p, n); }

struct ErofsSplitCtx { const piano_erofs::ErofsVolume *v; piano_erofs::ErofsInode piece[QCOM_MDT_MAX_SEGMENTS]; };

int erofsPieceRead(void *ctx, unsigned piece, uint64_t off, void *to, size_t len) {
  ErofsSplitCtx *ec = static_cast<ErofsSplitCtx *>(ctx);
  return piano_erofs::erofsReadFile(*ec->v, ec->piece[piece], off, to, len);
}

bool tryErofsSingle(const piano_erofs::ErofsVolume &vol, const char *path, const char *label, uint8_t **out, size_t *outSize) {
  piano_erofs::ErofsInode in = {};
  if (piano_erofs::erofsLookup(vol, path, &in) != 0 || !vol.isReg(in) ||
      in.size < kMinElfBytes || in.size > kMaxElfBytes) return false;
  uint8_t *buf = static_cast<uint8_t *>(IOMallocData(in.size));
  if (!buf) return false;
  if (piano_erofs::erofsReadFile(vol, in, 0, buf, in.size) != 0 || !validElf(buf, in.size)) {
    IOFreeData(buf, in.size);
    return false;
  }
  setSource(label);
  *out = buf;
  *outSize = in.size;
  return true;
}

bool tryErofsSplit(const piano_erofs::ErofsVolume &vol, const char *prefix, const char *label, uint8_t **out, size_t *outSize) {
  char path[96];
  piano_erofs::ErofsInode hdr = {};
  snprintf(path, sizeof(path), "%s.b00", prefix);
  if (piano_erofs::erofsLookup(vol, path, &hdr) != 0) {
    snprintf(path, sizeof(path), "%s.mdt", prefix);
    if (piano_erofs::erofsLookup(vol, path, &hdr) != 0) return false;
  }
  if (!vol.isReg(hdr) || hdr.size < 52 || hdr.size > 65536u) return false;
  uint8_t *hbuf = static_cast<uint8_t *>(IOMallocData(hdr.size));
  QcomMdtSplit *split = static_cast<QcomMdtSplit *>(IOMallocData(sizeof(QcomMdtSplit)));
  ErofsSplitCtx *ec = static_cast<ErofsSplitCtx *>(IOMallocData(sizeof(ErofsSplitCtx)));
  if (!hbuf || !split || !ec) {
    if (hbuf) IOFreeData(hbuf, hdr.size);
    if (split) IOFreeData(split, sizeof(QcomMdtSplit));
    if (ec) IOFreeData(ec, sizeof(ErofsSplitCtx));
    return false;
  }
  bzero(split, sizeof(*split));
  bzero(ec, sizeof(*ec));
  ec->v = &vol;
  bool ok = piano_erofs::erofsReadFile(vol, hdr, 0, hbuf, hdr.size) == 0 &&
            qcom_mdt_split(split, hbuf, hdr.size) == QcomMdtOk &&
            split->size >= kMinElfBytes && split->size <= kMaxElfBytes;
  for (unsigned i = 0; ok && i < split->count; ++i) {
    if (!split->piece[i].size) continue;
    if (i == 0) { ec->piece[0] = hdr; continue; }
    snprintf(path, sizeof(path), "%s.b%02u", prefix, i);
    if (piano_erofs::erofsLookup(vol, path, &ec->piece[i]) != 0 || !vol.isReg(ec->piece[i]) ||
        ec->piece[i].size < split->piece[i].size) ok = false;
  }
  uint8_t *elf = nullptr;
  if (ok && (elf = static_cast<uint8_t *>(IOMallocData(split->size))) != nullptr) {
    if (qcom_mdt_split_read(split, erofsPieceRead, ec, 0, elf, split->size) == 0 && validElf(elf, split->size)) {
      setSource(label);
      *out = elf;
      *outSize = split->size;
    } else {
      IOFreeData(elf, split->size);
      ok = false;
    }
  } else {
    ok = false;
  }
  IOFreeData(hbuf, hdr.size);
  IOFreeData(split, sizeof(*split));
  IOFreeData(ec, sizeof(*ec));
  return ok;
}

bool trySuperErofs(bool *gptSeen, uint8_t **out, size_t *outSize) {
  uint32_t lun = 0;
  uint64_t first = 0, blocks = 0;
  if (!native_ufs_part_find("super", &lun, &first, &blocks) || !blocks) return false;
  *gptSeen = true;
  constexpr size_t kScratchBytes = 16384u;
  if (blocks > UINT64_MAX / 4096ULL) return false;
  uint8_t *cache = static_cast<uint8_t *>(IOMallocData(4096));
  uint8_t *scratch = static_cast<uint8_t *>(IOMallocData(kScratchBytes));
  piano_erofs::Partition *lp = static_cast<piano_erofs::Partition *>(IOMallocData(sizeof(*lp)));
  piano_erofs::ErofsVolume *vol = static_cast<piano_erofs::ErofsVolume *>(IOMallocData(sizeof(*vol)));
  if (!cache || !scratch || !lp || !vol) {
    if (cache) IOFreeData(cache, 4096);
    if (scratch) IOFreeData(scratch, kScratchBytes);
    if (lp) IOFreeData(lp, sizeof(*lp));
    if (vol) IOFreeData(vol, sizeof(*vol));
    return false;
  }
  PartReader pr = {lun, first, blocks, UINT64_MAX, cache};
  const uint64_t superBytes = blocks * 4096ULL;
  static const char *const kDynParts[] = {"vendor_a", "odm_a", "vendor_b", "odm_b"};
  static const char *const kPaths[] = {
      "firmware/devauth.mbn", "etc/firmware/devauth.mbn", "firmware/image/devauth.mbn", "image/devauth.mbn",
      "firmware/qcom/sm8750/devauth.mbn", "devauth.mbn",
  };
  static const char *const kPrefixes[] = {"firmware/devauth", "etc/firmware/devauth", "firmware/image/devauth", "image/devauth", "devauth"};
  bool found = false;
  for (const char *dp : kDynParts) {
    if (found) break;
    bzero(lp, sizeof(*lp));
    const int lpRc = piano_erofs::lpFindPartition(partReadBytes, &pr, superBytes, lpAlloc, lpFree, nullptr, dp, lp);
    if (lpRc != 0) continue;
    bzero(vol, sizeof(*vol));
    const int mntRc = piano_erofs::erofsMount(*lp, scratch, kScratchBytes, vol);
    if (mntRc != 0) {
      IOLog("PianoKeyboard: devauth: super:%s erofsMount rc=%d\n", dp, mntRc);
      continue;
    }
    char label[48];
    snprintf(label, sizeof(label), "super:%s", dp);
    for (const char *p : kPaths) {
      if (tryErofsSingle(*vol, p, label, out, outSize)) { found = true; break; }
    }
    for (const char *pfx : kPrefixes) {
      if (!found && tryErofsSplit(*vol, pfx, label, out, outSize)) { found = true; break; }
    }
    if (!found) {
      piano_erofs::ErofsInode probeIn = {};
      const int lookRc = piano_erofs::erofsLookup(*vol, kPaths[0], &probeIn);
      IOLog("PianoKeyboard: devauth: super:%s no devauth.mbn (probe %s rc=%d)\n", dp, kPaths[0], lookRc);
    }
  }
  IOFreeData(cache, 4096);
  IOFreeData(scratch, kScratchBytes);
  IOFreeData(lp, sizeof(*lp));
  IOFreeData(vol, sizeof(*vol));
  return found;
}

enum FwMask : uint32_t { FwVfs = 1u << 0, FwEsp = 1u << 1, FwSuper = 1u << 2, FwModem = 1u << 3 };

bool acquireFirmware(uint32_t mask, uint8_t **out, size_t *outSize) {
  char custom[128] = {};
  const bool hasCustom = (mask & FwVfs) != 0 &&
                         PE_parse_boot_arg_str("piano-devauth-fw", custom, sizeof(custom)) && custom[0];
  unsigned preferSuper = 1;
  PE_parse_boot_argn("piano-devauth-prefer-super", &preferSuper, sizeof(preferSuper));
  static const char *const kVfsPaths[] = {
      "/private/var/piano/firmware/devauth.mbn",
      "/Library/Firmware/Piano/devauth.mbn",
      "/private/var/piano/firmware/qcom/sm8750/devauth.mbn",
  };
  static const char *const kEspPaths[] = {
      "EFI/UniXNU/firmware/PianoKeyboard/devauth.mbn",
      "devauth.mbn",
  };
  static const char *const kModemPaths[] = {"image/devauth.mbn"};

  bool ufsScanned = false;
  for (unsigned tries = 0; tries < kFirmwareTries; ++tries) {
    if (tries) {
      ++gStats.fwWaits;
      IOSleep(kFirmwarePauseMs);
    }
    if (hasCustom && tryVfsPath(custom, "vfs:custom", out, outSize)) return true;
    if ((mask & FwVfs) != 0) {
      for (const char *p : kVfsPaths) {
        if (tryVfsPath(p, "vfs", out, outSize)) return true;
      }
    }
    if (!ufsScanned) {
      bool gptSeen = false;
      static bool persistChecked = false;
      if (!persistChecked) {
        uint32_t pLun = 0;
        uint64_t pFirst = 0, pBlocks = 0;
        if (native_ufs_part_find("persist", &pLun, &pFirst, &pBlocks) && pBlocks) {
          gptSeen = true;
          gStats.persistPresent = 1u;
          persistChecked = true;
          IOLog("PianoKeyboard: devauth: GPT persist=1 (lun=%u blocks=%llu)\n", pLun, static_cast<unsigned long long>(pBlocks));
        } else if (native_ufs_part_find("modem_a", &pLun, &pFirst, &pBlocks) ||
                   native_ufs_part_find("super", &pLun, &pFirst, &pBlocks)) {
          gptSeen = true;
          gStats.persistPresent = 0u;
          persistChecked = true;
          IOLog("PianoKeyboard: devauth: GPT persist=0\n");
        }
      }
      if ((mask & FwEsp) != 0 && tryGptFat("esp", kEspPaths, 2, false, "esp", &gptSeen, out, outSize)) return true;
      if (preferSuper != 0) {
        if ((mask & FwSuper) != 0 && trySuperErofs(&gptSeen, out, outSize)) return true;
        if ((mask & FwModem) != 0 && tryGptFat("modem_a", kModemPaths, 1, true, "modem_a", &gptSeen, out, outSize)) return true;
        if ((mask & FwModem) != 0 && tryGptFat("modem_b", kModemPaths, 1, true, "modem_b", &gptSeen, out, outSize)) return true;
      } else {
        if ((mask & FwModem) != 0 && tryGptFat("modem_a", kModemPaths, 1, true, "modem_a", &gptSeen, out, outSize)) return true;
        if ((mask & FwModem) != 0 && tryGptFat("modem_b", kModemPaths, 1, true, "modem_b", &gptSeen, out, outSize)) return true;
        if ((mask & FwSuper) != 0 && trySuperErofs(&gptSeen, out, outSize)) return true;
      }
      if (gptSeen) {
        ufsScanned = true;
        if ((mask & FwVfs) == 0) return false;
      }
    }
  }
  return false;
}

// ---- background thread & mailbox -------------------------------------------------------------------------------
enum RequestOp : uint8_t { OpOfflineToken = 0, OpPrepareOnline = 1, OpOnlineToken = 2 };

struct Request {
  RequestOp op;
  uint32_t gen;
  uint8_t uid[16], hostChallenge[16], kbdToken[16], challenge[16];
  void (*done)(void *ctx, uint32_t gen, int status, const uint8_t out[16]);
  void *ctx;
};
IOSimpleLock *gReqLock;
Request gSlot;
bool gFull;
bool gReady;
bool gOnlineReady;
bool gOfflineReady;

bool takeRequest(Request &r) {
  IOSimpleLockLock(gReqLock);
  const bool full = gFull;
  if (full) { r = gSlot; wipe(&gSlot, sizeof(gSlot)); gFull = false; }
  else assert_wait(reinterpret_cast<event_t>(&gFull), THREAD_UNINT);
  IOSimpleLockUnlock(gReqLock);
  if (!full) thread_block(THREAD_CONTINUE_NULL);
  return full;
}

void stopTaking(int status) {
  Request r = {};
  IOSimpleLockLock(gReqLock);
  __atomic_store_n(&gReady, false, __ATOMIC_RELEASE);
  __atomic_store_n(&gOnlineReady, false, __ATOMIC_RELEASE);
  __atomic_store_n(&gOfflineReady, false, __ATOMIC_RELEASE);
  const bool full = gFull;
  if (full) { r = gSlot; wipe(&gSlot, sizeof(gSlot)); gFull = false; }
  IOSimpleLockUnlock(gReqLock);
  if (!full) return;
  const uint8_t none[16] = {};
  r.done(r.ctx, r.gen, status, none);
  wipe(&r, sizeof(r));
}

bool probeSmcInvoke() {
  const Smc r = invokeSmc(0, 0, 0, 0);
  if (static_cast<int32_t>(r.x0) == kScmError) {
    recordFailure(StepSmcInvoke, -ENOTSUP, 0, static_cast<int32_t>(r.x0));
    IOLog("PianoKeyboard: devauth: QTEE refused SMCINVOKE (scm %d)\n", static_cast<int>(r.x0));
    return false;
  }
  setStage(StSmcInvoke);
  IOLog("PianoKeyboard: devauth: SMCINVOKE answered (scm %d, type %llu, result %lld)\n",
        static_cast<int>(r.x0), static_cast<unsigned long long>(r.x1), static_cast<long long>(r.x2));
  return true;
}

bool setUpMemory() {
  if (!allocateShm(gIn, kInSize) || !allocateShm(gOut, kOutSize) ||
      !allocateShm(gRpmb, kRpmbSize) || !allocateShm(gFs, kFsSize)) {
    releaseShm(gIn);
    releaseShm(gOut);
    releaseShm(gRpmb);
    releaseShm(gFs);
    recordFailure(StepMemory, -ENOMEM, -ENOMEM, 0);
    IOLog("PianoKeyboard: devauth: shared memory allocation failed\n");
    return false;
  }
  // SM8750 INFO_IS_CALL_AVAIL is a yielding call (0x42000601); fall back to fast only if x0 != 0.
  const uint64_t availTarget = (static_cast<uint64_t>(kOwnerSip) << 24) | (kSvcMp << 8) | kMpBridgeEnable;
  Smc avail = scm(qcomScmFnCall(false, kOwnerSip, kSvcInfo, kInfoIsCallAvail), qcomScmArgs4(1, 0, 0, 0, 0),
                  availTarget, 0, 0, 0);
  if (avail.x0 != 0) {
    avail = scm(qcomScmFnCall(true, kOwnerSip, kSvcInfo, kInfoIsCallAvail), qcomScmArgs4(1, 0, 0, 0, 0),
                availTarget, 0, 0, 0);
  }
  bool bridge = false;
  Smc enable = {0, 0, 0, 0};
  if (!avail.x0 && avail.x1) {
    enable = scm(qcomScmFnCall(false, kOwnerSip, kSvcMp, kMpBridgeEnable), 0, 0, 0, 0, 0);
    bridge = !enable.x0 && !enable.x1;
  }
  Shm *const all[4] = {&gIn, &gOut, &gRpmb, &gFs};
  for (unsigned i = 0; bridge && i < 4; ++i) {
    const Shm &s = *all[i];
    const Smc r = scm(qcomScmFnCall(false, kOwnerSip, kSvcMp, kMpBridgeCreate), qcomScmArgs4(4, 0, 0, 0, 0),
                      s.pa | kBridgeRw, s.pa | kBridgeRw, s.size | kBridgeOneVm, kVmidHlos);
    if (r.x0 || r.x1) {
      recordFailure(StepBridge, -EIO, static_cast<int32_t>(r.x1), static_cast<int32_t>(r.x0));
      IOLog("PianoKeyboard: devauth: SHM bridge %u failed (scm %d, result %lld)\n",
            i, static_cast<int>(r.x0), static_cast<long long>(r.x1));
      // Keep 0..i-1 pinned because TrustZone already holds active SHM bridges on those pages.
      for (unsigned j = i; j < 4; ++j) releaseShm(*all[j]);
      return false;
    }
  }
  gStats.bridge = bridge ? 1u : 0u;
  setStage(StMemory);
  IOLog("PianoKeyboard: devauth: shared memory ready (bridge=%u, avail_scm=%d, enable_res=%llu%s)\n",
        gStats.bridge, static_cast<int>(avail.x0), static_cast<unsigned long long>(enable.x1),
        enable.x1 == kBridgeNotSupported ? " [notsupp]" : "");
  return true;
}

bool loadApplication() {
  uint8_t *elf = nullptr;
  size_t elfSize = 0;
  if (!acquireFirmware(FwVfs | FwEsp | FwSuper | FwModem, &elf, &elfSize)) {
    recordFailure(StepFirmware, -ENOENT, -ENOENT, 0);
    IOLog("PianoKeyboard: devauth: devauth.mbn not found in VFS/esp/modem/super (waits=%u)\n", gStats.fwWaits);
    return false;
  }
  piano_devauth &d = gDevauth;
  d.qtee.in = gIn.va; d.qtee.in_size = gIn.size;
  d.qtee.out = gOut.va; d.qtee.out_size = gOut.size;
  d.qtee.smc = teeSmc;
  d.storage.ctx = nullptr; d.storage.info = rpmbInfo; d.storage.transfer = rpmbTransfer;
  d.rpmb = gRpmb.va; d.rpmb_size = gRpmb.size; d.rpmb_pa = gRpmb.pa;
  d.fs_buf = gFs.va; d.fs_size = gFs.size; d.fs_pa = gFs.pa;
  d.sleep_ms = sleepMs;
  gCallbacksLogged = 0;
  piano_devauth_init(&d);
  piano_qtee_fs_init(&d.fs);
  preloadPersistDevauth(&d.fs);

  if (gSessionLock) IOLockLock(gSessionLock);
  int rc = piano_devauth_open(&d);
  if (gSessionLock) IOLockUnlock(gSessionLock);
  syncSessionStats();
  if (rc && d.failed_step == 3u && d.last_result == QTEE_ERR_BUSY && d.probe_tried && d.probe_result == 0) {
    ++gStats.deregTried;
    if (gSessionLock) IOLockLock(gSessionLock);
    deregisterPrebootListener(PIANO_RPMB_LISTENER);
    rc = piano_devauth_retry_register(&d);
    if (gSessionLock) IOLockUnlock(gSessionLock);
    syncSessionStats();
    if (rc == 0) {
      gStats.deregOk = 1u;
      IOLog("PianoKeyboard: devauth: reclaimed listener 0x2000 after QSEE deregister (cb=%u)\n", d.qtee.callbacks);
    } else if (d.last_result == QTEE_ERR_BUSY) {
      unsigned allowPre = 1;
      PE_parse_boot_argn("piano-devauth-allow-preexisting", &allowPre, sizeof(allowPre));
      if (allowPre != 0) {
        if (gSessionLock) IOLockLock(gSessionLock);
        rc = piano_devauth_bypass_listener(&d);
        if (gSessionLock) IOLockUnlock(gSessionLock);
        if (rc == 0) {
          gStats.preexisting = 1u;
          IOLog("PianoKeyboard: devauth: listener 0x2000 remains pre-registered (res=-99); proceeding to load devauth TA\n");
        }
      }
    }
  }
  if (rc) {
    IOFreeData(elf, elfSize);
    recordFailure(StepSession + d.failed_step, rc, d.last_result, d.last_scm);
    IOLog("PianoKeyboard: devauth: open failed (rc=%d step=%u res=%d scm=%d cb=%u waitq=%u probe=%u:%d)\n",
          rc, unsigned(d.failed_step), d.last_result, d.last_scm, d.qtee.callbacks, gStats.waitqSleeps,
          unsigned(d.probe_tried), d.probe_result);
    return false;
  }

  /* Register FILE_SERVICE (0x0a) so devauth.mdt can read /mnt/vendor/persist/data/devauth/40000002_devauth_onlineDerived_key. */
  if (gSessionLock) IOLockLock(gSessionLock);
  int fsRc = piano_devauth_register_fs(&d);
  if (fsRc && d.fs_reg_result == QTEE_ERR_BUSY) {
    deregisterPrebootListener(PIANO_FS_LISTENER);
    fsRc = piano_devauth_register_fs(&d);
  }
  if (gSessionLock) IOLockUnlock(gSessionLock);
  syncSessionStats();
  IOLog("PianoKeyboard: devauth: FILE_SERVICE(0x%x) registered=%u res=%d (persist_files=%u online_v2=%uB)\n",
        PIANO_FS_LISTENER, unsigned(d.fs_registered), d.fs_reg_result,
        d.fs.stats.preloaded_files, d.fs.stats.online_v2_bytes);

  setStage(StOpen);

  uint64_t t0 = nowMs();
  if (gSessionLock) IOLockLock(gSessionLock);
  rc = piano_devauth_load(&d, elf, static_cast<uint32_t>(elfSize));
  if (gSessionLock) IOLockUnlock(gSessionLock);
  uint32_t ms = static_cast<uint32_t>(nowMs() - t0);
  IOFreeData(elf, elfSize);
  syncSessionStats();
  if (rc && d.stage == DevauthListener && strncmp(gStats.source, "modem_", 6) != 0) {
    IOLog("PianoKeyboard: devauth: %s load failed (rc=%d res=%d scm=%d); falling back to modem_a/b\n",
          gStats.source, rc, d.last_result, d.last_scm);
    uint8_t *fallbackElf = nullptr;
    size_t fallbackSize = 0;
    if (acquireFirmware(FwModem, &fallbackElf, &fallbackSize)) {
      t0 = nowMs();
      if (gSessionLock) IOLockLock(gSessionLock);
      rc = piano_devauth_load(&d, fallbackElf, static_cast<uint32_t>(fallbackSize));
      if (gSessionLock) IOLockUnlock(gSessionLock);
      ms = static_cast<uint32_t>(nowMs() - t0);
      elfSize = fallbackSize;
      IOFreeData(fallbackElf, fallbackSize);
      syncSessionStats();
    }
  }
  if (rc) {
    recordFailure(StepSession + d.failed_step, rc, d.last_result, d.last_scm);
    IOLog("PianoKeyboard: devauth: load failed from %s (rc=%d step=%u res=%d scm=%d ms=%u rpmb=%u/%u/%u/%u err=%u)\n",
          gStats.source, rc, unsigned(d.failed_step), d.last_result, d.last_scm, ms,
          d.rpmb_stats.inits, d.rpmb_stats.reads, d.rpmb_stats.writes, d.rpmb_stats.errors, gStats.ufsErrs);
    return false;
  }

  /* Probe RPMB offline master key (0x2003) so logs distinguish Online-only vs Offline-capable units.
   * Missing offline key returns -5 without poisoning stage, whereas SCM transport errors set DevauthFailed. */
  if (gSessionLock) IOLockLock(gSessionLock);
  (void)piano_devauth_probe_key_version(&d);
  if (gSessionLock) IOLockUnlock(gSessionLock);
  syncSessionStats();
  if (d.stage != DevauthLoaded) {
    recordFailure(StepSession + d.failed_step, -EIO, d.last_result, d.last_scm);
    IOLog("PianoKeyboard: devauth: key version probe transport failure (res=%d scm=%d)\n", d.last_result, d.last_scm);
    return false;
  }

  const bool onlineReady = (d.fs_registered != 0 && d.fs.stats.online_v2_bytes > 0u);
  const bool offlineReady = (d.offline_key_present != 0);
  __atomic_store_n(&gOnlineReady, onlineReady, __ATOMIC_RELEASE);
  __atomic_store_n(&gOfflineReady, offlineReady, __ATOMIC_RELEASE);
  gStats.onlineReady = onlineReady ? 1u : 0u;
  gStats.offlineReady = offlineReady ? 1u : 0u;

  setStage(StFirmware);
  IOLog("PianoKeyboard: devauth: loaded %zu bytes from %s (%u ms, cb=%u, keyver=0x%x/%s, online=%u, offline=%u)\n",
        elfSize, gStats.source, ms, d.qtee.callbacks, d.keyver_status,
        d.keyver[0] ? d.keyver : "none", unsigned(onlineReady), unsigned(offlineReady));
  return true;
}

void serveLoop() {
  IOSimpleLockLock(gReqLock);
  __atomic_store_n(&gReady, true, __ATOMIC_RELEASE);
  IOSimpleLockUnlock(gReqLock);
  setStage(StServing);
  IOLog("PianoKeyboard: devauth: serving (stage=%u, online=%u, offline=%u)\n",
        StServing, unsigned(piano_devauth_online_ready()), unsigned(piano_devauth_offline_ready()));
  for (;;) {
    Request r = {};
    if (!takeRequest(r)) continue;
    uint8_t out[16] = {};
    const uint64_t t0 = nowMs();
    int rc = -22;
    if (gSessionLock) IOLockLock(gSessionLock);
    if (r.op == OpPrepareOnline)
      rc = piano_devauth_prepare_online(&gDevauth, r.uid, out);
    else if (r.op == OpOnlineToken)
      rc = piano_devauth_online_token(&gDevauth, r.uid, r.hostChallenge, r.kbdToken, r.challenge, out);
    else
      rc = piano_devauth_token(&gDevauth, r.uid, r.challenge, out);
    if (gSessionLock) IOLockUnlock(gSessionLock);
    const uint32_t ms = static_cast<uint32_t>(nowMs() - t0);
    wipe(r.uid, sizeof(r.uid));
    wipe(r.hostChallenge, sizeof(r.hostChallenge));
    wipe(r.kbdToken, sizeof(r.kbdToken));
    wipe(r.challenge, sizeof(r.challenge));
    gStats.lastMs = ms;
    syncSessionStats();
    const bool fatal = gDevauth.stage != DevauthLoaded;
    const char *opName = (r.op == OpPrepareOnline) ? "online-prep" : (r.op == OpOnlineToken) ? "online-0x2010" : "offline-0x2020";
    if (rc) {
      recordFailure(StepSession + gDevauth.failed_step, rc, gDevauth.last_result, gDevauth.last_scm);
      IOLog("PianoKeyboard: devauth: %s failed%s (gen=%u rc=%d cmd=0x%x res=%d scm=%d ta=0x%x/0x%x/%u chk=0x%x vfy=0x%x fs=%u/%u/%u/%u ms=%u)\n",
            opName, fatal ? " [fatal]" : "", r.gen, rc, gStats.lastCmd, gDevauth.last_result, gDevauth.last_scm,
            gStats.taStatus, gStats.taWord1, gStats.rspSize, gStats.checkStatus, gStats.verifyStatus,
            gStats.fsOpens, gStats.fsReads, gStats.fsWrites, gStats.fsErrs, ms);
    } else {
      IOLog("PianoKeyboard: devauth: %s ok (gen=%u cmd=0x%x ta=0x%x/%u nz=%u/%u fs=%u/%u/%u ms=%u total=%u)\n",
            opName, r.gen, gStats.lastCmd, gStats.taStatus, gStats.rspSize, gStats.tokNz, gStats.tailNz,
            gStats.fsOpens, gStats.fsReads, gStats.fsWrites, ms, gDevauth.tokens);
    }
    if (fatal) {
      __atomic_store_n(&gReady, false, __ATOMIC_RELEASE);
      __atomic_store_n(&gOnlineReady, false, __ATOMIC_RELEASE);
      __atomic_store_n(&gOfflineReady, false, __ATOMIC_RELEASE);
    }
    r.done(r.ctx, r.gen, rc, out);
    wipe(out, sizeof(out));
    wipe(&r, sizeof(r));
    if (fatal) { stopTaking(rc); return; }
  }
}

void devauthThread(void *, wait_result_t) {
  thread_set_thread_name(current_thread(), "piano_devauth");
  setStage(StThread);
  if (probeSmcInvoke() && setUpMemory() && loadApplication()) serveLoop();
  markStopped();
}

bool enqueueRequest(const Request &req) {
  IOSimpleLock *lock = __atomic_load_n(&gReqLock, __ATOMIC_ACQUIRE);
  if (!lock || !req.done) return false;
  IOSimpleLockLock(lock);
  const bool taken = __atomic_load_n(&gReady, __ATOMIC_ACQUIRE) && !gFull;
  if (taken) {
    gSlot = req;
    gFull = true;
  }
  IOSimpleLockUnlock(lock);
  if (taken) thread_wakeup(reinterpret_cast<event_t>(&gFull));
  return taken;
}

}  // namespace

extern "C" void piano_devauth_start(void) {
  registerSysctl();
  if (__atomic_load_n(&gReqLock, __ATOMIC_ACQUIRE)) return;
  IOSimpleLock *lock = IOSimpleLockAlloc();
  if (!lock) {
    recordFailure(StepThread, -ENOMEM, -ENOMEM, 0);
    IOLog("PianoKeyboard: devauth: request lock allocation failed\n");
    return;
  }
  if (!gScmMutex) gScmMutex = IOLockAlloc();
  if (!gSessionLock) gSessionLock = IOLockAlloc();
  __atomic_store_n(&gReqLock, lock, __ATOMIC_RELEASE);
  thread_t thread = nullptr;
  const kern_return_t kr = kernel_thread_start(devauthThread, nullptr, &thread);
  if (kr != KERN_SUCCESS) {
    recordFailure(StepThread, kr, kr, 0);
    markStopped();
    IOLog("PianoKeyboard: devauth: thread_start failed (%d)\n", kr);
    return;
  }
  thread_deallocate(thread);
}

extern "C" bool piano_devauth_ready(void) {
  return __atomic_load_n(&gReady, __ATOMIC_ACQUIRE);
}

extern "C" bool piano_devauth_online_ready(void) {
  return __atomic_load_n(&gReady, __ATOMIC_ACQUIRE) && __atomic_load_n(&gOnlineReady, __ATOMIC_ACQUIRE);
}

extern "C" bool piano_devauth_offline_ready(void) {
  return __atomic_load_n(&gReady, __ATOMIC_ACQUIRE) && __atomic_load_n(&gOfflineReady, __ATOMIC_ACQUIRE);
}

extern "C" bool piano_devauth_submit_prepare_online(uint32_t gen, const uint8_t uid[16],
                                                    void (*done)(void *ctx, uint32_t gen, int status, const uint8_t host_challenge[16]),
                                                    void *ctx) {
  if (!uid || !done) return false;
  Request req = {};
  req.op = OpPrepareOnline;
  req.gen = gen;
  req.done = done;
  req.ctx = ctx;
  memcpy(req.uid, uid, 16);
  const bool ok = enqueueRequest(req);
  wipe(&req, sizeof(req));
  return ok;
}

extern "C" bool piano_devauth_submit_online(uint32_t gen, const uint8_t uid[16], const uint8_t host_challenge[16],
                                            const uint8_t kbd_token[16], const uint8_t kbd_challenge[16],
                                            void (*done)(void *ctx, uint32_t gen, int status, const uint8_t host_token[16]),
                                            void *ctx) {
  if (!uid || !host_challenge || !kbd_token || !kbd_challenge || !done) return false;
  Request req = {};
  req.op = OpOnlineToken;
  req.gen = gen;
  req.done = done;
  req.ctx = ctx;
  memcpy(req.uid, uid, 16);
  memcpy(req.hostChallenge, host_challenge, 16);
  memcpy(req.kbdToken, kbd_token, 16);
  memcpy(req.challenge, kbd_challenge, 16);
  const bool ok = enqueueRequest(req);
  wipe(&req, sizeof(req));
  return ok;
}

extern "C" bool piano_devauth_submit(uint32_t gen, const uint8_t uid[16], const uint8_t challenge[16],
                                     void (*done)(void *ctx, uint32_t gen, int status, const uint8_t token[16]), void *ctx) {
  if (!uid || !challenge || !done) return false;
  Request req = {};
  req.op = OpOfflineToken;
  req.gen = gen;
  req.done = done;
  req.ctx = ctx;
  memcpy(req.uid, uid, 16);
  memcpy(req.challenge, challenge, 16);
  const bool ok = enqueueRequest(req);
  wipe(&req, sizeof(req));
  return ok;
}
