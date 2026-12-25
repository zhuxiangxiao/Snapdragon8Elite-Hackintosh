// SPDX-License-Identifier: BSD-2-Clause-Patent
// PianoDpu B1b in the kernel (piano-dpu=2; docs/drivers/dpu.md sections 4.2, 6 and 8): DpuFlip.h's Hw (the MDSS/DPU block mapped
// once; the apps SMMU's page 0 and the DPU bank's page, stores only to that bank; the MDSS SPI 83 through ArmCpu with PianoIrq.h's
// storm guard; the table memory; the surfaces' wired pages and their cacheable aliases; level 3's test pattern), the boot arguments,
// the ladder on the survey's thread, the watch while a surface is on the panel, and the "PianoDpuFlip" platform function.
//   piano-dpu-flip=N      1 (default): the boot framebuffer's addresses flushed again, 3 times; 2: + the boot framebuffer 64 rows
//                         lower for 2 s and back; 3: + the DPU's SMMU bank in place (identity + windows), a test pattern through
//                         window 0 for 2 s, the fault status after a minute, the bank back as found; 4: the bank in place and the
//                         flips served to NativeGopDisplay (native-gop-display-flip=1)
//   piano-dpu-irq=0       CTL_FLUSH polled every ~1 ms instead of the vsync interrupt (default 1)
//   piano-dpu-clean=N     0 never clean a surface's rows from the CPU caches, 1 (default) through a cacheable alias when one can be
//                         made, 2 refuse a surface without one
//   piano-dpu-clean-skip=1  use the strict WC-only policy. A verified backing gets one whole-backing clean through the DRAM aperture.
//   piano-dpu-flush=MASK  the CTL_FLUSH bits of a flip (default 0: the pipes' own bits)
//   piano-dpu-underrun=0  an underrun does not revert (default 1)
//   piano-dpu-latch=MS    the latch timeout (default 50, 10..500)
//   piano-dpu-clean-threads=N  the clean of a flip (the same DC CVAC over the same lines, then DSB) split over N threads, 1..8
//                         (default 1: the flip's thread alone, as before); a band whose thread does not start is cleaned by the flip's;
//                         at piano-dpu-flip=4 also machdep.piano_dpu_clean_threads (root writes 1..8 at run time: one boot compares)
//   piano-dpu-cadence=S   a "cadence N:" line every S s of flips: latched-flip intervals, the clean, the latch wait (default 0: off)
//   piano-dpu-watch=S     the fault/underrun check while a surface is on the panel (default 10, 0 off; nothing wakes while the boot
//                         framebuffer is)
#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <libkern/libkern.h>
#include <libkern/c++/OSSymbol.h>
#include <libkern/c++/OSString.h>
#include <kern/clock.h>
#include <kern/cpu_data.h>
#include <kern/thread.h>
#include <mach/vm_param.h>
#include <pexpert/pexpert.h>
#include <stdarg.h>
#include <sys/errno.h>
#include <sys/kauth.h>
#include <sys/sysctl.h>
#include <vm/memory_types.h>
#include "DpuFlip.h"
#include "DpuFlipKernel.h"
#include "DpuCursorYield.h"
#include "../common/PianoIrq.h"

extern "C" task_t kernel_task;
extern "C" volatile int32_t piano_dpu_stage;
extern "C" vm_offset_t phystokv_range(uint64_t pa, vm_size_t *length);
extern "C" boolean_t pmap_valid_page(ppnum_t pn);
extern "C" boolean_t pmap_valid_address(uint64_t pa);
extern "C" unsigned pmap_cache_attributes(ppnum_t pn);

#if PIANO_DPU_IOSURFACE_CACHE_MODE
class IOSurface;
uint32_t ioSurfaceCacheMode(const IOSurface *) __asm("__ZNK9IOSurface12getCacheModeEv");
uint32_t ioSurfaceMapCacheAttribute(const IOSurface *) __asm("__ZNK9IOSurface20getMapCacheAttributeEv");
#endif

namespace pianodpu {
bool managedPage(uint64_t pa)
{
  return pa >= 0x80000000ull && pa < kXnuDramEnd && pmap_valid_address(pa) && pmap_valid_page(ppnum_t(pa >> 12));
}

namespace {

using pianoirq::dsb;
using pianoirq::rd32;
using pianoirq::wr32;   // a store from a general register, never wzr (the trapped SMMU)

void note(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void note(const char *fmt, ...)
{
  char line[640];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(line, sizeof line, fmt, ap);
  va_end(ap);
  IOLog("PianoDpu: %s\n", line);
}

void stage(int32_t value, const char *what)
{
  piano_dpu_stage = value;
  note("%s %d: %s", value < 0 ? "FAILED at stage" : "stage", value < 0 ? -value : value, what);
}

// The CPU caches over [p, p + n) cleaned to the point of coherency by VA (DC CVAC: what the DPU and the SMMU's walker read is in
// memory; a read-permission operation, so a read-only alias takes it), then DSB.
void cleanRange(const void *p, size_t n)
{
  uint64_t ctr;
  __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
  const uintptr_t line = uintptr_t(4) << ((ctr >> 16) & 15), end = reinterpret_cast<uintptr_t>(p) + n;
  for (uintptr_t a = reinterpret_cast<uintptr_t>(p) & ~(line - 1); a < end; a += line) __asm__ volatile("dc cvac, %0" ::"r"(a) : "memory");
  dsb();
}

// piano-dpu-clean-threads: band i (1..n-1) of a clean on its own kernel thread; the flip's thread cleans band 0 and waits for the
// others (DpuCadence.h cleanBand). Each band ends with its own DSB on its own CPU (cleanRange), before its completion is counted under
// gCleanLock; the flip's thread takes the lock after the count reached 0 and issues one more DSB before it programs the DPU. The bands
// cover every line of the range exactly once, so the result is the single thread's: every line of the range at the point of coherency.
constexpr unsigned kMaxCleanThreads = 8;
IOLock *gCleanLock = nullptr;
struct CleanBandWork {
  const uint8_t *p;
  size_t n;
  unsigned *pending;   // under gCleanLock
};
void cleanBandMain(void *arg, wait_result_t)
{
  CleanBandWork *w = static_cast<CleanBandWork *>(arg);
  cleanRange(w->p, w->n);
  unsigned *pending = w->pending;   // w lives on the waiting thread's stack: not touched after the count
  IOLockLock(gCleanLock);
  --*pending;
  IOLockWakeup(gCleanLock, (event_t)pending, false);
  IOLockUnlock(gCleanLock);
  thread_terminate(current_thread());
}
uint32_t *gCleanThreadsLive[2] = {};   // the Hw's and the flipper's copies (the summary prints the flipper's)
int cleanThreadsSysctl(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req)
{
  int value = gCleanThreadsLive[0] ? int(__atomic_load_n(gCleanThreadsLive[0], __ATOMIC_ACQUIRE)) : 1;
  const int err = sysctl_handle_int(oidp, &value, 0, req);
  if (err || !req->newptr) return err;
  if (value < 1) value = 1;
  if (value > int(kMaxCleanThreads)) value = int(kMaxCleanThreads);
  if (!gCleanLock) value = 1;
  for (uint32_t *p : gCleanThreadsLive)
    if (p) __atomic_store_n(p, uint32_t(value), __ATOMIC_RELEASE);
  note("clean threads now %d (machdep.piano_dpu_clean_threads)", value);
  return 0;
}
struct sysctl_oid gCleanThreadsOid;
bool gCleanThreadsRegistered = false;
// Registered once at piano-dpu-flip=4 for the boot (a kext of the collection is never unloaded).
void registerCleanThreadsSysctl(uint32_t *hw, uint32_t *cfg)
{
  gCleanThreadsLive[0] = hw;
  gCleanThreadsLive[1] = cfg;
  if (gCleanThreadsRegistered) return;
  bzero(&gCleanThreadsOid, sizeof gCleanThreadsOid);
  gCleanThreadsOid.oid_parent = &sysctl__machdep_children;
  gCleanThreadsOid.oid_number = OID_AUTO;
  gCleanThreadsOid.oid_kind = int(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
  gCleanThreadsOid.oid_name = "piano_dpu_clean_threads";
  gCleanThreadsOid.oid_handler = cleanThreadsSysctl;
  gCleanThreadsOid.oid_fmt = "I";
  gCleanThreadsOid.oid_descr = "PianoDpu flip clean threads (1..8)";
  gCleanThreadsOid.oid_version = SYSCTL_OID_VERSION;
  sysctl_register_oid(&gCleanThreadsOid);
  gCleanThreadsRegistered = true;
}
void cleanSplit(const uint8_t *p, size_t n, unsigned threads)
{
  if (threads > kMaxCleanThreads) threads = kMaxCleanThreads;
  if (threads < 2 || !gCleanLock || n < (size_t(1) << 20)) {
    cleanRange(p, n);
    return;
  }
  uint64_t ctr;
  __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
  const uint64_t line = uint64_t(4) << ((ctr >> 16) & 15);
  // Bands of whole lines from the aligned start (the same lines cleanRange's loop visits).
  const uintptr_t start = reinterpret_cast<uintptr_t>(p) & ~(uintptr_t(line) - 1);
  const uint64_t bytes = reinterpret_cast<uintptr_t>(p) + n - start;
  CleanBandWork work[kMaxCleanThreads];
  unsigned pending = 0;   // under gCleanLock
  for (unsigned i = 1; i < threads; ++i) {
    const Band b = cleanBand(bytes, i, threads, line);
    work[i] = CleanBandWork{reinterpret_cast<const uint8_t *>(start + b.begin), size_t(b.end - b.begin), &pending};
    if (!work[i].n) continue;
    IOLockLock(gCleanLock);
    ++pending;
    IOLockUnlock(gCleanLock);
    thread_t t = nullptr;
    if (kernel_thread_start(cleanBandMain, &work[i], &t) == KERN_SUCCESS) {
      thread_deallocate(t);
    } else {
      IOLockLock(gCleanLock);
      --pending;
      IOLockUnlock(gCleanLock);
      cleanRange(work[i].p, work[i].n);
    }
  }
  const Band b0 = cleanBand(bytes, 0, threads, line);
  cleanRange(reinterpret_cast<const uint8_t *>(start + b0.begin), size_t(b0.end - b0.begin));
  IOLockLock(gCleanLock);
  while (pending) IOLockSleep(gCleanLock, (event_t)&pending, THREAD_UNINT);
  IOLockUnlock(gCleanLock);
  dsb();
}

IOMemoryMap *mapIo(uint64_t pa, uint64_t bytes)
{
  IODeviceMemory *m = IODeviceMemory::withRange(pa, bytes);
  IOMemoryMap *map = m ? m->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
  if (m) m->release();
  return map;
}

uint64_t nowUs()
{
  uint64_t ns = 0;
  absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
  return ns / 1000;
}

// A window owns the surface and wired backing. Only the legacy policy makes a copyback alias.
struct Cookie {
  OSObject *surface;
  IOMemoryDescriptor *memory;
  IOMemoryMap *alias;
  bool prepared;
  unsigned references = 1;   // window, plus any in-flight readouts
};

bool aperturePage(uint64_t pa)
{
  if (page_size != 4096 || (pa & 4095) || !pmap_valid_page(ppnum_t(pa >> 12)))
    return false;
  vm_size_t run = 4096;
  return phystokv_range(pa, &run) != 0 && run >= 4096;
}

// The 4 KiB pages of md (at most max); false with why when a segment is not 4 KiB aligned or there are too many.
bool listPages(IOMemoryDescriptor *md, uint64_t *pages, unsigned max, unsigned *count, const char **why)
{
  const uint64_t length = md->getLength();
  unsigned n = 0;
  for (uint64_t off = 0; off < length;) {
    const uint64_t remaining = length - off;
    IOByteCount seg = 0;
    const addr64_t pa = md->getPhysicalSegment(off, &seg, kIOMemoryMapperNone);
    if (!pa || !seg) {
      *why = "no physical segment";
      return false;
    }
    if ((pa & 0xfffu) || (seg < remaining && (seg & 0xfffu))) {
      *why = "a segment not 4 KiB aligned";
      return false;
    }
    const uint64_t span = seg < remaining ? seg : remaining;
    const uint64_t pageCount = 1 + (span - 1) / 4096;
    if (pageCount > max - n) {
      *why = "more pages than a window";
      return false;
    }
    const uint64_t lastPage = (pageCount - 1) * 4096;
    if (lastPage > UINT64_MAX - pa) {
      *why = "physical segment address overflow";
      return false;
    }
    for (uint64_t i = 0; i < pageCount; ++i) pages[n++] = pa + i * 4096;
    off += span;
  }
  *count = n;
  if (!n) *why = "empty";
  return n != 0;
}

// ------------------------------------------------------------------------------------------------------------- the Hw
IOSimpleLock *volatile gIntrLock = nullptr;
PianoDpuVsyncCallback gVsyncCallback = nullptr;
void *gVsyncContext = nullptr;
volatile uint64_t gVsyncTimeAbs = 0;
volatile uint64_t gVsyncSeq = 0;

IOSimpleLock *ensureIntrLock()
{
  IOSimpleLock *lock = __atomic_load_n(&gIntrLock, __ATOMIC_ACQUIRE);
  if (lock) return lock;
  IOSimpleLock *fresh = IOSimpleLockAlloc();
  if (!fresh) return nullptr;
  if (__atomic_compare_exchange_n(&gIntrLock, &lock, fresh, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return fresh;
  IOSimpleLockFree(fresh);
  return lock;
}

class KernelHw {
 public:
  // The MDSS block (0xae00000) and the DPU behind it, one mapping: kMdss .. kMdp + kMdpBytes.
  uintptr_t mdss = 0;
  // The apps SMMU: page 0 (IDR0/IDR2) and the DPU bank's page (the only page ever stored to).
  uintptr_t smmu0 = 0, bank = 0;
  uint32_t bankOff = 0;
  uint64_t stores = 0, smmuStores = 0, refusedStores = 0;
  uint32_t cleanPolicy = 1;   // piano-dpu-clean
  uint32_t cleanSkip = 0;
  uint32_t cleanThreads = 1;  // piano-dpu-clean-threads
  uint64_t readOnlyPrepares = 0;   // surfaces prepared kIODirectionOut because their own direction was refused
  // The vsync interrupt.
  pianoirq::SpiLine line{};
  pianoirq::Waiter waiter{};
  pianoirq::MissGuard miss = pianoirq::missGuard(3);
  volatile uint32_t sticky = 0;
  uint32_t seen = 0;
  bool attached = false;

  uint32_t rd(uint64_t pa)
  {
    if (!mdss || (pa & 3u) || pa < kMdss || pa > kMdp + kMdpBytes - 4) return 0xffffffffu;
    return rd32(mdss + uintptr_t(pa - kMdss));
  }
  void wr(uint64_t pa, uint32_t v)
  {
    if (!mdss || (pa & 3u) || pa < kMdp || pa > kMdp + kMdpBytes - 4) {   // MDSS top is read only here; nothing outside the DPU
      ++refusedStores;
      return;
    }
    wr32(mdss + uintptr_t(pa - kMdss), v);
    ++stores;
  }
  void barrier() { dsb(); }
  uint32_t smmuRd(uint32_t off)
  {
    if (off & 3u) return 0xffffffffu;
    if (smmu0 && off < 0x1000) return rd32(smmu0 + off);
    if (bank && off >= bankOff && off - bankOff < 0x1000) return rd32(bank + (off - bankOff));
    return 0xffffffffu;
  }
  void smmuWr(uint32_t off, uint32_t v)
  {
    if (!bank || (off & 3u) || off < bankOff || off - bankOff >= 0x1000) {   // the route (SMR, S2CR, CBAR, CBA2R) and other banks: never
      ++refusedStores;
      return;
    }
    wr32(bank + (off - bankOff), v);
    dsb();
    ++smmuStores;
  }
  uint64_t nowUs() { return pianodpu::nowUs(); }
  void delayUs(uint32_t us) { IODelay(us); }
  void sleepMs(uint32_t ms) { IOSleep(ms); }

  static void handler(void *context);
  template <class Fn>
  void withIntrLock(Fn &&fn)
  {
    IOSimpleLock *lock = ensureIntrLock();
    if (!lock) {
      fn();
      return;
    }
    const IOInterruptState state = IOSimpleLockLockDisableInterrupt(lock);
    fn();
    IOSimpleLockUnlockEnableInterrupt(lock, state);
  }
  uint64_t lastVsyncAbs() const { return __atomic_load_n(&gVsyncTimeAbs, __ATOMIC_ACQUIRE); }
  uint64_t lastVsyncSeq() const { return __atomic_load_n(&gVsyncSeq, __ATOMIC_ACQUIRE); }
  void attachIrq()
  {
    const uint32_t id = pianoirq::intid(flip::kSpiMdss);
    const IOReturn r = line.attach(id, false, &KernelHw::handler, this);
    const uint32_t rb = line.readback;
    attached = r == kIOReturnSuccess;
    note("vsync: SPI %u (INTID %u, level) %s (%#x): readback %#x (group 1 %u, enabled %u, edge %u, priority %#x), router %#llx; %s",
         flip::kSpiMdss, id, attached ? "attached" : "NOT attached", r, rb, rb & 1, (rb >> 1) & 1, (rb >> 2) & 1, (rb >> 8) & 0xff,
         (unsigned long long)line.router, attached ? "INTF1's vsync wakes a latch wait, enabled only while a flush is pending"
                                                   : "CTL_FLUSH polled instead");
  }
  bool irqLive() const { return attached && line.live() && !miss.dead; }
  void irqMiss()
  {
    if (miss.dead) return;
    if (miss.miss())
      note("vsync: %u waits of 10 ms in a row with no interrupt (SPI 83 count %llu, %llu strays): polled from now on", miss.run,
           (unsigned long long)line.count(), (unsigned long long)line.strays);
  }
  void irqDelivered() { miss.delivered(); }
  uint64_t irqCount() const { return attached ? line.count() : 0; }
  uint32_t takeIrqBits() { return __atomic_exchange_n(&sticky, 0u, __ATOMIC_ACQ_REL); }
  void vsyncArm() { seen = waiter.now(); }
  bool waitVsync(uint32_t us)
  {
    if (!irqLive()) {
      IOSleep(1);
      return false;
    }
    const uint32_t ms = (us + 999) / 1000;
    const bool woke = waiter.wait(seen, ms ? ms : 1);
    seen = waiter.now();
    return woke;
  }

  void clean(const void *p, size_t n) { cleanRange(p, n); }

  // The tables: one physically contiguous, cacheable buffer (cleaned after every write), kept for the boot.
  IOBufferMemoryDescriptor *tableMemory = nullptr, *guardMemory = nullptr;
  IOBufferMemoryDescriptor *cursorL3Memory = nullptr, *cursorSlotMemory[smmu::kCursorSlots] = {};
  bool cursorSlotPrepared[smmu::kCursorSlots] = {};

  bool allocCursorArena(uint64_t **l3Cpu, uint64_t *l3Pa, uint8_t *slotCpu[smmu::kCursorSlots],
                        uint64_t *scratchPages, const char **why)
  {
    if (!contiguous(cursorL3Memory, 4096, l3Pa)) {
      *why = "no contiguous L3 page";
      return false;
    }
    *l3Cpu = static_cast<uint64_t *>(cursorL3Memory->getBytesNoCopy());
    const uint64_t slotBytes = uint64_t(smmu::kCursorSlotPages) * 4096ull;
    for (unsigned s = 0; s < smmu::kCursorSlots; ++s) {
      if (!cursorSlotMemory[s])
        cursorSlotMemory[s] = IOBufferMemoryDescriptor::inTaskWithOptions(
            kernel_task, IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryMapperNone), slotBytes, 4096);
      if (!cursorSlotMemory[s] || !cursorSlotMemory[s]->getBytesNoCopy()) {
        *why = "no cursor slot buffer";
        return false;
      }
      if (!cursorSlotPrepared[s]) {
        if (cursorSlotMemory[s]->prepare(kIODirectionInOut) != kIOReturnSuccess) {
          *why = "cursor slot prepare failed";
          return false;
        }
        cursorSlotPrepared[s] = true;
      }
      slotCpu[s] = static_cast<uint8_t *>(cursorSlotMemory[s]->getBytesNoCopy());
      bzero(slotCpu[s], size_t(slotBytes));
      cleanRange(slotCpu[s], size_t(slotBytes));
      unsigned count = 0;
      if (!listPages(cursorSlotMemory[s], scratchPages + s * smmu::kCursorSlotPages, smmu::kCursorSlotPages, &count, why) ||
          count != smmu::kCursorSlotPages) {
        *why = "cursor slot page count mismatch";
        return false;
      }
    }
    return true;
  }
  bool contiguous(IOBufferMemoryDescriptor *&bmd, uint64_t bytes, uint64_t *pa)
  {
    if (!bmd)
      bmd = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryPhysicallyContiguous) |
                                                                          IOOptionBits(kIOMemoryMapperNone), bytes, 16384);
    if (!bmd) return false;
    IOByteCount length = 0;
    *pa = bmd->getPhysicalSegment(0, &length, kIOMemoryMapperNone);
    return *pa && !(*pa & 0x3fffu) && length >= bytes && bmd->getBytesNoCopy();
  }
  bool allocTables(uint64_t **cpu, uint64_t *pa)
  {
    if (!contiguous(tableMemory, smmu::kTableBytes, pa)) return false;
    *cpu = static_cast<uint64_t *>(tableMemory->getBytesNoCopy());
    return true;
  }
  bool allocGuard(uint64_t *pa)
  {
    if (!contiguous(guardMemory, 16384, pa)) return false;
    bzero(guardMemory->getBytesNoCopy(), 16384);
    cleanRange(guardMemory->getBytesNoCopy(), 16384);
    return true;
  }

  uint64_t surfaceLength(const PianoDpuFlipRequest &r)
  {
    IOMemoryDescriptor *md = OSDynamicCast(IOMemoryDescriptor, static_cast<OSObject *>(r.memory));
    return md ? md->getLength() : 0;
  }
  bool surfaceMap(const PianoDpuFlipRequest &r, uint64_t *pages, unsigned max, unsigned *count, void **cookie, const char **why)
  {
    IOMemoryDescriptor *md = OSDynamicCast(IOMemoryDescriptor, static_cast<OSObject *>(r.memory));
    OSObject *surface = static_cast<OSObject *>(r.surface);
    if (!md || !surface) {
      *why = "not an IOMemoryDescriptor";
      return false;
    }
    // The memory's own direction, read-only only when that is refused (PianoDpuFlipClient.h, pianoPrepareSurface): a first prepare of
    // kIODirectionOut would mark WindowServer's frame "prepared read only" while its window keeps it, and NativeGopDisplay's copy of
    // it could not be prepared any more (2026-11-15: black copies for the rest of the boot after the first flips).
    const PianoPrepared how = pianoPrepareSurface(
        [md](bool readOnly) { return md->prepare(readOnly ? kIODirectionOut : kIODirectionNone) == kIOReturnSuccess; });
    if (how == pianoPrepareNone) {
      *why = "prepare failed";
      return false;
    }
    if (how == pianoPrepareReadOnly && readOnlyPrepares++ < 4)
      note("flip: a %llux%llu surface's memory could not be prepared with its own direction (prepared read-only elsewhere?): prepared "
           "read-only (%llu so far)", (unsigned long long)r.width, (unsigned long long)r.height, (unsigned long long)readOnlyPrepares);
    if (!listPages(md, pages, max, count, why)) {
      md->complete();
      return false;
    }
    Cookie *c = static_cast<Cookie *>(IOMallocZero(sizeof(Cookie)));
    if (!c) {
      md->complete();
      *why = "no memory";
      return false;
    }
    c->surface = surface;
    c->memory = md;
    c->prepared = true;
    c->references = 1;
    if (cleanPolicy && !cleanSkip) {
      c->alias = md->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapReadOnly | kIOMapCopybackCache);
      if (!c->alias) {
        static bool told;
        if (!told) note("flip: a cacheable alias of a %llux%llu surface was refused (piano-dpu-clean=%u)", (unsigned long long)r.width,
                        (unsigned long long)r.height, cleanPolicy);
        told = true;
      }
    }
    surface->retain();
    md->retain();
    *cookie = c;
    return true;
  }
  bool surfaceClean(void *cookie, uint64_t offset, uint64_t bytes)
  {
    Cookie *c = static_cast<Cookie *>(cookie);
    if (!c->alias) return false;
    const uint64_t length = c->alias->getLength();
    if (offset > length || bytes > length - offset) return false;
    cleanSplit(reinterpret_cast<const uint8_t *>(c->alias->getVirtualAddress() + offset), size_t(bytes),
               __atomic_load_n(&cleanThreads, __ATOMIC_ACQUIRE));
    return true;
  }
  uint32_t surfaceCacheMode(void *cookie)
  {
#if PIANO_DPU_IOSURFACE_CACHE_MODE
    const Cookie *c = static_cast<Cookie *>(cookie);
    const auto *surface = (c && c->surface) ? c->surface->metaCast("IOSurface") : nullptr;
    return surface ? ioSurfaceCacheMode(reinterpret_cast<const IOSurface *>(surface)) : 0;
#else
    (void)cookie;
    return 0;
#endif
  }
  uint32_t surfaceMapCacheAttribute(void *cookie)
  {
#if PIANO_DPU_IOSURFACE_CACHE_MODE
    const Cookie *c = static_cast<Cookie *>(cookie);
    const auto *surface = (c && c->surface) ? c->surface->metaCast("IOSurface") : nullptr;
    return surface ? ioSurfaceMapCacheAttribute(reinterpret_cast<const IOSurface *>(surface)) : 0;
#else
    (void)cookie;
    return 0;
#endif
  }
  flip::CleanPages surfaceAttributes(const uint64_t *pages, unsigned count)
  {
    return flip::cachePages(count, [&](unsigned i) { return pages[i] & smmu::kOutMask; },
                            [](uint64_t pa, unsigned &attr) {
                              if (!aperturePage(pa)) return false;
                              attr = pmap_cache_attributes(ppnum_t(pa >> 12));
                              return true;
                            }, VM_WIMG_MASK, VM_WIMG_WCOMB);
  }
  bool surfaceCleanPhysical(const uint64_t *ptes, uint64_t offset, uint64_t bytes)
  {
    if (offset > smmu::kSlotBytes || bytes > smmu::kSlotBytes - offset) return false;
    // Use the same wired pages the DPU sees. The DRAM aperture is used solely for maintenance.
    // Bound each contiguous run and finish its DSB on the issuing CPU.
    while (bytes) {
      const uint64_t index = offset >> 12, inPage = offset & 4095;
      const uint64_t page = ptes[index] & smmu::kOutMask;
      if (!aperturePage(page)) return false;
      vm_size_t run = bytes < 4096 - inPage ? bytes : 4096 - inPage;
      for (unsigned i = 1; i < 64 && run < bytes; ++i) {
        const uint64_t next = ptes[index + i] & smmu::kOutMask;
        if (next != page + uint64_t(i) * 4096 || !aperturePage(next)) break;
        run += bytes - run < 4096 ? bytes - run : 4096;
      }
      const vm_offset_t va = phystokv_range(page + inPage, &run);
      if (!va || !run || run > bytes || run > UINTPTR_MAX - va) return false;
      disable_preemption();
      cleanRange(reinterpret_cast<const void *>(va), run);
      enable_preemption();
      offset += run;
      bytes -= run;
    }
    return true;
  }
  void surfaceRelease(void *cookie)
  {
    Cookie *c = static_cast<Cookie *>(cookie);
    if (!c || __atomic_sub_fetch(&c->references, 1, __ATOMIC_ACQ_REL)) return;
    if (c->alias) c->alias->release();
    if (c->prepared) c->memory->complete();   // a complete's direction only carries its error/valid flags: none here
    c->memory->release();
    c->surface->release();
    IOFree(c, sizeof(Cookie));
  }

  // Level 3: 3200x2136 'BGRA' at row 12800, eight vertical bars (white yellow cyan green magenta red blue black, NativeGopDisplay's
  // native-gop-display-bars), a 16-pixel white border, a 256x256 black-and-white checker of 32-pixel squares at the top left inside it.
  bool testBuffer(uint64_t *pages, unsigned max, unsigned *count, void **cookie)
  {
    static const uint32_t bars[8] = {0xffffffff, 0xffffff00, 0xff00ffff, 0xff00ff00, 0xffff00ff, 0xffff0000, 0xff0000ff, 0xff000000};
    const uint64_t bytes = uint64_t(kPanelHeight) * kSplashStride;
    IOBufferMemoryDescriptor *b = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, kIODirectionInOut, (bytes + 16383) & ~16383ull, 16384);
    if (!b) return false;
    uint32_t *px = static_cast<uint32_t *>(b->getBytesNoCopy());
    for (uint32_t y = 0; y < kPanelHeight; ++y)
      for (uint32_t x = 0; x < kPanelWidth; ++x) {
        uint32_t v = bars[x * 8 / kPanelWidth];
        if (x < 16 || y < 16 || x >= kPanelWidth - 16 || y >= kPanelHeight - 16) v = 0xffffffff;
        else if (x < 16 + 256 && y < 16 + 256) v = (((x - 16) / 32 + (y - 16) / 32) & 1) ? 0xff000000 : 0xffffffff;
        px[size_t(y) * kPanelWidth + x] = v;
      }
    cleanRange(px, size_t(bytes));
    const char *why = nullptr;
    if (b->prepare(kIODirectionOut) != kIOReturnSuccess) {
      b->release();
      return false;
    }
    Cookie *c = static_cast<Cookie *>(IOMallocZero(sizeof(Cookie)));
    if (!c || !listPages(b, pages, max, count, &why)) {
      if (why) note("flip 3: the test buffer: %s", why);
      if (c) IOFree(c, sizeof(Cookie));
      b->complete(kIODirectionOut);
      b->release();
      return false;
    }
    b->retain();   // as surface and as memory: two references, as surfaceRelease drops them
    *c = Cookie{b, b, nullptr, true};
    *cookie = c;
    return true;
  }

  void note(const char *fmt, ...) __attribute__((format(printf, 2, 3)))
  {
    char text[640];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(text, sizeof text, fmt, ap);
    va_end(ap);
    IOLog("PianoDpu: %s\n", text);
  }
};

constinit KernelHw gHw;
constinit flip::Flipper<KernelHw> gFlipper(gHw);
IOLock *volatile gLock;
const OSSymbol *volatile gSymbol;
const OSSymbol *volatile gCursorSymbol;
const OSSymbol *volatile gVsyncSymbol;
volatile bool gServing;            // step 4 ready: requests go to the engine (else refused without the lock)
volatile bool gPanelPaused;        // under gLock: no flips or watch while timing is stopped
pianoirq::Waiter gWatch;           // the watch thread's wake-up: a surface came on the panel
IOService *gOwner;
cursor_yield::CursorYieldCoordinator gCursorYield;

bool dpHoldsCursorPipe(unsigned pipe)
{
  return pipe == cursor_yield::kDefaultCursorPipeIndex && !gCursorYield.flipCanUseHwCursor();
}

void observeCursorYieldLocked()
{
  const bool usesCursorPipe = gFlipper.usesPipe(cursor_yield::kDefaultCursorPipeIndex);
  const bool cleared = (gFlipper.state != flip::State::ready) || !usesCursorPipe;
  const bool hwCursorActive = (gFlipper.state == flip::State::ready) && usesCursorPipe;
  gCursorYield.flipObserveCommit(cleared, hwCursorActive, gFlipper.state == flip::State::failed);
}

void KernelHw::handler(void *context)
{
  const uint64_t irqTs = mach_absolute_time();
  KernelHw *h = static_cast<KernelHw *>(context);
  const uint32_t bits = flip::serviceIrq([h](uint64_t pa) { return h->rd(pa); },
                                         [h](uint64_t pa, uint32_t v) { wr32(h->mdss + uintptr_t(pa - kMdss), v); });
  dsb();
  if (bits) {
    __atomic_fetch_or(&h->sticky, bits, __ATOMIC_RELEASE);
    if (bits & flip::kVsyncIntf1) {
      IOSimpleLock *lock = __atomic_load_n(&gIntrLock, __ATOMIC_ACQUIRE);
      if (lock) IOSimpleLockLock(lock);
      const uint64_t seq = gVsyncSeq + 1;
      gVsyncSeq = seq;
      gVsyncTimeAbs = irqTs;
      if (gFlipper.vblank.onVsyncIrq()) {
        gFlipper.intrEn &= ~flip::kVsyncIntf1;
        wr32(h->mdss + uintptr_t(kMdp + kTopIntrEn - kMdss), gFlipper.intrEn);
        dsb();
      }
      PianoDpuVsyncCallback cb = gVsyncCallback;
      void *ctx = gVsyncContext;
      if (cb) cb(ctx, irqTs, seq);
      if (lock) IOSimpleLockUnlock(lock);
    }
    h->waiter.kick();
    return;
  }
  if (h->line.stray()) h->waiter.kick();   // a storm: the line is off at the GIC now, the waits poll
}

// The boot loader's table memory for the walk of a bank it translates (piano-dpu-smmu=3): pages mapped on demand, read only.
struct TablePage {
  uint64_t pa;
  IOMemoryMap *map;
};
TablePage gTablePages[16];
unsigned gTablePageCount;
uint64_t tableLoad64(uint64_t pa)
{
  if (pa & 7u) return 0;
  const uint64_t base = pa & ~0xfffull;
  uintptr_t va = 0;
  for (unsigned i = 0; i < gTablePageCount && !va; ++i)
    if (gTablePages[i].pa == base) va = uintptr_t(gTablePages[i].map->getVirtualAddress());
  if (!va && gTablePageCount < 16) {
    IOMemoryMap *map = mapIo(base, 0x1000);
    if (map) {
      gTablePages[gTablePageCount++] = {base, map};
      va = uintptr_t(map->getVirtualAddress());
    }
  }
  if (!va) return 0;
  return uint64_t(rd32(va + uintptr_t(pa & 0xfff))) | uint64_t(rd32(va + uintptr_t(pa & 0xfff) + 4)) << 32;
}

void publish(const char *what)
{
  if (!gOwner) return;
  OSString *s = OSString::withCString(what);
  if (s) {
    gOwner->setProperty("piano-dpu-b1b", s);
    s->release();
  }
}

}  // namespace

IOReturn scanoutRead(PianoDpuScanoutRequest *request, PianoDpuScanoutDiagnostics *diagnostics)
{
  if (!request || !request->read) return kIOReturnBadArgument;
  IOLock *lock = __atomic_load_n(&gLock, __ATOMIC_ACQUIRE);
  if (!lock) return kIOReturnNotFound;   // no flip engine
  if (!IOLockTryLock(lock)) {
    if (diagnostics) diagnostics->busy = PianoDpuScanoutBusy::initialLock;
    return kIOReturnBusy;
  }

  const auto target = gFlipper.current;
  const auto state = gFlipper.state;
  const auto generation = [] { return gFlipper.st.flips + gFlipper.st.reshows + gFlipper.st.toBoot; };
  const auto sample = [] {
    const auto &t = gFlipper.current;
    const auto &st = gFlipper.st;
    return PianoDpuScanoutSample{true, t.surface, t.base, t.stride, uint32_t(gFlipper.state), st.flips, st.reshows, st.toBoot};
  };
  const uint64_t before = generation();
  if (diagnostics) diagnostics->before = sample();
  const int shown = gFlipper.slots.shown;
  Cookie *cookie = nullptr;
  uint64_t offset = 0;
  if (target.surface && state == flip::State::ready && unsigned(shown) < smmu::kSlots)
    cookie = static_cast<Cookie *>(gFlipper.slots.slot[shown].cookie);
  if (cookie) {
    offset = target.base - smmu::slotIova(unsigned(shown));
    __atomic_add_fetch(&cookie->references, 1, __ATOMIC_RELAXED);
  }
  const bool boot = flip::sameTarget(target, flip::Target{}) && gFlipper.slots.pending < 0;
  IOLockUnlock(lock);
  if (!cookie && !boot) return kIOReturnNotReadable;

  IOMemoryMap *map = cookie ? cookie->alias : nullptr;
  IOMemoryMap *temporary = nullptr;
  if (cookie && !map) {
    temporary = cookie->memory->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapReadOnly);
    map = temporary;
  }
  request->error = request->read(request->context, cookie ? cookie->surface : nullptr, map, offset, target.stride);
  if (temporary) temporary->release();
  gHw.surfaceRelease(cookie);
  if (request->error) return kIOReturnSuccess;

  if (!IOLockTryLock(lock)) {
    if (diagnostics) diagnostics->busy = PianoDpuScanoutBusy::finalLock;
    return kIOReturnBusy;
  }
  const bool stable = state == gFlipper.state && before == generation() && flip::sameTarget(target, gFlipper.current);
  if (diagnostics) {
    diagnostics->after = sample();
    if (!stable) diagnostics->busy = PianoDpuScanoutBusy::changed;
  }
  IOLockUnlock(lock);
  return stable ? kIOReturnSuccess : kIOReturnBusy;
}

// The flip and slice workers share CTL_FLUSH. Hold this lock from staging through the latch.
IOLock *flipTransactionLock()
{
  IOLock *lock = __atomic_load_n(&gLock, __ATOMIC_ACQUIRE);
  if (lock) return lock;
  IOLock *fresh = IOLockAlloc();
  if (!fresh) return nullptr;
  if (__atomic_compare_exchange_n(&gLock, &lock, fresh, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return fresh;
  IOLockFree(fresh);
  return lock;
}

void flipInvalidateCleanEpochs()
{
  gFlipper.invalidateCleanEpochs();
}

uint32_t flipPendingUnderruns(bool clear)
{
  const uint32_t bits = clear ? __atomic_fetch_and(&gHw.sticky, ~flip::kUnderrunBits, __ATOMIC_ACQ_REL)
                              : __atomic_load_n(&gHw.sticky, __ATOMIC_ACQUIRE);
  return bits & flip::kUnderrunBits;
}

void flipPanelBegin()
{
  if (IOLock *lock = __atomic_load_n(&gLock, __ATOMIC_ACQUIRE)) {
    IOLockLock(lock);
    __atomic_store_n(&gPanelPaused, true, __ATOMIC_RELEASE);   // drain the current flip, then reject new ones while the panel worker runs
    gCursorYield.setPanelOnline(false);
    gHw.withIntrLock([] {
      if (gFlipper.vblank.disable() && gHw.mdss && gFlipper.state == flip::State::ready) {
        gFlipper.intrEn &= ~flip::kVsyncIntf1;
        wr32(gHw.mdss + uintptr_t(kMdp + kTopIntrEn - kMdss), gFlipper.intrEn);
        dsb();
      }
    });
    IOLockUnlock(lock);
  }
}

void flipPanelEnd(bool paused)
{
  if (IOLock *lock = __atomic_load_n(&gLock, __ATOMIC_ACQUIRE)) {
    IOLockLock(lock);
    __atomic_store_n(&gPanelPaused, paused, __ATOMIC_RELEASE);
    if (!paused) gFlipper.invalidateCleanEpochs();
    gCursorYield.setPanelOnline(!paused);
    IOLockUnlock(lock);
    gWatch.kick();
  }
}

uint32_t flipRequestCursorYieldForDp(unsigned pipesNeeded, bool cursorSwitchEnabled)
{
  bool wake = false;
  const auto st = gCursorYield.requestForDpPipes(pipesNeeded, cursorSwitchEnabled, wake);
  if (wake) gWatch.kick();
  return static_cast<uint32_t>(st);
}

void flipCommitDpSsppMask(uint32_t liveMask)
{
  bool wake = false;
  gCursorYield.commitDpSsppMask(liveMask, wake);
  if (wake) gWatch.kick();
}

void flipReleaseDpSsppMask()
{
  bool wake = false;
  gCursorYield.releaseDpSsppMask(wake);
  if (wake) gWatch.kick();
}

uint32_t flipCursorYieldReservedFetch(unsigned pipesNeeded, bool cursorSwitchEnabled, uint32_t cursorActiveBitMask)
{
  return gCursorYield.computeReservedFetch(pipesNeeded, cursorSwitchEnabled, cursorActiveBitMask);
}

void flipCursorYieldTelemetry(uint32_t *requests, uint32_t *completions, uint32_t *reclaims, uint32_t *refusals)
{
  const auto tel = gCursorYield.telemetrySnapshot();
  if (requests) *requests = tel.yieldRequests;
  if (completions) *completions = tel.yieldCompletions;
  if (reclaims) *reclaims = tel.reclaimCompletions;
  if (refusals) *refusals = tel.busyRefusals;
}

bool flipFunction(const OSSymbol *name, void *request, void *handoff, IOReturn *result)
{
  const OSSymbol *ours = __atomic_load_n(&gSymbol, __ATOMIC_ACQUIRE);
  if (!name || !ours || !name->isEqualTo(ours)) return false;
  PianoDpuFlipRequest *r = static_cast<PianoDpuFlipRequest *>(request);
  *result = kIOReturnSuccess;
  if (!r || r->size < sizeof(PianoDpuFlipRequest) || r->version != kPianoDpuFlipVersion) {
    if (r && pianoDpuFlipResultFits(r->size)) r->result = kPianoDpuFlipVersionMismatch;
    *result = kIOReturnBadArgument;
    return true;
  }
  if (!__atomic_load_n(&gServing, __ATOMIC_ACQUIRE)) {   // not serving: nothing on the panel but the boot framebuffer
    r->result = r->surface ? kPianoDpuFlipOff : kPianoDpuFlipShown;
    r->latchUs = r->workUs = 0;
    r->latched = 0;
    r->latchTimeAbs = r->latchSeq = 0;
    return true;
  }
  IOLock *lock = __atomic_load_n(&gLock, __ATOMIC_ACQUIRE);
  IOLockLock(lock);
  if (__atomic_load_n(&gPanelPaused, __ATOMIC_ACQUIRE)) {
    r->result = kPianoDpuFlipPaused;
    r->latchUs = r->workUs = 0;
    r->latched = 0;
    r->latchTimeAbs = r->latchSeq = 0;
    IOLockUnlock(lock);
    return true;
  }
  const bool before = gFlipper.watching();
  gFlipper.request(*r, reinterpret_cast<uintptr_t>(handoff) == kPianoDpuFlipProducerComplete);
  observeCursorYieldLocked();
  const bool after = gFlipper.watching();
  if (gFlipper.state != flip::State::ready) __atomic_store_n(&gServing, false, __ATOMIC_RELEASE);
  IOLockUnlock(lock);
  if (after && !before) gWatch.kick();
  return true;
}

bool cursorFunction(const OSSymbol *name, void *request, IOReturn *result)
{
  if (!name) return false;
  const OSSymbol *ours = __atomic_load_n(&gCursorSymbol, __ATOMIC_ACQUIRE);
  if (ours ? !name->isEqualTo(ours) : !name->isEqualTo(kPianoDpuCursorFunction)) return false;
  PianoDpuCursorRequest *r = static_cast<PianoDpuCursorRequest *>(request);
  *result = kIOReturnSuccess;
  if (!r || r->size < sizeof(PianoDpuCursorRequest) || r->version != kPianoDpuCursorVersion) {
    if (r && pianoDpuCursorResultFits(r->size)) r->result = kPianoDpuCursorVersionMismatch;
    *result = kIOReturnBadArgument;
    return true;
  }
  if (!__atomic_load_n(&gServing, __ATOMIC_ACQUIRE)) {
    r->result = kPianoDpuCursorOff;
    r->latchUs = 0;
    return true;
  }
  IOLock *lock = __atomic_load_n(&gLock, __ATOMIC_ACQUIRE);
  IOLockLock(lock);
  if (__atomic_load_n(&gPanelPaused, __ATOMIC_ACQUIRE)) {
    r->result = kPianoDpuCursorPaused;
    r->latchUs = 0;
    IOLockUnlock(lock);
    return true;
  }
  const bool before = gFlipper.watching();
  gFlipper.cursorRequest(*r);
  observeCursorYieldLocked();
  const bool after = gFlipper.watching();
  if (gFlipper.state != flip::State::ready) __atomic_store_n(&gServing, false, __ATOMIC_RELEASE);
  IOLockUnlock(lock);
  if (after && !before) gWatch.kick();
  return true;
}

bool vsyncFunction(const OSSymbol *name, void *request, IOReturn *result)
{
  if (!name) return false;
  const OSSymbol *ours = __atomic_load_n(&gVsyncSymbol, __ATOMIC_ACQUIRE);
  if (ours ? !name->isEqualTo(ours) : !name->isEqualTo(kPianoDpuVsyncFunction)) return false;
  PianoDpuVsyncRequest *r = static_cast<PianoDpuVsyncRequest *>(request);
  if (!r || r->size < sizeof(PianoDpuVsyncRequest) || r->version != kPianoDpuVsyncVersion) {
    *result = kIOReturnBadArgument;
    return true;
  }
  if (!ensureIntrLock()) {
    *result = kIOReturnNoMemory;
    return true;
  }
  *result = kIOReturnSuccess;
  gHw.withIntrLock([&] {
    const bool serving = __atomic_load_n(&gServing, __ATOMIC_ACQUIRE);
    const bool paused = __atomic_load_n(&gPanelPaused, __ATOMIC_ACQUIRE);
    const bool live = serving && !paused && gHw.irqLive();
    switch (r->op) {
      case kPianoDpuVsyncRegister:
        gVsyncCallback = r->callback;
        gVsyncContext = r->context;
        if (!r->callback) {
          gFlipper.vblankKeepFrames = 0;
          gFlipper.vblank.idleLeft = 0;
          if (!gFlipper.vblank.flipBusy && gFlipper.vblank.enabled && gHw.mdss && gFlipper.state == flip::State::ready) {
            gFlipper.vblank.enabled = false;
            gFlipper.intrEn &= ~flip::kVsyncIntf1;
            wr32(gHw.mdss + uintptr_t(kMdp + kTopIntrEn - kMdss), gFlipper.intrEn);
            dsb();
          }
        }
        break;
      case kPianoDpuVsyncActivity: {
        const uint32_t frames = r->idleFrames ? r->idleFrames : kPianoDpuVsyncDefaultIdleFrames;
        gFlipper.vblankKeepFrames = frames;
        if (live && gFlipper.vblank.activity(frames)) {
          wr32(gHw.mdss + uintptr_t(kMdp + flip::kTopIntrClear - kMdss), flip::kVsyncIntf1);
          gFlipper.intrEn |= flip::kVsyncIntf1;
          wr32(gHw.mdss + uintptr_t(kMdp + kTopIntrEn - kMdss), gFlipper.intrEn);
          dsb();
        }
        break;
      }
      case kPianoDpuVsyncDisable:
        gFlipper.vblankKeepFrames = 0;
        gFlipper.vblank.idleLeft = 0;
        if (!gFlipper.vblank.flipBusy && gFlipper.vblank.enabled && gHw.mdss && gFlipper.state == flip::State::ready) {
          gFlipper.vblank.enabled = false;
          gFlipper.intrEn &= ~flip::kVsyncIntf1;
          wr32(gHw.mdss + uintptr_t(kMdp + kTopIntrEn - kMdss), gFlipper.intrEn);
          dsb();
        }
        break;
      case kPianoDpuVsyncQuery:
        break;
      default:
        *result = kIOReturnBadArgument;
        return;
    }
    r->timestampAbs = gVsyncTimeAbs;
    r->seq = gVsyncSeq;
    r->irqLive = live ? 1u : 0u;
    r->active = gFlipper.vblank.enabled ? 1u : 0u;
  });
  return true;
}

bool flipStatsSnapshot(flip::Stats &stats, flip::CleanQualification &clean)
{
  IOLock *lock = __atomic_load_n(&gLock, __ATOMIC_ACQUIRE);
  if (!lock) return false;
  IOLockLock(lock);
  stats = gFlipper.st;
  if (gFlipper.cfg.cleanSkip) {
    clean.policy = gFlipper.cfg.forceFullClean ? 0 : int(gFlipper.cfg.cleanSkip);
    clean.serving = gFlipper.state == flip::State::ready;
    clean.pendingUnderruns = flipPendingUnderruns(false);
  }
  IOLockUnlock(lock);
  return true;
}

namespace {

int cleanSkipSysctl(struct sysctl_oid *oid, void *, int, struct sysctl_req *req)
{
  if (!kauth_cred_issuser(kauth_cred_get())) return EPERM;
  IOLock *lock = __atomic_load_n(&gLock, __ATOMIC_ACQUIRE);
  IOLockLock(lock);
  int value = gFlipper.cfg.forceFullClean ? 0 : int(gFlipper.cfg.cleanSkip);
  IOLockUnlock(lock);
  const int err = sysctl_handle_int(oid, &value, 0, req);
  if (err || !req->newptr) return err;
  if (value < 0 || value > 2) return EINVAL;
  IOLockLock(lock);
  if (value == 0) {
    gFlipper.cfg.forceFullClean = true;
  } else {
    gFlipper.cfg.cleanSkip = uint32_t(value);
    gFlipper.cfg.forceFullClean = false;
  }
  ++gFlipper.st.cleanPolicyWrites;
  // Restart epoch qualification even for a slot that is idle during the control.
  flipInvalidateCleanEpochs();
  IOLockUnlock(lock);
  note("clean skip policy now %d (machdep.piano_dpu_clean_skip)", value);
  return 0;
}

void registerCleanSkipSysctl()
{
  static struct sysctl_oid oid;
  oid.oid_parent = &sysctl__machdep_children;
  oid.oid_number = OID_AUTO;
  oid.oid_kind = int(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
  oid.oid_name = "piano_dpu_clean_skip";
  oid.oid_handler = cleanSkipSysctl;
  oid.oid_fmt = "I";
  oid.oid_descr = "PianoDpu WC-clean policy (0 full clean, 1 strict WC, 2 pmap-WC)";
  oid.oid_version = SYSCTL_OID_VERSION;
  sysctl_register_oid(&oid);
}

int hwCursorSysctl(struct sysctl_oid *oid, void *, int, struct sysctl_req *req)
{
  IOLock *lock = __atomic_load_n(&gLock, __ATOMIC_ACQUIRE);
  if (!lock) return ENXIO;
  IOLockLock(lock);
  int value = gFlipper.cfg.hwCursor ? 1 : 0;
  IOLockUnlock(lock);
  const int err = sysctl_handle_int(oid, &value, 0, req);
  if (err || !req->newptr) return err;
  if (!kauth_cred_issuser(kauth_cred_get())) return EPERM;
  if (value != 0 && value != 1) return EINVAL;
  IOLockLock(lock);
  gFlipper.cfg.hwCursor = value != 0;
  gFlipper.cursorHasStaged = false;
  gFlipper.cursorStaged = {};
  if (!gFlipper.cfg.hwCursor && !__atomic_load_n(&gPanelPaused, __ATOMIC_ACQUIRE))
    gFlipper.parkCursorNow();
  if (gFlipper.state != flip::State::ready)
    __atomic_store_n(&gServing, false, __ATOMIC_RELEASE);
  observeCursorYieldLocked();
  IOLockUnlock(lock);
  note("DMA4 hardware cursor now %s (machdep.piano_dpu_hwcursor=%d)", value ? "on" : "off", value);
  return 0;
}

void registerHwCursorSysctl()
{
  static bool registered = false;
  if (registered) return;
  registered = true;
  static struct sysctl_oid oid;
  oid.oid_parent = &sysctl__machdep_children;
  oid.oid_number = OID_AUTO;
  oid.oid_kind = int(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
  oid.oid_name = "piano_dpu_hwcursor";
  oid.oid_handler = hwCursorSysctl;
  oid.oid_fmt = "I";
  oid.oid_descr = "PianoDpu DMA4 hardware cursor plane (0 software fallback, 1 DMA4 overlay)";
  oid.oid_version = SYSCTL_OID_VERSION;
  sysctl_register_oid(&oid);
}

}  // namespace

void flipRun(IOService *owner, const Survey &s, const SmmuSurvey &m, uint32_t smmuLevel)
{
  using pianoirq::bootArg;
  gOwner = owner;
  flip::Config &cfg = gFlipper.cfg;
  cfg.level = bootArg("piano-dpu-flip", 1);
  if (cfg.level < 1) cfg.level = 1;
  if (cfg.level > 4) cfg.level = 4;
  gCursorYield.reset(cursor_yield::kDefaultCursorPipeIndex, true);
  cfg.dpHoldsPipe = &dpHoldsCursorPipe;
  cfg.hwCursor = bootArg("piano-dpu-hwcursor", 1) != 0;
  cfg.irq = bootArg("piano-dpu-irq", 1) != 0;
  cfg.clean = bootArg("piano-dpu-clean", 1);
  if (cfg.clean > 2) cfg.clean = 2;
  cfg.cleanSkip = flip::readCleanSkip(cfg.level, bootArg);
  cfg.flush = bootArg("piano-dpu-flush", 0);
  cfg.underrun = bootArg("piano-dpu-underrun", 1) != 0;
  cfg.latchMs = bootArg("piano-dpu-latch", 50);
  if (cfg.latchMs < 10) cfg.latchMs = 10;
  if (cfg.latchMs > 500) cfg.latchMs = 500;
  cfg.summaryS = bootArg("piano-dpu-status", 0) ? 60 : 0;
  cfg.watchS = bootArg("piano-dpu-watch", 10);
  if (cfg.watchS > 3600) cfg.watchS = 3600;
  cfg.cleanThreads = bootArg("piano-dpu-clean-threads", 1);
  if (cfg.cleanThreads < 1) cfg.cleanThreads = 1;
  if (cfg.cleanThreads > kMaxCleanThreads) cfg.cleanThreads = kMaxCleanThreads;
  if ((cfg.cleanThreads > 1 || cfg.level == 4) && !gCleanLock) gCleanLock = IOLockAlloc();   // level 4: the sysctl may raise it
  if (!gCleanLock) cfg.cleanThreads = 1;
  cfg.cadenceS = bootArg("piano-dpu-cadence", 0);
  if (cfg.cadenceS > 3600) cfg.cadenceS = 3600;
  gHw.cleanPolicy = cfg.clean;
  gHw.cleanSkip = cfg.cleanSkip;
  gHw.cleanThreads = cfg.cleanThreads;
  if (cfg.level == 4) registerCleanThreadsSysctl(&gHw.cleanThreads, &cfg.cleanThreads);
  stage(6, "B1b: zero-copy flips (docs/drivers/dpu.md section 8)");
  note("B1b: piano-dpu-flip=%u irq=%u clean=%u flush=%#x underrun=%u latch=%u ms watch=%u s smmu=%u clean-threads=%u cadence=%u s", cfg.level,
       cfg.irq, cfg.clean, cfg.flush, cfg.underrun, cfg.latchMs, cfg.watchS, smmuLevel, cfg.cleanThreads, cfg.cadenceS);
  IOMemoryMap *mdss = mapIo(kMdss, kMdp + kMdpBytes - kMdss);
  if (!mdss) {
    stage(-6, "B1b: the MDSS/DPU block does not map");
    publish("failed: no mapping");
    return;
  }
  gHw.mdss = uintptr_t(mdss->getVirtualAddress());
  // The SMMU pages: page 0, and the bank the survey found for stream 0x800 (its page is the only one ever stored to).
  bool identity = false;
  const SmmuEntry *e = nullptr;
  for (unsigned i = 0; i < m.count && !e; ++i)
    if (smrCovers(m.found[i].smr, kStreamDpu)) e = &m.found[i];
  if (cfg.level >= 3 && e && !m.error && ((e->s2cr >> 16) & 3u) == 0 && (e->s2cr & 0xffu) < m.banks) {
    IOMemoryMap *p0 = mapIo(kSmmu, 0x1000);
    gHw.bankOff = (m.pages + (e->s2cr & 0xffu)) * 4096;
    IOMemoryMap *pb = gHw.bankOff + 0x1000 <= kSmmuBytes ? mapIo(kSmmu + gHw.bankOff, 0x1000) : nullptr;
    if (!p0 || !pb) {
      stage(-6, "B1b: the SMMU's page 0 or the DPU bank's page does not map");
      publish("failed: SMMU pages");
      return;
    }
    gHw.smmu0 = uintptr_t(p0->getVirtualAddress());
    gHw.bank = uintptr_t(pb->getVirtualAddress());
    if (route(m) == Route::bankOn) {
      if (smmuLevel >= 3) {
        unsigned walks = 0;
        uint64_t bad = 0;
        identity = flip::splashIdentity(e->bank, tableLoad64, &walks, &bad);
        if (identity) note("B1b: the boot loader's tables map the boot framebuffer to itself (%u walks)", walks);
        else note("B1b: the boot loader's tables do NOT map the boot framebuffer to itself (first at iova %#llx, %u walks)", (unsigned long long)bad, walks);
      } else {
        note("B1b: the DPU's bank translates (the boot loader's tables): piano-dpu-smmu=3 walks them before it is taken over");
      }
    }
  }
  IOLock *lock = flipTransactionLock();
  const OSSymbol *symbol = OSSymbol::withCStringNoCopy(kPianoDpuFlipFunction);
  const OSSymbol *cursorSym = OSSymbol::withCStringNoCopy(kPianoDpuCursorFunction);
  const OSSymbol *vsyncSym = OSSymbol::withCStringNoCopy(kPianoDpuVsyncFunction);
  if (!lock || !ensureIntrLock() || !symbol || !cursorSym || !vsyncSym) {
    stage(-6, "B1b: no lock");
    publish("failed: no lock");
    return;
  }
  __atomic_store_n(&gSymbol, symbol, __ATOMIC_RELEASE);
  __atomic_store_n(&gCursorSymbol, cursorSym, __ATOMIC_RELEASE);
  __atomic_store_n(&gVsyncSymbol, vsyncSym, __ATOMIC_RELEASE);
  if (cfg.cleanSkip) {
    registerCleanSkipSysctl();
    note("piano-dpu-clean-skip=%u: %s policy; machdep.piano_dpu_clean_skip selects 0=full, 1=strict-wc, 2=pmap-wc",
         cfg.cleanSkip, cfg.cleanSkip >= 2 ? "pmap-WC" : "strict WC");
  }
  if (cfg.level == 4) registerHwCursorSysctl();
  gFlipper.pages = static_cast<uint64_t *>(IOMalloc(smmu::kSlotPages * sizeof(uint64_t)));   // kept for the boot
  stage(7, cfg.level == 1 ? "B1b step 1: the boot framebuffer's addresses flushed again"
           : cfg.level == 2 ? "B1b step 2: the boot framebuffer shifted by 64 rows and back"
           : cfg.level == 3 ? "B1b step 3: the DPU's SMMU bank in place and a test pattern"
                            : "B1b step 4: the DPU's SMMU bank in place and flips for NativeGopDisplay");
  IOLockLock(lock);
  const bool ok = gFlipper.ladder(s, m, identity);
  const bool ready = gFlipper.state == flip::State::ready;
  if (ready && gFlipper.pages && gFlipper.path.cursorStage >= 0) {
    uint64_t *l3Cpu = nullptr;
    uint64_t l3Pa = 0;
    uint8_t *slotCpu[smmu::kCursorSlots] = {};
    const char *why = nullptr;
    if (gHw.allocCursorArena(&l3Cpu, &l3Pa, slotCpu, gFlipper.pages, &why))
      gFlipper.enableCursorArena(l3Cpu, l3Pa, slotCpu[0], gFlipper.pages,
                                 slotCpu[1], gFlipper.pages + smmu::kCursorSlotPages);
    else
      note("hwcursor: kernel buffer allocation skipped (%s); software cursor remains available", why ? why : "?");
  }
  if (ready) observeCursorYieldLocked();
  else gCursorYield.setPanelOnline(false);
  IOLockUnlock(lock);
  note("B1b: %llu DPU stores, %llu SMMU stores (all to bank page %#x), %llu refused stores", (unsigned long long)gHw.stores,
       (unsigned long long)gHw.smmuStores, gHw.bankOff, (unsigned long long)gHw.refusedStores);
  char what[160];
  snprintf(what, sizeof what, "step %u %s%s%s", cfg.level, ok ? (ready ? "serving" : "passed") : "failed", gFlipper.failure ? ": " : "",
           gFlipper.failure ? gFlipper.failure : "");
  publish(what);
  if (!ok) {
    stage(-7, "B1b: a step failed (the lines above say which); the boot framebuffer stays");
    return;
  }
  stage(8, ready ? "B1b: serving" : "B1b: done");
  if (!ready) return;
  __atomic_store_n(&gServing, true, __ATOMIC_RELEASE);
  // The watch: every piano-dpu-watch s while a surface is on the panel, else asleep until one is (an idle desktop on the boot
  // framebuffer wakes nothing here).
  for (;;) {
    const uint32_t seen = gWatch.now();   // before the look: a surface shown after it wakes the wait below
    IOLockLock(lock);
    const bool paused = __atomic_load_n(&gPanelPaused, __ATOMIC_ACQUIRE);
    if (!paused && gCursorYield.flipNeedsCursorParkCommit() && gFlipper.hwCursorActive())
      gFlipper.parkCursorNow();
    observeCursorYieldLocked();
    if (!paused) gFlipper.watch();
    const bool watching = !paused && gFlipper.watching();
    const bool failed = gFlipper.state == flip::State::failed;
    if (failed) __atomic_store_n(&gServing, false, __ATOMIC_RELEASE);
    IOLockUnlock(lock);
    if (failed) {
      IOLockLock(lock);
      gFlipper.summary(true);
      IOLockUnlock(lock);
      snprintf(what, sizeof what, "off for the boot: %s", gFlipper.failure ? gFlipper.failure : "?");
      publish(what);
      stage(-8, "B1b: off for the boot (copies); the revert lines above say why");
      return;
    }
    gWatch.wait(seen, watching ? cfg.watchS * 1000 : 3600u * 1000);
  }
}

}  // namespace pianodpu
