# Agent Handbook — `piano-macos` (Xiaomi Pad 8 Pro / SM8750 / macOS 27.3)

This repository is the engineering control plane, ADR archive, host automation suite, and handoff knowledge base for running native **macOS 27.3 (`26C5035r`)** on **Xiaomi Pad 8 Pro (`piano`, SM8750)** using a **100% reproducible glibc-Linux build pipeline** (zero Xcode, zero macOS build host).

---

## 1. Mandatory Session Startup Checklist (New Threads Start Here)

Before planning or modifying anything in a new conversation:

1. **Read [`docs/handoff/HANDOFF-v13.18-to-v13.19.md`](docs/handoff/HANDOFF-v13.18-to-v13.19.md)** — contains current release state (`v13.18`), live-applied Data fixes, locked architectural decisions, and the active workstream checklist.
2. **Load BOTH workspace skills**:
   - [`.agents/skills/piano-linux-build/SKILL.md`](.agents/skills/piano-linux-build/SKILL.md) (device rules, Debian env vars, build pitfalls, COM5/COM6 tablet rules)
   - [`.agents/skills/sheng-linux-build/SKILL.md`](.agents/skills/sheng-linux-build/SKILL.md) (Linux cross-toolchain, 4K Mach-O signing, zero-Xcode packaging standards)
3. **Inspect relevant ADRs in [`docs/archive/adr/`](docs/archive/adr/)** before touching storage/APFS, `KeyStoreStandIn`, video codec limits, or camera signing.
4. **Retrieve deeper history only on demand via [`docs/handoff/MEMORY-INDEX.md`](docs/handoff/MEMORY-INDEX.md)** (links archived subagent transcripts and raw `v13.18` serial logs without polluting your active context window).

---

## 2. Hard Non-Negotiable Safety Rules

| Rule | Why |
|---|---|
| **NEVER `fastboot flash` `boot_a`/`boot_b`** | Always RAM-boot with `fastboot -s <serial> boot <img_path>` (or `tools/windows/ram_boot.ps1`) so broken kernels never brick boot slots. |
| **NEVER restage `scratch-data.img`** | `PIANO_DATA_PERSIST=2` binds to the seed identity (`8ce07faa...`); restaging risks losing the user's 536 GiB persistent Data volume. |
| **NEVER rewrite `PianoTouch.o`** | Preserves verified BOE touch calibration `__ZN10pianotouchL16kUnitCalibrationE`. |
| **NEVER run `git pull` / `git reset` on Debian** | Debian (`piano-debian`) carries verified unpushed build state; inspect diffs first before syncing. |
| **ZERO Apple/proprietary leaks in tracked Git** | `src/`, `reference/`, `out/`, `local/`, `*.img`, `*.mbn`, `*.p12`, `bluetoothd`, `sysextd` must never be committed to `D:\piano-macos`. |
| **NEVER execute CLT stubs on macOS tablet** | `/usr/bin/python3`, `clang`, `swift`, `lipo` trigger interactive CLT failures. Use `/usr/bin/perl`, `/usr/bin/osascript -l JavaScript`, `plutil`, `ioreg`, `log`. |
| **ALWAYS pace `COM5` writes & cap blocking tools** | Use `tools/windows/com5_run.ps1` (32-byte chunks, 10 ms sleep, `perl -e 'alarm 12; exec @ARGV'` around `log show` / `installer`). Sending huge raw scripts wedges `pianousb-shell`. |

---

## 2b. Engineering Contract (permanent — outlives any task or wave)

1. **Source-level edits and builds only.** Repo-owned code (`drivers/`, `metal-v2/`, `tooling/`, `configs/`, `tools/`, `docs/`) is modified directly at the source level. Externally pinned upstream trees (XNU/k27, DarwinBoot, Mesa) receive changes only as versioned, clean patch series under `k27/patches/` and `firmware/patches/` — numbered, no duplicate prefixes, provenance recorded in the directory README. Ad-hoc binary patching, `.bak`-style hotfixes and undocumented tablet/Debian-side edits are forbidden: everything that reaches a device must be reproducible from the repository.
2. **100% OSS parity.** Every validated real-machine improvement — GPU/Display, Video, Wi-Fi/AWDL, Audio, Bluetooth scripts, userland daemons, profiles — is backported into `main` (source, scripts, tests) and recorded in `docs/reproducible-build/inventory.json` + `INPUT-INVENTORY.md` (old and new SHA-256, per PLAN.md §7), then passes clean-clone verification: `python3 tools/check-oss-buildability.py --ref HEAD` and `python3 tools/check-oss-parity.py`. Device-side state that exists only on Debian is not a delivery.
3. **Clean git hygiene.** Upstream conventional commit subjects (`feat(...)`, `fix(...)`, `chore(...)`); zero internal task labels (P0-style tags, wave/fix generation markers, worker names) in commit messages, filenames, test names and docs; zero `.bak`/`.orig` files; zero forbidden binaries (Mach-O/ELF/`.o`/`.fd`/`.img`/`.mbn`, media fixtures) and zero tracked files > 2 MiB; zero private identifiers (MLB/serial/ROM/MAC/UUID/LAN IP/personal paths) — enforced by `scripts/ci/privacy-scan.py` and `tools/check-oss-parity.py`.
4. **Boot and kernel gates.** The RAM boot target is 120 Hz only (`piano-dpu-modes=120`). Before any device boot, all six binary hard gates in `tools/check-kc-gates.py` must pass — Gate 3 rejects a placeholder or 0-byte SQE firmware pin, so a weak firmware default cannot slip through. **Every newly packed RAM boot image must run `tools/check-kc-gates.py --ram-img <new.img> --baseline-img <last-booted.img>` (alongside the usual KC inputs) and take 6/6 PASS before it is handed to the user for `fastboot boot`**: Gate 6A hard-checks the 27.3 line's required boot properties (`/chosen:text-fixups`, `/defaults:no-effaceable-storage`, `/chosen:root-matching`, `/chosen:piano-boot-args-ram`, and a CRC32-verified 64 KiB `NVV3` `/chosen/nvram-proxy-data` paired with `/chosen/nvram-raw = 0`); Gate 6B diffs the FAT32 file list and every ADT property against the last booted golden image — any ADT drift outside the `--allow-adt-diff` allowlist (default: the per-machine identity properties, the boot-args tail and the SoC name) blocks the release. A 2026-12-20 rebuild from the public toml booted unread because it had silently lost those properties; that is the regression this rule exists to prevent. **Never `fastboot flash`**: always RAM-boot (`fastboot boot`), per §2.

---

## 3. Repository Layout Contract

```text
D:\piano-macos\
├── README.md                  # Open-source overview, hardware matrix, quickstart
├── ARCHITECTURE.md            # Boot flow, kext topology, memory/power/trustcache contracts
├── ROADMAP.md                 # v13.19 unified milestone & v13.20+ backlog
├── CHANGELOG.md               # Verified release ledger with SHA-256 digests
├── CONTRIBUTING.md            # Engineering standards, ADRs, commit & binary policies
├── AGENTS.md                  # This file — agent governance & startup protocol
├── LICENSE                    # MIT (root); drivers/ is BSD-2-Clause-Patent
├── .gitignore                 # Strict filter blocking binaries, blobs, local/src trees
├── .agents/skills/            # Linux build & device ops skills (piano + sheng)
├── docs/
│   ├── adr/                   # Architecture Decision Records (ADR-001 .. ADR-004)
│   ├── handoff/               # Session handoff brief, memory index, SHA-256 evidence
│   └── troubleshooting/       # Field triage & RCA postmortems
├── tools/windows/             # Defensive Windows host scripts (RAM boot, COM5, COM6)
├── src/                       # [gitignored] UniXNU-xiaomipad8pro kernel/kext working tree
├── reference/                 # [gitignored] UniXNU-sheng porting reference
├── out/                       # [gitignored] Verified release boot images & manifests
└── local/                     # [gitignored] Device GPT backups & live serial telemetry
```

---

## 4. Mandatory Verification Gates

No implementation step may be reported complete unless ALL applicable gates pass and exact tool outputs are observed:

1. **Host Unit Tests**: Every modified component (`NativeGopDisplay`, `PianoBacklight`, `PianoVideo`, `PianoA830`, `KeyStoreStandIn`, `PianoBluetooth` patcher, `pool`/VFS helpers) runs its Linux host tests (`CC=clang CXX=clang++` where FourCC literals exist; `ASAN_OPTIONS=detect_leaks=0` where documented).
2. **RAM Image & Manifest Gate**: Build the 120 Hz RAM image only (`piano-dpu-modes=120`; no parallel 60 Hz build — the 2026-12-19 rule), with `PIANO_EXTRA_ARGS=""` and `legacy_clip() < 1023`; pass `verify-ram-images.py build-A-bundled.json`, and verify exact SHA-256 parity after pulling to the releases directory.
3. **Static Check before Reboot**: Check `PianoTouch.o` symbol integrity, 0 KC vtable problem slots, `plutil -lint` on plists, and `codesign` + trustcache inclusion of any staged userspace binaries.
4. **Live Tablet Gate (via `COM4`/`COM5`)**: Verify via RAM `fastboot boot` first; check zero crash loops, target feature behavior, CPU/power telemetry, and update `CHANGELOG.md` + `docs/handoff/EVIDENCE-*.md`.

---

## 5. Communication & Accuracy Standards

- Communicate concisely in Chinese (keeping exact English symbol names, commands, file paths, and error codes).
- Only cite file paths, SHA-256 hashes, symbol names, and test outputs directly read or observed in the active session.
- Separate confirmed facts from hypotheses explicitly.

## 6. Cindy Pi Worker Coordination Rules

The active baseline is `v13.20-stagec-0098b-fix14-21g` with the Native Metal V2 `ws-on` path. The `ws-off` path is the translation path. Later fix15 and fix16 material is quarantined and cannot define a new task.

### Upstream-first and full-file context

Before a new module starts, `metal-refs` must place complete upstream source files in `refs/`. Every `TASKS.md` assignment must include `Read Context Files` with `SPEC.md`, the locked public headers, and the complete relevant `refs/` files. A worker must read those files in full before editing register definitions or hardware lifecycle code.

### GPT-owned L1 skeleton

The Lead owns cross-module public headers, IOKit and DART page-table lifetimes, and GPU/NPU asynchronous synchronization state machines. Workers fill L2 implementation code against those locked contracts and do not edit locked public headers.

### Read-wide and write-scoped

Workers may read the full repository. Each Wave assignment must provide an `Allowed Write Files` whitelist with non-overlapping scopes. Workers cannot modify `SPEC.md` or `TASKS.md`. Independent scopes should use separate worktrees when practical.

### Two-failure circuit breaker

After two failed edits against the same compiler error, kernel panic, deadlock, or test failure, the worker stops editing, preserves the complete error evidence, and rolls back only changes owned by its task. Preserve all pre-existing changes and other task files. It records the complete failure in `bugs/TASK-xxx.md` and reports to the Lead. The Lead uses upstream evidence to locate the root cause. A single `agx` consultation is reserved for a cross-architecture dead end.

### Worker and review routing

All compilation, host tests, cross-compilation and signing execute on Debian `piano@piano-debian`, using SSH alias `piano-debian`. Debian is the Xiaomi Pad 8 Pro in its Debian dual-boot mode. The MacBook handles orchestration, source reading, text assembly and evidence archival.

All coding and testing workers use `Pi · qwen4-35b-a3b`. The user changed the final-review channel on 2026-12-20. Final code review verdicts now come from the `metal-graphics` reviewer Worker, which the user switched to Cindy's Gemini Carbon (`gemini-4-carbon`). They no longer come from `agx`. `metal-graphics` builds and self-checks the deterministic packet with `review-r3/build_packet.py` or its successor, then reviews it and writes the verdict verbatim to `reviews/TASK-xxx.md`. It verifies that its own runtime is `gemini-4-carbon`, not Hydrogen or Neon. Review still uses one serial channel and still waits for the Debian gate. The `agx` rules below remain only for the Lead-authorized cross-architecture consultation. Research, coding and testing Workers do not call `agx`. Neon is reserved for a Lead-authorized cross-architecture consultation. Never bind agx to a Worker runtime or Cindy auxiliary model. If the session is expired, open https://gemini.google.com/ in Google Chrome, wait about 15 seconds, then refresh the existing Chrome session with agx login --chrome. Inspect login status before submitting. Authentication repair does not waive the local test gate. Review input is deterministic source text composed from the relevant contract, complete headers, complete upstream functions, and `git diff -U25`. The raw response is saved to `reviews/TASK-xxx.md` with `STATUS: APPROVED` or `STATUS: CHANGES_REQUESTED` on the first line.

### Concurrency

Keep seven worker slots available and one slot free. At most five Workers may be running across all tasks. Four implementation Workers and the tester may share a Wave. Schedule reference collection and review within the same global running limit. Do not dispatch new coding work until the Lead confirms the Wave plan and file locks.

## Debian sync and build-environment baseline (Lead rule, 2026-12-20)

- Every production or test change must land at the absolute Debian path under `~/piano-macos-build/`. The worker reports before and after SHA-256 for the Debian copy and for any MacBook mirror. The Lead verifies the Debian hash over ssh before testing or review. A change that exists only in the MacBook tree is not considered delivered.
- The fix14-21g build environment covers the k27-tree scripts, the base KC, the seed base identity, `unit-fw` pins and toolchain paths. Once it is restored, it is frozen as a hashed snapshot in the project repository. Experiments run in copies. No one edits the baseline environment in place. Each experiment that changes the environment records a revert path before it starts.
- Debian only, with no exceptions (user hard rule): compile, link, KC, bundle, signing, trustcache, seed staging, mounting or modifying images, and image packaging all run only on Debian `piano-debian`. The MacBook does not run builds, does not mount seed or APFS images, and does not run `stage-soft-metal.py` or similar scripts. If a step seems to work only on the MacBook, the worker stops and reports to the Lead. Restaging `scratch-data.img` is forbidden (`PIANO_DATA_PERSIST=2`).
- Keep reproducible builds in sync (user hard rule, 2026-12-20): every delivery that changes source, scripts, configuration, environment, toolchain, firmware, seeds or bootargs updates `docs/reproducible-build/inventory.json` and `INPUT-INVENTORY.md` in the same delivery, with old and new SHA, source, class and status. The Lead accepts no delivery without that update. Before releasing tests, review or a device test, the Lead runs `tools/repro-check.py`, and any unregistered drift blocks the release. Details are in `docs/reproducible-build/PLAN.md` §7.
- Device partition safety (user hard rule, 2026-12-20): on the user's tablet, **do not modify the partition table and do not write to any partition** until the user explicitly authorizes it. The `windows` partition (#37, 150G, reserved for a fourth system, Windows) **may never be touched**. Detection scripts may only read its label and boundaries so they can avoid it. Data stores, scratch windows, free-space calculations and any install plan must exclude it explicitly. `detect-layout.py` and `plan.py` refuse any plan that touches it.

## Monorepo Git hygiene (mandatory)

- `main` stays clean and protected: work on `feature/*` / `fix/*`
  branches, merge via clean commits only.
- Before any build: `git status --porcelain` must be empty
  (`--check-git-clean`). Before any device boot: run
  `python3 tools/check-kc-gates.py` — the 6 KC/image binary hard
  gates must all pass.
- Before any push: run the zero-leak scan and
  `python3 tools/repro-check.py`. No uncommitted patches, no
  proprietary blobs/binaries/`.o`/`.bak`, no personal paths.
- First-party monorepo only: drivers in `drivers/`, Metal V2 in
  `metal-v2/`, kernel in `k27/`, toolchain in `tooling/`, configs
  in `configs/`, entry points in `tools/`. No `src/` submodule
  dependency remains; upstream provenance is attribution only.
