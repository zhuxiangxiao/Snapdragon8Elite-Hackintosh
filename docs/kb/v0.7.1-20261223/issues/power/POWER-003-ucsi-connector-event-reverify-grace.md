# POWER-003: UCSI connector-event re-verification grace window

| Field | Value |
|---|---|
| ID | POWER-003 |
| Subsystem | PianoPower (UCSI contract state machine) |
| Status | resolved |
| Target | 26C5035r on SM8750, 5 V USB-C PD & 9 V wall chargers |
| Affected Files | drivers/PianoPower/ChargeContract.h, drivers/PianoPower/tests/contract_host.cpp, drivers/PianoPower/tests/contract_link_host.cpp |

## Symptom

On real hardware with a USB-C PD source attached, transient UCSI
`connector_event` notifications (where the negotiated PD status did not
change) cleared `ContractValid` immediately on the first notify beat,
dropping the live contract and preventing steady charging.

## Root Cause

`ChargeContract.h` unconditionally cleared `valid` when handling a CCI
connector-change bit before re-reading status, short-circuiting the
bounded re-verification grace window. A naive top-level relaxation on
`notify_pending` instead broke the pre-CCI `notify_hold` invariant in
`ChargePolicy.c` (`T-14b` in `contract_link_host.cpp`).

## Fix / Decision

- `c00192c` + `6e4daf1` + `338a273`: keep the contract valid across a
  bounded (`<= 500 ms`, `<= 2` retries) re-verification window strictly
  scoped to post-CCI `connector_event`, without blindly clearing `valid`
  on CCI receipt and while keeping pre-CCI `!notify_pending` strict so
  `T-14b` `notify_hold` stays intact; clear grace state on both
  `publish` and `fail` paths.
- `7ff7a8e` + `6e4daf1`: add unit tests covering Stage-3 disconnect
  immediate invalidation, transient change retry exhaustion, and
  end-to-end Verify/Ack same-tick freshness.

## Verification & Guardrails

- Dual-compiler Debian host tests (GCC 16 + Clang 23): `contract_host`,
  `contract_link_host` (including `T-14b`), and `cp_session_host`
  (847 checks) all pass with zero warnings.
- Real machine (`v0.7.1`): `ContractValid=1`, `ContractStatusValid=1`,
  `5000 mV / 3000 mA`, `AppliedICL=ICLReadback=1500/2000`,
  `ContractError=0`, `ContractFailures=0`, `ContractTimeouts=0`,
  `UCSIQuarantined=0`.
- Guardrail: `T-14b` (`notify_hold`) and the post-CCI Verify/Ack test
  in `contract_host.cpp` must remain green together.
