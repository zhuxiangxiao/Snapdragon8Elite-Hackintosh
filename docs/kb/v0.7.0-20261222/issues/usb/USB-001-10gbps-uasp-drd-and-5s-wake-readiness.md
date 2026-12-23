# USB-001: 10 Gbps UASP DRD host and the 5-second wake-readiness window

| Field | Value |
|---|---|
| ID | USB-001 |
| Subsystem | USB host (PianoUsbHost, xhci) |
| Status | resolved (verified on real hardware) |
| Target | 26C5035r, USB-C port (DRD controller) |
| Affected Files | drivers/PianoUsbHost/PianoUsbHost.cpp, README (USB host verification section) |

## Symptom

Two USB-host gaps: the Type-C port behaved single-role in practice (host
mode worked, device mode did not coexist cleanly), and after a wake
transition an attached UASP storage device frequently failed to enumerate
in time — `IOPMrootDomain` declared the port not ready and the loan of
the port to the host stack timed out.

## Root Cause

1. The controller is dual-role (DRD) but the role handoff path had not
   been exercised end to end; orientation, role, and vbus state were
   tracked but the handoff contract was incomplete.
2. The wake-readiness window was too short: after a sleep/wake
   transition the port needs time to re-train, and the old 1000 ms
   deadline expired mid-training, so `IOPMrootDomain` saw a not-ready
   port and the host loan failed with an `apple-run` style timeout.

## Fix / Decision

- Completed the DRD contract: role/orientation/vbus tracking plus the
  handoff path, verified with USB-C 10 Gbps links and UASP storage on
  real hardware (README records the verified status).
- Widened the wake-readiness window in `PianoUsbHost.cpp` from 1000 ms to
  5000 ms (`readyEnd = nowMs() + 5000`), bounded still by the host loan
  deadline (default 25 s). Decision: 5000 ms is the measured minimum that
  covers worst-case re-training on this controller with margin; going
  higher delays genuine failure detection without benefit.
- The host loan keeps its existing property surface (ucsi/port/
  orientation/role/role-why/vbus/handoff/nub) — the status panel's USB
  row reads `piano-usbhost-last-step`, which stays dormant (row hidden)
  until the property is published.

## Verification & Guardrails

- Real-hardware check: attach a UASP enclosure over a 10 Gbps cable,
  sleep, wake — storage enumerates without a timeout error; DRD swaps
  both directions.
- `python3 tools/check-kc-gates.py` before any boot carrying kext
  changes.
- Guardrail: the readiness window is a measured constant — changing it
  requires re-running the sleep/wake enumeration test at both the old
  and new values, not a judgment call.