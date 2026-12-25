# TOUCH-002: TouchMatrix connected-domain centroid + IRQ-first PianoTouch cut heavy-press drag jitter 33x

| Field | Value |
|---|---|
| ID | TOUCH-002 |
| Subsystem | PianoTouch / TouchMatrix / TouchTrack |
| Status | resolved |
| Target | 26C5035r on SM8750 (BOE p81 35-02-0b THP touchscreen) |
| Affected Files | drivers/PianoTouch/TouchMatrix.h, drivers/PianoTouch/TouchTrack.h, drivers/PianoTouch/PianoTouch.cpp, drivers/PianoTouch/tests/touch_host.cpp |

## Symptom

Pressing slightly harder while dragging windows or scrolling caused severe
cursor jitter (~47 px oscillation), and polling-fallback timing could
spin at 1 ms intervals or miss IRQ edges.

## Root Cause

1. `TouchMatrix.h::centroidWindow()` collapsed its centroid window down to
   `3x3` whenever a pressed finger's 2nd ring exceeded 50% of its 1st ring
   (`area=25..29` nodes, flat-top peak ~1380), causing the calculated
   center to flip back and forth across adjacent flat-top maxima (~47 px).
2. `PianoTouch.cpp::serve()` did not prioritize IRQ delivery ahead of the
   `readOn` rest gate, allowing `<50 ms` IRQ reads to fall into a 1 ms
   poll spin.

## Fix / Decision

- Switched single-peak blobs in `TouchMatrix.h` to the upstream
  `ianchb/xiaomi-sheng-thp` connected-domain + 4-neighbor fringe centroid
  (with `MatrixBlob` forward declaration order and foreign-label guard in
  `inBlobOrFringe`), cutting heavy-press jitter 33x (`46.99 px -> ~1.43 px`)
  (`fbfe549`, `96adabf`).
- Added continuous 1/16 linear-ramp EMA (`smoothSlowPx=6, smoothFastPx=20`)
  and missed-frame rate accounting in `TouchTrack.h` (`d963918`, `4b0b8f5`).
- Refactored `PianoTouch.cpp::serve()` to IRQ-first while fixing the
  `readOn` rest gate (`4b0b8f5`, `19c5651`).
- Added monotone `kRing` heavy-press regression grid in `touch_host.cpp`.

## Verification & Guardrails

- Linux Stage 1 host test `touch_host.cpp` PASS (including heavy-press
  flat-top jitter assertion).
- Verified live on both tablets: 27,172/27,172 IRQ edges (`0.003%` bad
  frames), smooth heavy-press window drag confirmed by user on both units.
