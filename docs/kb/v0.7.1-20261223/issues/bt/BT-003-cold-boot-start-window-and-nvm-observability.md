# BT-003: Cold-boot start window and NVM observability

| Field | Value |
|---|---|
| ID | BT-003 |
| Subsystem | PianoBluetooth (controller bring-up) |
| Status | resolved |
| Target | 26C5035r on SM8750, WCN-class controller over HCI |
| Affected Files | tooling/native/piano-bluetooth/start-runtime.sh, tooling/native/piano-bluetooth/com.unixnu.piano-bluetooth-path1.plist, drivers/PianoBluetooth/PianoBluetooth.cpp |

## Symptom

Two bring-up problems: (1) on a cold boot the Bluetooth start helper
exits with code 1 on the first run — the controller is not ready within
the original wait window, so the daemon starts against a dead transport
until the next retry; (2) when range or reliability is poor, there is no
way to tell whether the cause is RF interference or a bad NVM image —
the driver logs neither the board identity nor the NVM file it loaded.

## Root Cause

1. The cold-boot window was 4 seconds: the controller's power-up and
   firmware handshake regularly exceed that on a cold start (disk-cold,
   no cached state), so the start helper's readiness check failed and
   exited 1 before the controller came up.
2. Observability gap: `PianoBluetooth` never reported which `boardId`
   it detected or which NVM file it loaded, and the platform carries a
   USB 3.2 5G PHY whose 2.4 GHz coexistence interference looks exactly
   like NVM corruption from the outside — with no boardId/NVM logging,
   the two causes are indistinguishable in the field.

## Fix / Decision

- Widen the cold-boot start window from 4 s to 15 s in
  `piano-bluetooth-start` — measured margin for the cold handshake; the
  first-run exit-1 disappears.
- Expose in `PianoBluetooth` logs: the actual detected `boardId` and
  the NVM filename loaded at bring-up, so field reports can separate
  USB 3.2 5G PHY 2.4 GHz interference (range-dependent, board healthy)
  from NVM fallback (board/NVM mismatch at any range).
- Decision: observability first — the interference-vs-NVM distinction is
  a measurement problem, and logging the identity resolves it without
  guessing.

## Verification & Guardrails

- Cold boot (`v0.7.1` with `4cb36c0` 15 s poll window + `af3c58c`
  `KeepAlive: { SuccessfulExit: false }`, `ThrottleInterval: 3`, and
  `/var/log/piano-bluetooth-start.log`): even when early boot hits
  `Bootstrap failed: 5`, LaunchDaemon retries cleanly after 3 s and
  brings up `bluetoothd` at the lockscreen (`stock services restarted on
  verified views`).
- IOReg reports `piano-bt-board-id` and `piano-bt-nvm = "gngbtnv20.b2e"`
  on every bring-up (`piano-bt-irq-active = Yes`, `resyncs = 0`).
- Guardrail: `test-start-runtime.py` pins the 15 s poll loop and
  `plutil -lint` / `plistlib` validates `com.unixnu.piano-bluetooth-path1.plist`.