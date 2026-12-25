# BOOT-002: HOB-FDT live ABL FDT adoption — 22.05 GiB usable on 24 GB, reusable CMA skipped

| Field | Value |
|---|---|
| ID | BOOT-002 |
| Subsystem | DarwinBoot / k27 boot memory parsing |
| Status | resolved |
| Target | 26C5035r on SM8750, 24 GB device, UniXNU RAM-only boot |
| Affected Files | firmware/patches/darwinboot/0005-DarwinBoot-22g-excluded-and-region0-outside-adoption.patch, k27/patches/k273/0021-vm-adopt-outside-dram-and-excluded-region1-holes.patch, tools/tests/test_memory_adoption_geometry.py, tooling/firmware/test-darwinboot-extra-ram.sh |

## Symptom

The legacy 21 GiB boot window left roughly 3 GiB of the 24 GB device
unusable: the boot memory plan was built from a static range instead of the
live ABL FDT, CMA regions marked reusable (non-no-map) were still reserved,
and cache-line flushes were applied per whole window instead of per adopted
sub-run, so holes inside the window were counted as memory.

## Root Cause

Three boot-memory defects in DarwinBoot: (1) the ABL FDT was parsed from a
fixed location/depth instead of locating the live FDT via the Mu-Silicium
entry-arg HOB (`gSiliciumEntryArgHobGuid`,
`DAEE82E6-8090-4E72-BFB9-78C13CD4E359`); (2) the adopted window was a
constant, not a sweep-line computation over the real `GetMemoryMap` output,
so holes (measured: `0x8af200000`+14M, `0x8b1400000`+4M, `0x8b3400000`+204M)
and reusable CMA were double-counted; (3) `DarwinFlush` ran per range, not
per adopted sub-run, and `MemorySizeActual` was not reduced by the holes.

## Fix / Decision

- Locate the live ABL FDT via the HOB list (`f88830e`, merged `15d56e6`);
  `DarwinMemParseAblFdt` depth 32 / range 256 with readable-RAM bounds
  (`06c3d08`).
- `DarwinMemPlanAdoptedWindow`: sweep-line over `GetMemoryMap` across
  `[0x880000000, 0xe00000000)`; ≤16 holes, otherwise fail closed to the
  legacy 21g plan (`0146ec7` dynamic UEFI-map scan).
- `DarwinFlush` per adopted sub-run using `CTR_EL0` DminLine; subtract hole
  sizes from `MemorySizeActual` (`41d43b8`).
- Skip reusable non-no-map CMA regions → **22.05 GiB usable** on the 24 GB
  device (measured on device through the rc1→rc2→rc4→rc5 iteration line).
- Rejected: raising the static window to 22 GiB without the sweep-line —
  the holes would have been adopted as RAM and crashed later consumers.

## Verification & Guardrails

- `python3 -m unittest discover -s tools/tests -p 'test_memory_adoption_geometry.py' -q`
  — the 22 GiB adopted-window geometry mirror (MemoryAdoption.h byte/value
  identity, `dram_grow_22g_command`, Gate 6A properties) must stay green.
- `DARWINBOOT=<checkout> tooling/firmware/test-darwinboot-extra-ram.sh` —
  runs the darwinboot `Test/window-size.c` and extra-RAM host tests against
  the pinned checkout.
- Per-run flush regression: the hole-subtraction test fails if any adopted
  sub-run skips its `DarwinFlush`.
- `check-kc-gates.py` 6/6 (incl. Gate 6A boot properties) on every RAM boot
  image in this cycle before `fastboot boot`.