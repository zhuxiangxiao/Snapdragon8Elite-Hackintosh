# GPU-003: A830 VA layout, slumber guard, and PM4 fence hardening

| Field | Value |
|---|---|
| ID | GPU-003 |
| Subsystem | PianoA830 (Adreno 830 kernel driver) |
| Status | resolved |
| Target | Adreno 830 on SM8750, 26C5035r |
| Affected Files | drivers/PianoA830/adreno830/A830Regs.h, drivers/PianoA830/adreno830/A830PowerState.cpp, drivers/PianoA830/adreno830/A830Irq.cpp |

## Symptom

Three GPU-stack instability classes on this controller: (1) virtual
address space assumptions that did not match the driver's actual client
layout produced faults under heavy window-server memory use; (2) after a
slumber cycle the GPU missed interrupts — the interrupt mask still held
the pre-slumber value and completion events were lost; (3) display
page-flips raced the command processor on PM4 fences, showing up as
intermittent torn or stale frames under load.

## Root Cause

1. **VA layout**: the driver's client VA map is partitioned with a
   512 GiB client end (`A830_GPU_VA_CLIENT_END_512G = 0x8000000000`,
   the macOS default, paged only) with the paged pool capped at 7168
   MiB and 32768 objects; a static assert pins the trap boundary above
   the client end. Code that assumed a different split broke under
   WindowServer's 63.5 GiB / normal-window 7 GiB usage.
2. **Slumber guard**: a full slumber needs the whole bring-up plus the
   CX restore, and the interrupt mask (`CX_MISC_INT_0_MASK`) must be
   re-established after wake — the guard path in the power-state code
   now treats every power cycle (slumber, IFPC switch) as a full
   bring-up and restores the mask rather than resuming in place.
3. **PM4 fences**: page-flip waits keyed on fence values the CP could
   still be updating; the fence handling was hardened to wait on a
   completed-submission boundary instead of an in-flight one.

## Fix / Decision

- VA contract documented and asserted in `A830Regs.h` (static asserts
  compile-time check the client-end/trap ordering); the 512 GiB /
  7168 MiB / 32768-object numbers are the measured working set, not
  tunables to improvise.
- `A830PowerState.cpp`: slumber and IFPC paths share one bring-up
  routine including the CX restore; the interrupt mask is rewritten
  after every cycle.
- Display path: zero-copy page-flip with PM4 fence waits on the
  hardened boundary; `NativeGopDisplay` consumes the flipped buffer
  without a copy pass.
- Decision: keep the caps as constants with static asserts rather than
  sysctl-tunable — every past regression came from a runtime change
  nobody re-validated.

## Verification & Guardrails

- Host tests on the Debian chain cover the power-state transition
  matrix (`run-a830-host-tests.py` family) and the fence waits.
- Real machine: sustained WindowServer load plus screen-off/on cycles
  show no missed interrupts (IRQ counters stay sane) and no torn flips.
- Guardrail: any change to the VA map, slumber path, or fence logic
  must re-run the host matrix and the IRQ-counter check; the static
  asserts are the compile-time backstop, not a substitute.