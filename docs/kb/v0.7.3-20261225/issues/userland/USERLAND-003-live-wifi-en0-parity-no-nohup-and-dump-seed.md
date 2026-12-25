# USERLAND-003: Live upgrade Wi-Fi en0 auto-heal, nohup removal under pianousb-shell, and PIANO_DUMP_SEED zero-arg build parity

| Field | Value |
|---|---|
| ID | USERLAND-003 |
| Subsystem | tooling/userland & build-all-linux.sh |
| Status | resolved |
| Target | 26C5035r on SM8750, pure-Linux build & live persistent upgrade |
| Affected Files | tooling/userland/install.sh, tooling/userland/stage.py, tooling/linux/build-all-linux.sh, tooling/bootimg/build-native-image.sh |

## Symptom

1. Upgrading an existing persistent disk via `apply-update.sh` under
   `pianousb-shell` aborted with `nohup: can't detach from console: No such process`.
2. `--live` upgrades skipped `wifi_en0_parity`, leaving upgraded tablets
   with Wi-Fi stuck on `en1`/`en2` instead of `en0`.
3. Zero-arg `build-all-linux.sh image` exited 1 when building the
   companion `out/ram-dump` image under a pinned base seed because the
   seed identity did not match `userland.json`.

## Root Cause

- `stage.py` wrapped `install.sh` inside `nohup` even though `install.sh`
  already runs `trap '' HUP` and `pianousb-shell` has no controlling tty
  to detach.
- `install.sh` only invoked `wifi_en0_parity` during offline staging, not
  during `--live` updates.
- `build-all-linux.sh` lacked a pinned-seed identity guard and did not
  pass `PIANO_DUMP_SEED` when assembling `out/ram-dump`.

## Fix / Decision

- Removed `nohup` from `apply-update.sh` generation in `stage.py` and
  enabled `wifi_en0_parity` during `--live` upgrades in `install.sh`
  (`fbfe549`).
- Added pinned base-seed identity mismatch fail-closed guard in
  `build-all-linux.sh` and `PIANO_DUMP_SEED` plumbing through
  `build-native-image.sh` (`4b0b8f5`, `fbfe549`).

## Verification & Guardrails

- Zero-arg `bash tooling/linux/build-all-linux.sh image` exited `RC=0` on
  the pure-Linux build host (including `out/ram-dump`).
- Verified live on both tablets: `apply-update.sh` ran with 0 `nohup`
  errors in ~13–17 s, updated `NativeAdrenoMetalV2` (`2caf3c1e...`), and
  remapped Old Tablet's `en2 -> en0` while dropping stale `PianoNullEthernet`.
