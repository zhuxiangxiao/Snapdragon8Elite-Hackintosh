# POWER-001: SMC 0xb8 index errors, PerfPowerServices deny removal, thermal bridge

| Field | Value |
|---|---|
| ID | POWER-001 |
| Subsystem | Power management (SMC emulation, thermal policy) |
| Status | resolved |
| Target | 26C5035r on SM8750 |
| Affected Files | drivers/PianoSMC/Smc.h (cmd-8 path), configs/profiles/piano-120hz-v2.toml, tooling/native/piano-policy-agent/piano-policy-agent.sh, tooling/native/piano-status |

## Symptom

Three power-stack gaps: (1) `PerfPowerServices` — the daemon that reports
thermal pressure and power states to user space — was killed at boot by
the k27 exec-deny list, so thermal monitoring tooling found nothing to
read; (2) the SMC emulation's `kCmdKeyByIndex` (cmd-8) path had no
terminal error for out-of-range keys, so index probes from Apple
frameworks spun on ambiguous replies; (3) no user-visible surface for
charge limits and thermal state.

## Root Cause

1. The boot profile's `k27-deny-exec` list had grown to include
   `PerfPowerServices` during an earlier slimming pass; the daemon is
   needed for the thermal/power readout path even though nothing in the
   boot critical path requires it dead.
2. `Smc.h` cmd-8 answered index-range probes without a distinct terminal
   code, conflating "key not found" with "index out of range" — Apple
   framework callers probe by index and need an unambiguous stop.
3. Charge-threshold control existed as a raw CLI, with no panel and no
   policy bridging thermal events to charge behavior.

## Fix / Decision

- `Smc.h` cmd-8 (`kCmdKeyByIndex`) now terminates unconditionally with
  `0xb8` (key-index-range-error) for out-of-range probes, alongside the
  existing `kKeyNotFound = 0x84`.
- Boot profile `k27-deny-exec` reduced to
  `/usr/libexec/mobileactivationd,/usr/libexec/watchdogd` only —
  `PerfPowerServices` removed from the deny list so thermal reads work;
  the two remaining entries stay denied by decision.
- `piano-smc=2` in the profile selects the SM8750 SMC emulation mode.
- `tooling/native/piano-policy-agent/piano-policy-agent.sh` bridges
  thermal events one-way: it reads thermal state and adjusts charge
  behavior (deduplicated, single-direction — it never re-enables what the
  policy turned off), writing modes through
  `machdep.piano_policy_*` sysctls.
- `tooling/native/piano-status` provides the status-bar panel: charge
  limit display and control (via the charge-config CLI contract), thermal
  state, and it registers through the static trust cache like the other
  modified binaries.

## Verification & Guardrails

- `PerfPowerServices` runs after boot; thermal pressure readable from the
  panel and from standard tooling.
- SMC index probes outside the key table return `0xb8` deterministically
  (host test covers the enum).
- Guardrail: the policy bridge is one-way and deduplicated — any change
  must preserve both properties, or charge behavior can oscillate with
  thermal events.