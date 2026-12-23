# BUILD-002: GitHub Actions Linux clean-room kernel build & Metal V2 CI

| Field | Value |
|---|---|
| ID | BUILD-002 |
| Subsystem | build (public-repo CI) |
| Status | in_progress |
| Target | Public repo CI on GitHub Actions (Linux containers + macOS runner) |
| Affected Files | .github/workflows/build-artifacts.yml (CI branch), k27 (XNU build), metal-v2 (bundle job) |

## Symptom

The public repo's `build-artifacts.yml` workflow, running a clean-room
XNU kernel build inside GitHub Actions Linux containers, stalls in two
places: (1) the Pass 1 kernel compile stops at `bsd_init.o.json` — a
compile/toolchain compatibility issue in the container environment;
(2) the `metal-v2-bundle` job has no working macOS runner configuration
yet, so the Metal user-space bundle cannot be produced by CI.

## Root Cause

1. **Pass 1 kernel build**: the container toolchain differs from the
   pinned Debian cross chain in versions or defaults around the
   `bsd_init.o` compilation step (JSON-driven compile descriptors), and
   the failure surfaces as a stall/compile error at that object rather
   than a clean diagnostic. The fix direction is aligning the container
   toolchain with the pinned chain's expectations for that step.
2. **Metal V2 bundle**: the bundle job needs a macOS runner to produce
   the signed app/bundle artifacts; the default runner selection does
   not provide the required environment, so the job needs an explicit,
   configurable macOS runner (e.g. `macos-15`).

## Fix / Decision

- Pass 1: adapt the container build to the `bsd_init.o.json`
  compile/toolchain compatibility issue (toolchain version/flags
  alignment), keeping the clean-room property — no prebuilt objects,
  everything compiled from source in CI.
- `metal-v2-bundle`: parameterize the runner (configurable /
  `macos-15`) so the job can run when a suitable macOS runner is
  available.
- Decision: proceed on a dedicated CI branch; the work does not block
  the real-machine mainline releases, which stay on the Debian cross
  chain (BUILD-001).

## Verification & Guardrails

- Done when: the `build-artifacts` job produces the complete Linux
  kernel artifact set in a clean container run, and the repo passes
  the 5/5 public-repo gates (unit tests, OSS parity, reproducible-build
  public hashes, privacy scan, buildability export).
- Interim: CI-branch progress is tracked here; status flips to
  `resolved` only after a full green container run.
- Guardrail: CI never commits build outputs back to the tree; artifact
  uploads stay in the workflow run, and the pinned-chain hashes
  (`repro-check.py --public`) remain the source of truth.