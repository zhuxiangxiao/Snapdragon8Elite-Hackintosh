// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// keystore_ecosystem_policy.h — ADR-002-compliant AppleKeyStore admission,
// selector gating, and iServices Platform Identity validator for Xiaomi Pad 8 Pro
// (piano, SM8750, macOS 27.3 26C5035r).
//
// Designed as pure C++17 with zero kernel or Apple SDK dependencies so it can
// serve as the shared policy contract between Linux host tests and kernel
// KeyStoreStandIn integration.

#ifndef PIANO_ICLOUD_KEYSTORE_ECOSYSTEM_POLICY_H
#define PIANO_ICLOUD_KEYSTORE_ECOSYSTEM_POLICY_H

#include <cctype>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace piano::keystore {

// ---------------------------------------------------------------------------
// KeyStore selectors & return codes (matching KeyStoreStandIn.cpp)
// ---------------------------------------------------------------------------

constexpr uint32_t kSelCreateBag = 2;
constexpr uint32_t kSelSaveBag = 3;
constexpr uint32_t kSelUnloadBag = 4;
constexpr uint32_t kSelSetSystem = 5;
constexpr uint32_t kSelLoadBag = 6;
constexpr uint32_t kSelLockState = 7;
constexpr uint32_t kSelNoop0 = 0;
constexpr uint32_t kSelNoop9 = 9;
constexpr uint32_t kSelWrapKey = 10;
constexpr uint32_t kSelUnwrapKey = 11;
constexpr uint32_t kSelUnlockBag = 12;
constexpr uint32_t kSelLockBag = 13;
constexpr uint32_t kSelGetSystem = 14;
constexpr uint32_t kSelDeviceState = 17;
constexpr uint32_t kSelBagUuid = 23;
constexpr uint32_t kSelNoop26 = 26;
constexpr uint32_t kSelNoop27 = 27;
constexpr uint32_t kSelGetConfig = 31;
constexpr uint32_t kSelExtendedDeviceState = 35;
constexpr uint32_t kSelGeneration = 40;
constexpr uint32_t kSelRefKeyOp = 43;
constexpr uint32_t kSelNoop55 = 55;
constexpr uint32_t kSelFvMultiplexer = 84;
constexpr uint32_t kSelNoop101 = 101;
constexpr uint32_t kSelNoop102 = 102;
constexpr uint32_t kSelCacheFlow = 160;

constexpr uint32_t kCapState = 1u << 0;
constexpr uint32_t kCapKeys = 1u << 1;
constexpr uint32_t kCapBags = 1u << 2;

constexpr uint32_t kMinUserUid = 500;
constexpr int32_t kStagingHandle = 1;
constexpr int32_t kSessionHandle = -2;
constexpr int32_t kSystemAliasHandle = -3;
constexpr size_t kUkb2BlobBytes = 24;
constexpr uint32_t kUkb2Version = 1;

constexpr uint64_t kFvOpSidpStatus = 0x1a;

// DER SEQUENCE(0x17){ OCTET STRING(0x15) } of 21 zero bytes: unprovisioned SIDP status.
constexpr uint8_t kFvSidpStatusReply[25] = {0x30, 0x17, 0x04, 0x15};

constexpr int32_t kIorSuccess = 0;
constexpr int32_t kIorBadArgument = static_cast<int32_t>(0xe00002c2u);
constexpr int32_t kIorNotReady = static_cast<int32_t>(0xe00002d8u);
constexpr int32_t kIorNotPermitted = static_cast<int32_t>(0xe00002e2u);
constexpr int32_t kAksError = static_cast<int32_t>(0xe00002bcu);
constexpr int32_t kAksUnsupported = static_cast<int32_t>(0xe00002c7u);
constexpr int32_t kAksNotFound = static_cast<int32_t>(0xe00002f0u);

// XNU BSD p_comm MAXCOMLEN = 16 characters (+ NUL). Names longer than 16 chars
// (such as "AuthorizationHost", "identityservicesd", "fairplaydeviceidentityd")
// arrive from proc_name() truncated to 16 chars.
constexpr size_t kXnuMaxCommLen = 16;

enum class EcosystemDaemonClass : uint8_t {
    Unknown = 0,
    SystemKeychainAdmin = 1,     // root + com.apple.keystore.access-keychain-keys
    BluetoothAdmin = 2,          // root + com.apple.BluetoothServices (bluetoothd)
    UserKeychainDaemon = 3,      // !isAdmin + secd + access-keychain-keys
    HomeKitRefKeyDaemon = 4,     // !isAdmin + homed / willowd
    AuthUiRole1 = 5,             // ADR-002: coreautha / LocalAuthentica* / CoreAuth*
    AuthCoreRole2 = 6,           // ADR-002: coreauthd
    AuthOrKeybagBlocked = 7,     // ADR-002: SecurityAgent / AuthorizationHost / authd / loginwindow / opendirectoryd / keybagd
    EcosystemIdentityOrSync = 8, // akd / apsd / cloudd / bird / identityservicesd / imagent / sharingd / rapportd / findmydeviced / searchpartyd / trustd / ctkd / fairplayd / adid / fairplaydeviceidentityd / accountsd / cdpd
    AppleKeyStoreBagAdmin = 9    // root + domain.select + config.set.user_uuid (applekeystored -> UKB2 UserBagStore)
};

enum class AksAuthMode : uint32_t {
    RefuseAll = 0,              // Legacy fail-closed for auth UI & coreauthd
    NotFoundOnUidBag = 1,       // Default ADR-002: kAksNotFound on <= -500 for authRole != 0
    RefuseCoreAuthd = 2,        // Allow role=1, refuse coreauthd role=2
    NotFoundAllAuth = 3,        // Force kAksNotFound on all state reads for role != 0
    UnsupportedAllAuth = 4,     // Force kAksUnsupported for role != 0
    LockedStateSls3 = 5         // Return sls=3 for role != 0
};

struct CallerContext {
    const char *procName = nullptr;
    bool isAdmin = false;
    bool canAccessKeys = false;
    bool hasBluetoothServices = false;
    bool uiReadOnly = true;
    uint32_t aksAuthMode = 1;
    bool enableEcosystemAllowlist = true;
    bool hasDomainSelect = false;
    bool hasSetUserUuid = false;
    uint32_t callerUid = 0;
};

struct OpenDecision {
    bool allowed = false;
    int32_t returnCode = kIorNotReady;
    bool readOnlyState = false;
    bool grantCanAccessKeys = false;
    uint8_t authRole = 0;
    bool isUserSecd = false;
    bool isEcosystemReadOnly = false;
    EcosystemDaemonClass daemonClass = EcosystemDaemonClass::Unknown;
    const char *reason = "unclassified";
    uint32_t capabilityMask = 0;
    uint32_t callerUid = 0;
};

struct SelectorAccessRequest {
    uint32_t selector = 0;
    uint32_t scalarInputCount = 0;
    uint64_t scalarInput0 = 0;
    uint32_t scalarOutputCount = 0;
};

struct SelectorDecision {
    int32_t returnCode = kAksError;
    bool permitted = false;
    bool returnsSidpZeroBlob = false;
    uint64_t reportedLockState = 0;
    uint32_t reportedSls = 2; // kUnlockedState default
    const char *note = "";
};

namespace detail {

inline bool strEquals(const char *a, const char *b)
{
    return a && b && std::strcmp(a, b) == 0;
}

inline bool strStartsWith(const char *s, const char *prefix, size_t prefixLen)
{
    return s && prefix && std::strncmp(s, prefix, prefixLen) == 0;
}

// Matches exact full name OR XNU 16-char p_comm truncation when fullName > 16 chars.
inline bool equalsCommOrFullName(const char *who, const char *fullName)
{
    if (!who || !fullName)
        return false;
    if (std::strcmp(who, fullName) == 0)
        return true;
    const size_t fullLen = std::strlen(fullName);
    if (fullLen > kXnuMaxCommLen) {
        return std::strncmp(who, fullName, kXnuMaxCommLen) == 0 && who[kXnuMaxCommLen] == '\0';
    }
    return false;
}

inline char asciiUpper(char c)
{
    if (c >= 'a' && c <= 'z')
        return static_cast<char>(c - 'a' + 'A');
    return c;
}

inline char asciiLower(char c)
{
    if (c >= 'A' && c <= 'Z')
        return static_cast<char>(c - 'A' + 'a');
    return c;
}

inline bool isUpperAlnum(char c)
{
    return (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
}

inline bool iequals(const char *a, const char *b)
{
    if (!a || !b)
        return false;
    while (*a && *b) {
        if (asciiUpper(*a) != asciiUpper(*b))
            return false;
        ++a;
        ++b;
    }
    return *a == '\0' && *b == '\0';
}

inline bool isAllSameChar(const char *s, size_t len)
{
    if (!s || len == 0)
        return true;
    const char first = s[0];
    for (size_t i = 1; i < len; ++i) {
        if (s[i] != first)
            return false;
    }
    return true;
}

inline bool containsCaseInsensitive(const char *haystack, const char *needle)
{
    if (!haystack || !needle || !*needle)
        return false;
    const size_t nlen = std::strlen(needle);
    const size_t hlen = std::strlen(haystack);
    if (nlen > hlen)
        return false;
    for (size_t i = 0; i + nlen <= hlen; ++i) {
        bool match = true;
        for (size_t j = 0; j < nlen; ++j) {
            if (asciiUpper(haystack[i + j]) != asciiUpper(needle[j])) {
                match = false;
                break;
            }
        }
        if (match)
            return true;
    }
    return false;
}

}  // namespace detail

inline bool normBagHandle(uint64_t raw, int32_t &out)
{
    const uint64_t hi = raw >> 32;
    if (hi != 0 && hi != 0xffffffffULL)
        return false;
    out = static_cast<int32_t>(static_cast<uint32_t>(raw));
    return !(hi == 0xffffffffULL && out >= 0);
}

inline bool isSystemBagHandle(uint64_t handle)
{
    int32_t h = 0;
    return normBagHandle(handle, h) && (h == 0 || h == kSystemAliasHandle);
}

inline bool isPerUserUidBagHandle(uint64_t handle)
{
    int32_t h = 0;
    return normBagHandle(handle, h) && h <= -static_cast<int32_t>(kMinUserUid);
}

inline bool isAuthUiRole1Process(const char *who)
{
    if (!who || !who[0])
        return false;
    return detail::strEquals(who, "coreautha") ||
           detail::strStartsWith(who, "LocalAuthentica", 15) ||
           detail::strStartsWith(who, "CoreAuth", 8);
}

inline bool isCoreAuthdProcess(const char *who)
{
    return detail::strEquals(who, "coreauthd");
}

inline bool isHardBlockedAuthOrKeybagProcess(const char *who)
{
    if (!who || !who[0])
        return false;
    return detail::strEquals(who, "SecurityAgent") ||
           detail::equalsCommOrFullName(who, "AuthorizationHost") ||
           detail::strEquals(who, "authd") ||
           detail::strEquals(who, "loginwindow") ||
           detail::strEquals(who, "opendirectoryd") ||
           detail::strEquals(who, "keybagd");
}

inline bool isAuthOrKeybagProcess(const char *who)
{
    return isAuthUiRole1Process(who) ||
           isCoreAuthdProcess(who) ||
           isHardBlockedAuthOrKeybagProcess(who);
}

inline bool isEcosystemServiceProcess(const char *who)
{
    if (!who || !who[0])
        return false;
    // Never classify auth or keybag callers as ecosystem services.
    if (isAuthOrKeybagProcess(who))
        return false;

    static constexpr const char *kEcosystemDaemons[] = {
        "akd",
        "apsd",
        "cloudd",
        "bird",
        "identityservicesd",
        "imagent",
        "sharingd",
        "rapportd",
        "findmydeviced",
        "searchpartyd",
        "trustd",
        "ctkd",
        "fairplayd",
        "fairplaydeviceidentityd",
        "adid",
        "accountsd",
        "cdpd"
    };

    for (const char *name : kEcosystemDaemons) {
        if (detail::equalsCommOrFullName(who, name))
            return true;
    }
    return false;
}

inline EcosystemDaemonClass classifyCallerProcess(const CallerContext &ctx)
{
    const char *who = ctx.procName ? ctx.procName : "";

    // ADR-002 security boundary first: auth/keybag names are always classified strictly.
    if (isAuthUiRole1Process(who))
        return EcosystemDaemonClass::AuthUiRole1;
    if (isCoreAuthdProcess(who))
        return EcosystemDaemonClass::AuthCoreRole2;
    if (isHardBlockedAuthOrKeybagProcess(who))
        return EcosystemDaemonClass::AuthOrKeybagBlocked;

    if (!ctx.isAdmin && ctx.canAccessKeys && detail::strEquals(who, "secd"))
        return EcosystemDaemonClass::UserKeychainDaemon;

    if (!ctx.isAdmin && (detail::strEquals(who, "homed") || detail::strEquals(who, "willowd")))
        return EcosystemDaemonClass::HomeKitRefKeyDaemon;

    if (ctx.isAdmin && ctx.hasDomainSelect && ctx.hasSetUserUuid)
        return EcosystemDaemonClass::AppleKeyStoreBagAdmin;

    if (ctx.isAdmin && ctx.canAccessKeys)
        return EcosystemDaemonClass::SystemKeychainAdmin;

    if (ctx.isAdmin && ctx.hasBluetoothServices)
        return EcosystemDaemonClass::BluetoothAdmin;

    if (isEcosystemServiceProcess(who))
        return EcosystemDaemonClass::EcosystemIdentityOrSync;

    return EcosystemDaemonClass::Unknown;
}

inline OpenDecision evaluateKeyStoreOpen(const CallerContext &ctx)
{
    OpenDecision d{};
    const char *who = ctx.procName ? ctx.procName : "";
    const EcosystemDaemonClass cls = classifyCallerProcess(ctx);
    d.daemonClass = cls;

    const uint32_t mode = (ctx.aksAuthMode > 5) ? 5 : ctx.aksAuthMode;

    // 1. Strict ADR-002 boundary for hard-blocked auth/keybag daemons.
    if (cls == EcosystemDaemonClass::AuthOrKeybagBlocked) {
        d.allowed = false;
        d.returnCode = kIorNotReady;
        d.reason = "ADR-002: blocked auth/keybag process must use OpenDirectory/acm_fastsim";
        return d;
    }

    // 2. ADR-002 role=1 auth UI callers (coreautha / LocalAuthentication* / CoreAuth*).
    if (cls == EcosystemDaemonClass::AuthUiRole1) {
        if (!ctx.uiReadOnly || mode == 0) {
            d.allowed = false;
            d.returnCode = kIorNotReady;
            d.reason = ctx.uiReadOnly ? "ADR-002: piano_aks_auth=0 refuses role=1"
                                      : "uiReadOnly disabled";
            return d;
        }
        d.allowed = true;
        d.returnCode = kIorSuccess;
        d.readOnlyState = true;
        d.grantCanAccessKeys = false;
        d.authRole = 1;
        d.capabilityMask = kCapState;
        d.callerUid = ctx.callerUid;
        d.reason = "ADR-002: authRole=1 read-only state";
        return d;
    }

    // 3. ADR-002 role=2 coreauthd caller (never gets kCapKeys even if admin + access-keychain-keys).
    if (cls == EcosystemDaemonClass::AuthCoreRole2) {
        if ((!ctx.uiReadOnly && !(ctx.isAdmin && ctx.canAccessKeys)) || mode == 0 || mode == 2) {
            d.allowed = false;
            d.returnCode = kIorNotReady;
            d.reason = (!ctx.uiReadOnly && !(ctx.isAdmin && ctx.canAccessKeys))
                           ? "uiReadOnly disabled"
                           : "ADR-002: piano_aks_auth mode refuses coreauthd";
            return d;
        }
        d.allowed = true;
        d.returnCode = kIorSuccess;
        d.readOnlyState = true;
        d.grantCanAccessKeys = false;
        d.authRole = 2;
        d.capabilityMask = kCapState;
        d.callerUid = ctx.callerUid;
        d.reason = "ADR-002: coreauthd authRole=2 read-only state";
        return d;
    }

    // 3b. Root applekeystored (domain.select + config.set.user_uuid -> kCapState | kCapBags, no key wrap).
    if (cls == EcosystemDaemonClass::AppleKeyStoreBagAdmin) {
        d.allowed = true;
        d.returnCode = kIorSuccess;
        d.readOnlyState = false;
        d.grantCanAccessKeys = false;
        d.authRole = 0;
        d.capabilityMask = kCapState | kCapBags;
        d.callerUid = ctx.callerUid;
        d.reason = "admin + domain.select + config.set.user_uuid (UKB2 bag store)";
        return d;
    }

    // 4. Root system keychain daemons (e.g. securityd_system).
    if (cls == EcosystemDaemonClass::SystemKeychainAdmin) {
        d.allowed = true;
        d.returnCode = kIorSuccess;
        d.readOnlyState = false;
        d.grantCanAccessKeys = true;
        d.authRole = 0;
        d.capabilityMask = kCapState | kCapKeys;
        d.callerUid = ctx.callerUid;
        d.reason = "admin + access-keychain-keys";
        return d;
    }

    // 5. Root Bluetooth daemon (bluetoothd with com.apple.BluetoothServices).
    // Strict erhai parity: kCapState only (no key ops, no user bag management).
    if (cls == EcosystemDaemonClass::BluetoothAdmin) {
        d.allowed = true;
        d.returnCode = kIorSuccess;
        d.readOnlyState = false;
        d.grantCanAccessKeys = false;
        d.authRole = 0;
        d.capabilityMask = kCapState;
        d.callerUid = ctx.callerUid;
        d.reason = "admin + BluetoothServices (kCapState system state only)";
        return d;
    }

    // 6. UID 501 user keychain daemon (secd with access-keychain-keys).
    if (cls == EcosystemDaemonClass::UserKeychainDaemon) {
        d.allowed = true;
        d.returnCode = kIorSuccess;
        d.readOnlyState = false;
        d.grantCanAccessKeys = true;
        d.authRole = 0;
        d.isUserSecd = true;
        d.capabilityMask = kCapState | kCapKeys;
        d.callerUid = ctx.callerUid;
        d.reason = "user secd + access-keychain-keys (RefKey/keychain ops enabled)";
        return d;
    }

    // 7. HomeKit / HAP daemons (homed, willowd) retain existing policy.
    if (cls == EcosystemDaemonClass::HomeKitRefKeyDaemon) {
        d.allowed = true;
        d.returnCode = kIorSuccess;
        d.readOnlyState = !ctx.canAccessKeys;
        d.grantCanAccessKeys = ctx.canAccessKeys;
        d.authRole = 0;
        d.capabilityMask = kCapState | (ctx.canAccessKeys ? kCapKeys : 0u);
        d.callerUid = ctx.callerUid;
        d.reason = ctx.canAccessKeys ? "homed/willowd with key entitlement"
                                     : "homed/willowd read-only state";
        return d;
    }

    // 8. Apple ecosystem / iServices / Push / CloudKit / Continuity / FairPlay daemons.
    // Even if running as root (!canAccessKeys) or non-root with unverified access-keychain-keys,
    // admit ONLY in strict readOnlyState=true with grantCanAccessKeys=false when uiReadOnly=true
    // and ecosystem allowlist is enabled.
    if (cls == EcosystemDaemonClass::EcosystemIdentityOrSync) {
        if (!ctx.uiReadOnly) {
            d.allowed = false;
            d.returnCode = kIorNotReady;
            d.reason = "uiReadOnly disabled";
            return d;
        }
        if (ctx.enableEcosystemAllowlist) {
            d.allowed = true;
            d.returnCode = kIorSuccess;
            d.readOnlyState = true;
            d.grantCanAccessKeys = false;
            d.authRole = 0;
            d.isEcosystemReadOnly = true;
            d.capabilityMask = kCapState;
            d.callerUid = ctx.callerUid;
            d.reason = "ecosystem daemon admitted in strict read-only state (no key ops)";
            return d;
        }
        // Baseline (unpatched KeyStoreStandIn.cpp) behavior:
        if (!ctx.isAdmin && !ctx.canAccessKeys) {
            d.allowed = true;
            d.returnCode = kIorSuccess;
            d.readOnlyState = true;
            d.grantCanAccessKeys = false;
            d.authRole = 0;
            d.capabilityMask = kCapState;
            d.callerUid = ctx.callerUid;
            d.reason = "legacy Path C3 read-only fallback";
            return d;
        }
        d.allowed = false;
        d.returnCode = kIorNotReady;
        d.reason = ctx.isAdmin ? "baseline refuses root daemon without key/BT entitlement"
                               : "baseline refuses non-secd daemon carrying access-keychain-keys";
        return d;
    }

    // 9. Generic UI/app clients (!isAdmin && !canAccessKeys && uiReadOnly) per Path C3.
    if (ctx.uiReadOnly && !ctx.isAdmin && !ctx.canAccessKeys && !isAuthOrKeybagProcess(who)) {
        d.allowed = true;
        d.returnCode = kIorSuccess;
        d.readOnlyState = true;
        d.grantCanAccessKeys = false;
        d.authRole = 0;
        d.capabilityMask = kCapState;
        d.callerUid = ctx.callerUid;
        d.reason = "non-admin non-entitled UI/daemon read-only state";
        return d;
    }

    // 10. All remaining callers refused.
    d.allowed = false;
    d.returnCode = kIorNotReady;
    d.reason = ctx.isAdmin ? "refused admin caller without required entitlement"
                           : "refused non-admin caller (entitled non-secd or uiReadOnly=0)";
    return d;
}

inline SelectorDecision evaluateSelectorGate(const OpenDecision &client,
                                             const SelectorAccessRequest &req,
                                             uint32_t aksAuthMode)
{
    SelectorDecision sd{};
    if (!client.allowed) {
        sd.returnCode = kIorNotReady;
        sd.note = "client open was refused";
        return sd;
    }

    const uint8_t role = client.authRole;
    const uint32_t mode = role ? ((aksAuthMode > 5) ? 5 : aksAuthMode) : 0;

    if (role != 0 && mode == 0) {
        sd.returnCode = kIorNotReady;
        sd.note = "role!=0 with mode=0 returns kIOReturnNotReady";
        return sd;
    }

    const bool roNonAuth = client.readOnlyState && (role == 0);
    const bool hasCapBags = (client.capabilityMask & kCapBags) != 0;
    const bool hasCapKeys = (client.capabilityMask & kCapKeys) != 0 || client.grantCanAccessKeys;
    const bool allowAllBags = roNonAuth || (role != 0 && mode == 5) || hasCapKeys || hasCapBags;
    const bool returnNotFoundOnUidBag = (role != 0) && (mode != 5);

    auto canQueryHandle = [&](uint64_t handle, int32_t *errOut = nullptr) -> bool {
        if (isSystemBagHandle(handle))
            return true;
        int32_t h = 0;
        if (!normBagHandle(handle, h)) {
            if (errOut) *errOut = kAksError;
            return false;
        }
        if (h == kStagingHandle) {
            if (!hasCapBags) {
                if (errOut) *errOut = kAksError;
                return false;
            }
            return true;
        }
        if (h == kSessionHandle) {
            if (returnNotFoundOnUidBag) {
                if (errOut) *errOut = kAksNotFound;
                return false;
            }
            if (roNonAuth || (hasCapKeys && client.callerUid >= kMinUserUid))
                return true;
            if (errOut) *errOut = kAksError;
            return false;
        }
        if (h < -3) {
            const int64_t neg = -static_cast<int64_t>(h);
            if (neg < kMinUserUid || neg > 0x7fffffffLL) {
                if (errOut) *errOut = kAksNotFound;
                return false;
            }
            const uint32_t uid = static_cast<uint32_t>(neg);
            if (returnNotFoundOnUidBag) {
                if (errOut) *errOut = kAksNotFound;
                return false;
            }
            if (roNonAuth || (role != 0 && mode == 5) || hasCapBags)
                return true;
            if (hasCapKeys && client.callerUid >= kMinUserUid && uid == client.callerUid)
                return true;
            if (errOut) *errOut = kAksNotFound;
            return false;
        }
        if (errOut) *errOut = kAksError;
        return false;
    };

    uint32_t sls = 2; // kUnlockedState
    uint64_t lockVal = 1; // kUnlockedSinceBoot

    if (role != 0) {
        if (mode == 3 &&
            (req.selector == kSelDeviceState || req.selector == kSelExtendedDeviceState ||
             req.selector == kSelLockState)) {
            sd.returnCode = kAksNotFound;
            sd.note = "mode=3 returns kAksNotFound";
            return sd;
        }
        if (mode == 4 &&
            (req.selector == kSelDeviceState || req.selector == kSelExtendedDeviceState ||
             req.selector == kSelLockState || req.selector == kSelGetSystem)) {
            sd.returnCode = kAksUnsupported;
            sd.note = "mode=4 returns kAksUnsupported";
            return sd;
        }
        if (mode == 5) {
            sls = 3;
        }
    }

    sd.reportedLockState = lockVal;
    sd.reportedSls = sls;

    switch (req.selector) {
    case kSelNoop0:
    case kSelNoop9:
    case kSelNoop26:
    case kSelNoop27:
    case kSelNoop55:
    case kSelNoop101:
    case kSelNoop102:
        sd.returnCode = kIorSuccess;
        sd.permitted = true;
        sd.note = "noop selector success";
        return sd;

    case kSelCreateBag:
    case kSelSaveBag:
    case kSelUnloadBag:
    case kSelSetSystem:
    case kSelLoadBag:
    case kSelUnlockBag:
    case kSelLockBag:
        if (!hasCapBags) {
            sd.returnCode = kIorNotPermitted;
            sd.note = "UKB2 bag lifecycle requires kCapBags (applekeystored)";
            return sd;
        }
        sd.returnCode = kIorSuccess;
        sd.permitted = true;
        return sd;

    case kSelCacheFlow: {
        int32_t rc = kAksError;
        if (req.scalarInputCount > 0 && !canQueryHandle(req.scalarInput0, &rc)) {
            sd.returnCode = kAksError;
            sd.note = "invalid or unauthorized bag handle in cache flow";
            return sd;
        }
        sd.returnCode = kIorSuccess;
        sd.permitted = true;
        return sd;
    }

    case kSelGetSystem:
        if (req.scalarOutputCount < 1) {
            sd.returnCode = kIorBadArgument;
            return sd;
        }
        if (req.scalarInputCount > 0) {
            int32_t h = 0;
            if (!normBagHandle(req.scalarInput0, h)) {
                sd.returnCode = kAksError;
                return sd;
            }
            if (h != 0 && !(h == kSystemAliasHandle && client.callerUid == 0)) {
                uint32_t targetUid = 0;
                if (h == kSystemAliasHandle && client.callerUid >= kMinUserUid)
                    targetUid = client.callerUid;
                else if (h >= static_cast<int32_t>(kMinUserUid))
                    targetUid = static_cast<uint32_t>(h);
                else {
                    sd.returnCode = kAksError;
                    return sd;
                }
                if (returnNotFoundOnUidBag) {
                    sd.returnCode = kAksNotFound;
                    return sd;
                }
                if (!hasCapBags && !(hasCapKeys && client.callerUid >= kMinUserUid && targetUid == client.callerUid) &&
                    !(roNonAuth || (role != 0 && mode == 5))) {
                    sd.returnCode = kAksNotFound;
                    return sd;
                }
            }
        }
        sd.returnCode = kIorSuccess;
        sd.permitted = true;
        return sd;

    case kSelLockState: {
        if (req.scalarInputCount != 1 || req.scalarOutputCount != 1) {
            sd.returnCode = kIorBadArgument;
            return sd;
        }
        if (returnNotFoundOnUidBag && isPerUserUidBagHandle(req.scalarInput0)) {
            sd.returnCode = kAksNotFound;
            sd.note = "ADR-002 role!=0 kAksNotFound on UID bag";
            return sd;
        }
        int32_t err = kAksError;
        if (!canQueryHandle(req.scalarInput0, &err)) {
            sd.returnCode = kAksError;
            return sd;
        }
        sd.returnCode = kIorSuccess;
        sd.permitted = true;
        return sd;
    }

    case kSelDeviceState:
    case kSelExtendedDeviceState: {
        if (req.scalarInputCount > 1 || req.scalarOutputCount != 0) {
            sd.returnCode = kIorBadArgument;
            return sd;
        }
        if (returnNotFoundOnUidBag && req.scalarInputCount == 1 &&
            isPerUserUidBagHandle(req.scalarInput0)) {
            sd.returnCode = kAksNotFound;
            sd.note = "ADR-002 role!=0 kAksNotFound on UID bag";
            return sd;
        }
        int32_t err = kAksError;
        if (req.scalarInputCount == 1 && !canQueryHandle(req.scalarInput0, &err)) {
            sd.returnCode = err;
            return sd;
        }
        sd.returnCode = kIorSuccess;
        sd.permitted = true;
        return sd;
    }

    case kSelGetConfig:
        if (req.scalarInputCount > 1 || req.scalarOutputCount != 0) {
            sd.returnCode = kIorBadArgument;
            return sd;
        }
        sd.returnCode = kIorSuccess;
        sd.permitted = true;
        return sd;

    case kSelWrapKey:
    case kSelUnwrapKey:
    case kSelRefKeyOp:
        if (client.readOnlyState) {
            sd.returnCode = kAksUnsupported;
            sd.note = "readOnlyState blocks wrap/unwrap/RefKey";
            return sd;
        }
        if (!hasCapKeys) {
            sd.returnCode = kIorNotPermitted;
            sd.note = "missing kCapKeys blocks wrap/unwrap/RefKey";
            return sd;
        }
        if (!allowAllBags || (req.scalarInputCount > 0 && !canQueryHandle(req.scalarInput0))) {
            sd.returnCode = kAksError;
            sd.note = "target bag handle not accessible for key op";
            return sd;
        }
        sd.returnCode = kIorSuccess;
        sd.permitted = true;
        return sd;

    case kSelBagUuid:
        if (req.scalarInputCount > 0 && !canQueryHandle(req.scalarInput0)) {
            sd.returnCode = kAksError;
            return sd;
        }
        sd.returnCode = kIorSuccess;
        sd.permitted = true;
        return sd;

    case kSelGeneration:
        if (req.scalarInputCount != 2 || req.scalarOutputCount != 1) {
            sd.returnCode = kIorBadArgument;
            return sd;
        }
        if (!canQueryHandle(req.scalarInput0)) {
            sd.returnCode = kAksError;
            return sd;
        }
        sd.returnCode = kIorSuccess;
        sd.permitted = true;
        return sd;

    case kSelFvMultiplexer:
        if (req.scalarInputCount >= 1 && req.scalarInput0 == kFvOpSidpStatus) {
            sd.returnCode = kIorSuccess;
            sd.permitted = true;
            sd.returnsSidpZeroBlob = true;
            sd.note = "SIDP status op 0x1a returns 25-byte DER zero blob";
            return sd;
        }
        sd.returnCode = kAksError;
        sd.note = "non-0x1a fv multiplexer op refused with kAksError";
        return sd;

    default:
        sd.returnCode = client.readOnlyState ? kAksUnsupported : kAksError;
        sd.note = "unsupported selector";
        return sd;
    }
}

// ---------------------------------------------------------------------------
// Platform Identity Contract for Apple ID / Push / IDS / iCloud / FairPlay
// ---------------------------------------------------------------------------

enum class IdentityCheckStatus : uint8_t {
    Valid = 0,
    Missing = 1,
    WrongLength = 2,
    InvalidFormat = 3,
    PlaceholderConstant = 4,
    MulticastOrInvalidAddress = 5,
    AllZerosOrAllOnes = 6
};

struct FieldValidationResult {
    bool valid = false;
    IdentityCheckStatus status = IdentityCheckStatus::Missing;
    const char *reason = "";
};

struct PlatformIdentityInput {
    const char *serialNumber = nullptr;
    const uint8_t *wifiMac = nullptr;
    size_t wifiMacLen = 0;
    const char *mlb = nullptr;
    size_t mlbLen = 0;
    const uint8_t *rom = nullptr;
    size_t romLen = 0;
    uint64_t uniqueChipId = 0;
};

struct PlatformIdentityReport {
    FieldValidationResult serial;
    FieldValidationResult wifiMac;
    FieldValidationResult mlb;
    FieldValidationResult rom;
    FieldValidationResult chipId;
    bool readyForAppleIdServices = false;
    bool readyForFairPlay0x899 = false;
};

constexpr const char *kPlaceholderSerial = "DVMPIANO001";
constexpr uint8_t kSharedPrefix[5] = {0x02, 0x50, 0x49, 0x41, 0x4e};

inline bool isRetiredSharedMacConstant(const uint8_t *mac, size_t len)
{
    if (!mac || len != 6)
        return false;
    for (size_t i = 0; i < 5; ++i) {
        if (mac[i] != kSharedPrefix[i])
            return false;
    }
    return mac[5] >= 0x01 && mac[5] <= 0x04;
}

inline bool isAllBytesValue(const uint8_t *buf, size_t len, uint8_t val)
{
    if (!buf || len == 0)
        return false;
    for (size_t i = 0; i < len; ++i) {
        if (buf[i] != val)
            return false;
    }
    return true;
}

inline FieldValidationResult validateSerial(const char *serial)
{
    FieldValidationResult r{};
    if (!serial || !serial[0]) {
        r.status = IdentityCheckStatus::Missing;
        r.reason = "IOPlatformSerialNumber is missing or empty";
        return r;
    }
    const size_t len = std::strlen(serial);
    if (len != 10 && len != 11 && len != 12) {
        r.status = IdentityCheckStatus::WrongLength;
        r.reason = "serial must be 10, 11, or 12 uppercase alphanumeric characters";
        return r;
    }
    if (detail::iequals(serial, kPlaceholderSerial) ||
        detail::containsCaseInsensitive(serial, "DVMPIANO") ||
        detail::containsCaseInsensitive(serial, "SERIAL")) {
        r.status = IdentityCheckStatus::PlaceholderConstant;
        r.reason = "serial matches retired DVMPIANO001 or template placeholder";
        return r;
    }
    for (size_t i = 0; i < len; ++i) {
        if (!detail::isUpperAlnum(serial[i])) {
            r.status = IdentityCheckStatus::InvalidFormat;
            r.reason = "serial must contain only uppercase ASCII A-Z and 0-9";
            return r;
        }
    }
    if (detail::isAllSameChar(serial, len)) {
        r.status = IdentityCheckStatus::AllZerosOrAllOnes;
        r.reason = "serial consists of a single repeated character";
        return r;
    }
    r.valid = true;
    r.status = IdentityCheckStatus::Valid;
    r.reason = (len == 10) ? "valid 10-char DRID v2 per-unit serial" : "valid 11/12-char per-unit serial";
    return r;
}

inline FieldValidationResult validateWifiMac(const uint8_t *mac, size_t len)
{
    FieldValidationResult r{};
    if (!mac || len == 0) {
        r.status = IdentityCheckStatus::Missing;
        r.reason = "mac-address-wifi0 is missing";
        return r;
    }
    if (len != 6) {
        r.status = IdentityCheckStatus::WrongLength;
        r.reason = "mac-address-wifi0 must be exactly 6 bytes";
        return r;
    }
    if (isAllBytesValue(mac, 6, 0x00) || isAllBytesValue(mac, 6, 0xff)) {
        r.status = IdentityCheckStatus::AllZerosOrAllOnes;
        r.reason = "mac-address-wifi0 is all-zeros or all-FF";
        return r;
    }
    if ((mac[0] & 0x01u) != 0) {
        r.status = IdentityCheckStatus::MulticastOrInvalidAddress;
        r.reason = "mac-address-wifi0 is a multicast/group address";
        return r;
    }
    if (isRetiredSharedMacConstant(mac, 6)) {
        r.status = IdentityCheckStatus::PlaceholderConstant;
        r.reason = "mac-address-wifi0 is retired shared constant 02:50:49:41:4e:01..04";
        return r;
    }
    r.valid = true;
    r.status = IdentityCheckStatus::Valid;
    r.reason = (mac[0] & 0x02u) ? "valid locally administered per-unit MAC"
                                : "valid universally administered per-unit MAC";
    return r;
}

inline FieldValidationResult validateMlb(const char *mlb, size_t len)
{
    FieldValidationResult r{};
    if (!mlb || len == 0) {
        r.status = IdentityCheckStatus::Missing;
        r.reason = "MLB (Main Logic Board serial) is missing";
        return r;
    }
    // Strip one optional trailing NUL if caller passed sizeof(buf).
    while (len > 0 && mlb[len - 1] == '\0')
        --len;
    if (len == 0) {
        r.status = IdentityCheckStatus::Missing;
        r.reason = "MLB is empty";
        return r;
    }
    if (len != 17) {
        r.status = IdentityCheckStatus::WrongLength;
        r.reason = "MLB must be 17 uppercase alphanumeric characters";
        return r;
    }
    for (size_t i = 0; i < len; ++i) {
        if (!detail::isUpperAlnum(mlb[i])) {
            r.status = IdentityCheckStatus::InvalidFormat;
            r.reason = "MLB contains non-alphanumeric or lowercase characters";
            return r;
        }
    }
    if (detail::isAllSameChar(mlb, len)) {
        r.status = IdentityCheckStatus::AllZerosOrAllOnes;
        r.reason = "MLB consists of a single repeated character";
        return r;
    }
    // Reject obvious template markers in fixed buffer.
    if (std::strncmp(mlb, "DVMPIANO", 8) == 0 || std::strncmp(mlb, "DEFAULT", 7) == 0 ||
        std::strncmp(mlb, "00000000", 8) == 0) {
        r.status = IdentityCheckStatus::PlaceholderConstant;
        r.reason = "MLB uses a placeholder prefix";
        return r;
    }
    r.valid = true;
    r.status = IdentityCheckStatus::Valid;
    r.reason = "valid 17-char per-unit MLB";
    return r;
}

inline FieldValidationResult validateRom(const uint8_t *rom, size_t len)
{
    FieldValidationResult r{};
    if (!rom || len == 0) {
        r.status = IdentityCheckStatus::Missing;
        r.reason = "ROM is missing";
        return r;
    }
    if (len != 6) {
        r.status = IdentityCheckStatus::WrongLength;
        r.reason = "ROM must be exactly 6 bytes";
        return r;
    }
    if (isAllBytesValue(rom, 6, 0x00) || isAllBytesValue(rom, 6, 0xff)) {
        r.status = IdentityCheckStatus::AllZerosOrAllOnes;
        r.reason = "ROM is all-zeros or all-FF";
        return r;
    }
    if ((rom[0] & 0x01u) != 0) {
        r.status = IdentityCheckStatus::MulticastOrInvalidAddress;
        r.reason = "ROM has multicast/group bit set";
        return r;
    }
    if (isRetiredSharedMacConstant(rom, 6)) {
        r.status = IdentityCheckStatus::PlaceholderConstant;
        r.reason = "ROM matches retired shared constant 02:50:49:41:4e:01..04";
        return r;
    }
    r.valid = true;
    r.status = IdentityCheckStatus::Valid;
    r.reason = "valid 6-byte per-unit ROM";
    return r;
}

inline FieldValidationResult validateChipId(uint64_t chipId)
{
    FieldValidationResult r{};
    if (chipId == 0) {
        r.status = IdentityCheckStatus::Missing;
        r.reason = "unique-chip-id must be non-zero";
        return r;
    }
    if (chipId == UINT64_MAX) {
        r.status = IdentityCheckStatus::AllZerosOrAllOnes;
        r.reason = "unique-chip-id must not be all-FF";
        return r;
    }
    r.valid = true;
    r.status = IdentityCheckStatus::Valid;
    r.reason = "valid non-zero per-unit ECID (enables FairPlay 0x899 key derivation)";
    return r;
}

inline PlatformIdentityReport evaluatePlatformIdentity(const PlatformIdentityInput &in)
{
    PlatformIdentityReport rep{};
    rep.serial = validateSerial(in.serialNumber);
    rep.wifiMac = validateWifiMac(in.wifiMac, in.wifiMacLen);
    rep.mlb = validateMlb(in.mlb, in.mlbLen);
    rep.rom = validateRom(in.rom, in.romLen);
    rep.chipId = validateChipId(in.uniqueChipId);
    rep.readyForFairPlay0x899 = rep.chipId.valid;
    rep.readyForAppleIdServices =
        rep.serial.valid && rep.wifiMac.valid && rep.mlb.valid && rep.rom.valid && rep.chipId.valid;
    return rep;
}

// ---------------------------------------------------------------------------
// M1-M2 UKB2 UserBagStore Contract & Handle Router
// ---------------------------------------------------------------------------

struct Ukb2HeaderInfo {
    bool valid = false;
    uint32_t version = 0;
    uint32_t uid = 0;
    uint32_t reserved = 0;
    const char *reason = "";
};

inline uint32_t readLe32(const uint8_t p[4])
{
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

inline void writeLe32(uint8_t p[4], uint32_t v)
{
    p[0] = static_cast<uint8_t>(v & 0xffu);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xffu);
    p[2] = static_cast<uint8_t>((v >> 16) & 0xffu);
    p[3] = static_cast<uint8_t>((v >> 24) & 0xffu);
}

inline Ukb2HeaderInfo validateUkb2BlobHeader(const uint8_t *blob, size_t len)
{
    Ukb2HeaderInfo info{};
    if (!blob || len != kUkb2BlobBytes) {
        info.reason = "UKB2 blob must be exactly 24 bytes (16B header + 8B HMAC-SHA256 tag)";
        return info;
    }
    if (std::memcmp(blob, "UKB2", 4) != 0) {
        info.reason = "UKB2 magic mismatch";
        return info;
    }
    info.version = readLe32(blob + 4);
    info.uid = readLe32(blob + 8);
    info.reserved = readLe32(blob + 12);
    if (info.version != kUkb2Version || info.reserved != 0) {
        info.reason = "UKB2 version must be 1 and reserved u32 must be 0";
        return info;
    }
    if (info.uid != 0 && info.uid < kMinUserUid) {
        info.reason = "UKB2 uid must be 0 (unbound staging) or >= 500";
        return info;
    }
    info.valid = true;
    info.reason = "valid UKB2 header";
    return info;
}

struct UserBagSlotState {
    uint32_t uid = 0;
    bool registered = false;
    bool unlocked = true;
};

struct UserBagRouteResult {
    int32_t returnCode = kAksError;
    uint32_t resolvedUid = 0;
    int32_t canonicalHandle = 0;
    bool unlocked = false;
    bool cryptoAllowed = false;
};

inline UserBagRouteResult routeUserBagHandle(uint64_t rawHandle,
                                             const OpenDecision &client,
                                             uint32_t aksAuthMode,
                                             bool forCrypto,
                                             bool stagingActive,
                                             uint32_t stagingUid,
                                             bool stagingUnlocked,
                                             const UserBagSlotState *slots,
                                             size_t slotCount)
{
    UserBagRouteResult res{};
    int32_t h = 0;
    if (!client.allowed || !normBagHandle(rawHandle, h))
        return res;
    if (h == 0 || h == kSystemAliasHandle) {
        res.returnCode = kIorSuccess;
        res.resolvedUid = 0;
        res.canonicalHandle = 0;
        res.unlocked = true;
        res.cryptoAllowed = ((client.capabilityMask & kCapKeys) != 0) && !client.readOnlyState;
        return res;
    }
    const uint8_t role = client.authRole;
    const uint32_t mode = role ? ((aksAuthMode > 5) ? 5 : aksAuthMode) : 0;
    const bool returnNotFoundOnUidBag = (role != 0 && mode != 5);
    const bool roNonAuth = (client.readOnlyState && role == 0);
    const bool hasCapBags = (client.capabilityMask & kCapBags) != 0;
    const bool hasCapKeys = (client.capabilityMask & kCapKeys) != 0;

    auto lookupUid = [&](uint32_t uid, bool requireRegistered, bool &unlockedOut) -> bool {
        for (size_t i = 0; i < slotCount; ++i) {
            if (slots && slots[i].uid == uid) {
                if (requireRegistered && !slots[i].registered)
                    return false;
                unlockedOut = slots[i].unlocked;
                return true;
            }
        }
        if (requireRegistered)
            return false;
        unlockedOut = true;
        return true;
    };

    if (h == kStagingHandle) {
        if (!hasCapBags || !stagingActive) {
            res.returnCode = kAksError;
            return res;
        }
        res.returnCode = kIorSuccess;
        res.resolvedUid = stagingUid;
        res.canonicalHandle = kStagingHandle;
        res.unlocked = stagingUnlocked;
        res.cryptoAllowed = false;
        return res;
    }
    if (h == kSessionHandle) {
        if (returnNotFoundOnUidBag) {
            res.returnCode = kAksNotFound;
            return res;
        }
        if (roNonAuth && !forCrypto) {
            bool unlocked = true;
            if (client.callerUid >= kMinUserUid)
                lookupUid(client.callerUid, false, unlocked);
            res.returnCode = kIorSuccess;
            res.resolvedUid = (client.callerUid >= kMinUserUid) ? client.callerUid : 0;
            res.canonicalHandle = (client.callerUid >= kMinUserUid)
                                      ? -static_cast<int32_t>(client.callerUid)
                                      : kSessionHandle;
            res.unlocked = unlocked;
            return res;
        }
        if (!hasCapKeys || client.callerUid < kMinUserUid) {
            res.returnCode = kAksError;
            return res;
        }
        bool unlocked = true;
        lookupUid(client.callerUid, false, unlocked);
        res.returnCode = kIorSuccess;
        res.resolvedUid = client.callerUid;
        res.canonicalHandle = -static_cast<int32_t>(client.callerUid);
        res.unlocked = unlocked;
        res.cryptoAllowed = unlocked;
        return res;
    }
    if (h < -3) {
        const int64_t neg = -static_cast<int64_t>(h);
        if (neg < kMinUserUid || neg > 0x7fffffffLL) {
            res.returnCode = kAksNotFound;
            return res;
        }
        const uint32_t uid = static_cast<uint32_t>(neg);
        if (returnNotFoundOnUidBag) {
            res.returnCode = kAksNotFound;
            return res;
        }
        if ((roNonAuth || (role != 0 && mode == 5)) && !forCrypto) {
            bool unlocked = true;
            lookupUid(uid, false, unlocked);
            res.returnCode = kIorSuccess;
            res.resolvedUid = uid;
            res.canonicalHandle = h;
            res.unlocked = unlocked;
            return res;
        }
        if (hasCapBags && !forCrypto) {
            bool unlocked = false;
            if (!lookupUid(uid, true, unlocked)) {
                res.returnCode = kAksNotFound;
                return res;
            }
            res.returnCode = kIorSuccess;
            res.resolvedUid = uid;
            res.canonicalHandle = h;
            res.unlocked = unlocked;
            return res;
        }
        if (hasCapKeys && client.callerUid >= kMinUserUid && uid == client.callerUid) {
            bool unlocked = true;
            lookupUid(uid, false, unlocked);
            res.returnCode = kIorSuccess;
            res.resolvedUid = uid;
            res.canonicalHandle = h;
            res.unlocked = unlocked;
            res.cryptoAllowed = unlocked;
            return res;
        }
        res.returnCode = kAksNotFound;
        return res;
    }
    res.returnCode = kAksError;
    return res;
}

// ---------------------------------------------------------------------------
// DRID v2 EFI/DARWIN/IDENTITY.BIN Contract (64 bytes, IEEE CRC32)
// Reference: onepluspad-2pro-macos tools/installer/identity.py & DarwinBundle.c
// ---------------------------------------------------------------------------

constexpr size_t kDridV2BlobSize = 64;
constexpr uint16_t kDridV2Version = 2;

struct DridV2Identity {
    uint16_t version = kDridV2Version;
    uint64_t uniqueChipId = 0;
    uint8_t wifiMac[6] = {};
    char serial[11] = {};
    char mlb[18] = {};
    uint32_t crc32 = 0;
};

inline uint32_t ieeeCrc32(const uint8_t *data, size_t len)
{
    uint32_t crc = 0xffffffffu;
    for (size_t i = 0; i < len; ++i) {
        crc ^= data[i];
        for (int b = 0; b < 8; ++b) {
            const uint32_t mask = static_cast<uint32_t>(-static_cast<int32_t>(crc & 1u));
            crc = (crc >> 1) ^ (0xedb88320u & mask);
        }
    }
    return crc ^ 0xffffffffu;
}

inline bool packDridV2Identity(const DridV2Identity &in, uint8_t out[kDridV2BlobSize])
{
    if (!out)
        return false;
    if (std::strlen(in.serial) != 10 || !validateSerial(in.serial).valid)
        return false;
    if (!validateWifiMac(in.wifiMac, 6).valid)
        return false;
    if (!validateMlb(in.mlb, 17).valid || std::strlen(in.mlb) != 17)
        return false;
    if (!validateChipId(in.uniqueChipId).valid)
        return false;
    std::memset(out, 0, kDridV2BlobSize);
    std::memcpy(out, "DRID", 4);
    out[4] = static_cast<uint8_t>(kDridV2Version & 0xffu);
    out[5] = static_cast<uint8_t>((kDridV2Version >> 8) & 0xffu);
    for (size_t i = 0; i < 8; ++i)
        out[8 + i] = static_cast<uint8_t>((in.uniqueChipId >> (8 * i)) & 0xffu);
    std::memcpy(out + 16, in.wifiMac, 6);
    std::memcpy(out + 28, in.serial, 10);
    std::memcpy(out + 38, in.mlb, 17);
    const uint32_t crc = ieeeCrc32(out, 60);
    writeLe32(out + 60, crc);
    return true;
}

inline FieldValidationResult validateDridV2Blob(const uint8_t *blob, size_t len, DridV2Identity *out = nullptr)
{
    FieldValidationResult r{};
    if (!blob || len == 0) {
        r.status = IdentityCheckStatus::Missing;
        r.reason = "DRID v2 IDENTITY.BIN is missing";
        return r;
    }
    if (len != kDridV2BlobSize) {
        r.status = IdentityCheckStatus::WrongLength;
        r.reason = "DRID v2 IDENTITY.BIN must be exactly 64 bytes";
        return r;
    }
    if (std::memcmp(blob, "DRID", 4) != 0) {
        r.status = IdentityCheckStatus::InvalidFormat;
        r.reason = "DRID magic mismatch";
        return r;
    }
    const uint16_t ver = static_cast<uint16_t>(blob[4]) | (static_cast<uint16_t>(blob[5]) << 8);
    if (ver != kDridV2Version || blob[6] != 0 || blob[7] != 0) {
        r.status = IdentityCheckStatus::InvalidFormat;
        r.reason = "DRID version must be 2 with zero header reserved bytes";
        return r;
    }
    const uint32_t storedCrc = readLe32(blob + 60);
    const uint32_t expectedCrc = ieeeCrc32(blob, 60);
    if (storedCrc != expectedCrc) {
        r.status = IdentityCheckStatus::InvalidFormat;
        r.reason = "DRID v2 IEEE CRC32 checksum mismatch";
        return r;
    }
    uint64_t chip = 0;
    for (size_t i = 0; i < 8; ++i)
        chip |= static_cast<uint64_t>(blob[8 + i]) << (8 * i);
    const FieldValidationResult chipRes = validateChipId(chip);
    if (!chipRes.valid)
        return chipRes;
    const FieldValidationResult macRes = validateWifiMac(blob + 16, 6);
    if (!macRes.valid)
        return macRes;
    for (size_t i = 22; i < 28; ++i) {
        if (blob[i] != 0) {
            r.status = IdentityCheckStatus::InvalidFormat;
            r.reason = "DRID v2 bytes [22..27] reserved padding must be zero";
            return r;
        }
    }
    char serialBuf[11] = {};
    std::memcpy(serialBuf, blob + 28, 10);
    if (std::strlen(serialBuf) != 10) {
        r.status = IdentityCheckStatus::WrongLength;
        r.reason = "DRID v2 serial must be 10 non-NUL ASCII characters";
        return r;
    }
    const FieldValidationResult serRes = validateSerial(serialBuf);
    if (!serRes.valid)
        return serRes;
    char mlbBuf[18] = {};
    std::memcpy(mlbBuf, blob + 38, 17);
    if (std::strlen(mlbBuf) != 17) {
        r.status = IdentityCheckStatus::WrongLength;
        r.reason = "DRID v2 MLB must be 17 non-NUL ASCII characters";
        return r;
    }
    const FieldValidationResult mlbRes = validateMlb(mlbBuf, 17);
    if (!mlbRes.valid)
        return mlbRes;
    for (size_t i = 55; i < 60; ++i) {
        if (blob[i] != 0) {
            r.status = IdentityCheckStatus::InvalidFormat;
            r.reason = "DRID v2 bytes [55..59] reserved padding must be zero";
            return r;
        }
    }
    if (out) {
        out->version = ver;
        out->uniqueChipId = chip;
        std::memcpy(out->wifiMac, blob + 16, 6);
        std::memcpy(out->serial, serialBuf, sizeof(serialBuf));
        std::memcpy(out->mlb, mlbBuf, sizeof(mlbBuf));
        out->crc32 = storedCrc;
    }
    r.valid = true;
    r.status = IdentityCheckStatus::Valid;
    r.reason = "valid 64-byte DRID v2 IDENTITY.BIN";
    return r;
}

}  // namespace piano::keystore

#endif  // PIANO_ICLOUD_KEYSTORE_ECOSYSTEM_POLICY_H
