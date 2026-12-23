# USB-C Arbiter (Stage C1 DR-Swap) & QMP Combo PHY Shared-COM Design (`piano` / SM8750)

Architecture specification and verification contract for:
- **Stage C1 UCSI Data-Role Swap Broker** ([UsbcDrSwapBroker.h](file:///D:/piano-macos/docs/usb-host-hdmi/arbiter/UsbcDrSwapBroker.h), [01-usbc-arbiter-c1-drswap.patch](file:///D:/piano-macos/docs/usb-host-hdmi/patches/01-usbc-arbiter-c1-drswap.patch))
- **Stage C2 / Pin D QMP Combo PHY Shared-COM Refcount & DIO4485 Arbiter** ([QmpComboArbiter.h](file:///D:/piano-macos/docs/usb-host-hdmi/arbiter/QmpComboArbiter.h), [02-qmp-combo-pin-d-lease.patch](file:///D:/piano-macos/docs/usb-host-hdmi/patches/02-qmp-combo-pin-d-lease.patch))
- **Power UCSI Wake, 1250 mA OTG & DIO4485 Mux (`PianoPower`)** ([03-piano-power-ucsi-wake-otg-mux.patch](file:///D:/piano-macos/docs/usb-host-hdmi/patches/03-piano-power-ucsi-wake-otg-mux.patch))
- **Native `arm64e` Control Utility** ([piano-usbc-ctl.c](file:///D:/piano-macos/docs/usb-host-hdmi/arbiter/piano-usbc-ctl.c), [06-piano-usbc-ctl-tool.patch](file:///D:/piano-macos/docs/usb-host-hdmi/patches/06-piano-usbc-ctl-tool.patch))

Rebase baseline: verified live `piano` `src-snapshot` + external upstream reference `onepluspad-2pro-macos` (`erhai v0.7.1`: `drivers/soc/power/UsbcWake.h`, `ChargeModel.h`, `pump/ErhaiUsbss.h`, `pump/UsbssSwitch.h`, `pump/ErhaiPump.cpp`).

---

## 1. Mailbox Ownership, Power OTG/Wake & Mux Baseline Findings

From auditing `PianoUsbcContract.h`, `PianoUsbcRelay.cpp`, `ChargeContract.h`, `ChargePumpSession.c`, `PianoPower.cpp`, `DpHw.h`, `DpPort.h`, and `UsbHostHw.h` in `src-snapshot` alongside `erhai v0.7.1`:

1. **Single UCSI Mailbox Owner (`0x800b`)**:
   - Whenever `PianoPower` runs with `fPolicyOn == 1` (`piano-power-policy=1`), `PianoPower::pumpMca()` drives the `0x800b` UCSI GLINK mailbox through `PianoChargeContract`.
   - `PianoUsbHost` runs in shared read-only observation mode (`piano_usbc_observation()`), where legacy `piano-usbhost-uor` is disabled (`"SET_UOR disabled: PianoPower owns the mailbox"`).
   - Therefore, Stage C1 `SET_UOR` **MUST** execute inside `PianoPower` (`UsbcRelay` + `PianoUsbcRelay.cpp` + `PianoChargeContract`), serialized under `gLock` and gated against `ReverseVbus` (`SC8541`).
2. **Existing C0 Limitations Resolved**:
   - `PIANO_USBC_SW_DRSWAP` existed in `PianoUsbcArbiter.h`, and `PianoUsbcPlan` carried `reserved[3]`, but no broker issued `SET_UOR` (`0x09`) when a powered dock negotiated `power=sink, partner=DFP (data=device)`.
   - `DpSm8750` / `DpComboPhy` and `QmpPhy.h` assumed USB3 always initialized `DP_COM` first (`0x1`) before DP2 promoted it (`0x1 -> 0x3`), or refused Pin D cold entry when USB3 was dark; conversely `QmpPhy::qmpUp` unconditionally pulsed shared GCC BCRs and `DP_COM_SW_RESET` and overwrote `DP_COM_PHY_MODE_CTRL = 0x1`, preventing DP2-first concurrency on Pin D (`0x3`).

---

## 2. Stage C1 UCSI DR-Swap Broker (`UsbcDrSwapBroker.h`)

### 2.1 State Machine & Safety Gates

```text
   [Off] --(all safety gates true + debounceMs)--> [Armed] --(now >= backoff)--> [InFlight (emit SET_UOR 0x00810009)]
     ^                                               ^                                |                    |
     |                                               | (transient error / timeout /   | (clean CCI         | (epoch bump /
     |                                               |  verify timeout, attempts < 2) |  COMMAND_COMPLETE) |  policy expired /
     |                                               +--------------------------------+                    |  switch off)
     |                                                                                v                    |
     +----(policy expired / drswap=0 / unplug / source conflict)---------------- [Verifying (2500 ms)] <---+
     |                                                                                |
     +----(after detach)--- [Swapped] <---(UCSI epoch commits partner UFP/host)-------+
     |
     +----(after epoch bump)--- [Held] <---(attempts >= 2 OR NOT_SUPPORTED OR permanent UCSI error)
```

Every `SET_UOR` emission (`0x09 | (1 << 16) | (1 << 23) == 0x00810009ull`, `AcceptSwaps = 0`) requires **ALL** preconditions simultaneously:
1. `!policy.expired` AND `drswap == 1` (`machdep.piano_usbc.drswap`).
2. `strict == 1` (`machdep.piano_usbc.strict`).
3. `source == 0` (`machdep.piano_usbc.source`), `plan.power != 1`, AND `!ReverseVbus::blocksSink()` (strictly excludes SC8541 reverse-VBUS sourcing).
4. `host != 0` (`machdep.piano_usbc.host` in `{1, 2}`) AND `!(plan.held & PIANO_USBC_FN_USB2HOST)`.
5. `ucsiReady && plan.valid && plan.generation && plan.epoch && plan.connected && plan.power == 2` (`sink`).
6. Role mismatch: `(plan.partner == 1 && (plan.data == 2 || plan.data == 0))` OR (`allowDockMismatch && (plan.dp_svid || plan.mux == 2 || plan.mux == 3) && plan.data == 2`). Already-host partners (`partner == 2`, `partner == 4`, `data == 1`) and non-data partners (`cable`, `debug`, `audio`) never emit `SET_UOR`.
7. Not already `Swapped` in this connection, not `Held` for this epoch, and `epochAttempts < 2`.

### 2.2 UCSI Error Isolation & Epoch Handoff Invariants

- **`ChargeContract.h` Bounded Command Slot**: Adds `PianoContractCommand` (`0x09` on connector `1` allowlisted in `piano_contract_submit_command`) and `PianoContractCommandError` (`0x07` `GET_ERROR_STATUS`). Crucially, CCI `NOT_SUPPORTED` (`1<<25`) and `ERROR` (`1<<30`) during `SET_UOR` are returned to `UsbcDrSwapBroker` **without triggering `piano_contract_fail()` or quarantining PD charging telemetry**.
- **Handoff Invariant (`PianoDwc3` <-> `ControllerLoan` <-> `PianoUsbHost` <-> `PianoDp` + `ReverseVbus`)**:
   - `UsbcDrSwapBroker` caps at `<= 2` attempts (or holds on `NOT_SUPPORTED` / incompatible partner) while `PianoDwc3` (`COM4/COM5/COM6`) stays undisturbed in `kHoDevice`.
   - When a powered dock swaps to `partner=UFP (2), power=sink (2)`, `Arbiter::ucsi()` commits a new epoch enabling `PIANO_USBC_FN_USB2HOST` alongside `PIANO_USBC_FN_DP` while `ReverseVbus` stays `idle`. On `lease_s` expiry, `ControllerLoan` releases and `PianoUsbHost` calls `kAskReclaim` back to `PianoDwc3`.
- **Rebased Worker 2 `PianoPower` Contracts (Patch `03`)**:
  - **UCSI Event Wake (`UsbcWake.h` + `PianoUsbcRelay.cpp`)**: exports `piano_usbc_wake_attach(void (*wake)(void *), void *context)` in `PianoUsbcContract.h` (`0` attached, `-1` already claimed, `-2` NULL callback) and notifies outside the relay lock only when `UsbcWakeKey` changes (excluding poll `seq`, `updated_ms`, `expires_ms`).
  - **5 V OTG `1250 mA` & SC8541 Mutual Exclusion (`OtgPolicy.h` + `PianoPower.cpp`)**: exports `OTGBudgetMa` (default `1250`, boot-arg `piano-power-otg-ma` clamped `<= 1250`), `OTGVbusActive`, and `OTGSourceReady`; never writes `PIANO_CP_REG_REVERSE` (`0x05`) and refuses/stops SC8541 charge-pump sessions while OTG VBUS is active.
  - **Thread-Safe DIO4485 Mux Control (`PianoDio4485Mux.h` + `Dio4485Switch.h` + `PianoPower.cpp`)**: exports `piano_dio4485_set_dp_mode(dp, usb, orientation)` (`0/1` CC1 normal, `2` CC2 reverse) under `gMuxLock` + `piano-dp-mux=1` boot-arg gate (`-EPERM` when unset, `-EBUSY` on sleep/CP active, `-ENODEV` if ID != `0xf6`), enforces unchanged-state short-circuit, and rolls back to USB-only (`0x04=0x98, 0x05=0x18`) on mid-sequence I2C error or readback mismatch.
- **`PianoUsbcPlan` ABI**: Replaces `reserved[3]` with `{drswap_state, drswap_attempts, drswap_error}` (`PIANO_USBC_PLAN_VERSION == 4u`, struct size unchanged), reported in `machdep.piano_usbc.state` (`drswap <state>/<attempts>`).

---

## 3. Pin D QMP Combo PHY Shared-COM Refcount & Lease (`QmpComboArbiter.h`)

### 3.1 SM8750 QMP v8 `DP_COM` (`0x088e8000`) & `DIO4485` (`0x42`) Matrix

| Mode / Pin | `DP_COM_PHY_MODE_CTRL` (`+0x00`) | `DP_COM_RESET_OVRD_CTRL` (`+0x1c`) | `DIO4485` `0x04` / `0x05` (`dio_usb=1`) | `DIO4485` (`dio_usb=0`) | Concurrent USB3? | Concurrent USB2HOST? |
|---|---|---|---|---|---|---|
| **USB3 Only** | `0x1` | USB3 clear (`0x0` in `3:2`), DP masked (`0x3`) | `0x98 / 0x18` | `0x98 / 0x18` | Yes | **No** (excluded) |
| **Pin C/E (DP4)** | `0x2` | DP clear (`0x0` in `1:0`), USB3 masked (`0xc`) | `0xf8 / (0x18 \| rev?0x60:0)` | `0xe0 / (rev?0x60:0)` | **No** (excluded) | Yes (UTMI PIPE) |
| **Pin D/F (DP2+USB3)** | `0x3` | Active half unmasked; both running = `0x0` | `0xf8 / (0x18 \| rev?0x60:0)` | `0xf8 / (0x18 \| rev?0x60:0)` (USB kept) | **Yes (concurrent)** | Yes when USB3 dark |

*(Verify `DP_COM_POWER_DOWN_CTRL` `+0x08`: `bit 0 = 1` means powered **ON**, `bit 0 = 0` means powered down; `DP_COM_SW_RESET` `+0x04`: `0` = operational, `1` = reset; `DP_COM_TYPEC_CTRL` `+0x10`: `0x2 | (reverse ? 0x1 : 0x0)`.)*

### 3.2 Concurrent Entry / Exit Protocol (Refcount `0 -> 1 -> 2 -> 1 -> 0`)

1. **DP2-First -> USB3-Second**:
   - `DP2` (`0 -> 1`): brings up GDSC/clocks/BCR once, sets `DP_COM_POWER_DOWN_CTRL=1`, `TYPEC_CTRL`, `PHY_MODE_CTRL=0x3`, unmasks DP reset `[1:0]` keeping USB3 reset `[3:2]` held, clears `DP_COM_SW_RESET` once (`pulseSwReset = true`), routes DIO4485.
   - `USB3` (`1 -> 2`): checks matching `DP_COM_TYPEC_CTRL` orientation, skips GCC BCR pulses and `DP_COM_SW_RESET` (`AttachPeer`), unmasks ONLY USB3 reset `[3:2]`, programs serdes/tx/rx/pcs and switches PIPE.
2. **USB3-First -> DP2-Second**:
   - If USB3 brought up `0x3` directly: `DP2` sees active `DP_COM` with matching orientation (`AttachPeer`) and unmasks ONLY `[1:0]` with zero `DP_COM_SW_RESET` pulse.
   - If USB3 brought up `0x1` earlier: `DP2` upgrades `0x1 -> 0x3` (`UpgradeUsb3ToPinD`) without touching `DP_COM_SW_RESET`, `DP_COM_TYPEC_CTRL`, or `DP_COM_POWER_DOWN_CTRL`.
3. **Partial (`2 -> 1`) vs Final (`1 -> 0`) Teardown**:
   - Departing peer asserts ONLY its own reset override (`0x3` for DP, `0xc` for USB3) while leaving `DP_COM_POWER_DOWN_CTRL=1` and clocks running.
   - Only on refcount `1 -> 0` (when no half is held) does `PowerDownCom` restore resets, clear `PHY_MODE_CTRL`, and power down `DP_COM`.
4. **C0 ABI Preservation (`PianoUsbComboLease.h`)**:
   - Existing `word()` bits `0..3` (`kUsb3Mask=3`, `kDp=4`, `kUsb2Host=8`) and C0 methods stay byte-compatible for existing C0 unit tests while Pin D operations (`enterPinDDp2`, `leavePinDDp2`, `enterPinDUsb3`, `leavePinDUsb3`) share atomic synchronization with embedded `QmpComboArbiter`.

---

## 4. Reproducible Linux Verification & Cross-Compilation

Run the complete Worker 2 verification pipeline on Debian (`piano-debian`) via [build_and_test.sh](file:///D:/piano-macos/docs/usb-host-hdmi/arbiter/build_and_test.sh):
- Verifies `git apply --check` independently and stacked against clean `src-snapshot` for Patch `03` (`e34d56b5bdf203286f6b703e46f5d3e0d2c77bc378bbb420b0c8eff6148ce4f3`) and Patch `06` (`06518b77dc6de49d82cffb85ff2fcc3d68cdf8f8200eae3075a872e111b5df65`).
- Compiles and runs ASan/UBSan host tests (`usbc_wake_otg_mux_host`: `87` checks, `0` failures; `usbc_host`; `ports_host`), `test_piano_usbc_ctl_host.sh` (`27` checks, `0` failures), `test_arbiter_c1_host` (`100` checks, `0` failures), and `test_qmp_combo_lease_host` (`156779` checks, `0` failures).
- Cross-compiles `piano-usbc-ctl` to `arm64e-apple-macos27.0` (`MacOSX26.1.sdk` + `ld64.lld`), 4 KiB-signs via `sign_macho_4k.py` (`pageShift=12`), dry-runs `trust-append-module.py` against a scratch copy of `kernel.macho.trustcache` (`3 -> 4 modules`), and verifies `PianoPower` `arm64e` kext object builds (`23` objects, `0` unresolved imports).

### Verified `piano-usbc-ctl` Binary & Signature Record (2026-12-09)
- **Debian binary path**: `~/piano-macos-build/usb-host-hdmi/arbiter/piano-usbc-ctl` (`52976` bytes, `arm64e-apple-macos27.0`, `org.unixnu.piano.usbc-ctl`)
- **4 KiB signature (`sign_macho_4k.py --verify`)**: `OK id=org.unixnu.piano.usbc-ctl cdhash=d7d1d3eb15e6379e596b7fb4ab96c0a7df9619b0 flags=0x2 plat=0 nSpec=2 pages=9 slots=['0x0', '0x2', '0x10000']` (`CS_CodeDirectory version=0x20400 flags=0x2 hashType=2 hashSize=32 pageShift=12 pageBytes=4096`)
- **SHA-256**: `68fcc319e2190ab157d66674268e72e4cb07ab6ed7a2805a9b44025e6b549bac`
- **40-hex CDHash**: `d7d1d3eb15e6379e596b7fb4ab96c0a7df9619b0`
- **Trustcache command**:
  ```bash
  python3 ~/piano-macos-build/Snapdragon8Elite-Hackintosh/out/k273/k27-tree/sources/UniXNU/scripts/trust-append-module.py \
    <in-trust-bundle> <out-trust-bundle> d7d1d3eb15e6379e596b7fb4ab96c0a7df9619b0
  ```
