# POWER-002: SC8541 busocp live-ibus floor guard

| Field | Value |
|---|---|
| ID | POWER-002 |
| Subsystem | PianoPower (SC8541 charge pump) |
| Status | resolved |
| Target | 26C5035r on SM8750, SC8541 pump on the Type-C bus |
| Affected Files | drivers/PianoPower/ChargePumpSession.c (busocp), drivers/PianoPower/tests/cp_session_host.cpp |

## Symptom

A 5 A PPS session can step the bus to the 4300 mV class and the
regulation target can dip transiently while charging. `busocp()`
reprogrammed the pump's BUS_OCP window (register 0x08, 1000 + 250 mA
steps) from the dipped target alone, so the live bus current — up to the
5 A PPS peak of 6000 mA — sat above the freshly programmed window and the
SC8541 latched its BUS_OCP protection (the `PIANO_CP_FAULT_HW` path),
ending the session through `PIANO_CPS_EXIT_PUMP_FAULT`. The hazard class
is the one upstream counhopig/xiaomipad-8pro-macos-linux@9555a37 fixed as
a single-level minimal subset; it was not yet measured on this stack.

## Root Cause

`busocp()` in `drivers/PianoPower/ChargePumpSession.c` computed
`want = umin(umax(ibus_target + 1000, 1000), 7000)` truncated down to the
250 mA register step, from `ibus_target` only. During a PPS step or a
transient target dip the live `adc.ibus_ma` reads above that window
before regulation settles, and the SC8541's bus OCP fires on a healthy
pump — a false positive of the window arithmetic, not a real overcurrent.

## Fix / Decision

- `busocp()` now floors the window at the live reading: when
  `adc_has(x->drv, PIANO_CP_ADC_IBUS)` and `x->drv->adc.ibus_ma > 0` and
  it exceeds the target, `floor_ma = (uint32_t)x->drv->adc.ibus_ma`, and
  `want` is computed from `floor_ma + BUSOCP_MARGIN_MA` — same 250 mA
  truncation down, same [1000, 7000] clamp, same reprogram-by-a-step rule.
- Decision: keep truncation down — with the 1000 mA margin (4 steps) the
  worst-case loss is 249 mA and the effective margin stays ≥ 751 mA
  (≥ 3 steps); rounding up would push 3800 + 1000 to 5000 and needlessly
  break the 4750 host baseline. MAX 7000: 28 * 250 truncates exactly to
  7000, `PIANO_CP_ENC_BUSOCP(7000)` encodes `(7000-1000) / 250 = 24`
  (0x18, stock-table static_assert), and it covers the 5 A PPS peak.

## Verification & Guardrails

- `drivers/PianoPower/tests/cp_session_host.cpp` keeps the 4750 baseline
  assertion (3800 + 1000 on the 250 mA step) and adds two regressions:
  live 4600 mA lifts `busocp_ma` to `(4600 + 1000) / 250 * 250 = 5500`
  instead of falling back; live 6400 mA clamps to 7000 without overflow.
  Debian host run green before merge.
- Guardrail: the floor only lifts — it never lowers the window below
  target + margin, and the 250 mA truncation and [1000, 7000] clamp stay.
- Real device: a 5 A PPS charge session completes a 4300 mV-class step
  with no spurious BUS_OCP exit in the session log.
