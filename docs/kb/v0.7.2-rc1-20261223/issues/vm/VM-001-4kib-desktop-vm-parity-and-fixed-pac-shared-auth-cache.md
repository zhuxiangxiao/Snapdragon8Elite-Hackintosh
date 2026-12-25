# VM-001: 4 KiB desktop VM parity, fixed-PAC shared AUTH cache, and KVA-bounded compressor

| Field | Value |
|---|---|
| ID | VM-001 |
| Subsystem | XNU VM (k273 patch series) + Metal V2 GPU memory policy |
| Status | resolved |
| Target | 26C5035r on SM8750, 24 GB RAM, 4 KiB-page desktop |
| Affected Files | k27/patches/k273/0018-vm-4k-free-page-and-compressor-reserve-parity.patch, k27/patches/k273/0019-vm-share-authenticated-cache-mappings-fixed-pac.patch, k27/patches/k273/0020-vm-desktop-sizing-and-kva-bounded-compressor.patch, metal-v2 GPU memory policy |

## Symptom

On the 24 GB desktop target the VM layer lagged the 16 KiB-page baseline in
three measurable ways: free-page accounting and compressor reserve did not
match the 4 KiB desktop contract; authenticated cache mappings for
default-HW-key-signed tasks were remapped privately per task instead of
shared (fixed-PAC violation cost); and desktop sizing let the compressor
KVA budget grow unbounded against a shrinking window. Measured available
memory after the fixes: `main=22G` → avail 7.7 GiB → 5.70 GiB; `main=21G` →
avail 8.7 GiB → 6.00 GiB.

## Root Cause

Three independent XNU VM gaps in the k273 series: (1) the 4 KiB free-page
path and compressor reserve were not parity-checked against the desktop
sizing policy; (2) `SHARED_REGION_COMMON_AUTH` mappings were skipped for
default-HW-key-signed tasks, forcing a private auth remap per task under
fixed-PAC; (3) `ZONE_MAP_MAX` 8 GiB with `ZONE_MAP_VA_SIZE` 12→8 GiB left
the compressor KVA budget unswept — `vm_compressor_kva_budget` needed an
explicit `noswap_cap` 6 GiB plus `kmem_floor` 2 GiB. On the GPU side the
A830 driver had no soft cap on `reserveWired`, letting unique surfaces grow
without bound.

## Fix / Decision

- Patch `0018`: 4 KiB free-page + compressor-reserve parity (fca588a).
- Patch `0019`: `SHARED_REGION_COMMON_AUTH` shared mappings; skip the private
  auth remap for default-HW-key-signed tasks; new `vm_shared_auth` tunable
  (fca588a, enabled on k27-obj in c16787e).
- Patch `0020`: desktop sizing medium `msgb_large`; `ZONE_MAP_MAX` 8 GiB /
  `ZONE_MAP_VA_SIZE` 12→8 GiB via the k27-obj c16787e change;
  `vm_compressor_kva_budget` `noswap_cap` 6 GiB + `kmem_floor` 2 GiB.
- GPU: `reserveWired` soft cap via `piano-gpu-mem-alloc-cap-mib` sysctl,
  `piano-gpu-mem-unique-surface=1` default, and `owned_mapped_bytes_`
  accounting (fca588a).
- Rejected: keeping the 12 GiB zone VA — the 8 GiB zone with the bounded
  compressor budget measured stable at both 22G and 21G main sizes.

## Verification & Guardrails

- `python3 -m unittest discover -s tools/tests -p 'test_vm_kva_policy.py' -q`
  — KVA budget policy assertions (noswap_cap 6 GiB, kmem_floor 2 GiB) must
  stay green.
- `docs/kb/runbooks/memory-diagnostics.md` records the 6 GiB compressor
  ceiling procedure.
- Host tests `test_pagedvm.cpp` / `test_userclient.cpp` cover the shared-auth
  mapping path; `check-kc-gates.py` 6/6 per image before boot.