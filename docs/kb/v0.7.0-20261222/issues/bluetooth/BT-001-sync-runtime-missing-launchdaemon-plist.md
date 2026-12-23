# BT-001: sync-runtime.sh misses the piano-bluetooth-path1 LaunchDaemon plist

| Field | Value |
|---|---|
| ID | BT-001 |
| Subsystem | PianoBluetooth (bluetoothd replacement) |
| Status | resolved |
| Target | 26C5035r on SM8750, persistent-data rootfs |
| Affected Files | tooling/userland/sync-runtime.sh, tooling/native/piano-bluetooth/build-runtime.py |

## Symptom

On a persistent-data install (`native-ufs-root=1`), a reboot after a
`sync-runtime.sh` refresh left `bluetoothd` running the stock Apple binary
again (`State: Off` in `bt_session_capture` output), even though the
freshly staged runtime contained everything needed. The regression appeared
only after reboot — a running session kept the patched daemon until then,
which made it look like a runtime bug rather than a staging gap.

## Root Cause

Two installers had drifted apart. `stage.py` (the reproducible-build stager)
installs `com.unixnu.piano-bluetooth-path1.plist` into the LaunchDaemons
area as part of the bluetooth unit, but `tooling/userland/sync-runtime.sh`
— the faster developer refresh path that copies the runtime tree into the
rootfs — published the runtime directory (`/private/var/piano/bluetooth-path1`
via `install_tree`) without ever installing the LaunchDaemon plist or the
bootstrap script. After reboot, launchd found no daemon override and
fell back to the stock `bluetoothd`.

## Fix / Decision

`sync-runtime.sh` now installs the launch script and the
`com.unixnu.piano-bluetooth-path1.plist` alongside the runtime tree, so both
install paths produce the same post-reboot state. Decision: keep the two
installers rather than unify them — `sync-runtime.sh` stays the fast
copy-based refresh for development, `stage.py` stays the hash-pinned
reproducible path; the contract is that both must install the same plist
set, and the runtime publish step in `sync-runtime.sh` (`install_tree` into
`/private/var/piano/bluetooth-path1`) is the shared piece.

## Verification & Guardrails

- Reboot the persistent rootfs after a `sync-runtime.sh` run and confirm the
  patched daemon is active: session capture shows the PianoBluetooth banner
  and `State:` reporting the controller online, not stock `State: Off`.
- `python3 tools/check-oss-parity.py` verifies userland source paths exist;
  a renamed or dropped plist fails the `userland sources exist` check.
- Guardrail: any new unit file added to the bluetooth runtime must be added
  to both `stage.py`'s unit definition and `sync-runtime.sh`; treat the
  two lists as a set-equality contract.