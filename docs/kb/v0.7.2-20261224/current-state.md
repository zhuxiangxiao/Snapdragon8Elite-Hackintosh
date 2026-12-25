# v0.7.2 State Snapshot — 2026-12-24

Release snapshot for **v0.7.2** (tagged at `41f2368`, following v0.7.2-rc1 at
`c16787e`). Verified on the Debian cross-build chain and real hardware
(Xiaomi Pad 8 Pro 24 GB / 1 TB, macOS 27.3 `26C5035r`, 120 Hz RAM boot,
`check-kc-gates.py` 6/6 PASS). The live overview is
`docs/kb/current-state.md`.

## Release-cycle convergence (rc1 → v0.7.2)

The v0.7.2 cycle converged on real hardware through the internal iteration
line **rc1 → rc2 → rc4 → rc5** (iteration labels, not git tags; the recorded
git milestones are `c16787e` = `v0.7.2-rc1` → `41f2368` = `v0.7.2`). Every
RAM boot image in that range passed `check-kc-gates.py` 6/6 before each
`fastboot boot`, and the two big integrations — the 22.05 GiB HOB-FDT memory
adoption (PR #8) and the UFS 4.0 full-speed engine (PR #9) — landed as merge
commits `15d56e6` and `c54db12` before the tag.

## Resolved in v0.7.2 (4 issues)

- **BOOT-002** — live ABL FDT via the Mu-Silicium entry-arg HOB
  (`gSiliciumEntryArgHobGuid`), depth-32 / range-256 `DarwinMemParseAblFdt`,
  sweep-line adopted-window planning over `[0x880000000, 0xe00000000)` with a
  ≤16-holes fail-closed legacy-21g fallback, per-sub-run `DarwinFlush`
  (CTR_EL0 DminLine) + `MemorySizeActual` hole subtraction, and skipping
  reusable non-no-map CMA → **22.05 GiB usable on the 24 GB device**
  (`06c3d08`, `0146ec7`, `41d43b8`, `f88830e`, `15d56e6`).
- **STORAGE-001** — UFS 4.0 full-speed engine: stage-1 SMMU alignment fix,
  `armcpu_spi_mask` GIC SPI 297, deferred engine init, published write
  max-IO limits with iterative PRDT chunking, `kMaxPrds` 256 (stride 2048 →
  8192, data offset 8192 → 12288), `ufsBatchChunkBlocks` ≤1 MiB single-slot /
  1–4 MiB 512 KiB chunks / 4–8 MiB 1 MiB chunks with 8 parallel deliveries,
  new-page FUA drop + SYNCHRONIZE CACHE-then-FUA order, and the 31+1 slot
  async engine (`4294eb4`, `4222dff`, `fef96b1`, `c54db12`).
- **CAM-002** — zero-cert front + rear camera baked into the default Linux
  install chain (`build-linux-camera.py --with-tools --sysextd`),
  `darwin-a830-cc` as the default compiler with the `MACOS_SDK`/`LLVM_BIN`
  env contract, completed `CameraIsp.h`, host-test sync (maxFps 30,
  7-domain semantics), and single-segment PkgInfo/Resources paths
  (`21f1b1e`, `103b446`, `01d092c`, `0d9eb92`).
- **BUILD-004** — Linux full-parity staging + UniXNU ESP multiboot deployer,
  adaptive Data planning, the Debian-204 live-XNU zero-drift sync into the
  public patch series, 0078 hunk alignment, TrustCache-chain finalization,
  release unification, and the zero-Apple-ID CDN `MacOSX.sdk` fetch
  (`7700e71`, `26fbad4`, `4803f61`, `d537fe4`, `1f7a101`, `f7648b0`,
  `5779cd1`, `51d34ab`, `4f46fa2`, `6f1a24d`).

## Carried forward (2 issues)

- **GPU-005** (`in_progress`) — Electron/ANGLE partial rendering in QQ on
  Metal V2; `NM_V2_TRACE_UPLOAD=1` tracing continues to isolate.
- **DISPLAY-004** (`in_progress`) — PR #7 DMA4 hardware cursor reverted at
  `97d05d6`; real-device stutter isolation still pending, `piano-dpu-hwcursor=0`
  invariant held.