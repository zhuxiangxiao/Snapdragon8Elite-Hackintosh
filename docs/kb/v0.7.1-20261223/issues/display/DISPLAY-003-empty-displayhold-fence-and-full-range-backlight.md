# DISPLAY-003: Empty DisplayHold fence coverage and full-range backlight

| Field | Value |
|---|---|
| ID | DISPLAY-003 |
| Subsystem | Display (NativeGopDisplay, DPU pacing) |
| Status | resolved |
| Target | 26C5035r on SM8750, dual-DSI 120 Hz panel |
| Affected Files | metal-v2 NativeGopDisplay (DisplayHold ring), drivers/PianoVideo or backlight header AndroidBrightness.h |

## Symptom

Frame pacing under-reported: the `clean-skip=2` skip-path hit rate
measured at 0% — every frame took the slow path even when the previous
presentation was clean, costing pacing headroom. Separately, the
brightness control surface only exposed a reduced brightness range,
missing the panel's full-range steps.

## Root Cause

1. `NativeGopDisplay` never published an empty `DisplayHold` ring-0
   fence: with no empty fence in the ring, the pacing logic could not
   prove the previous frame was idle, so the clean-skip branch never
   fired (0% hit rate).
2. `AndroidBrightness.h` lacked the `pa_full_*` helpers — the four
   full-range brightness entries that the panel's brightness curve
   actually needs were absent from the header surface.

## Fix / Decision

- Publish the empty `DisplayHold` ring-0 fence in `NativeGopDisplay` so
  the pacing check can observe an idle ring; measured result: the
  `clean-skip=2` hit rate goes 0% → 99.8% under normal desktop use.
- Add back the four `pa_full_*` full-range brightness helpers in
  `AndroidBrightness.h`.
- Decision: keep `clean-skip=2` as the profile value (unchanged); the
  fix is fence publication, not a pacing-parameter change.

## Verification & Guardrails

- Real machine: pacing counter shows ≥99% clean-skip hits under steady
  desktop load (the 0% baseline is the regression signature).
- Brightness: all four full-range steps settable and reflected on the
  panel.
- Guardrail: the empty-fence publication is a pacing contract — removing
  it silently degrades to the slow path with no error, so the hit-rate
  measurement is the regression test.