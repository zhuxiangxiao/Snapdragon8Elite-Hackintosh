# CAM-002: Zero-cert front + rear camera baked into the default Linux install chain

| Field | Value |
|---|---|
| ID | CAM-002 |
| Subsystem | PianoCamera / Linux build chain |
| Status | resolved |
| Target | 26C5035r on SM8750, pure-glibc-Linux host build, macOS 27.3 userland |
| Affected Files | tooling/camera/extension/build-linux-camera.py, metal-v2/bin/darwin-a830-cc, drivers/PianoCamera/CameraIsp.h, drivers/PianoCamera/tests/camera_host.cpp, drivers/PianoCamera/tests/run-camera-host.sh, tooling/k27/build-native-piano-camera.sh |

## Symptom

The front + rear camera stack only built through manual, maintainer-side
invocations: the Linux chain never produced a signed camera sysext by
default, the compiler wrapper defaulted to host clang instead of the
`darwin-a830-cc` cross contract, `CameraIsp.h` was missing symbols the
camera sources referenced, and the staged bundle broke on multi-segment
PkgInfo/Resources layouts.

## Root Cause

Four gaps between the camera sources and the default install chain: (1)
`build-linux-camera.py` was not wired into the default chain with
`--with-tools --sysextd`; (2) `darwin-a830-cc` did not enforce the
`MACOS_SDK` / `LLVM_BIN` env contract, so stage compiles silently fell back
to the wrong toolchain; (3) `CameraIsp.h` was incomplete for the merged
camera semantics; (4) the staging path assumed a single-segment bundle.

## Fix / Decision

- Bake the zero-cert front + rear camera into the default Linux install
  chain (`build-linux-camera.py --with-tools --sysextd`) (`21f1b1e`).
- Route the Linux camera build through `darwin-a830-cc` with the
  `MACOS_SDK`/`LLVM_BIN` env contract and complete `CameraIsp.h`
  (`103b446`).
- Sync the host tests to the merged camera semantics: `maxFps` 30 and the
  7-domain capture semantics (`01d092c`).
- Allow safe single-segment camera bundle PkgInfo and Resources paths in
  staging (`0d9eb92`).
- Rejected: keeping the camera build as an opt-in specialist step — the
  zero-cert path needs no provisioning, so default-chain inclusion is the
  only way fresh clones get a working camera.

## Verification & Guardrails

- Debian-204 real build of the camera chain exits RC=0 through the default
  install path.
- `./drivers/PianoCamera/tests/run-camera-host.sh` (camera_host.cpp,
  cam_switch_privacy_host.cpp, stream-lifecycle stress) green in CI
  `linux-host-tests`.
- `tooling/k27/build-native-piano-camera.sh` check + header verification
  stays the entry point for manual re-bakes.