# KC-001: k27 native kexts — touch firmware identity and the six gates

| Field | Value |
|---|---|
| ID | KC-001 |
| Subsystem | Kernel extensions (k27 / 27.3 build) |
| Status | resolved (contract gated) |
| Target | macOS 27.3 (26C5035r) kext set on SM8750 |
| Affected Files | tools/check-kc-gates.py, k27 (PianoTouch, PianoVideo, PianoTouchFirmware sources) |

## Symptom

Two kext-build regressions nearly shipped: a "rebuild" of the touch kext
silently swapped in a stub touch-firmware object (864 bytes of empty
placeholders instead of the real 492,488-byte firmware shim), and a
`PianoVideo` change pushed a stack frame past the kernel's per-function
limit — both would have failed only on-device, after a full boot cycle.

## Root Cause

The kext set carries binaries whose identity is contractual: the touch
path needs the real `PianoTouchFirmware.o` (492,488 bytes) because the
touch controller validates the firmware shim's size and content, and an
864-byte stub passes the linker but fails at controller handshake. The
`PianoVideo` frame-size breach came from an inlined helper expanding a
stack local past `-Wframe-larger-than=2048` without any build-time check
enforcing it.

## Fix / Decision

Build redlines, enforced mechanically:

- `PianoTouch.o` is zero-touch: its SHA-256 is
  `2cb73b978b150d0547e7f1a9393ba9f27e018b98bf921518d2b45ac9009186e2` and
  must never change; the gate checks the hash, not just presence.
- Real touch firmware `PianoTouchFirmware.o` at 492,488 bytes — the gate
  rejects any pack containing the 864-byte stub.
- `PianoVideo` compiles with `-Wframe-larger-than=2048` and zero
  over-limit functions; a new frame budget breach fails the build.
- All of the above (plus image-level checks) are the six gates in
  `tools/check-kc-gates.py`: Gate 6A verifies 27.3 boot properties, text
  fixups, root matching, RAM boot-args, and a CRC-verified NVV3 nvram
  bank; Gate 6B diffs the FAT32 file list and ADT properties against the
  last booted golden image, failing on drift outside the per-machine
  allowlist.

## Verification & Guardrails

- `python3 tools/check-kc-gates.py` — 6/6 ALL PASS; with a new image:
  `--ram-img <new.img> --baseline-img <last-booted.img>`.
- The 29-descriptor kext build for 26C5035r is reproducible from the
  Debian chain; the descriptor list is part of the build config, not a
  manual step.
- Guardrail: the six gates run per image, before `fastboot boot`, with no
  exceptions; a green baseline does not carry over to a new pack.