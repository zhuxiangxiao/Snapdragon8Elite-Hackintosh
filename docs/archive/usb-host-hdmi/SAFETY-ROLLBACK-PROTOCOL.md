# USB-C Host + Alt-Mode Safety & Rollback Protocol (`piano` / SM8750 / macOS 27.3)

This document defines the mandatory safety boundaries, four-layer dead-man protection model, attended bring-up ladder, telemetry capture, and zero-brick rollback rules for bringing up USB Host, C1 UCSI DR-Swap, and DisplayPort Alt-Mode (Pin C/E DP4 & Pin D DP2+USB3) on Xiaomi Pad 8 Pro (`piano`).

---

## 1. Non-Negotiable Hardware & Persistence Rules

1. **RAM-Boot Only (`fastboot boot`, NEVER `fastboot flash`)**
   - Always test new kernels/kexts strictly via `fastboot -s <serial> boot <image_path>` (or `tools/windows/ram_boot.ps1`).
   - NEVER flash `boot_a` or `boot_b`. Any fault or hang recovers immediately to the known-good slot image (`v13.18`) or Android via a hard reboot.
2. **Preserve Persistent Data & Touch Calibration**
   - NEVER restage `scratch-data.img` (`PIANO_DATA_PERSIST=2` binds to seed `8ce07faa...` and protects the 536 GiB Data volume).
   - NEVER rewrite `PianoTouch.o`.
3. **Tablet Shell (`COM5` / SSH) Tooling Discipline**
   - NEVER invoke macOS CLT stubs (`/usr/bin/python3`, `clang`, `swift`, `lipo`). Use `/usr/bin/perl`, `/usr/bin/osascript -l JavaScript`, `plutil`, `ioreg`, `sysctl`, `log`.
   - When driving `COM5` via `tools/windows/com5_run.ps1`, writes are paced in 32-byte chunks with `10 ms` sleeps and potentially blocking utilities (`log show`, `installer`) are wrapped in `perl -e 'alarm 12; exec @ARGV'`.

---

## 2. Four-Layer Safety Architecture

### Layer 1: Boot-Safe Inert Baseline
All intrusive datapath controllers stay passive by default unless explicitly armed:
- `PianoDwc3` retains `COM4/COM5/COM6` USB device console unless `ControllerLoan` succeeds under `piano-usb-handoff=1`.
- `DIO4485` (`0x42` on `i2c@a8c000`) stays completely inert (`-EPERM`) unless `piano-dp-mux=1` is explicitly passed in boot-args, and rolls back automatically to USB-only safe state (`0x04=0x98`, `0x05=0x18`) on mid-sequence I2C errors or readback mismatches.
- All live runtime policy switches (`machdep.piano_usbc.{host,sinkhost,source,drswap,dp}`) read boot/off defaults until explicitly armed.
- Setting any switch to `-1` reverts to its boot default; `machdep.piano_usbc.reset=1` restores all switches.

### Layer 2: Dead-Man Timer (`lease_s` + `renew`) & Signal-Atomic Keeper (`piano-usbc-ctl`)
Every non-`off` arm (`arm NAME [LEASE_S|--lease N]`) requires an active dead-man timer (`lease_s` in `1..3600` s; `--lease 0` is refused with zero sysctl writes):
1. **Strict Sysctl Write Ordering**:
   - **First**: write `machdep.piano_usbc.lease_s=<LEASE_S>` (`>= 1`, refused if `0` on active arms).
   - **Middle**: write function/safety switches (`host`, `host_deadline_s`, `strict`, `sinkhost`, `source`, `drswap`, `dp`, `lanes`, `dio_usb`).
   - **Last**: write `machdep.piano_usbc.renew=1` to latch the active deadline window cleanly.
2. **Automatic Expiry Fallback (`PolicyStore::snapshot`)**:
   - If `now - renewed_ms > lease_s * 1000`, `policy.expired` latches to `1`.
   - `policyGet()` immediately evaluates all 5 function switches (`host`, `sinkhost`, `source`, `drswap`, `dp`) to `0` (`off`), while safety switches (`strict`, `lanes`, `dio_usb`, `host_deadline_s`) fall back to boot values.
   - `UsbcDrSwapBroker` immediately cancels any in-flight `SET_UOR` command (`DrSwapReason::PolicyExpired`), clears `Swapped`/`Armed` state to `Off`, `ControllerLoan` ends cleanly, and `PianoUsbHost` issues `kAskReclaim` to hand `COM4/COM5/COM6` back to `PianoDwc3`.
3. **Keeper Signal Safety (`piano-usbc-ctl keep [EVERY_S]`)**:
   - Blocks `SIGINT`, `SIGTERM`, `SIGHUP`, `SIGQUIT` across `pselect(0, NULL, NULL, NULL, &ts, &orig_set)` with `SA_RESTART` cleared.
   - Any terminal close (SSH disconnect -> `SIGHUP`), `Ctrl-C` (`SIGINT`), `kill` (`SIGTERM`), `Ctrl-\` (`SIGQUIT`), or sysctl `renew=1` failure exits the loop cleanly and writes `off` (`host=0`, `dp=0`, `source=0`, `sinkhost=0`, `drswap=0`) before terminating.

### Layer 3: Hard Cross-Domain Exclusions (`Arbiter` + `UsbcDrSwapBroker` + `OtgPolicy` + `QmpComboArbiter`)
- **Host vs Device (`ControllerLoan` + `UsbHandoff`)**: `PianoUsbHost` cannot drive xHCI until `PianoDwc3` transitions `kHoDevice -> kHoReleased` (`handoffCoreFree`); device mode cannot reclaim until xHCI is confirmed stopped (`qmpDownAdmission` verifies stop and no active DP2 Pin D pin).
- **Reverse VBUS / OTG `1250 mA` vs SC8541 Charge Pump (`OtgPolicy.h` + `UsbcDrSwapBroker`)**: `OtgPolicy` enforces the `1250 mA` OTG boost budget (`piano-power-otg-ma` clamped `<= 1250`), never writes `PIANO_CP_REG_REVERSE` (`0x05`), and forbids/stops SC8541 charge-pump sessions (`runCpSession` / `serviceCp`) whenever `otgActive` is true; `piano_dio4485_set_dp_mode` likewise returns `-EBUSY` if an SC8541 pump session is active or sleep/shutdown is held. `UsbcDrSwapBroker` refuses (`SourceConflict` / `ReverseVbusActive`) whenever `source != 0` or `plan.power == 1` (provider).
- **QMP Combo PHY (`QmpComboArbiter`)**:
  - **Pin C/E (`DP4`, mode `0x2`)** strictly excludes `USB3` SuperSpeed route; `USB2HOST` via UTMI PIPE coexists; `dio_usb=1` preserves USB D+/D- (`ENABLE=0xf8, SELECT=0x18 | rev`).
  - **Pin D/F (`DP2+USB3`, mode `0x3`)** shares `DP_COM` with an atomic refcount (`0->1` initializes `DP_COM` and pulses `DP_COM_SW_RESET` once; `1->2` attaches second entrant with zero `DP_COM_SW_RESET` pulse and matching `DP_COM_TYPEC_CTRL` orientation; `2->1` isolates only the departing half; `1->0` powers down `DP_COM`).
- **Epoch & Failure Isolation**:
  - A holder failure marks ONLY that function `held` (`PIANO_USBC_HOLDER_HELD`) without interrupting the peer holder or bumping the epoch.
  - Physical detach, partner type/power change, charger generation restart, or DSP link loss bumps `plan.epoch` and cleanly resets both holders.
  - `UsbcDrSwapBroker` enforces a hard retry cap of **`<= 2` `SET_UOR` attempts per epoch** and permanent `NotSupported` / incompatible-partner lockouts to prevent PPM wedges.

### Layer 4: Out-of-Band Recovery (`Wi-Fi SSH`, `COM5`, `pstore`, Rollback)
1. **Recommended Control Channel**: Always prefer **Wi-Fi SSH** running `piano-usbc-ctl keep 20` inside the same foreground shell when testing `host` / `a5-drswap` / `a6-pin-d` / `a1-otg`. Even if `COM4/COM5/COM6` is intentionally loaned to `PianoUsbHost`, SSH maintains live visibility and drops switches immediately on disconnect.
2. **Timed Reclaim Without Wi-Fi (`COM5` Only)**: If testing over `COM5` without Wi-Fi SSH, always enforce BOTH a tight `lease_s` (`<= 90` s) AND `host_deadline_s` (`<= 60` s), so `ControllerLoan` expires deterministically and `PianoDwc3` reclaims `COM4/COM5/COM6` cleanly.
3. **Crash / Wedge Recovery (`pstore` + Rollback)**:
   - On kernel panic or unrecovered wedge: reboot to Android or bootloader (`fastboot`), inspect kernel panic/console logs in `/sys/fs/pstore/` (`console-ramoops*`, `dmesg-ramoops*`) from Linux/Android, and capture last serial lines from `COM4`.
   - Immediate rollback: RAM-boot the verified baseline image with `fastboot -s <serial> boot <known_good_v13.18_boot.img>`.

---

## 3. Attended Bring-Up Ladder

Proceed one rung at a time. Never skip straight to `a5-drswap`, `a6-pin-d`, or `a1-otg` on an untested dock/adapter without clearing earlier rungs, and verify `piano-usbc-ctl state` between rungs.

| Step | Command (`piano-usbc-ctl`) | Scope / Switches | Exit / Promote Criterion | Abort / Rollback Action |
|---|---|---|---|---|
| 0 | `arm off 0` | Baseline (`host=0 dp=0 source=0 sinkhost=0 drswap=0`) | `PianoDwc3` `COM4/5/6` healthy, `connected/partner` updates cleanly on plug | If `state` unavailable, verify `piano-power >= 2` |
| 1 | `arm a2-dp-probe 90` | `dp=1 dio_usb=1 lanes=0` (AUX + DPCD + EDID only) | DPCD/EDID read succeeds in log; `COM4/5/6` stays owned by `PianoDwc3` | `off`; inspect PAN (`mux/pin/orientation/hpd`) & DIO4485 `0x42` ID |
| 2 | `arm a2-dp-train 90` | `dp=2` (+ QMP DP PHY link training) | Link training locks (`CR` + `EQ`) without `DP_COM`/clock fault | `off`; if `dp_state=held`, unplug/replug dock to bump epoch |
| 3 | `arm a2-dp-only 90` | `dp=3` (+ DPU/DP scan-out stream) | External display scans out stably; `USB2HOST` untouched | `arm a4-dp-off 0` or wait `lease_s` expiry |
| 4 | `arm a2-host-only 90` | `host=2 strict=1 sinkhost=1 dp=0` (UTMI USB2 host) | UFP dock / HID / USB2 hub enumerates; unplug cleanly reclaims `COM4/5/6` | Wait `<= 90s` dead-man expiry (or `arm a4-host-off 0` over SSH) |
| 5 | `arm a2-dock 120` | `host=2 strict=1 sinkhost=1 dp=3 lanes=0 dio_usb=1` | Concurrent DisplayPort + USB2 host devices remain stable through HPD/suspend checks | `off` or unplug; check `held` bits separately |
| 6 | `arm a5-drswap 90` | `+ drswap=1` (`source=0` strictly enforced) | Powered dock initially in `DFP` triggers bounded `SET_UOR (0x00810009)` (`<= 2` retries), transitions to `Swapped` (`UFP`), enumerates USB + DP | If `drswap held` (e.g. Mac host refuses swap), `PianoDwc3` `COM4/5/6` stays active and untouched |
| 7 | `arm a6-pin-d 90` | `host=2 sinkhost=1 dp=3 lanes=2 dio_usb=1` | Pin D (`0x3`) 2-lane DP + 1-lane USB3 SuperSpeed coexist without second `DP_COM_SW_RESET`; half teardown preserves peer | `off` or wait dead-man; check `lease` bits & refcount `2->1->0` |
| 8 | `arm a1-otg 60` | `host=1 host_deadline_s=120 strict=1 source=1 sinkhost=0 drswap=0 dp=0` | `SC8541` reverse VBUS supplies passive UFP peripheral (`ReverseVbus` `enabled` & verified); bounded deadline returns `COM4/5/6` | `off` immediately isolates SC8541 boost/gate (`safeForSleep()` true); unplug restores clean idle |

---

## 4. `piano-usbc-ctl` Quick Reference (macOS 27.3 `arm64e`)

- **Binary install location (on tablet Data/tools root, 4 KiB ad-hoc signed + trustcached)**: `<staging>/piano-usbc-ctl`
  - Debian build artifact: `~/piano-macos-build/usb-host-hdmi/arbiter/piano-usbc-ctl` (`52976` bytes)
  - SHA-256: `68fcc319e2190ab157d66674268e72e4cb07ab6ed7a2805a9b44025e6b549bac`
  - 40-hex CDHash (`pageShift=12`, `4096` B): `d7d1d3eb15e6379e596b7fb4ab96c0a7df9619b0`
  - Trustcache append command:
    `python3 ~/piano-macos-build/Snapdragon8Elite-Hackintosh/out/k273/k27-tree/sources/UniXNU/scripts/trust-append-module.py <in-trust-bundle> <out-trust-bundle> d7d1d3eb15e6379e596b7fb4ab96c0a7df9619b0`
- **Check current arbiter snapshot & policy switches**:
  `./piano-usbc-ctl state`
- **Attended dock session with automatic `SIGHUP`/`SIGINT`/`SIGTERM`/`SIGQUIT` shutdown**:
  `./piano-usbc-ctl arm a2-dock --lease 120 && ./piano-usbc-ctl keep 20`
- **Emergency stop (any shell)**:
  `./piano-usbc-ctl off`
