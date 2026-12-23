# TASK-TESTKIT-001 — generic test image feasibility (read-only)

Date: 2026-12-20. Scope: fresh Xiaomi Pad 8 Pro units that have never had
macOS installed. 120 Hz only. No Debian, build, or tablet changes were
made for this study.

## Verdict: FEASIBLE — volatile RAM boot, no UFS writes

A fresh device can boot to the desktop with `fastboot boot` alone,
`data-persist=0`, volatile Data, and the seed disk unpacked into RAM.
Nothing is written to UFS (Android, userdata, or any partition is
untouched). The only prerequisite that destroys data is the one-time
Xiaomi bootloader unlock, which is independent of this image.

## 1. No-write boot path (evidence)

- `tooling/bootimg/build-ram-images.py`: `check_store_size` (the guard
  that refuses unknown `native-ufs-root-part` layouts) runs **only**
  when `mode == '2'` (`build-ram-images.py:323-324`). With
  `PIANO_DATA_PERSIST=0` the guard is skipped entirely, the store is
  never opened, and `data_store_args` records "leaves the store alone
  and Data is volatile".
- `docs/data-store.md` (Debian): volatile mode uses `VolatileDisk.h` —
  seed pages written into RAM (2 MiB directory + 4 KiB leaves), gone at
  next boot. Attended `data-persist=0` runs on 2026-11-11/12 reached
  login with Finder/Dock/Terminal (logs/usb-console). The root fs is
  the seed disk (DBRDISK1 `scratch-data.img`) unpacked into RAM by
  NativeRamBlock; no UFS root partition is required.
- The fix14-21g combination (`native-ufs-root-part=macos` +
  `data-store-lba=117005114` + `data-persist=2`) is **not** needed for a
  fresh device: it resumes an already-laid-out store on the owner's
  unit. A test profile drops the `macos` part and the LBA binding and
  uses `data-persist=0`.
- Same volatile design upstream: `yzddmr6/onepluspad-2pro-macos`
  `drivers/common/ramblock/VolatileDisk.h`; `UniXNU/UniXNU` device docs
  describe `data-persist=0` boots. No upstream issue reports a
  `data-persist=0` desktop failure.

**UFS writes are therefore avoidable.** If a future test ever needs
persistence, the only write path is the ESP/store layout work
(`tooling/persist/build-esp.py`, `maint-session.py`) — out of scope for
the test image and destructive to Android/userdata if misapplied. The
test profile must never set `data-persist=2`, `--replace-data`, or
`PIANO_DATA_STORE_RELAYOUT=1`.

## 2. gen-identity.py port plan

Source: `reference/Snapdragon-Hackintosh/tools/gen-identity.py`
(MIT, Copyright (c) 2026 sqlsec and the Snapdragon Hackintosh
contributors; local copy at commit `f3b09b64…`). It generates, into
`config/machine.env` (0600, git-ignored):

| Field | Format | Piano injection point |
|---|---|---|
| `X1E_SERIAL` | 10 chars, vowel/look-alike-free alphabet | `configs/k27-adt.toml` `["adt"."root"."string"] "serial-number"` (currently placeholder `DVMPIANO001`) via `make-piano-adt.py --identity` overlay |
| `X1E_MLB` | 17 chars | No current piano injection point: MLB is not set in `k27-adt.toml`/`set-identity.py` overlays. Add as a `["product"."string"]` / root property only if a consumer is found; otherwise record in `machine.env` and skip. |
| `X1E_ECID` | 56-bit hex | No current piano injection point (ECID is a hardware property; piano's ADT does not carry one). Record only; do not invent a property. |
| `X1E_MAC_PREFIX` | 4 bytes, locally administered, unicast | `["adt"."chosen"] "mac-address-wifi0"` (6 bytes: prefix + 2 random suffix bytes), validated by `tooling/adt/check-syscfg.py`. BT MAC: derive a second address from the same prefix (+1 in the last octet) or generate independently — piano currently has no BT-MAC injection point (PianoBluetooth uses the device's own radio identity); record the plan, do not set it blindly. |

Extra piano fields: platform UUID (`owner-systemos-uuid` in
`["adt"."chosen"]` is currently a fixed VM-era value
`8846FE78-…`) — generate a fresh UUID per copy; ROM is not a field.
The ADT "invariant gate" is the identity-marking discipline, not a
value pin: `tooling/adt/set-identity.py` marks outputs
`unixnu-identity = NAME`, and `build-esp.py` refuses marked ADTs unless
`PIANO_IDENTITY_INSTALL=1`. For test images (RAM boot only), the gate
already permits per-copy identities; the owner's real values stay in
the uncommitted `local/identity.json` (per PLAN §2, class C). Porting
must add a `gen-identity.py` variant that writes `config/machine.env`
(0600) and a build step that reads it into the ADT overlay — never
commit `machine.env`.

**Sharing vs per-copy identity:** generate one per copy (as X1
recommends). Sharing one virtual identity across teammates risks
iCloud/App Store account conflicts, duplicate UDIDs, and LAN MAC
collisions. Random-but-format-correct values are not registered with
Apple; iCloud/App Store sign-in with a virtual identity is expected to
work as on any unregistered Mac, but account activation and
SecureToken flows are untested on piano and must be smoke-tested.
**Attribution:** the ported generator must keep the MIT header and
credit sqlsec / Snapdragon Hackintosh contributors; the license text
must accompany the port.

## 3. ROM compatibility (OS3.0.303.0 / OS4.0.5)

| Aspect | OS3.0.303.0.WPYCNXM | OS4.0.5 (user-provided 2026-12-20) |
|---|---|---|
| Evidence in code | Pinned everywhere: `skills/install-piano-macos/SKILL.md`, `docs/drivers/sensors.md` (66 ODM/vendor files), `artifacts/ARTIFACTS.md` (FD B DXEs from OS3.0.303), `piano-gpu-firmware.json` ("stock OS3.0.303.0.WPYCNXM") | **No code, pin, or log references OS4.0.5.** Unverified. |
| `fastboot boot` interface | ABL fastboot on slot A (documented requirement, same as Ubuntu project) | Assumed same ABL interface; **needs real-device check** |
| DTB / ADT inputs | `dts/piano.dts` + `sm8750.dtsi` from `UniXNU-sm8750-common`; FD A with piano-uefi DXEs | Same inputs expected; **needs real-device check** (partition layout / XBL changes possible) |
| GPU/DSP firmware | Embedded in PianoA830 from `unit-fw` (extracted from stock vendor/odm partitions) — **independent of the tester's ROM** (SKILL: "the same on every unit of OS3.0.303") | Firmware independence still holds by construction (embedded), but **OS4.0.5 partition contents may differ**; verify `gen80000_*` pins against an OS4.0.5 unit before shipping |
| Wi-Fi `board.bin` | Per-region, locked | Per-region; **needs real-device check** |
| Sensor pack | 66 files of OS3.0.303 | **Needs real-device check** (pack is class C, per-unit) |

Prerequisites for every tester: Xiaomi bootloader unlock (one-time;
**wipes Android data** — warn explicitly), fastboot drivers, stock ROM
OS3.0.303.0.WPYCNXM on slot A (OS4.0.5 untested), USB-C fastboot cable.

## 4. Risks

- **Unlock wipe** is the only destructive step and is unavoidable for
  any `fastboot boot` flow; communicate before the tester starts.
- **Volatile Data**: every boot starts fresh (no persistence, no
  login persistence). Testers must expect a clean login each time.
- **Identity**: virtual serial/MLB/MAC are format-only; iCloud/App
  Store activation and SecureToken are untested on piano.
- **OS4.0.5**: no evidence in the tree; shipping on OS4.0.5 without a
  device check risks ABL/partition/firmware mismatches.
- **GPU firmware pins**: `gen80000_sqe.fw` pin is already stale vs the
  on-disk file (see inventory gap); do not "fix" it silently in the
  test profile.

## 5. Build parameters (test profile, proposed)

- Profile: `testkit-120hz` (new; 120 Hz only).
- `PIANO_DATA_PERSIST=0`, `data-persist=0`; no `native-ufs-root-part`,
  no `data-store-lba`, no `data-persist=2`, no RELAYOUT/`--replace-data`.
- Seed: pinned base seed `8ce07faa…` (byte-identical, unmodified);
  trustcache: base + test bundle CDHash module.
- Identity: per-copy `config/machine.env` from ported `gen-identity.py`
  (0600), injected via ADT overlay; platform UUID generated per copy.
- FD: `piano-uefi-A-bundled.fd` (946982d6…); ADT: `make-piano-adt.py`
  with identity overlay; KC: fix14-21g KC (or the candidate KC once
  accepted); kernel: fix13 `2d8ad7fd…` (or next accepted kernel).
- Delivery: `fastboot boot <img>` only; no ESP/flash writes.

## 6. What still needs a real device

1. OS4.0.5 unit: ABL fastboot boot, partition layout, `gen80000_*`
   firmware presence/pins, Wi-Fi `board.bin`, sensor pack.
2. Fresh (never-macOS) OS3.0.303 unit: full `data-persist=0` boot to
   desktop, Wi-Fi/BT with generated MACs, iCloud/App Store sign-in
   attempt with a virtual identity.


## Addendum (Lead, 2026-12-20 08:32)

The user confirmed that their own tablet runs stock **OS4.0.5**, and fix14-21g RAM-boots and runs on it. OS4.0.5 is therefore verified on a real device: ABL, `fastboot boot` and the partition layout are compatible. The `OS3.0.303.0.WPYCNXM` entries in the code are only the source version of the embedded GPU firmware and sensor files, not a ROM requirement for testers. The test package supports both OS3.0.303.0 and OS4.0.5. First-time testers on OS3.0.303.0 are still asked to report back.
