# AUDIO-002: Bit-bang I2C retry, SCL recovery, and the PWRCTRL register fix

| Field | Value |
|---|---|
| ID | AUDIO-002 |
| Subsystem | PianoAudio (bit-bang I2C amp control) |
| Status | resolved |
| Target | 26C5035r on SM8750, fs19xx amp over bit-bang I2C |
| Affected Files | drivers/PianoAudio/BitI2c.h, drivers/PianoAudio/Fs19xx.h, drivers/PianoAudio/AudioBoard.cpp, drivers/PianoAudio/tests/timing_host.c |

## Symptom

Two amp-control failures: (1) intermittent I2C transactions to the amp
failed on transient NACKs with no recovery, and a stuck-low SCL line
wedged the bus; (2) a soft-reset path wrote the wrong register — it
targeted raw register `0x09` instead of the power-control register, so
the reset silently skipped the actual power control.

## Root Cause

1. The bit-bang I2C layer treated every NACK as fatal and had no SCL
   recovery: a transient bus contention (common on bit-bang lines with
   pull-up margins) left the transaction failed and, in the stuck-SCL
   case, the bus unusable until reboot.
2. The soft-reset sequence referenced register `0x09` by raw number
   where the intent was `FS19XX_REG_PWRCTRL` (`0x10u`) — a wrong-constant
   bug: the write succeeded (some register accepted it) but the power
   control was never reset, so the amp kept stale power state across a
   logical reset.

## Fix / Decision

- `BitI2c.h`: add transient NACK retry and an SCL recovery sequence
  (clock the line high until released, then re-issue) before declaring
  a transaction failed.
- `AudioBoard.cpp`: correct the soft-reset target from `0x09` to
  `FS19XX_REG_PWRCTRL` (`0x10u`) — a substantive bug fix, not a
  refactor; the named constant replaces the magic number so the class
  of error cannot recur silently.
- Add host unit tests covering the retry path and the reset target.
- Decision: retry bounds stay tight (bounded attempts, then fail) —
  unbounded retry on a bit-bang bus can livelock the audio thread.

## Verification & Guardrails

- Host tests on the Debian chain: NACK-retry and reset-target tests
  green (`python3 -m unittest discover -s tools/tests -q` covers the
  Python-side suite; C host tests run on the build chain).
- Real machine: amp survives bus contention (no wedged SCL after
  repeated hot-unplug of the codec path) and soft reset actually
  reprograms power control (measured by register readback).
- Guardrail: register targets in the amp driver use named constants
  only — raw-number writes are review-reject material.