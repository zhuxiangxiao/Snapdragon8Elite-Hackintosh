# DISPLAY-004: PR #7 DMA4 hardware cursor reverted pending real-device stutter isolation

| Field | Value |
|---|---|
| ID | DISPLAY-004 |
| Subsystem | NativeGopDisplay / DPU flip path |
| Status | in_progress |
| Target | 26C5035r on SM8750, 120 Hz single-mode profile |
| Affected Files | drivers/NativeGopDisplay/GopCompose.h, drivers/NativeGopDisplay/NativeGopDisplay.cpp, drivers/NativeGopDisplay/SwapChainTimeline.h, drivers/NativeGopDisplay/gop_host.cpp, drivers/NativeGopDisplay/swap-timeline.cpp, drivers/NativeGopDisplay/DpuFlip.h, drivers/NativeGopDisplay/dpu_flip_host.cpp, configs/profiles/piano-120hz-v2.toml |

## Symptom

Community PR #7 (`b0a7822`, "keep DMA4 cursor swaps from retiring pending
frames") landed a DMA4 hardware-cursor path meant to reduce cursor
flicker/stutter. On real hardware the change was not verifiably a net win:
the stutter behavior it targeted was not isolated, and the added
cursor-swap retirement logic touched the flip timeline shared by the 120 Hz
single-layer path.

## Root Cause

The DMA4 cursor swap retirement interacted with the pending-frame retirement
logic in the swap timeline; without a real-device stutter measurement
harness pinning the exact frame sequence, the change could not be shown to
improve (or even preserve) the `piano-dpu-hwcursor=0` software-composited
contract.

## Fix / Decision

Reverted PR #7 in full at `97d05d6` (−291 lines across the 7 gop/dpu files
listed above) pending real-device stutter isolation. Decision not to keep
the change "because it looks safer": the invariant that matters is the
120 Hz single-mode profile contract, and the revert restores the exact
verified v0.7.1 display behavior. The isolation work (frame-accurate
stutter capture on device) stays open as this issue.

## Verification & Guardrails

- `configs/profiles/piano-120hz-v2.toml` line 74 keeps
  `"piano-dpu-hwcursor=0"` — the single-layer software-composite invariant;
  any hwcursor re-land must re-open this issue with measurements.
- `drivers/NativeGopDisplay/tests/gop_host.cpp` host suite green after the
  revert (CI `linux-host-tests` job runs it).
- `check-kc-gates.py` 6/6 on the next RAM boot image; Gate 6B diffs the ADT
  against the last booted golden image.