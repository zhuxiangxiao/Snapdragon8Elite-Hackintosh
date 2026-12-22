// SPDX-License-Identifier: BSD-2-Clause-Patent
// The PianoDpu service's flip interface (B1b, docs/drivers/dpu.md section 4.1), header only: no link dependency. The caller finds the
// service by its class name (IOService::serviceMatching("PianoDpu"), registered only with piano-dpu=2; flips served with piano-dpu=2) and calls
//   service->callPlatformFunction("PianoDpuFlip", false, request, handoff, nullptr, nullptr)
// with a PianoDpuFlipRequest. It returns kIOReturnSuccess when the request was understood; the outcome is request->result:
//   surface != nullptr   scan that IOSurface out directly: its pages are mapped into an IOVA window of the DPU's SMMU bank (once per
//                        surface), the CPU caches over the rows the DPU fetches are cleaned, the pipes that scan the boot framebuffer
//                        are pointed at it with one CTL flush, and the call returns once the hardware latched it (at the next frame,
//                        < 8.4 ms at 120 Hz; at most piano-dpu-latch ms). kPianoDpuFlipShown: on the panel now, the previous surface
//                        free. kPianoDpuFlipPaused asks the caller to keep the frame queued for wake. Other refusals use the boot
//                        framebuffer fallback (the caller copies the frame there and asks for it back with surface = nullptr).
//   surface == nullptr   back to the boot framebuffer (the caller has just copied a frame there): returns once latched, at once when it
//                        is on the panel already. kPianoDpuFlipShown.
// A failure on the hardware side (an SMMU fault, a missed latch, an underrun) puts the boot framebuffer back on the panel and the
// translation back as found, and every later request is refused (kPianoDpuFlipOff): the copy for the rest of the boot.
// Blocking (a latch wait): call it from a thread, never with a command gate or a spinlock held, never from an interrupt.
// NativeGopDisplay calls it from its copy thread, after the GPU's fence wait (native-gop-display-flip=1).
#ifndef PIANO_DPU_FLIP_CLIENT_H
#define PIANO_DPU_FLIP_CLIENT_H
#include <stddef.h>
#include <stdint.h>

#define kPianoDpuServiceClass "PianoDpu"
#define kPianoDpuFlipFunction "PianoDpuFlip"
#define kPianoDpuFlipVersion 4u

// Hardware cursor plane (DMA4 = kPipes[8], DPU 12.0 LM blend stage above VIG0+VIG1).
// Guarded at boot and run time by piano-dpu-hwcursor=1/0 (default 1) and machdep.piano_dpu_hwcursor.
#define kPianoDpuCursorFunction "PianoDpuCursor"
#define kPianoDpuCursorVersion 1u

constexpr uint32_t kPianoDpuCursorMaxDim = 256u;
constexpr uint32_t kPianoDpuCursorFlagDeferFlush = 1u << 0;  // stage for the immediately following PianoDpuFlip CTL_FLUSH

enum PianoDpuCursorResult : uint32_t {
  kPianoDpuCursorShown = 0,       // DMA4 staged/latched (or cleanly parked when visible == 0 / off-panel)
  kPianoDpuCursorOff,             // piano-dpu-hwcursor=0, flip engine not serving, or no cursor stage/arena
  kPianoDpuCursorYielded,         // CursorYieldCoordinator leased/yielding DMA4 to 2-pipe external DP
  kPianoDpuCursorUnsupported,     // glyph > 256x256, invalid stride/pixels, or no surface flipped on DPU
  kPianoDpuCursorPaused,          // panel asleep
  kPianoDpuCursorFault,           // missed latch, SMMU fault, or underrun (reverted)
  kPianoDpuCursorVersionMismatch,
  kPianoDpuCursorResults
};

struct PianoDpuCursorRequest {
  uint32_t size;                  // sizeof(PianoDpuCursorRequest)
  uint32_t version;               // kPianoDpuCursorVersion
  uint32_t visible;               // 1: overlay glyph over flipped surface; 0: park DMA4
  uint32_t flags;                 // kPianoDpuCursorFlagDeferFlush
  uint32_t imageChanged;          // 1: upload pixels to inactive ping-pong slot
  uint32_t srcRowBytes;           // row pitch of pixels in bytes (when pixels != nullptr)
  uint64_t surfaceKey;            // opaque cursor surface + glyph generation key
  const void *pixels;             // premultiplied 'BGRA' top-left glyph pixel; nullptr on pure move/hide
  uint32_t glyphW, glyphH;        // unclipped glyph width/height (1..256 when visible)
  int32_t panelX, panelY;         // unclipped glyph top-left on full 3200x2136 panel
  // out
  uint32_t result;                // PianoDpuCursorResult
  uint32_t latchUs;               // flush to latch (0 when deferred or no-op)
};

inline bool pianoDpuCursorResultFits(uint32_t bytes)
{
  return bytes >= offsetof(PianoDpuCursorRequest, result) + sizeof(uint32_t);
}

inline const char *pianoDpuCursorResultName(uint32_t r)
{
  static const char *const names[kPianoDpuCursorResults] = {
      "shown", "off", "yielded", "unsupported", "paused", "fault", "version"};
  return r < kPianoDpuCursorResults ? names[r] : "?";
}

// Hardware vsync subscription and vblank keep-alive for NativeGopDisplay. Non-blocking; safe to call from the
// work loop or swap path while a flip waits. Callback runs in primary interrupt context with PianoDpu's IRQ lock held.
#define kPianoDpuVsyncFunction "PianoDpuVsync"
#define kPianoDpuVsyncVersion 1u
constexpr uint32_t kPianoDpuVsyncDefaultIdleFrames = 60;  // ~500 ms at 120 Hz (DRM vblank off delay)

enum PianoDpuVsyncOp : uint32_t {
  kPianoDpuVsyncRegister = 0,   // set/clear primary-IRQ callback and query state
  kPianoDpuVsyncActivity = 1,   // mark display active: keep INTF1 vsync IRQ on for idleFrames (0 -> default)
  kPianoDpuVsyncDisable = 2,    // clear keep-alive (e.g. display off or teardown)
  kPianoDpuVsyncQuery = 3,      // read latest (timestampAbs, seq, irqLive, active) without mutating state
};

typedef void (*PianoDpuVsyncCallback)(void *context, uint64_t timestampAbs, uint64_t seq);

struct PianoDpuVsyncRequest {
  uint32_t size;                // sizeof(PianoDpuVsyncRequest)
  uint32_t version;             // kPianoDpuVsyncVersion
  uint32_t op;                  // PianoDpuVsyncOp
  uint32_t idleFrames;          // for Activity (0 -> kPianoDpuVsyncDefaultIdleFrames)
  PianoDpuVsyncCallback callback;
  void *context;
  // out
  uint64_t timestampAbs;        // latest hardware vsync mach_absolute_time() (0 if none yet)
  uint64_t seq;                 // monotonic hardware vsync sequence number
  uint32_t irqLive;             // 1 if PianoDpu is serving, not paused, and SPI 83 vsync IRQ is live
  uint32_t active;              // 1 if INTF1 vsync IRQ is currently enabled
};

// Kernel-only readout for NativeGopDisplay. The callback runs outside the flip lock while the window's
// surface, wiring and CPU map are held. A null surface selects the boot framebuffer. kIOReturnBusy
// means the read must be discarded (changing or indeterminate scanout).
#define kPianoDpuScanoutFunction "PianoDpuScanout"
class OSObject;
class IOMemoryMap;
struct PianoDpuScanoutRequest {
  int (*read)(void *context, const OSObject *surface, IOMemoryMap *map, uint64_t offset, uint32_t stride);
  void *context;
  int error;                  // callback result
};
// Optional second argument to PianoDpuScanout for the boot-gated snapshot diagnostic.
// A sample is available only when the corresponding try-lock succeeded.
enum class PianoDpuScanoutBusy : uint8_t { none, initialLock, finalLock, changed };
struct PianoDpuScanoutSample {
  bool available = false;
  bool surface = false;
  uint32_t base = 0, stride = 0, state = 0;
  uint64_t flips = 0, reshows = 0, toBoot = 0;
};
struct PianoDpuScanoutDiagnostics {
  PianoDpuScanoutBusy busy = PianoDpuScanoutBusy::none;
  PianoDpuScanoutSample before, after;
};
// Optional pointer-sized value in handoff. Legacy callers pass nullptr. Only pass this at a producer handoff with known completion.
constexpr uintptr_t kPianoDpuFlipProducerComplete = 1;

enum PianoDpuFlipResult : uint32_t {
  kPianoDpuFlipShown = 0,     // latched: on the panel
  kPianoDpuFlipOff,           // not serving: piano-dpu-flip below 4, not ready yet, or off for the boot after a failure
  kPianoDpuFlipFormat,        // not 'BGRA' (8-bit): 'RGhA' half float, 'b3a8' and the rest are copied
  kPianoDpuFlipPlanes,        // a planar surface
  kPianoDpuFlipSize,          // source ROI or backing does not fit the guarded SMMU window
  kPianoDpuFlipStride,        // row bytes above 0xffff, below the surface's pixel width, or not a multiple of 64
  kPianoDpuFlipAlign,         // the pixels' offset in the memory is not a multiple of 64
  kPianoDpuFlipMemory,        // the memory could not be prepared, listed (4 KiB pages inside XNU's RAM) or mapped
  kPianoDpuFlipSlots,         // no window free (all are on screen or pending)
  kPianoDpuFlipClean,         // required pixel clean failed
  kPianoDpuFlipLatch,         // the hardware did not latch: reverted, off for the boot
  kPianoDpuFlipFault,         // an SMMU fault: reverted, off for the boot
  kPianoDpuFlipUnderrun,      // an underrun: reverted, off for the boot
  kPianoDpuFlipVersionMismatch,
  kPianoDpuFlipPaused,        // panel asleep or unsafe: keep the request and retry after wake
  kPianoDpuFlipResults
};

struct PianoDpuFlipRequest {
  uint32_t size;              // sizeof(PianoDpuFlipRequest)
  uint32_t version;           // kPianoDpuFlipVersion
  // in (surface == nullptr: back to the boot framebuffer, the rest ignored)
  void *surface;              // the IOSurface (an OSObject): the window cache's key; retained while it has a window
  void *memory;               // its IOMemoryDescriptor (retained and prepared while it has a window)
  uint64_t offset;            // the pixels' offset in that memory (IOSurface base offset)
  uint64_t rowBytes, width, height;
  uint32_t format;            // the IOSurface pixel format, e.g. 'BGRA'
  uint32_t planes;            // its plane count (0 or 1 for 'BGRA')
  uint32_t copyUs;            // the caller's mean copy time so far (0: unknown): what a flip saves, for PianoDpu's log
  // Full-panel source ROI; zero width/height keeps the legacy native request.
  uint32_t sourceX, sourceY, sourceWidth, sourceHeight;
  // out
  uint32_t result;            // PianoDpuFlipResult
  uint32_t latchUs;           // flush to latch
  uint32_t workUs;            // the CPU time of the flip itself (map, clean, program)
  uint32_t latched;           // 1 only after a new target latched; 0 for a reshow
  uint64_t latchTimeAbs;      // mach_absolute_time() of the hardware vsync IRQ that latched this flip (0 if reshow/polled)
  uint64_t latchSeq;          // hardware vsync sequence number at latch (0 if none)
};

inline bool pianoDpuFlipResultFits(uint32_t bytes)
{
  return bytes >= offsetof(PianoDpuFlipRequest, result) + sizeof(uint32_t);
}

inline const char *pianoDpuFlipResultName(uint32_t r)
{
  static const char *const names[kPianoDpuFlipResults] = {"shown", "off", "format", "planes", "size", "stride", "align", "memory",
                                                           "slots", "clean", "latch", "fault", "underrun", "version", "paused"};
  return r < kPianoDpuFlipResults ? names[r] : "?";
}

// How a surface's memory is prepared (wired) by a driver that is not its only holder: PianoDpu for a window, NativeGopDisplay's copy
// for its kept map. XNU's IOGeneralMemoryDescriptor remembers a FIRST prepare of kIODirectionOut as "prepared read only" until the last
// complete, and refuses every later prepare that may write (kIODirectionNone: the memory's own direction, InOut for an IOSurface) with
// kIOReturnNotWritable and an "IOMemoryDescriptor ... prepared read only" report. So a read-only first holder locks the others out:
// 2026-11-15 (zcflip1, zcflip-nc1) PianoDpu's windows prepared WindowServer's three frames kIODirectionOut at the first flips, kept
// them for reuse, and every later copy of a frame failed to map (black for the rest of the boot). The rule: prepare with the memory's
// own direction; read-only only when that is refused (someone else made it read-only, or it cannot be written). prepare(readOnly)
// returns true on success. pianoPrepareNone: not prepared (nothing to complete).
enum PianoPrepared : uint8_t { pianoPrepareNone = 0, pianoPrepareShared, pianoPrepareReadOnly };
template <class Prepare>
inline PianoPrepared pianoPrepareSurface(Prepare prepare)
{
  if (prepare(false)) return pianoPrepareShared;
  if (prepare(true)) return pianoPrepareReadOnly;
  return pianoPrepareNone;
}

#endif
