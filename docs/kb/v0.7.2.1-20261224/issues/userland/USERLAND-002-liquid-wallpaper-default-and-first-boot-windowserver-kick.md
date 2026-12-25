# USERLAND-002: Liquid wallpaper made opt-in and a one-shot WindowServer kick at first boot

| Field | Value |
|---|---|
| ID | USERLAND-002 |
| Subsystem | Userland install chain (install.sh / staging) |
| Status | resolved |
| Target | 26C5035r on SM8750, pure-glibc-Linux install chain, macOS 27.3 userland |
| Affected Files | tooling/userland/install.sh, configs/userland.toml, tooling/k27/still-wallpaper.sh, tools/tests/test_full_parity_userland_and_esp.py |

## Symptom

Two first-boot defects on the clean-clone chain: the liquid/dynamic
wallpaper was applied by default on every install — paying a VideoToolbox
decode cost on hardware that only needs it opt-in — and after the GPU
restriction flag was newly applied, WindowServer kept the pre-restriction
Metal context, so login-window Metal V2 stayed dead until a manual reboot.

## Root Cause

(1) `piano-still-wallpaper` defaulted to `default_on=true`, so the
still-wallpaper path never took precedence and the liquid path ran
unconditionally; (2) `install.sh` applied the GPU restriction
(`GPU_RESTRICT_CHANGED`) mid-flow without a `stat %Sf` pre-check and never
restarted WindowServer, leaving the stale per-session Metal context.

## Fix / Decision

- `piano-still-wallpaper default_on=false`: the Metal V2 120 Hz +
  VideoToolbox liquid/dynamic path is now behind `--on` (opt-in);
  `tooling/k27/still-wallpaper.sh` remains the still path (`b075914`).
- `install.sh`: `stat %Sf` pre-check before touching the flag; detect
  `GPU_RESTRICT_CHANGED`; and a one-shot `killall -9 WindowServer` at
  `--boot` end — gated on Darwin, `NOCHOWN≠1`, and changed-only, so a
  no-op boot never kicks (`b075914`).
- Rejected: an unconditional kick "to be safe" — measured, the flag-present
  and NOCHOWN boots must never kick (covered by tests), and a spurious
  kick destroys the user's session state.

## Verification & Guardrails

- `python3 -m unittest discover -s tools/tests -p 'test_full_parity_userland_and_esp.py' -q`
  — the kick tests: kicks once with the message "GPUBundles restricted
  newly applied; kicked WindowServer once for login Metal V2"; never kicks
  when the flag is already set or under NOCHOWN.
- `tooling/userland/test-stage.py` rig exercises the staging path end to
  end; CI `clean-ubuntu-e2e-synthesis` runs `sync-runtime.sh` on a simulated
  root.