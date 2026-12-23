# GPU-001: Native Metal V2 — restricted flag, 5632 MiB proc cap, lease leak

| Field | Value |
|---|---|
| ID | GPU-001 |
| Subsystem | NativeAdrenoMetalV2 (GPU user-space driver) |
| Status | resolved |
| Target | 26C5035r on Adreno 830 |
| Affected Files | metal-v2 (bundle staging), configs/profiles/piano-120hz-v2.toml, drivers/PianoA830 (sysctl surface) |

## Symptom

Three deployment-time failures: (1) `WebKit.GPU` (the sandboxed GPU
process) failed to `mmap` the Metal bundle's mappings on a freshly
installed bundle; (2) large single-process Metal allocations hit a cap far
below what the 24 GB device can back; (3) a `serviceMatching()` call
pattern leaked an `OSDictionary` per call, growing memory without bound in
long sessions.

## Root Cause

1. XNU's patch-0078 restriction path requires bundles loaded into
   restricted contexts to carry the `restricted` file flag and root:wheel
   ownership; a bundle copied without `chflags -R restricted` is rejected
   for sandboxed `mmap` even when the signature is valid.
2. The per-process Metal ceiling defaulted below the device's real
   capacity; the kernel side already backs 512 GiB VA with a 7168 MiB
   paged cap and 32768 object limit, but the process cap was the binding
   constraint.
3. `serviceMatching()` with an inline-constructed `OSDictionary` argument
   leaked the dictionary — the matching call takes ownership only of the
   selector string, not the dictionary, so each call stranded one.

## Fix / Decision

- Deploy with `chown root:wheel` + `chflags -R restricted` on
  `NativeAdrenoMetalV2.bundle` (both flags are mandatory; either alone
  fails patch-0078's check for the `WebKit.GPU` sandbox context).
- Relaxed the single-process Metal ceiling with
  `piano-gpu-mem-proc-cap-mib=5632` — chosen so one process can use a
  5.5 GiB heap while the 7168 MiB paged cap and 512 GiB VA space keep
  headroom for WindowServer and other GPU clients.
- Fixed the leak by hoisting the `OSDictionary` out of the
  `serviceMatching()` argument (release it explicitly after the call).
- Related kernel surface (read-only from user space):
  `machdep.piano_gpu_max_available_mhz`, `machdep.piano_gpu_max_mhz`,
  `machdep.piano_gpu_irq_active`, `machdep.piano_gpu_v2_ws` — the status
  panel reads these; they are not write-tunables in this build.

## Verification & Guardrails

- Post-deploy: `WebKit.GPU` sandboxed clients (Safari canvas) render
  without `mmap` failures; `ls -lO` on the bundle shows `restricted` +
  `root wheel`.
- Memory: a long session with steady GPU use shows flat resident memory
  (the leak regression test), and a 5 GiB-class allocation succeeds.
- Guardrail: every bundle install path (stage script, sync script, manual
  copy) must apply both ownership and the restricted flag — treat them as
  one atomic step.