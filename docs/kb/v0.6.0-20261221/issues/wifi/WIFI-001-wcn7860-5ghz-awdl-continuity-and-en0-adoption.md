# WIFI-001: WCN7860 5 GHz, AWDL interop, and en0 adoption

| Field | Value |
|---|---|
| ID | WIFI-001 |
| Subsystem | PianoWifi (WCN7860 controller) |
| Status | resolved |
| Target | WCN7860 on SM8750, 26C5035r |
| Affected Files | drivers/PianoWifi/PianoWifi.cpp, drivers/PianoWifi/PianoWifiEthernet.cpp, tooling/native/piano-wifi-controls, tooling/userland/piano-airportd-kick |

## Symptom

Three wireless gaps on the WCN7860: (1) 5 GHz associations failed or
fell back to 2.4 GHz where the network supported 160 MHz channels;
(2) AWDL (the peer-to-peer link AirDrop and Continuity ride on) never
formed, so AirDrop to nearby Apple devices found nothing; (3) the
interface came up under a kernel-side name that the userland stack did
not adopt, leaving `airportd` and the control tools pointed at a
missing interface.

## Root Cause

1. The 5 GHz / 160 MHz path needed the controller's channel-width
   negotiation completed against the real AP; early bring-up only
   proved 20/40/80 MHz.
2. AWDL requires the driver to run a second virtual interface sharing
   the radio with the station interface, with its own channel-hopping
   schedule — without it, the peer-discovery frames have nowhere to go.
3. Interface adoption: the kernel driver names its interface; the
   userland side must adopt that name as `en0` (the name the status
   panel, control tools, and identity contract all expect).

## Fix / Decision

- 5 GHz verified at 160 MHz channel width, 2402 Mbps link rate on a
  compatible AP (measured, recorded in the release notes).
- AWDL enabled via `piano-wifi-awdl=1` in the boot profile
  (`configs/profiles/piano-120hz-v2.toml`): the driver creates the AWDL
  virtual interface and keeps its channel schedule in sync with the
  station interface; AirDrop/Continuity interop verified against nearby
  Apple devices.
- `en0` adoption chain: `tooling/native/piano-wifi-controls` (the
  per-machine Wi-Fi control daemon, with a country-probe host test) and
  `tooling/userland/piano-airportd-kick` (a LaunchAgent that nudges
  `airportd` to re-scan when the interface adopts late in boot) together
  own the interface lifecycle; the identity contract (ADT-001) pins the
  `en0` name.
- Decision: keep the kick agent rather than reorder boot — `airportd`
  starts before the driver adopts on slow boots, and re-scan-on-demand
  is cheaper than a boot-order dependency.

## Verification & Guardrails

- Associate on a 160 MHz 5 GHz network; link rate reports 2402 Mbps.
- AirDrop from a nearby Apple device discovers and transfers; AWDL
  interface present while the station interface is up.
- `python3 -m unittest discover -s tools/tests -q` covers the
  identity/en0 contract; `python3 tools/check-kc-gates.py` 6/6 before
  boot (profile changes ride the image).
- Guardrail: `piano-wifi-awdl=1` and the `en0` name are contract
  entries — changing either requires re-running the AirDrop interop and
  the control-tool checks.