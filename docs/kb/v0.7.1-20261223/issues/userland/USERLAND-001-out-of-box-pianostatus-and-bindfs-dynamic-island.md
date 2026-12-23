# USERLAND-001: Out-of-box PianoStatus and bindfs dynamic-island overlay

| Field | Value |
|---|---|
| ID | USERLAND-001 |
| Subsystem | userland distribution (sync-runtime, status panel, island overlay) |
| Status | resolved |
| Target | Public repo consumers, fresh installs on 26C5035r |
| Affected Files | tooling/userland/sync-runtime.sh, tooling/native/piano-status/, tooling/native/dynamic-island/ |

## Symptom

A fresh public-repo install does not get the complete experience: the
status-bar panel agent (`PianoStatus.app`) is built but not wired into
the standard userland install path, and the dynamic-island geometry fix
for 26C5035r requires a manual re-pin workflow — community users get a
working system but not the polished one, with no documented one-step
route.

## Root Cause

Two distribution gaps: (1) `sync-runtime.sh` (and the build chain behind
it) does not install or build `PianoStatus.app`, so the panel only exists
on machines where it was staged manually; (2) the island re-pin
workflow (locate → re-pin → re-sign → trust append) runs against the
local system image and has no reproducible, consumer-runnable path —
doing it "properly" would mean shipping Apple binaries, which the repo
policy forbids.

## Fix / Decision

- Wire `PianoStatus.app` into `sync-runtime.sh` and the build chain:
  build via the existing cross-chain script, install as the Aqua
  LaunchAgents unit, zero manual steps for a community installer.
- Implement the 26C5035r dynamic-island fix as a pre-login overlay via
  `bindfs`: the corrected agent is produced on demand from the consumer's
  own system image (the documented workflow), overlaid at login — no
  Apple binary enters the repo, no system-volume modification is
  required, and the overlay disappears when the mount does.
- Decision: overlay over patching the system volume — bindfs keeps the
  install reversible and the repo binary-clean; the alternative (writing
  into the system image) was rejected for both policy and recoverability.

## Verification & Guardrails

- Fresh-install check: after a standard install, the status panel runs
  (menu bar item present) with no manual staging; the island overlay
  applies at login from a clean system image and reverts on unmount.
- `python3 tools/check-oss-parity.py` and the zero-leak scan stay green
  (no binaries added to the tree).
- Guardrail: the overlay must be produced from the consumer's own image
  — the repo ships the workflow, never the artifact.