# GPU-006: Restore Metal V2 YCbCr 500..505 to Adreno 830 zero-copy HW bindBiPlanarYCbCr (fix neon-green live wallpaper & stutter)

| Field | Value |
|---|---|
| ID | GPU-006 |
| Subsystem | NativeAdrenoMetalV2 (Metal V2 userland GPU bundle) |
| Status | resolved |
| Target | 26C5035r on SM8750, Adreno 830 Native Metal V2 |
| Affected Files | metal-v2/NativeAdrenoMetalV2.mm, metal-v2/descriptors_a830.cpp, metal-v2/tests/ |

## Symptom

Dynamic/liquid wallpaper previews in System Settings rendered neon green
with cyan-white skies, and both lockscreen and desktop transitions
stuttered heavily while an animated wallpaper was active.

## Root Cause

Commit `2811b06` unconditionally intercepted Apple private YCbCr pixel
formats `500..505` (`YCBCR8/10_420_2P`) and ran an asynchronous software
conversion pass returning `RGB10A2Unorm`. QuartzCore still treated the
surface as YCbCr and ran a second YCbCr-to-RGB matrix pass (producing
neon-green output), while the async commit race in `_runConversion`
stalled `WindowServer`.

## Fix / Decision

- Restored `500..505` in `NativeAdrenoMetalV2.mm` to Adreno 830's native
  zero-copy hardware `bindBiPlanarYCbCr` (`PM4_A830_FMT_P010`) by default,
  keeping the conversion path opt-in behind `NM_V2_YCBCR_CONVERT=1` with
  synchronous inline commit in `_runConversion` and rate-limited
  `NM_V2_TRACE_UPLOAD=1` logging (`96adabf`).
- Added 64-byte `plane1_stride_bytes` alignment validation in
  `descriptors_a830.cpp` plus two Linux host tests (`pm4_a830_flex_test.cpp`
  and `test_ycbcr_params.cpp`).

## Verification & Guardrails

- Linux Stage 1 C++ host tests `pm4_a830_flex_test.cpp` and
  `test_ycbcr_params.cpp` PASS.
- Live dual-tablet verification (`CDHash 2caf3c1e...`): dynamic wallpaper
  ("Golden Gate Sunset") renders with accurate colors and smooth 120 Hz
  lockscreen/desktop motion on both tablets.
