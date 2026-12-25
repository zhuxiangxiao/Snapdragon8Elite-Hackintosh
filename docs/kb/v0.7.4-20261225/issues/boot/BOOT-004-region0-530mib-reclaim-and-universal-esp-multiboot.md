# BOOT-004: +530 MiB region0 reclaim (22.97 GiB usable, pil-tail 70 MiB blacklisted) and universal 3/4-OS ESP auto-installer + GPT wizard

| Field | Value |
|---|---|
| ID | BOOT-004 |
| Subsystem | DarwinBoot / Memory Adoption / Multiboot ESP / GPT Wizard |
| Status | resolved |
| Target | 26C5035r on SM8750 (Xiaomi Pad 8 Pro 24 GB / 1 TB, stock ROM OS4.0.0 / OS4.0.5) |
| Affected Files | firmware/patches/darwinboot/0005-DarwinBoot-22g-excluded-and-region0-outside-adoption.patch, configs/profiles/piano-120hz-v2.toml, tooling/linux/deploy-esp-multiboot.py, tooling/linux/gpt-layout.py |

## Symptom

1. Usable RAM on 24 GB models remained capped at 22.05 GiB because
   post-EBS kernel staging (256 MiB) and modem PIL (274 MiB) ranges in
   region0 were left unused.
2. Setting up multi-OS ESP menus and verifying GPT layouts across
   different dual/triple/quad-boot tablets relied on manual steps.

## Root Cause

- `DarwinBoot` patch `0005` had not yet adopted the post-EBS kernel
  staging and modem PIL region0 windows with a strict DMA blacklist for
  the `pil-tail` 70 MiB range (`Sensors` + `Audio` + `CDSP`).
- `DarwinMemSubtract()` modified `cand[]` in place while splitting a
  range, overwriting unread entries on Linux host tests.
- Case-sensitive Linux filesystems (ext4) failed to match mixed-case
  Windows EFI boot paths when scanning ESP trees.

## Fix / Decision

- Integrated `+530 MiB` region0 reclaim (`DarwinOutsideKernelEnabled()`
  default `1` + `piano-outside-pil=1` in `piano-120hz-v2.toml`), raising
  usable memory to **22.97 GiB**, while explicitly excluding `pil-tail`
  (70 MiB) from `DarwinPianoPilCandidates` and keeping it blacklisted in
  `DarwinPianoRegion0Blacklist` (`ae01ac7`, `9d7685c`, `55b5bfa`).
- Rewrote `DarwinMemSubtract()` to emit into a bounded local `tmp[]`
  buffer before copying back to `cand[]` (`7289625`).
- Added universal 3/4-OS ESP boot menu auto-installer
  (`deploy-esp-multiboot.py`, with recursive case-insensitive path
  backtracking on Linux) and read-only adaptive GPT partition wizard
  (`gpt-layout.py --wizard`), supporting Android / macOS / Linux /
  Windows while leaving any reserved Windows partition untouched
  (`68bfd59`, `7ef0f5b`, `7289625`).

## Verification & Guardrails

- Geometry & multiboot unit tests pass on both macOS and Linux.
- Verified live on dual Xiaomi Pad 8 Pro tablets (OS4.0.0 / OS4.0.5)
  with 22.97 GiB usable RAM and zero DMA corruption across Sensors,
  Audio, and CDSP.
