// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// non_sep_branch_model.h — Pure C++17 state-transition & branch contract model
// for ARM64 Non-SEP / VirtualMac vs Hardware-SEP macOS 27.3 daemon paths on piano (SM8750).

#pragma once

#include <cstdint>
#include <cstring>

namespace piano::nonsep {

enum class PlatformProfile : uint8_t {
    RealAppleSiliconSep = 0,
    VirtualMac2_1 = 1,
    NonT2IntelHackintosh = 2,
    PianoSm8750SoftAksDridV2 = 3,
};

enum class KernelHvVmmConsumer : uint8_t {
    SandboxKext = 0,
    IoAesAccelerator = 1,
    AmfiKext = 2,
    UserspaceSysctl = 3,
};

enum class AuthRequirementTier : uint8_t {
    TierA_HardwareSepExclusive = 0,
    TierB_PureSoftwareAchievable = 1,
};

enum class DaemonOutcome : uint8_t {
    ReadyHardwareSep = 0,
    ReadyPureSoftware = 1,
    ReadyBaaNonBlocking = 2,
    FailedKeychainDecode26275 = 3,      // -26275 / AKSError -536870212 (0xe00002bc)
    FailedSandboxCloudKitCache = 4,    // homed/willowd FrameworkCaches/CloudKit EPERM/ENOENT
    FailedPlaceholderIdentity = 5,     // DVMPIANO001 / 025049414e01 / missing MLB/ROM/en0
    FailedFairPlayUid1Missing = 6,     // missing 0x899/0x89c/0x89d/0x8a4
    FailedNecpOrVolfs = 7,             // Worker 2 network/vfs blocker
    BlockedTierANoSep = 8,             // Apple Pay / Hardware UCRT / ADP / FairPlay MFi DRM
    DiagnosticsServerValidation = 9,   // Client identity valid; Apple IDS server-policy check remaining
};

enum class RefKeyOp : uint8_t {
    CreateSym = 0,     // oc kt=1
    CreateEcP256 = 1,  // oc kt=4 (compact 32B even-Y pub)
    SignEcP256 = 2,    // osgn
    ComputeKey = 3,    // ock
    Attest = 4,        // oa (Tier A)
    WrapKeyBag = 5,    // sel=10 wrapKey
    ManageUserBag = 6, // sel=2..6,12,13 UserBagStore
    CreatePkaP256 = 7, // oc kt=5 (pkaP256, compact 32B even-Y pub)
};

struct RefKeyResult {
    bool admitted = false;
    int32_t returnCode = -536870184; // kIOReturnNotReady (0xe00002d8)
    int32_t osStatus = -26275;       // errSecDecode
    bool hasCompactPub32 = false;
};

struct PlatformState {
    PlatformProfile profile = PlatformProfile::PianoSm8750SoftAksDridV2;

    // ADT / XNU / Kext state
    uint32_t adtVmmPresent = 0;
    bool sandboxGotReboundTo1 = true;  // _k27_sandbox_sysctlbyname in kc-build273-piano.py
    bool sepEndpointPresent = false;   // true only on RealAppleSiliconSep
    bool sepBootedChosenProp = false;  // true only on RealAppleSiliconSep
    bool acmFastSimEnabled = true;     // acm_fastsim=1 on piano

    // Storage / Keystore / FairPlay state
    bool ukb2UserBagReady = true;      // UserBagStore (Worker 1)
    bool ecoAllowlistEnabled = true;   // AksOpenedEco 17 daemons (Worker 1)
    bool softAksP256Enabled = true;    // non_sep_branch_m3.patch (sel=43 kt=4 + com.apple.setoken)
    bool fairPlayUid1Complete = true;  // 0x899, 0x89c, 0x89d, 0x8a4 derived from ECID

    // Identity (DRID v2 / ADT)
    const char *serial = "C02PIANO8E";
    const char *mlb = "C0241234567ABCDEF";
    uint8_t rom[6] = {0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0xee};
    uint8_t wifiMac[6] = {0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0xee};
    bool en0Builtin = true;
    uint32_t udidVersion = 2;
    const char *subProductType = "Mac17,11";

    // Userspace / VFS / NECP (Worker 2)
    bool homedCloudKitCacheWritable = true;
    bool necpHealthy = true;
    bool volfsReady = true;
    bool appleIdSignedIn = true;
    bool idsServerValidationPassed = true;
};

constexpr int32_t kIorSuccess = 0;
constexpr int32_t kIorNotPermitted = static_cast<int32_t>(0xe00002e2);
constexpr int32_t kIorNotReady = static_cast<int32_t>(0xe00002d8);
constexpr int32_t kAksError = static_cast<int32_t>(0xe00002bc);       // -536870212
constexpr int32_t kAksUnsupported = static_cast<int32_t>(0xe00002c7); // -536870201

inline PlatformState makeDefaultState(PlatformProfile prof)
{
    PlatformState s{};
    s.profile = prof;
    switch (prof) {
    case PlatformProfile::RealAppleSiliconSep:
        s.adtVmmPresent = 0;
        s.sandboxGotReboundTo1 = false;
        s.sepEndpointPresent = true;
        s.sepBootedChosenProp = true;
        s.acmFastSimEnabled = false;
        s.ukb2UserBagReady = true;
        s.ecoAllowlistEnabled = true;
        s.softAksP256Enabled = true; // hardware SEP handles sel=43 natively
        s.fairPlayUid1Complete = true;
        break;
    case PlatformProfile::VirtualMac2_1:
        s.adtVmmPresent = 1;
        s.sandboxGotReboundTo1 = false;
        s.sepEndpointPresent = false;
        s.sepBootedChosenProp = false;
        s.acmFastSimEnabled = true;
        s.ukb2UserBagReady = true;
        s.ecoAllowlistEnabled = true;
        s.softAksP256Enabled = false; // VirtualMac2,1 has no setoken SEP hardware
        s.fairPlayUid1Complete = true;
        break;
    case PlatformProfile::NonT2IntelHackintosh:
        s.adtVmmPresent = 0;
        s.sandboxGotReboundTo1 = false;
        s.sepEndpointPresent = false;
        s.sepBootedChosenProp = false;
        s.acmFastSimEnabled = false; // N/A on x86_64 AppleKeyStore software bag
        s.ukb2UserBagReady = true;
        s.ecoAllowlistEnabled = true;
        s.softAksP256Enabled = false; // No T2/SEP token
        s.fairPlayUid1Complete = true;
        break;
    case PlatformProfile::PianoSm8750SoftAksDridV2:
        s.adtVmmPresent = 0;
        s.sandboxGotReboundTo1 = true;
        s.sepEndpointPresent = false;
        s.sepBootedChosenProp = false;
        s.acmFastSimEnabled = true;
        s.ukb2UserBagReady = true;
        s.ecoAllowlistEnabled = true;
        s.softAksP256Enabled = true;
        s.fairPlayUid1Complete = true;
        break;
    }
    return s;
}

inline uint32_t resolveEffectiveHvVmmPresent(const PlatformState &st, KernelHvVmmConsumer consumer)
{
    if (st.profile == PlatformProfile::VirtualMac2_1)
        return 1;
    if (st.profile == PlatformProfile::PianoSm8750SoftAksDridV2 &&
        consumer == KernelHvVmmConsumer::SandboxKext &&
        st.sandboxGotReboundTo1) {
        return 1;
    }
    return st.adtVmmPresent;
}

inline bool isIoAesAcceleratorSpecialKeysActive(const PlatformState &st)
{
    return resolveEffectiveHvVmmPresent(st, KernelHvVmmConsumer::IoAesAccelerator) == 0 &&
           st.fairPlayUid1Complete;
}

inline bool isAmfiNativeNonVmm(const PlatformState &st)
{
    return resolveEffectiveHvVmmPresent(st, KernelHvVmmConsumer::AmfiKext) == 0;
}

inline bool isSandboxVirtualDeviceActive(const PlatformState &st)
{
    return resolveEffectiveHvVmmPresent(st, KernelHvVmmConsumer::SandboxKext) == 1;
}

inline bool isSeTokenProcessName(const char *who)
{
    if (!who || !who[0])
        return false;
    if (std::strcmp(who, "ctkd") == 0 || std::strcmp(who, "setoken") == 0)
        return true;
    return std::strncmp(who, "com.apple.setok", 15) == 0 &&
           (who[15] == '\0' || std::strcmp(who + 15, "en") == 0);
}

inline bool hasValidPerUnitIdentity(const PlatformState &st)
{
    if (!st.serial || !st.mlb || !st.subProductType)
        return false;
    if (std::strcmp(st.serial, "DVMPIANO001") == 0)
        return false;
    const size_t serLen = std::strlen(st.serial);
    if (serLen != 10 && serLen != 11 && serLen != 12)
        return false;
    if (std::strlen(st.mlb) != 17)
        return false;
    if (std::strcmp(st.subProductType, "Mac17,11") != 0)
        return false;
    if (!st.en0Builtin || st.udidVersion != 2)
        return false;
    static constexpr uint8_t kPlaceholderMac[6] = {0x02, 0x50, 0x49, 0x41, 0x4e, 0x01};
    static constexpr uint8_t kZeroMac[6] = {};
    if (std::memcmp(st.wifiMac, kPlaceholderMac, 6) == 0 ||
        std::memcmp(st.wifiMac, kZeroMac, 6) == 0 ||
        std::memcmp(st.rom, kZeroMac, 6) == 0) {
        return false;
    }
    return true;
}

inline RefKeyResult evaluateCryptoTokenKitOp(const PlatformState &st, const char *callerProc,
                                             bool isAdmin, bool hasAccessKeysEnt,
                                             uint32_t callerUid, RefKeyOp op)
{
    RefKeyResult res{};
    if (st.profile == PlatformProfile::RealAppleSiliconSep) {
        res.admitted = true;
        res.returnCode = kIorSuccess;
        res.osStatus = 0;
        res.hasCompactPub32 = (op == RefKeyOp::CreateEcP256 || op == RefKeyOp::CreatePkaP256);
        return res;
    }
    if (st.profile == PlatformProfile::VirtualMac2_1 ||
        st.profile == PlatformProfile::NonT2IntelHackintosh ||
        !st.softAksP256Enabled) {
        res.admitted = false;
        res.returnCode = kAksError;
        res.osStatus = -26275; // errSecDecode / AKSError=-536870212
        return res;
    }

    // Profile 4: piano + non_sep_branch_m3.patch (+ r5 ctkd SoftAKS fix):
    // macOS 27.3 routes SecKeyCreateRandomKey(kSecAttrTokenIDSecureEnclave) through ctkd
    // (pid=956 root admin=1 keys=1, pid=959 _ctkd admin=0 keys=1, pid=1088 uid=501 keys=1).
    const bool isSetoken = isSeTokenProcessName(callerProc);
    const bool isCtkd = callerProc && std::strcmp(callerProc, "ctkd") == 0;
    const bool isSecdOrHomed = callerProc &&
        (std::strcmp(callerProc, "secd") == 0 ||
         std::strcmp(callerProc, "homed") == 0 ||
         std::strcmp(callerProc, "willowd") == 0);
    if (isCtkd) {
        if (!hasAccessKeysEnt) {
            if (isAdmin) {
                res.admitted = false;
                res.returnCode = kIorNotReady;
                res.osStatus = -26275;
                return res;
            }
            // Non-admin unentitled caller falls back to read-only state (fReadOnlyState=true -> kAksUnsupported).
            res.admitted = true;
            res.returnCode = kAksUnsupported;
            res.osStatus = -26275;
            return res;
        }
    } else if (!isSetoken && !(isSecdOrHomed && hasAccessKeysEnt)) {
        // Ecosystem daemons (akd) or impostors are read-only or refused for sel=43
        res.admitted = (callerProc && std::strcmp(callerProc, "akd") == 0);
        res.returnCode = res.admitted ? kAksUnsupported : kIorNotReady;
        res.osStatus = -26275;
        return res;
    }

    // Preserve state queries across root (0), _ctkd (279), and console user (501) when SoftAKS active.
    (void)callerUid;
    res.admitted = true;
    if (op == RefKeyOp::Attest) {
        res.returnCode = kAksUnsupported; // oa strictly blocked (Tier A)
        res.osStatus = -26275;
        return res;
    }
    if (isSetoken && (op == RefKeyOp::WrapKeyBag || op == RefKeyOp::ManageUserBag)) {
        res.returnCode = kIorNotPermitted; // least-privilege kCapRefKey boundary
        res.osStatus = -26275;
        return res;
    }
    if (!isSetoken && op == RefKeyOp::ManageUserBag) {
        res.returnCode = kIorNotPermitted;
        res.osStatus = -26275;
        return res;
    }
    res.returnCode = kIorSuccess;
    res.osStatus = 0;
    res.hasCompactPub32 = (op == RefKeyOp::CreateEcP256 || op == RefKeyOp::CreatePkaP256);
    return res;
}

inline RefKeyResult evaluateCryptoTokenKitOp(const PlatformState &st, const char *callerProc,
                                             bool hasAccessKeysEnt, RefKeyOp op)
{
    return evaluateCryptoTokenKitOp(st, callerProc, false, hasAccessKeysEnt, 501, op);
}

inline DaemonOutcome evaluateAkdBranch(const PlatformState &st)
{
    if (!isIoAesAcceleratorSpecialKeysActive(st) || !st.fairPlayUid1Complete)
        return DaemonOutcome::FailedFairPlayUid1Missing;
    if (!st.ukb2UserBagReady)
        return DaemonOutcome::FailedKeychainDecode26275; // PersistGrandslamTokens -26275
    if (st.profile == PlatformProfile::RealAppleSiliconSep)
        return DaemonOutcome::ReadyHardwareSep;
    // DeviceIdentity BAA (<sepk:*> + oa/UCRT) fails or is disabled, logged non-blocking:
    // "Anisette succeeded, but BAA failed. This is not expected. Not blocking for error"
    return DaemonOutcome::ReadyBaaNonBlocking;
}

inline DaemonOutcome evaluateSecdOctagonBranch(const PlatformState &st)
{
    if (!st.ukb2UserBagReady)
        return DaemonOutcome::FailedKeychainDecode26275; // ks_crypt e00002bc -> -26275
    if (st.profile == PlatformProfile::RealAppleSiliconSep)
        return DaemonOutcome::ReadyHardwareSep;
    // Pure software P-256/P-384 Octagon/CKKS stored in Data Protection keychain via UKB2
    return DaemonOutcome::ReadyPureSoftware;
}

inline DaemonOutcome evaluateIdsApsdBranch(const PlatformState &st)
{
    if (!st.ukb2UserBagReady)
        return DaemonOutcome::FailedKeychainDecode26275;
    if (!isIoAesAcceleratorSpecialKeysActive(st) || !st.fairPlayUid1Complete)
        return DaemonOutcome::FailedFairPlayUid1Missing;
    if (!hasValidPerUnitIdentity(st))
        return DaemonOutcome::FailedPlaceholderIdentity;
    if (!st.necpHealthy)
        return DaemonOutcome::FailedNecpOrVolfs;
    if (!st.idsServerValidationPassed)
        return DaemonOutcome::DiagnosticsServerValidation;
    return (st.profile == PlatformProfile::RealAppleSiliconSep)
               ? DaemonOutcome::ReadyHardwareSep
               : DaemonOutcome::ReadyPureSoftware;
}

inline DaemonOutcome evaluateHomedBranch(const PlatformState &st)
{
    if (!st.ukb2UserBagReady)
        return DaemonOutcome::FailedKeychainDecode26275;
    if (!st.homedCloudKitCacheWritable)
        return DaemonOutcome::FailedSandboxCloudKitCache;
    if (!st.necpHealthy || !st.volfsReady)
        return DaemonOutcome::FailedNecpOrVolfs;
    return (st.profile == PlatformProfile::RealAppleSiliconSep)
               ? DaemonOutcome::ReadyHardwareSep
               : DaemonOutcome::ReadyPureSoftware;
}

enum class TierAFeature : uint8_t {
    ApplePaySecureElement = 0,
    HardwareBaaUcrtAttestation = 1,
    HardwareAdpRecoveryEscrow = 2,
    AirPlay2FairPlayMfiDrm = 3,
};

inline DaemonOutcome evaluateTierAFeature(const PlatformState &st, TierAFeature feat)
{
    (void)feat;
    if (st.profile == PlatformProfile::RealAppleSiliconSep && st.sepEndpointPresent && st.sepBootedChosenProp)
        return DaemonOutcome::ReadyHardwareSep;
    return DaemonOutcome::BlockedTierANoSep;
}

} // namespace piano::nonsep
