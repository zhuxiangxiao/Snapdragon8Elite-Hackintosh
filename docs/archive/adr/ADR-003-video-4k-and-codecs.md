# ADR-003: Unlocking 2K/4K Video Hardware Decode (`HEVC`/`AVC`/`VP9`) & AV1 Gating

- **Status**: Accepted (Target: `v13.19`)
- **Date**: 2026-12-07
- **Deciders**: `piano-macos` maintainers

---

## Context

Live `VideoToolbox` probing on `v13.18` (`com5_video_codecs_v1318.txt`) established:
- `VTIsHardwareDecodeSupported` returns `true` ONLY for `avc1` and `hvc1`, and `false` for `hev1`, `vp09`, `av01`, `vp08`, `mp4v`, `apcn`, `apch`.
- Even `avc1` and `hvc1` are hard-capped at **1920×1080** (`PianoVideoAVC.h:82,99` L4.2 + `refs <= 4`; `PianoVideoCodec.h:10` L4.0/120), while `PianoVideoVTHost.cpp:735-750` hides `hvc1` from `com.apple.WebKit` because Safari failed without fallback when the 1080p cap rejected 4K HEVC.
- Meanwhile, the **684 MiB mixed HEVC arena** (`ram16g-hevc1`) already passed 24/24 golden 4K Main10 P010 frames (including cold reopen) on `piano`, and `UniXNU-sheng` already proved **4K60 10-bit `vp09` (VP9)** end-to-end through macOS 27.3 `AppleVideoToolboxParavirtualizationDriver` (`VTPV`) — while SM8750 Ubuntu already decodes 4K VP9 on `vpu35_4v.mbn`.
- On AV1 (`av01`), Ubuntu `piano` uses software decode because Xiaomi's signed `vpu35_4v.mbn` failed at submit in third-party tests (`docs/drivers/video.md:50-51`), and `VTPV`'s acceptance of `av01` from `decs` on macOS 27.3 is untested.

---

## Decision

Execute a three-tier video plan inside `v13.19` alongside hot-path CPU optimization:

1. **Tier 1 — Enable 2K/4K `hvc1`/`hev1` & `avc1` + Safari HEVC**:
   - Wire the verified 684 MiB mixed HEVC arena into VT mode; raise `PianoVideoCodec.h` caps to `3840x2160` / Level 6.1 (`183`); accept `hev1` alongside `hvc1` and SEI arrays in `hvcC`.
   - Remove the `!webkit` HEVC hide in `PianoVideoVTHost.cpp` once 4K HEVC admission is active.
   - Widen `PianoVideoAVC.h` geometry above 1080p and `refs <= 16` / `maxDpb <= 16`.
2. **Tier 2 — Port 4K `vp09` (VP9) from `reference/UniXNU-sheng`**:
   - Port `vp09` advertisement (`decs`/`dcap`), `vpcC` parser, `HFI_CODEC_DECODE_VP9`, PSC list, VPU35 buffer sizing, and `NOSHOW` (`0x40`) handling (`VtHost.cpp` / `IrisSession.c`).
3. **Tier 3 — Empirical Gate A + Gate B for `av01` (AV1)**:
   - **Gate A (~1 day)**: Test stub `av01` registration in `VTPV` `decs`/`dcap` to verify whether macOS 27.3 `ParavirtualizedVideoDecoder` flips `VTIsHardwareDecodeSupported('av01')` to `true` and sends `dsta`/`dfrm`.
   - **Gate B**: Run a single-frame V4-style kernel submit (`HFI_CODEC_DECODE_AV1`, `HFI_BUFFER_PARTIAL_DATA`, AV1 HFI properties) against `vpu35_4v.mbn`. Only wire `VTPV` AV1 if **both** gates pass; otherwise document AV1 as firmware-blocked CPU `dav1d`.
4. **Hot-Path Performance**: Replace Write-Combine uncached CPU `memcpy` + per-frame `createMappingInTask`/TLB shootdown + per-frame double SHA-256 + 1,000+ `IOLog`/s in `PianoVideo` / `PianoVideoVTHost`.

---

## Consequences

- Real-world 2K/4K streaming (`MP4` H.264/HEVC `hvc1`/`hev1`, YouTube/Bilibili VP9) shifts from `VTDecoderXPCService` software decode onto Iris hardware while lowering `kernel_task` overhead.
- AV1 investment is strictly gated on empirical hardware/protocol proof rather than speculative full-stack plumbing.
