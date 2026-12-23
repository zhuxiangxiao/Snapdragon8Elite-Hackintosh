# BOOT-001: Piano boot contract — UniXNU layout, RAM-only boot, persist rules

| Field | Value |
|---|---|
| ID | BOOT-001 |
| Subsystem | Boot (UniXNU loader, boot-args, data persistence) |
| Status | resolved (contract documented and gated) |
| Target | Xiaomi Pad 8 Pro (SM8750, 24 GB / 1 TB), UniXNU bootloader |
| Affected Files | configs/profiles/piano-120hz-v2.toml, tooling/bootimg/build-ram-images.py, tooling/stage-boot-run.py |

## Symptom

Early bring-up burned boots repeatedly: flashing `boot_a`/`boot_b` instead
of temporary boot, restaging `scratch-data.img` and wiping persisted
identity, and building multi-mode DSI images when only the 120 Hz mode is
supported on this panel. Each failure mode cost a full reflash cycle and,
twice, a NVV3 identity regression.

## Root Cause

Three contracts were implicit rather than written down:

1. **Boot method.** This tablet's UniXNU loader consumes a RAM-booted
   image; `fastboot flash boot` writes a slot the loader does not read the
   same way and desynchronizes A/B state.
2. **Data persistence.** The install persists identity and user state on a
   dedicated partition driven by `data-persist=2` boot-arg plus a fixed
   seed; restaging `scratch-data.img` re-randomizes that identity and
   breaks trustcache and keychain continuity.
3. **Display modes.** The panel pipeline on this build is single-mode;
   a multi-mode image carries DSI slices the DPU never activates.

## Fix / Decision

The contract is now explicit and gated:

- **Never** `fastboot flash boot_a`/`boot_b` — always temporary boot with
  an explicit serial: `fastboot -s <serial> boot <img>`.
- **Never** restage `scratch-data.img` on a persistent install;
  `data-persist=2` and its seed are part of the boot-args contract.
- **RAM images build 120 Hz only**: the build profile carries
  `piano-dpu-modes=120` (see `configs/profiles/piano-120hz-v2.toml`), and
  firmware-addon assets are pulled with `PIANO_FW_ADDON=1` at pack time.
- Every packed RAM image must pass the six KC/image gates before it is
  booted: `python3 tools/check-kc-gates.py --ram-img <new.img>
  --baseline-img <last-booted.img>` (Gate 6A: 27.3 boot properties, text
  fixups, CRC-verified NVV3 nvram bank; Gate 6B: FAT32 file-list and ADT
  diff against the last booted golden image, drift outside the allowlist
  fails).

## Verification & Guardrails

- `python3 tools/check-kc-gates.py` — 6/6 ALL PASS before any `fastboot boot`.
- `python3 tools/check-piano-adt-invariants.py` — ADT property invariants.
- Post-boot: `nvram -p` shows the expected boot-args tail including
  `data-persist=2`, `piano-dpu-modes=120`, `piano-smc=2`.
- Guardrail: the 6/6 gate run is mandatory per image, not per release;
  a green baseline image does not excuse an untested new pack.