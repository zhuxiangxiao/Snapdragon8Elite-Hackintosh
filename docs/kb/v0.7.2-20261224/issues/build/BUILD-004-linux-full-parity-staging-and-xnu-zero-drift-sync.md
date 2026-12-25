# BUILD-004: Linux full-parity staging chain and the 204 live-XNU zero-drift sync

| Field | Value |
|---|---|
| ID | BUILD-004 |
| Subsystem | Linux build chain / k27 patch series |
| Status | resolved |
| Target | 26C5035r on SM8750, clean-clone Ubuntu 26.04 host, Debian-204 build host |
| Affected Files | tooling/linux/, tooling/k27/, k27/patches/k273/, scripts/, docs/reproducible-build/ |

## Symptom

A clean clone could not reach a feature-parity macOS userland: the SDK had
to come from an Apple-ID-authenticated source, 25 cumulative clean-clone
Ubuntu 26.04 build/boot/doc blockers remained, userland staging was
partial, the public k27 patch series had drifted from the Debian-204 live
XNU tree, and the TrustCache chain re-cut left stale references.

## Root Cause

The public repo had been validated against maintainer-side state, not
clean clones: (1) `MacOSX.sdk` acquisition depended on Apple-ID CDNs;
(2) the staging chain lacked full-parity userland coverage and a UniXNU ESP
multiboot deployer; (3) Data-volume planning was static; (4) the live XNU
on Debian-204 had accumulated fixes that were never synced back into
`k27/patches/`; (5) patch `0078` (mac_vfs open) hunks were aligned to a
pre-0028 state.

## Fix / Decision

- Fetch `MacOSX.sdk` zero-Apple-ID from the Apple public Software Update
  CDN (`7700e71`).
- Close seven, then the remaining eighteen, clean-clone Ubuntu 26.04
  build/boot/doc blockers (`26fbad4`, `4803f61`).
- Full-parity userland staging chain + pure UniXNU ESP multiboot deployer
  (`d537fe4`); adaptive Data-volume planning + tutorial-based install guide
  + stage CLI fix (`1f7a101`).
- Sync the Debian-204 live XNU zero-drift into the public patch series
  (`f7648b0`); align the 0078 mac_vfs open hunk to the post-0028 state
  (`5779cd1`); finalize the TrustCache-chain patch and kc-keep re-cut
  (`51d34ab`).
- Unify the clean-clone fixes, 204 XNU/k27-tree sync, and full-parity
  userland into one release state (`4f46fa2`); resolve all three Carbon
  review blockers and hardenings (`6f1a24d`).

## Verification & Guardrails

- Clean-clone Ubuntu 26.04 build reaches full-parity userland staging with
  RC=0 on the Debian build host.
- `python3 tools/check-oss-parity.py` and `python3 tools/repro-check.py
  --public` green; zero-leak scan before push.
- `git status --porcelain` empty before every build (`--check-git-clean`);
  `check-kc-gates.py` 6/6 per image.