# KC builder patches for the 27.3 (mac17j) collection

The 27.3 line's kernelcache is built by the k27 tree's KC builder (`k27/kc-build273-piano.py` over
`scripts/kc-build.py` and `scripts/kc_native.py`). These patches turn that builder into the 27.3
mac17j collection base; `tooling/k273/prepare-k27-tree.sh` applies them to the tree clone in an
idempotent loop (`--check` / `--reverse --check`) **after** `patches/k27-kc` (best-fit placement,
const-to-text) and **before** `patches/k273`. They are never copied into the tree by hand.

| Patch | File | What |
| --- | --- | --- |
| 0001 | `k27/kc-build273-piano.py` (new), `k27/kc27-layout.py`, `scripts/kc-build.py` | The macOS 27 kernelcache driver for the 27.3 mac17j collection (same arguments as `scripts/kc-build.py`: `KC KERNEL OUTPUT --keep … --native …`, with kc27's layout); `kc27-layout.py --natives` segment addresses; top-level unused-segment pruning (`__DATA_SPTM`, `__TEXT_BOOT_EXEC` — the SPTM kernel parts only Apple's kernel and dropped kexts use) |
| 0002 | `scripts/kc-build.py` | `cover_personality(entries)` injecting the `Piano cover multitouch` personality (`IOProviderClass=PianoKeyboardHID`, `Built-In=True`, `MT Built-In=True`, `ForceSupported=False`, `ActuationSupported=False`) into `com.apple.driver.AppleTopCaseDriverV2`; codeless-bundle preservation (`_PrelinkExecutableLoadAddr == (1 << 63) - 1`) so the personality-only bundle survives; `build_kernel_header(..., collection_subtype=kc.subtype)` aligning `com.apple.kernel` `cpusubtype` to the Fileset Root |

Both apply on top of `patches/k27-tree/0001..0003` + `patches/k27-kc/0001..0002` + `0001` above; the
top-level-segment pruning lives in `0001` (not `0002`), so `0002` carries only the cover-personality,
codeless-preservation and collection-subtype families. Measurements and the reasoning:
[docs/kc-space.md](../../docs/kc-space.md).

## Apply

`tooling/k273/prepare-k27-tree.sh` applies both automatically (the `k27-kc` loop, then the `k273-kc`
loop, each idempotent). To apply or remove them by hand against the configured tree:

```sh
. tooling/k27/k27-tree.sh                      # PIANO_K27_TREE from ~/.config/piano/env
git -C "$PIANO_K27_TREE" apply --check "$PWD"/patches/k273-kc/*.patch && \
  git -C "$PIANO_K27_TREE" apply "$PWD"/patches/k273-kc/*.patch
grep -c cover_personality "$PIANO_K27_TREE/scripts/kc-build.py"   # > 0: 0002 is in
```

To take them out again: `git -C "$PIANO_K27_TREE" apply -R` with the same files.