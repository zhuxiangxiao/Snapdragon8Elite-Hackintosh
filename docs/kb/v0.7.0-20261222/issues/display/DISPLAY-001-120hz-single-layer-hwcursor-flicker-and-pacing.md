# DISPLAY-001: 120 Hz single-layer default — hwcursor flicker fix and pacing

| Field | Value |
|---|---|
| ID | DISPLAY-001 |
| Subsystem | DPU (dual-DSI scanout, DPU slices) |
| Status | resolved |
| Target | 26C5035r, dual-DSI panel LM0+LM1 at 119.998 Hz |
| Affected Files | configs/profiles/piano-120hz-v2.toml, drivers (DPU slice config), docs/handoff |

## Symptom

With the hardware cursor plane enabled, mouse movement produced visible
screen flicker on the dual-DSI panel: cursor-plane updates interleaved
with scanout produced tearing-like artifacts that tracking confirmed were
tied to cursor motion, not to general compositing load. Pacing also
drifted when the DPU was left in multi-mode auto-selection.

## Root Cause

The panel pipeline on this build is a single-layer composite: both DSI
slices (LM0+LM1, 119.998 Hz measured) are driven by one scanout layer, and
the hardware cursor plane forces a second layer with its own timing
domain, which the slice interleaving does not reconcile cleanly. The
multi-mode DPU configuration likewise left refresh selection to runtime,
permitting pacing drift.

## Fix / Decision

- Default `piano-dpu-hwcursor=0` in the boot profile
  (`configs/profiles/piano-120hz-v2.toml`): single-layer scanout, cursor
  composited in software. This root-causes the flicker — measured clean
  after the change.
- `piano-dpu-modes=120` pins the single 120 Hz mode; `piano-dpu-clean-skip=2`
  carries the frame-pacing skip contract that keeps presentation cadence
  aligned with the 119.998 Hz refresh.
- Extended the 4-DSPP Night Shift color-correction mask handling to masks
  `0x3` and `0xf` (dual-slice pairs), so the color pipeline covers every
  slice combination the panel can present.
- Decision: keep the cursor in software rather than fix slice
  interleaving — the flicker mechanism is the layer-timing domain split,
  and single-layer composite removes it with zero per-frame cost at this
  resolution.

## Verification & Guardrails

- Real-machine check: move the pointer continuously across the panel; no
  flicker or tearing at 120 Hz. Measured refresh: 119.998 Hz on LM0+LM1.
- `python3 tools/check-kc-gates.py` 6/6 before boot (profile changes ride
  in the boot image); Gate 6B diffs ADT properties against the last
  booted golden image, so any profile drift is caught pre-boot.
- Guardrail: `piano-dpu-hwcursor=0` and `piano-dpu-modes=120` are
  non-negotiable profile entries on this panel; do not "optimize" either
  without re-running the flicker check.