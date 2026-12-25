# DISPLAY-006: Native System Settings auto-brightness toggle via PianoAlsService (IOHIDEventService) and CoreBrightness

| Field | Value |
|---|---|
| ID | DISPLAY-006 |
| Subsystem | PianoSensors / IOHIDEventService / CoreBrightness / Display Settings |
| Status | resolved |
| Target | 26C5035r on SM8750 (Xiaomi Pad 8 Pro 24 GB / 1 TB, stock ROM OS4.0.0 / OS4.0.5) |
| Affected Files | drivers/PianoSensors/PianoSensors.cpp, drivers/PianoSensors/SensorsLoad.h, drivers/PianoSensors/IOKit/hid/IOHIDEvent.h, drivers/PianoSensors/tools/make-sensor-pack.py, tooling/k27/kext/PianoSensors.json, tooling/k27/build-native-piano-sensors.sh, configs/profiles/piano-120hz-v2.toml |

## Symptom

Auto-brightness previously required enabling the manual boot argument
`piano-backlight-auto=1`, and macOS System Settings -> Displays did not
expose the native "Automatically adjust brightness" switch.

## Root Cause

`PianoSensors` lacked an `IOHIDEventService` ambient-light publisher
that `CoreBrightness` could bind to, so automatic backlight adjustments
had to be driven manually outside the native macOS display pipeline.
Sensor pack lookup also checked only the `esp` partition label and
missed dual-boot `sunuefi_esp` partitions.

## Fix / Decision

- Added `SL_PARTITION_ALT` (`sunuefi_esp`), `--ubuntu-dir` in
  `make-sensor-pack.py`, and automatic pack staging in
  `build-all-linux.sh` (`18ee4cc`).
- Added `PianoAlsService : IOHIDEventService`,
  `drivers/PianoSensors/IOKit/hid/IOHIDEvent.h`,
  `Sm8750AppsSmmuGuard`, `PianoSensors.json` `IOHIDFamily` / vtable
  metadata (`slots: 326`), and removed `piano-backlight-auto=1` from
  `piano-120hz-v2.toml` (`55b5bfa`).
- Added `-I inc-gfx -I storage-abi/include` to
  `tooling/k27/build-native-piano-sensors.sh` and parenthesized `rpc.c`
  for Linux `gcc -Werror=parentheses` (`7289625`, `2b1cf1e`).

## Verification & Guardrails

- Verified live on dual Xiaomi Pad 8 Pro tablets (OS4.0.0 / OS4.0.5)
  with each unit's own sensor pack: the native System Settings
  "Automatically adjust brightness" switch appears and responds to
  ambient light changes.
