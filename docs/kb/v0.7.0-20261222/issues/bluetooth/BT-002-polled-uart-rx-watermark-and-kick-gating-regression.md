# BT-002: RX watermark and kick gating regressions on the polled UART transport

| Field | Value |
|---|---|
| ID | BT-002 |
| Subsystem | PianoBluetooth (HCI UART transport) |
| Status | resolved (reverted to polled-mode contract) |
| Target | 26C5035r on SM8750 |
| Affected Files | drivers/PianoBluetooth/PianoBluetooth.cpp |

## Symptom

With an interrupt-mode-shaped RX watermark (`rxWatermark = rx.depth / 2`)
and a `bt_kick()` backpressure gate applied to the transport, a Bluetooth
mouse moved further from the tablet developed obvious stutter: pointer
events arrived in visible bursts instead of a smooth stream. The same
setup with `rxWatermark = 2` tracked cleanly at full range.

## Root Cause

`PianoBluetooth` runs its UART in polled mode: `uo.interrupts = false`
plus an `IOSleep(1)` pump in the read loop — the controller's wake line is
not wired as an interrupt source in this driver. The watermark and kick
gate were borrowed from interrupt-driven transports, where a half-full RX
FIFO signals the peer to slow down and a kick re-arms delivery. On a
polled transport both mechanisms are counterproductive:

1. `rx.depth / 2` holds events in the FIFO until the buffer is half full,
   which converts a low-latency stream into a periodic flush — exactly the
   observed burstiness at distance, where the link already retransmits.
2. The kick gate adds a scheduling dependency on a work-loop that the poll
   path already covers; there is no IRQ count to save, so the only effect
   is added latency.

## Fix / Decision

Reverted to the existing wake contract: `rxWatermark = 2` (drain promptly,
never batch) and no kick gating. Decision not to pursue interrupt mode:
the measured benefit of an interrupt-driven UART on this controller is
 IRQ-count reduction the poll loop already achieves by sleeping 1 µs
between polls, and the port would have to re-prove HID latency end to end.
Recorded as a known-limitation boundary: if a future transport change
wires the wake line as a real interrupt source, revisit the watermark
decision with fresh distance-range measurements.

## Verification & Guardrails

- Distance test: move a BT mouse to the far edge of the room; pointer
  motion must stay smooth with no periodic bursts (the failure mode that
  motivated the revert).
- `drivers/PianoBluetooth` host-side expectations live in the repo test
  suite; keep the polled-mode contract (`uo.interrupts = false`,
  `rxWatermark = 2`) unless a measurement above justifies changing it.
- Guardrail: any future watermark change must be paired with a
  distance-range stutter test, not just a loopback throughput test.