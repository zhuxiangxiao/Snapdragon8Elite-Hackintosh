# BOOT-003: ArmDTPlatform excludeList('options') + FD skip-ESP-loader eliminate BSD_BOOTFAIL_MEDIA_MISSING and dual-tablet boot divergence

| Field | Value |
|---|---|
| ID | BOOT-003 |
| Subsystem | k27 platform / UniXNU UEFI FD / check-kc-gates |
| Status | resolved |
| Target | 26C5035r on SM8750 (Xiaomi Pad 8 Pro 24 GB / 1 TB, HyperOS 4 / 4.0.5) |
| Affected Files | k27/patches/platform/0001-armdt-exclude-options.patch, tooling/k27/bootstrap-k27-linux.sh, tools/check-kc-gates.py, firmware/patches/unixnu/ |

## Symptom

Booting the unified v0.7.3 RAM image on devices with an existing ESP /
multi-OS layout failed with `BSD_BOOTFAIL_MEDIA_MISSING`, or hijacked the
RAM boot chain into on-disk ESP loaders.

## Root Cause

1. Unpatched `ArmDTPlatform::excludeList()` allowed XNU to omit or alter
   the ADT `options` node handling expected by the k27 boot contract,
   breaking early boot-media / NVRAM resolution on devices with differing
   EFI state.
2. Embedded RAM-boot `PIANO.fd` probed disk GPT ESP / Android boot paths
   when an on-disk multi-OS ESP existed.

## Fix / Decision

- Added `k27/patches/platform/0001-armdt-exclude-options.patch` keeping
  `('options')` in `ArmDTPlatform::excludeList()`, applied and verified on
  a temp copy in `tooling/k27/bootstrap-k27-linux.sh` (`9e7e1e1`).
- Extended `tools/check-kc-gates.py` Gate 4 to assert `b"('options')\0"` is
  present in the linked KC binary, with 3 new unit tests.
- Hardened embedded `PIANO.fd` (`0003` skip-ESP-loader, `GptEsp=0` /
  `AndroidBoot=0`), `BdsDxe` dual-GUID gate, `DramStage1` Region 1/0, and
  UCSI 500 ms grace (`16fd236`, `c712fe5`, `b705da8`).

## Verification & Guardrails

- `python3 tools/check-kc-gates.py` 6/6 PASS (including Gate 4
  `has_options_exclude=True` and embedded `PIANO.fd` `GptEsp=0/AndroidBoot=0`).
- Verified live via `fastboot boot` on two Xiaomi Pad 8 Pro units
  (Unit A with existing multi-OS ESP on HyperOS 4.0.5, Unit B on HyperOS 4).
