# STORAGE-001: UFS 4.0 full-speed engine — 256-PRDT zero-copy, QD8 batching, SMMU/SPI fixes

| Field | Value |
|---|---|
| ID | STORAGE-001 |
| Subsystem | NativeUfs (UFS host controller) |
| Status | resolved |
| Target | 26C5035r on SM8750, UFS 4.0 device, macOS 27.3 kext base |
| Affected Files | drivers/NativeUfs/NativeUfs.cpp, drivers/NativeUfs/UfsAsyncQueue.h, drivers/NativeUfs/RootCommands.h, drivers/NativeUfs/RootPower.h |

## Symptom

Write throughput and queue depth were far below the UFS 4.0 device's
capability: stage-1 SMMU setup dropped a required non-global bit, the GIC
SPI for the UFS interrupt was not masked through the kernel mask API, the
engine initialized eagerly at probe (racing the controller), PRDT tables
were capped at the old stride, and new-page writes carried FUA with no
cache-synchronize ordering.

## Root Cause

Four defects in the host path: (1) stage-1 SMMU config dropped non-global
bit `0x741` while keeping the bypass CBAR, breaking the intended alignment
contract; (2) the UFS interrupt (GIC SPI INTID 297) was handled without
`armcpu_spi_mask`, so controller interrupts were not properly masked during
critical sections; (3) `kMaxPrds` used `kUcdStride` 2048 / `kDataOffset`
8192, capping transfer size; (4) writeback issued FUA on new pages without
a preceding SYNCHRONIZE CACHE(10) LUN drain, and batching was single-slot.

## Fix / Decision

- Stage-1 SMMU alignment fix + `armcpu_spi_mask` (GIC SPI INTID 297;
  `NativeUfs.cpp` interrupt-mask paths) + deferred engine init
  (`hostAsyncInit`) (`4222dff`).
- Published write max-IO limits and iterative PRDT construction
  (`hostBuildPrdsToTable`); `kMaxPrds` 256 with `kUcdStride` 2048→8192 and
  `kDataOffset` 8192→12288, guarded by `static_assert`s (`4294eb4`).
- `ufsBatchChunkBlocks`: ≤1 MiB single slot, 1–4 MiB in 512 KiB chunks,
  4–8 MiB in 1 MiB chunks, 8 parallel delivery workers (`kDeliveryWorkers`
  4→8); new-page FUA dropped; syncDeferred issues SYNCHRONIZE CACHE(10)
  LUN-drain before FUA (`RootCommands.h`, `RootPower.h`) (`fef96b1`).
- The engine is a 31+1 slot async queue: 31 concurrent data slots + 1
  recovery slot on a 32-slot controller, so recovery can run while every
  pool slot is held (`UfsAsyncQueue.h`).
- Rejected: keeping FUA on new pages "for safety" — measured, the
  cache-then-FUA order is both faster and correct on this controller.

## Verification & Guardrails

- Merged as PR #9 (`c54db12`) into v0.7.2; full-speed numbers verified on
  device through the rc iteration line.
- `drivers/NativeUfs` host suites and the `static_assert` PRDT geometry
  checks must stay green; `check-kc-gates.py` 6/6 per image.
- Never restage `scratch-data.img` around storage changes
  (`PIANO_DATA_PERSIST=2` contract).