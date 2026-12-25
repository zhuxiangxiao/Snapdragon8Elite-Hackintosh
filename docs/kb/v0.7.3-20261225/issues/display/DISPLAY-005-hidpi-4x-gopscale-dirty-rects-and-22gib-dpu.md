# DISPLAY-005: 4-tier native HiDPI, GopScale scaled dirty-rect blitting, and 22 GiB PianoDpu page check

| Field | Value |
|---|---|
| ID | DISPLAY-005 |
| Subsystem | PianoDpu / NativeGopDisplay / PianoVideoVTHost |
| Status | resolved |
| Target | 26C5035r on SM8750 (Xiaomi Pad 8 Pro, 3200x2136 120 Hz) |
| Affected Files | drivers/PianoDpu/, drivers/NativeGopDisplay/GopScale.h, drivers/PianoVideo/PianoVideoVTHost.cpp, configs/display/ |

## Symptom

1. On 24 GB tablets with 22.05 GiB adopted RAM, `PianoDpu` needed dynamic
   high-address page validation and native 4-tier HiDPI display modes in
   System Settings.
2. Under `piano-dpu-hwcursor=0`, moving windows with a visible cursor
   forced full-screen software composition instead of dirty-rect updates,
   dropping effective smoothness below 120 Hz especially at HiDPI scales.
3. 10-bit P010 zero-copy IOSurface paths in `PianoVideoVTHost` could alias
   `BoMap` (`NativeAdrenoVmWhyAlias`, `0xe00002c2`).

## Root Cause

`GopScale.h` bypassed dirty-rect tracking on scaled HiDPI compositions
when the software cursor path was active, causing full 3200x2136 copies
per frame; `PianoVideoVTHost.cpp` lacked a safe 10-bit copy fallback.

## Fix / Decision

- Added dynamic 22 GiB page validation in `PianoDpu` and staged all 4
  `DisplayVendorID-610` HiDPI override plists plus `live-regression-probe.sh`
  (`8843d30`).
- Implemented scaled dirty-rect computation with `auditDamage` guard in
  `GopScale.h` and 10-bit copy-fallback in `PianoVideoVTHost.cpp` (`4b0b8f5`).

## Verification & Guardrails

- Verified live on both tablets: all 4 HiDPI scaling tiers selectable in
  Display Settings, Xiaomi display color profile intact, smooth 120 Hz
  window dragging (`copies=0` steady-state), `live-regression-probe.sh`
  12/12 PASS.
