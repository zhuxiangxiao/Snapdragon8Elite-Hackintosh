# BT-004: Broadcom MultiAdv-to-Legacy LE Advertising bridge for AirDrop

| Field | Value |
|---|---|
| ID | BT-004 |
| Subsystem | PianoBluetooth (HCI VSC shim & AirDrop BLE advertising) |
| Status | resolved |
| Target | 26C5035r on SM8750, WCN7860 controller via H4 HCI shim |
| Affected Files | drivers/PianoBluetooth/PianoBtHciShim.h, drivers/PianoBluetooth/PianoBluetooth.cpp, drivers/PianoBluetooth/tests/hci_shim.cpp, drivers/PianoBluetooth/tests/h4_att_mtu_replay.cpp |

## Symptom

AirDrop discoverability flickered on and off (and Bluetooth mouse range
degraded when the public-repo `PianoBluetooth` lacked the IRQ UART
wakeup + `0x2e` NVM fallback + MultiAdv AirDrop bridge). `bluetoothd`
issued Broadcom MultiAdv VSCs (`0xFD48..0xFD4E`) that the WCN controller
does not implement natively, causing AirDrop Type 5 BLE advertising to
stall or fail with status `701`.

## Root Cause

1. The shim previously reported chip ID `0x85` instead of `0x49`
   (`BCM_20702B0`) on `0xFC79` and lacked automatic `0x2005`
   `LE_Set_Random_Address` injection for random-address LE commands.
2. Without bridging Broadcom MultiAdv slots (`0xFD48..0xFD4E`) onto
   standard BT HCI Legacy Advertising (`0x2005..0x200A`) with Apple
   Continuity priority (AirDrop Type 5 `4C 00 05` pre-empting
   NearbyInfo) and live RPA rotation (`0xFD4E`), AirDrop advertisements
   dropped intermittently.

## Fix / Decision

- `ed5b032`: restore IRQ-driven UART wakeup (`PianoBtUartIrq.h`),
  32 KiB FIFO H4 framing, and `0x2e` NVM fallback (`gngbtnv20.b2e`) in
  the public tree.
- `f8d0e46`: report `BCM_20702B0` (`0x49`) on `0xFC79` and auto-inject
  `0x2005` with internal `0x0E` CC suppression and Public-address
  fallback on rejection.
- `20c8f6f`: bridge Broadcom MultiAdv (`0xFD48..0xFD4E`) onto standard
  Legacy LE Advertising (`0x2005..0x200A`) with 3-tier Continuity
  priority, serialized host/internal HCI execution (`awaitingInternalCc`
  / `hostCmdInFlight`), and publish 5 IOReg telemetry counters
  (`piano-bt-multiadv-{created,enabled,airdrop-tx}`,
  `piano-bt-legacy-adv-{commits,errors}`).

## Verification & Guardrails

- Debian host tests: `bt_host`, `bt_bringup_host`, `uart_irq`,
  `hci_shim`, `h4_att_mtu_replay`, `h4_decoder_replay`,
  `hci_link_model_host`, plus ASan+UBSan MultiAdv bridge suite
  (148 checks, 0 failures).
- Real machine (`v0.7.1`): `piano-bt-nvm = "gngbtnv20.b2e"`,
  `piano-bt-irq-active = Yes`, `piano-bt-h4-resyncs = 0`, all 5
  MultiAdv/LegacyAdv properties live in IOReg, mouse range and AirDrop
  restored.
