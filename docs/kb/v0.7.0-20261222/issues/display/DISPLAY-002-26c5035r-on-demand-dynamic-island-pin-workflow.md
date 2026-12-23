# DISPLAY-002: 26C5035r on-demand dynamic-island re-pin workflow

| Field | Value |
|---|---|
| ID | DISPLAY-002 |
| Subsystem | Display status bar (MenuBarAgent dynamic island) |
| Status | resolved (workflow documented; binary stays out of git) |
| Target | macOS 26C5035r on SM8750 |
| Affected Files | tooling/native/dynamic-island/locate_26c5035r.py, tooling/native/dynamic-island/dynamic_island.py, tooling/k27/sign_macho_4k.py, tooling/native/dynamic-island/trustcache_append.py |

## Symptom

The stock `MenuBarAgent` from the 26C5035r system image renders the
dynamic-island status pill with geometry pinned for Apple's reference
device. On this tablet the pin was wrong: after system updates or panel
re-provisioning the island rendered at the wrong offset/size, and the
repaired binary lost its trust-cache registration, so the modified agent
was rejected at load.

## Root Cause

Two failure modes with one workflow behind them: (1) the island geometry
constants in the agent binary are hard-pinned per build, and any
re-provisioning invalidates them; (2) the agent is a fat binary
(`arm64e` + `arm64e.x1`, two slices, 15,876,048 bytes, SHA-256
`62793cce…03cf` for the pinned revision) whose ad-hoc signature and trust
entry must be regenerated after every edit — the trust cache module is
hash-pinned, so a re-signed binary without a trust update fails to load.

## Fix / Decision

Documented the on-demand re-pin pipeline as four tools, run in order:

1. `tooling/native/dynamic-island/locate_26c5035r.py` — locates and
   extracts the agent slice from the matched 26C5035r system image.
2. `tooling/native/dynamic-island/dynamic_island.py` — applies the island
   geometry re-pin (the frozen constants live here; a `--pins <path>`
   override exists for future builds, avoiding a fifth file).
3. `tooling/k27/sign_macho_4k.py` with `--preserve-from <original>` —
   re-signs the modified fat binary 4 KiB-page-safe, preserving the
   original's signing identity fields.
4. `tooling/native/dynamic-island/trustcache_append.py` — appends the new
   CDHash to the trust module (fail-closed header handling, see KC-002).

Decision: Apple binaries are **never committed to git** — the workflow
reproduces them from the system image on demand; only the scripts and
frozen pins are versioned.

## Verification & Guardrails

- After a re-pin: `sign_macho_4k.py` reports a valid signature; the
  trust append exits 0 with the updated `num_entries`; a reboot shows the
  island rendering at the corrected geometry.
- SHA-256 of the pinned agent revision is recorded here
  (`62793cce…03cf`, 15,876,048 B) as the reference for diff-checking a
  re-extracted slice against the known-good copy.
- Guardrail: never re-pin from a different system build than
  `locate_26c5035r.py`'s match table says 26C5035r — geometry constants
  are build-specific.