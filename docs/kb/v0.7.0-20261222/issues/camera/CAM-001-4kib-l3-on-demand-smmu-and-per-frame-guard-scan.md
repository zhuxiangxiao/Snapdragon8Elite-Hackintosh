# CAM-001: On-demand 4 KiB L3 camera SMMU and per-frame guard scanning

| Field | Value |
|---|---|
| ID | CAM-001 |
| Subsystem | PianoCamera (SMMU staging, live DMA path) |
| Status | resolved |
| Target | 26C5035r on SM8750, 24 GB physical |
| Affected Files | drivers/PianoCamera/CameraSmmu.h, drivers/PianoCamera/CameraSmmuWindow.h, drivers/PianoCamera/CameraStream.h, drivers/PianoCamera/PianoCamera.cpp, drivers/PianoCamera/tests/camera_host.cpp |

## Symptom

The camera reserved a 16 MiB 2 MiB-aligned physically contiguous block up
front for SMMU staging, held for the lifetime of the subsystem even when no
stream was active — 16 MiB of pinned physical memory (0.074% of 24 GB) that
could not back any other DMA user. Meanwhile the live-path damage guard had
drifted from the scan contract: the 100 µs live poll ran a full guard scan
it did not need to, and the fence host test still asserted the old
scan-placement behavior.

## Root Cause

The contiguous reserve came from `DmaReserve`/`buildWindow`-style block
allocation: one big `IOBufferMemoryDescriptor` mapped through a single
window. Per-frame staging only ever needs a handful of pages, and the
16 MiB bound was a safety margin, not a requirement. On the guard side,
`checkLiveDma` scanning SMMU faults inside the 100 µs poll conflated two
independent checks — the poll's job is fast SMMU-fault interception, while
the pixel-damage guard belongs at frame consumption, before the CPU reads
the frame.

## Fix / Decision

- Replaced the contiguous reserve with on-demand discrete 4 KiB pages plus
  L1/L2/L3 page tables built per window (`buildPageWindow` replacing
  `buildWindow`, `pageDesc` replacing `blockDesc`), idle release, and a
  `releaseRoute` that adds context-bank TLBI + sync. The 16 MiB bound is
  kept as a hard cap (`kMaxCameraArenaBytes = 16 MiB`) — a new assertion
  in the host tests pins peak usage: highest resolution × deepest ring
  must stay ≤ 16 MiB.
- Scan contract: the 100 µs live poll calls
  `checkLiveDma(kStepL3Stream, false)` — SMMU `kCbFsr` interception only,
  guard scan skipped; the damage guard is scanned at BUF_DONE before the
  CPU takes the frame, and again at stop. The `bool guard = true` default
  on `checkLiveDma` keeps every other call site's behavior unchanged.
- `camera_host.cpp` `testLiveDmaFence` was aligned to the new contract:
  the muted-sensor case now expects `bufDone == 1` with
  `liveFrames == 0`, and the SMMU-fault case injects at the
  `kStepL3Stream` step hook instead of the invalidate hook, asserting
  interception before first-frame publication.

## Verification & Guardrails

- Host tests on the Debian chain: `camera_host.cpp` suite green, including
  the 16 MiB peak-cap assertion and the two rewritten fence cases.
- `python3 tools/check-kc-gates.py` before any device boot (camera
  changes land in the kext image).
- Guardrail: the poll/guard split is a contract — any future live-path
  change must keep guard scanning at BUF_DONE and stop, never reintroduce
  it into the 100 µs poll.