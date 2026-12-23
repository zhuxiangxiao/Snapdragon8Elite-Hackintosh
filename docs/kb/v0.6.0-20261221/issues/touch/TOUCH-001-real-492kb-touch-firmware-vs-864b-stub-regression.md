# TOUCH-001: Real 492 KB touch firmware vs the 864-byte stub regression

| Field | Value |
|---|---|
| ID | TOUCH-001 |
| Subsystem | PianoTouch (touch controller driver) |
| Status | resolved (gated) |
| Target | 26C5035r on SM8750, BOE + CSOT panel variants |
| Affected Files | k27 (PianoTouch, PianoTouchFirmware objects), tools/check-kc-gates.py |

## Symptom

A kext rebuild produced a kext set where the touchscreen was completely
dead — no pointer events at all, while every other input path worked.
The build itself succeeded with no warnings; the failure only appeared
on-device after a full boot cycle.

## Root Cause

The touch stack links two contractual objects:

1. `PianoTouch.o` — the golden driver object, protected by SHA-256
   `2cb73b978b150d0547e7f1a9393ba9f27e018b98bf921518d2b45ac9009186e2`;
   it must never be rebuilt, patched, or substituted.
2. `PianoTouchFirmware.o` — the firmware shim handed to the touch
   controller. The real object is **492,488 bytes** and carries the
   controller firmware symbols for both panel vendors (BOE and CSOT,
   6/6 firmware symbols checked into the KC build). A build path with a
   missing or stubbed input produced an **864-byte** object of `.quad 0`
   placeholders: the linker accepted it, the kext loaded, and the
   controller rejected the empty firmware at handshake — total input
   loss with a healthy-looking boot.

## Fix / Decision

- The gate suite now enforces both identities: `check-kc-gates.py`
  rejects any pack whose `PianoTouch.o` hash drifts from the golden
  value, and rejects any pack containing an 864-byte firmware stub in
  place of the real 492,488-byte object.
- The six real firmware symbols (BOE + CSOT) are part of the KC build
  inputs; the reproducible-build inventory pins them.
- Decision: protect by hash and size, not by review — the stub passed
  human review once already; only a mechanical check catches the next
  build-path regression.

## Verification & Guardrails

- `python3 tools/check-kc-gates.py` — 6/6 ALL PASS; the firmware-identity
  checks are among the six. With a new image:
  `--ram-img <new.img> --baseline-img <last-booted.img>`.
- Post-boot: touch works on both panel variants (pointer events present;
  the failure signature of the stub is total absence).
- Guardrail: any kext rebuild runs the gates before boot, no
  exceptions; a green baseline never carries over to a new pack.