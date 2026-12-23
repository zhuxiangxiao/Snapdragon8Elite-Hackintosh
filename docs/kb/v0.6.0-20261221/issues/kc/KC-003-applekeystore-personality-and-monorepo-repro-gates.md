# KC-003: AppleKeyStore personality stand-in and monorepo repro gates

| Field | Value |
|---|---|
| ID | KC-003 |
| Subsystem | Kernel extensions (k27) and release hygiene |
| Status | resolved |
| Target | macOS 27.3 (26C5035r) kext set, public monorepo |
| Affected Files | configs/k27-native-kexts.txt, configs/board.toml, tools/check-kc-gates.py, docs/reproducible-build/inventory.json, tools/repro-check.py |

## Symptom

Two systemic problems on the way to a public release: (1) the keychain
and secure-enclave stack deadlocked at boot because the platform's
`AppleKeyStore` personality resolution found no match — filevault-style
services hung waiting for a keystore that never initialized; (2) with
the repo going public, ad-hoc processes for provenance and reproducibility
produced drift: unpublished blobs, personal paths, and hash pins that no
longer matched the tree.

## Root Cause

1. `AppleKeyStore` dispatches on the platform's personality string; on
   this hardware the stock personality table has no entry, so the
   keystore never binds. The kext set needs a stand-in personality
   (`ARMPlatformStandIn` surface) that routes the resolution to the
   native keystore implementation before any service starts.
2. Pre-monorepo, build inputs lived in several trees with loose
   provenance notes; publishing required a single tree with mechanical
   proof that every binary and hash in the release is accounted for —
   manual checklists had already missed items twice.

## Fix / Decision

- The kext descriptor set (`configs/k27-native-kexts.txt`) plus
  `configs/board.toml` carry the `AppleKeyStore` personality
  stand-in; the boot order binds it before the services that resolve it.
- `tools/check-kc-gates.py` is the binary gate suite, Gates 1..6B:
  kext structure, signatures, the touch-firmware identity, boot
  properties, text fixups, and (6A/6B) image-level checks against the
  last booted golden baseline.
- Release hygiene is a closed loop: the monorepo decoupling kept
  upstream provenance as attribution only;
  `docs/reproducible-build/inventory.json` pins every external input
  hash; `python3 tools/repro-check.py --public` verifies the tree
  against those pins; the zero-leak scan and
  `check-oss-parity.py` guard the export.
- Decision: the inventory and the checker move together — a pin without
  a checker entry, or a checker entry without a pin, fails review.

## Verification & Guardrails

- `python3 tools/check-kc-gates.py` — 6/6 ALL PASS per image before
  boot.
- `python3 tools/repro-check.py --public` — all public source hashes
  match (currently 135/135).
- `python3 tools/check-oss-parity.py` — zero forbidden binaries, zero
  stale references, userland sources present.
- Guardrail: no push without the leak scan + repro-check + parity trio;
  the gates are per-change, not per-release.