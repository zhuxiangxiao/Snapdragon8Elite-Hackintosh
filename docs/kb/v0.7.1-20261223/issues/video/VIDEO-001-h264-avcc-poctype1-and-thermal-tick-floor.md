# VIDEO-001: H.264 pocType 1 + avcC handling, and the thermal tick floor

| Field | Value |
|---|---|
| ID | VIDEO-001 |
| Subsystem | PianoVideo (hardware decode path) |
| Status | resolved |
| Target | 26C5035r on SM8750, short-video and live-stream apps |
| Affected Files | drivers/PianoVideo PianoVideoAVC.h, vt_contract_host.cpp, PianoThermal.cpp |

## Symptom

Hardware decode failed on two common content classes: (1) Douyin-style
and live-stream H.264 streams rendered black or stalled — their SPS
carries `pocType == 1` and the parameter sets arrive in `avcC` wrapper
form the decoder path did not unwrap; (2) the thermal governor tick
could drop below a sane interval, letting the policy react faster than
the sensor loop intends.

## Root Cause

1. `pocType == 1` (thePictureOrderCount type using long-form references)
   is legal H.264 but absent from the decoder's picture-order handling;
   streams using it hit an unsupported branch. Separately, `avcC`-wrapped
   parameter sets (length-prefixed NALUs in the description record) were
   fed to the decoder as raw Annex-B, mis-parsing the first frames.
2. The thermal tick had no floor: under load the tick interval could
   collapse, making the governor's reactions jittery rather than
   smoothed.

## Fix / Decision

- `PianoVideoAVC.h`: handle `pocType == 1` and unwrap/apply `avcC`
  masks so wrapped parameter sets decode — verified against Douyin and
  live-stream content on the real device.
- `vt_contract_host.cpp`: contract host test extended to cover the two
  cases (poc type acceptance, avcC unwrapping) so a future refactor
  cannot silently drop them.
- `PianoThermal.cpp`: enforce a 4 ms floor on the thermal tick — the
  governor never samples faster than the floor regardless of load.
- Decision: extend the existing decoder path rather than add a second
  decode backend; both failures were missing spec coverage in the one
  path.

## Verification & Guardrails

- Real machine: Douyin feed and a live stream play with hardware decode
  (no software fallback); thermal readings stable under sustained load
  with the 4 ms floor holding.
- Host contract test green on the Debian chain.
- Guardrail: the avcC/poc handling is spec-required — the contract test
  is the regression lock; removing either case fails the suite.