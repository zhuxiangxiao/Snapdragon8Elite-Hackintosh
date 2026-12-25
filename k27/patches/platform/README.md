# `k27/patches/platform/`

Platform library patch series applied by `tooling/linux/bootstrap-k27-linux.sh` (`stage_platform()`) to a temporary copy of the pinned `ArmDTPlatform` source tree (never mutating `$RESEARCH/ArmDTPlatform`).

| Patch | Upstream base | Provenance | Purpose |
|---|---|---|---|
| `0001-armdt-exclude-options.patch` | `UniXNU/ArmDTPlatform @ e8bd8d5de395c6cbc00d762c1bef57dbd15a448d` (`ArmDTPlatform.cpp`, blob `317ce208b09fc881ed07c141a8222ab20c0cd2b7`) | `onepluspad-2pro-macos` `kernel/patches/xnu-12377.121.6/platform/armdt-options.patch` | Make `ArmDTPlatform::excludeList()` return `"('options')"` instead of `"()"` so `IODTPlatformExpert` does not publish a duplicate `IOPlatformDevice` at `/options` that blocks `IONVRAM`. |
