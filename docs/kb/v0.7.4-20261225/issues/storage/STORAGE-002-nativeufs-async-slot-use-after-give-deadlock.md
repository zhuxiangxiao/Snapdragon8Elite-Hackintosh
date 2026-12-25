# STORAGE-002: NativeUfs async slot callback/ctx snapshot before hostSlotGive eliminates heavy-load APFS deadlock + bindfs vfs_busy guard

| Field | Value |
|---|---|
| ID | STORAGE-002 |
| Subsystem | NativeUfs / NativeRamBlock / bindfs VFS |
| Status | resolved |
| Target | 26C5035r on SM8750 (Xiaomi Pad 8 Pro 24 GB / 1 TB, stock ROM OS4.0.0 / OS4.0.5) |
| Affected Files | drivers/NativeUfs/NativeUfs.cpp, drivers/NativeRamBlock/NativeRamBlock.cpp, k27/patches/k273/0025-bindfs-*.patch |

## Symptom

Under heavy concurrent disk I/O (such as panning Apple Maps), APFS
stalled permanently inside `biowait()` with `direct_active=1`,
`bar_inflight=1`, `async_free=0x7ffffffe`, and idle UFS hardware
(`UTRLDBR=0x0`, `OCS=0`, zero timeouts or recovery events).

## Root Cause

`NativeUfs.cpp` contained four Use-After-Give sites across
`hostStoreAsyncDone` and `hostStoreRequeueRun`: each released its slot
via `hostSlotGive(slot, true)` before reading `sa->done` and `sa->ctx`
from global `gStoreAsync[slot.index]`. Under multi-core concurrency,
another core could immediately reclaim the slot and overwrite `ctx`,
delivering request A's completion to request B and stranding request A
forever.

## Fix / Decision

- Snapshotted `sa->done` and `sa->ctx` into stack locals **before**
  calling `hostSlotGive()` at all four sites in `drivers/NativeUfs/NativeUfs.cpp`,
  backed by a static ordering regression test (`0111b0d`).
- Added `vfs_busy` and `lower_mp == mp` guards to the `bindfs` patch
  (`0025`) and `NativeRamBlock` telemetry counters (`9d7685c`).

## Verification & Guardrails

- Static regression test `test_native_ufs_store_async_snapshot_before_slot_give`
  verifies all four snapshot-before-give sites.
- Verified live on dual Xiaomi Pad 8 Pro tablets under heavy Maps
  panning and concurrent APFS I/O with zero stalls.
