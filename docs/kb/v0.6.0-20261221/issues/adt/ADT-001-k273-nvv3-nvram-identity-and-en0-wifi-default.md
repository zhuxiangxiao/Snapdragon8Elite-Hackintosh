# ADT-001: 27.3 Mac17,11 ADT identity — NVV3 nvram bank and en0 default

| Field | Value |
|---|---|
| ID | ADT-001 |
| Subsystem | Boot identity (ADT, NVRAM, machine.env) |
| Status | resolved |
| Target | macOS 27.3 (26C5035r) on SM8750, Mac17,11 ADT |
| Affected Files | tools/gen-identity.py, tools/check-kc-gates.py, tools/tests/test_identity_and_en0.py |

## Symptom

Boots on the 27.3 kext base failed identity validation until the ADT and
NVRAM contract was pinned: services that read the board identity (iServices
handshake paths, keychain continuity, Wi-Fi interface adoption) saw
either a missing NVV3 bank, a raw NVRAM dump where a validated bank was
expected, or an identity copied from another machine — each producing a
distinct post-boot failure with no build-time signal.

## Root Cause

The 27.3 boot requires a specific ADT property set and an NVRAM layout:

- **Required ADT properties**: `text-fixups`, `no-effaceable-storage`,
  `root-matching`, `piano-boot-args-ram` — the kernel and loader paths
  key off these; missing any one degrades boot silently or fails a
  later check.
- **NVRAM**: a CRC32-verified 64 KiB `NVV3` bank must be present, and
  `nvram-raw` must be 0 — a raw dump bypasses the bank's integrity
  path and breaks consumers that expect the verified layout.
- **Per-machine identity**: every install needs its own randomly
  generated identity (serial/MLB/MAC/UUID family); copying another
  machine's `machine.env` collides identity values and leaks the
  donor's identifiers.
- **Wi-Fi naming**: the wireless interface must be adopted as `en0` —
  downstream tools and the status panel hard-code the name.

## Fix / Decision

- `tools/gen-identity.py` generates a fresh per-machine identity into
  `config/machine.env`: values are random, format-only, never registered
  with Apple; the rule is never copy someone else's file and never
  publish yours.
- `tools/check-kc-gates.py` Gate 6A verifies all of the above on every
  packed image before boot: the 27.3 boot properties, text fixups,
  root matching, RAM boot-args, and the CRC-verified NVV3 bank with
  `nvram-raw = 0`.
- The `en0` adoption contract is enforced by the identity/en0 test and
  the Wi-Fi driver's interface naming path.

## Verification & Guardrails

- `python3 tools/check-kc-gates.py` — Gate 6A covers the ADT/NVRAM
  identity set; 6/6 ALL PASS before any boot.
- `python3 -m unittest discover -s tools/tests -q` includes
  `test_identity_and_en0.py` — green means the generator and the naming
  contract hold.
- Guardrail: a new image with a green baseline does not inherit the
  pass — Gate 6A runs per pack, and identity values are per install,
  never shared across machines or published.