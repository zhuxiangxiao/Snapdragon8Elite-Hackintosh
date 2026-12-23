# GPU-002: Metal V2 zero-translation architecture — PAC gates and firmware pins

| Field | Value |
|---|---|
| ID | GPU-002 |
| Subsystem | NativeAdrenoMetalV2 (zero-translation GPU stack) |
| Status | resolved (architecture + hard gates) |
| Target | Adreno 830 on SM8750, `piano-metal-v2-ws=1` |
| Affected Files | metal-v2 (bundle), drivers/PianoA830 (firmware surface), tooling/k27/coalesce-weak.py |

## Symptom

The Metal user-space stack needed an architecture decision with
enforceable boundaries, because two failure classes kept recurring in
review cycles: Objective-C exception constructs slipping into code that
runs under pointer-authentication constraints, and cycle-counter reads
from EL0 that the kernel side does not model.

## Root Cause

Native Metal V2 (`piano-metal-v2-ws=1`) is a zero-translation path: the
bundle talks to the Adreno 830 command stream directly instead of
translating Metal calls into a vendor shim, which removes the shim's
per-call overhead but also removes its buffering — the code runs close
to the hardware, so the constraints of that context are absolute:

1. **PAC / ObjC exceptions**: `@try/@catch/@finally` expand into
   landing-pad machinery that interacts badly with the authenticated
   call frames in this context; every occurrence is a latent fault.
2. **EL0 cycle counter**: `mrs ctr_el0` from user space reads a counter
   the kernel side never services for this path; the count must stay
   zero (`CTR_COUNT=0` contract) or reads fault or lie.
3. **Firmware symbol integrity**: the GPU firmware blob
   `gen80000_sqe.fw` (111,892 bytes) carries weak symbols that must
   coalesce correctly at link time — a silent weak/strong mix drops
   required entry points with no link error.

## Fix / Decision

- Architecture: zero translation, pinned by `piano-metal-v2-ws=1`; the
  bundle is deployed with the ownership/restricted-flag contract
  (tracked separately).
- Hard gates, enforced per change: zero new `@try/@catch/@finally`
  anywhere in the stack; zero EL0 `mrs ctr_el0` (the `CTR_COUNT=0`
  check); `gen80000_sqe.fw` at 111,892 bytes with its symbols validated
  by `tooling/k27/coalesce-weak.py` before the bundle is signed.
- Decision: keep the gates mechanical (scripts, not review discipline) —
  both failure classes had previously survived human review once each.

## Verification & Guardrails

- `python3 -m unittest discover -s tools/tests -q` covers the symbol
  coalescing checks.
- `tooling/k27/coalesce-weak.py` run as part of the kext chain; the
  firmware blob hash is pinned in the reproducible-build inventory.
- Guardrail: any new TU in the Metal stack must pass the no-exception
  and no-ctr_el0 scans before commit; the scans are part of the change
  gate, not a release audit.