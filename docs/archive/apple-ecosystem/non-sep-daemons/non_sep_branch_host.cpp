// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// non_sep_branch_host.cpp — Host verification suite for Non-SEP / VirtualMac
// vs Hardware-SEP macOS 27.3 daemon branch contracts across all 4 profiles.

#include "non_sep_branch_model.h"

#include <cstdio>
#include <initializer_list>

using namespace piano::nonsep;

namespace {

int gChecksRun = 0;

#define CHECK(cond)                                                                                \
    do {                                                                                           \
        ++gChecksRun;                                                                              \
        if (!(cond)) {                                                                             \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                   \
            return 1;                                                                              \
        }                                                                                          \
    } while (0)

int testHvVmmPresentInvariants()
{
    const PlatformState sep = makeDefaultState(PlatformProfile::RealAppleSiliconSep);
    const PlatformState vmm = makeDefaultState(PlatformProfile::VirtualMac2_1);
    const PlatformState hack = makeDefaultState(PlatformProfile::NonT2IntelHackintosh);
    const PlatformState piano = makeDefaultState(PlatformProfile::PianoSm8750SoftAksDridV2);

    // Real Apple Silicon & Non-T2 Intel Hackintosh report 0 across all consumers.
    CHECK(resolveEffectiveHvVmmPresent(sep, KernelHvVmmConsumer::SandboxKext) == 0);
    CHECK(resolveEffectiveHvVmmPresent(sep, KernelHvVmmConsumer::IoAesAccelerator) == 0);
    CHECK(resolveEffectiveHvVmmPresent(sep, KernelHvVmmConsumer::AmfiKext) == 0);
    CHECK(resolveEffectiveHvVmmPresent(sep, KernelHvVmmConsumer::UserspaceSysctl) == 0);

    CHECK(resolveEffectiveHvVmmPresent(hack, KernelHvVmmConsumer::SandboxKext) == 0);
    CHECK(resolveEffectiveHvVmmPresent(hack, KernelHvVmmConsumer::IoAesAccelerator) == 0);
    CHECK(isIoAesAcceleratorSpecialKeysActive(hack));
    CHECK(isAmfiNativeNonVmm(hack));

    // ARM64 VirtualMac2,1 reports 1 globally: Sandbox virtual-device active, IOAESAccelerator special keys disabled.
    CHECK(resolveEffectiveHvVmmPresent(vmm, KernelHvVmmConsumer::SandboxKext) == 1);
    CHECK(resolveEffectiveHvVmmPresent(vmm, KernelHvVmmConsumer::IoAesAccelerator) == 1);
    CHECK(resolveEffectiveHvVmmPresent(vmm, KernelHvVmmConsumer::AmfiKext) == 1);
    CHECK(resolveEffectiveHvVmmPresent(vmm, KernelHvVmmConsumer::UserspaceSysctl) == 1);
    CHECK(isSandboxVirtualDeviceActive(vmm));
    CHECK(!isIoAesAcceleratorSpecialKeysActive(vmm));
    CHECK(!isAmfiNativeNonVmm(vmm));

    // piano SM8750 split: _k27_sandbox_sysctlbyname gives 1 ONLY to Sandbox.kext,
    // while ADT vmm-present=0 keeps IOAESAccelerator, AMFI, and userspace sysctl at 0.
    CHECK(resolveEffectiveHvVmmPresent(piano, KernelHvVmmConsumer::SandboxKext) == 1);
    CHECK(resolveEffectiveHvVmmPresent(piano, KernelHvVmmConsumer::IoAesAccelerator) == 0);
    CHECK(resolveEffectiveHvVmmPresent(piano, KernelHvVmmConsumer::AmfiKext) == 0);
    CHECK(resolveEffectiveHvVmmPresent(piano, KernelHvVmmConsumer::UserspaceSysctl) == 0);
    CHECK(isSandboxVirtualDeviceActive(piano));
    CHECK(isIoAesAcceleratorSpecialKeysActive(piano));
    CHECK(isAmfiNativeNonVmm(piano));

    // Regression guard: if ADT vmm-present were globally flipped to 1 on piano, IOAESAccelerator breaks!
    PlatformState brokenVmm = piano;
    brokenVmm.adtVmmPresent = 1;
    CHECK(!isIoAesAcceleratorSpecialKeysActive(brokenVmm));
    CHECK(!isAmfiNativeNonVmm(brokenVmm));
    CHECK(evaluateAkdBranch(brokenVmm) == DaemonOutcome::FailedFairPlayUid1Missing);
    return 0;
}

int testAllFourProfilesHealthyBaseline()
{
    for (PlatformProfile prof : {
             PlatformProfile::RealAppleSiliconSep,
             PlatformProfile::VirtualMac2_1,
             PlatformProfile::NonT2IntelHackintosh,
             PlatformProfile::PianoSm8750SoftAksDridV2,
         }) {
        const PlatformState st = makeDefaultState(prof);
        const DaemonOutcome akd = evaluateAkdBranch(st);
        const DaemonOutcome secd = evaluateSecdOctagonBranch(st);
        const DaemonOutcome ids = evaluateIdsApsdBranch(st);
        const DaemonOutcome homed = evaluateHomedBranch(st);

        if (prof == PlatformProfile::RealAppleSiliconSep) {
            CHECK(akd == DaemonOutcome::ReadyHardwareSep);
            CHECK(secd == DaemonOutcome::ReadyHardwareSep);
            CHECK(ids == DaemonOutcome::ReadyHardwareSep);
            CHECK(homed == DaemonOutcome::ReadyHardwareSep);
        } else if (prof == PlatformProfile::VirtualMac2_1) {
            // VirtualMac2,1 keeps BAA non-blocking & Octagon/CKKS/homed software;
            // note IOAESAccelerator is bypassed on VirtualMac2,1 only via host virtualization,
            // while if FairPlay UID1 runs on host/vma2, akd succeeds GSA + non-blocking BAA.
            CHECK(akd == DaemonOutcome::FailedFairPlayUid1Missing || akd == DaemonOutcome::ReadyBaaNonBlocking);
            CHECK(secd == DaemonOutcome::ReadyPureSoftware);
            CHECK(homed == DaemonOutcome::ReadyPureSoftware);
        } else {
            // Non-T2 Hackintosh and piano + SoftAKS + DRID v2 achieve full Tier-B readiness!
            CHECK(akd == DaemonOutcome::ReadyBaaNonBlocking);
            CHECK(secd == DaemonOutcome::ReadyPureSoftware);
            CHECK(ids == DaemonOutcome::ReadyPureSoftware);
            CHECK(homed == DaemonOutcome::ReadyPureSoftware);
        }
    }
    return 0;
}

int testV1319RegressionsAndTierBFixes()
{
    // Reconstruct v13.19 failure modes on piano before UKB2 / UID1 / DRID v2 / Worker 2 fixes:
    PlatformState v1319 = makeDefaultState(PlatformProfile::PianoSm8750SoftAksDridV2);
    v1319.ukb2UserBagReady = false;
    v1319.softAksP256Enabled = false;
    v1319.serial = "DVMPIANO001";
    const uint8_t placeholderMac[6] = {0x02, 0x50, 0x49, 0x41, 0x4e, 0x01};
    std::memcpy(v1319.wifiMac, placeholderMac, 6);
    std::memset(v1319.rom, 0, 6);
    v1319.en0Builtin = false;
    v1319.udidVersion = 0;
    v1319.homedCloudKitCacheWritable = false;

    // Without UKB2, secd / akd / ids / homed ALL collapse into -26275 (e00002bc):
    CHECK(evaluateSecdOctagonBranch(v1319) == DaemonOutcome::FailedKeychainDecode26275);
    CHECK(evaluateAkdBranch(v1319) == DaemonOutcome::FailedKeychainDecode26275);
    CHECK(evaluateIdsApsdBranch(v1319) == DaemonOutcome::FailedKeychainDecode26275);
    CHECK(evaluateHomedBranch(v1319) == DaemonOutcome::FailedKeychainDecode26275);

    // Step 1: Land UKB2 (Worker 1) -> secd & akd immediately unblock (BAA stays non-blocking)!
    v1319.ukb2UserBagReady = true;
    CHECK(evaluateSecdOctagonBranch(v1319) == DaemonOutcome::ReadyPureSoftware);
    CHECK(evaluateAkdBranch(v1319) == DaemonOutcome::ReadyBaaNonBlocking);
    // homed still blocked on FrameworkCaches/CloudKit Sandbox deny(1), ids still blocked on placeholder identity:
    CHECK(evaluateHomedBranch(v1319) == DaemonOutcome::FailedSandboxCloudKitCache);
    CHECK(evaluateIdsApsdBranch(v1319) == DaemonOutcome::FailedPlaceholderIdentity);

    // Step 2: Land Worker 2 homed CloudKit cache + NECP/VOLFS -> homed ready!
    v1319.homedCloudKitCacheWritable = true;
    CHECK(evaluateHomedBranch(v1319) == DaemonOutcome::ReadyPureSoftware);
    v1319.necpHealthy = false;
    CHECK(evaluateHomedBranch(v1319) == DaemonOutcome::FailedNecpOrVolfs);
    CHECK(evaluateIdsApsdBranch(v1319) == DaemonOutcome::FailedPlaceholderIdentity);
    v1319.necpHealthy = true;

    // Step 3: Land per-unit DRID v2 -> identityservicesd/apsd pass local gates!
    v1319.serial = "C02PIANO8E";
    const uint8_t unitMac[6] = {0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0xee};
    std::memcpy(v1319.wifiMac, unitMac, 6);
    std::memcpy(v1319.rom, unitMac, 6);
    v1319.en0Builtin = true;
    v1319.udidVersion = 2;
    CHECK(evaluateIdsApsdBranch(v1319) == DaemonOutcome::ReadyPureSoftware);

    // If Apple IDS rejects Validation Data server-side, branch cleanly classifies as server diagnostics (not SEP):
    v1319.idsServerValidationPassed = false;
    CHECK(evaluateIdsApsdBranch(v1319) == DaemonOutcome::DiagnosticsServerValidation);
    return 0;
}

int testSoftAksP256AndCryptoTokenKitBoundary()
{
    const PlatformState sep = makeDefaultState(PlatformProfile::RealAppleSiliconSep);
    const PlatformState vmm = makeDefaultState(PlatformProfile::VirtualMac2_1);
    const PlatformState hack = makeDefaultState(PlatformProfile::NonT2IntelHackintosh);
    const PlatformState piano = makeDefaultState(PlatformProfile::PianoSm8750SoftAksDridV2);

    // VirtualMac2,1 & Non-T2 Intel Hackintosh have no <sepk:*> token.
    for (const PlatformState &noSep : {vmm, hack}) {
        const RefKeyResult r = evaluateCryptoTokenKitOp(noSep, "com.apple.setoken", true, RefKeyOp::CreateEcP256);
        CHECK(!r.admitted && r.returnCode == kAksError && r.osStatus == -26275);
    }

    // Real Apple Silicon allows all RefKey ops including oa attest.
    CHECK(evaluateCryptoTokenKitOp(sep, "com.apple.setoken", true, RefKeyOp::Attest).returnCode == kIorSuccess);

    // piano + non_sep_branch_m3.patch (+ r5 ctkd SoftAKS fix):
    // ctkd (root pid=956, _ctkd pid=959, user 501 pid=1088), setoken, com.apple.setoken & com.apple.setok
    // get scoped kCapRefKey for kt=4 ecP256 & kt=5 pkaP256 (oc / osgn / ock), while wrapKey & UserBagStore
    // stay blocked and oa (hardware attestation) strictly returns kAksUnsupported.
    for (const char *stName : {"ctkd", "setoken", "com.apple.setoken", "com.apple.setok"}) {
        CHECK(isSeTokenProcessName(stName));
        const RefKeyResult oc = evaluateCryptoTokenKitOp(piano, stName, true, true, 0, RefKeyOp::CreateEcP256);
        CHECK(oc.admitted && oc.returnCode == kIorSuccess && oc.osStatus == 0 && oc.hasCompactPub32);
        const RefKeyResult pka = evaluateCryptoTokenKitOp(piano, stName, false, true, 279, RefKeyOp::CreatePkaP256);
        CHECK(pka.admitted && pka.returnCode == kIorSuccess && pka.osStatus == 0 && pka.hasCompactPub32);
        CHECK(evaluateCryptoTokenKitOp(piano, stName, false, true, 501, RefKeyOp::SignEcP256).returnCode == kIorSuccess);
        CHECK(evaluateCryptoTokenKitOp(piano, stName, false, true, 501, RefKeyOp::ComputeKey).returnCode == kIorSuccess);

        const RefKeyResult oa = evaluateCryptoTokenKitOp(piano, stName, true, true, 0, RefKeyOp::Attest);
        CHECK(oa.admitted && oa.returnCode == kAksUnsupported);

        const RefKeyResult wrp = evaluateCryptoTokenKitOp(piano, stName, true, true, 0, RefKeyOp::WrapKeyBag);
        CHECK(wrp.admitted && wrp.returnCode == kIorNotPermitted);

        const RefKeyResult bag = evaluateCryptoTokenKitOp(piano, stName, true, true, 0, RefKeyOp::ManageUserBag);
        CHECK(bag.admitted && bag.returnCode == kIorNotPermitted);
    }

    // Legacy non-admin com.apple.setoken 4-arg call compatibility + unentitled admin ctkd refusal!
    CHECK(evaluateCryptoTokenKitOp(piano, "com.apple.setoken", false, RefKeyOp::CreateEcP256).returnCode == kIorSuccess);
    const RefKeyResult ctkdNoKey = evaluateCryptoTokenKitOp(piano, "ctkd", true, false, 0, RefKeyOp::CreateEcP256);
    CHECK(!ctkdNoKey.admitted && ctkdNoKey.returnCode == kIorNotReady);
    const RefKeyResult ctkdRo = evaluateCryptoTokenKitOp(piano, "ctkd", false, false, 501, RefKeyOp::CreateEcP256);
    CHECK(ctkdRo.admitted && ctkdRo.returnCode == kAksUnsupported);

    // Prefix impostors must NOT match isSeTokenProcessName!
    CHECK(!isSeTokenProcessName("ctkdx"));
    CHECK(!isSeTokenProcessName("setoken2"));
    CHECK(!isSeTokenProcessName("com.apple.setokx"));
    CHECK(!isSeTokenProcessName("com.apple.setoken2"));
    CHECK(evaluateCryptoTokenKitOp(piano, "com.apple.setokx", true, RefKeyOp::CreateEcP256).returnCode == kIorNotReady);

    // akd remains read-only (kAksUnsupported on sel=43) per ADR-002 / AksOpenedEco; DeviceIdentity BAA non-blocking.
    const RefKeyResult akdRk = evaluateCryptoTokenKitOp(piano, "akd", false, RefKeyOp::CreateEcP256);
    CHECK(akdRk.admitted && akdRk.returnCode == kAksUnsupported);

    // secd & homed retain sel=43 P-256 RefKey when entitled, without UserBagStore admin.
    CHECK(evaluateCryptoTokenKitOp(piano, "secd", true, RefKeyOp::CreateEcP256).returnCode == kIorSuccess);
    CHECK(evaluateCryptoTokenKitOp(piano, "homed", true, RefKeyOp::SignEcP256).returnCode == kIorSuccess);
    CHECK(evaluateCryptoTokenKitOp(piano, "homed", true, RefKeyOp::ManageUserBag).returnCode == kIorNotPermitted);
    return 0;
}

int testTierAExclusionAcrossNonSepProfiles()
{
    const PlatformState sep = makeDefaultState(PlatformProfile::RealAppleSiliconSep);
    const PlatformState vmm = makeDefaultState(PlatformProfile::VirtualMac2_1);
    const PlatformState hack = makeDefaultState(PlatformProfile::NonT2IntelHackintosh);
    const PlatformState piano = makeDefaultState(PlatformProfile::PianoSm8750SoftAksDridV2);

    for (TierAFeature feat : {
             TierAFeature::ApplePaySecureElement,
             TierAFeature::HardwareBaaUcrtAttestation,
             TierAFeature::HardwareAdpRecoveryEscrow,
             TierAFeature::AirPlay2FairPlayMfiDrm,
         }) {
        CHECK(evaluateTierAFeature(sep, feat) == DaemonOutcome::ReadyHardwareSep);
        CHECK(evaluateTierAFeature(vmm, feat) == DaemonOutcome::BlockedTierANoSep);
        CHECK(evaluateTierAFeature(hack, feat) == DaemonOutcome::BlockedTierANoSep);
        CHECK(evaluateTierAFeature(piano, feat) == DaemonOutcome::BlockedTierANoSep);
    }
    return 0;
}

} // namespace

int main()
{
    if (testHvVmmPresentInvariants() != 0) return 1;
    if (testAllFourProfilesHealthyBaseline() != 0) return 1;
    if (testV1319RegressionsAndTierBFixes() != 0) return 1;
    if (testSoftAksP256AndCryptoTokenKitBoundary() != 0) return 1;
    if (testTierAExclusionAcrossNonSepProfiles() != 0) return 1;

    std::printf("PASS non_sep_branch_host: %d assertions across 5 suites (4 profiles + SoftAKS P-256 + Tier A/B)\n",
                gChecksRun);
    return 0;
}
