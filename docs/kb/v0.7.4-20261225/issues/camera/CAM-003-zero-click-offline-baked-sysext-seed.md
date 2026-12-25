# CAM-003: Zero-click offline-baked camera sysext-seed, idempotent start-sysextd install, and PianoCameraCapture static TrustCache

| Field | Value |
|---|---|
| ID | CAM-003 |
| Subsystem | Camera SystemExtension / sysextd / TrustCache / Userland Staging |
| Status | resolved |
| Target | 26C5035r on SM8750 (Xiaomi Pad 8 Pro 24 GB / 1 TB, stock ROM OS4.0.0 / OS4.0.5) |
| Affected Files | tooling/camera/extension/bake-sysext.py, tooling/camera/extension/start-sysextd.sh, tooling/userland/stage.py, tools/tests/test_full_parity_userland_and_esp.py |

## Symptom

On clean installs and cross-version `apply-update.sh` upgrades,
enabling the front/rear camera extension required manual user approval,
and naive seed overwriting risked clobbering third-party system
extensions or blocking boot on foreground activation.

## Root Cause

- The default pure-Linux staging flow did not offline-bake the camera
  `sysext-seed` database and bundle `PianoCameraCapture` into the
  static TrustCache.
- `start-sysextd.sh` lacked an idempotent CDHash check, single-extension
  upgrade cleanup, corruption/multi-extension guards, and backgrounded
  fallback activation.

## Fix / Decision

- Added offline `sysext-seed` baking in `bake-sysext.py` and wired
  `PianoCameraCapture` static TrustCache plus inline `sysext-seed`
  staging into `stage.py` (`81a4bdf`).
- Reworked `start-sysextd.sh` with `plutil_raw` / `valid_uuid_dir`:
  1. Idempotent short-circuit when the sole extension is already
     `activated_enabled` with matching `stagedCdhash`;
  2. Seamless single-extension replacement on `apply-update.sh` upgrades;
  3. Non-destructive preservation when `db.plist` is corrupt or holds
     other extensions;
  4. Backgrounded `&` `PianoCamera activate 15` fallback so boot never
     blocks (`3ebf764`).

## Verification & Guardrails

- Unit tests cover idempotent short-circuit, single-extension upgrade,
  multi-extension protection, corrupt `db.plist` protection, and
  backgrounded activation.
- Verified live on dual Xiaomi Pad 8 Pro tablets (OS4.0.0 / OS4.0.5):
  zero-click camera operation on both clean install and
  `apply-update.sh` upgrade.
