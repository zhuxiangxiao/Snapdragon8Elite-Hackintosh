# NPU-001: Out-of-box Hexagon V79 CDSP/NPU, ANE Live Text & Copy Subject, fail-safe rollback, and platform-name=t8132 SiriTTS fix

| Field | Value |
|---|---|
| ID | NPU-001 |
| Subsystem | PianoCdsp / FastRPC / piano-npud / piano-aned / launchd / SiriTTS |
| Status | resolved |
| Target | 26C5035r on SM8750 (Xiaomi Pad 8 Pro 24 GB / 1 TB, stock ROM OS4.0.0 / OS4.0.5) |
| Affected Files | drivers/PianoCdsp/PianoCdspService.cpp, drivers/PianoCdsp/PianoCdspService.h, tooling/cdsp-npu/build.sh, tooling/cdsp-npu/ane_system/piano-ane-bootstrap.sh, tooling/cdsp-npu/ane_system/com.piano.npud.plist, tooling/cdsp-npu/ane_system/rollback-aned.sh, k27/patches/k273/0031-iokit-piano-ane-user-chip-id.patch |

## Symptom

1. Hexagon V79 CDSP / NPU and Apple Neural Engine (Live Text, Copy
   Subject) were not wired for out-of-box activation in the pure-Linux
   build and `launchd` chain.
2. When `IODeviceTree:/arm-io/ane` was published (`_ANEDeviceInfo.hasANE
   == true`), `SiriPreferenceExtension`, `assistantd`, `callservicesd`,
   and `axassetsd` crash-looped inside `SiriTTS.framework`'s
   `NeuralTTSUtils::is_ane_available()`.

## Root Cause

1. Boot-time `piano-cdsp=2` did not invoke `piano-cdsp-ctl boot` to
   publish `IODeviceTree:/arm-io/ane` or refresh `mediaanalysisd`.
2. `com.piano.npud.plist` combined `PathState` with `SuccessfulExit`
   under `KeepAlive` (OR semantics), causing 30 s restart loops on clean
   exit; early exits in `piano-ane-bootstrap.sh` needed cross-boot
   `disable system/com.piano.aned` rollback.
3. Missing `platform-name` on `IODeviceTree:/` and `compatible` on
   `IODeviceTree:/arm-io` caused `MGCopyAnswer("HardwarePlatform")` to
   return `NULL`, which `NeuralTTSUtils::is_ane_available()` passed
   directly to `CFStringCompare(NULL, ..., 0)`.

## Fix / Decision

- Integrated Hexagon V79 CDSP (2.11 GHz, 8 MiB VTCM, HMX 339+ GFLOPS),
  FastRPC overflow guards, `friend struct CdspCallGuard;`, XNU patch
  `0031`, and auto-probed `ld64.lld` / Hexagon `clang` in `build.sh`
  (`ae01ac7`, `7ef0f5b`, `7289625`, `2b1cf1e`).
- Wired `piano-npud` and fail-safe `piano-ane-bootstrap.sh` (`piano-aned`
  disabled by default, `KeepAlive = {SuccessfulExit: false}` only,
  rollback + `disable` on all four early exits) with `piano-cdsp-ctl
  boot` after `hmx=1` and `pkill -x mediaanalysisd` after
  `debug.piano_ane_chipid=1` (`79d397c`, `0b4bdce`, `38ce80d`).
- Updated `PianoCdspService.cpp::ensureAneDeviceTreeNode()` to
  idempotently publish `IODeviceTree:/` `platform-name=t8132` and
  `/arm-io` `compatible=arm-io,t8132` (`57ab762`).

## Verification & Guardrails

- Static contract tests cover `launchd` rollback ordering, `piano-cdsp-ctl
  boot` ordering, and `HardwarePlatform` DT property publishing.
- Verified live on dual Xiaomi Pad 8 Pro tablets (OS4.0.0 / OS4.0.5):
  Live Text & Copy Subject run on Hexagon V79 NPU with zero Siri /
  `assistantd` / `SiriPreferenceExtension` crashes.
