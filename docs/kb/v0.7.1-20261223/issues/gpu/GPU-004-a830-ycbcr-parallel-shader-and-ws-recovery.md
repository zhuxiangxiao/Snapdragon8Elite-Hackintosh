# GPU-004: A830 YCbCr parallel shader work and WS recovery port

| Field | Value |
|---|---|
| ID | GPU-004 |
| Subsystem | NativeAdrenoMetalV2 (GPU user-space driver) |
| Status | resolved |
| Target | Adreno 830 on SM8750, WindowServer compositing path |
| Affected Files | drivers/PianoA830/, metal-v2/unixnu-nativemetal/objc/NativeAdrenoMetalV2/NativeAdrenoMetalV2.mm, metal-v2/unixnu-nativemetal/cpp/pm4-a830/src/descriptors_a830.cpp |

## Symptom

Three known gaps in the current Metal V2 stack, all measured or
observed on real hardware: (1) WindowServer's YCbCr video planes go
through a serial conversion path — no GPU-side dual-plane YCbCr→RGB
transform, so video compositing pays a software cost; (2) shader
compilation is serialized per request, wasting parallelism during
warm-up; (3) after a GPU hang or error, the WindowServer client can be
permanently isolated instead of recovering.

## Root Cause

The stack predates three upstream improvements that exist in the
reference ecosystem: a dual-plane YCbCr→RGB GPU conversion path for
WindowServer, a parallel shader-compilation scheduler with single-flight
merging (identical compiles deduplicated), and a WS GPU recovery path
that re-admits isolated clients after transient errors. Additionally,
RW buffer coherence and the shared `STAT` state page need to match the
upstream semantics for the recovery path to be safe.

## Fix / Decision

Research and port, referencing (attribution only, never wholesale):

- `deanu/NativeMetal-A830` perf-v0.14.1 @ `79a78a9` and
  `UniXNU/NativeMetal` PR #95 / #96 as the reference set.
- Port scope: WindowServer dual-plane YCbCr→RGB GPU conversion; parallel
  shader compilation with single-flight merge; WS GPU recovery that
  prevents permanent isolation; RW buffer coherence and the shared
  `STAT` state page semantics.
- Decision: port item-by-item with real-machine verification per item —
  the upstream diffs are references, and only net-positive changes land
  (repo policy); each item gets its own measurement before merge.

## Verification & Guardrails

- Per-item real-machine checks: video-plane compositing shows the GPU
  conversion active (no software fallback); warm-up shader bursts show
  parallel compilation; a forced GPU error recovers without client
  isolation; STAT/coherence checks pass under load.
- Existing GPU gates stay green: `check-kc-gates.py` for image changes,
  the Metal-stack scans (no `@try/@catch`, `CTR_COUNT=0`) for every new
  TU (GPU-002 contract).
- Guardrail: no wholesale port — every change is attributed and
  measured; the reference commits are recorded here for provenance.