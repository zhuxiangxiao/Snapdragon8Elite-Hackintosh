// SPDX-License-Identifier: BSD-2-Clause-Patent
// Origin: https://github.com/lenzhang/UniXNU-xiaomipad8pro commit 3365412ecd7bfe63fd7a7c83e309a25c8bec6119
// PianoVideo: SM8750's video core (SM8750 Iris, VPU 3.5: H.264/HEVC/VP9 decode, H.264/HEVC encode) for macOS 27, native at EL1.
// Design, the ladder (power, firmware via PAS, HFI, one H.264 frame, VideoToolbox through the VM-era paravirtual decoder, HEVC/VP9,
// encode) and the test plan: docs/drivers/video.md. Facts and their sources: VideoHw.h.
//   piano-video=1  a read-only survey, logged as "PianoVideo: ..." lines: GCC's four video branches; VIDEO_CC (only with GCC's
//                  video AHB on): PLL0, the core clock's RCG and dividers (the rate and the OPP it matches), both GDSCs, every
//                  branch; the core's controller registers (version, CTRL_INIT/CTRL_STATUS, the queue table and UC region words,
//                  the interrupt, LPI and power-status words) only with the controller GDSC powered and its clocks on, the codec's
//                  idle words only with the codec domain on too; the apps SMMU's entries for streams 0x1940..0x194f, the free
//                  stream-match groups and the banks in use. Nothing is written: every MMIO access is a load (VideoSurvey.h has no
//                  store), and the two registers whose access acts (A2HSOFTINTCLR, IC_SOFTINT) are never loaded.
//   piano-video=2  V1: the survey, then the core powered on and off at its lowest operating point (VideoPower.h, VideoRpmh.h):
//                  MXC/MMCX and BCM MM1 by RPMh under PianoA830's DRV-2 lock, GCC's video branches, VIDEO_CC's PLL0 at 720 MHz,
//                  the controller then the codec GDSC and clocks at 240 MHz, the readout with the gate open, off in Linux's order;
//                  piano-video-cycles=N times (default 1; the test plan's 20), piano-video-hold-ms=MS powered (default 50)
//   piano-video=3  V2: + the firmware (VideoFirmware.h): vpu35_4v.mbn read from the mounted project image via kernel VFS
//                  (/Library/Firmware/PianoVideo/vpu35_4v.mbn, checked against the pinned size and SHA-256), PAS 9
//                  init_image / mem_setup / segments / auth_and_reset and MP_VIDEO_VAR under one hold of the kernel-wide
//                  secure-call lock (drivers/include/PianoScmLock.h), then PAS shutdown before the power-off
//   piano-video=4  V3: + the streams' own SMMU bank and the UC region (VideoSmmu.h), the boot words and the HFI handshake
//                  (VideoHfi.h: SYS_INIT, IMAGE_VERSION, the version string), the collapse piano-video-idle-ms (1500) after the
//                  last activity with the firmware kept, piano-video-resumes=N collapse/resume cycles, piano-video-unload=1 to end
//                  with PAS shutdown and the bank released
// Levels 2-4 write registers only through VideoBringup.h (each (address, value) pair logged the first time it is written; every
// wait bounded; any failure powers everything down). Other arguments: piano-video-cc=0 (skip VIDEO_CC and the core in the survey:
// the fallback if a load there stalls; default 1), piano-video-smmu=N (0 skip the SMMU survey, 1 its global pages only, 2 (default)
// also the matching banks' registers), piano-video-carveout=1 (also load the first 32 bytes of the firmware carveout 0x9c300000,
// memory XNU does not own; default 0), piano-video-delay=S (wait S s first, default 0), piano-video-repeat=S with
// piano-video-samples=N (read the clock words again every S s, N times, default 3), piano-video-stop=STEP (levels 2-4: power
// everything down after that step), piano-video-mmcx-floor=VLVL (default 0x140: MMCX is never voted or lowered below the boot
// display's NOM_L1). Without piano-video the driver declines in probe() and maps nothing.
#include <IOKit/IOService.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOSubMemoryDescriptor.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <libkern/libkern.h>
#include <libkern/crypto/sha2.h>
#include <kern/thread.h>
#include <kern/sched_prim.h>
#include <kern/clock.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <PianoFirmware.h>
#include "PianoVideoFirmwarePins.h"
#include <stdarg.h>
#define PIANO_SCM_LOCK_KERNEL 1
#include <PianoPowerContract.h>
#include <PianoScmLock.h>
#include "PianoSmmuLock.h"
extern "C" {
#include "Sm8750Scm.h"
// PianoA830's DRV-2 owner word (drivers/PianoA830/adreno830/platform/sm8750/Sm8750Rpmh.h, "DRV-2 lock"): one 32-bit word, 0 =
// free, else the holder's tag. PianoA830 is listed before PianoVideo in configs/k27-native-kexts.txt and named as a library in
// PianoVideo.json, so the KC linker resolves it (and sm8750_scm_owner, PianoScmLock.h) to A830's single copy.
extern volatile uint32_t sm8750_rpmh_drv2_owner;
// The shared multimedia votes (drivers/include/Sm8750MmVotes.h): MXC, MMCX and MM1 reference-counted with Sm8750Camera; the words are
// PianoA830's too (board/PianoA830.cpp).
extern volatile uint32_t piano_mm_votes_owner;
extern volatile uint32_t piano_mm_votes[32];
extern volatile uint32_t sm8750_apps_smmu_owner;
// Post-mortem breadcrumb (also in the console log): the last stage reached, negative when it failed there.
volatile int32_t piano_video_stage = 0;
}
#include "VideoBringup.h"
#include "VideoEncSession.h"
#include "VideoNativeState.h"
#include "vt/PianoVideoNative.h"
#include "vt/PianoVideoVTContract.h"

extern "C" boolean_t pmap_valid_address(uint64_t);
extern "C" boolean_t pmap_valid_page(uint32_t);
extern "C" unsigned long gPhysBase, gPhysSize;
// Resolve ArmCpu SPI exports as direct kernel imports (same pattern as PianoA830 irq-platform.patch).
extern "C" IOReturn armcpu_spi_attach(uint32_t intid, bool edge, void (*handler)(void *), void *context,
                                      uint32_t *readback, uint64_t *router);
extern "C" IOReturn armcpu_spi_mask(uint32_t intid, bool masked);
inline IOReturn armcpu_spi_set_enabled(uint32_t intid, bool enabled) { return armcpu_spi_mask(intid, !enabled); }

namespace pianovideo {
bool managedPage(uint64_t pa) { return pmap_valid_address(pa) && pmap_valid_page(uint32_t(pa >> 12)); }
uint64_t dramEnd() { return gPhysBase + gPhysSize; }
}
using namespace pianovideo;

namespace {

struct Args {
  uint32_t level, cc, smmu, carveout, delay, repeat, samples;
  uint32_t cycles, holdMs, idleMs, resumes, unload, stop, mmcxFloor;
};
Args gArgs;
extern "C" int piano_video_vt_attach(void);

uint32_t bootArg(const char *name, uint32_t fallback)
{
  uint32_t v = fallback;
  if (!PE_parse_boot_argn(name, &v, sizeof v)) v = fallback;
  return v;
}
uint32_t clampArg(const char *name, uint32_t fallback, uint32_t most)
{
  const uint32_t v = bootArg(name, fallback);
  return v > most ? most : v;
}

void readArgs()
{
  gArgs.level = bootArg("piano-video", 0);
  gArgs.cc = bootArg("piano-video-cc", 1) ? 1 : 0;
  gArgs.smmu = clampArg("piano-video-smmu", 2, 2);
  gArgs.carveout = bootArg("piano-video-carveout", 0) ? 1 : 0;
  gArgs.delay = clampArg("piano-video-delay", 0, 600);
  gArgs.repeat = clampArg("piano-video-repeat", 0, 3600);
  gArgs.samples = clampArg("piano-video-samples", 3, 100);
  gArgs.cycles = clampArg("piano-video-cycles", 1, 1000);
  if (!gArgs.cycles) gArgs.cycles = 1;
  gArgs.holdMs = clampArg("piano-video-hold-ms", 50, 60000);
  gArgs.idleMs = clampArg("piano-video-idle-ms", kIdleCollapseMs, 600000);
  gArgs.resumes = clampArg("piano-video-resumes", gArgs.level == 4 ? 10 : 0, 1000);
  gArgs.unload = bootArg("piano-video-unload", gArgs.level == 4 ? 1 : 0) ? 1 : 0;
  gArgs.stop = clampArg("piano-video-stop", 0, kStepDone);
  const uint32_t requestedFloor = clampArg("piano-video-mmcx-floor", kMmcxDisplayFloor, 0x1000);
  // Until a native display voter exists, V1 must not lower the boot framebuffer's MMCX rail.
  gArgs.mmcxFloor = requestedFloor < kMmcxDisplayFloor ? kMmcxDisplayFloor : requestedFloor;
}

void note(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
__attribute__((noinline)) void vnote(const char *fmt, va_list ap)
{
  char line[480];
  vsnprintf(line, sizeof line, fmt, ap);
  IOLog("PianoVideo: %s\n", line);
}
__attribute__((noinline)) void note(const char *fmt, ...)
{
  va_list ap;
  va_start(ap, fmt);
  vnote(fmt, ap);
  va_end(ap);
}

void stage(int32_t value, const char *what)
{
  piano_video_stage = value;
  note("%s %d: %s", value < 0 ? "FAILED at stage" : "stage", value < 0 ? -value : value, what);
}

// Explicit ldr/str, as PianoDpu, PianoAudio and PianoWifi do: every store comes from a general register, never wzr (Qualcomm's
// trapped SMMU registers need that). Level 1 calls only load(); store() is reached only from VideoBringup.h (levels 2-4).
inline uint32_t rd32(uintptr_t a)
{
  uint32_t v;
  __asm__ volatile("ldr %w0, [%1]" : "=r"(v) : "r"(a) : "memory");
  return v;
}
inline void wr32(uintptr_t a, uint32_t v) { __asm__ volatile("str %w0, [%1]" ::"r"(v), "r"(a) : "memory"); }
inline void dsb() { __asm__ volatile("dsb sy" ::: "memory"); }

uint64_t nowUs()
{
  uint64_t ns = 0;
  absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
  return ns / 1000;
}

// ------------------------------------------------------------------------------------------------ MMIO pages, mapped on demand
// PianoDpu's scheme: a page is mapped (device memory, uncached) the first time one of its words is accessed. The survey touches at
// most 20 pages; levels 2-4 add VIDEO_CC's 0x9000 page, the core's AON page, DRV-2's two TCS pages and, while V3's plan looks for a
// free bank from the top, one page per bank it reads (a page that cannot be mapped reads as all ones: "in use", never taken).
struct Page {
  uint64_t pa;
  IOMemoryMap *map;
  uintptr_t va;
};
constexpr unsigned kMaxPages = 160;
Page gPages[kMaxPages];
unsigned gPageCount, gMapFailures;
uint64_t gLoads, gStores;

uintptr_t pageVa(uint64_t pa)
{
  const uint64_t base = pa & ~0xfffull;
  for (unsigned i = 0; i < gPageCount; ++i)
    if (gPages[i].pa == base) return gPages[i].va;
  if (gPageCount == kMaxPages) return 0;
  IODeviceMemory *m = IODeviceMemory::withRange(base, 0x1000);
  IOMemoryMap *map = m ? m->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
  if (m) m->release();
  if (!map) return 0;
  gPages[gPageCount] = {base, map, uintptr_t(map->getVirtualAddress())};
  return gPages[gPageCount++].va;
}

uint32_t load(uint64_t pa)
{
  const uintptr_t va = pageVa(pa);
  if (!va) {
    ++gMapFailures;
    return 0xffffffffu;
  }
  ++gLoads;
  return rd32(va + uintptr_t(pa & 0xfff));
}

void store(uint64_t pa, uint32_t v)
{
  const uintptr_t va = pageVa(pa);
  if (!va) {
    ++gMapFailures;
    return;
  }
  ++gStores;
  wr32(va + uintptr_t(pa & 0xfff), v);
  dsb();
}

void unmapAll()
{
  for (unsigned i = 0; i < gPageCount; ++i) gPages[i].map->release();
  gPageCount = 0;
}

const char *onOff(uint32_t cbcr) { return branchOn(cbcr) ? "on" : "off"; }

// ------------------------------------------------------------------------------------------------------------- the report
void reportGcc(const Clocks &c)
{
  note("gcc: video ahb %08x (%s) xo %08x (%s) axi0 %08x (%s) axi1 %08x (%s)", c.gccAhb, onOff(c.gccAhb), c.gccXo, onOff(c.gccXo),
       c.gccAxi0, onOff(c.gccAxi0), c.gccAxi1, onOff(c.gccAxi1));
}

void reportVideoCc(const Clocks &c)
{
  const uint64_t pll = pllHz(c.pllL, c.pllAlpha), src = mvs0SourceHz(c), core = mvs0Hz(c);
  const Rcg m = rcg(c.mvs0RcgCmd, c.mvs0RcgCfg), a = rcg(c.ahbRcgCmd, c.ahbRcgCfg);
  const int opp = oppIndex(core);
  char oppText[32];
  if (opp >= 0) snprintf(oppText, sizeof oppText, "OPP %u MHz", kOppMHz[opp]);
  else snprintf(oppText, sizeof oppText, "no OPP");
  note("videocc: pll0 mode %08x (%s, %s) opmode %08x state %08x L %u alpha %04x -> %llu MHz%s; mvs0 rcg cmd %08x cfg %08x (root %s, "
       "source %s, divider %u.%u) div %08x -> source %llu MHz, mvs0 %llu MHz (%s); mvs0c div2 %08x; ahb rcg cmd %08x cfg %08x "
       "(root %s, source %u)",
       c.pllMode, pllLocked(c.pllMode) ? "locked" : "not locked", pllRunning(c) ? "running" : "not running", c.pllOpmode, c.pllState,
       c.pllL & 0xffffu, c.pllAlpha & 0xffffu, (unsigned long long)(pll / 1000000),
       (c.pllL & 0xffffu) == kPllConfigL && (c.pllAlpha & 0xffffu) == kPllConfigAlpha ? " (Linux's configuration)" : "",
       c.mvs0RcgCmd, c.mvs0RcgCfg, m.rootOff ? "off" : "on", m.source == 0 ? "xo" : m.source == 1 ? "pll0" : "other",
       m.halfDivider / 2, m.halfDivider & 1u ? 5 : 0, c.mvs0Div, (unsigned long long)(src / 1000000),
       (unsigned long long)(core / 1000000), oppText, c.mvs0cDiv2, c.ahbRcgCmd, c.ahbRcgCfg, a.rootOff ? "off" : "on", a.source);
  note("videocc: gdsc mvs0c %08x (%s) cfg %08x, mvs0 %08x (%s) cfg %08x; branches mvs0c %08x (%s) mvs0c-freerun %08x (%s) mvs0 %08x "
       "(%s) mvs0-freerun %08x (%s, mem %08x) ahb %08x (%s) xo %08x (%s) sleep %08x (%s) shift %08x/%08x",
       c.mvs0cGdsc, gdscState(c.mvs0cGdsc), c.mvs0cGdscCfg, c.mvs0Gdsc, gdscState(c.mvs0Gdsc), c.mvs0GdscCfg, c.mvs0c, onOff(c.mvs0c),
       c.mvs0cFreerun, onOff(c.mvs0cFreerun), c.mvs0, onOff(c.mvs0), c.mvs0Freerun, onOff(c.mvs0Freerun), c.mvs0FreerunMem, c.ahb,
       onOff(c.ahb), c.xo, onOff(c.xo), c.sleep, onOff(c.sleep), c.mvs0cShift, c.mvs0Shift);
}

void reportCore(const Clocks &c, const Core &r)
{
  if (!r.controllerRead) {
    note("core: not read (%s)", c.why);
    return;
  }
  const uint32_t v = r.hwVersion;
  note("core: wrapper version %08x (%u.%u.%u; venus v6 layout, inferred); ctrl init %08x status %08x (init %s, error %u, pc-ready %u, "
       "idle %u); queue table info %08x addr %08x; sfr %08x; uc region %08x + %08x; scia arg3 %08x h2x-int-en %08x x2rpmh %08x "
       "bridge-reset %08x",
       v, (v >> 28) & 7u, (v >> 16) & 0xfffu, v & 0xffffu, r.ctrlInit, r.ctrlStatus, (r.ctrlStatus & 1u) ? "done" : "not done",
       ctrlError(r.ctrlStatus), (r.ctrlStatus >> 8) & 1u, (r.ctrlStatus >> 30) & 1u, r.qtblInfo, r.qtblAddr, r.sfrAddr, r.ucAddr,
       r.ucSize, r.sciaArg3, r.h2xIntEn, r.x2rpmh, r.bridgeReset);
  note("core: wrapper intr status %08x mask %08x; lpi debug %08x/%08x cpu-noc %08x/%08x; spare0 %08x; power status %08x (codec %s) "
       "clock config %08x; tz cpu status %08x (%s) axi-clock %08x fifo-reset %08x; aon lpi %08x/%08x sw-reset %08x clk %08x spare "
       "%08x video-ctl lpi %08x/%08x",
       r.intrStatus, r.intrMask, r.dbgLpiCtl, r.dbgLpiStatus, r.cpuNocLpiCtl, r.cpuNocLpiStatus, r.spare0, r.powerStatus,
       (r.powerStatus >> 1) & 1u ? "powered" : "collapsed", r.clockConfig, r.tzCpuStatus, (r.tzCpuStatus & 1u) ? "WFI" : "running",
       r.tzAxiClock, r.tzFifoReset, r.aonLpiCtl, r.aonLpiStatus, r.aonSwReset, r.aonClkCtl, r.aonSpare, r.aonVideoLpiCtl,
       r.aonVideoLpiStatus);
  if (r.codecRead)
    note("codec: idle status %08x %08x %08x %08x (bit 22: idle)", r.idle[0], r.idle[1], r.idle[2], r.idle[3]);
  else
    note("codec: not read (the codec domain MVS0 is off or unclocked)");
}

void reportSmmu(const SmmuSurvey &m)
{
  note("SMMU scr0 %08x idr0 %08x idr1 %08x: %u stream-match groups (%u free), %u banks (%u in use by valid groups), %u pages, "
       "coherent table walks %s%s%s",
       m.scr0, m.idr0, m.idr1, m.groups, m.freeGroups, m.banks, m.banksReferenced, m.pages, coherentWalks(m) ? "yes" : "no",
       m.error ? ": " : "", m.error ? m.error : "");
  if (m.error) return;
  if (!m.count) note("SMMU streams 0x1940-0x194f: no stream-match entry");
  for (unsigned i = 0; i < m.count; ++i) {
    const SmmuEntry &e = m.found[i];
    note("SMMU group %u smr %08x (id %#x mask %#x) s2cr %08x (%s, bank %u) cbar %08x (%s) cba2r %08x", e.group, e.smr, e.smr & 0x7fffu,
         (e.smr >> 16) & 0x7fffu, e.s2cr, s2crType(e.s2cr), e.s2cr & 0xffu, e.bank.cbar, cbarType(e.bank.cbar), e.bank.cba2r);
    if (!e.bank.read) continue;
    const SmmuBank &b = e.bank;
    note("SMMU bank %u: sctlr %08x (translation %s) tcr %08x tcr2 %08x ttbr0 %08x%08x mair0 %08x fsr %08x", e.s2cr & 0xffu, b.sctlr,
         (b.sctlr & 1u) ? "on" : "off", b.tcr, b.tcr2, b.ttbr0hi, b.ttbr0lo, b.mair0, b.fsr);
  }
  if (m.more) note("SMMU: %u more matching groups not listed", m.more);
  note("SMMU route: %s", routeVerdict(m));
}

void summarize(const Clocks &c, const Core &r, const SmmuSurvey &m, char *out, size_t size)
{
  const CoreState s = coreState(c, r);
  const uint64_t core = c.ccRead ? mvs0Hz(c) : 0;
  snprintf(out, size, "gcc ahb %s axi0 %s axi1 %s; %s; mvs0c %s mvs0 %s; pll0 %s %llu MHz; core %s; smmu 0x1940 %s 0x1947 %s free %u",
           onOff(c.gccAhb), onOff(c.gccAxi0), onOff(c.gccAxi1), c.ccRead ? "videocc read" : "videocc not read",
           c.ccRead ? (gdscOn(c.mvs0cGdsc) ? "on" : "off") : "?", c.ccRead ? (gdscOn(c.mvs0Gdsc) ? "on" : "off") : "?",
           c.ccRead ? (pllRunning(c) ? "running" : "off") : "?", (unsigned long long)(core / 1000000), coreStateName(s),
           streamWord(m, kStreamFirst), streamWord(m, kStreamSecond), m.freeGroups);
}

// ------------------------------------------------------------------------------------------------------ the secure world (V2, V3)
// Sm8750Scm (MIT, a copy of PianoPower's): its own request mutex, and the kernel-wide secure-call lock around every yielding request
// (after the mutex: lock order SCM mutex -> hold mutex, docs/scm-lock.md) and once around the PAS sequence (scmHold).
Sm8750Scm gScm;
IOLock *gScmLock;
bool gScmReady;
uint64_t scmNowUs(void *) { return nowUs(); }
void scmSleepUs(void *, uint32_t us)
{
  if (us >= 1000) IOSleep(us / 1000);
  else IODelay(us);
}
PIANO_SCM_KERNEL_LOCK(gScmShared, PianoScmTagVideo, "PianoVideo");
void scmLock(void *)
{
  IOLockLock(gScmLock);
  piano_scm_kernel_take(&gScmShared);
}
void scmUnlock(void *)
{
  piano_scm_kernel_give(&gScmShared);
  IOLockUnlock(gScmLock);
}
const Sm8750ScmOps gScmOps = {nullptr, Sm8750ScmSmcInstruction, scmNowUs, scmSleepUs, scmLock, scmUnlock, nullptr, nullptr};
bool scmReady()
{
  if (gScmReady) return true;
  if (!gScmLock && !(gScmLock = IOLockAlloc())) return false;
  Sm8750ScmInit(&gScm, &gScmOps);
  gScm.budget_us = 30u * 1000u * 1000u;   // as PianoPower: an image's authentication can take longer than the default second
  gScmReady = true;
  return true;
}
// One secure call with a line before it (and a moment for the console) and one after: a call that does not return leaves the first
// line last in the log. Ok means x0 == 0 and, for the calls that return a result, x1[31:0] == 0.
template <typename F>
int secure(const char *what, bool result, F call)
{
  if (!scmReady()) return -1;
  note("smc: %s: calling", what);
  IOSleep(20);
  Sm8750SmcResult r = {};
  const uint64_t t0 = nowUs();
  const Sm8750ScmStatus status = call(&r);
  const bool ok = status == Sm8750ScmOk && (!result || uint32_t(r.x1) == 0);
  note("smc: %s: %s (status %d, x0 %lld, x1 %#llx, %u SMCs: %u interrupted, %u wait-queue, %u busy; %llu us)", what, ok ? "ok" : "FAILED",
       int(status), (long long)r.x0, (unsigned long long)r.x1, r.calls, r.interrupted, r.waitq, r.busy,
       (unsigned long long)(nowUs() - t0));
  return ok ? 0 : 1;
}

// ------------------------------------------------------------------------------------------------------------ cache maintenance
void cleanToPoc(const void *start, uint64_t length)
{
  uint64_t ctr;
  __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
  const uintptr_t line = uintptr_t(4) << ((ctr >> 16) & 15);
  for (uintptr_t a = uintptr_t(start) & ~(line - 1); a < uintptr_t(start) + length; a += line) __asm__ volatile("dc civac, %0" ::"r"(a) : "memory");
  dsb();
}

// ------------------------------------------------------------------------------------------------------------- the kernel's Hw
struct KernelHw {
  // MMIO, time, the log
  uint32_t rd(uint64_t pa) { return load(pa); }
  void wr(uint64_t pa, uint32_t v) { store(pa, v); }
  void delayUs(uint32_t us) { IODelay(us); }
  void sleepMs(uint32_t ms) { IOSleep(ms); }
  uint64_t nowUs() { return ::nowUs(); }
  void note(const char *fmt, ...) __attribute__((format(printf, 2, 3)))
  {
    va_list ap;
    va_start(ap, fmt);
    vnote(fmt, ap);
    va_end(ap);
  }
  void stage(int n, const char *what) { ::stage(n, what); }
  void barrier() { dsb(); }
  void cleanToPoc(const void *p, uint64_t bytes) { ::cleanToPoc(p, bytes); }

  // PianoA830's DRV-2 owner word: compare-exchange 0 for our tag, 10 us between tries, at most 2 s (its documented protocol).
  bool drv2Take(uint32_t *waits)
  {
    const uint32_t held = __atomic_load_n(&sm8750_rpmh_drv2_owner, __ATOMIC_ACQUIRE);
    if (held) ::note("rsc: the DRV-2 lock is held by %#x; waiting (at most 2 s)", held);
    for (uint32_t n = 0;; ++n) {
      uint32_t expected = 0;
      if (__atomic_compare_exchange_n(&sm8750_rpmh_drv2_owner, &expected, kDrv2Tag, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
        *waits = n;
        if (n) ::note("rsc: DRV-2 lock taken after %u waits of 10 us", n);
        return true;
      }
      if (n >= 200000) {
        *waits = n;
        ::note("rsc: the DRV-2 lock stayed held by %#x for 2 s: nothing voted", __atomic_load_n(&sm8750_rpmh_drv2_owner, __ATOMIC_ACQUIRE));
        return false;
      }
      IODelay(10);
    }
  }
  void drv2Give()
  {
    uint32_t expected = kDrv2Tag;
    __atomic_compare_exchange_n(&sm8750_rpmh_drv2_owner, &expected, 0u, false, __ATOMIC_RELEASE, __ATOMIC_RELAXED);
  }
  volatile uint32_t *mmWords() { return piano_mm_votes; }
  volatile uint32_t *mmLock() { return &piano_mm_votes_owner; }

  // The AOP command database: copied once with aligned loads (no-map reserved memory, a device mapping).
  uint8_t *db = nullptr;
  const uint8_t *cmdDb(uint32_t *bytes)
  {
    *bytes = uint32_t(kCmdDbBytes);
    if (db) return db;
    uint8_t *copy = static_cast<uint8_t *>(IOMallocData(kCmdDbBytes));
    IODeviceMemory *m = copy ? IODeviceMemory::withRange(kCmdDb, kCmdDbBytes) : nullptr;
    IOMemoryMap *map = m ? m->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    if (m) m->release();
    if (!map) {
      if (copy) IOFreeData(copy, kCmdDbBytes);
      ::note("cmd-db: %#llx does not map", (unsigned long long)kCmdDb);
      return nullptr;
    }
    const uintptr_t va = uintptr_t(map->getVirtualAddress());
    for (uint32_t i = 0; i < kCmdDbBytes; i += 4) {
      const uint32_t w = rd32(va + i);
      memcpy(copy + i, &w, 4);
    }
    map->release();
    db = copy;
    return db;
  }

  // Read the bundled firmware from the mounted project image via kernel VFS (same pattern as ErhaiTouch Nt36536.cpp).
  // In level 6 (VideoToolbox) the project image is mounted before launchd starts; bring-up levels 3-5 run on an early
  // kernel thread and wait up to 60 s for the mount.
  PianoFirmware fw = {};
  __attribute__((noinline)) int fwRead(const uint8_t **bytes, uint64_t *size)
  {
    piano_fw_release(&fw);
    const int rc = piano_fw_load(&piano_fw_pianovideo_vpu35_4v_pin, piano_fw_pianovideo_vpu35_4v, piano_fw_pianovideo_vpu35_4v_size, 60,
                                 &fw);
    if (rc)
      ::note("firmware: %s/%s: %s (%s)", PIANO_FW_DIR, kFirmwarePinPath, piano_fw_error(rc), fw.trail[0] ? fw.trail : "no source tried");
    else
      ::note("firmware: %s/%s: ok from %s (%s)", PIANO_FW_DIR, kFirmwarePinPath, piano_fw_source(fw.source), fw.trail);
    *bytes = rc ? nullptr : fw.data;
    *size = rc ? 0 : fw.size;
    return rc;
  }
  void fwRelease() { piano_fw_release(&fw); }
  void sha256(const uint8_t *p, uint64_t n, uint8_t out[32])
  {
    SHA256_CTX c;
    SHA256_Init(&c);
    SHA256_Update(&c, p, size_t(n));
    SHA256_Final(out, &c);
  }
  IOBufferMemoryDescriptor *meta = nullptr;
  uint8_t *fwMetadata(uint64_t bytes, uint64_t *phys)
  {
    fwMetadataFree();
    meta = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task, IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryPhysicallyContiguous),
                                                            bytes, 0x0000000ffffff000ull);
    if (!meta || meta->prepare() != kIOReturnSuccess) {
      if (meta) meta->release();
      meta = nullptr;
      return nullptr;
    }
    *phys = meta->getPhysicalSegment(0, nullptr, kIOMemoryMapperNone);
    ::note("firmware: metadata %llu bytes at %#llx", (unsigned long long)bytes, (unsigned long long)*phys);
    return static_cast<uint8_t *>(meta->getBytesNoCopy());
  }
  void fwMetadataFree()
  {
    if (!meta) return;
    meta->complete();
    meta->release();
    meta = nullptr;
  }
  IOMemoryMap *carveMap = nullptr;
  volatile uint8_t *carveoutMap(uint64_t pa, uint64_t bytes)
  {
    IODeviceMemory *m = IODeviceMemory::withRange(pa, bytes);
    carveMap = m ? m->map(kIOMapAnywhere | kIOMapWriteCombineCache) : nullptr;
    if (m) m->release();
    return carveMap ? reinterpret_cast<volatile uint8_t *>(carveMap->getVirtualAddress()) : nullptr;
  }
  void carveoutUnmap()
  {
    if (carveMap) carveMap->release();
    carveMap = nullptr;
  }

  // The secure calls (each logged before and after).
  void scmHold(bool take)
  {
    if (take) {
      const int result = piano_scm_kernel_take(&gScmShared);
      if (result == PianoScmLockTakenOver)
        ::note("secure-call lock: TAKEN OVER before the PAS 9 sequence (the previous holder exceeded its bound)");
    } else {
      piano_scm_kernel_give(&gScmShared);
    }
  }
  int scmPasInit(uint64_t metaPhys)
  {
    return secure("PAS init_image(9)", true, [&](Sm8750SmcResult *r) { return Sm8750ScmPasInitImage(&gScm, kPasId, metaPhys, r); });
  }
  int scmPasMemSetup(uint64_t pa, uint64_t bytes)
  {
    return secure("PAS mem_setup(9)", true, [&](Sm8750SmcResult *r) { return Sm8750ScmPasMemSetup(&gScm, kPasId, pa, bytes, r); });
  }
  int scmPasAuth()
  {
    return secure("PAS auth_and_reset(9)", true, [&](Sm8750SmcResult *r) { return Sm8750ScmPasAuthAndReset(&gScm, kPasId, r); });
  }
  int scmMpVideoVar(uint32_t a, uint32_t b, uint32_t c, uint32_t d)
  {
    const uint64_t args[4] = {a, b, c, d};
    return secure("MP_VIDEO_VAR (0x42000c08)", true, [&](Sm8750SmcResult *r) {
      return Sm8750ScmCall(&gScm, kScmMpVideoVar, SM8750_SCM_ARGS(kScmMpVideoVarArgs, 0, 0, 0, 0), args, r);
    });
  }
  int scmPasShutdown()
  {
    const uint64_t args[4] = {kPasId, 0, 0, 0};
    return secure("PAS shutdown(9)", true, [&](Sm8750SmcResult *r) {
      return Sm8750ScmCall(&gScm, SM8750_SCM_FID(0, Sm8750ScmSvcPil, kScmPilShutdownCmd), SM8750_SCM_ARGS(1, 0, 0, 0, 0), args, r);
    });
  }
  int scmRemoteState(uint32_t state)
  {
    return secure(state ? "SET_REMOTE_STATE(1, 0)" : "SET_REMOTE_STATE(0, 0)", true,
                  [&](Sm8750SmcResult *r) { return Sm8750ScmPasSetRemoteState(&gScm, state, 0, r); });
  }

  // Prepared XNU owners; coherent SMMU bank shares cacheable Normal WB-RWA ISH views directly.
  IOBufferMemoryDescriptor *ucMem = nullptr, *tableMem = nullptr, *arenaMem = nullptr, *ledgerMem = nullptr;
  bool ucPrepared = false, tablePrepared = false, arenaPrepared = false, ledgerPrepared = false;
  uint64_t *uniquePages = nullptr;
  unsigned uniqueCapacity = 0;
  void dmaOwners(const char *stage)
  {
    ::note("V9h boot reservation owners %s ledger %u UC %u tables %u arena %u prepared %u/%u/%u/%u coherent 1",
           stage, unsigned(ledgerMem != nullptr), unsigned(ucMem != nullptr), unsigned(tableMem != nullptr),
           unsigned(arenaMem != nullptr), unsigned(ledgerPrepared), unsigned(ucPrepared),
           unsigned(tablePrepared), unsigned(arenaPrepared));
  }
  bool rememberPage(uint64_t pa)
  {
    if ((pa & 4095) || !managedPage(pa)) return false;
    const uint64_t n = pa >> 12;
    const unsigned mask = uniqueCapacity - 1;
    unsigned slot = unsigned(n ^ (n >> 15)) & mask;
    for (unsigned i = 0; i < uniqueCapacity; ++i) {
      if (uniquePages[slot] == pa) return false;
      if (!uniquePages[slot]) { uniquePages[slot] = pa; return true; }
      slot = (slot + 1) & mask;
    }
    return false;
  }
  uint32_t tableAllocatedBytes = 0;
  bool dmaAllocCore(Dma &d)
  {
    if (ucMem || tableMem || arenaMem || ledgerMem || d.uc || d.tables || d.arena) return false;
    const uint64_t bytes = (uint64_t(kUcBytes) + 4096 + 0x3fff) & ~0x3fffull;
    const unsigned tablePages = d.session ? vsmmu::kMaxSessionTablePages : vsmmu::kTablePages;
    const uint64_t tableBytes = (tablePages * 4096ull + 16383) & ~16383ull;
    ucMem = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task, IOOptionBits(kIODirectionInOut), bytes, 0x0000000ffffff000ull);
    tableMem = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
        IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryPhysicallyContiguous), tableBytes, 0x0000000fffffc000ull);
    if (!ucMem || !tableMem) {
      ::note("core DMA allocation refused UC %u tables %u", unsigned(ucMem != nullptr), unsigned(tableMem != nullptr));
      dmaFree(d);
      return false;
    }
    ucPrepared = ucMem->prepare() == kIOReturnSuccess;
    tablePrepared = tableMem->prepare() == kIOReturnSuccess;
    if (!ucPrepared || !tablePrepared) {
      dmaFree(d);
      return false;
    }
    uint8_t *cached = static_cast<uint8_t *>(ucMem->getBytesNoCopy());
    d.tables = static_cast<uint64_t *>(tableMem->getBytesNoCopy());
    IOByteCount tableSegment = 0;
    d.tablesPa = tableMem->getPhysicalSegment(0, &tableSegment, kIOMemoryMapperNone);
    bool ok = cached && d.tables && d.tablesPa && tableSegment >= tableBytes;
    if (ok) {
      bzero(cached, bytes);
      bzero(d.tables, tableBytes);
      for (unsigned i = 0; ok && i < vsmmu::kUcPages; ++i) {
        IOByteCount segment = 0;
        d.pages[i] = ucMem->getPhysicalSegment(4096ull * i, &segment, kIOMemoryMapperNone);
        ok = segment >= 4096 && (d.pages[i] & 4095) == 0 && managedPage(d.pages[i]);
      }
      d.scratch = ucMem->getPhysicalSegment(kUcBytes, nullptr, kIOMemoryMapperNone);
      ok = ok && (d.scratch & 4095) == 0 && managedPage(d.scratch);
      for (unsigned i = 0; ok && i < tableBytes / 4096; ++i)
        ok = ((d.tablesPa + 4096ull * i) & 4095) == 0 && managedPage(d.tablesPa + 4096ull * i);
    }
    d.uc = ok ? reinterpret_cast<volatile uint32_t *>(cached) : nullptr;
    if (!ok) {
      dmaFree(d);
      return false;
    }
    tableAllocatedBytes = uint32_t(tableBytes);
    dsb();
    ::note("dma: core UC %u bytes (%u pages, first %#llx), table %#llx (%llu pages)",
           kUcBytes, vsmmu::kUcPages, (unsigned long long)d.pages[0],
           (unsigned long long)d.tablesPa, (unsigned long long)(tableBytes / 4096));
    return true;
  }
  bool dmaAllocArena(Dma &d, uint32_t arenaBytes)
  {
    if (arenaMem || ledgerMem || d.arena || d.arenaPages || !arenaBytes || !d.uc || !d.tablesPa) return false;
    static constexpr uint64_t arenaPhysicalMask = 0x0000000ffffff000ull;
    const unsigned arenaPages = arenaBytes / 4096;
    unsigned cap = 4096;
    const unsigned need = arenaPages + vsmmu::kUcPages + (tableAllocatedBytes / 4096) + 64u;
    while (cap < need * 2u) cap <<= 1;
    uniqueCapacity = cap;
    const uint64_t ledgerBytes = uint64_t(uniqueCapacity + arenaPages) * sizeof(uint64_t);
    ledgerMem = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task, IOOptionBits(kIODirectionInOut), ledgerBytes, arenaPhysicalMask);
    arenaMem = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task, IOOptionBits(kIODirectionInOut), arenaBytes, arenaPhysicalMask);
    if (!ledgerMem || !arenaMem) {
      ::note("V11 arena allocation refused bytes %u metadata %llu owners ledger %u arena %u",
             arenaBytes, (unsigned long long)ledgerBytes, unsigned(ledgerMem != nullptr), unsigned(arenaMem != nullptr));
      dmaFreeArena(d);
      return false;
    }
    ledgerPrepared = ledgerMem->prepare() == kIOReturnSuccess;
    arenaPrepared = arenaMem->prepare() == kIOReturnSuccess;
    uint64_t *ledger = ledgerPrepared ? static_cast<uint64_t *>(ledgerMem->getBytesNoCopy()) : nullptr;
    uint8_t *arenaCached = arenaPrepared ? static_cast<uint8_t *>(arenaMem->getBytesNoCopy()) : nullptr;
    if (!ledger || !arenaCached) {
      dmaFreeArena(d);
      return false;
    }
    bzero(ledger, ledgerBytes);
    bzero(arenaCached, arenaBytes);
    d.arenaPages = ledger;
    d.arenaBytes = arenaBytes;
    uniquePages = ledger + arenaPages;
    bool ok = true;
    for (unsigned i = 0; ok && i < vsmmu::kUcPages; ++i) ok = rememberPage(d.pages[i]);
    ok = ok && rememberPage(d.scratch);
    for (unsigned i = 0; ok && i < tableAllocatedBytes / 4096; ++i) ok = rememberPage(d.tablesPa + 4096ull * i);
    for (unsigned i = 0; ok && i < arenaPages; ++i) {
      IOByteCount segment = 0;
      d.arenaPages[i] = arenaMem->getPhysicalSegment(4096ull * i, &segment, kIOMemoryMapperNone);
      ok = segment >= 4096 && rememberPage(d.arenaPages[i]);
    }
    d.arena = ok ? reinterpret_cast<volatile uint8_t *>(arenaCached) : nullptr;
    if (!ok || !d.arena) {
      dmaFreeArena(d);
      return false;
    }
    dsb();
    ::note("V11 session arena allocated %u bytes (%u pages, hash-cap %u)", arenaBytes, arenaPages, uniqueCapacity);
    return true;
  }
  void dmaFreeArena(Dma &d)
  {
    if (arenaMem) { if (arenaPrepared) arenaMem->complete(); arenaMem->release(); }
    if (ledgerMem) { if (ledgerPrepared) ledgerMem->complete(); ledgerMem->release(); }
    arenaMem = ledgerMem = nullptr;
    arenaPrepared = ledgerPrepared = false;
    uniquePages = nullptr; uniqueCapacity = 0;
    d.arenaPages = nullptr; d.arena = nullptr; d.arenaBytes = 0;
  }
  struct SessionBacking {
    static constexpr unsigned kMaxBackingMems = 256u;
    static constexpr uint32_t kHwChunkBytes = 64u << 20;
    IOBufferMemoryDescriptor *mems[kMaxBackingMems] = {};
    bool memPrepared[kMaxBackingMems] = {};
    unsigned memCount = 0;
    IOBufferMemoryDescriptor *slotMem[session::kSlots] = {};
    IOBufferMemoryDescriptor *ledgerMem = nullptr;
    bool ledgerPrepared = false;
    volatile uint8_t *arena = nullptr;
    uint64_t *arenaPages = nullptr;
    uint32_t arenaBytes = 0, iovaBase = 0;
  };
  void freeSessionBacking(SessionBacking &sb)
  {
    for (unsigned i = sb.memCount; i-- > 0;) {
      if (sb.mems[i]) {
        if (sb.memPrepared[i]) sb.mems[i]->complete();
        sb.mems[i]->release();
        sb.mems[i] = nullptr;
        sb.memPrepared[i] = false;
      }
    }
    sb.memCount = 0;
    for (unsigned i = 0; i < session::kSlots; ++i) sb.slotMem[i] = nullptr;
    if (sb.ledgerMem) { if (sb.ledgerPrepared) sb.ledgerMem->complete(); sb.ledgerMem->release(); }
    sb.ledgerMem = nullptr;
    sb.ledgerPrepared = false;
    sb.arenaPages = nullptr;
    sb.arena = nullptr;
    sb.arenaBytes = 0;
    sb.iovaBase = 0;
  }
  bool allocSessionBacking(SessionBacking &sb, session::Layout &layout, uint32_t arenaBytes, const Dma &coreDma)
  {
    if (sb.memCount || sb.ledgerMem || !arenaBytes || !layout.used || layout.used > session::kSlots ||
        !coreDma.uc || !coreDma.tablesPa)
      return false;
    const uint64_t startUs = ::nowUs();
    static constexpr uint64_t arenaPhysicalMask = 0x0000000ffffff000ull;
    const unsigned arenaPages = arenaBytes / 4096u;
    unsigned cap = 4096u;
    const unsigned need = arenaPages + vsmmu::kUcPages + (tableAllocatedBytes / 4096u) + 64u;
    while (cap < need * 2u) cap <<= 1u;
    const uint64_t ledgerBytes = uint64_t(cap + arenaPages) * sizeof(uint64_t);
    sb.ledgerMem = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task, IOOptionBits(kIODirectionInOut), ledgerBytes, arenaPhysicalMask);
    sb.ledgerPrepared = sb.ledgerMem && (sb.ledgerMem->prepare() == kIOReturnSuccess);
    uint64_t *ledger = sb.ledgerPrepared ? static_cast<uint64_t *>(sb.ledgerMem->getBytesNoCopy()) : nullptr;
    if (!ledger) {
      ::note("V11 session backing failed stage ledger slot 0/%u type 0 bytes %llu", layout.used, (unsigned long long)ledgerBytes);
      freeSessionBacking(sb);
      return false;
    }
    bzero(ledger, ledgerBytes);
    sb.arenaPages = ledger;
    sb.arenaBytes = arenaBytes;
    uint64_t *hash = ledger + arenaPages;
    auto insertUnique = [&](uint64_t pa) -> bool {
      if ((pa & 4095u) || !managedPage(pa)) return false;
      const uint64_t n = pa >> 12;
      const unsigned mask = cap - 1u;
      unsigned slot = unsigned(n ^ (n >> 15)) & mask;
      for (unsigned i = 0; i < cap; ++i) {
        if (hash[slot] == pa) return false;
        if (!hash[slot]) { hash[slot] = pa; return true; }
        slot = (slot + 1u) & mask;
      }
      return false;
    };
    const char *failStage = nullptr;
    unsigned failSlot = 0, failType = 0;
    uint32_t failBytes = 0;
    bool ok = true;
    for (unsigned i = 0; ok && i < vsmmu::kUcPages; ++i) ok = insertUnique(coreDma.pages[i]);
    ok = ok && insertUnique(coreDma.scratch);
    for (unsigned i = 0; ok && i < tableAllocatedBytes / 4096u; ++i)
      ok = insertUnique(coreDma.tablesPa + 4096ull * i);
    if (!ok) {
      failStage = "core-pages";
      failBytes = arenaBytes;
    }
    uint32_t cpuBytes = 0, hwBytes = 0;
    for (unsigned k = 0; ok && k < layout.used; ++k) {
      auto &b = layout.buf[k];
      b.cpu = nullptr;
      const uint32_t alignedCap = (b.capacity + 4095u) & ~4095u;
      if (!alignedCap || b.off > arenaBytes || alignedCap > arenaBytes - b.off || (b.off & 4095u)) {
        failStage = "bounds"; failSlot = k; failType = b.type; failBytes = b.capacity;
        ok = false;
        break;
      }
      const bool needCpu = (b.type == session::Bitstream || b.type == session::Raw);
      if (needCpu) {
        if (sb.memCount >= SessionBacking::kMaxBackingMems) {
          failStage = "max-mems"; failSlot = k; failType = b.type; failBytes = alignedCap;
          ok = false; break;
        }
        IOBufferMemoryDescriptor *md = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
            kernel_task, IOOptionBits(kIODirectionInOut), alignedCap, arenaPhysicalMask);
        if (!md) {
          failStage = "cpu-alloc"; failSlot = k; failType = b.type; failBytes = alignedCap;
          ok = false; break;
        }
        const unsigned idx = sb.memCount++;
        sb.mems[idx] = md;
        sb.slotMem[k] = md;
        sb.memPrepared[idx] = (md->prepare() == kIOReturnSuccess);
        uint8_t *ptr = sb.memPrepared[idx] ? static_cast<uint8_t *>(md->getBytesNoCopy()) : nullptr;
        if (!ptr) {
          failStage = "cpu-prepare"; failSlot = k; failType = b.type; failBytes = alignedCap;
          ok = false; break;
        }
        bzero(ptr, alignedCap);
        b.cpu = reinterpret_cast<volatile uint8_t *>(ptr);
        cpuBytes += alignedCap;
        const unsigned pages = alignedCap / 4096u;
        const unsigned basePage = b.off / 4096u;
        for (unsigned p = 0; ok && p < pages;) {
          IOByteCount seg = 0;
          const uint64_t pa = md->getPhysicalSegment(4096ull * p, &seg, kIOMemoryMapperNone);
          if (seg < 4096u || (pa & 4095u)) {
            failStage = "cpu-seg"; failSlot = k; failType = b.type; failBytes = alignedCap;
            ok = false; break;
          }
          unsigned run = uint32_t(seg / 4096u);
          if (run > pages - p) run = pages - p;
          for (unsigned r = 0; r < run; ++r) {
            const uint64_t pagePa = pa + 4096ull * r;
            if (!insertUnique(pagePa)) {
              failStage = "cpu-unique"; failSlot = k; failType = b.type; failBytes = alignedCap;
              ok = false; break;
            }
            sb.arenaPages[basePage + p + r] = pagePa;
          }
          p += run;
        }
      } else {
        for (uint32_t chunkOff = 0; ok && chunkOff < alignedCap;) {
          const uint32_t rem = alignedCap - chunkOff;
          const uint32_t chunk = rem > SessionBacking::kHwChunkBytes ? SessionBacking::kHwChunkBytes : rem;
          if (sb.memCount >= SessionBacking::kMaxBackingMems) {
            failStage = "max-mems"; failSlot = k; failType = b.type; failBytes = chunk;
            ok = false; break;
          }
          IOBufferMemoryDescriptor *md = IOBufferMemoryDescriptor::inTaskWithOptions(
              nullptr, (IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryMapperNone) | IOOptionBits(kIOMemoryPageable)), chunk, 4096);
          if (!md) {
            failStage = "hw-alloc"; failSlot = k; failType = b.type; failBytes = chunk;
            ok = false; break;
          }
          const unsigned idx = sb.memCount++;
          sb.mems[idx] = md;
          sb.memPrepared[idx] = (md->prepare() == kIOReturnSuccess);
          if (!sb.memPrepared[idx]) {
            failStage = "hw-prepare"; failSlot = k; failType = b.type; failBytes = chunk;
            ok = false; break;
          }
          hwBytes += chunk;
          const unsigned chunkPages = chunk / 4096u;
          const unsigned basePage = (b.off + chunkOff) / 4096u;
          for (unsigned p = 0; ok && p < chunkPages;) {
            IOByteCount seg = 0;
            const uint64_t pa = md->getPhysicalSegment(4096ull * p, &seg, kIOMemoryMapperNone);
            if (seg < 4096u || (pa & 4095u)) {
              failStage = "hw-seg"; failSlot = k; failType = b.type; failBytes = chunk;
              ok = false; break;
            }
            unsigned run = uint32_t(seg / 4096u);
            if (run > chunkPages - p) run = chunkPages - p;
            for (unsigned r = 0; r < run; ++r) {
              const uint64_t pagePa = pa + 4096ull * r;
              if (!insertUnique(pagePa)) {
                failStage = "hw-unique"; failSlot = k; failType = b.type; failBytes = chunk;
                ok = false; break;
              }
              sb.arenaPages[basePage + p + r] = pagePa;
            }
            p += run;
          }
          chunkOff += chunk;
        }
      }
    }
    if (!ok) {
      ::note("V11 session backing failed stage %s slot %u/%u type %u bytes %u",
             failStage ? failStage : "unknown", failSlot, layout.used, failType, failBytes);
      for (unsigned k = 0; k < layout.used; ++k) layout.buf[k].cpu = nullptr;
      freeSessionBacking(sb);
      return false;
    }
    sb.arena = nullptr;
    dsb();
    ::note("V11 session backing ok total %u cpu %u hw %u chunks %u elapsed-us %llu",
           arenaBytes, cpuBytes, hwBytes, sb.memCount, (unsigned long long)(::nowUs() - startUs));
    return true;
  }
  bool dmaAlloc(Dma &d)
  {
    const uint32_t wantArena = d.arenaBytes;
    if (!dmaAllocCore(d)) return false;
    if (d.session && wantArena && !dmaAllocArena(d, wantArena)) {
      dmaFree(d);
      return false;
    }
    return true;
  }
  void hashActive(const volatile uint8_t *base, char text[65])
  {
    SHA256_CTX ctx; SHA256_Init(&ctx);
    session::activeRows(base, [&](const uint8_t *p, unsigned n) { SHA256_Update(&ctx, p, n); });
    uint8_t hash[32]; SHA256_Final(hash, &ctx); session::hexDigest(hash, text);
  }
  void dmaFree(Dma &d)
  {
    dmaFreeArena(d);
    if (ucMem) { if (ucPrepared) ucMem->complete(); ucMem->release(); }
    if (tableMem) { if (tablePrepared) tableMem->complete(); tableMem->release(); }
    ucMem = tableMem = nullptr;
    ucPrepared = tablePrepared = false;
    tableAllocatedBytes = 0;
    d.uc = nullptr; d.tables = nullptr; d.tablesPa = 0;
  }

};

KernelHw gHw;
Bringup<KernelHw> gBringup(gHw);

// Level-6 decoder interrupt state (DT interrupts = <GIC_SPI 174 IRQ_TYPE_LEVEL_HIGH>, INTID 206).
// Mirrors Linux drivers/media/platform/qcom/iris/ (iris_vpu_interrupt_init,
// iris_vpu_clear_interrupt, iris_vpu_watchdog, iris_hfi_isr_handler): primary handler
// only acknowledges/clears the hardware interrupt and wakes the VT worker thread;
// queue reads and frame copies stay in the worker.
struct IrisIrq {
  uintptr_t statusVa = 0;   // kIris + kWrapperIntrStatus (0x0aab000c)
  uintptr_t maskVa = 0;     // kIris + kWrapperIntrMask (0x0aab0010)
  uintptr_t clearVa = 0;    // kIris + kCpuCsA2hSoftIntClr (0x0aaa001c)
  bool tried = false;
  bool attached = false;
  uint32_t readback = 0;
  uint64_t router = 0;
  volatile uint32_t active = 0;
  volatile uint32_t inFlight = 0;
  volatile uint32_t watchdog = 0;
  volatile uint32_t stormed = 0;
  volatile uint32_t stormLogged = 0;
  volatile uint32_t eventGen = 0;
  volatile uint64_t count = 0;
  volatile uint64_t spurious = 0;
  uint32_t stalls = 0;
};
IrisIrq gIrisIrq;

void irisWake()
{
  __atomic_add_fetch(&gIrisIrq.eventGen, 1u, __ATOMIC_SEQ_CST);
  thread_wakeup_prim((event_t)(uintptr_t)&gIrisIrq.eventGen, FALSE, THREAD_AWAKENED);
}

// Primary interrupt context (ArmCpu.cpp, before EOI): must not allocate, sleep or log.
// Mirrors Linux iris_vpu_clear_interrupt() and iris_vpu_watchdog() (iris_vpu_common.c).
void irisPrimaryIrq(void *)
{
  IrisIrq &q = gIrisIrq;
  __atomic_add_fetch(&q.inFlight, 1u, __ATOMIC_SEQ_CST);
  if (!__atomic_load_n(&q.active, __ATOMIC_SEQ_CST) || !q.statusVa || !q.clearVa) {
    armcpu_spi_set_enabled(kIrisIntid, false);
    dsb();
    __atomic_sub_fetch(&q.inFlight, 1u, __ATOMIC_SEQ_CST);
    return;
  }
  const uint32_t status = rd32(q.statusVa);
  const uint32_t wd = status & kWrapperIntrA2hWd;
  if (wd) {
    // Mirror Linux iris_hfi_isr_handler / iris_vpu_watchdog: keep IRQ masked and
    // disabled once watchdog fires so the level-high SPI cannot re-trigger.
    __atomic_fetch_or(&q.watchdog, wd, __ATOMIC_RELEASE);
    __atomic_store_n(&q.active, 0u, __ATOMIC_SEQ_CST);
    wr32(q.maskVa, rd32(q.maskVa) | kWrapperIntrA2hCpu | kWrapperIntrA2hWd);
    wr32(q.clearVa, kClearXtensa2HostIntr);
    dsb();
    armcpu_spi_set_enabled(kIrisIntid, false);
    dsb();
    __atomic_fetch_add(&q.count, 1u, __ATOMIC_RELAXED);
    irisWake();
    __atomic_sub_fetch(&q.inFlight, 1u, __ATOMIC_SEQ_CST);
    return;
  }
  wr32(q.clearVa, kClearXtensa2HostIntr);
  dsb();
  const uint32_t reread = rd32(q.statusVa);
  if ((status & kWrapperIntrA2hCpu) && !(reread & kWrapperIntrA2hCpu)) {
    q.stalls = 0;
    __atomic_fetch_add(&q.count, 1u, __ATOMIC_RELAXED);
    irisWake();
  } else {
    __atomic_fetch_add(&q.spurious, 1u, __ATOMIC_RELAXED);
    if (status & kWrapperIntrA2hCpu) {
      __atomic_fetch_add(&q.count, 1u, __ATOMIC_RELAXED);
      irisWake();
    }
    if (++q.stalls >= 64) {
      __atomic_store_n(&q.stormed, 1u, __ATOMIC_RELEASE);
      __atomic_store_n(&q.active, 0u, __ATOMIC_SEQ_CST);
      wr32(q.maskVa, rd32(q.maskVa) | kWrapperIntrA2hCpu | kWrapperIntrA2hWd);
      dsb();
      armcpu_spi_set_enabled(kIrisIntid, false);
      dsb();
      irisWake();
    }
  }
  __atomic_sub_fetch(&q.inFlight, 1u, __ATOMIC_SEQ_CST);
}

// Called in thread context once the level-6 core is powered and PAS 9 + HFI are up.
// Mirrors Linux iris_vpu_interrupt_init() (iris_vpu_common.c): unmask A2HCPU and A2HWD
// in WRAPPER_INTR_MASK after clearing any stale A2H status from cold bring-up.
void irisIrqEnable()
{
  IrisIrq &q = gIrisIrq;
  if (q.tried) {
    if (q.attached && q.maskVa && q.clearVa && !__atomic_load_n(&q.active, __ATOMIC_ACQUIRE)) {
      wr32(q.clearVa, kClearXtensa2HostIntr);
      q.stalls = 0;
      __atomic_store_n(&q.active, 1u, __ATOMIC_SEQ_CST);
      wr32(q.maskVa, rd32(q.maskVa) & ~(kWrapperIntrA2hCpu | kWrapperIntrA2hWd));
      dsb();
      armcpu_spi_set_enabled(kIrisIntid, true);
      dsb();
    }
    return;
  }
  q.tried = true;
  const uintptr_t wrapPage = pageVa(kIris + kWrapperIntrStatus);
  const uintptr_t cpuPage = pageVa(kIris + kCpuCsA2hSoftIntClr);
  if (!wrapPage || !cpuPage) {
    note("irq: cannot map WRAPPER/CPU_CS pages; progress-timeout fallback only");
    return;
  }
  q.statusVa = wrapPage + uintptr_t((kIris + kWrapperIntrStatus) & 0xfff);
  q.maskVa = wrapPage + uintptr_t((kIris + kWrapperIntrMask) & 0xfff);
  q.clearVa = cpuPage + uintptr_t((kIris + kCpuCsA2hSoftIntClr) & 0xfff);
  const uint32_t stale = rd32(q.statusVa);
  wr32(q.clearVa, kClearXtensa2HostIntr);
  const uint32_t maskBefore = rd32(q.maskVa);
  wr32(q.maskVa, maskBefore | kWrapperIntrA2hCpu | kWrapperIntrA2hWd);
  dsb();
  const IOReturn rc = armcpu_spi_attach(kIrisIntid, false, irisPrimaryIrq, nullptr, &q.readback, &q.router);
  // Group 1 (bit 0), enabled (bit 1), level-triggered (bit 2 == 0).
  if (rc != kIOReturnSuccess || (q.readback & 0x7u) != 0x3u) {
    if (rc == kIOReturnSuccess) armcpu_spi_set_enabled(kIrisIntid, false);
    note("irq: SPI %u (INTID %u, level) attach refused rc %#x readback %#x router %#llx; progress-timeout fallback only",
         kIrisSpi, kIrisIntid, unsigned(rc), q.readback, (unsigned long long)q.router);
    return;
  }
  q.attached = true;
  q.stalls = 0;
  __atomic_store_n(&q.active, 1u, __ATOMIC_SEQ_CST);
  wr32(q.maskVa, maskBefore & ~(kWrapperIntrA2hCpu | kWrapperIntrA2hWd));
  dsb();
  note("irq: SPI %u (INTID %u, level) attached readback %#x router %#llx stale %08x mask %08x->%08x",
       kIrisSpi, kIrisIntid, q.readback, (unsigned long long)q.router, stale, maskBefore, rd32(q.maskVa));
}

// Quiesce SPI 174 before PAS shutdown / power-off (mirrors Linux iris_vpu_disable_irq).
void irisIrqDisable(const Bringup<KernelHw> &core)
{
  IrisIrq &q = gIrisIrq;
  __atomic_store_n(&q.active, 0u, __ATOMIC_SEQ_CST);
  if (q.attached) {
    armcpu_spi_set_enabled(kIrisIntid, false);
    dsb();
  }
  if (q.maskVa && core.power.controllerReadable() && !core.watchdogSeen && !core.quarantineReason) {
    wr32(q.maskVa, rd32(q.maskVa) | kWrapperIntrA2hCpu | kWrapperIntrA2hWd);
    dsb();
  }
  for (unsigned i = 0; i < 10 && __atomic_load_n(&q.inFlight, __ATOMIC_SEQ_CST); ++i) IOSleep(1);
}

// Level 6 uses the boot-lifetime core and backing. The serialized worker
// owns only the HFI session, its history and the output loans.
struct NativeOwner {
  Bringup<KernelHw> &core;
  session::Layout layout;
  KernelHw::SessionBacking backing;
  uint32_t txBuf[hfi::kBufferWords] = {};
  uint32_t rxBuf[hfi::kBufferWords] = {};
  hfi::RxInbox rxInbox;
  session::SelfTest<Bringup<KernelHw>> tx;
  IOMemoryDescriptor *loans[stream::Raws] = {};
  codec::Config config;
  diagnostic::History history;
  int error = 0;
  bool prepared = false, attempted = false, residentCleanReject = false;
  NativeOwner() : core(gBringup), tx(core, layout) {
    tx.txScratch = txBuf;
    tx.rxScratch = rxBuf;
  }
};
struct NativeEncOwner {
  Bringup<KernelHw> &core;
  session::Layout layout;
  KernelHw::SessionBacking backing;
  uint32_t txBuf[hfi::kBufferWords] = {};
  uint32_t rxBuf[hfi::kBufferWords] = {};
  hfi::RxInbox rxInbox;
  session::EncSession<Bringup<KernelHw>> tx;
  int error = 0;
  bool prepared = false, attempted = false, residentCleanReject = false;
  NativeEncOwner() : core(gBringup), tx(core, layout) {
    tx.txScratch = txBuf;
    tx.rxScratch = rxBuf;
  }
};
struct SessionSlot {
  uint32_t sid = 0;
  bool isEncode = false;
  NativeOwner *dec = nullptr;
  NativeEncOwner *enc = nullptr;
  uint32_t codedW = 0, codedH = 0, fps = 30, peakAuBytes = 0;
  uint64_t pixelsPerSec = 0, freqHz = 0, windowStartUs = 0;
  uint32_t windowFrames = 0, windowMaxAu = 0;
};
IOLock *gNativeLock;
IOLock *gCoreLock;
bool gSystemSleeping;
bool gPmJoined;
stream::MultiOwner gNativeState;
SessionSlot gSessions[stream::kMaxNativeSessions] = {};
IOService *gVideoService;
session::Observation gPreviousNative;
bool gTimeoutCaptured = false;
volatile uint32_t gLastSetOpp = 0;

SessionSlot *findSlotLocked(uint32_t sid) {
  if (!sid) return nullptr;
  for (auto &sl : gSessions)
    if (sl.sid == sid) return &sl;
  return nullptr;
}
NativeOwner *acquireDecOwner(uint32_t sid) {
  if (!gNativeLock) return nullptr;
  IOLockLock(gNativeLock);
  NativeOwner *o = nullptr;
  if (gNativeState.owns(sid)) {
    if (SessionSlot *sl = findSlotLocked(sid)) o = sl->dec;
  }
  IOLockUnlock(gNativeLock);
  return o;
}
NativeEncOwner *acquireEncOwner(uint32_t sid) {
  if (!gNativeLock) return nullptr;
  IOLockLock(gNativeLock);
  NativeEncOwner *o = nullptr;
  if (gNativeState.owns(sid)) {
    if (SessionSlot *sl = findSlotLocked(sid)) o = sl->enc;
  }
  IOLockUnlock(gNativeLock);
  return o;
}
bool setSlotLocked(uint32_t sid, bool isEnc, NativeOwner *dec, NativeEncOwner *enc,
                   uint32_t codedW, uint32_t codedH, uint32_t fps, uint64_t pps, uint64_t freqHz,
                   uint64_t startUs) {
  for (auto &sl : gSessions) {
    if (sl.sid == sid || sl.sid == 0) {
      sl = SessionSlot{};
      sl.sid = sid;
      sl.isEncode = isEnc;
      sl.dec = dec;
      sl.enc = enc;
      sl.codedW = codedW;
      sl.codedH = codedH;
      sl.fps = fps;
      sl.pixelsPerSec = pps;
      sl.freqHz = freqHz;
      sl.windowStartUs = startUs;
      return true;
    }
  }
  return false;
}
void clearSlotLocked(uint32_t sid) {
  for (auto &sl : gSessions) {
    if (sl.sid == sid) { sl = SessionSlot{}; return; }
  }
}

unsigned computeDesiredOppLocked(unsigned &activeOut, uint64_t &totalFreqOut, uint64_t &totalPpsOut,
                                 uint64_t &maxPixelsOut) {
  activeOut = 0;
  totalFreqOut = 0;
  totalPpsOut = 0;
  maxPixelsOut = 0;
  for (const auto &sl : gSessions) {
    if (sl.sid && (sl.dec || sl.enc)) {
      ++activeOut;
      totalFreqOut += sl.freqHz;
      totalPpsOut += sl.pixelsPerSec;
      const uint64_t px = uint64_t(sl.codedW) * sl.codedH;
      if (px > maxPixelsOut) maxPixelsOut = px;
    }
  }
  return selectOppForLoad(activeOut, totalFreqOut, totalPpsOut, maxPixelsOut);
}

__attribute__((noinline)) void updateCoreOppLocked() {
  if (!gBringup.firstHfi || gBringup.residentCollapsed || gBringup.quarantineReason || !gBringup.power.st.pll)
    return;
  unsigned active = 0;
  uint64_t totalFreqHz = 0, pps = 0, maxSessionPixels = 0;
  unsigned opp = 0;
  if (gNativeLock) {
    IOLockLock(gNativeLock);
    opp = computeDesiredOppLocked(active, totalFreqHz, pps, maxSessionPixels);
    IOLockUnlock(gNativeLock);
  }
  const unsigned prevOpp = gBringup.power.st.oppIdx;
  const int rc = gBringup.updateOpp(opp);
  if (!rc) {
    __atomic_store_n(&gLastSetOpp, gBringup.power.st.oppIdx, __ATOMIC_RELEASE);
    if (opp != prevOpp)
      note("V12 OPP scale %u -> %u (%u MHz) active %u req %llu MHz pps %llu",
           prevOpp, opp, kOppTable[opp].mhz, active,
           (unsigned long long)(totalFreqHz / 1000000ull), (unsigned long long)pps);
  } else {
    note("V12 OPP scale index %u failed rc %d (active %u pps %llu)", opp, rc, active, (unsigned long long)pps);
  }
}

int lockedHfiSend(void *, uint32_t, uint32_t *pkt, uint32_t bytes, const char *what, uint32_t *beforeW, uint32_t *afterW) {
  if (!gCoreLock || !pkt || bytes < kHfiHeaderBytes + kHfiPacketBytes ||
      bytes > sizeof(gBringup.tx) || (bytes & 3u) != 0u || pkt[0] != bytes)
    return kErrHfi;
  const uint32_t count = pkt[7];
  if (!count || count > (bytes - kHfiHeaderBytes) / kHfiPacketBytes)
    return kErrHfi;
  uint32_t checkAt = kHfiHeaderBytes;
  for (uint32_t i = 0; i < count; ++i) {
    if (checkAt > bytes || bytes - checkAt < kHfiPacketBytes) return kErrHfi;
    const uint32_t sz = pkt[checkAt / 4u];
    if (sz < kHfiPacketBytes || (sz & 3u) != 0u || sz > bytes - checkAt) return kErrHfi;
    checkAt += sz;
  }
  if (checkAt != bytes) return kErrHfi;
  IOLockLock(gCoreLock);
  if (!gBringup.mem.uc || gBringup.quarantineReason || gBringup.residentCollapsed ||
      gBringup.ids.header == 0xffffffffu || gBringup.ids.packet > 0xffffffffu - count) {
    IOLockUnlock(gCoreLock);
    return kErrHfi;
  }
  pkt[2] = gBringup.ids.header++;
  uint32_t at = kHfiHeaderBytes;
  for (uint32_t i = 0; i < count; ++i) {
    uint32_t *sub = pkt + at / 4u;
    sub[5] = gBringup.ids.packet++;
    at += sub[0];
  }
  for (uint32_t i = 0; i < bytes / 4u; ++i) gBringup.tx[i] = pkt[i];
  const uint32_t qh = hfi::qhdr(hfi::kCmdq);
  if (beforeW) *beforeW = gBringup.mem.ld(qh + hfi::kQWrite);
  const int rc = gBringup.send(bytes, what);
  if (afterW) *afterW = gBringup.mem.ld(qh + hfi::kQWrite);
  IOLockUnlock(gCoreLock);
  return rc;
}

int lockedHfiDemuxRead(void *, uint32_t sid, uint32_t *out, uint32_t capBytes, uint32_t *outBytes) {
  if (!gCoreLock || !out || !outBytes) return kErrHfi;
  *outBytes = 0;
  bool wakeOthers = false;
  int rc = 1;
  IOLockLock(gCoreLock);
  if (hfi::RxInbox *inbox = gBringup.rxRouter.find(sid)) {
    if (inbox->pop(out, capBytes, outBytes)) {
      IOLockUnlock(gCoreLock);
      return 0;
    }
  }
  if (!gBringup.mem.uc || gBringup.quarantineReason || gBringup.residentCollapsed) {
    IOLockUnlock(gCoreLock);
    return kErrHfi;
  }
  for (unsigned n = 0; n < 64; ++n) {
    uint32_t bytes = 0;
    const int r = hfi::read(gBringup.mem, hfi::kMsgq, gBringup.rx, sizeof gBringup.rx, &bytes, [] { gBringup.hw.barrier(); });
    if (r == 1) break;
    if (r) { rc = kErrHfi; break; }
    gBringup.packetTrace("RX", ++gBringup.rxEvents, gBringup.rx, bytes);
    bool other = false;
    (void)gBringup.rxRouter.dispatch(gBringup.rx, bytes, sid, &other);
    wakeOthers |= other;
  }
  gBringup.drainDebug();
  const uint32_t irq = gBringup.ops.rd(kIris + kWrapperIntrStatus);
  ++gBringup.watchdogSamples;
  __atomic_fetch_or(&gBringup.watchdogSeen, irq & (1u << 3), __ATOMIC_ACQ_REL);
  const vsmmu::Fault fault = vsmmu::fault(gBringup.plan, gBringup.ops);
  gBringup.rep.fsr |= fault.fsr & vsmmu::kFsrFaults;
  if (hfi::RxInbox *inbox = gBringup.rxRouter.find(sid)) {
    if (rc != kErrHfi && inbox->pop(out, capBytes, outBytes)) rc = 0;
    else if (rc != kErrHfi && inbox->sysError) rc = kErrHfi;
  }
  IOLockUnlock(gCoreLock);
  if (wakeOthers) irisWake();
  return rc;
}

int lockedEncCheckFault(void *) {
  const uint32_t irqWd = __atomic_load_n(&gIrisIrq.watchdog, __ATOMIC_ACQUIRE);
  if (irqWd) __atomic_fetch_or(&gBringup.watchdogSeen, irqWd, __ATOMIC_ACQ_REL);
  if (!gCoreLock) {
    return __atomic_load_n(&gBringup.watchdogSeen, __ATOMIC_ACQUIRE) ? kErrWatchdog : 0;
  }
  IOLockLock(gCoreLock);
  if (gBringup.firstHfi && !gBringup.residentCollapsed && gBringup.power.controllerReadable()) {
    const uint32_t hwWd = gBringup.ops.rd(kIris + kWrapperIntrStatus) & (1u << 3);
    ++gBringup.watchdogSamples;
    if (hwWd) __atomic_fetch_or(&gBringup.watchdogSeen, hwWd, __ATOMIC_ACQ_REL);
    const vsmmu::Fault fault = vsmmu::fault(gBringup.plan, gBringup.ops);
    gBringup.rep.fsr |= fault.fsr & vsmmu::kFsrFaults;
  }
  const uint32_t wd = __atomic_load_n(&gBringup.watchdogSeen, __ATOMIC_ACQUIRE);
  const uint32_t fsr = gBringup.rep.fsr;
  IOLockUnlock(gCoreLock);
  return wd ? kErrWatchdog : (fsr ? kErrFault : 0);
}

void lockedEncFwDiag(void *, uint32_t sid) {
  if (!gCoreLock) return;
  auto drainOnce = [&](bool logSfr) {
    IOLockLock(gCoreLock);
    if (gBringup.mem.uc && !gBringup.residentCollapsed) {
      gBringup.drainDebug();
      if (logSfr) {
        gBringup.hw.barrier();
        char line[160];
        hfi::sfrText(gBringup.mem, line, sizeof line);
        if (line[0]) note("V11 enc session %08x SFR size %u [%s]", sid, gBringup.mem.ld(kSfrOffset), line);
      }
    }
    IOLockUnlock(gCoreLock);
  };
  drainOnce(false);
  IOSleep(2);
  drainOnce(true);
}

// Independent of the session lifetime. IOLog also reaches the event-window export.
struct SnapshotText {
  char text[32768]={};
  unsigned used=0;
  bool truncated=false;
  void note(const char *fmt,...) __attribute__((format(printf,2,3))) {
    char line[480];va_list ap;va_start(ap,fmt);vsnprintf(line,sizeof line,fmt,ap);va_end(ap);
    ::note("%s",line);
    if(used>=sizeof text-1){truncated=true;return;}
    const int n=snprintf(text+used,sizeof text-used,"PianoVideo: %s\n",line);
    if(n<0||unsigned(n)>=sizeof text-used){truncated=true;used=sizeof text-1;}
    else used+=unsigned(n);
  }
} gTimeoutText;
diagnostic::Hardware gTimeoutHardware;
session::Observation gTimeoutCurrent;
__attribute__((noinline)) void nativeSnapshot(NativeOwner &owner, bool sampleMmio)
{
  if(gTimeoutCaptured)return;
  gTimeoutCaptured=true;
  gTimeoutCurrent=owner.tx.observation();
  gTimeoutHardware.capture(owner.core,sampleMmio);
  auto &s=gTimeoutText;
  s.note("V6f native owner prepared %u attempted %u active %u serial %u previous-valid %u",
    unsigned(owner.prepared),unsigned(owner.attempted),gNativeState.activeCount(),unsigned(gNativeState.nextSerial),unsigned(gPreviousNative.sid!=0));
  session::printTimeoutObservation(s,gTimeoutHardware,gPreviousNative,gTimeoutCurrent,owner.history);
  const bool exported=gVideoService&&gVideoService->setProperty("piano-video-first-error",s.text);
  ::note("V6f snapshot exported IORegistry %u bytes %u truncated %u",unsigned(exported),s.used,unsigned(s.truncated));
}
void nativeTimeoutSnapshot(void *context,const session::SelfTest<Bringup<KernelHw>> &)
{
  nativeSnapshot(*static_cast<NativeOwner *>(context),true);
}

void nativeStartTrace(Bringup<KernelHw> &core, uint32_t sid, bool resident, int rc)
{
  if (rc || !core.power.ccReadable() || !core.power.controllerReadable()) {
    note("V9h session start %08x resident %u registers-unavailable rc %d",sid,unsigned(resident),rc);
    return;
  }
  note("V9h session start %08x resident %u CTRL_STATUS %08x 0x8090 %08x AON-LPM mvp %08x/%08x video-ctl %08x/%08x",
       sid,unsigned(resident),core.ops.rd(kIris+kCtrlStatus),core.ops.rd(kVideoCc+kCcMvs0FreerunMem),
       core.ops.rd(kIris+kAonNocLpiCtl),core.ops.rd(kIris+kAonNocLpiStatus),
       core.ops.rd(kIris+kAonVideoCtlNocLpiCtl),core.ops.rd(kIris+kAonVideoCtlNocLpiStatus));
}

__attribute__((noinline)) int prepareCoreForSession(KernelHw::SessionBacking &sb, session::Layout &layout,
                                                    uint32_t sid, hfi::RxInbox &inbox, bool isEncode,
                                                    uint64_t pps, bool &residentOut, bool &cleanRejectOut) {
  auto &core = gBringup;
  residentOut = core.firstHfi;
  cleanRejectOut = false;
  const auto isCleanCore = [&]() -> bool {
    return !__atomic_load_n(&core.watchdogSeen, __ATOMIC_ACQUIRE) && !core.rep.fsr && !core.quarantineReason;
  };
  const uint32_t arenaBytes = layout.arenaBytes();
  if (!arenaBytes) { cleanRejectOut = isCleanCore(); return kErrNoMemory; }
  if (!core.iovaAllocator.initialized) core.iovaAllocator.init(false);
  const uint32_t sliceBase = core.iovaAllocator.alloc(arenaBytes);
  if (!sliceBase) {
    cleanRejectOut = isCleanCore();
    return kErrNoMemory;
  }
  layout.setArenaBase(sliceBase);
  sb.iovaBase = sliceBase;
  if (!gHw.allocSessionBacking(sb, layout, arenaBytes, core.dma)) {
    (void)core.iovaAllocator.free(sliceBase, arenaBytes);
    sb.iovaBase = 0;
    cleanRejectOut = isCleanCore();
    return kErrNoMemory;
  }
  int rc = 0;
  if (core.firstHfi) {
    if (core.residentCollapsed) rc = core.resumeResident();
    if (!rc && !core.domainPowerReady()) rc = kErrHfi;
    if (!rc) {
      const uint32_t hwWd = core.ops.rd(kIris + kWrapperIntrStatus) & (1u << 3);
      if (hwWd) __atomic_fetch_or(&core.watchdogSeen, hwWd, __ATOMIC_ACQ_REL);
      ++core.watchdogSamples;
      if (__atomic_load_n(&core.watchdogSeen, __ATOMIC_ACQUIRE)) rc = kErrWatchdog;
    }
    if (!rc) rc = core.checkFault();
    if (!rc) irisIrqEnable();
  } else {
    Options options;
    options.level = 6;
    options.mmcxFloor = gArgs.mmcxFloor;
    options.multiSession = true;
    core.avcWidth = 0; core.avcHeight = 0; core.bitdepth = 8; core.minDpb = 0; core.customLayout = false;
    rc = core.run(options);
    if (!rc) irisIrqEnable();
  }
  if (!rc) rc = core.mapSessionArena(sliceBase, layout, sb.arenaPages, arenaBytes);
  if (rc) {
    (void)core.unmapSessionArena(sliceBase, arenaBytes);
    (void)core.iovaAllocator.free(sliceBase, arenaBytes);
    gHw.freeSessionBacking(sb);
    cleanRejectOut = (rc == kErrNoMemory && isCleanCore());
    return rc;
  }
  inbox.reset();
  if (!core.rxRouter.registerSession(sid, &inbox)) {
    (void)core.unmapSessionArena(sliceBase, arenaBytes);
    (void)core.iovaAllocator.free(sliceBase, arenaBytes);
    gHw.freeSessionBacking(sb);
    cleanRejectOut = isCleanCore();
    return kErrNoMemory;
  }
  ++core.activeSessions;
  updateCoreOppLocked();
  (void)isEncode; (void)pps;
  return 0;
}

}  // namespace

extern "C" bool piano_video_native_ready(void)
{
  return gArgs.level == 6 && gNativeLock && gBringup.dmaHeld;
}

extern "C" int piano_video_native_open(uint32_t *sessionId)
{
  if (!piano_video_native_ready()) return -45;
  IOLockLock(gNativeLock);
  const int rc = gNativeState.acquire(sessionId);
  const unsigned active = gNativeState.activeCount();
  const bool resident = !rc && gBringup.firstHfi;
  IOLockUnlock(gNativeLock);
  const uint64_t openUs = rc == 0 ? nowUs() : 0;
  note("V5 native reserve result %d session %08x active %u firmware-open %u", rc, rc ? 0 : *sessionId, active, unsigned(resident));
  if (!rc) note("V9g native open session %08x uptime-us %llu", *sessionId, (unsigned long long)openUs);
  if (rc) note("V9c cycle refused reason reserve-%d active %u no-bootstrap 1", rc, active);
  return rc;
}

extern "C" int piano_video_native_prepare(uint32_t sid, const codec::Config *format)
{
  if (!piano_video_native_ready() || !format || !codec::nativeAdmitted(*format)) return -22;
  IOLockLock(gNativeLock);
  const bool ours = gNativeState.owns(sid) && findSlotLocked(sid) == nullptr;
  IOLockUnlock(gNativeLock);
  if (!ours || !gCoreLock) return !ours ? -22 : -45;
  IOLockLock(gCoreLock);
  if (gSystemSleeping) {
    IOLockUnlock(gCoreLock);
    note("V11 sleep deferred session %08x prepare while sleeping", sid);
    return -35;
  }
  auto *owner = new NativeOwner;
  if (!owner) { IOLockUnlock(gCoreLock); return kErrNoMemory; }
  const uint64_t prepareUs = nowUs();
  owner->config = *format;
  owner->tx.demuxReadFn = lockedHfiDemuxRead;
  owner->tx.lockedSendFn = lockedHfiSend;
  owner->tx.timeoutObserver = nativeTimeoutSnapshot;
  owner->tx.observerContext = owner;
  owner->tx.history = &owner->history;
  owner->tx.streaming = true;
  owner->tx.sessionId = sid;
  owner->tx.checkGolden = false;
  owner->tx.initialRawCount = 0;
  owner->tx.accessUnit = nullptr;
  owner->tx.accessUnitBytes = 0;

  const uint32_t align = format->codecAlign();
  const uint32_t codedWidth = caps::codedAlignUp(format->s.codedWidth, align);
  const uint32_t codedHeight = caps::codedAlignUp(format->s.codedHeight, align);
  const uint32_t initFps = (codedWidth >= 3840u || codedHeight >= 2160u) ? 60u : 30u;
  const uint64_t pps = uint64_t(codedWidth) * codedHeight * initFps;
  const uint64_t freqHz = irisCalcFreqHz(codedWidth, codedHeight, initFps, 0u, false);

  int rc = 0;
  bool resident = false, cleanReject = false;
  if (!owner->layout.initCodec(format->codec(), codedWidth, codedHeight, format->depth, format->s.maxDpb, true)) {
    rc = kErrNoMemory;
    cleanReject = (!gBringup.watchdogSeen && !gBringup.rep.fsr && !gBringup.quarantineReason);
  } else {
    IOLockLock(gNativeLock);
    setSlotLocked(sid, false, owner, nullptr, codedWidth, codedHeight, initFps, pps, freqHz, prepareUs);
    IOLockUnlock(gNativeLock);
    rc = prepareCoreForSession(owner->backing, owner->layout, sid, owner->rxInbox, false, pps, resident, cleanReject);
    if (rc) {
      IOLockLock(gNativeLock);
      clearSlotLocked(sid);
      IOLockUnlock(gNativeLock);
    }
  }
  owner->residentCleanReject = cleanReject;
  IOLockUnlock(gCoreLock);

  owner->prepared = (rc == 0);
  nativeStartTrace(owner->core, sid, resident, rc);
  if (!rc) {
    note("V11 session arena leased session %08x codec %08x iova %08x backing %u layout %u dpb %u raw %u resident %u",
         sid, format->format(), owner->backing.iovaBase, owner->backing.arenaBytes, owner->layout.arenaBytes(),
         owner->layout.dpbCount, owner->layout.rawCount, unsigned(resident));
    owner->tx.expectedPoc = format->s.pocType;
    owner->tx.expectedProfile = format->hfiProfile();
    owner->tx.expectedLevel = format->hfiLevel();
    owner->tx.expectedDepth = format->depth;
    owner->tx.expectedTier = format->hfiTier();
    owner->tx.psc.poc = owner->tx.expectedPoc;
    owner->tx.psc.profile = owner->tx.expectedProfile;
    owner->tx.psc.level = owner->tx.expectedLevel;
    owner->tx.psc.depth = (format->depth << 16) | format->depth;
    owner->tx.psc.tier = format->hfiTier();
    const auto *ccaps = caps::findById(format->codec());
    owner->tx.psc.n = ccaps ? ccaps->defaultMinOutput : 4u;
    owner->tx.activeWidth = format->s.width;
    owner->tx.activeHeight = format->s.height;
    owner->tx.psc.resolution = (codedWidth << 16) | codedHeight;
    owner->tx.psc.crop[0] = (format->s.left << 16) | format->s.top;
    owner->tx.psc.crop[1] = ((format->s.right + codedWidth - format->s.codedWidth) << 16) |
                            (format->s.bottom + codedHeight - format->s.codedHeight);
    owner->tx.psc.color = format->s.color;
    owner->tx.initialPsc = owner->tx.psc;
    owner->tx.arena = owner->backing.arena;
    owner->attempted = true;
    rc = owner->tx.prepareInput();
  }
  if (rc) {
    owner->error = rc;
    if (!owner->prepared && cleanReject) {
      delete owner;
    } else if (!owner->prepared) {
      nativeSnapshot(*owner, false);
    }
  }
  note("V9j eager-session input-ready session %08x status %d elapsed-us %llu before-dsta-reply 1",
       sid, rc, (unsigned long long)(nowUs() - prepareUs));
  return rc;
}

extern "C" int piano_video_native_submit(uint32_t sid, const uint8_t *bytes, uint32_t size, uint64_t token,
                                         const codec::Config *format)
{
  codec::Picture pic;
  if (!piano_video_native_ready() || !format || !codec::nativeAdmitted(*format) ||
      !codec::normalized(bytes, size, *format, &pic)) return -22;
  const bool expectNoShow = format->isAv1() && !pic.showFrame;
  NativeOwner *owner = acquireDecOwner(sid);
  if (!owner || !owner->prepared || owner->error || !owner->config.same(*format) ||
      size > owner->layout.inputBytes()) return -22;
  int rc = 0;
  if (!owner->tx.r.etb) {
    if (!owner->tx.nativeInput(sid, bytes, size, token, expectNoShow)) return -22;
    const uint64_t inputUs = nowUs();
    rc = owner->tx.transaction();
    note("V11 native first-input session %08x status %d elapsed-us %llu output-ready %u",
         sid, rc, (unsigned long long)(nowUs() - inputUs), unsigned(owner->tx.rawStarted));
    if (!rc) { IOLockLock(gNativeLock); gNativeState.start(sid); IOLockUnlock(gNativeLock); }
    if (rc) { owner->error = rc; nativeSnapshot(*owner, false); }
  } else {
    rc = owner->tx.streamSubmit(bytes, size, token, expectNoShow);
  }
  if (rc == 0 && gNativeLock) {
    bool wantOppUpdate = false;
    const uint64_t now = nowUs();
    IOLockLock(gNativeLock);
    if (SessionSlot *sl = findSlotLocked(sid)) {
      ++sl->windowFrames;
      if (size > sl->windowMaxAu) sl->windowMaxAu = size;
      const uint64_t elapsed = now >= sl->windowStartUs ? (now - sl->windowStartUs) : 0;
      const bool auBurst = (size > sl->peakAuBytes * 2u && size >= 262144u);
      if (elapsed >= 500000ull || auBurst) {
        uint32_t newFps = sl->fps;
        if (elapsed >= 500000ull) {
          uint64_t m = (uint64_t(sl->windowFrames) * 1000000ull + elapsed / 2ull) / elapsed;
          if (m < 30ull) m = 30ull;
          if (m > 240ull) m = 240ull;
          newFps = uint32_t(m);
          if (sl->windowMaxAu > sl->peakAuBytes) sl->peakAuBytes = sl->windowMaxAu;
          sl->windowStartUs = now;
          sl->windowFrames = 0;
          sl->windowMaxAu = 0;
        } else if (size > sl->peakAuBytes) {
          sl->peakAuBytes = size;
        }
        sl->fps = newFps;
        sl->pixelsPerSec = uint64_t(sl->codedW) * sl->codedH * newFps;
        sl->freqHz = irisCalcFreqHz(sl->codedW, sl->codedH, newFps, sl->peakAuBytes, sl->isEncode);
        unsigned active = 0;
        uint64_t totalFreqHz = 0, totalPps = 0, maxPixels = 0;
        const unsigned candOpp = computeDesiredOppLocked(active, totalFreqHz, totalPps, maxPixels);
        const unsigned curOpp = __atomic_load_n(&gLastSetOpp, __ATOMIC_ACQUIRE);
        wantOppUpdate = (candOpp > curOpp) || (elapsed >= 500000ull && candOpp != curOpp);
      }
    }
    IOLockUnlock(gNativeLock);
    if (wantOppUpdate && gCoreLock) {
      IOLockLock(gCoreLock);
      updateCoreOppLocked();
      IOLockUnlock(gCoreLock);
    }
  }
  return rc;
}
extern "C" int piano_video_native_poll(uint32_t sid,native::Frame *frame)
{
  NativeOwner *owner = acquireDecOwner(sid);
  if (!frame || !owner) return -22;
  NativeOwner &o = *owner;
  const uint32_t wd = __atomic_load_n(&gIrisIrq.watchdog, __ATOMIC_ACQUIRE);
  if (wd) o.core.watchdogSeen |= wd;
  if (__atomic_load_n(&gIrisIrq.stormed, __ATOMIC_ACQUIRE) &&
      !__atomic_exchange_n(&gIrisIrq.stormLogged, 1u, __ATOMIC_ACQ_REL)) {
    note("irq: SPI %u storm guard tripped (count %llu spurious %llu); line disabled, progress-timeout fallback only",
         kIrisSpi, (unsigned long long)__atomic_load_n(&gIrisIrq.count, __ATOMIC_RELAXED),
         (unsigned long long)__atomic_load_n(&gIrisIrq.spurious, __ATOMIC_RELAXED));
  }
  const int rc = o.tx.pump();
  if (rc) return rc;
  if (o.core.mem.uc) {
    const uint32_t h = hfi::qhdr(hfi::kMsgq);
    if (o.core.mem.ld(h + hfi::kQRead) != o.core.mem.ld(h + hfi::kQWrite)) irisWake();
  }
  if (frame->memory) return 1;
  session::SelfTest<Bringup<KernelHw>>::OutputFrame f;
  if (!o.tx.popOutput(f)) return 1;
  if (f.index == ~0u) {
    frame->memory = nullptr; frame->cpu = nullptr; frame->length = 0; frame->iova = 0;
    frame->token = f.token; frame->index = ~0u; frame->noOutput = true; frame->zeroCopySlot = -1;
    frame->layout = native::Layout{};
    frame->layout.codec = o.config.format();
    frame->layout.bitdepth = o.config.depth;
    frame->layout.format = o.config.pixelFormat();
    return 0;
  }
  auto *b = o.layout.find(session::Raw, f.index);
  if (!b || b->queued || b->pendingRelease || b->readonly || o.loans[f.index]) return kErrHfi;
  const unsigned slotIdx = unsigned(b - o.layout.buf);
  IOBufferMemoryDescriptor *rawMem = slotIdx < session::kSlots ? o.backing.slotMem[slotIdx] : nullptr;
  if (!rawMem || !b->cpu) return kErrHfi;
  auto *loan = IOSubMemoryDescriptor::withSubRange(rawMem, 0, b->size, kIODirectionInOut);
  if (!loan) return kErrNoMemory;
  o.loans[f.index] = loan;
  frame->memory = loan; frame->cpu = b->cpu; frame->length = b->size;
  frame->iova = b->iova(); frame->token = f.token; frame->index = f.index; frame->zeroCopySlot = f.zeroCopySlot;
  const auto &l = o.layout; const auto &psc = o.tx.psc;
  const uint32_t width = l.geo.width, height = l.geo.height, stride = l.geo.stride, scanlines = l.geo.scanlines;
  const uint32_t pixelBytes = o.config.depth == 10 ? 2 : 1;
  frame->layout.width = o.config.s.width; frame->layout.height = o.config.s.height;
  frame->layout.codedWidth = width; frame->layout.codedHeight = height;
  frame->layout.cropLeft = psc.crop[0] >> 16; frame->layout.cropTop = psc.crop[0] & 65535;
  frame->layout.stride = stride; frame->layout.scanlines = scanlines;
  frame->layout.yOffset = frame->layout.cropTop * stride + frame->layout.cropLeft * pixelBytes;
  frame->layout.uvOffset = l.uvOffset() + (frame->layout.cropTop / 2) * stride + frame->layout.cropLeft * pixelBytes;
  frame->layout.bytes = l.rawBytes(); frame->layout.codec = o.config.format();
  frame->layout.bitdepth = o.config.depth; frame->layout.format = o.config.pixelFormat();
  frame->layout.rawCount = o.tx.rawQueueCount();
  frame->noOutput = !f.bytes;
  return 0;
}
struct ZeroCopyPin {
  IOMemoryDescriptor *md = nullptr;
};
static void freeZeroCopyPin(void *h)
{
  auto *pin = static_cast<ZeroCopyPin *>(h);
  if (!pin) return;
  if (pin->md) {
    pin->md->complete();
    pin->md->release();
  }
  delete pin;
}
extern "C" bool piano_video_native_layout(uint32_t sid, native::Layout *out)
{
  NativeOwner *owner = acquireDecOwner(sid);
  if (!out || !owner || !owner->tx.rawStarted) return false;
  NativeOwner &o = *owner;
  const auto &l = o.layout;
  const auto &psc = o.tx.psc;
  const uint32_t pixelBytes = o.config.depth == 10 ? 2 : 1;
  out->width = o.config.s.width;
  out->height = o.config.s.height;
  out->codedWidth = l.geo.width;
  out->codedHeight = l.geo.height;
  out->cropLeft = psc.crop[0] >> 16;
  out->cropTop = psc.crop[0] & 65535;
  out->stride = l.geo.stride;
  out->scanlines = l.geo.scanlines;
  out->yOffset = out->cropTop * out->stride + out->cropLeft * pixelBytes;
  out->uvOffset = l.uvOffset() + (out->cropTop / 2) * out->stride + out->cropLeft * pixelBytes;
  out->bytes = l.rawBytes();
  out->codec = o.config.format();
  out->bitdepth = o.config.depth;
  out->format = o.config.pixelFormat();
  out->rawCount = o.tx.rawQueueCount();
  return true;
}
extern "C" bool piano_video_native_zerocopy_init(uint32_t sid)
{
  NativeOwner *owner = acquireDecOwner(sid);
  if (!gCoreLock || !owner) return false;
  IOLockLock(gCoreLock);
  bool ok = false;
  if (owner->tx.rawStarted && !gSystemSleeping && !owner->core.residentCollapsed) {
    const uint32_t rawBytes = owner->layout.rawBytes();
    const auto &w = owner->core.extSlots.window;
    const uint32_t aligned = uint32_t((uint64_t(rawBytes) + 4095ull) & ~4095ull);
    if (w.count && w.stride >= aligned) ok = true;
    else if (owner->core.extSlots.activeCount() == 0) ok = owner->core.configureExternalBuffers(rawBytes);
    else ok = true;
  }
  IOLockUnlock(gCoreLock);
  return ok;
}
extern "C" int piano_video_native_zerocopy_bind(uint32_t sid, IOMemoryDescriptor *md, uint64_t offset,
                                                uint32_t bytes, uint32_t *outIova, int *outSlot)
{
  NativeOwner *owner = acquireDecOwner(sid);
  if (!gCoreLock || !owner || !md || !bytes || (bytes & 4095u) ||
      (offset & 4095u) || !outIova || !outSlot)
    return -22;
  NativeOwner &o = *owner;
  IOLockLock(gCoreLock);
  if (gSystemSleeping || o.core.residentCollapsed) {
    IOLockUnlock(gCoreLock);
    return kErrNoMemory;
  }
  const uint32_t rawBytes = o.layout.rawBytes();
  const uint32_t aligned = uint32_t((uint64_t(rawBytes) + 4095ull) & ~4095ull);
  if ((!o.core.extSlots.window.count || (o.core.extSlots.activeCount() == 0 && o.core.extSlots.window.stride < aligned)) && rawBytes)
    (void)o.core.configureExternalBuffers(rawBytes);
  const int hitRc = o.core.tryExternalBufferHit(md, offset, bytes, outIova, outSlot, sid);
  IOLockUnlock(gCoreLock);
  if (hitRc == kOk) return 0;
  if (hitRc != kErrNoMemory) return hitRc;
  if (offset > md->getLength() || bytes > md->getLength() - offset) return -22;
  if (md->prepare() != kIOReturnSuccess) return kErrNoMemory;
  const unsigned pageCount = bytes / 4096u;
  uint64_t *pages = static_cast<uint64_t *>(IOMalloc(uint64_t(pageCount) * sizeof(uint64_t)));
  if (!pages) {
    md->complete();
    return kErrNoMemory;
  }
  bool ok = true;
  for (unsigned i = 0; ok && i < pageCount;) {
    IOByteCount seg = 0;
    const uint64_t pa = md->getPhysicalSegment(offset + 4096ull * i, &seg, kIOMemoryMapperNone);
    if (seg < 4096 || (pa & 4095)) { ok = false; break; }
    unsigned run = uint32_t(seg / 4096);
    if (run > pageCount - i) run = pageCount - i;
    for (unsigned k = 0; k < run; ++k) {
      const uint64_t p = pa + 4096ull * k;
      if (!managedPage(p)) { ok = false; break; }
      pages[i + k] = p;
    }
    i += run;
  }
  ZeroCopyPin *pin = ok ? new ZeroCopyPin{} : nullptr;
  if (!ok || !pin) {
    IOFree(pages, uint64_t(pageCount) * sizeof(uint64_t));
    if (pin) delete pin;
    md->complete();
    return ok ? kErrNoMemory : -22;
  }
  md->retain();
  pin->md = md;
  bool handleOwned = false;
  IOLockLock(gCoreLock);
  int rc = kErrNoMemory;
  if (!gSystemSleeping && !o.core.residentCollapsed) {
    if ((!o.core.extSlots.window.count || (o.core.extSlots.activeCount() == 0 && o.core.extSlots.window.stride < aligned)) && rawBytes)
      (void)o.core.configureExternalBuffers(rawBytes);
    rc = o.core.importExternalBuffer(md, offset, bytes, pages, pageCount, pin,
                                     outIova, outSlot, freeZeroCopyPin, &handleOwned, sid);
  }
  IOLockUnlock(gCoreLock);
  IOFree(pages, uint64_t(pageCount) * sizeof(uint64_t));
  if (rc && !handleOwned) {
    md->complete();
    pin->md->release();
    delete pin;
  }
  return rc;
}
extern "C" void piano_video_native_zerocopy_release_inflight(uint32_t sid, int slot)
{
  NativeOwner *owner = acquireDecOwner(sid);
  if (!gCoreLock || !owner) return;
  IOLockLock(gCoreLock);
  if (slot >= 0 && owner->core.extSlots.entries[slot].sessionId == sid)
    (void)owner->core.releaseExternalBufferInFlight(slot);
  IOLockUnlock(gCoreLock);
}
extern "C" int piano_video_native_raw_free_index(uint32_t sid)
{
  NativeOwner *owner = acquireDecOwner(sid);
  return owner ? owner->tx.findFreeRaw() : -22;
}
extern "C" int piano_video_native_raw_requeue(uint32_t sid, uint32_t index, uint32_t extIova, int extSlot)
{
  NativeOwner *owner = acquireDecOwner(sid);
  if (!owner || index >= stream::Raws) return -22;
  return owner->tx.requeueRaw(index, extIova, extSlot);
}
extern "C" int piano_video_native_frame_release_ext(uint32_t sid, native::Frame *frame,
                                                    uint32_t nextExtIova, int nextSlot, bool requeue)
{
  NativeOwner *owner = acquireDecOwner(sid);
  if (!frame || !owner) return -22;
  NativeOwner &o = *owner;
  if (frame->index == ~0u && !frame->memory && frame->noOutput) {
    const uint64_t tok = frame->token; *frame = native::Frame{};
    return o.tx.ledger.retire(tok) ? 0 : -22;
  }
  if (!frame->memory || frame->index >= stream::Raws) return -22;
  if (o.loans[frame->index] != frame->memory) return -22;
  const auto index = frame->index; const auto token = frame->token; const int oldSlot = frame->zeroCopySlot;
  o.loans[index]->release(); o.loans[index] = nullptr; *frame = native::Frame{};
  if (oldSlot >= 0 && (!requeue || oldSlot != nextSlot)) {
    IOLockLock(gCoreLock);
    (void)o.core.releaseExternalBufferInFlight(oldSlot);
    IOLockUnlock(gCoreLock);
  }
  return o.tx.releaseOutput(index, token, nextExtIova, nextSlot, requeue);
}
extern "C" int piano_video_native_frame_release(uint32_t sid, native::Frame *frame)
{
  return piano_video_native_frame_release_ext(sid, frame, 0, -1, true);
}
extern "C" void piano_video_native_cancel(uint32_t sid)
{
  if (NativeOwner *owner = acquireDecOwner(sid)) owner->tx.cleanup = true;
}
extern "C" int piano_video_native_drain(uint32_t sid)
{
  NativeOwner *owner = acquireDecOwner(sid);
  return owner ? owner->tx.beginDrain() : -22;
}
extern "C" int piano_video_native_drain_status(uint32_t sid, uint64_t *noOutputToken)
{
  NativeOwner *owner = acquireDecOwner(sid);
  if (!owner) return -22;
  auto &tx = owner->tx;
  const int status = tx.drainStatus();
  if (status != 2) return status;
  if (tx.outputCount || !tx.ledger.loansEmpty()) return 0;
  for (auto &f : tx.ledger.frames) if (f.phase == stream::Phase::Submitted) {
    if (!noOutputToken) return -22;
    *noOutputToken = f.token;
    return tx.retireNoOutput(f.token) ? kErrHfi : 2;
  }
  return 0;
}

__attribute__((noinline)) static int closeDecSessionCore(uint32_t sid, NativeOwner *owner, bool loans, bool &held) {
  int rc = 0;
  const int coreRc = owner->core.rep.error ? owner->core.rep.error :
                     owner->core.watchdogSeen ? kErrWatchdog :
                     owner->core.rep.fsr ? kErrFault :
                     owner->core.quarantineReason;
  const int sessionRc = owner->error ? owner->error : owner->tx.r.error;
  bool recovered = false;
  if (!coreRc && owner->residentCleanReject && !owner->prepared && !owner->attempted) {
    rc = 0; recovered = true;
  } else if (!coreRc && !sessionRc && owner->attempted) {
    owner->tx.ledger.cancel();
    rc = owner->tx.shutdown(true);
    note("V6 ownership session %08x input-reuse %u raw-reuse %u high-water %u cancelled %u loans %u zc-hits %llu zc-misses %llu",
         sid, owner->tx.ledger.inputReuse, owner->tx.ledger.rawReuse, owner->tx.ledger.highWater,
         owner->tx.ledger.cancelled, unsigned(loans),
         (unsigned long long)owner->core.extSlots.hits, (unsigned long long)owner->core.extSlots.misses);
  } else if (!coreRc && sessionRc && owner->prepared && owner->attempted && owner->tx.sessionRecoverable()) {
    owner->tx.ledger.cancel();
    const int closeRc = owner->tx.shutdown(true, true);
    if (!closeRc && (!owner->tx.openSent || owner->tx.r.closed) && !owner->tx.coreFatal &&
        !owner->core.watchdogSeen && !owner->core.rep.fsr) {
      rc = 0; recovered = true;
      note("V9c cycle end reason session-error-recovered session %08x error %d close 0", sid, sessionRc);
    } else {
      rc = closeRc ? closeRc : sessionRc;
    }
  } else {
    rc = coreRc ? coreRc : sessionRc;
  }

  IOLockLock(gCoreLock);
  owner->core.rxRouter.unregisterSession(sid);
  const bool fwQuiesced = !owner->core.pst.on || !owner->core.fst.loaded ||
                          !owner->tx.rawStarted || owner->tx.r.stopRaw || owner->tx.r.closed;
  if (!owner->core.quarantineReason || !owner->core.pst.on) {
    const int zcRc = owner->core.unbindSessionExternalBuffers(sid, freeZeroCopyPin, fwQuiesced);
    if (zcRc && !rc) rc = zcRc;
  } else {
    owner->core.extSlots.leaked += owner->core.extSlots.activeCountForSession(sid);
  }
  if (!rc) {
    const int uRc = owner->core.unmapSessionArena(owner->backing.iovaBase, owner->backing.arenaBytes);
    if (uRc) rc = uRc;
    else (void)owner->core.iovaAllocator.free(owner->backing.iovaBase, owner->backing.arenaBytes);
  }
  if (owner->core.activeSessions > 0) --owner->core.activeSessions;
  if (rc) {
    nativeSnapshot(*owner, false);
    if (!owner->core.quarantineReason) owner->core.quarantineReason = rc;
    if (owner->core.activeSessions == 0) {
      irisIrqDisable(owner->core);
      if (!owner->core.teardownRc) (void)owner->core.teardown();
    }
  } else if (owner->prepared && !recovered) {
    updateCoreOppLocked();
  }
  held = owner->core.dmaHeld;
  gPreviousNative = owner->tx.observation();
  gPreviousNative.closeRc = rc; gPreviousNative.teardownRc = owner->core.teardownRc; gPreviousNative.dmaHeld = held;
  note("V6 native close session %08x result %d ETB %u EBD %u PSC %u decoded %u CLOSE %u active-left %u",
       sid, rc, owner->tx.r.etb, owner->tx.r.ebd, owner->tx.r.psc, owner->tx.r.decoded,
       unsigned(owner->tx.r.closed), owner->core.activeSessions);
  IOLockUnlock(gCoreLock);
  return rc;
}

extern "C" int piano_video_native_close(uint32_t sid)
{
  if (!gNativeLock) return -45;
  IOLockLock(gNativeLock);
  SessionSlot *sl = findSlotLocked(sid);
  NativeOwner *owner = sl ? sl->dec : nullptr;
  bool loans = false;
  if (owner) for (auto *p : owner->loans) loans |= (p != nullptr);
  const int start = gNativeState.closing(sid, loans);
  IOLockUnlock(gNativeLock);
  if (start) return start;
  int rc = 0;
  bool held = gBringup.dmaHeld;
  if (owner) {
    rc = closeDecSessionCore(sid, owner, loans, held);
    if (!rc) {
      gHw.freeSessionBacking(owner->backing);
      delete owner;
    } else note("V9c cycle quarantined session %08x status %d dma-held %u", sid, rc, unsigned(held));
  } else {
    rc = gBringup.quarantineReason;
    note("V5 native close session %08x result %d no-input 1 firmware-open %u DMA %u", sid, rc, unsigned(gBringup.firstHfi), unsigned(held));
  }
  IOLockLock(gNativeLock);
  clearSlotLocked(sid);
  gNativeState.closed(sid, rc && held, rc);
  IOLockUnlock(gNativeLock);
  return rc;
}

extern "C" uint32_t piano_video_native_event_seq(void)
{
  return __atomic_load_n(&gIrisIrq.eventGen, __ATOMIC_SEQ_CST);
}

extern "C" void piano_video_native_wake(void)
{
  irisWake();
}

extern "C" int piano_video_native_wait(uint32_t seen, uint64_t deadlineUs)
{
  IrisIrq &q = gIrisIrq;
  if (__atomic_load_n(&q.eventGen, __ATOMIC_SEQ_CST) != seen) return 0;
  if (deadlineUs == UINT64_MAX) {
    assert_wait(reinterpret_cast<event_t>(uintptr_t(&q.eventGen)), THREAD_ABORTSAFE);
  } else {
    const uint64_t nowAbs = mach_absolute_time();
    uint64_t nowNs = 0;
    absolutetime_to_nanoseconds(nowAbs, &nowNs);
    const uint64_t nowU = nowNs / 1000;
    if (nowU >= deadlineUs) return 1;
    uint64_t waitNs = (deadlineUs - nowU) * 1000;
    if (waitNs > 50000000ull) waitNs = 50000000ull;
    uint64_t dlAbs = 0;
    nanoseconds_to_absolutetime(waitNs, &dlAbs);
    assert_wait_deadline(reinterpret_cast<event_t>(uintptr_t(&q.eventGen)), THREAD_ABORTSAFE, nowAbs + dlAbs);
  }
  if (__atomic_load_n(&q.eventGen, __ATOMIC_SEQ_CST) != seen) {
    clear_wait(current_thread(), THREAD_AWAKENED);
    return 0;
  }
  const wait_result_t wr = thread_block(THREAD_CONTINUE_NULL);
  if (wr == THREAD_TIMED_OUT) return 1;
  return wr == THREAD_INTERRUPTED ? -4 : 0;
}

extern "C" uint64_t piano_video_native_deadline_us(uint32_t sid)
{
  NativeOwner *owner = acquireDecOwner(sid);
  return owner ? owner->tx.deadline : UINT64_MAX;
}

extern "C" uint64_t piano_video_native_irq_count(void)
{
  return __atomic_load_n(&gIrisIrq.count, __ATOMIC_RELAXED);
}

extern "C" int piano_video_native_enc_prepare(uint32_t sid, const session::EncParams *params)
{
  if (!piano_video_native_ready() || !params) return -22;
  session::EncGeometry geom;
  if (!geom.configure(params->width, params->height, params->stage1,
                      params->rateControl == 2 || params->rateControl == 3, params->hevc, params->bitDepth))
    return -22;
  IOLockLock(gNativeLock);
  const bool ours = gNativeState.owns(sid) && findSlotLocked(sid) == nullptr;
  IOLockUnlock(gNativeLock);
  if (!ours || !gCoreLock) return !ours ? -22 : -45;
  IOLockLock(gCoreLock);
  if (gSystemSleeping) {
    IOLockUnlock(gCoreLock);
    note("V11 sleep deferred enc session %08x prepare while sleeping", sid);
    return -35;
  }
  auto *owner = new NativeEncOwner;
  if (!owner) { IOLockUnlock(gCoreLock); return kErrNoMemory; }
  owner->tx.demuxReadFn = lockedHfiDemuxRead;
  owner->tx.lockedSendFn = lockedHfiSend;
  owner->tx.lockedDiagFn = lockedEncFwDiag;
  owner->tx.lockedFaultFn = lockedEncCheckFault;
  owner->tx.chunkedBacking = true;

  const uint32_t encFps = params->fps ? params->fps : 30u;
  const uint64_t pps = uint64_t(geom.codedWidth) * geom.codedHeight * encFps;
  const uint64_t freqHz = irisCalcFreqHz(geom.codedWidth, geom.codedHeight, encFps, 0u, true);
  int rc = 0;
  bool resident = false, cleanReject = false;
  if (!session::populateEncLayout(owner->layout, geom)) {
    rc = kErrNoMemory;
    cleanReject = (!__atomic_load_n(&gBringup.watchdogSeen, __ATOMIC_ACQUIRE) &&
                   !gBringup.rep.fsr && !gBringup.quarantineReason);
  } else {
    IOLockLock(gNativeLock);
    setSlotLocked(sid, true, nullptr, owner, geom.codedWidth, geom.codedHeight, encFps, pps, freqHz, nowUs());
    IOLockUnlock(gNativeLock);
    rc = prepareCoreForSession(owner->backing, owner->layout, sid, owner->rxInbox, true, pps, resident, cleanReject);
    if (rc) {
      IOLockLock(gNativeLock);
      clearSlotLocked(sid);
      IOLockUnlock(gNativeLock);
      if (!cleanReject) {
        if (!gBringup.quarantineReason) gBringup.quarantineReason = rc;
        if (gBringup.activeSessions == 0) {
          irisIrqDisable(gBringup);
          if (!gBringup.teardownRc) (void)gBringup.teardown();
        }
      }
    }
  }
  owner->residentCleanReject = cleanReject;
  IOLockUnlock(gCoreLock);

  owner->prepared = (rc == 0);
  nativeStartTrace(owner->core, sid, resident, rc);
  if (!rc) {
    owner->tx.arena = owner->backing.arena;
    owner->attempted = true;
    rc = owner->tx.start(sid, *params);
    if (!rc) {
      IOLockLock(gNativeLock);
      gNativeState.start(sid);
      IOLockUnlock(gNativeLock);
      note("V11 native enc ready session %08x %ux%u iova %08x layout %u backing %u resident %u",
           sid, params->width, params->height, owner->backing.iovaBase,
           owner->layout.bytes, owner->backing.arenaBytes, unsigned(resident));
    }
  }
  if (rc) {
    owner->error = rc;
    if (!owner->prepared) delete owner;
  }
  return rc;
}

extern "C" int piano_video_native_enc_acquire_input(uint32_t sid, uint32_t *index, uint8_t **cpu, uint32_t *capacity)
{
  NativeEncOwner *owner = acquireEncOwner(sid);
  if (!index || !cpu || !capacity || !owner) return -22;
  return owner->tx.acquireInput(*index, *cpu, *capacity);
}

extern "C" void piano_video_native_enc_abort_input(uint32_t sid, uint32_t index)
{
  if (NativeEncOwner *owner = acquireEncOwner(sid)) owner->tx.abortInput(index);
}

extern "C" int piano_video_native_enc_submit_input(uint32_t sid, uint32_t index, uint64_t token, bool forceKeyFrame,
                                                   uint32_t dynamicBitrate, int32_t dynamicGop, uint32_t dynamicColorInfo)
{
  NativeEncOwner *owner = acquireEncOwner(sid);
  if (!owner) return -22;
  return owner->tx.submitInput(index, token, forceKeyFrame, dynamicBitrate, dynamicGop, dynamicColorInfo);
}

extern "C" int piano_video_native_enc_poll(uint32_t sid, native::EncOutput *out)
{
  NativeEncOwner *owner = acquireEncOwner(sid);
  if (!owner) return -22;
  auto &o = *owner;
  const uint32_t wd = __atomic_load_n(&gIrisIrq.watchdog, __ATOMIC_ACQUIRE);
  if (wd) __atomic_fetch_or(&o.core.watchdogSeen, wd, __ATOMIC_ACQ_REL);
  const int rc = o.tx.pump();
  if (rc) return rc;
  if (!out) return 1;
  session::EncOutput f;
  if (!o.tx.popOutput(f)) return 1;
  const auto *b = o.layout.find(session::Bitstream, f.index);
  if (!b || !b->cpu || f.offset > b->capacity || f.bytes > b->capacity - f.offset) {
    o.error = o.tx.fail(kErrHfi, session::enc_hfi::kCmdBuffer, 0, session::enc_hfi::kPortBitstream);
    return o.error;
  }
  out->cpu = b->cpu + f.offset;
  out->bytes = f.bytes;
  out->index = f.index;
  out->flags = f.flags;
  out->token = f.token;
  return 0;
}

extern "C" int piano_video_native_enc_release_output(uint32_t sid, uint32_t index)
{
  NativeEncOwner *owner = acquireEncOwner(sid);
  return owner ? owner->tx.releaseOutput(index) : -22;
}

extern "C" void piano_video_native_enc_cancel(uint32_t sid)
{
  if (NativeEncOwner *owner = acquireEncOwner(sid)) owner->tx.cleanup = true;
}

extern "C" int piano_video_native_enc_close(uint32_t sid)
{
  if (!gNativeLock || !gCoreLock) return -45;
  IOLockLock(gNativeLock);
  SessionSlot *sl = findSlotLocked(sid);
  NativeEncOwner *owner = sl ? sl->enc : nullptr;
  const int start = gNativeState.closing(sid, false);
  IOLockUnlock(gNativeLock);
  if (start) return start;
  int rc = 0;
  bool held = false;
  bool wasPrepared = false;
  auto readCoreRcLocked = [](const Bringup<KernelHw> &core) -> int {
    return core.rep.error ? core.rep.error :
           __atomic_load_n(&core.watchdogSeen, __ATOMIC_ACQUIRE) ? kErrWatchdog :
           core.rep.fsr ? kErrFault :
           core.quarantineReason;
  };
  if (owner) {
    wasPrepared = owner->prepared;
    IOLockLock(gCoreLock);
    const int coreRc = readCoreRcLocked(owner->core);
    IOLockUnlock(gCoreLock);
    const int sessionRc = owner->error ? owner->error : owner->tx.stats.error;
    bool recovered = false;
    if (!coreRc && owner->residentCleanReject && !owner->prepared && !owner->attempted) {
      rc = 0; recovered = true;
      note("V11 enc cycle end reason resident-layout-rejected session %08x error %d close 0", sid, sessionRc);
    } else if (!coreRc && !sessionRc && owner->attempted) {
      rc = owner->tx.shutdown();
    } else if (!coreRc && sessionRc && owner->prepared &&
               (!owner->attempted || owner->tx.sessionRecoverable())) {
      const int closeRc = owner->attempted ? owner->tx.shutdown(true) : 0;
      if (!closeRc && (!owner->tx.stats.opened || owner->tx.stats.closeAck) &&
          !owner->tx.coreFatal && owner->tx.checkLiveFault() == 0) {
        rc = 0; recovered = true;
        note("V11 enc cycle end reason session-error-recovered session %08x error %d close 0", sid, sessionRc);
      } else {
        rc = closeRc ? closeRc : sessionRc;
      }
    } else {
      rc = coreRc ? coreRc : sessionRc;
    }
    IOLockLock(gCoreLock);
    const int coreRcAfter = readCoreRcLocked(owner->core);
    if (!rc && coreRcAfter) {
      rc = coreRcAfter;
      recovered = false;
    }
    owner->core.rxRouter.unregisterSession(sid);
    if (!rc && owner->prepared) {
      const int uRc = owner->core.unmapSessionArena(owner->backing.iovaBase, owner->backing.arenaBytes);
      if (uRc) rc = uRc;
      else (void)owner->core.iovaAllocator.free(owner->backing.iovaBase, owner->backing.arenaBytes);
    }
    if (owner->prepared && owner->core.activeSessions > 0) --owner->core.activeSessions;
    if (rc) {
      if (!owner->core.quarantineReason) owner->core.quarantineReason = rc;
      if (owner->core.activeSessions == 0) {
        irisIrqDisable(owner->core);
        if (!owner->core.teardownRc) (void)owner->core.teardown();
      }
    }
    held = owner->core.dmaHeld;
    note("V11 native enc close session %08x result %d recovered %u raw %u/%u bs %u/%u active-left %u",
         sid, rc, unsigned(recovered), owner->tx.stats.rawQueued, owner->tx.stats.rawDone,
         owner->tx.stats.bsQueued, owner->tx.stats.bsDone, owner->core.activeSessions);
    IOLockUnlock(gCoreLock);
    if (!rc) {
      gHw.freeSessionBacking(owner->backing);
      delete owner;
    }
  } else {
    IOLockLock(gCoreLock);
    rc = gBringup.quarantineReason;
    held = gBringup.dmaHeld;
    IOLockUnlock(gCoreLock);
  }
  IOLockLock(gNativeLock);
  clearSlotLocked(sid);
  gNativeState.closed(sid, rc && held, rc);
  IOLockUnlock(gNativeLock);
  if (!rc && wasPrepared && gCoreLock) {
    IOLockLock(gCoreLock);
    updateCoreOppLocked();
    IOLockUnlock(gCoreLock);
  }
  return rc;
}

extern "C" uint64_t piano_video_native_enc_deadline_us(uint32_t sid)
{
  NativeEncOwner *owner = acquireEncOwner(sid);
  return owner ? owner->tx.deadlineUs() : UINT64_MAX;
}

// ------------------------------------------------------------------------------------------------------------ the service
void pianoVideoExtraRamSysctl();
extern "C" void piano_video_av1_gate_b_test(char *out, size_t cap)
{
  if (out && cap) snprintf(out, cap, "V11 native AV1 runs via VideoToolbox (av1-probe deprecated)\n");
}

class PianoVideo : public IOService {
  OSDeclareDefaultStructors(PianoVideo)
  void run();
  void bringup();
  static void thread(void *self, wait_result_t);

 public:
  IOService *probe(IOService *provider, SInt32 *score) override;
  bool start(IOService *provider) override;
  void stop(IOService *provider) override;
  IOReturn setPowerState(unsigned long state, IOService *device) override;
};

OSDefineMetaClassAndStructors(PianoVideo, IOService)

IOService *PianoVideo::probe(IOService *provider, SInt32 *score)
{
  readArgs();
  const bool vt = bootArg("piano-video-vt", 0) != 0;
  if ((!gArgs.level && !vt) || !OSDynamicCast(IOPlatformExpertDevice, provider)) return nullptr;
  return IOService::probe(provider, score);
}

bool PianoVideo::start(IOService *provider)
{
  if (!IOService::start(provider)) return false;
  if (gArgs.level == 6) {
    gNativeLock = IOLockAlloc();
    gCoreLock = IOLockAlloc();
    if (!gNativeLock || !gCoreLock) {
      if (gCoreLock) { IOLockFree(gCoreLock); gCoreLock = nullptr; }
      if (gNativeLock) { IOLockFree(gNativeLock); gNativeLock = nullptr; }
      return false;
    }
    gVideoService=this;
    gBringup.dma.session = true;
    gBringup.dma.arenaBytes = 0;
    if (!bootArg("piano-video-vt", 0)) {
      note("V11 boot core reservation skipped: piano-video-vt=0, no session can open");
    } else if ((gBringup.dmaHeld = gHw.dmaAllocCore(gBringup.dma))) {
      gHw.dmaOwners("core-ready");
      note("V11 boot core-only DMA ready (no session arena allocated at idle)");
    } else {
      note("V11 boot core reservation failed no-decoders 1");
    }
    note("V6 bounded streaming ready level 6 multi-session credits8 inputs2 RAW-reuse coherent 1");
    note("V6c completion disposition AVC-known NOSHOW40 ancillary-ignored finish-sticky");
    note("V6f first-timeout snapshot armed passive console IORegistry before-cleanup");
    note("V8 bounded AVC High geometry1920x1080 aperture256 Ncap16 scratch4");
    note("V9 HEVC Main/Main10 geometry3840x2160 aperture-layout max768 Ncap10 P010 sync8s candidate-unqualified");
    note("V9e HEVC layout-sized backing round2MiB AVC256 unchanged quarantine-preserved");
    note("V9c native-failure quarantine no-reopen no-cleanup-MMIO owning-task identity");
    note("V11 multi-session admission 8K AVC/HEVC/VP9/AV1 arena-1532MiB tight-dpb quarantine-preserved");
  }
  pianoVideoExtraRamSysctl();
  const int vt = piano_video_vt_attach();
  note("vt attach: piano-video-vt=%u result=%d", bootArg("piano-video-vt", 0) ? 1 : 0, vt);
  note("start: piano-video=%u cc=%u smmu=%u carveout=%u delay=%u repeat=%u samples=%u (Iris %#llx, VIDEO_CC %#llx, SPI %u, streams "
       "%#x/%#x, carveout %#llx)",
       gArgs.level, gArgs.cc, gArgs.smmu, gArgs.carveout, gArgs.delay, gArgs.repeat, gArgs.samples, (unsigned long long)kIris,
       (unsigned long long)kVideoCc, kIrisSpi, kStreamFirst, kStreamSecond, (unsigned long long)kCarveout);
  if (gArgs.level > 6) note("piano-video=%u: the highest level is 6; running the survey only", gArgs.level);
  if (gArgs.level >= 2 && gArgs.level <= 5)
    note("levels 2-4: cycles=%u hold-ms=%u idle-ms=%u resumes=%u unload=%u stop=%u mmcx-floor=%#x", gArgs.cycles, gArgs.holdMs,
         gArgs.idleMs, gArgs.resumes, gArgs.unload, gArgs.stop, gArgs.mmcxFloor);
  if (gArgs.level != 6) note("level 1: loads only, nothing written");
  setProperty("piano-video", gArgs.level, 32);
  if (gArgs.level == 6) {
    gPmJoined = (pianopower::join(this) == kIOReturnSuccess);
    note("sleep: PM tree %s", gPmJoined ? "joined" : "failed");
  }
  if (!gArgs.level || gArgs.level == 6) return true;
  thread_t t = nullptr;
  if (kernel_thread_start(&PianoVideo::thread, this, &t) != KERN_SUCCESS) {
    stage(-1, "no thread");
    return true;
  }
  thread_deallocate(t);
  return true;
}

void PianoVideo::stop(IOService *provider)
{
  if (gPmJoined) {
    PMstop();
    gPmJoined = false;
  }
  IOService::stop(provider);
}

IOReturn PianoVideo::setPowerState(unsigned long state, IOService *)
{
  if (gArgs.level != 6 || !gCoreLock) return pianopower::kAckNow;
  IOLockLock(gCoreLock);
  if (state == pianopower::kOff) {
    gSystemSleeping = true;
    int rc = kOk;
    if (gBringup.firstHfi && !gBringup.residentCollapsed && !gBringup.quarantineReason && gBringup.activeSessions == 0) {
      irisIrqDisable(gBringup);
      rc = gBringup.suspendResident(freeZeroCopyPin);
      if (rc != kOk && !gBringup.residentCollapsed && gBringup.domainPowerReady()) irisIrqEnable();
    }
    note("sleep: kOff resident=%u collapsed=%u zc-active=%u rc=%d", unsigned(gBringup.firstHfi),
         unsigned(gBringup.residentCollapsed), gBringup.extSlots.activeCount(), rc);
  } else {
    gSystemSleeping = false;
    int rc = kOk;
    if (gBringup.activeSessions > 0 && gBringup.residentCollapsed) {
      rc = gBringup.resumeResident();
      if (!rc) irisIrqEnable();
      note("sleep: kOn active-session resume rc=%d", rc);
    } else {
      note("sleep: kOn lazy collapsed=%u", unsigned(gBringup.residentCollapsed));
    }
  }
  IOLockUnlock(gCoreLock);
  return pianopower::kAckNow;
}

void PianoVideo::thread(void *self, wait_result_t)
{
  thread_set_thread_name(current_thread(), "piano-video");
  static_cast<PianoVideo *>(self)->run();
}

void PianoVideo::run()
{
  if (gArgs.delay) {
    note("waiting %u s", gArgs.delay);
    IOSleep(gArgs.delay * 1000);
  }
  if (gArgs.level == 4 || gArgs.level == 5) {
    note("V3 survey deferred: c5 power precedes Iris MMIO and video TLB maintenance");
    bringup();
    unmapAll();
    return;
  }
  unsigned loads = 0;
  Clocks c;
  stage(1, "GCC video branches (read only)");
  surveyGcc(c, load, &loads);
  reportGcc(c);
  stage(2, gArgs.cc ? "VIDEO_CC behind GCC's video AHB (read only)" : "VIDEO_CC skipped (piano-video-cc=0)");
  surveyVideoCc(c, load, gArgs.cc, &loads);
  if (c.ccRead) reportVideoCc(c);
  note("gate: %s", c.why);
  Core r;
  if (c.controller) {
    stage(3, "the core's controller registers (and the codec's idle words when its domain is on), read only");
    r = surveyCore(c, load, &loads);
  } else {
    stage(3, "the core skipped: its gate is closed");
  }
  reportCore(c, r);
  const CoreState s = coreState(c, r);
  note("core: %s: %s", coreStateName(s), coreVerdict(s));
  SmmuSurvey m;
  if (gArgs.smmu) {
    stage(4, gArgs.smmu >= 2 ? "SMMU streams 0x1940-0x194f and their banks (read only)" : "SMMU streams 0x1940-0x194f (global pages, read only)");
    Sm8750AppsSmmuGuard guard(kDrv2Tag);
    if (!guard.held) { note("SMMU survey busy"); unmapAll(); return; }
    m = surveySmmu(gArgs.smmu, [](uint32_t off) { return load(kSmmu + off); });
    reportSmmu(m);
  }
  Carveout fw;
  if (gArgs.carveout) {
    stage(5, "the firmware carveout's first words (read only; memory XNU does not own)");
    fw = surveyCarveout(load, &loads);
    note("carveout %#llx: %08x %08x %08x %08x %08x %08x %08x %08x: %s", (unsigned long long)kCarveout, fw.words[0], fw.words[1],
         fw.words[2], fw.words[3], fw.words[4], fw.words[5], fw.words[6], fw.words[7], carveoutVerdict(fw));
  }
  char summary[240];
  summarize(c, r, m, summary, sizeof summary);
  setProperty("piano-video-survey", summary);
  note("summary: %s", summary);
  for (uint32_t i = 1; gArgs.repeat && i <= gArgs.samples; ++i) {
    IOSleep(gArgs.repeat * 1000);
    unsigned again = 0;
    const Clocks k = surveyClocks(load, gArgs.cc, &again);
    note("sample %u (+%u s): gcc ahb %08x axi0 %08x axi1 %08x; mvs0c gdsc %08x mvs0 gdsc %08x pll0 mode %08x mvs0 %08x", i, i * gArgs.repeat,
         k.gccAhb, k.gccAxi0, k.gccAxi1, k.mvs0cGdsc, k.mvs0Gdsc, k.pllMode, k.mvs0);
  }
  stage(6, "done");
  note("done: %llu MMIO loads, %llu stores; %u pages mapped, %u map failures", (unsigned long long)gLoads, (unsigned long long)gStores,
       gPageCount, gMapFailures);
  if (gArgs.level >= 2 && gArgs.level <= 5) bringup();
  unmapAll();   // the register pages only: V3's steady state keeps its UC region and table (KernelHw), and a later level maps again
}

void PianoVideo::bringup()
{
  Options o;
  o.level = gArgs.level;
  o.cycles = gArgs.cycles;
  o.holdMs = gArgs.holdMs;
  o.idleMs = gArgs.idleMs;
  o.resumes = gArgs.resumes;
  o.unload = gArgs.unload != 0;
  o.stop = int(gArgs.stop);
  o.mmcxFloor = gArgs.mmcxFloor;
  note("level %u: writes start here; every register write is logged the first time it is written", gArgs.level);
  const uint64_t loads0 = gLoads, stores0 = gStores;
  const int rc = gBringup.run(o);
  setProperty("piano-video-bringup", gBringup.rep.summary);
  note("bring-up: %s", gBringup.rep.summary);
  note("bring-up %s: %llu MMIO loads, %llu stores (%u distinct writes logged, %u repeats); %u pages mapped, %u map failures; DRV-2 "
       "requests %u",
       rc ? "FAILED" : "done", (unsigned long long)(gLoads - loads0), (unsigned long long)(gStores - stores0), gBringup.log.logged,
       gBringup.log.repeats, gPageCount, gMapFailures, gBringup.votes.requests);
}
