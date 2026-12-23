# ADR-002: KeyStoreStandIn Auth Boundary & `SecureToken` Disable Tag

- **Status**: Accepted (`SecureToken` applied live in `v13.18`; `KeyStoreStandIn.cpp` fix scheduled for `v13.19`)
- **Date**: 2026-12-07
- **Deciders**: `piano-macos` maintainers

---

## Context

Without Apple Silicon SEP hardware, local authentication on SM8750 relies on OpenDirectory (`opendirectoryd` `ShadowHash`) + `AppleCredentialManager` (`acm_fastsim=1`). Two failures occurred in `v13.18`:

1. **Change Password blocked (`"您的系统管理员不允许修改密码"`)**: `/Users/piano` lacked `;DisabledTags;SecureToken`, causing `opendirectoryd` to attempt creating a SecureToken/AKS credential on `ODRecordChangePassword`, fail against `KeyStoreStandIn` (`kIOReturnNotReady`), and return `eDSOperationFailed`.
2. **System Settings unlock password loop**: Live `COM5` telemetry (`com5_diag_v1318_p3.txt`) captured the exact failure in UID 501 `coreautha[4170]` & `coreauthd[1150]`:
   `Will verify using MKB -> (MobileKeyBag) Unexpected AppleKeyStore error: -536870212 -> MKB password verification for keybag 3 returned -1 -> PasscodeRejected`.
   This happens because `v13.8` added `piano-aks-ui=1` (Path C: `!isAdmin && fUiReadOnly && !canAccessKeys`) in `KeyStoreStandIn.cpp` to unblock Control Center & Widgets, inadvertently allowing unentitled UID 501 `coreautha` to open `AppleKeyStore` in `fReadOnlyState=true`. Seeing `AppleKeyStore` open, `coreautha` tries MobileKeyBag instead of falling back to OpenDirectory and hits `kAksError (-536870212)`.

---

## Decision

1. **Persist `;DisabledTags;SecureToken` on local users**: Already verified live on `/Users/piano` via `dscl . -append`; add this tag to the Linux data-seed builder for any future fresh seeds.
2. **Tighten `KeyStoreStandIn.cpp` `piano-aks-ui=1` Path C (`v13.19`)**:
   - Explicitly exclude authentication agents (`coreautha`, `coreauthd`, `SecurityAgent`, `AuthorizationHost`, `authd`) from Path C (or convert Path C into an explicit UI/widget allowlist covering `ControlCenter`, `NotificationCenter`, `chronod`, WidgetRenderers) so auth processes consistently receive `kIOReturnNotReady` (`0xe00002d8`), preserving `erhai`'s clean fallback to OpenDirectory + `acm_fastsim=1`.
   - Align `fReadOnlyState` unimplemented selector return code (`kAksUnsupported = 0xe00002c7` instead of `0xe00002bc`) matching `UniXNU-sheng`'s `NativeKeyStoreEvents.cpp`. Do **not** admit UID 501 `secd` so existing login keychains stay intact.

---

## Consequences

- Change Password works natively (verified in `v13.18-live-hotfixes`).
- Settings authentication locks validate against `opendirectoryd` on the first attempt without breaking Control Center or Widgets.
