# GPU-005: Electron/ANGLE partial rendering in QQ on Metal V2

| Field | Value |
|---|---|
| ID | GPU-005 |
| Subsystem | NativeAdrenoMetalV2 (ANGLE compatibility) |
| Status | in_progress |
| Target | QQ 7.0.6 / Electron 40 on 26C5035r |
| Affected Files | metal-v2/unixnu-nativemetal/objc/NativeAdrenoMetalV2/NativeAdrenoMetalV2.mm, metal-v2/unixnu-nativemetal/cpp/pm4-a830/src/descriptors_a830.cpp |

## Symptom

On real hardware, QQ 7.0.6 (Electron 40) renders incompletely: the GPU
process (`QQ Helper --type=gpu-process`) draws the interface partially —
regions missing or stale — while the same build renders correctly under
a software or reference GPU path.

## Root Cause

Captured evidence: the QQ GPU process goes through ANGLE
(`libGLESv2.dylib`) which lands on `NativeAdrenoMetalV2` as the Metal
backend. The partial-rendering pattern points at one of the ANGLE-heavy
paths in the stack: scissor/viewport state handling, read-write buffer
coherence between the GL-style command stream and Metal execution, or
open-pass commit ordering (ANGLE opens passes per draw and expects
strict commit semantics). Not yet narrowed to a single mechanism — the
ticket exists to drive the isolation.

## Fix / Decision

Landed in `v0.7.1` (Round-1 isolation & descriptor fixes):
- `0a82f0e` + `aa0a355`: record contract errors on `copyFromBuffer:toTexture:`
  instead of silently dropping them, add upload-path traces, and scope
  render-pass SYSMEM trace to a dedicated counter.
- `5773224`: mirror `nm_v2_oslog_err` to `stderr` when `NM_V2_TRACE_UPLOAD=1`
  (Chromium's GPU sandbox blocks `os_log` while `stderr` escapes) and
  fix `descriptors_a830.cpp` (`min_slice_sz` 3D-only per Mesa
  `fd6_view.cc:415-417` and `tile_all = 1` for all `TILE6_3` surfaces
  per Mesa `fd6_layout.c:163-173`).
- Real-machine status (`v0.7.1`): QQ 7.0.6 still renders partially on
  Metal V2 (while SwiftShader renders normally); ticket remains
  `in_progress` and carries forward to `v0.7.2` using the newly landed
  `NM_V2_TRACE_UPLOAD=1` `stderr` trace channel to isolate self-feedback
  / GMEM scissor cropping.

## Verification & Guardrails

- Real-machine check: QQ 7.0.6 renders fully (chat list, media, and
  overlay regions all present) with the GPU process on the Metal V2
  backend; a second Electron app spot-checked for no regression.
- Existing GPU gates stay green (GPU-002 scans; `check-kc-gates.py` for
  image changes).
- Guardrail: the evidence capture (trace of the reproducing session) is
  part of the ticket record — conclusions cite the capture, not
  impression.