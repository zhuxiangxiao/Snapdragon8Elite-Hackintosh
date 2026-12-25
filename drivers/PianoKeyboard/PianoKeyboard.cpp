// SPDX-License-Identifier: BSD-2-Clause-Patent
// PianoKeyboard: the official Xiaomi Pad 8 Pro keyboard cover (pogo pins; keyboard, consumer keys, touchpad) for macOS 27 on piano
// (SM8750), native at EL1. The cover talks to a Nanosic WN8030 MCU on the tablet (Wn8030Piano.h): I2C client 0x4c on i2c@a98000
// (QUP1 SE6, pins gpio56 SDA / gpio57 SCL), interrupt/data gpio97 (rising edge per frame), reset gpio188 and sleep gpio3 (both active
// low), status gpio95, supplies vreg_l11b_1p8 (vddio) and vreg_l14b_3p3 (dvdd) (boot DT keyboard@4c, nanosic,wn8030-piano). The MCU
// runs from RAM: its boot ROM takes MCU_Upgrade.bin (the stock 303 image, staged by tooling/k27/build-native-piano-keyboard.sh, never
// committed) at every power-up.
//
// One kernel thread does everything, in steps (each logs "PianoKeyboard: step N ..." before it touches anything):
//   1 survey     read only: the six pins' TLMM registers and levels, the hall sensor (gpio80), the two rails' cmd-db addresses,
//                the apps RSC id
//   2 pins       reset and sleep driven low (asserted); the bus pins, gpio97 and gpio95 GPIO inputs
//   3 rails      RPMh active votes through the apps RSC (DRV 2, an idle active TCS): L11B 1.8 V, then L14B 3.3 V (mode, mV, enable),
//                each with PianoA830's DRV-2 owner word held (tag 'KBRD'; a wait for another owner is logged)
//   4 power-on   the bus released to its pull-ups, reset released after 2 ms, 500 ms for the boot ROM, sleep released, 50 ms;
//                boot ROM id 0xc8 in state 0
//   5 firmware   the image's header (state 1), its 101 data blocks (3 ms after each write), verify (state 3), boot
//   6 serving    gpio97's rising edges latched in TLMM (no GIC interrupt: polled every piano-keyboard-poll ms), each frame read
//                from register 0x4c and split into reports; attach messages answered as Linux does (keyboard power, Caps LED,
//                touchpad on, mic LED, backlight: Wn8030Piano.h attachCommands), the keyboard power repeated every 12 s while
//                attached; the hall sensor polled every 500 ms. A bring-up that stops early (a failed step, piano-keyboard-stop)
//                still polls the hall sensor. The latch is polled at 4 ms while reports flow, 30 ms idle, 200 ms detached or closed
//                (Wn8030Piano.h PollPlan; one wait function, waitForEdge, for a later GPIO interrupt).
// The I2C bus is driven in software (BitI2c.h); the QUP engine is not touched.
//
// The hall sensor: Ubuntu's gpio-keys switch-lid on TLMM gpio80 (GPIO_ACTIVE_LOW: low = cover closed), separate from the MCU's
// connected bit. Keep the DT's pull and polarity, but make the pin a both-edge, raw-status latch with the apps target disabled;
// the serving loop consumes that latch and the level, so a close/open shorter than the 500 ms poll cannot disappear. macOS is told
// nothing unless piano-keyboard-lid=1.
//
// Boot arguments (default: inert, the service does not even probe):
//   piano-keyboard=1            steps 1-6; every report is logged raw ("frame"/"key"/"touch" lines), nothing goes to macOS
//   piano-keyboard=2            the same, and two HID devices (HidDescriptors.h): the keyboard (+ consumer keys) and the touchpad as
//                               a relative pointer; key contents are then NOT logged (the login password), only counted
//   piano-keyboard-stop=N       stop before step N (2: the read-only survey alone)
//   piano-keyboard-trace=1      level 2 logs report contents too
//   piano-keyboard-halfbit=US   I2C half-bit time (default 2 us; 1..50)        piano-keyboard-poll=MS  edge polling (default 4)
//   piano-keyboard-rails=0      no RPMh votes (the rails as the boot stages left them)
//   piano-keyboard-touchpad=V   the touchpad command's value on attach (default 1; 2: not sent)
//   piano-keyboard-backlight=P  backlight 0..100 sent on attach (default 50: a visible sign that commands reach the cover; >100 none)
//   piano-keyboard-auth=1       answer the cover's MiAuth challenge via QTEE devauth Online V2 + offline fallback, with
//                               a bounded 0x25 power-refresh fallback when unverified (default 1). Set =0 to disable.
//   piano-keyboard-raw=0        level 1 without the raw dump of every frame that is not an accelerometer sample
//   piano-keyboard-mouse=0      ignore the MCU's own mouse reports (ID 2; used only while no touchpad report has been seen)
// The touchpad (Wn8030Piano.h Pointer, HidDescriptors.h makeTouchpadDescriptor):
//   piano-keyboard-dpi=N        the pointer resolution declared to macOS, counts per inch (default 400; the pad sends 865 per inch of
//                               finger travel with divide 1, so 400 is 2.2 times a mouse's travel; lower = faster; 120..4000)
//   piano-keyboard-divide=D     touchpad counts per pointer count (default 1)
//   piano-keyboard-scroll=C     touchpad counts of finger travel per wheel count (default 5: ~0.15 mm; higher = slower scrolling)
//   piano-keyboard-scroll-res=R the scroll resolution declared to macOS, counts per inch (default 90; 0: none, macOS's 9)
//   piano-keyboard-scroll-invert=1  scroll against macOS's natural setting (default 0: as a Mac trackpad, content follows fingers)
//   piano-keyboard-gestures=1   three-finger swipes as Control + arrow (Mission Control, App Expose, Spaces); default 0
//   piano-keyboard-tap=0        no tap-to-click (default 1: one finger left, two right, three middle; no drag lock)
//   piano-keyboard-typing=MS    ignore touches that start within MS of a key going down (default 250; 0 off)
//   piano-keyboard-resting=0    count a thumb resting in the pad's bottom fifth (default 1: not counted while another finger is
//                               above it, so a press with it is a left click and one finger's motion is not a scroll; 2026-11-12)
//   piano-keyboard-tap-ms=MS    the longest tap (default 220; 180 before 2026-11-12)   piano-keyboard-tap-travel=C  its travel in X
//                               counts (default 150, ~4.4 mm; 85 before)
//   piano-keyboard-tap-veto=0   send a tap even while a finger is on the touch screen (default 1: dropped, PianoTouchClient.h)
//   piano-keyboard-invert=B     bit 0 X, bit 1 Y
// The backlight and polling:
//   piano-keyboard-backlight=P  keyboard backlight 0..100 on attach (default 0: off; over 100: not sent); the cover's
//                               keyboard-brightness keys (consumer 0x79/0x7a/0x7c), if it sends them, step it by 10
//   piano-keyboard-backlight-idle=S  backlight off after S s without a key or touch, back at the next (default 0: never)
//   piano-keyboard-poll=MS      the latch poll while reports flow (default 4)       piano-keyboard-idle-poll=MS  idle (default 30)
//   piano-keyboard-slow-poll=MS detached or closed (default 200); the hall sensor every 500 ms
//   piano-keyboard-irq=1        wait for gpio97's edge by the TLMM summary interrupt (SPI 208, package/common/PianoIrq.h) instead of
//                               sleeping: the wait then times out after 500 ms (the hall sensor's period) at most; back to polling
//                               after 3 waits that timed out with the edge latched, or when the line's storm guard trips. Default 0
// Other drivers can watch (IORegistry properties of this service, each change also a kIOMessageServicePropertyChange):
//   piano-keyboard-attached  0/1 the cover (the MCU's attach bit)      piano-keyboard-hall    0 closed / 1 open (gpio80)
//   piano-keyboard-status    0/1 gpio95 (the MCU's status / wake request line; read only, no wake armed)
//   piano-keyboard-changes   a counter of those changes
// The panel's brightness keys: with piano-backlight-keys=1 the cover's consumer 0x6F/0x70 and Right Ctrl + 1 / 2 step PianoBacklight
// (package/PianoBacklight/PianoBacklightClient.h); the reports still go to macOS.
//   piano-keyboard-fnrow=1      Right Ctrl + 1..0 - = are F1..F12 (Wn8030Piano.h Keys; default 0: keys as the cover sends them)
//   piano-keyboard-hall=0       do not read gpio80 at all
//   piano-keyboard-hall-sim=1   machdep.piano_keyboard_hall_sim (root writes 0 closed, 1 open, -1 the sensor): a test's cover
//                               (HallSim.h), accepted and published like gpio80's; a system wake gives the cover back to the
//                               sensor. Default 0: the sysctl does not exist
//   piano-keyboard-lid=1        tell IOPMrootDomain the hall state (kIOPMClamshellClosed/Opened), with clamshell sleep disabled
//                               first (kIOPMDisableClamshell); =2 the same with clamshell sleep allowed (kIOPMEnableClamshell).
//                               Default 0: nothing is sent (native sleep is untested and could hang)
// Power (docs/policy.md 5.4, docs/power.md 4; CoverPower.h, host-tested):
//   piano-keyboard-lid-drop=1   key and touchpad reports dropped while the hall sensor reads closed (Linux's input-off-while-
//                               closed; everything released at the closing). Default 0 until the hall polarity is verified
//   piano-keyboard-blank=1      the MCU's power follows the display (NativeGopDisplay's piano-display-power): off -> 0x25 = 0 and
//                               the sleep line asserted, no keep-alive, no frame read; on -> the sleep line released, gpio97
//                               awaited, frames drained, 0x25 = 1, LEDs and backlight; gpio95 rising while blanked wakes the MCU
//                               early when the display may wake now (PianoPolicy's answer, else cover open and attached). A system
//                               sleep blanks too; its wake unblanks only with the display on or not known. Default 0
//   With PianoPolicy, piano-keyboard-lid stays 0 (PianoPolicy tells IOPMrootDomain the clamshell; this driver keeps publishing the
//   hall, the attach bit and gpio95 with a message per change).
// System sleep: in the power tree; off parks the serving thread (no I2C; with piano-keyboard-blank=1 the MCU blanked first), masks
// gpio97 when its interrupt is live, and sets gpio95's latch for k27 0062's keyboard wake (bit 16) only when an acting PianoPolicy
// says so ("piano-policy-keyboard-wake"), else by the own rule (attached, the cover not read closed); on clears gpio95's latch,
// puts its INTR_CFG back as found, reads the hall again and serves on. Never gpio97 as a wake.
// Not done: keyboard backlight / mic LED auto-sync beyond the boot arguments.
#include <IOKit/IOService.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOLib.h>
#include <PianoGpuBoost.h>   // boost342: each report handed to macOS asks PianoA830 for its input boost (50 ms apart)
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/hid/IOHIDDevice.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/libkern.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <mach/thread_policy.h>
#include <pexpert/pexpert.h>
#include <stdarg.h>
#include <sys/sysctl.h>
#include <sys/errno.h>
#include "Wn8030Piano.h"
#include "PianoDevAuth.h"
#include "BitI2c.h"
#include "PianoI2cRecovery.h"
#include "HidDescriptors.h"
#include "PianoMt2.h"
#include "PianoClickpad.h"
#include "CmdDb.h"
#include "HallSim.h"                                 // machdep.piano_keyboard_hall_sim (piano-keyboard-hall-sim=1)
#include "CoverPower.h"                              // the closed-cover gate, gpio95's sleep latch, the MCU following the display
#include "../common/PianoIrq.h"                      // the TLMM summary interrupt (docs/power-irq.md)
#include "../PianoBacklight/PianoBacklightClient.h"  // the panel's brightness keys (piano-backlight-keys=1)
#include "../PianoTouch/PianoTouchClient.h"          // the touch screen's last contact: a cover tap during a screen touch is dropped
#include <IOKit/IOMessage.h>
#include <libkern/c++/OSBoolean.h>
#include <PianoPowerContract.h>
#include <PianoPerfInput.h>   // the input boost's event to PianoThermal (2026-11-22)
namespace { pianoperf::InputNotifier gPerfInput; }   // PianoThermal's input boost (PianoPerfInput.h)

using namespace pianokeyboard;

SYSCTL_DECL(_machdep);

extern "C" {
// Post-mortem breadcrumb (also in the console log): the last step reached, negative when it failed there.
volatile int32_t piano_keyboard_stage = 0;
// The MCU image, from out/native-kexts/PianoKeyboard/gen/PianoKeyboardFirmware.c (size 0 when built without it).
extern const uint8_t piano_keyboard_firmware[];
extern const uint64_t piano_keyboard_firmware_size;
}

namespace {

struct Args {
  uint32_t level, stop, trace, halfUs, pollMs, rails, touchpad, backlight, tap, invert, divide, mouse, auth, raw, fnrow, hall, lid;
  uint32_t hallPull, hallActiveLow, hallTrace, hallSim;
  uint32_t dpi, scrollRes, scroll, scrollInvert, gestures, typing, backlightIdle, idlePoll, slowPoll, irq;
  uint32_t blank, lidDrop, resting, tapMs, tapTravel, tapVeto, mt2, intervalUs, clickpad, mt2Scale, mt2Pid;
  uint32_t authCycle, cycleOffMs;
};
Args gArgs;

uint32_t bootArg(const char *name, uint32_t fallback)
{
  uint32_t v = fallback;
  if (!PE_parse_boot_argn(name, &v, sizeof v)) v = fallback;
  return v;
}
uint32_t clampArg(uint32_t v, uint32_t lo, uint32_t hi) { return v < lo ? lo : v > hi ? hi : v; }

// The cover's tap veto (Wn8030Piano.h PointerConfig::tapVeto, piano-keyboard-tap-veto=1): a finger on the touch screen during the tap
// or just before it (PianoTouchClient.h): the screen's touch showing through on the pad, not a tap of its own.
bool screenVeto(void *, uint32_t tapMs) { return pianotouch::screenTouchedDuring(tapMs); }

void readArgs()
{
  gArgs.level = bootArg("piano-keyboard", 0);
  gArgs.stop = bootArg("piano-keyboard-stop", 0);
  gArgs.trace = bootArg("piano-keyboard-trace", 0);
  gArgs.halfUs = clampArg(bootArg("piano-keyboard-halfbit", pianokeyboard::mt2::kHalfBitDefaultUs), 1, 50);
  gArgs.pollMs = clampArg(bootArg("piano-keyboard-poll", 4), 1, 50);
  gArgs.rails = bootArg("piano-keyboard-rails", 1);
  gArgs.touchpad = bootArg("piano-keyboard-touchpad", 1);
  gArgs.backlight = bootArg("piano-keyboard-backlight", 0);
  gArgs.tap = bootArg("piano-keyboard-tap", 1);
  gArgs.invert = bootArg("piano-keyboard-invert", 0);
  gArgs.divide = clampArg(bootArg("piano-keyboard-divide", 1), 1, 16);
  gArgs.mouse = bootArg("piano-keyboard-mouse", 1);
  gArgs.auth = bootArg("piano-keyboard-auth", 1);
  gArgs.raw = bootArg("piano-keyboard-raw", 1);
  gArgs.fnrow = bootArg("piano-keyboard-fnrow", 0);
  gArgs.hall = bootArg("piano-keyboard-hall", 1);
  gArgs.lid = bootArg("piano-keyboard-lid", 0);
  gArgs.hallPull = bootArg("piano-keyboard-hall-pull", 0);
  if (gArgs.hallPull != 1 && gArgs.hallPull != 3) gArgs.hallPull = 0; // 0: preserve DT, 1: down, 3: up
  gArgs.hallActiveLow = bootArg("piano-keyboard-hall-active-low", 1) ? 1 : 0;
  gArgs.hallTrace = bootArg("piano-keyboard-hall-trace", 0);
  gArgs.hallSim = bootArg("piano-keyboard-hall-sim", 0) == 1 ? 1 : 0;
  gArgs.dpi = touchpadDpi(bootArg("piano-keyboard-dpi", kTouchpadDpi));
  gArgs.scrollRes = touchpadScrollResolution(bootArg("piano-keyboard-scroll-res", kTouchpadScrollResolution));
  gArgs.scroll = clampArg(bootArg("piano-keyboard-scroll", 5), 1, 200);
  gArgs.scrollInvert = bootArg("piano-keyboard-scroll-invert", 0);
  gArgs.gestures = bootArg("piano-keyboard-gestures", 0);
  gArgs.typing = clampArg(bootArg("piano-keyboard-typing", 250), 0, 2000);
  gArgs.resting = bootArg("piano-keyboard-resting", 1);
  gArgs.tapMs = clampArg(bootArg("piano-keyboard-tap-ms", 220), 50, 1000);
  gArgs.tapTravel = clampArg(bootArg("piano-keyboard-tap-travel", 150), 10, 2000);
  gArgs.tapVeto = bootArg("piano-keyboard-tap-veto", 1);
  gArgs.backlightIdle = clampArg(bootArg("piano-keyboard-backlight-idle", 0), 0, 3600);
  gArgs.idlePoll = clampArg(bootArg("piano-keyboard-idle-poll", 30), 1, 200);
  gArgs.slowPoll = clampArg(bootArg("piano-keyboard-slow-poll", 200), 10, 1000);
  gArgs.irq = bootArg("piano-keyboard-irq", 0);
  gArgs.blank = bootArg("piano-keyboard-blank", 0);
  gArgs.lidDrop = bootArg("piano-keyboard-lid-drop", 0);
  gArgs.mt2 = bootArg("piano-keyboard-mt2", 1);
  gArgs.intervalUs = clampArg(bootArg("piano-keyboard-interval", pianokeyboard::mt2::kDefaultIntervalUs),
                              pianokeyboard::mt2::kMinIntervalUs, pianokeyboard::mt2::kMaxIntervalUs);
  gArgs.clickpad = gArgs.mt2 ? (bootArg("piano-keyboard-clickpad", 1) != 0 ? 1u : 0u) : 0u;
  gArgs.mt2Scale = pianokeyboard::mt2::clampScalePct(bootArg("piano-keyboard-mt2-scale", pianokeyboard::mt2::kScaleDefaultPct));
  gArgs.mt2Pid = clampArg(bootArg("piano-keyboard-mt2-pid", pianokeyboard::mt2::kProductId), 1, 0xffff);
  gArgs.authCycle = bootArg("piano-keyboard-auth-cycle", 1);
  gArgs.cycleOffMs = clampArg(bootArg("piano-keyboard-cycle-off-ms", 500), 200, 2000);
}

// The touchpad's report descriptor with the declared resolutions of the boot arguments (made in start()).
TouchpadDescriptor gTouchpad = kTouchpadDefault;

void note(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void note(const char *fmt, ...)
{
  char line[400];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(line, sizeof line, fmt, ap);
  va_end(ap);
  IOLog("PianoKeyboard: %s\n", line);
}

void stage(int32_t value, const char *what)
{
  piano_keyboard_stage = value;
  note("%s %d: %s", value < 0 ? "FAILED at step" : "step", value < 0 ? -value : value, what);
}

const char *hex(const uint8_t *p, unsigned n, char *out, size_t size)
{
  size_t used = 0;
  out[0] = 0;
  for (unsigned i = 0; i < n && used + 3 < size; ++i) used += size_t(snprintf(out + used, size - used, "%s%02x", i ? " " : "", p[i]));
  return out;
}

uint64_t nowMs()
{
  uint64_t ns = 0;
  absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
  return ns / 1000000;
}

uint64_t nowUs()
{
  uint64_t ns = 0;
  absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
  return ns / 1000ull;
}

AbsoluteTime absTimeForUs(uint64_t us)
{
  AbsoluteTime abs = 0;
  nanoseconds_to_absolutetime(us * 1000ull, &abs);
  return abs;
}

// machdep.piano_keyboard_hall_sim (piano-keyboard-hall-sim=1 only): HallSim.h under a lock (the sysctl writer, the serving thread).
HallSim gHallSim;
IOLock *gHallSimLock = nullptr;
volatile uint32_t gHallPresent = 0;   // gpio80 is read (surveyHall): a simulation needs the hall logic running
struct sysctl_oid gOidHallSim;

const char *coverName(int level) { return level < 0 ? "the sensor" : level ? "open" : "closed"; }

// Reads the requested state (-1 the sensor, 0 closed, 1 open); a root write sets it, the serving thread applies it at its next pass.
int sysctlHallSim(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req)
{
  IOLockLock(gHallSimLock);
  int v = gHallSim.requested;
  IOLockUnlock(gHallSimLock);
  const int err = sysctl_handle_int(oidp, &v, 0, req);
  if (err || !req->newptr) return err;
  IOLockLock(gHallSimLock);
  const HallSimSet r = gHallSim.set(gArgs.hallSim != 0, __atomic_load_n(&gHallPresent, __ATOMIC_ACQUIRE) != 0, v);
  const uint32_t sets = gHallSim.sets, refused = gHallSim.refused;
  IOLockUnlock(gHallSimLock);
  if (r == HallSimSet::ok) {
    note("hall sim %u: cover %s requested (machdep.piano_keyboard_hall_sim): applied at the serving thread's next pass", sets,
         coverName(v));
    return 0;
  }
  note("hall sim: value %d %s (%u refused)", v, hallSimSetName(r), refused);
  return r == HallSimSet::off ? EPERM : r == HallSimSet::noSensor ? ENODEV : EINVAL;
}

void registerHallSim()
{
  gHallSimLock = IOLockAlloc();
  if (!gHallSimLock) {
    note("piano-keyboard-hall-sim=1: no lock: machdep.piano_keyboard_hall_sim not registered");
    return;
  }
  // Filled in at run time rather than by SYSCTL_OID's static initializer: its parent and handler are signed pointers on arm64e.
  gOidHallSim.oid_parent = &sysctl__machdep_children;
  gOidHallSim.oid_number = OID_AUTO;
  gOidHallSim.oid_kind = int(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
  gOidHallSim.oid_arg1 = nullptr;
  gOidHallSim.oid_arg2 = 0;
  gOidHallSim.oid_name = "piano_keyboard_hall_sim";
  gOidHallSim.oid_handler = sysctlHallSim;
  gOidHallSim.oid_fmt = "I";
  gOidHallSim.oid_descr = "PianoKeyboard: a simulated cover (0 closed, 1 open, -1 the sensor; root, piano-keyboard-hall-sim=1)";
  gOidHallSim.oid_version = SYSCTL_OID_VERSION;
  gOidHallSim.oid_refcnt = 0;
  sysctl_register_oid(&gOidHallSim);
  note("piano-keyboard-hall-sim=1: machdep.piano_keyboard_hall_sim registered (root writes 0 closed, 1 open, -1 the sensor): a "
       "test's cover, published like gpio80's; a system wake gives the cover back to the sensor");
}

volatile uint32_t gClickpadMode = 0;
struct sysctl_oid gOidClickpad;
bool gOidClickpadRegistered = false;

int sysctlClickpad(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req)
{
  int v = int(__atomic_load_n(&gClickpadMode, __ATOMIC_ACQUIRE));
  const int err = sysctl_handle_int(oidp, &v, 0, req);
  if (err || !req->newptr) return err;
  if (v != 0 && v != 1) return EINVAL;
  __atomic_store_n(&gClickpadMode, uint32_t(v), __ATOMIC_RELEASE);
  note("clickpad: companion pointer split %s (machdep.piano_keyboard_clickpad=%d)", v ? "on" : "off", v);
  return 0;
}

void registerClickpadSysctl()
{
  if (gOidClickpadRegistered) return;
  bzero(&gOidClickpad, sizeof gOidClickpad);
  gOidClickpad.oid_parent = &sysctl__machdep_children;
  gOidClickpad.oid_number = OID_AUTO;
  gOidClickpad.oid_kind = int(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
  gOidClickpad.oid_arg1 = nullptr;
  gOidClickpad.oid_arg2 = 0;
  gOidClickpad.oid_name = "piano_keyboard_clickpad";
  gOidClickpad.oid_handler = sysctlClickpad;
  gOidClickpad.oid_fmt = "I";
  gOidClickpad.oid_descr = "PianoKeyboard MT2 companion pointer clickpad (1 split left/right clicks, 0 passthrough)";
  gOidClickpad.oid_version = SYSCTL_OID_VERSION;
  sysctl_register_oid(&gOidClickpad);
  gOidClickpadRegistered = true;
}

// Explicit ldr/str, as PianoDwc3 does; a barrier after each store, so a bus line has moved before the half-bit wait starts.
inline uint32_t rd32(uintptr_t a)
{
  uint32_t v;
  __asm__ volatile("ldr %w0, [%1]" : "=r"(v) : "r"(a) : "memory");
  return v;
}
inline void wr32(uintptr_t a, uint32_t v) { __asm__ volatile("str %w0, [%1]\n dsb sy" ::"r"(v), "r"(a) : "memory"); }

struct Region {
  IOMemoryMap *map;
  uintptr_t va;
};
bool mapRegion(Region &r, uint64_t pa, uint64_t bytes)
{
  if (r.va) return true;
  const uint64_t base = pa & ~0xfffull, length = ((pa + bytes + 0xfff) & ~0xfffull) - base;
  IODeviceMemory *m = IODeviceMemory::withRange(base, length);
  r.map = m ? m->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
  if (m) m->release();
  r.va = r.map ? uintptr_t(r.map->getVirtualAddress()) + uintptr_t(pa - base) : 0;
  return r.va != 0;
}
void unmapRegion(Region &r)
{
  OSSafeReleaseNULL(r.map);
  r.va = 0;
}

// ------------------------------------------------------------------------------------------------------------- the pins (TLMM)
// TLMM (DT pinctrl@f100000, qcom,sm8750-tlmm): pin n at n * 0x1000: CTL (pull 1:0 (1 down, 3 up), function 5:2, drive 8:6, output
// enable 9, eGPIO present 11 / enable 12), IO (bit 0 in, bit 1 out), INTR_CFG (bit 0 enable, 1 polarity, 3:2 detection (1 edge),
// 4 raw status, 10:8 target), INTR_STATUS (bit 0, cleared with 0). An eGPIO-capable pin is claimed for this processor (bit 12), as
// Linux does when it selects a function (Project-SunUEFI PianoPogoBoard.c, pinctrl-sm8750 as its spec).
constexpr uint64_t kTlmm = 0x0f100000;
constexpr uint32_t kCtl = 0x0, kIo = 0x4, kIntrCfg = 0x8, kIntrStatus = 0xc;
constexpr uint32_t kPullDown = 1, kPullUp = 3, kOe = 1u << 9, kEgpioPresent = 1u << 11, kEgpioEnable = 1u << 12;

enum PinIndex : unsigned { kSda, kScl, kReset, kSleep, kIrq, kStatus, kPins };
struct Pin {
  const char *name;
  unsigned gpio;
  Region page;
  uint32_t ctl, io, intrCfg;   // as found
};
Pin gPin[kPins] = {
  {"SDA", 56, {}, 0, 0, 0}, {"SCL", 57, {}, 0, 0, 0}, {"reset", 188, {}, 0, 0, 0},
  {"sleep", 3, {}, 0, 0, 0}, {"irq", 97, {}, 0, 0, 0}, {"status", 95, {}, 0, 0, 0},
};
// The hall sensor, read only: never configured, only its CTL/IO/INTR_CFG read.
Pin gHall = {"hall", 80, {}, 0, 0, 0};
uintptr_t pinVa(PinIndex p) { return gPin[p].page.va; }
uint32_t pinCfg(PinIndex p, uint32_t pull, bool output)
{
  const uint32_t found = gPin[p].ctl;
  return (found & ~(0x3ffu | kEgpioEnable)) | (found & kEgpioPresent ? kEgpioEnable : 0) | pull | (output ? kOe : 0);
}
bool level(PinIndex p) { return rd32(pinVa(p) + kIo) & 1; }
void drive(PinIndex p, bool high) { wr32(pinVa(p) + kIo, high ? 2u : 0u); }

// The bus lines: released = input with the pull-up, low = output enabled with the output value 0 (set once in step 2).
void lineSda(void *, bool release) { wr32(pinVa(kSda) + kCtl, pinCfg(kSda, kPullUp, !release)); }
void lineScl(void *, bool release) { wr32(pinVa(kScl) + kCtl, pinCfg(kScl, kPullUp, !release)); }
bool readSda(void *) { return level(kSda); }
bool readScl(void *) { return level(kScl); }
void delayUs(void *, unsigned us) { IODelay(us); }

// --------------------------------------------------------------------------------------------------------------- RPMh (rails)
// apps_rsc (DT rsc@16500000, qcom,drv-id 2): this processor's DRV at 0x16520000, TCS block +0xd00, active TCSs 0-2; cmd-db at
// 0x81c60000 + 0x20000 (package/PianoPower/PianoAdsp.cpp, hardware-verified there). One active-only request as PianoAdsp's vote():
// an idle active TCS (DRV_STATUS non-zero; TCS 2 first, since PianoAdsp starts at 1 and PianoA830 at 0), its commands with the
// response bit, WAIT_FOR_CMPL, CMD_ENABLE, the TCS's IRQ_ENABLE bit, CONTROL trigger; completion polled for at most 100 ms (IRQ_STATUS
// and each command's status bit 16), the TCS reclaimed, IRQ_ENABLE as it was. A TCS that did not complete is never used again.
constexpr uint64_t kRscDrv = 0x16520000, kRscTcs = 0xd00, kCmdDb = 0x81c60000, kCmdDbSize = 0x20000;
constexpr uint32_t kAmcEnable = 1u << 16, kAmcTrigger = 1u << 24, kMsgidWriteResp = 8u | 1u << 8 | 1u << 16, kCmdCompleted = 1u << 16;
Region gRsc;
RscLayout gLayout;
bool gTcsStuck[3];
struct Rail {
  const char *name, *what;
  uint32_t mv, address;
};
Rail gRails[2] = {{"ldob11", "vreg_l11b_1p8 (vddio)", 1800, 0}, {"ldob14", "vreg_l14b_3p3 (dvdd)", 3296, 0}};

uint32_t rscRd(uint32_t at) { return rd32(gRsc.va + kRscTcs + at); }
void rscWr(uint32_t at, uint32_t v) { wr32(gRsc.va + kRscTcs + at, v); }

// The DRV-2 owner word of PianoA830 (package/PianoA830/adreno830/platform/sm8750/Sm8750Rpmh.h, "DRV-2 lock"): one 32-bit word,
// 0 = free, any other value = its owner's tag. PianoA830 holds it around its own TCS transactions (tag 'A830'), PianoPower around
// its votes ('POWR'), so piano-gpu=2, piano-power>=2 and this driver never pick and program a TCS of DRV-2 (or its shared
// IRQ_ENABLE) at once. PianoA830 is in configs/k27-native-kexts.txt and PianoKeyboard comes after the list (PIANO_EXTRA_KEXTS), so
// the KC linker (no weak imports) resolves this to A830's single copy; PianoKeyboard.json names PianoA830 as a library. The protocol
// is A830's: compare-exchange 0 for our tag, 10 us between tries, at most 2 s, store 0 to release.
extern "C" volatile uint32_t sm8750_rpmh_drv2_owner;
constexpr uint32_t kDrv2Tag = 0x4b425244;   // "KBRD"
constexpr unsigned kDrv2Steps = 200000, kDrv2StepUs = 10;

// The owner tag as four characters when it is printable ('A830', 'POWR'), else "?".
const char *tagName(uint32_t tag, char out[5])
{
  for (unsigned i = 0; i < 4; ++i) {
    const char c = char(tag >> (24 - 8 * i));
    if (c < 0x20 || c > 0x7e) return "?";
    out[i] = c;
  }
  out[4] = 0;
  return out;
}

// Takes the lock; *waits gets the 10 us waits. false: someone held it for 2 s (then nothing is programmed).
bool drv2Acquire(uint32_t *waits)
{
  for (uint32_t n = 0;; ++n) {
    uint32_t expected = 0;
    if (__atomic_compare_exchange_n(&sm8750_rpmh_drv2_owner, &expected, kDrv2Tag, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
      *waits = n;
      return true;
    }
    if (n == kDrv2Steps) {
      *waits = n;
      return false;
    }
    IODelay(kDrv2StepUs);
  }
}
void drv2Release() { __atomic_store_n(&sm8750_rpmh_drv2_owner, 0, __ATOMIC_RELEASE); }

bool readRails()
{
  Region db = {};
  uint8_t *copy = static_cast<uint8_t *>(IOMallocData(kCmdDbSize));
  bool ok = copy && mapRegion(db, kCmdDb, kCmdDbSize);
  if (ok) {
    for (uint32_t i = 0; i < kCmdDbSize; i += 4) {
      const uint32_t w = rd32(db.va + i);
      memcpy(copy + i, &w, 4);
    }
    for (Rail &r : gRails) {
      const int rc = cmdDbFind(copy, kCmdDbSize, r.name, &r.address);
      note("cmd-db: %s (%s) %s %#x", r.name, r.what, rc ? "NOT FOUND, rc" : "at", rc ? unsigned(-rc) : r.address);
      ok = ok && !rc;
    }
  } else {
    note("cmd-db: cannot map %#llx or allocate its copy", (unsigned long long)kCmdDb);
  }
  unmapRegion(db);
  if (copy) IOFreeData(copy, kCmdDbSize);
  return ok;
}

bool voteLocked(const Rail &r, bool enable = true)
{
  const RscLayout &l = gLayout;
  static const unsigned kOrder[3] = {2, 1, 0};
  int tcs = -1;
  for (unsigned k = 0; k < 3 && tcs < 0; ++k)
    if (!gTcsStuck[kOrder[k]] && rscRd(l.tcsStride * kOrder[k] + l.status)) tcs = int(kOrder[k]);
  if (tcs < 0) {
    note("rails: %s: no idle active TCS, no vote", r.name);
    return false;
  }
  const uint32_t base = l.tcsStride * unsigned(tcs), bit = 1u << tcs, irqEnable = rscRd(0);
  if (rscRd(l.irqStatus) & bit) rscWr(l.irqClear, bit);
  const uint32_t addr[3] = {r.address + 8, r.address, r.address + 4},
                 data[3] = {7, r.mv, enable ? 1u : 0u};   // mode HPM, mV, enable/disable
  for (unsigned c = 0; c < 3; ++c) {
    const uint32_t cmd = base + l.cmdStride * c;
    rscWr(cmd + l.cmdMsgid, kMsgidWriteResp);
    rscWr(cmd + l.cmdAddr, addr[c]);
    rscWr(cmd + l.cmdData, data[c]);
  }
  rscWr(base + l.waitForCmpl, 7);
  rscWr(base + l.cmdEnable, 7);
  rscWr(0, irqEnable | bit);
  const uint32_t control = rscRd(base + l.control);
  rscWr(base + l.control, control & ~kAmcTrigger);
  rscWr(base + l.control, control & ~(kAmcTrigger | kAmcEnable));
  rscWr(base + l.control, kAmcEnable);
  rscWr(base + l.control, kAmcEnable | kAmcTrigger);
  bool done = false;
  unsigned waited = 0;
  uint32_t s[3] = {};
  for (;; ++waited) {
    for (unsigned c = 0; c < 3; ++c) s[c] = rscRd(base + l.cmdStride * c + l.cmdData + 4);
    done = (rscRd(l.irqStatus) & bit) || ((s[0] & s[1] & s[2]) & kCmdCompleted);
    if (done || waited >= 100) break;
    IOSleep(1);
  }
  if (done) {
    rscWr(base + l.cmdEnable, 0);
    rscWr(l.irqClear, bit);
    rscWr(base + l.control, rscRd(base + l.control) & ~kAmcTrigger);
    rscWr(base + l.control, 0);
  } else {
    gTcsStuck[tcs] = true;
  }
  rscWr(0, irqEnable);
  note("rails: %s (%s) %u mV, mode 7, %s: TCS %d %s after %u ms (cmd status %#x %#x %#x)", r.name, r.what, r.mv,
       enable ? "enable" : "disable", tcs, done ? "completed" : "NOT completed (left in flight, not used again)", waited,
       s[0], s[1], s[2]);
  return done;
}

// Every vote runs with the DRV-2 owner word held: the idle TCS is picked, programmed, triggered and reclaimed inside it.
bool vote(const Rail &r, bool enable = true)
{
  char tag[5];
  uint32_t waits = 0;
  const uint32_t held = __atomic_load_n(&sm8750_rpmh_drv2_owner, __ATOMIC_ACQUIRE);
  if (held) note("rails: %s: the DRV-2 lock is held by %#x ('%s'); waiting (at most 2 s)", r.name, held, tagName(held, tag));
  if (!drv2Acquire(&waits)) {
    const uint32_t owner = __atomic_load_n(&sm8750_rpmh_drv2_owner, __ATOMIC_ACQUIRE);
    note("rails: %s: the DRV-2 lock stayed held by %#x ('%s') for 2 s: no vote sent", r.name, owner, tagName(owner, tag));
    return false;
  }
  note("rails: %s: DRV-2 lock taken (tag 'KBRD') after %u waits of %u us", r.name, waits, kDrv2StepUs);
  const bool done = voteLocked(r, enable);
  drv2Release();
  return done;
}

}  // namespace

// --------------------------------------------------------------------------------------------------------------- the HID devices
// package/PianoInput's PianoHIDDevice pattern (an IOHIDDevice subclass, UPSTREAM) with what a device says about itself taken from
// HidDescriptors.h; setReport takes the keyboard's LED output report (Caps Lock goes to the MCU).
class PianoKeyboardHID : public IOHIDDevice {
  OSDeclareDefaultStructors(PianoKeyboardHID)

public:
  Kind fKind = Kind::keyboard;
  bool fMt2 = false;
  bool fClosed = false;
  uint32_t fMt2Pid = pianokeyboard::mt2::kProductId;
  IOLock *fFeatureLock = nullptr;
  IOBufferMemoryDescriptor *fMtInput = nullptr;
  pianokeyboard::mt2::Mt2Features fMtFeatures{};
  unsigned fModeGeneration = 0, fObservedGeneration = 0;
  uint32_t fFeatureGets = 0, fFeatureSets = 0, fFeatureFailures = 0, fFeatureLogs = 0;
  void (*fLeds)(void *, uint8_t) = nullptr;
  void *fLedsContext = nullptr;

  bool mt2Active() const { return fKind == Kind::touchpad && fMt2; }
  void free() override
  {
    if (fFeatureLock) { IOLockFree(fFeatureLock); fFeatureLock = nullptr; }
    OSSafeReleaseNULL(fMtInput);
    IOHIDDevice::free();
  }
  IOReturn feature(IOMemoryDescriptor *report, IOOptionBits options, bool write);
  IOReturn newReportDescriptor(IOMemoryDescriptor **descriptor) const override;
  OSString *newTransportString() const override { return OSString::withCString("I2C"); }
  OSString *newManufacturerString() const override { return OSString::withCString(mt2Active() ? "Apple Inc." : "UniXNU"); }
  OSString *newProductString() const override {
    if (fKind == Kind::pointer && gArgs.mt2) return OSString::withCString("Piano Keyboard Clickpad");
    return OSString::withCString(deviceInfo(fKind).product);
  }
  OSString *newSerialNumberString() const override { return mt2Active() ? OSString::withCString("0000000000000000") : IOHIDDevice::newSerialNumberString(); }
  OSNumber *newVendorIDNumber() const override { return OSNumber::withNumber(mt2Active() ? pianokeyboard::mt2::kVendorId : kVendorId, 32); }
  OSNumber *newProductIDNumber() const override { return OSNumber::withNumber(mt2Active() ? fMt2Pid : kProductId, 32); }
  OSNumber *newVersionNumber() const override { return mt2Active() ? OSNumber::withNumber(pianokeyboard::mt2::kVersion, 32) : IOHIDDevice::newVersionNumber(); }
  OSNumber *newLocationIDNumber() const override { return OSNumber::withNumber(mt2Active() ? pianokeyboard::mt2::kLocationId : (0x504b0000u | unsigned(fKind)), 32); }
  OSNumber *newPrimaryUsagePageNumber() const override { return OSNumber::withNumber(mt2Active() ? 1u : deviceInfo(fKind).usagePage, 32); }
  OSNumber *newPrimaryUsageNumber() const override { return OSNumber::withNumber(mt2Active() ? 2u : deviceInfo(fKind).usage, 32); }
  OSNumber *newReportIntervalNumber() const override { return mt2Active() ? OSNumber::withNumber(gArgs.intervalUs, 32) : IOHIDDevice::newReportIntervalNumber(); }
  IOReturn getReport(IOMemoryDescriptor *report, IOHIDReportType reportType, IOOptionBits options) override;
  IOReturn setReport(IOMemoryDescriptor *report, IOHIDReportType reportType, IOOptionBits options) override;
};

OSDefineMetaClassAndStructors(PianoKeyboardHID, IOHIDDevice)

IOReturn PianoKeyboardHID::feature(IOMemoryDescriptor *report, IOOptionBits options, bool write)
{
  __atomic_add_fetch(write ? &fFeatureSets : &fFeatureGets, 1u, __ATOMIC_RELAXED);
  const uint8_t id = uint8_t(unsigned(options) & 0xffu);
  IOReturn result = kIOReturnUnsupported;
  uint8_t sample[8] = {};
  IOByteCount sampleLen = 0;
  bool unknownReport = false;
  bool modeChanged = false;
  bool enabledNow = false;
  IOLockLock(fFeatureLock);
  enabledNow = fMtFeatures.enabled;
  if (fClosed) result = kIOReturnOffline;
  else if (!report) result = kIOReturnBadArgument;
  else {
    const IOByteCount length = report->getLength();
    sampleLen = length;
    if (write) {
      if (length == 0) {
        result = kIOReturnBadArgument;
      } else {
        const IOByteCount take = length < sizeof(sample) ? length : sizeof(sample);
        if (report->readBytes(0, sample, take) != take) {
          result = kIOReturnBadArgument;
        } else {
          if (fMtFeatures.set(id, sample, uint32_t(take), modeChanged)) {
            enabledNow = fMtFeatures.enabled;
            if (modeChanged) ++fModeGeneration;
            result = kIOReturnSuccess;
          } else {
            unknownReport = true;
            result = kIOReturnUnsupported;
          }
        }
      }
    } else {
      IOBufferMemoryDescriptor *buffer = OSDynamicCast(IOBufferMemoryDescriptor, report);
      const uint32_t cap = uint32_t(buffer ? buffer->getCapacity() : length);
      const uint32_t room = cap < pianokeyboard::mt2::kMaxFeatureBytes ? cap : pianokeyboard::mt2::kMaxFeatureBytes;
      uint8_t reply[pianokeyboard::mt2::kMaxFeatureBytes] = {};
      uint32_t replyLen = 0;
      const auto status = fMtFeatures.get(id, reply, room, replyLen);
      if (status == pianokeyboard::mt2::Mt2Features::GetStatus::shortBuffer) {
        result = kIOReturnNoSpace;
      } else if (status == pianokeyboard::mt2::Mt2Features::GetStatus::ok) {
        if (!buffer && length != replyLen) result = kIOReturnBadArgument;
        else if (report->writeBytes(0, reply, replyLen) != replyLen) result = kIOReturnError;
        else {
          if (buffer) buffer->setLength(replyLen);
          sample[0] = reply[0];
          sample[1] = replyLen > 1 ? reply[1] : 0;
          sampleLen = replyLen;
          result = kIOReturnSuccess;
        }
      } else {
        unknownReport = true;
        result = kIOReturnUnsupported;
      }
    }
  }
  const uint32_t logIdx = __atomic_fetch_add(&fFeatureLogs, 1u, __ATOMIC_RELAXED);
  IOLockUnlock(fFeatureLock);
  if (unknownReport || result != kIOReturnSuccess) __atomic_add_fetch(&fFeatureFailures, 1u, __ATOMIC_RELAXED);
  if (logIdx < 32 || modeChanged || result != kIOReturnSuccess)
    note("MT2 %sFeature id=%#x len=%llu b=[%#x,%#x,%#x] enabled=%u unknown=%u rc=%#x",
         write ? "set" : "get", id, (unsigned long long)sampleLen,
         sample[0], sample[1], sample[2], enabledNow ? 1u : 0u, unknownReport ? 1u : 0u, result);
  return result;
}

IOReturn PianoKeyboardHID::getReport(IOMemoryDescriptor *report, IOHIDReportType reportType, IOOptionBits options)
{
  if (mt2Active() && reportType == kIOHIDReportTypeFeature) return feature(report, options, false);
  return IOHIDDevice::getReport(report, reportType, options);
}

IOReturn PianoKeyboardHID::newReportDescriptor(IOMemoryDescriptor **descriptor) const
{
  if (mt2Active()) {
    *descriptor = IOBufferMemoryDescriptor::withBytes(pianokeyboard::mt2::kDescriptor,
                                                      sizeof(pianokeyboard::mt2::kDescriptor), kIODirectionNone);
    return *descriptor ? kIOReturnSuccess : kIOReturnNoMemory;
  }
  const DeviceInfo &info = deviceInfo(fKind);
  const bool touchpad = fKind == Kind::touchpad;
  *descriptor = IOBufferMemoryDescriptor::withBytes(touchpad ? gTouchpad.bytes : info.descriptor,
                                                    touchpad ? gTouchpad.length : info.descriptorBytes, kIODirectionNone);
  return *descriptor ? kIOReturnSuccess : kIOReturnNoMemory;
}

IOReturn PianoKeyboardHID::setReport(IOMemoryDescriptor *report, IOHIDReportType reportType, IOOptionBits options)
{
  if (mt2Active()) {
    if (reportType == kIOHIDReportTypeFeature) return feature(report, options, true);
    return kIOReturnUnsupported;
  }
  if (!report || reportType != kIOHIDReportTypeOutput || fKind != Kind::keyboard) return kIOReturnUnsupported;
  uint8_t bytes[2] = {0, 0};
  const IOByteCount length = report->readBytes(0, bytes, sizeof bytes);
  uint8_t leds;
  if (length >= 2 && bytes[0] == kIdKeyboard) leds = bytes[1];                         // the report with its ID
  else if (length == 1 && (options & 0xff) == kIdKeyboard) leds = bytes[0];            // the LED byte alone
  else return kIOReturnUnsupported;
  if (fLeds) fLeds(fLedsContext, leds);
  return kIOReturnSuccess;
}

// --------------------------------------------------------------------------------------------------------------------- the service
class PianoKeyboard : public IOService {
  OSDeclareDefaultStructors(PianoKeyboard)

  PianoKeyboardHID *fHid[3] = {nullptr, nullptr, nullptr};
  IONotifier *fPublished = nullptr;
  BitI2c fBus;
  Pointer fPointer;
  pianokeyboard::mt2::TpAssembler fMtAssembler;
  pianokeyboard::mt2::TpPacer fMtPacer;
  pianokeyboard::mt2::Mt2Encoder fMtEncoder;
  pianokeyboard::clickpad::Clickpad fClickpad;
  Keys fKeyFilter;
  Backlight fBacklight;
  PollPlan fPoll;
  uint8_t fLastKeys[kKeyboardBytes] = {kIdKeyboard};
  uint32_t fSwipesSent = 0;
  uint64_t fNextWakeLog = 0;
  unsigned fWakeLogs = 0;
  // the gpio97 interrupt (piano-keyboard-irq=1)
  pianoirq::tlmm::Pin fPin = {};
  pianoirq::MissGuard fMiss = pianoirq::missGuard(3);
  bool fIrqLive = false;
  volatile uint32_t fKickPending = 0;
  uint32_t fIrqWakes = 0, fKickWakes = 0, fIrqWakesAtMinute = 0;
  // the panel's brightness keys, the published state
  pianobacklight::KeyWatch fBrightness;
  uint32_t fStatusChanges = 0, fStateChanges = 0;
  uint8_t fFrame[kFrameBytes];
  uint8_t fWire[kDataWire];
  // serving state (the thread's own)
  bool fAttached = false, fTouchSeen = false, fEdgeSeen = false, fReadAgain = false, fCaps = false, fStatusLevel = false;
  uint64_t fStartMs = 0, fLastReadMs = 0, fKeepaliveMs = 0, fLastInputMs = 0;
  uint32_t fReads = 0, fFrames = 0, fEmpty = 0, fReadErrors = 0, fBadFrames = 0, fEdges = 0, fCommands = 0, fCommandErrors = 0;
  uint32_t fKeys = 0, fConsumer = 0, fTouch = 0, fMouse = 0, fVendor = 0, fAccel = 0, fAuth = 0, fAttaches = 0, fSent = 0, fSendErrors = 0;
  uint32_t fConsecutiveErrors = 0, fRawLogged = 0, fEmptyLogged = 0, fLevelReads = 0, fIrqHigh = 0, fPolls = 0;
  uint32_t fAcks = 0, fStates = 0, fPointerSent = 0, fSumBad = 0, fMtSent = 0, fMtErrors = 0;
  pianokeyboard::I2cRecovery fI2cRecovery;
  pianokeyboard::mt2::AdaptiveHalfBit fHalfBit;
  uint32_t fClickpadRawPresses = 0, fClickpadErrors = 0, fClickpadFallbacks = 0, fClickpadLogs = 0;
  IOReturn fClickpadLastErr = kIOReturnSuccess;
  bool fClickpadFallbackActive = false;
  bool fServePrioElevated = false;
  bool fQuiesceLogged = false;
  uint32_t fMtContactFrames = 0, fMtLastRawLen = 0, fMtLastReportLen = 0;
  uint64_t fMtTelemetryNextMs = 0;
  uint8_t fMtLastRaw[kTouchpadBytes] = {};
  uint8_t fMtLastReport[pianokeyboard::mt2::kMaxReportBytes] = {};
  char fMtLastXy[64] = {};
  bool fIrqWasLow = false;   // gpio97 low at the last wakeup
  // The hall sensor (gpio80): accepted level (1 open, 0 closed; -1 not read) and pending confirmation.
  int fHall = -1;
  HallDebounce fHallDebounce;
  uint32_t fHallChanges = 0, fHallEdges = 0;
  uint64_t fHallNextMs = 0;
  bool fHallEdge = false;
  bool fLidSetup = false;
  // the LED request from IOHIDFamily's side
  volatile uint32_t fLedRequests = 0, fLedWanted = 0;
  uint32_t fLedSeen = 0;
  // power (CoverPower.h): the closed-cover gate, the MCU following the display, PianoPolicy's and NativeGopDisplay's services
  InputGate fGate;
  CoverPower fCover;
  IOService *fPolicy = nullptr, *fDisplay = nullptr;   // found by class, kept (kexts of the collection never unload)
  IONotifier *fDisplayInterest = nullptr;
  volatile uint32_t fDisplayChanged = 0;
  uint64_t fPolicyLookupMs = 0, fDisplayLookupMs = 0, fDisplayReadMs = 0;
  // system sleep: the serving thread parks between kOff and kOn
  IOLock *fSleepLock = nullptr;
  IOSimpleLock *fAuthLock = nullptr;
  pianokeyboard::MiAuth fMiAuth;
  pianokeyboard::AuthRefresh fAuthRefresh;
  bool fAuthPending = false;
  uint32_t fAuthPendingGen = 0;
  int fAuthPendingStatus = 0;
  uint8_t fAuthPendingToken[16]{};
  bool fAuthChalPending = false;
  uint32_t fAuthChalGen = 0;
  int fAuthChalStatus = 0;
  uint8_t fAuthChalBytes[16]{};
  volatile bool fServing = false;
  bool fSleepWanted = false, fParked = false;
  uint32_t fSleeps = 0, fStatusCfg = 0;

  static void threadMain(void *self, wait_result_t);
  static void authChallengeCallback(void *ctx, uint32_t gen, int status, const uint8_t hostChallenge[16]);
  static void authTokenCallback(void *ctx, uint32_t gen, int status, const uint8_t token[16]);
  void clearAuthPending();
  void drainAuthMailbox(uint64_t now);
  static bool eventServicePublished(void *target, void *refCon, IOService *service, IONotifier *notifier);
  static void ledRequest(void *self, uint8_t leds);
  bool step(int32_t n, const char *what);
  void run();
  void survey();
  bool setupPins();
  bool setupRails();
  bool powerOn();
  bool loadFirmware();
  void armIrq();
  bool publish();
  void serve();
  bool readFrame();
  void dispatch(const Report &r);
  void coverAttached(bool on, const char *why);
  bool sendCommand(uint8_t cmd, uint8_t value, const char *what);
  void authAnswer(const Report &r);
  IOReturn send(Kind kind, const uint8_t *bytes, unsigned length);
  bool deliverMt2Report(const uint8_t *bytes, uint32_t length, uint64_t tsUs);
  IOReturn sendClickpadButton(uint32_t mask);
  void resetClickpad(const char *why);
  void deliverMt2Batch(const pianokeyboard::mt2::TpFrame *frames, unsigned count, uint64_t nowUs);
  void processTouchpadMt2(const Report &r, uint64_t frameUs, pianokeyboard::mt2::TpFrame *batch, unsigned &batchCount, unsigned cap);
  void publishMt2Telemetry();
  void publishI2cRecoveryTelemetry();
  void handleI2cRecovery(uint64_t now);
  void tickMt2();
  void releaseMt2();
  void syncMt2Mode();
  bool mt2Enabled();
  void backlight(int value, const char *why);
  void published(const char *what);
  bool waitForEdge(uint32_t ms);
  void surveyHall();
  void armHallEdge();
  void pollHall(uint64_t now);
  bool simHall(uint64_t now, bool edge);
  void hallOnly();
  void lidNotify(bool closed);
  void acceptHall(int level, uint64_t now, const char *when);
  bool policyAnswer(bool *latch, bool *now);
  void readDisplay(uint64_t now);
  void applyCover(CoverPower::Step step, const char *why);
  void blank(const char *why);
  void unblank(const char *why);
  void sleepPark();
  void kickServe();
  static IOReturn displayInterest(void *target, void *ref, UInt32 type, IOService *provider, void *arg, vm_size_t size);
  void releaseAll();
  void describe(uint64_t seconds);
  bool romWrite(uint8_t value);
  int romRead();

public:
  IOService *probe(IOService *provider, SInt32 *score) override;
  bool start(IOService *provider) override;
  IOReturn setPowerState(unsigned long state, IOService *device) override;
};

OSDefineMetaClassAndStructors(PianoKeyboard, IOService)

IOService *PianoKeyboard::probe(IOService *provider, SInt32 *score)
{
  readArgs();
  if (!gArgs.level || !OSDynamicCast(IOPlatformExpertDevice, provider)) return nullptr;
  return IOService::probe(provider, score);
}

bool PianoKeyboard::start(IOService *provider)
{
  if (!IOService::start(provider)) return false;
  note("start: piano-keyboard=%u (%s), stop %u, I2C half-bit %u us, poll %u ms, rails %u, touchpad cmd %u, backlight %u, auth %u, "
       "raw %u, fnrow %u, hall %u (pull %u, %s, trace %u), lid %u, firmware %llu bytes",
       gArgs.level, gArgs.level >= 2 ? "HID devices for macOS" : "raw reports logged, nothing for macOS", gArgs.stop, gArgs.halfUs,
       gArgs.pollMs, gArgs.rails, gArgs.touchpad, gArgs.backlight, gArgs.auth, gArgs.raw, gArgs.fnrow, gArgs.hall, gArgs.hallPull,
       gArgs.hallActiveLow ? "active-low" : "active-high", gArgs.hallTrace, gArgs.lid,
       (unsigned long long)piano_keyboard_firmware_size);
  setProperty("piano-keyboard", gArgs.level, 32);
  PointerConfig pc;
  pc.divide = int32_t(gArgs.divide);
  pc.scrollCounts = int32_t(gArgs.scroll);
  pc.tap = gArgs.tap != 0;
  pc.invertX = gArgs.invert & 1;
  pc.invertY = gArgs.invert & 2;
  pc.scrollInvert = gArgs.scrollInvert != 0;
  pc.gestures = gArgs.gestures != 0;
  pc.typingMs = gArgs.typing;
  pc.restingThumb = gArgs.resting != 0;
  pc.tapMs = gArgs.tapMs;
  pc.tapTravel = gArgs.tapTravel;
  if (gArgs.tapVeto) pc.tapVeto = screenVeto;
  fPointer.configure(pc);
  fMtEncoder.configure((gArgs.invert & 1) != 0, (gArgs.invert & 2) != 0, gArgs.mt2Scale, gArgs.resting != 0);
  fMtPacer.configure(gArgs.intervalUs);
  fHalfBit.configure(gArgs.halfUs, pianokeyboard::mt2::kHalfBitFallbackUs);
  setProperty(kIOHIDBuiltInKey, kOSBooleanTrue);
  setProperty("piano-keyboard-halfbit", uint64_t(fHalfBit.currentUs()), 32);
  if (gArgs.mt2) {
    __atomic_store_n(&gClickpadMode, gArgs.clickpad ? 1u : 0u, __ATOMIC_RELEASE);
    registerClickpadSysctl();
    const pianokeyboard::mt2::Mt2Geometry &g = fMtEncoder.geometry();
    setProperty("piano-keyboard-mt2-scale", uint64_t(g.scalePct), 32);
    note("MT2/clickpad: enabled (0x%04x:0x%04x, %ux%u hmm scale=%u%%, interval=%u us, halfbit=%u us, clickpad=%u, sysctl machdep.piano_keyboard_clickpad)",
         pianokeyboard::mt2::kVendorId, gArgs.mt2Pid, g.widthHmm, g.heightHmm, g.scalePct, gArgs.intervalUs,
         fHalfBit.currentUs(), gArgs.clickpad ? 1u : 0u);
  }
  fKeyFilter.fnRow = gArgs.fnrow != 0;
  gTouchpad = makeTouchpadDescriptor(gArgs.dpi, gArgs.scrollRes);
  fBacklight.configure(gArgs.backlight, gArgs.backlightIdle * 1000);
  PollConfig poll;
  poll.activeMs = gArgs.pollMs;
  poll.idleMs = gArgs.idlePoll;
  poll.slowMs = gArgs.slowPoll;
  fPoll.configure(poll);
  note("touchpad: %u dpi declared (%u counts per pointer count), scroll %u counts per wheel count at %u per inch%s, %s, taps %s, "
       "typing guard %u ms, three-finger gestures %s; backlight %u%s; poll %u / %u / %u ms (active / idle / detached or closed)",
       gArgs.dpi, gArgs.divide, gArgs.scroll, gArgs.scrollRes, gArgs.scrollRes ? "" : " (none: macOS's 9)",
       gArgs.scrollInvert ? "scrolling inverted" : "natural scrolling", gArgs.tap ? "on" : "off", gArgs.typing,
       gArgs.gestures ? "ON" : "off (recognised for the log only)", gArgs.backlight,
       gArgs.backlightIdle ? ", off when idle" : "", gArgs.pollMs, gArgs.idlePoll, gArgs.slowPoll);
  note("touchpad: a tap at most %u ms and %u counts of travel, %s; a thumb resting in the bottom fifth %s; two fingers pressing "
       "within 45 mm: the right button, else the left", gArgs.tapMs, gArgs.tapTravel,
       gArgs.tapVeto ? "dropped while a finger is on the touch screen" : "sent whatever the touch screen does",
       gArgs.resting ? "not counted while another finger is above it" : "counted (piano-keyboard-resting=0)");
  note("interrupt: piano-keyboard-irq=%u (%s); panel brightness keys %s (piano-backlight-keys)", gArgs.irq,
       gArgs.irq ? "gpio97 on the TLMM summary when it opens" : "polled", pianobacklight::keysEnabled() ? "on" : "off");
  fGate.configure(gArgs.lidDrop != 0);
  fCover.configure(gArgs.blank != 0);
  note("power: piano-keyboard-blank=%u (%s), piano-keyboard-lid-drop=%u (%s); lid %u (%s)", gArgs.blank,
       gArgs.blank ? "the MCU's power follows the display: 0x25 = 0 and the sleep line while it is off" : "the MCU always runs",
       gArgs.lidDrop, gArgs.lidDrop ? "key and touchpad input dropped while the cover is closed" : "input kept with the cover closed",
       gArgs.lid, gArgs.lid ? "this driver tells IOPMrootDomain the clamshell" : "the clamshell is PianoPolicy's (piano-policy-lid=1)");
  if (gArgs.hallSim) registerHallSim();
  fAuthRefresh.baseOffMs = gArgs.cycleOffMs;
  setProperty("piano-keyboard-auth-cycles", 0ull, 32);
  if (gArgs.auth) piano_devauth_start();
  fSleepLock = IOLockAlloc();
  fAuthLock = IOSimpleLockAlloc();
  thread_t thread = nullptr;
  if (!fSleepLock || !fAuthLock || kernel_thread_start(threadMain, this, &thread) != KERN_SUCCESS) {
    stage(-1, "kernel_thread_start");
    return true;   // stays attached and does nothing more
  }
  thread_deallocate(thread);
  registerService();
  note("system sleep: in the power tree (%#x): the serving thread parks while suspended; gpio95 latched for the kernel's keyboard "
       "wake only as PianoPolicy says (else cover open and attached)", pianopower::join(this));
  return true;
}

void PianoKeyboard::threadMain(void *self, wait_result_t)
{
  static_cast<PianoKeyboard *>(self)->run();
}

bool PianoKeyboard::step(int32_t n, const char *what)
{
  if (gArgs.stop && uint32_t(n) >= gArgs.stop) {
    note("stopped before step %d (%s): piano-keyboard-stop=%u", n, what, gArgs.stop);
    return false;
  }
  stage(n, what);
  return true;
}

void PianoKeyboard::run()
{
  if (!step(1, "survey (read only): pins, hall sensor, rails, RSC")) return;
  survey();
  const bool served = step(2, "pins: reset/sleep low (asserted), gpio56/57/97/95 GPIO inputs") && setupPins() &&
                      step(3, "rails: RPMh votes L11B 1.8 V then L14B 3.3 V") && setupRails() &&
                      step(4, "power-on: reset released, boot ROM 500 ms, sleep released 50 ms; boot ROM id and state") && powerOn() &&
                      step(5, "firmware: header, data blocks, verify, boot") && loadFirmware() &&
                      step(6, "serving: gpio97 edges latched and polled, frames read from register 0x4c");
  setProperty("piano-keyboard-stage", uint64_t(uint32_t(piano_keyboard_stage)), 32);
  if (!served) {
    armHallEdge();
    hallOnly();
    return;
  }
  armIrq();
  armHallEdge();
  if (gArgs.level >= 2 && !publish()) {
    hallOnly();
    return;
  }
  setProperty("piano-keyboard-stage", uint64_t(uint32_t(piano_keyboard_stage)), 32);
  serve();
}

// ------------------------------------------------------------------------------------------------------------- steps 1-5
void PianoKeyboard::survey()
{
  for (Pin &p : gPin) {
    if (!mapRegion(p.page, kTlmm + uint64_t(p.gpio) * 0x1000, 0x10)) {
      note("pins: gpio%u (%s) does not map", p.gpio, p.name);
      continue;
    }
    p.ctl = rd32(p.page.va + kCtl);
    p.io = rd32(p.page.va + kIo);
    p.intrCfg = rd32(p.page.va + kIntrCfg);
    note("pins: gpio%-3u %-6s CTL %08x (function %u, pull %u, drive %u mA, %s%s) IO %08x (in %u, out %u) INTR_CFG %08x STATUS %08x",
         p.gpio, p.name, p.ctl, (p.ctl >> 2) & 15, p.ctl & 3, 2 * (((p.ctl >> 6) & 7) + 1), p.ctl & kOe ? "output" : "input",
         p.ctl & kEgpioPresent ? (p.ctl & kEgpioEnable ? ", eGPIO ours" : ", eGPIO not ours") : "", p.io, p.io & 1, (p.io >> 1) & 1,
         p.intrCfg, rd32(p.page.va + kIntrStatus));
  }
  surveyHall();
  if (gArgs.rails && readRails()) {
    if (mapRegion(gRsc, kRscDrv, 0x10000)) {
      const uint32_t id = rd32(gRsc.va);
      gLayout = rscLayout(id);
      char line[160];
      size_t used = 0;
      for (unsigned t = 0; t < 3; ++t)
        used += size_t(snprintf(line + used, sizeof line - used, "%sTCS %u %s", t ? ", " : "", t,
                                rscRd(gLayout.tcsStride * t + gLayout.status) ? "idle" : "busy"));
      note("rsc: DRV 2 id %#x (version %u.%u), %s", id, (id >> 16) & 0xff, (id >> 8) & 0xff, line);
    } else {
      note("rsc: cannot map %#llx", (unsigned long long)kRscDrv);
    }
  }
  uint32_t code = 0;
  const int image = imageCheck(piano_keyboard_firmware, uint32_t(piano_keyboard_firmware_size), &code);
  note("firmware: %llu bytes, %s (code %u bytes, %u blocks)", (unsigned long long)piano_keyboard_firmware_size,
       image ? "NOT usable" : "image checks pass", code, (code + kDataChunk - 1) / kDataChunk);
}

// ------------------------------------------------------------------------------------------------------------ the hall sensor
// gpio80, read only. Its CTL tells whether it is a GPIO input (function 0) as the boot stages leave it; the level is read whatever
// the function (TLMM's IO bit 0 is the pad).
void PianoKeyboard::surveyHall()
{
  if (!gArgs.hall) {
    note("hall: gpio80 not read (piano-keyboard-hall=0)");
    return;
  }
  Pin &p = gHall;
  if (!mapRegion(p.page, kTlmm + uint64_t(p.gpio) * 0x1000, 0x10)) {
    note("hall: gpio80 does not map: no hall sensor");
    return;
  }
  p.ctl = rd32(p.page.va + kCtl);
  p.io = rd32(p.page.va + kIo);
  p.intrCfg = rd32(p.page.va + kIntrCfg);
  if (gArgs.hallPull) {
    const uint32_t before = p.ctl;
    const uint32_t after = (before & ~0x3u) | gArgs.hallPull;
    if (after != before) {
      wr32(p.page.va + kCtl, after);
      p.ctl = rd32(p.page.va + kCtl);
      p.io = rd32(p.page.va + kIo);
      note("hall: gpio80 pull override %u: CTL %08x -> %08x (DT pull was %u)", gArgs.hallPull, before, p.ctl, before & 3);
    }
  }
  fHall = int(hallOpenFromRaw(p.io & 1u, gArgs.hallActiveLow));
  fHallDebounce.reset(fHall);
  note("hall: gpio80 CTL %08x (function %u, pull %u, %s) IO %08x INTR_CFG %08x: raw %u, cover %s at start (level %u; Ubuntu DT switch-lid "
       "is GPIO_ACTIVE_LOW: low = closed; edge latch pending)%s",
       p.ctl, (p.ctl >> 2) & 15, p.ctl & 3, p.ctl & kOe ? "output" : "input", p.io, p.intrCfg, p.io & 1,
       fHall ? "open" : "closed", fHall, gArgs.lid ? "" : "; macOS is not told (piano-keyboard-lid=0)");
  setProperty("piano-keyboard-hall", uint64_t(fHall), 32);
  __atomic_store_n(&gHallPresent, 1u, __ATOMIC_RELEASE);
}

// Ubuntu's gpio-keys switch-lid is an EDGE interrupt on gpio80. Keep the DT's pull and active-low level, but consume both edges
// through TLMM's raw status latch. The apps target is disabled: this is edge-latched polling, not a second unowned GIC handler.
void PianoKeyboard::armHallEdge()
{
  if (!gArgs.hall || !gHall.page.va) return;
  constexpr uint32_t kEnable = 1u << 0, kPolarity = 1u << 1, kDetect = 3u << 2, kRaw = 1u << 4;
  const uint32_t found = gHall.intrCfg;
  const uint32_t cfg = (found & ~(kEnable | kPolarity | kDetect | kRaw)) | kDetect | kPolarity | kRaw;
  wr32(gHall.page.va + kIntrStatus, 0);
  wr32(gHall.page.va + kIntrCfg, cfg);
  fHallEdge = true;
  note("hall: gpio80 INTR_CFG %08x -> %08x (both edges, raw status latch, interrupt disabled; pull %u preserved, GPIO_ACTIVE_LOW)",
       found, rd32(gHall.page.va + kIntrCfg), gHall.ctl & 3);
}

// Sample gpio80 at the poll interval or on a latched edge. An edge schedules a short confirmation before publishing the level.
void PianoKeyboard::pollHall(uint64_t now)
{
  bool edge = false;
  if (fHallEdge) {
    edge = (rd32(gHall.page.va + kIntrStatus) & 1u) != 0;
    if (edge) {
      wr32(gHall.page.va + kIntrStatus, 0);
      ++fHallEdges;
    }
  }
  if (fHall >= 0 && gHallSimLock && simHall(now, edge)) return;
  if (fHall < 0 || (!edge && now < fHallNextMs && fHallDebounce.waitMs(now, 1))) return;
  fHallNextMs = now + fPoll.config().hallMs;
  const uint32_t raw = rd32(gHall.page.va + kIo) & 1u;
  const int sample = int(hallOpenFromRaw(raw, gArgs.hallActiveLow));
  if (edge || gArgs.hallTrace)
    note("hall: gpio80 poll raw %u -> %s (edge %u, accepted %s, sample %s)", raw, sample ? "open" : "closed", edge ? 1 : 0,
         fHall ? "open" : "closed", sample ? "open" : "closed");
  const bool confirmingEdge = fHallDebounce.pending();
  if (fHallDebounce.sample(fHall, sample, edge, now)) acceptHall(sample, now, confirmingEdge ? " (gpio80 edge confirmed)" : "");
}

// piano-keyboard-hall-sim=1 (HallSim.h): a requested simulated level accepted, or the sensor read again when one ends. True while a
// simulation holds the cover (this pass's real sample is not taken).
bool PianoKeyboard::simHall(uint64_t now, bool edge)
{
  IOLockLock(gHallSimLock);
  const HallSimStep st = gHallSim.step(fHall);
  IOLockUnlock(gHallSimLock);
  if (st.accept >= 0) {
    acceptHall(st.accept, now, " (simulated: machdep.piano_keyboard_hall_sim)");
  } else if (st.readReal) {
    const uint32_t raw = rd32(gHall.page.va + kIo) & 1u;
    const int sample = int(hallOpenFromRaw(raw, gArgs.hallActiveLow));
    fHallDebounce.reset(sample);
    fHallNextMs = now + fPoll.config().hallMs;
    note("hall sim: ended: the sensor again (gpio80 raw %u -> %s; accepted %s)", raw, coverName(sample), coverName(fHall));
    if (sample != fHall) acceptHall(sample, now, " (the sensor again after a simulation)");
  } else if (st.changed) {
    note("hall sim: cover %s: already the accepted level, nothing sent", coverName(fHall));
  }
  if (st.skipReal && edge) note("hall sim: a gpio80 edge while simulated (ignored; raw %u)", rd32(gHall.page.va + kIo) & 1u);
  return st.skipReal;
}

// A new accepted hall level: logged, published (with its message), the clamshell (piano-keyboard-lid), the input gate.
void PianoKeyboard::acceptHall(int level, uint64_t now, const char *when)
{
  fHall = level;
  if (fHall) {
    fI2cRecovery.onWakeOrCoverEdge(true);
    fQuiesceLogged = false;
  }
  ++fHallChanges;
  note("hall: cover %s%s (gpio80 %d, change %u, %llu s after start)", fHall ? "open" : "closed", when, fHall, fHallChanges,
       (unsigned long long)(fStartMs ? (now - fStartMs) / 1000 : 0));
  setProperty("piano-keyboard-hall", uint64_t(fHall), 32);
  published("piano-keyboard-hall");
  lidNotify(!fHall);
  if (fGate.hall(fHall)) {
    releaseAll();
    note("hall: cover closed: key and touchpad input dropped until it opens (piano-keyboard-lid-drop=1); everything released");
  } else if (fGate.enabled() && fHall && fGate.changes()) {
    note("hall: cover open: input again (%u reports dropped while it was closed)", fGate.droppedNow());
  }
}

// piano-keyboard-lid=1/2 only: the hall state to IOPMrootDomain as a clamshell (an asynchronous power event there). =1 first
// disables clamshell sleep, so a close reports the state without putting the system to sleep; =2 allows it.
void PianoKeyboard::lidNotify(bool closed)
{
  if (!gArgs.lid || fHall < 0) return;
  IOPMrootDomain *root = getPMRootDomain();
  if (!root) {
    note("hall: no IOPMrootDomain: clamshell %s not sent", closed ? "closed" : "opened");
    return;
  }
  if (!fLidSetup) {
    fLidSetup = true;
    root->receivePowerNotification(gArgs.lid >= 2 ? kIOPMEnableClamshell : kIOPMDisableClamshell);
    note("hall: piano-keyboard-lid=%u: clamshell sleep %s (%s sent)", gArgs.lid, gArgs.lid >= 2 ? "ALLOWED" : "disabled",
         gArgs.lid >= 2 ? "kIOPMEnableClamshell" : "kIOPMDisableClamshell");
  }
  root->receivePowerNotification(closed ? kIOPMClamshellClosed : kIOPMClamshellOpened);
  note("hall: %s sent to IOPMrootDomain", closed ? "kIOPMClamshellClosed" : "kIOPMClamshellOpened");
}

// The bring-up stopped (a failed step, piano-keyboard-stop): the hall sensor is still polled and logged.
void PianoKeyboard::hallOnly()
{
  if (fHall < 0) return;
  note("hall: polled every %u ms without the keyboard (the bring-up stopped at step %d)", fPoll.config().hallMs, piano_keyboard_stage);
  fStartMs = nowMs();
  lidNotify(!fHall);
  for (;;) {
    pollHall(nowMs());
    IOSleep(fHallDebounce.waitMs(nowMs(), fPoll.config().hallMs));
  }
}

bool PianoKeyboard::setupPins()
{
  for (const Pin &p : gPin)
    if (!p.page.va) {
      stage(-2, "a pin does not map");
      return false;
    }
  // Reset and sleep: output value low first, then output enabled (reset no pull, sleep pull-down: the DT's keyboard-default-state).
  drive(kReset, false);
  drive(kSleep, false);
  wr32(pinVa(kReset) + kCtl, pinCfg(kReset, 0, true));
  wr32(pinVa(kSleep) + kCtl, pinCfg(kSleep, kPullDown, true));
  wr32(pinVa(kStatus) + kCtl, pinCfg(kStatus, 0, false));
  wr32(pinVa(kIrq) + kCtl, pinCfg(kIrq, gPin[kIrq].ctl & 3, false));
  wr32(pinVa(kIrq) + kIntrCfg, gPin[kIrq].intrCfg & ~1u);   // no interrupt to the GIC
  // The bus pins as GPIO inputs without a pull until the rails are up (no current into an unpowered MCU); their output value 0 is
  // what "low" drives later.
  drive(kSda, false);
  drive(kScl, false);
  wr32(pinVa(kScl) + kCtl, pinCfg(kScl, 0, false));
  wr32(pinVa(kSda) + kCtl, pinCfg(kSda, 0, false));
  IODelay(50);
  note("pins: reset %u sleep %u (driven low), SDA %u SCL %u (inputs, no pull yet), irq %u, status %u", level(kReset), level(kSleep),
       level(kSda), level(kScl), level(kIrq), level(kStatus));
  static const LineIo io = {nullptr, lineSda, lineScl, readSda, readScl, delayUs};
  fBus.configure(io, gArgs.halfUs, 20000);
  return true;
}

bool PianoKeyboard::setupRails()
{
  if (!gArgs.rails) {
    note("rails: not voted (piano-keyboard-rails=0)");
    return true;
  }
  if (!gRsc.va || !gRails[0].address || !gRails[1].address) {
    stage(-3, "rails: no cmd-db address or RSC (see the survey)");
    return false;
  }
  // Cold-pulse ldob14 (3.3 V pogo/MCU DVDD) off while reset/sleep are low so warm reboots always clear any cover lock.
  if (vote(gRails[1], false)) IOSleep(250);
  for (const Rail &r : gRails)
    if (!vote(r, true)) {
      stage(-3, "rails: a vote did not complete");
      return false;
    }
  IOSleep(20);
  note("rails: up; bus SDA %u SCL %u, irq %u, status %u", level(kSda), level(kScl), level(kIrq), level(kStatus));
  return true;
}

bool PianoKeyboard::romWrite(uint8_t value)
{
  const uint8_t bytes[2] = {kRegBoot, value};
  const I2c r = fBus.write(kAddress, bytes, 2);
  IOSleep(3);
  if (r != I2c::ok) note("boot ROM: command %#04x: %s", value, i2cName(r));
  return r == I2c::ok;
}
int PianoKeyboard::romRead()
{
  const uint8_t reg = kRegBoot;
  uint8_t v = 0;
  const I2c r = fBus.writeRead(kAddress, &reg, 1, &v, 1);
  if (r != I2c::ok) {
    note("boot ROM: read of register 0x5c: %s", i2cName(r));
    return -1;
  }
  return v;
}

bool PianoKeyboard::powerOn()
{
  lineScl(nullptr, true);   // released: the internal pull-ups on, beside the board's
  lineSda(nullptr, true);
  IOSleep(2);
  drive(kReset, true);
  IOSleep(500);
  drive(kSleep, true);
  IOSleep(50);
  note("power-on: reset %u sleep %u; bus SDA %u SCL %u, irq %u, status %u", level(kReset), level(kSleep), level(kSda), level(kScl),
       level(kIrq), level(kStatus));
  if (!fBus.recover()) note("power-on: the bus does not come free (SDA %u SCL %u)", level(kSda), level(kScl));
  int id = -1, state = -1;
  if (romWrite(kRomId)) id = romRead();
  if (romWrite(kRomState)) state = romRead();
  note("boot ROM: id %#x (want 0xc8), state %d (want 0: idle)", id, state);
  if (id != kBootId) {
    stage(-4, "boot ROM: no id 0xc8 at I2C 0x4c (MCU not powered, not there, or the bus is wrong)");
    return false;
  }
  if (state != kStateIdle) {
    stage(-4, "boot ROM: not idle");
    return false;
  }
  return true;
}

bool PianoKeyboard::loadFirmware()
{
  const uint64_t t0 = nowMs();
  uint32_t code = 0;
  const int checked = imageCheck(piano_keyboard_firmware, uint32_t(piano_keyboard_firmware_size), &code);
  if (checked) {
    note("firmware: image check %d (-1 size, -2 magic, -3 code size, -4 code sum); built without MCU_Upgrade.bin?", checked);
    stage(-5, "firmware: no usable image");
    return false;
  }
  headerCommand(fWire, piano_keyboard_firmware, code);
  I2c r = fBus.write(kAddress, fWire, kHeaderWire);
  IOSleep(3);
  const int header = r == I2c::ok && romWrite(kRomState) ? romRead() : -1;
  note("firmware: header %s, state %d (want 1)", i2cName(r), header);
  if (header != kStateHeader) {
    stage(-5, "firmware: header not taken");
    return false;
  }
  unsigned blocks = 0;
  for (uint32_t offset = 0; offset < code; ++blocks) {
    const unsigned n = dataCommand(fWire, piano_keyboard_firmware, code, offset);
    r = fBus.write(kAddress, fWire, kDataWire);
    IOSleep(3);
    if (r != I2c::ok) {
      note("firmware: block %u (offset %u): %s at byte %u", blocks, offset, i2cName(r), fBus.failedByte);
      stage(-5, "firmware: a data block failed");
      return false;
    }
    offset += n;
  }
  const bool verify = romWrite(kRomVerify);
  IOSleep(10);
  const int verified = verify && romWrite(kRomState) ? romRead() : -1;
  note("firmware: %u blocks (%u bytes) in %llu ms; verify %s, state %d (want 3)", blocks, code, (unsigned long long)(nowMs() - t0),
       verify ? "sent" : "FAILED", verified);
  if (verified != kStateVerified) {
    stage(-5, "firmware: not verified");
    return false;
  }
  if (!romWrite(kRomBoot)) {
    stage(-5, "firmware: boot command failed");
    return false;
  }
  IOSleep(50);
  note("firmware: booted (%llu ms in all); irq %u, status %u", (unsigned long long)(nowMs() - t0), level(kIrq), level(kStatus));
  return true;
}

// Rising edges of gpio97 latched in its INTR_STATUS (raw status on, interrupt enable off: nothing reaches the GIC).
void PianoKeyboard::armIrq()
{
  const uint32_t cfg = (gPin[kIrq].intrCfg & ~(0x1fu | (7u << 8))) | (1u << 4) | (1u << 2) | (1u << 1) | (3u << 8);
  wr32(pinVa(kIrq) + kIntrCfg, cfg);
  wr32(pinVa(kIrq) + kIntrStatus, 0);
  note("serving: gpio97 INTR_CFG %08x (rising edge latched, not enabled), level %u; status gpio95 %u", rd32(pinVa(kIrq) + kIntrCfg),
       level(kIrq), level(kStatus));
  fStatusLevel = level(kStatus);
  setProperty("piano-keyboard-status", uint64_t(fStatusLevel), 32);
  setProperty("piano-keyboard-attached", 0ull, 32);
  if (!gArgs.irq) return;
  // The same latch, and its interrupt on the TLMM summary line, enabled only while the loop waits (open() writes INTR_CFG again,
  // latched and not enabled, with the PDC wake bit cleared: gpio97 is never a wake source).
  char why[160] = {};
  fIrqLive = fPin.open("PianoKeyboard", 97, pinVa(kIrq), pianoirq::tlmm::Trigger::rising, why, sizeof why);
  if (fIrqLive)
    note("serving: gpio97 interrupt on the TLMM summary (SPI %u, INTID %u): slot %u, INTR_CFG armed %08x masked %08x; waits end on the "
         "edge, else after at most %u ms", pianoirq::kSpiTlmmSummary, pianoirq::intid(pianoirq::kSpiTlmmSummary), fPin.slot, fPin.armed,
         fPin.masked, fPoll.config().hallMs);
  else
    note("serving: gpio97 interrupt NOT used (%s): polled", why);
}

// --------------------------------------------------------------------------------------------------------------- HID (level 2)
bool PianoKeyboard::publish()
{
  const unsigned childCount = gArgs.mt2 ? 3u : 2u;
  for (unsigned k = 0; k < childCount; ++k) {
    const Kind kind = k == 0 ? Kind::keyboard : (k == 1 ? Kind::touchpad : Kind::pointer);
    const bool mt2 = (kind == Kind::touchpad && gArgs.mt2 != 0);
    PianoKeyboardHID *hid = OSTypeAlloc(PianoKeyboardHID);
    OSDictionary *initProps = OSDictionary::withCapacity(6);
    if (initProps) {
      initProps->setObject(kIOHIDBuiltInKey, kOSBooleanTrue);

      if (mt2) {
        initProps->setObject("MT Built-In", kOSBooleanTrue);
        initProps->setObject("TrackpadEmbedded", kOSBooleanTrue);
        if (OSNumber *iv = OSNumber::withNumber(uint64_t(gArgs.intervalUs), 32)) {
          initProps->setObject(kIOHIDReportIntervalKey, iv);
          iv->release();
        }
      }
    }
    if (hid) {
      hid->fKind = kind;
      hid->fMt2 = mt2;
      hid->fMt2Pid = gArgs.mt2Pid;
      hid->fMtFeatures.scalePct = gArgs.mt2Scale;
      hid->fLeds = ledRequest;
      hid->fLedsContext = this;
      if (mt2) {
        hid->fFeatureLock = IOLockAlloc();
        hid->fMtInput = IOBufferMemoryDescriptor::withCapacity(pianokeyboard::mt2::kMaxReportBytes, kIODirectionNone);
        if (!hid->fFeatureLock || !hid->fMtInput) {
          OSSafeReleaseNULL(initProps);
          OSSafeReleaseNULL(hid);
          stage(-6, "HID device: MT2 alloc");
          return false;
        }
      }
    }
    const bool inited = hid && hid->init(initProps);
    OSSafeReleaseNULL(initProps);
    if (!inited) {
      OSSafeReleaseNULL(hid);
      stage(-6, "HID device: init");
      return false;
    }
    hid->setProperty(kIOHIDBuiltInKey, kOSBooleanTrue);
    if (!hid->attach(this)) {
      OSSafeReleaseNULL(hid);
      stage(-6, "HID device: attach");
      return false;
    }
    if (!hid->start(this)) {
      hid->detach(this);
      OSSafeReleaseNULL(hid);
      stage(-6, "HID device: IOHIDDevice::start");
      return false;
    }
    fHid[k] = hid;
    const uint32_t vid = mt2 ? pianokeyboard::mt2::kVendorId : kVendorId;
    const uint32_t pid = mt2 ? gArgs.mt2Pid : kProductId;
    const unsigned descLen = mt2 ? unsigned(sizeof pianokeyboard::mt2::kDescriptor)
                                 : (kind == Kind::touchpad ? gTouchpad.length : deviceInfo(kind).descriptorBytes);
    note("HID device %s (%s): transport %s, vendor %#x product %#x, usage %#x/%#x, %u-byte descriptor, registry ID %#llx",
         deviceInfo(kind).product, kind == Kind::pointer ? "clickpad-pointer" : (kind == Kind::touchpad ? "touchpad" : "keyboard"),
         "I2C", vid, pid,
         mt2 ? 1u : deviceInfo(kind).usagePage, mt2 ? 2u : deviceInfo(kind).usage,
         descLen, hid->getRegistryEntryID());
  }
  if (OSDictionary *matching = IOService::serviceMatching("IOHIDEventService")) {
    fPublished = IOService::addMatchingNotification(gIOFirstPublishNotification, matching, eventServicePublished, this, nullptr);
    matching->release();
  }
  if (gArgs.mt2) publishMt2Telemetry();
  return true;
}

bool PianoKeyboard::eventServicePublished(void *, void *, IOService *service, IONotifier *)
{
  for (IOService *provider = service->getProvider(); provider; provider = provider->getProvider())
    if (PianoKeyboardHID *hid = OSDynamicCast(PianoKeyboardHID, provider)) {
      note("event service %s published on %s: macOS has it", service->getMetaClass()->getClassName(), deviceInfo(hid->fKind).product);
      break;
    }
  return true;
}

void PianoKeyboard::ledRequest(void *self, uint8_t leds)
{
  PianoKeyboard *k = static_cast<PianoKeyboard *>(self);
  __atomic_store_n(&k->fLedWanted, uint32_t(leds), __ATOMIC_RELEASE);
  __atomic_fetch_add(&k->fLedRequests, 1, __ATOMIC_RELEASE);
  // With the interrupt the serving thread may wait up to 500 ms: wake it so the Caps Lock LED follows at once.
  if (k->fIrqLive && k->fPin.ok) {
    __atomic_store_n(&k->fKickPending, 1u, __ATOMIC_RELEASE);
    pianoirq::kick(&k->fPin.s->gen[k->fPin.slot]);
  }
}

static pianogpuboost::InputBoostSender gGpuBoost;   // zero-initialised: PianoA830's piano-gpu-boost (PianoGpuBoost.h)

IOReturn PianoKeyboard::send(Kind kind, const uint8_t *bytes, unsigned length)
{
  PianoKeyboardHID *hid = kind == Kind::keyboard ? fHid[0] : (kind == Kind::pointer ? fHid[2] : fHid[1]);
  if (!hid) return kIOReturnNotReady;
  gPerfInput.notify(kind == Kind::keyboard ? pianoperf::kKeyboard : pianoperf::kPointer);
  IOBufferMemoryDescriptor *report = IOBufferMemoryDescriptor::withBytes(bytes, length, kIODirectionNone);
  const IOReturn rc = report ? hid->handleReport(report) : kIOReturnNoMemory;
  OSSafeReleaseNULL(report);
  ++fSent;
  if (rc == kIOReturnSuccess) gGpuBoost.note();
  if (rc != kIOReturnSuccess && (++fSendErrors <= 5 || fSendErrors % 1000 == 0))
    note("%s: handleReport %#x (%u failures)", deviceInfo(kind).product, rc, fSendErrors);
  return rc;
}

void PianoKeyboard::publishMt2Telemetry()
{
  setProperty("piano-keyboard-touch-frames", uint64_t(fTouch), 32);
  setProperty("piano-keyboard-mt-sent", uint64_t(fMtSent), 32);
  setProperty("piano-keyboard-mt-errors", uint64_t(fMtErrors), 32);
  setProperty("piano-keyboard-mt-contact-frames", uint64_t(fMtContactFrames), 32);
  if (fMtLastRawLen) {
    char rawHex[96];
    setProperty("piano-keyboard-mt-last-raw", hex(fMtLastRaw, fMtLastRawLen, rawHex, sizeof rawHex));
  }
  if (fMtLastReportLen) {
    char reportHex[192];
    setProperty("piano-keyboard-mt-last-report", hex(fMtLastReport, fMtLastReportLen, reportHex, sizeof reportHex));
  }
  if (fMtLastXy[0]) setProperty("piano-keyboard-mt-last-xy", fMtLastXy);
  if (PianoKeyboardHID *hid = fHid[1]) {
    IOLockLock(hid->fFeatureLock);
    const bool enabled = hid->fMtFeatures.enabled;
    IOLockUnlock(hid->fFeatureLock);
    const auto &st = fMtEncoder.stats();
    setProperty("piano-keyboard-mt-enabled", uint64_t(enabled ? 1u : 0u), 32);
    setProperty("piano-keyboard-mt-gets", uint64_t(__atomic_load_n(&hid->fFeatureGets, __ATOMIC_RELAXED)), 32);
    setProperty("piano-keyboard-mt-sets", uint64_t(__atomic_load_n(&hid->fFeatureSets, __ATOMIC_RELAXED)), 32);
    setProperty("piano-keyboard-mt-fails", uint64_t(__atomic_load_n(&hid->fFeatureFailures, __ATOMIC_RELAXED)), 32);
    setProperty("piano-keyboard-mt-dups", uint64_t(st.duplicateIds), 32);
    setProperty("piano-keyboard-mt-bumped", uint64_t(st.timestampBumps), 32);
    setProperty("piano-keyboard-mt-coalesced", 0ull, 32);
    setProperty("piano-keyboard-mt-jumps", uint64_t(st.jumps), 32);
    setProperty("piano-keyboard-mt-resting", uint64_t(st.restingSuppressed), 32);
    setProperty("piano-keyboard-mt-ticks", uint64_t(st.tickFrames), 32);
    setProperty("piano-keyboard-mt-oor", uint64_t(st.oorDropped), 32);
    setProperty("piano-keyboard-mt-last-ts", uint64_t(fMtEncoder.lastTs21()), 64);
  }
  publishI2cRecoveryTelemetry();
}

void PianoKeyboard::publishI2cRecoveryTelemetry()
{
  setProperty("piano-keyboard-i2c-retries", uint64_t(fI2cRecovery.retries()), 32);
  setProperty("piano-keyboard-soft-resets", uint64_t(fI2cRecovery.softResets()), 32);
  setProperty("piano-keyboard-hard-resets", uint64_t(fI2cRecovery.hardResets()), 32);
  setProperty("piano-keyboard-quiesced", uint64_t(fI2cRecovery.isQuiesced() ? 1u : 0u), 32);
}

void PianoKeyboard::handleI2cRecovery(uint64_t now)
{
  const bool allow = fCover.running() && fHall != 0;
  const pianokeyboard::I2cRecovery::Action act = fI2cRecovery.onFailure(now, allow);
  if (act == pianokeyboard::I2cRecovery::Action::sleepNudge) {
    releaseAll();
    drive(kSleep, false);
    IOSleep(10);
    drive(kSleep, true);
    (void)ReadyWait::run([] { return level(kIrq); }, [](unsigned ms) { IOSleep(ms); });
    const bool freeBus = fBus.recover();
    note("recovery: sleep-line nudge complete (bus %s, streak %u)", freeBus ? "free" : "busy", fI2cRecovery.streak());
    publishI2cRecoveryTelemetry();
  } else if (act == pianokeyboard::I2cRecovery::Action::hardReload) {
    releaseAll();
    coverAttached(false, "I2C recovery hard reset");
    drive(kReset, false);
    drive(kSleep, false);
    IOSleep(10);
    const bool ok = powerOn() && loadFirmware();
    fI2cRecovery.recordHardAttempt(nowMs(), ok);
    if (ok) fConsecutiveErrors = 0;
    note("recovery: hard reset + firmware reload %s (attempt %u/%u)", ok ? "ok" : "FAILED",
         fI2cRecovery.hardRecoveries(), fI2cRecovery.config().maxHardRecoveries);
    publishI2cRecoveryTelemetry();
  } else if (act == pianokeyboard::I2cRecovery::Action::quiesced && !fQuiesceLogged) {
    fQuiesceLogged = true;
    releaseAll();
    note("recovery: I2C quiesced after %u hard attempts; awaiting wake or cover open edge", fI2cRecovery.hardRecoveries());
    publishI2cRecoveryTelemetry();
  }
}

bool PianoKeyboard::deliverMt2Report(const uint8_t *bytes, uint32_t length, uint64_t tsUs)
{
  PianoKeyboardHID *hid = fHid[1];
  if (!hid || !hid->mt2Active() || !hid->fMtInput || !bytes || !length) return false;
  const uint32_t repLen = length <= sizeof(fMtLastReport) ? length : uint32_t(sizeof(fMtLastReport));
  memcpy(fMtLastReport, bytes, repLen);
  fMtLastReportLen = repLen;
  gPerfInput.notify(pianoperf::kPointer);
  hid->fMtInput->setLength(length);
  const IOReturn rc = hid->fMtInput->writeBytes(0, bytes, length) == length
                      ? hid->handleReportWithTime(absTimeForUs(tsUs), hid->fMtInput, kIOHIDReportTypeInput, 0)
                      : kIOReturnError;
  ++fSent;
  if (rc == kIOReturnSuccess) {
    ++fMtSent;
    gGpuBoost.note();
    const uint64_t now = nowMs();
    if (fMtSent <= 5 || fMtContactFrames <= 5 || now >= fMtTelemetryNextMs) {
      fMtTelemetryNextMs = now + 5000;
      publishMt2Telemetry();
    }
    return true;
  }
  ++fMtErrors;
  {
    const uint64_t now = nowMs();
    if (fMtErrors <= 5 || now >= fMtTelemetryNextMs) {
      fMtTelemetryNextMs = now + 500;
      publishMt2Telemetry();
    }
  }
  if (++fSendErrors <= 5 || fSendErrors % 1000 == 0)
    note("%s MT2: handleReportWithTime %#x (%u failures)", deviceInfo(Kind::touchpad).product, rc, fSendErrors);
  return false;
}

IOReturn PianoKeyboard::sendClickpadButton(uint32_t mask)
{
  if (!fHid[2]) return kIOReturnNotReady;
  uint8_t ptr[kPointerBytes];
  pianokeyboard::clickpad::encodeButtonReport(mask, ptr);
  const IOReturn rc = send(Kind::pointer, ptr, sizeof ptr);
  fClickpadLastErr = rc;
  if (rc != kIOReturnSuccess) ++fClickpadErrors;
  if (++fClickpadLogs <= 5 || rc != kIOReturnSuccess)
    note("clickpad: companion pointer button mask=%#x -> %s (%#x)", mask, rc == kIOReturnSuccess ? "ok" : "FAILED", rc);
  return rc;
}

void PianoKeyboard::resetClickpad(const char *why)
{
  const bool active = fClickpad.forwarded() != 0u;
  fClickpadFallbackActive = false;
  fClickpad.reset([this](uint32_t mask) { (void)sendClickpadButton(mask); });
  if (active) note("clickpad: released button (%s)", why);
}

void PianoKeyboard::deliverMt2Batch(const pianokeyboard::mt2::TpFrame *frames, unsigned count, uint64_t nowUsVal)
{
  if (!count || !mt2Enabled()) return;
  uint64_t tsUs[24] = {};
  if (count > 24) count = 24;
  fMtPacer.pace(count, nowUsVal, tsUs);
  for (unsigned i = 0; i < count; ++i) {
    pianokeyboard::mt2::TpFrame mtFrame = frames[i];
    if (fHid[2]) {
      const uint32_t phys = frames[i].buttons & 3u;
      if (phys && !fClickpad.pressed()) ++fClickpadRawPresses;
      const bool enabled = __atomic_load_n(&gClickpadMode, __ATOMIC_ACQUIRE) != 0u;
      const uint32_t confident = pianokeyboard::clickpad::countConfidentFingers(frames[i], fMtEncoder);
      const uint32_t prevPtr = fClickpad.stats().pointerDispatches;
      bool companionFailed = false;
      const uint32_t mtMask = fClickpad.frame(phys, confident, enabled, [this, &companionFailed](uint32_t mask) {
        if (sendClickpadButton(mask) != kIOReturnSuccess) {
          companionFailed = true;
          if (mask != 0u) fClickpadFallbackActive = true;
        } else if (mask != 0u) {
          fClickpadFallbackActive = false;
        }
      });
      if (phys == 0u) fClickpadFallbackActive = false;
      if (companionFailed) ++fClickpadFallbacks;
      mtFrame.buttons = uint8_t(((companionFailed || fClickpadFallbackActive) ? phys : mtMask) & 3u);
      if (fClickpad.stats().pointerDispatches != prevPtr || companionFailed) {
        setProperty("piano-keyboard-clickpad-raw-btn", uint64_t(fClickpadRawPresses), 32);
        setProperty("piano-keyboard-clickpad-clicks", uint64_t(fClickpad.stats().separatedPresses), 32);
        setProperty("piano-keyboard-clickpad-right", uint64_t(fClickpad.stats().rightClicks), 32);
        setProperty("piano-keyboard-clickpad-ptr", uint64_t(fClickpad.stats().pointerDispatches), 32);
        setProperty("piano-keyboard-clickpad-err", uint64_t(fClickpadErrors), 32);
        setProperty("piano-keyboard-clickpad-last-err", uint64_t(uint32_t(fClickpadLastErr)), 32);
        setProperty("piano-keyboard-clickpad-fallback", uint64_t(fClickpadFallbacks), 32);
      }
    }
    uint8_t rep[pianokeyboard::mt2::kMaxReportBytes] = {};
    const uint32_t len = fMtEncoder.encodeFrame(mtFrame, tsUs[i], rep);
    if (!len) continue;
    const bool ok = deliverMt2Report(rep, len, tsUs[i]);
    if (++fPointerSent <= 3)
      note("MT2 touchpad report %u to macOS: %s (buttons %#x, contacts %u)",
           fPointerSent, ok ? "handleReportWithTime ok" : "handleReportWithTime FAILED",
           mtFrame.buttons, mtFrame.count);
  }
}

void PianoKeyboard::tickMt2()
{
  if (!gArgs.mt2 || !mt2Enabled() || !fMtEncoder.needsTick()) return;
  const uint64_t t = nowUs();
  uint8_t rep[pianokeyboard::mt2::kMaxReportBytes] = {};
  const uint32_t len = fMtEncoder.tick(t, rep);
  if (len) {
    fMtPacer.advanceTo(t);
    deliverMt2Report(rep, len, t);
  }
}

void PianoKeyboard::releaseMt2()
{
  fMtAssembler.reset();
  resetClickpad("releaseMt2");
  PianoKeyboardHID *hid = fHid[1];
  if (hid && hid->mt2Active()) {
    uint64_t t = nowUs();
    uint8_t rep[pianokeyboard::mt2::kMaxReportBytes] = {};
    uint32_t len = fMtEncoder.resetRelease(t, rep);
    if (len) {
      fMtPacer.advanceTo(t);
      deliverMt2Report(rep, len, t);
    }
    for (unsigned step = 0; step < 2 && fMtEncoder.needsTick(); ++step) {
      t += pianokeyboard::mt2::kTickUs;
      len = fMtEncoder.tick(t, rep);
      if (len) {
        fMtPacer.advanceTo(t);
        deliverMt2Report(rep, len, t);
      }
    }
  }
  fMtPacer.reset();
}

void PianoKeyboard::syncMt2Mode()
{
  PianoKeyboardHID *hid = fHid[1];
  if (!hid || !hid->mt2Active()) return;
  IOLockLock(hid->fFeatureLock);
  const unsigned generation = hid->fModeGeneration;
  IOLockUnlock(hid->fFeatureLock);
  if (generation != hid->fObservedGeneration) {
    hid->fObservedGeneration = generation;
    releaseMt2();
  }
}

bool PianoKeyboard::mt2Enabled()
{
  PianoKeyboardHID *hid = fHid[1];
  if (!hid || !hid->mt2Active()) return false;
  IOLockLock(hid->fFeatureLock);
  const bool enabled = !hid->fClosed && hid->fMtFeatures.enabled && hid->fObservedGeneration == hid->fModeGeneration;
  IOLockUnlock(hid->fFeatureLock);
  return enabled;
}

void PianoKeyboard::releaseAll()
{
  const uint8_t keyboard[kKeyboardBytes] = {kIdKeyboard}, consumer[kConsumerBytes] = {kIdConsumer};
  send(Kind::keyboard, keyboard, sizeof keyboard);
  send(Kind::keyboard, consumer, sizeof consumer);
  if (gArgs.mt2) {
    releaseMt2();
  } else {
    uint8_t pointer[kPointerBytes];
    Pointer::release(pointer);
    send(Kind::touchpad, pointer, sizeof pointer);
    fPointer.reset();
  }
  fKeyFilter.reset();
  fBrightness = pianobacklight::KeyWatch();
  memset(fLastKeys + 1, 0, kKeyboardBytes - 1);
}

// ------------------------------------------------------------------------------------------------------------------ step 6
bool PianoKeyboard::sendCommand(uint8_t cmd, uint8_t value, const char *what)
{
  uint8_t wire[kCommandWire];
  command(wire, cmd, value);
  const I2c r = fBus.write(kAddress, wire, kCommandWire);
  ++fCommands;
  if (r != I2c::ok) ++fCommandErrors;
  // Every LED command is logged (they are rare: attach, Caps Lock); the rest the first 20 and failures.
  if (r != I2c::ok || fCommands <= 20 || cmd == kCmdIndicator) note("command %#04x %s = %u: %s", cmd, what, value, i2cName(r));
  return r == I2c::ok;
}

void PianoKeyboard::authChallengeCallback(void *ctx, uint32_t gen, int status, const uint8_t hostChallenge[16])
{
  PianoKeyboard *k = static_cast<PianoKeyboard *>(ctx);
  if (!k || !k->fAuthLock) return;
  IOSimpleLockLock(k->fAuthLock);
  k->fAuthChalGen = gen;
  k->fAuthChalStatus = status;
  if (status == 0 && hostChallenge) memcpy(k->fAuthChalBytes, hostChallenge, 16);
  else memset(k->fAuthChalBytes, 0, 16);
  k->fAuthChalPending = true;
  IOSimpleLockUnlock(k->fAuthLock);
  k->kickServe();
}

void PianoKeyboard::authTokenCallback(void *ctx, uint32_t gen, int status, const uint8_t token[16])
{
  PianoKeyboard *k = static_cast<PianoKeyboard *>(ctx);
  if (!k || !k->fAuthLock) return;
  IOSimpleLockLock(k->fAuthLock);
  k->fAuthPendingGen = gen;
  k->fAuthPendingStatus = status;
  if (status == 0 && token) memcpy(k->fAuthPendingToken, token, 16);
  else memset(k->fAuthPendingToken, 0, 16);
  k->fAuthPending = true;
  IOSimpleLockUnlock(k->fAuthLock);
  k->kickServe();
}

void PianoKeyboard::clearAuthPending()
{
  if (!fAuthLock) return;
  IOSimpleLockLock(fAuthLock);
  fAuthPending = false;
  fAuthPendingGen = 0;
  fAuthPendingStatus = 0;
  memset(fAuthPendingToken, 0, sizeof fAuthPendingToken);
  fAuthChalPending = false;
  fAuthChalGen = 0;
  fAuthChalStatus = 0;
  memset(fAuthChalBytes, 0, sizeof fAuthChalBytes);
  IOSimpleLockUnlock(fAuthLock);
}

void PianoKeyboard::drainAuthMailbox(uint64_t now)
{
  if (!fAuthLock) return;
  bool haveChal = false, have = false;
  uint32_t chalGen = 0, gen = 0;
  int chalStatus = 0, status = 0;
  uint8_t chalBytes[16]{}, tok[16]{};
  IOSimpleLockLock(fAuthLock);
  if (fAuthChalPending) {
    haveChal = true;
    chalGen = fAuthChalGen;
    chalStatus = fAuthChalStatus;
    memcpy(chalBytes, fAuthChalBytes, 16);
    memset(fAuthChalBytes, 0, sizeof fAuthChalBytes);
    fAuthChalPending = false;
  }
  if (fAuthPending) {
    have = true;
    gen = fAuthPendingGen;
    status = fAuthPendingStatus;
    memcpy(tok, fAuthPendingToken, 16);
    memset(fAuthPendingToken, 0, sizeof fAuthPendingToken);
    fAuthPending = false;
  }
  IOSimpleLockUnlock(fAuthLock);

  if (haveChal) {
    uint8_t wire[kCommandWire];
    const bool offlineFallback = piano_devauth_offline_ready();
    const MiAuthAction act = fMiAuth.onChallenge(chalGen, chalStatus, chalBytes, wire, now, offlineFallback);
    memset(chalBytes, 0, sizeof chalBytes);
    if (act == MiAuthAction::sendS3t1) {
      if (!fAttached || !fCover.running()) {
        fMiAuth.reset();
        memset(wire, 0, sizeof wire);
      } else {
        const I2c rc = fBus.write(kAddress, wire, kCommandWire);
        memset(wire, 0, sizeof wire);
        ++fCommands;
        if (rc != I2c::ok) ++fCommandErrors;
        setProperty("piano-keyboard-auth-state", fMiAuth.onlineMode ? "online-s3t1" : "offline-s3t1");
        published("piano-keyboard-auth-state");
        note("auth: sent auth s3t1 (%s, gen=%u): %s",
             fMiAuth.onlineMode ? "online V2 key meta 40 00 00 02" : "offline fallback 00 00 00 02",
             chalGen, i2cName(rc));
      }
    } else if (chalStatus != 0) {
      setProperty("piano-keyboard-auth-state", "failed");
      published("piano-keyboard-auth-state");
      note("auth: QTEE devauth prepare-online failed (gen=%u, status=%d, fails=%u, emptyConsec=%u)",
           chalGen, chalStatus, fMiAuth.failed, fMiAuth.consecutiveEmpty);
    }
  }
  if (!have) return;

  const bool wasOnline = fMiAuth.onlineMode;
  const MiAuthAction act = fMiAuth.onToken(gen, status, tok, now);
  memset(tok, 0, sizeof tok);
  if (act == MiAuthAction::sendToken) {
    if (!fAttached || !fCover.running()) {
      fMiAuth.reset();
      return;
    }
    uint8_t wire[kCommandWire];
    fMiAuth.sentToken(wire, now);
    const I2c rc = fBus.write(kAddress, wire, kCommandWire);
    memset(wire, 0, sizeof wire);
    IODelay(2000);
    ++fCommands;
    if (rc != I2c::ok) ++fCommandErrors;
    setProperty("piano-keyboard-auth-state", rc == I2c::ok ? "done" : "failed");
    published("piano-keyboard-auth-state");
    note("auth: sent 0x33 s5t1 %s token: %s (gen=%u, done=%u)",
         wasOnline ? "online-v2" : "offline", i2cName(rc), gen, fMiAuth.completed);
  } else if (status != 0) {
    setProperty("piano-keyboard-auth-state", "failed");
    published("piano-keyboard-auth-state");
    note("auth: QTEE devauth token failed (gen=%u, status=%d, fails=%u, emptyConsec=%u)",
         gen, status, fMiAuth.failed, fMiAuth.consecutiveEmpty);
  }
}

// piano-keyboard-auth=1: complete Nanosic WN8030 MiAuth (Online V2: 0x31 -> 0x2000/0x2007/0x2008 -> 0x32 -> 0x200a/0x2010 -> 0x33 s5t1).
void PianoKeyboard::authAnswer(const Report &r)
{
  uint8_t wire[kCommandWire];
  const uint64_t now = nowMs();
  const bool ready = piano_devauth_ready();
  const bool onlineReady = piano_devauth_online_ready();
  const bool offlineReady = piano_devauth_offline_ready();
  const MiAuthAction act = fMiAuth.onReport(r, wire, now, ready, onlineReady, offlineReady);
  if (act == MiAuthAction::nothing) {
    const AuthStep s = authReply(r, wire);
    if (s == AuthStep::tooShort) note("auth: kind %#04x in a %u-byte report: too short to answer", r.bytes[4], r.length);
    else if (s == AuthStep::init) {
      if (fMiAuth.verified)
        note("auth: extra 0x24 request while verified (ignored, tag=%#x)", fMiAuth.lastReqTag);
      else if (fMiAuth.consecutiveEmpty >= 2u)
        note("auth: 0x24 request strike=%u tag=%#x (devauth unprovisioned; waiting for cycle)", fMiAuth.unverifiedRequests, fMiAuth.lastReqTag);
      else if (!ready)
        note("auth: cover asked before QTEE devauth ready (deferred, strike=%u)", fMiAuth.unverifiedRequests);
      else if (!onlineReady && !offlineReady)
        note("auth: cover asked with neither Online V2 nor Offline key ready (deferred, strike=%u)", fMiAuth.unverifiedRequests);
    } else if (s == AuthStep::s3t1) {
      note("auth: cover 0x31 unusable or unprovisioned (onlineReady=%u offlineReady=%u fails=%u)",
           unsigned(onlineReady), unsigned(offlineReady), fMiAuth.failed);
      setProperty("piano-keyboard-auth-state", "failed");
      published("piano-keyboard-auth-state");
    }
    return;
  }
  if (act == MiAuthAction::sendInit || act == MiAuthAction::sendS3t1) {
    const char *what = act == MiAuthAction::sendInit ? "auth init (MIAUTH)" : "auth s3t1 (offline: key meta 00 00 00 02, host challenge)";
    char line[60];
    const I2c rc = fBus.write(kAddress, wire, kCommandWire);
    ++fCommands;
    if (rc != I2c::ok) ++fCommandErrors;
    note("auth: sent %s: %s (%s)", what, i2cName(rc), hex(wire + 1, 12, line, sizeof line));
    if (act == MiAuthAction::sendInit) setProperty("piano-keyboard-auth-state", "pending");
    return;
  }
  if (act == MiAuthAction::askChallenge) {
    note("auth: cover 0x31 received (keyMeta1=%02x%02x%02x%02x keyMeta2=%02x%02x%02x%02x); requesting Online V2 host challenge (gen=%u)",
         fMiAuth.keyMeta1[0], fMiAuth.keyMeta1[1], fMiAuth.keyMeta1[2], fMiAuth.keyMeta1[3],
         fMiAuth.keyMeta2[0], fMiAuth.keyMeta2[1], fMiAuth.keyMeta2[2], fMiAuth.keyMeta2[3],
         fMiAuth.gen);
    setProperty("piano-keyboard-auth-state", "online-chal");
    if (!piano_devauth_submit_prepare_online(fMiAuth.gen, fMiAuth.uid, authChallengeCallback, this)) {
      fMiAuth.onChallenge(fMiAuth.gen, -ENXIO, nullptr, wire, now, false);
      setProperty("piano-keyboard-auth-state", "failed");
      note("auth: piano_devauth_submit_prepare_online refused (not ready)");
    }
    return;
  }
  if (act == MiAuthAction::askToken) {
    const bool submitted = fMiAuth.onlineMode
      ? piano_devauth_submit_online(fMiAuth.gen, fMiAuth.uid, fMiAuth.hostChallenge,
                                    fMiAuth.kbdToken, fMiAuth.challenge, authTokenCallback, this)
      : piano_devauth_submit(fMiAuth.gen, fMiAuth.uid, fMiAuth.challenge, authTokenCallback, this);
    note("auth: cover challenge received; requesting %s token from QTEE devauth (gen=%u)",
         fMiAuth.onlineMode ? "Online V2 0x200a+0x2010" : "0x2020", fMiAuth.gen);
    if (!submitted) {
      fMiAuth.onToken(fMiAuth.gen, -ENXIO, nullptr, now);
      setProperty("piano-keyboard-auth-state", "failed");
      note("auth: QTEE devauth token submit refused (not ready)");
    }
  }
}

// A change of a property other drivers watch: the counter, and a property-change message to the service's interested clients.
void PianoKeyboard::published(const char *what)
{
  ++fStateChanges;
  setProperty("piano-keyboard-changes", uint64_t(fStateChanges), 32);
  messageClients(kIOMessageServicePropertyChange, const_cast<char *>(what));
}

// A backlight value from Backlight (-1: nothing to send).
void PianoKeyboard::backlight(int value, const char *why)
{
  if (value < 0 || !fAttached || !fCover.running()) return;   // blanked: the unblank sends the level
  sendCommand(kCmdBacklight, uint8_t(value), why);
}

void PianoKeyboard::coverAttached(bool on, const char *why)
{
  if (fGate.attach(on)) releaseAll();
  if (on == fAttached) return;
  fAttached = on;
  note("cover %s (%s)", on ? "ATTACHED" : "detached", why);
  setProperty("piano-keyboard-attached", uint64_t(on ? 1 : 0), 32);
  published("piano-keyboard-attached");
  if (!on) {
    fAuthRefresh.abort();
    resetClickpad("cover detached");
    fBacklight.detach();
    fMiAuth.resetForDetach();
    clearAuthPending();
    if (gArgs.auth) setProperty("piano-keyboard-auth-state", "detached");
    return;
  }
  ++fAttaches;
  if (fAttaches == 1) {
    sendCommand(kCmdKeyboardPower, 0, "keyboard power cold-clear");
    IOSleep(350);
  }
  Command list[5];
  const int light = fBacklight.attach(nowMs());
  const unsigned n = attachCommands(fCaps, gArgs.touchpad, light < 0 ? 101u : uint32_t(light), list);
  for (unsigned i = 0; i < n; ++i) sendCommand(list[i].cmd, list[i].value, list[i].what);
  fKeepaliveMs = nowMs() + 12000;
}

bool PianoKeyboard::readFrame()
{
  if (fI2cRecovery.isQuiesced()) return false;
  const uint8_t reg = kRegRuntime;
  ++fReads;
  const uint64_t now = nowMs();
  fLastReadMs = now;
  I2c r = I2c::ok;
  for (unsigned attempt = 0; attempt <= fI2cRecovery.config().maxTransferRetries; ++attempt) {
    if (attempt) {
      fI2cRecovery.noteRetry();
      if (fHalfBit.onRetry()) {
        fBus.setHalfUs(fHalfBit.currentUs());
        setProperty("piano-keyboard-halfbit", uint64_t(fHalfBit.currentUs()), 32);
        note("i2c: adaptive half-bit fallback %u -> %u us after retry", fHalfBit.initialUs(), fHalfBit.currentUs());
      }
      if (r == I2c::busBusy || r == I2c::stretchTimeout) (void)fBus.recover();
      IODelay(200);
    }
    r = fBus.writeRead(kAddress, &reg, 1, fFrame, kFrameBytes);
    if (r == I2c::ok) break;
  }
  if (r != I2c::ok) {
    ++fReadErrors;
    if (++fConsecutiveErrors <= 5 || fReadErrors % 100 == 0) note("frame read %u: %s (%u errors)", fReads, i2cName(r), fReadErrors);
    if (r == I2c::busBusy || r == I2c::stretchTimeout) (void)fBus.recover();
    handleI2cRecovery(now);
    return false;
  }
  fConsecutiveErrors = 0;
  fI2cRecovery.onHealthy(now);
  if (fHalfBit.onHealthy()) {
    fBus.setHalfUs(fHalfBit.currentUs());
    setProperty("piano-keyboard-halfbit", uint64_t(fHalfBit.currentUs()), 32);
    note("i2c: adaptive half-bit recovered -> %u us", fHalfBit.currentUs());
  }
  fQuiesceLogged = false;
  Report reports[24];
  unsigned count = 0;
  const Frame f = unpackFrame(fFrame, reports, 24, &count);
  // Raw bytes may hold keys: at level 2 (the login password) only with piano-keyboard-trace=1. Authentication material (the
  // cover's UID, a challenge) never.
  const bool show = gArgs.level < 2 || gArgs.trace;
  char line[220];
  if (f == Frame::empty) {
    ++fEmpty;
    if (show && gArgs.raw && fEmptyLogged < 3)
      note("empty frame %u (read %u), raw: %s", ++fEmptyLogged, fReads, hex(fFrame, 24, line, sizeof line));
    return false;
  }
  // Every frame that is more than an accelerometer sample, raw (the first 300, then every 50th): what the MCU sends is not all known.
  bool onlyAccel = f == Frame::reports, secret = false;
  for (unsigned i = 0; i < count; ++i) {
    int attached = -1;
    onlyAccel = onlyAccel && vendorKind(reports[i], &attached) == Vendor::accel;
    secret = secret || authPayload(reports[i]);
  }
  if (show && gArgs.raw && !onlyAccel && (++fRawLogged <= 300 || fRawLogged % 50 == 0)) {
    if (secret) note("frame %u (read %u, %u reports): authentication material, raw not logged", fFrames + 1, fReads, count);
    else note("frame %u (read %u, %u reports), raw: %s", fFrames + 1, fReads, count, hex(fFrame, kFrameBytes, line, sizeof line));
  }
  const bool sumOk = frameSumOk(fFrame);
  if (!sumOk && (++fSumBad <= 5 || fSumBad % 100 == 0))
    note("frame %u: trailer checksum %#04x, the bytes sum to %#04x (%u mismatches; dropping touchpad)", fReads, fFrame[kFrameBytes - 1],
         sum8(fFrame + 2, kFrameBytes - 3), fSumBad);
  if (f != Frame::reports) {
    if (++fBadFrames <= 20 || fBadFrames % 100 == 0)
      note("frame %u: %s (%u reports before it): %s", fReads, frameName(f), count, hex(fFrame, show && !secret ? 24 : 3, line, sizeof line));
  }
  ++fFrames;
  pianokeyboard::mt2::TpFrame mtBatch[24] = {};
  unsigned mtBatchCount = 0;
  const uint64_t frameUs = nowUs();
  for (unsigned i = 0; i < count; ++i) {
    if (!sumOk && reports[i].id == kIdTouchpad) continue;
    if (gArgs.mt2 && reports[i].id == kIdTouchpad) {
      processTouchpadMt2(reports[i], frameUs, mtBatch, mtBatchCount, 24);
      continue;
    }
    dispatch(reports[i]);
  }
  if (mtBatchCount) deliverMt2Batch(mtBatch, mtBatchCount, frameUs);
  return f == Frame::reports;
}

// "mods 02 keys 04 05" of a 9-byte keyboard report (hex).
static const char *keyList(const uint8_t *k, char *out, size_t size)
{
  size_t used = size_t(snprintf(out, size, "mods %02x keys", k[1]));
  bool any = false;
  for (unsigned i = 3; i < kKeyboardBytes && used + 4 < size; ++i)
    if (k[i]) {
      used += size_t(snprintf(out + used, size - used, " %02x", k[i]));
      any = true;
    }
  if (!any && used + 6 < size) snprintf(out + used, size - used, " none");
  return out;
}

void PianoKeyboard::processTouchpadMt2(const Report &r, uint64_t frameUs, pianokeyboard::mt2::TpFrame *batch, unsigned &batchCount, unsigned cap)
{
  char line[220];
  const bool show = gArgs.level < 2 || gArgs.trace;
  ++fTouch;
  if (!fGate.pass()) return;
  if (!fTouchSeen) note("touchpad detected (first report 0x19): a cover with a touchpad");
  fTouchSeen = true;
  if (show && (fTouch <= 120 || fTouch % 25 == 0)) note("touch %u: %s", fTouch, hex(r.bytes, r.length, line, sizeof line));
  const uint64_t now = nowMs();
  fLastInputMs = now;
  backlight(fBacklight.input(now), "backlight (a touch after idle)");
  syncMt2Mode();
  const uint32_t rawLen = r.length <= kTouchpadBytes ? r.length : kTouchpadBytes;
  memcpy(fMtLastRaw, r.bytes, rawLen);
  fMtLastRawLen = rawLen;
  if (!mt2Enabled() || !fHid[1]) {
    fMtAssembler.reset();
    if (fTouch <= 5 || now >= fMtTelemetryNextMs) {
      fMtTelemetryNextMs = now + 500;
      publishMt2Telemetry();
    }
    return;
  }
  pianokeyboard::mt2::TpFrame frame{};
  if (!fMtAssembler.feed(r.bytes, frameUs, frame)) {
    if (fTouch <= 5 || now >= fMtTelemetryNextMs) {
      fMtTelemetryNextMs = now + 500;
      publishMt2Telemetry();
    }
    return;
  }
  if (frame.count) {
    ++fMtContactFrames;
    const auto &c0 = frame.c[0];
    snprintf(fMtLastXy, sizeof fMtLastXy, "n=%u btn=%u id=%u x=%d y=%d",
             frame.count, frame.buttons, c0.id, c0.x, c0.y);
  }
  if (batch && batchCount < cap) batch[batchCount++] = frame;
}

void PianoKeyboard::dispatch(const Report &r)
{
  char line[220], decoded[80];
  const bool show = gArgs.level < 2 || gArgs.trace;
  switch (r.id) {
  case kIdKeyboard: {
    ++fKeys;
    if (!fGate.pass()) return;   // the cover closed (piano-keyboard-lid-drop=1)
    uint8_t out[kKeyboardBytes];
    const uint64_t now = nowMs();
    fLastInputMs = now;
    const bool rollover = fKeyFilter.filter(r.bytes, out);
    if (!rollover) {
      if (Keys::newKey(fLastKeys, r.bytes)) fPointer.keyTyped(now);   // the typing guard
      if (pianobacklight::keysEnabled()) pianobacklight::step(fBrightness.keyboard(r.bytes), "the cover");   // raw usages
      memcpy(fLastKeys, r.bytes, kKeyboardBytes);
    }
    backlight(fBacklight.input(now), "backlight (a key after idle)");
    const bool changed = memcmp(out, r.bytes, kKeyboardBytes) != 0;
    const IOReturn rc = send(Kind::keyboard, out, kKeyboardBytes);
    if (show)
      note("key %u: %s -> %s%s%s", fKeys, hex(r.bytes, r.length, line, sizeof line), keyList(out, decoded, sizeof decoded),
           rollover ? " (rollover: the previous keys kept)" : changed ? " (Fn row)" : "", fHid[0] ? (rc ? " (macOS refused)" : "") : "");
    else if (fKeys <= 3 || fKeys % 100 == 0)
      note("key report %u to macOS: %s (contents not logged at level 2)", fKeys, rc ? "handleReport FAILED" : "handleReport ok");
    return;
  }
  case kIdConsumer: {
    ++fConsumer;
    if (!fGate.pass()) return;
    const uint64_t now = nowMs();
    fLastInputMs = now;
    const IOReturn rc = send(Kind::keyboard, r.bytes, kConsumerBytes);
    backlight(fBacklight.consumer(le16(r.bytes + 1), now), "backlight (keyboard-brightness key)");
    if (pianobacklight::keysEnabled()) pianobacklight::step(fBrightness.consumer(le16(r.bytes + 1)), "the cover");
    if (show || fConsumer <= 20)
      note("consumer %u: %s (usage %#x)%s", fConsumer, hex(r.bytes, r.length, line, sizeof line), le16(r.bytes + 1),
           fHid[0] ? (rc ? ", macOS refused" : ", to macOS") : "");
    return;
  }
  case kIdTouchpad: {
    ++fTouch;
    if (!fGate.pass()) return;
    if (!fTouchSeen) note("touchpad detected (first report 0x19): a cover with a touchpad");
    fTouchSeen = true;
    if (show && (fTouch <= 120 || fTouch % 25 == 0)) note("touch %u: %s", fTouch, hex(r.bytes, r.length, line, sizeof line));
    const uint64_t now = nowMs();
    fLastInputMs = now;
    backlight(fBacklight.input(now), "backlight (a touch after idle)");
    uint8_t out[2][kPointerBytes];
    const unsigned n = fPointer.touch(r.bytes, now, out);
    for (unsigned i = 0; i < n; ++i) {
      const IOReturn rc = send(Kind::touchpad, out[i], kPointerBytes);
      if (fHid[1] && ++fPointerSent <= 3) note("pointer report %u to macOS: %s", fPointerSent, rc ? "handleReport FAILED" : "handleReport ok");
    }
    // A three-finger swipe (piano-keyboard-gestures=1): Control + the arrow through the keyboard device.
    const Swipe swipe = fPointer.takeSwipe();
    if (swipe != Swipe::none) {
      uint8_t keys[4][kKeyboardBytes];
      const unsigned k = fKeyFilter.shortcut(swipeUsage(swipe), keys);
      IOReturn rc = kIOReturnSuccess;
      for (unsigned i = 0; i < k; ++i) {
        const IOReturn one = send(Kind::keyboard, keys[i], kKeyboardBytes);
        if (one != kIOReturnSuccess) rc = one;
      }
      if (++fSwipesSent <= 50 || fSwipesSent % 20 == 0)
        note("gesture %u: three-finger swipe %s: %s", fSwipesSent, swipeName(swipe), fHid[0] ? (rc ? "handleReport FAILED" : "sent") : "level 1: not sent");
    }
    Gesture g;
    if (fPointer.takeGesture(&g) && (fPointer.gestures() <= 100 || fPointer.gestures() % 20 == 0))
      note("touch gesture %u: %u finger%s, %u ms, (%d,%d) -> (%d,%d), travel %u, %u moves, %u scrolls%s%s%s%s%s%s%s",
           fPointer.gestures(), g.most, g.most == 1 ? "" : "s", g.ms, g.x0, g.y0, g.x1, g.y1, g.travel, g.moves, g.scrolls,
           !g.pressed ? "" : g.pressButton == 2 ? ", pressed (right)" : ", pressed (left)",
           g.tap == 1 ? ", TAP (left click)" : g.tap == 2 ? ", TAP (right click)" : g.tap == 4 ? ", TAP (middle click)" : "",
           g.vetoed ? ", tap dropped (a finger on the screen)" : "", g.rested ? ", a resting thumb left out" : "",
           g.typing ? ", ignored (typing)" : "", g.swipe != Swipe::none ? ", three-finger swipe " : "",
           g.swipe != Swipe::none ? swipeName(g.swipe) : "");
    return;
  }
  case kIdMouse: {
    ++fMouse;
    if (!fGate.pass()) return;
    fLastInputMs = nowMs();
    if (show && (fMouse <= 40 || fMouse % 50 == 0)) note("mouse %u: %s", fMouse, hex(r.bytes, r.length, line, sizeof line));
    if (gArgs.mt2 || !gArgs.mouse || fTouchSeen) return;
    uint8_t out[kPointerBytes];
    Pointer::mouse(r.bytes, out);
    send(Kind::touchpad, out, kPointerBytes);
    return;
  }
  default: break;
  }
  int attached = -1;
  const Vendor v = vendorKind(r, &attached);
  ++fVendor;
  if (v == Vendor::attach) {
    const bool connected = connectedBit(r.bytes[9]);
    if (fAuthRefresh.onAttachReport(connected)) {
      note("auth refresh cycle %u: MCU a2 connected=%u%s (%s)",
           fAuthRefresh.cycles, connected ? 1u : 0u,
           fAuthRefresh.phase == 0 ? " (cycle complete)" : " (in refresh window)",
           hex(r.bytes, r.length < 16 ? r.length : 16, line, sizeof line));
      return;
    }
    note("attach message: MCU connected byte %#04x (connected bit %u; SW_TABLET_MODE %u; bit 1 %u)%s: %s", r.bytes[9], connected ? 1 : 0,
         tabletMode(r.bytes[9]) ? 1 : 0, (r.bytes[9] >> 1) & 1, fAttached == connected ? ", state unchanged" : "",
         hex(r.bytes, r.length < 16 ? r.length : 16, line, sizeof line));
    coverAttached(connected, "MCU connected bit (a2)");
  } else if (v == Vendor::accel) {
    if (++fAccel <= 3 || fAccel % 500 == 0) note("accelerometer %u: %s", fAccel, hex(r.bytes, r.length < 16 ? r.length : 16, line, sizeof line));
  } else if (v == Vendor::authRequest || v == Vendor::authInit || v == Vendor::authChallenge) {
    // A request's bytes are logged; an init reply's or a challenge's only up to the payload (the UID / challenge is not).
    if (++fAuth <= 20 || gArgs.auth)
      note("%s (%s): %s%s", vendorName(v), gArgs.auth ? "QTEE MiAuth active" : "unanswered: piano-keyboard-auth=0",
           hex(r.bytes, v == Vendor::authRequest ? 12 : 8, line, sizeof line), v == Vendor::authRequest ? "" : " ... (not logged)");
    if (v == Vendor::authRequest) {
      fAuthRefresh.noteAuthRequestTag(authRequestTag(r));
      if (!gArgs.auth) fMiAuth.noteAuthRequest(r, nowMs());
    }
    if (gArgs.auth) authAnswer(r);
  } else if (v == Vendor::authResult) {
    const int code = authResultCode(r);
    const bool ok = fMiAuth.onAuthResult(code, nowMs());
    if (gArgs.auth) {
      setProperty("piano-keyboard-auth-state", ok ? "verified" : "rejected");
      published("piano-keyboard-auth-state");
    }
    note("auth: cover %s 0x33 s5t1 token (0x22=%d, strikes=%u, raw=%s)",
         ok ? "ACCEPTED" : (code == 0 ? "REJECTED" : "REPORTED"),
         code, fMiAuth.unverifiedRequests, hex(r.bytes, r.length < 16 ? r.length : 16, line, sizeof line));
  } else if (v == Vendor::ack) {
    if (++fAcks <= 12 || fAcks % 100 == 0) note("command ack %u: command %#04x status %u", fAcks, r.bytes[6], r.bytes[7]);
  } else if (v == Vendor::state) {
    if (++fStates <= 12 || fStates % 100 == 0) note("command state %u: command %#04x = %02x", fStates, r.bytes[4], r.bytes[6]);
  } else if (fVendor <= 30) {
    note("vendor %#04x (%s): %s", r.id, vendorName(v), hex(r.bytes, r.length < 24 ? r.length : 24, line, sizeof line));
  }
}

// The serving loop's one wait, then whether gpio97's rising edge was latched meanwhile (the latch is cleared here). Polled: sleep
// ms (TLMM keeps an edge that comes during the sleep, so a sleep only delays the frame). With the interrupt live (docs/power-irq.md
// §6): arm, wait for the handler (it masks the pin again) or the timeout, mask; an LED request also ends the wait (ledRequest). A
// wait that timed out with the edge latched is a miss: three in a row and the loop polls from then on, as it does when the summary
// line goes away (its storm guard).
bool PianoKeyboard::waitForEdge(uint32_t ms)
{
  bool woke = false;
  if (fIrqLive && fPin.live() && ms) {
    const uint32_t seen = fPin.gen();
    fPin.arm();
    woke = fPin.wait(seen, ms);
    fPin.mask();   // the handler masked it already when it fired; after a timeout or a kick it is still armed
    if (!woke && fPin.gen() != seen) woke = true;   // the edge came between the timeout and the mask
  } else if (ms) {
    IOSleep(ms);
  }
  const bool kicked = __atomic_exchange_n(&fKickPending, 0u, __ATOMIC_ACQ_REL);
  const bool edge = rd32(pinVa(kIrq) + kIntrStatus) & 1;
  if (edge) wr32(pinVa(kIrq) + kIntrStatus, 0);
  if (fIrqLive && ms) {
    switch (waitEnd(woke, edge, kicked)) {
    case WaitEnd::irq:
      ++fIrqWakes;
      fMiss.delivered();
      break;
    case WaitEnd::kick: ++fKickWakes; break;
    case WaitEnd::miss:
      if (fMiss.miss()) {
        fIrqLive = false;
        note("serving: gpio97 latched but no interrupt in %u waits in a row: polled from now on", fMiss.limit);
      }
      break;
    case WaitEnd::timeout: break;
    }
    if (fIrqLive && !fPin.live()) {
      fIrqLive = false;
      note("serving: the TLMM summary line went away (state %u): polled from now on", fPin.s ? fPin.s->state : 0u);
    }
  }
  return edge;
}

void PianoKeyboard::serve()
{
  {
    thread_precedence_policy_data_t policy = { integer_t(4) };
    const kern_return_t kr = thread_policy_set(current_thread(), THREAD_PRECEDENCE_POLICY,
                                               reinterpret_cast<thread_policy_t>(&policy),
                                               THREAD_PRECEDENCE_POLICY_COUNT);
    fServePrioElevated = (kr == KERN_SUCCESS);
    note("serving: thread precedence +4 -> %s (%#x)", fServePrioElevated ? "ok" : "kept-default", unsigned(kr));
  }
  fStartMs = nowMs();
  fLastReadMs = fStartMs;
  uint64_t nextDescribe = 15000;
  note("serving: %s", gArgs.level >= 2 ? "reports go to macOS" : "reports are logged only (piano-keyboard=2 gives them to macOS)");
  lidNotify(!fHall);
  if (fGate.hall(fHall)) note("hall: the cover is closed at start: key and touchpad input dropped until it opens (piano-keyboard-lid-drop=1)");
  __atomic_store_n(&fServing, true, __ATOMIC_RELEASE);
  bool edge = waitForEdge(0);
  for (;;) {
    if (__atomic_load_n(&fSleepWanted, __ATOMIC_ACQUIRE)) {   // a system sleep: parked until the wake
      sleepPark();
      edge = false;
    }
    const uint64_t now = nowMs();
    if (fCover.enabled()) {   // piano-keyboard-blank=1: the display's power, on its message or every 2 s
      if (__atomic_exchange_n(&fDisplayChanged, 0u, __ATOMIC_ACQ_REL) || now >= fDisplayReadMs) readDisplay(now);
      applyCover(fCover.tick(now), "the display stayed off after the early wake");
    }
    if (edge) {
      if (!fEdgeSeen) note("first gpio97 edge after %llu ms", (unsigned long long)(now - fStartMs));
      fEdgeSeen = true;
      ++fEdges;
      fPoll.activity(now);
    }
    const PollMode before = fPoll.mode(now, fAttached, fHall == 0 || !fCover.running());
    // A frame per edge; after a frame with reports one more read (edges coalesce while a read runs). Until an edge is seen every
    // 100 ms, then every 1 / 5 / 10 s (active / idle / slow) a read anyway (an edge lost before arming leaves the MCU waiting).
    // gpio97 seen low at the last wakeup and high now without a latched edge is a missed edge: a frame is waiting.
    ++fPolls;
    const bool high = level(kIrq);
    if (high) ++fIrqHigh;
    const bool levelDue = !edge && !fReadAgain && high && fIrqWasLow;
    fIrqWasLow = !high;
    if (levelDue) ++fLevelReads;
    const bool due = edge || levelDue || fReadAgain || now - fLastReadMs >= (fEdgeSeen ? fPoll.readEveryMs(before) : 100u);
    unsigned burst = 0;
    if (due && !fCover.running()) {   // blanked: the MCU sleeps, nothing is read (an edge is dropped)
      fReadAgain = false;
      fLastReadMs = now;
    } else if (due) {
      fReadAgain = false;
      bool gotReport = false;
      while (readFrame()) {
        gotReport = true;
        const bool more = (rd32(pinVa(kIrq) + kIntrStatus) & 1) != 0;
        if (more) wr32(pinVa(kIrq) + kIntrStatus, 0);
        // gpio97 rests HIGH at idle and pulses LOW-then-HIGH per frame; pass !level(kIrq) (active-low).
        if (!pianokeyboard::mt2::shouldContinueBurst(true, !level(kIrq), more, gArgs.mt2 && fMtAssembler.expectingTail())) break;
        const unsigned limit = (gArgs.mt2 && fMtAssembler.expectingTail()) ? 3u : 2u;
        if (++burst >= limit) {
          fReadAgain = true;
          break;
        }
      }
      if (gotReport) fPoll.activity(now);   // reports came
    }
    if (fCover.running()) tickMt2();
    const uint64_t loopNow = nowMs();
    if (gArgs.auth && fAttached && fCover.running() && fAuthRefresh.phase == 0) {
      drainAuthMailbox(loopNow);
      fMiAuth.tick(loopNow);
    }
    if (!fCover.running() || !fAttached) {
      if (fAuthRefresh.phase != 0) {
        fAuthRefresh.abort();
        note("auth refresh cycle %u aborted (%s)", fAuthRefresh.cycles, !fAttached ? "detached" : "blanked");
      }
    } else if (fAuthRefresh.shouldPowerOn(loopNow)) {
      fAuthRefresh.markPoweredOn(loopNow);
      fMiAuth.resetAfterCycle();
      clearAuthPending();
      fBacklight.detach();
      const int light = fBacklight.attach(loopNow);
      Command list[5];
      const unsigned n = attachCommands(fCaps, gArgs.touchpad, light < 0 ? 101u : uint32_t(light), list);
      for (unsigned i = 0; i < n; ++i) sendCommand(list[i].cmd, list[i].value, list[i].what);
      fKeepaliveMs = loopNow + 12000;
      setProperty("piano-keyboard-auth-cycles", uint64_t(fAuthRefresh.cycles), 32);
      published("piano-keyboard-auth-cycles");
      note("auth refresh cycle %u: power ON (0x25=1), settling (%u ms)", fAuthRefresh.cycles, fAuthRefresh.settleMs);
    } else if (fAuthRefresh.shouldFinishSettle(loopNow)) {
      fAuthRefresh.finishSettle();
      note("auth refresh cycle %u: settle window complete", fAuthRefresh.cycles);
    } else if (fAuthRefresh.shouldStart(gArgs.authCycle != 0, fAttached, fCover.running(), fMiAuth, loopNow, fLastInputMs)) {
      releaseAll();
      fMiAuth.reset();
      clearAuthPending();
      fAuthRefresh.start(loopNow);
      sendCommand(kCmdKeyboardPower, 0, "auth refresh cycle off");
      setProperty("piano-keyboard-auth-cycles", uint64_t(fAuthRefresh.cycles), 32);
      published("piano-keyboard-auth-cycles");
      note("auth refresh cycle %u: power OFF (0x25=0 for %u ms, strikes=%u, gpio3 HIGH, HID kept)",
           fAuthRefresh.cycles, fAuthRefresh.currentOffMs(), fMiAuth.unverifiedRequests);
    }
    const bool status = level(kStatus);   // read only: the MCU's status / wake request line (no wake is armed)
    if (status != fStatusLevel) {
      fStatusLevel = status;
      if (++fStatusChanges <= 50 || fStatusChanges % 100 == 0)
        note("status gpio95 now %u (change %u, %s)", status, fStatusChanges, fAttached ? "attached" : "no cover");
      setProperty("piano-keyboard-status", uint64_t(status), 32);
      published("piano-keyboard-status");
      if (status && !fCover.running()) {   // the MCU's wake request while blanked: wake it early if the display may wake now
        bool latch = false, wake = false;
        const bool answered = policyAnswer(&latch, &wake);
        const bool allowed = wakeNow(answered, wake, fHall, fAttached);
        if (fCover.earlyWakes() < 50 || !allowed) note("status gpio95 rising while blanked: %s (%s)", allowed ? "the MCU wakes" : "the MCU stays asleep",
                                                       answered ? "PianoPolicy's answer" : "own rule: cover open and attached");
        applyCover(fCover.wakeRequest(allowed, nowMs()), "gpio95 rising, the display may wake");
      }
    }
    const uint32_t requests = __atomic_load_n(&fLedRequests, __ATOMIC_ACQUIRE);
    if (requests != fLedSeen) {
      fLedSeen = requests;
      const uint32_t leds = __atomic_load_n(&fLedWanted, __ATOMIC_ACQUIRE);
      const bool caps = leds & kLedCapsLock;
      if (requests <= 20 || requests % 50 == 0)
        note("LED request %u from macOS: %#04x (Caps Lock %s)%s", requests, leds, caps ? "on" : "off",
             caps == fCaps ? ", no change" : fAttached && fCover.running() ? "" : ", sent when the cover runs again");
      if (caps != fCaps) {
        fCaps = caps;
        if (fAttached && fCover.running()) sendCommand(kCmdIndicator, caps ? kLedCapsOn : kLedCapsOff, "caps lock LED");   // else at the unblank
      }
    }
    if (fAttached && fCover.running() && fAuthRefresh.phase == 0 && now >= fKeepaliveMs) {
      sendCommand(kCmdKeyboardPower, 1, "keyboard power (every 12 s)");
      fKeepaliveMs = now + 12000;
    }
    backlight(fBacklight.tick(nowMs()), "backlight (idle: off)");
    pollHall(nowMs());
    const uint64_t elapsed = now - fStartMs;
    if (elapsed >= nextDescribe) {
      describe(elapsed / 1000);
      nextDescribe = nextDescribe < 60000 ? nextDescribe + 15000 : nextDescribe < 120000 ? nextDescribe + 30000 : nextDescribe + 300000;
    }
    // How long to sleep: no sleep while a burst goes on; 1 s after 50 read errors in a row; else the poll plan's period.
    const PollMode mode = fPoll.mode(nowMs(), fAttached, fHall == 0 || !fCover.running());
    fPoll.wake(now, mode);
    PollPlan::Minute minute;
    if (fPoll.takeMinute(&minute) && (++fWakeLogs <= 5 || fWakeLogs % 10 == 0))
      note("idle: %u wakeups in %u s, irq %u (%u active at %u ms, %u idle at %u ms, %u slow at %u ms%s), now %s; %u reads, %u frames "
           "so far%s", minute.wakes, minute.ms / 1000, fIrqWakes - fIrqWakesAtMinute, minute.inMode[0], fPoll.config().activeMs,
           minute.inMode[1], fPoll.config().idleMs, minute.inMode[2], fPoll.config().slowMs,
           fIrqLive ? "; the interrupt is live: waits up to 500 ms" : "", pollModeName(mode), fReads, fFrames,
           gArgs.irq && !fIrqLive ? "; interrupt off (polled)" : "");
    if (minute.wakes) fIrqWakesAtMinute = fIrqWakes;
    uint32_t waitMs = fPoll.waitMs(mode, fIrqLive && fPin.live(), fReadAgain, fConsecutiveErrors >= 50);
    if (gArgs.mt2 && fCover.running() && fHid[1] && fHid[1]->mt2Active()) {
      if (fMtEncoder.needsTick()) {
        const uint32_t mtWait = fMtEncoder.tickWaitMs(nowUs());
        if (mtWait && mtWait < waitMs) waitMs = mtWait;
      } else if (fMtEncoder.busy() && waitMs > 50u) {
        waitMs = 50u;
      }
    }
    if (gArgs.auth && fAttached && fCover.running() &&
        (fMiAuth.stage == MiAuthStage::waitingChallenge || fMiAuth.stage == MiAuthStage::waitingToken) &&
        waitMs > 10u) {
      waitMs = 10u;
    }
    waitMs = fAuthRefresh.clampWaitMs(nowMs(), waitMs);
    edge = waitForEdge(fHallDebounce.waitMs(nowMs(), waitMs));
  }
}

// An acting PianoPolicy's answer (docs/policy.md 5.4): latch (arm gpio95 for a system sleep) and now (gpio95 may wake the display
// now). False without one (absent, or at level 1: decisions only): then the own rule. Looked up by class every 2 s until found.
bool PianoKeyboard::policyAnswer(bool *latch, bool *now)
{
  const uint64_t t = nowMs();
  if (!fPolicy && t >= fPolicyLookupMs) {
    fPolicyLookupMs = t + 2000;
    OSDictionary *match = IOService::serviceMatching("PianoPolicy");
    fPolicy = match ? IOService::copyMatchingService(match) : nullptr;
    OSSafeReleaseNULL(match);
    if (fPolicy) note("PianoPolicy found: its \"piano-policy-keyboard-wake\" decides gpio95's latch and the early MCU wake when it acts");
  }
  if (!fPolicy) return false;
  OSObject *o = fPolicy->copyProperty("piano-policy");
  OSNumber *level = OSDynamicCast(OSNumber, o);
  const bool acting = level && level->unsigned32BitValue() >= 2;
  OSSafeReleaseNULL(o);
  if (!acting) return false;
  bool l = false, n = false;
  if (fPolicy->callPlatformFunction("piano-policy-keyboard-wake", false, &l, &n, nullptr, nullptr) != kIOReturnSuccess) return false;
  *latch = l;
  *now = n;
  return true;
}

// NativeGopDisplay's message (any context, inside its gated power change): only noted for the serving thread.
IOReturn PianoKeyboard::displayInterest(void *target, void *, UInt32 type, IOService *, void *, vm_size_t)
{
  if (type != kIOMessageServicePropertyChange) return kIOReturnUnsupported;
  PianoKeyboard *k = static_cast<PianoKeyboard *>(target);
  __atomic_store_n(&k->fDisplayChanged, 1u, __ATOMIC_RELEASE);
  k->kickServe();
  return kIOReturnSuccess;
}

// Ends the serving thread's wait early when it waits for gpio97's interrupt (polled waits are at most piano-keyboard-slow-poll).
void PianoKeyboard::kickServe()
{
  if (fIrqLive && fPin.ok) {
    __atomic_store_n(&fKickPending, 1u, __ATOMIC_RELEASE);
    pianoirq::kick(&fPin.s->gen[fPin.slot]);
  }
}

// piano-keyboard-blank=1: NativeGopDisplay's piano-display-power (looked up every 2 s until found, then its message, and a read
// every 2 s as a fallback) to the MCU's power.
void PianoKeyboard::readDisplay(uint64_t now)
{
  fDisplayReadMs = now + 2000;
  if (!fDisplay && now >= fDisplayLookupMs) {
    fDisplayLookupMs = now + 2000;
    OSDictionary *match = IOService::serviceMatching("NativeGopDisplay");
    fDisplay = match ? IOService::copyMatchingService(match) : nullptr;
    OSSafeReleaseNULL(match);
    if (fDisplay) {
      fDisplayInterest = fDisplay->registerInterest(gIOGeneralInterest, &PianoKeyboard::displayInterest, this, nullptr);
      note("found NativeGopDisplay: the MCU's power follows its piano-display-power%s", fDisplayInterest ? " (and its messages)" : "");
    }
  }
  int state = -1;
  if (fDisplay) {
    OSObject *o = fDisplay->copyProperty("piano-display-power");
    if (OSBoolean *b = OSDynamicCast(OSBoolean, o)) state = b->isTrue() ? 1 : 0;
    OSSafeReleaseNULL(o);
  }
  applyCover(fCover.display(state, now), state == 1 ? "display on" : state == 0 ? "display off" : "display not known");
}

void PianoKeyboard::applyCover(CoverPower::Step step, const char *why)
{
  if (CoverPower::releasesInput(step)) releaseAll();
  if (step == CoverPower::Step::blank) blank(why);
  else if (step == CoverPower::Step::unblank) unblank(why);
}

// Ubuntu's panel blank (the stock offsets): keyboard power 0x25 = 0, then the sleep line (gpio3, active low) asserted.
void PianoKeyboard::blank(const char *why)
{
  fAuthRefresh.abort();
  // Powering the cover off resets MCU MiAuth state; clear verified so unblank re-authenticates.
  fMiAuth.resetForDetach();
  clearAuthPending();
  const bool sent = sendCommand(kCmdKeyboardPower, 0, "keyboard power off (blank)");
  drive(kSleep, false);
  note("blank %u (%s): keyboard power 0x25 = 0 %s, sleep line asserted; no keep-alive and no frame read until the unblank",
       fCover.blanks(), why, sent ? "sent" : "NOT acknowledged");
}

// Ubuntu's unblank: the sleep line released, gpio97 high awaited (<= 100 ms, 1 ms polls, 5 ms more if it had to wait), the pending
// frames drained (dispatched as always: a key that woke it reaches macOS), keyboard power 0x25 = 1, then LEDs and the backlight
// as at an attach.
void PianoKeyboard::unblank(const char *why)
{
  fI2cRecovery.onWakeOrCoverEdge(true);
  fQuiesceLogged = false;
  drive(kSleep, true);
  const unsigned waited = ReadyWait::run([] { return level(kIrq); }, [](unsigned ms) { IOSleep(ms); });
  unsigned drained = 0;
  while (drained < 8 && readFrame()) ++drained;
  bool sent = true;
  if (fAttached) {
    fBacklight.detach();
    const int light = fBacklight.attach(nowMs());
    Command list[5];
    const unsigned n = attachCommands(fCaps, gArgs.touchpad, light < 0 ? 101u : uint32_t(light), list);
    for (unsigned i = 0; i < n; ++i) sent = sendCommand(list[i].cmd, list[i].value, list[i].what) && sent;
  } else {
    sent = sendCommand(kCmdKeyboardPower, 1, "keyboard power on (unblank)");
  }
  fKeepaliveMs = nowMs() + 12000;
  fPoll.activity(nowMs());
  note("unblank %u (%s): sleep line released, gpio97 %s, %u frames drained, keyboard power 0x25 = 1 %s%s", fCover.unblanks(), why,
       waited > ReadyWait::kMaxMs ? "NOT high after 100 ms" : waited ? "high after a wait" : "high at once", drained,
       sent ? "sent" : "NOT acknowledged", fAttached ? " (with the LEDs and the backlight)" : "");
}

// docs/power.md 4, on the serving thread (the bus and the pins are its): off's steps, parked until on, on's steps.
void PianoKeyboard::sleepPark()
{
  const uint32_t n = ++fSleeps;
  resetClickpad("system sleep");
  applyCover(fCover.sleep(true, nowMs()), "system sleep");
  if (fIrqLive && fPin.live()) fPin.mask();   // gpio97's enable off (never a wake source)
  bool latch = false, wake = false;
  const bool answered = policyAnswer(&latch, &wake);
  const LatchDecision d = latchDecision(true, answered, latch, fHall, fAttached);
  const uintptr_t status = pinVa(kStatus);
  fStatusCfg = rd32(status + kIntrCfg);
  wr32(status + kIntrCfg, latchCfg(fStatusCfg, d.arm));
  wr32(status + kIntrStatus, 0);
  note("sleep %u: scanning stopped, MCU %s; gpio95 latch %s (%s): INTR_CFG %08x -> %08x", n,
       fCover.running() ? "running (piano-keyboard-blank=0)" : "blanked", d.arm ? "ARMED" : "off", d.why, fStatusCfg,
       rd32(status + kIntrCfg));
  IOLockLock(fSleepLock);
  fParked = true;
  IOLockWakeup(fSleepLock, &fParked, false);
  while (fSleepWanted) IOLockSleep(fSleepLock, &fSleepWanted, THREAD_UNINT);
  fParked = false;
  IOLockUnlock(fSleepLock);
  // the wake: gpio95's latch read and cleared, its configuration as found, the hall and the display read again
  const bool latched = rd32(status + kIntrStatus) & 1;
  wr32(status + kIntrStatus, 0);
  wr32(status + kIntrCfg, fStatusCfg);
  const uint64_t now = nowMs();
  if (fHall >= 0) {
    if (gHallSimLock) {
      IOLockLock(gHallSimLock);
      const bool was = gHallSim.clearAtWake();
      IOLockUnlock(gHallSimLock);
      if (was) note("hall sim: cleared by the wake: the sensor owns the cover again");
    }
    // (the level through the polarity, as pollHall: the raw bit equalled "open" only with piano-keyboard-hall-active-low=1)
    const int level = int(hallOpenFromRaw(rd32(gHall.page.va + kIo) & 1u, gArgs.hallActiveLow));
    fHallDebounce.reset(level);
    fHallNextMs = now + fPoll.config().hallMs;
    if (level != fHall) acceptHall(level, now, " after the wake");
  }
  if (fCover.enabled()) readDisplay(now);
  applyCover(fCover.sleep(false, now), "system wake, the display on or not known");
  fLastReadMs = now;
  fPoll.activity(now);
  note("wake %u: serving again; gpio95 %s while suspended, now %u; cover %s; MCU %s", n, latched ? "rose" : "did not rise",
       level(kStatus), fHall < 0 ? "not read" : fHall ? "open" : "closed", fCover.running() ? "running" : "blanked (the display is off)");
}

// off: the serving thread parks (at most 900 ms away: one wait); before serving (or with the bring-up stopped) nothing of ours is
// powered. on: asynchronous, the thread does the rest.
IOReturn PianoKeyboard::setPowerState(unsigned long state, IOService *)
{
  if (!fSleepLock || !__atomic_load_n(&fServing, __ATOMIC_ACQUIRE)) return pianopower::kAckNow;
  IOLockLock(fSleepLock);
  if (state == pianopower::kOff) {
    if (!fSleepWanted) {
      __atomic_store_n(&fSleepWanted, true, __ATOMIC_RELEASE);
      IOLockUnlock(fSleepLock);
      kickServe();
      IOLockLock(fSleepLock);
      uint64_t deadline = 0;
      clock_interval_to_deadline(900, kMillisecondScale, &deadline);
      while (!fParked && IOLockSleepDeadline(fSleepLock, &fParked, deadline, THREAD_UNINT) != THREAD_TIMED_OUT) {
      }
    }
    const bool parked = fParked;
    IOLockUnlock(fSleepLock);
    if (!parked) note("sleep: the serving thread did not park within 900 ms (it parks at its next pass)");
    return pianopower::kAckNow;
  }
  if (fSleepWanted) {
    __atomic_store_n(&fSleepWanted, false, __ATOMIC_RELEASE);
    IOLockWakeup(fSleepLock, &fSleepWanted, false);
  }
  IOLockUnlock(fSleepLock);
  return pianopower::kAckNow;
}

void PianoKeyboard::describe(uint64_t seconds)
{
  // Two lines: the console cuts a line near 255 characters (attend4's alive line lost its reports-to-macOS field).
  note("alive at %llu s: %s, %u reads (%u frames, %u empty, %u errors, %u bad, %u checksum mismatches), %u edges%s, %u level reads, "
       "irq high in %u of %u polls; irq %u status %u; hall %s; poll %s", seconds, fAttached ? "attached" : "no cover", fReads, fFrames,
       fEmpty, fReadErrors, fBadFrames, fSumBad, fEdges, fEdgeSeen ? "" : " (none yet: polled every 100 ms)", fLevelReads, fIrqHigh,
       fPolls, level(kIrq), level(kStatus), fHall < 0 ? "not read" : fHall ? "open" : "closed",
       pollModeName(fPoll.mode(nowMs(), fAttached, fHall == 0 || !fCover.running())));
  note("alive at %llu s: keys %u (%u rollovers), consumer %u, touch %u (gestures %u, taps %u, vetoed %u, swipes %u/%u), mouse %u, "
       "vendor %u (accel %u, auth %u, acks %u), attaches %u; commands %u (%u failed), reports to macOS %u (%u failed), LED requests %u",
       seconds, fKeys, fKeyFilter.rollovers(), fConsumer, fTouch, fPointer.gestures(), fPointer.taps(),
       fPointer.vetoes(), fPointer.swipes(), fSwipesSent, fMouse, fVendor, fAccel, fAuth, fAcks, fAttaches, fCommands, fCommandErrors,
       fSent, fSendErrors, unsigned(__atomic_load_n(&fLedRequests, __ATOMIC_ACQUIRE)));
  if (fHallEdge)
    note("hall: gpio80 edge-latched polls %u (both edges, GPIO_ACTIVE_LOW; %u accepted level changes)", fHallEdges, fHallChanges);
  if (fI2cRecovery.retries() || fI2cRecovery.softResets() || fI2cRecovery.hardResets() || fI2cRecovery.isQuiesced())
    note("recovery at %llu s: retries=%u soft=%u hard=%u quiesced=%u streak=%u", seconds,
         fI2cRecovery.retries(), fI2cRecovery.softResets(), fI2cRecovery.hardResets(),
         fI2cRecovery.isQuiesced() ? 1u : 0u, fI2cRecovery.streak());
  publishI2cRecoveryTelemetry();
  if (fGate.enabled() || fCover.enabled() || fSleeps)
    note("power at %llu s: input %s (%u reports dropped while closed); MCU %s (%u blanks, %u unblanks, %u early wakes, %u timed out); "
         "%u system sleeps", seconds, fGate.closed() ? "DROPPED (cover closed)" : "passed", fGate.dropped(),
         fCover.running() ? "running" : "blanked", fCover.blanks(), fCover.unblanks(), fCover.earlyWakes(), fCover.earlyTimeouts(), fSleeps);
  if (gArgs.mt2 && fHid[1]) {
    publishMt2Telemetry();
    note("clickpad=%u(clicks=%u,right=%u,ptr=%u,rst=%u)",
         __atomic_load_n(&gClickpadMode, __ATOMIC_ACQUIRE) ? 1u : 0u,
         fClickpad.stats().separatedPresses, fClickpad.stats().rightClicks,
         fClickpad.stats().pointerDispatches, fClickpad.stats().resets);
  }
}
