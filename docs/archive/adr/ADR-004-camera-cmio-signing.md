# ADR-004: Zero-Cert Linux `CMIOExtension` Delivery for Native Dual CSI Cameras

- **Status**: Accepted (Target: `v13.19`)
- **Date**: 2026-12-07
- **Deciders**: `piano-macos` maintainers

---

## Context

`PianoCamera` (rear Samsung `S5KJN1SQ03` + front OmniVision `OV32D40`, zero firmware blobs, shared `PianoMmVotes` with `PianoVideo`) is **already compiled and linked into the `v13.18` kernelcollection**, remaining inert only because `piano-camera=5` is omitted from boot args and the userspace tools are not staged.

However, macOS 27.3 forces an architectural choice for system-wide camera publication (`Photo Booth`, `FaceTime`, `QuickTime`, `Safari`, `Chrome`, `Zoom`):
- Legacy CoreMediaIO DAL plugins were removed in macOS 14.1+.
- Only `CMIOExtension` (SystemExtension) exposes cameras system-wide.
- Stock 27.3 `sysextd` enforces `anchor apple generic` + Apple Development/Developer ID OIDs even with SIP off and static trustcache (`package-camera.py:34-38`).
- `piano-macos` commits to a **100% glibc-Linux, zero-Xcode, open-source-reproducible build**.

---

## Decision

1. **Activate `PianoCamera` in `v13.19`** via `piano-camera=5 piano-camera-pattern=0` (early 16 MiB contiguous DMA reservation).
2. **Stage Linux-built CLI verifier `piano-camera-grab`** (ad-hoc + `com.unixnu.piano-camera.client` DER entitlement + static trustcache) as the immediate hardware acceptance gate (`sudo piano-camera-grab both`).
3. **Cross-compile `PianoCamera.app` + `com.unixnu.PianoCamera.Extension.systemextension` on Linux** (`arm64-apple-macos14.0` SDK + `ld64.lld` + extended `sign_macho_4k.py` with XML/DER entitlements + trustcache).
4. **Bypass Apple-cert blocker on 27.3 via version-locked `sysextd` `text_fixups` patch (Default)** + **optional `.p12` `rcodesign` B-TC support**:
   - Default (100% open-source zero-cert Linux build): patch `26C5035r` `sysextd`'s code-requirement validation (as a version-pinned `text_fixups` / overlay, matching `bluetoothd` precedent — never committing Apple binaries) to accept trustcached ad-hoc/self-signed `CMIOExtension`s.
   - Optional build flag (`PIANO_CAMERA_SIGN_P12`): allow contributors who export a free Apple ID Personal Team `.p12` to sign directly on Linux via `rcodesign` against unmodified stock `sysextd` ("B-TC").

---

## Consequences

- Any contributor can build working kernel + CLI + system-wide dual cameras purely on Linux without paid Apple Developer enrollment.
- Preserves strict separation from proprietary Apple binaries inside Git.
- Follow-up (`v13.20`): migrate `CameraIsp.h` CPU quad-average (`73–143 ms`) to Adreno 830 Metal compute for 1080p/1440p30 streaming.
