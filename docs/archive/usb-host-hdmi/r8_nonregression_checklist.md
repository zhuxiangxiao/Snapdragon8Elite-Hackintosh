# r11.3 Non-Regression Checklist (W4; supersedes r8 version)

> Baseline = 204 working tree (HEAD 5ba8df86 + 477 uncommitted entries), NOT local r7 tree.
> Patches: `patches/r11.3/01..06 *.r11.3.patch` (rebased on 204, apply strictly 01->06; 02 needs 01, 04 needs 01+02+03).
> Execution of on-device items: W1 only. W4 read-only. Logs -> `local/telemetry/r11.3/w4/`.

## A. Static (before build lock is released to W4)
1. Re-run stacked `git apply --check` of r11.3 patches on a COPY of 204 package/+tooling/ right before applying (W2 PianoA830 / W3 AWDL may have changed tree). Not touched by 01..06: PianoA830, AWDL.
2. Re-check 204-dirty overlap files: `PianoDpu/DpuFlip.{cpp,h}`, `DpuFlipKernel.h` (05), `PianoPower/PianoPower.cpp` (03). If `git diff --stat` differs from 10:07 snapshot (DpuFlip.cpp +157/-21, DpuFlip.h +177/-29, PianoPower.cpp +64/-29) -> regenerate patch.
3. Host tests (ASan+UBSan, -Werror) all PASS; `dpu_flip_host` leak 352 B is PRE-EXISTING on 204 baseline (test HostHw::surfaceMap), run with `detect_leaks=0` -> PASS.
4. Build: JOBS=2, -Werror, signature hard check kept; record sha256 + CDHash of PianoDwc3/PianoUsbHost/PianoXhciHost/PianoPower/PianoDp/PianoDpu/ARMPlatformStandIn + piano-usbc-ctl.

## B. USB device-mode serial (must match r11.2)
1. COM4 kernel log + COM5 pianousb-shell enumerate; boot-to-enumerate time within +-2 s of r11.2.
2. `com5_run.ps1` echo, 4 KiB paced write, no wedge; NCM (04) if enabled: ping round-trip.
3. 10 min idle + sleep/wake: 0 PianoDwc3 panic / dwc3 timeout / event-buffer overflow.

## C. Type-C / charging (03 touches PianoPower)
1. Charging negotiates, PDO / ChargePolicy (204 v13.9 changes) unchanged: same current, battery health telemetry OK.
2. Cable plug/unplug x3, orientation flip x2: serial re-enumerates, no log storm.

## D. Internal display / DPU (05 + 204 DPU changes)
1. 120 Hz HW VSYNC, no flicker; SleepScanout (204-new) still works on sleep/wake.
2. 0 DpuFlip fault / underrun increase vs r11.2 over 10 min; cursor smooth (DpuCursorYield).
3. DpuScale / mode switch on internal panel unchanged.

## E. SMMU / memory (01)
1. 0 SMMU context faults; Sm8750AppsSmmuGuard log lines present; DRAM Stage-1 span log = full RAM.
2. NativeUfs QD1/QD8 and PianoA830 (W2 VRAM fix) perf within 5% of pre-merge.

## F. Exit criteria
A all PASS; B/C/D/E no regression. Any regression -> bisect by dropping 06,05,04 in reverse order.
