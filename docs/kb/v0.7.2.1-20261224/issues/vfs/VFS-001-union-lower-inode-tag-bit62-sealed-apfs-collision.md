# VFS-001: Union-lower inode tag bit 56 collides with sealed APFS SSV inodes — moved to bit 62

| Field | Value |
|---|---|
| ID | VFS-001 |
| Subsystem | mac_vfs union layer (k273 patch series) |
| Status | resolved |
| Target | 26C5035r on SM8750, sealed APFS SSV volume, macOS 27.3 kext base |
| Affected Files | k27/patches/k273/0024-vfs-union-lower-inode-tag-isolation.patch |

## Symptom

On a sealed APFS volume with SSV, `/.vol` lookups returned ENOENT and the
Dock rendered 15 question-mark icons: every sealed-snapshot inode was
mistaken for a union-lower inode by the VFS union layer.

## Root Cause

The union layer tagged lower-layer inodes with `VIRT_UNION_LOWER_INO_BIT`
at bit 56 (`1ULL<<56`). Sealed APFS SSV inodes have the form
`0x0fffffff_xxxxxxxx` — their high word natively carries bit 56 set — so
the tag test fired on genuine sealed inodes and routed them through the
union-lower path, breaking `/.vol` resolution.

## Fix / Decision

- Patch `0024` moves the tag to bit 62: `VIRT_UNION_LOWER_INO_BIT
  1ULL<<56 → 1ULL<<62`. Bits 60..63 are guaranteed zero by the VFS inode
  contract on this platform, so bit 62 is collision-free with sealed SSV
  inodes (`3827ed8`).
- Rejected: widening the mask instead of moving the bit — the union layer's
  tag test is a single-bit OR check throughout the series; moving the bit
  keeps every hunk valid and the round-trip identity provable.
- Round-trip proof: `tag(0x0fffffff00003ed1) == 0x4fffffff00003ed1` — the
  sealed inode keeps its identity and gains no false union tag.

## Verification & Guardrails

- `python3 tooling/k27/test-fetch-k27-tree.py` and the patch-series dry-run
  apply `0024` cleanly on the pinned k27-tree.
- Debian-204 zero-drift sync check: the public series applies with zero diff
  against the live tree (`3827ed8` closure).
- `check-kc-gates.py` 6/6 per image; `/.vol` + Dock verified on device after
  the re-cut.