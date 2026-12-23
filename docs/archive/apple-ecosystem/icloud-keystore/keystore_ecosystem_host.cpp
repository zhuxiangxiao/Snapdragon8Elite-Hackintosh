// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// keystore_ecosystem_host.cpp — Linux host unit tests for KeyStoreStandIn
// ADR-002 isolation, Apple ecosystem daemon admission, selector gating,
// and iServices Platform Identity validation.

#include "keystore_ecosystem_policy.h"

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <initializer_list>

using namespace piano::keystore;

namespace {

int gTestsRun = 0;

#define CHECK(cond)                                                                                \
    do {                                                                                           \
        ++gTestsRun;                                                                               \
        if (!(cond)) {                                                                             \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                   \
            return 1;                                                                              \
        }                                                                                          \
    } while (0)

int testAdr002AuthIsolation()
{
    // 1. Blocked auth & keybag processes must NEVER be admitted across modes 0..5,
    // regardless of admin/entitlement/uiReadOnly flags.
    static constexpr const char *kBlocked[] = {
        "SecurityAgent",
        "AuthorizationHost",
        "AuthorizationHos", // XNU MAXCOMLEN=16 truncation
        "authd",
        "loginwindow",
        "opendirectoryd",
        "keybagd"
    };

    for (const char *proc : kBlocked) {
        for (uint32_t mode = 0; mode <= 5; ++mode) {
            for (int admin = 0; admin <= 1; ++admin) {
                for (int keys = 0; keys <= 1; ++keys) {
                    CallerContext ctx{};
                    ctx.procName = proc;
                    ctx.isAdmin = (admin != 0);
                    ctx.canAccessKeys = (keys != 0);
                    ctx.hasBluetoothServices = (admin != 0);
                    ctx.uiReadOnly = true;
                    ctx.aksAuthMode = mode;
                    ctx.enableEcosystemAllowlist = true;

                    const OpenDecision d = evaluateKeyStoreOpen(ctx);
                    CHECK(!d.allowed);
                    CHECK(d.returnCode == kIorNotReady);
                    CHECK(!d.grantCanAccessKeys);
                    CHECK(d.daemonClass == EcosystemDaemonClass::AuthOrKeybagBlocked);
                }
            }
        }
    }

    // 2. Role 1 callers (coreautha, LocalAuthentication*, CoreAuth*) across modes 0..5.
    static constexpr const char *kRole1[] = {
        "coreautha",
        "LocalAuthentica", // 15-char MAXCOMLEN prefix in KeyStoreStandIn.cpp
        "LocalAuthenticationUIService",
        "CoreAuthUI"
    };
    const uint64_t uidBag501 = static_cast<uint64_t>(-501LL);
    const uint64_t sysBag0 = 0;

    for (const char *proc : kRole1) {
        // uiReadOnly=false refuses role=1 even when mode=1.
        CallerContext noUi{};
        noUi.procName = proc;
        noUi.uiReadOnly = false;
        noUi.aksAuthMode = 1;
        CHECK(!evaluateKeyStoreOpen(noUi).allowed);

        // mode=0 refuses role=1.
        CallerContext m0{};
        m0.procName = proc;
        m0.uiReadOnly = true;
        m0.aksAuthMode = 0;
        CHECK(!evaluateKeyStoreOpen(m0).allowed);

        for (uint32_t mode = 1; mode <= 5; ++mode) {
            CallerContext ctx{};
            ctx.procName = proc;
            ctx.uiReadOnly = true;
            ctx.aksAuthMode = mode;
            const OpenDecision d = evaluateKeyStoreOpen(ctx);
            CHECK(d.allowed);
            CHECK(d.returnCode == kIorSuccess);
            CHECK(d.readOnlyState);
            CHECK(!d.grantCanAccessKeys);
            CHECK(d.authRole == 1);

            // Key operations always stay unsupported for role=1.
            for (uint32_t keySel : {kSelWrapKey, kSelUnwrapKey, kSelRefKeyOp}) {
                SelectorAccessRequest req{keySel, 1, sysBag0, 0};
                CHECK(evaluateSelectorGate(d, req, mode).returnCode == kAksUnsupported);
            }

            // SIDP op=0x1a always succeeds; other fv ops fail.
            CHECK(evaluateSelectorGate(d, {kSelFvMultiplexer, 1, kFvOpSidpStatus, 0}, mode).returnCode ==
                  kIorSuccess);
            CHECK(evaluateSelectorGate(d, {kSelFvMultiplexer, 1, kFvOpSidpStatus, 0}, mode).returnsSidpZeroBlob);
            CHECK(evaluateSelectorGate(d, {kSelFvMultiplexer, 1, 0x11, 0}, mode).returnCode == kAksError);
            CHECK(evaluateSelectorGate(d, {kSelGetConfig, 0, 0, 0}, mode).returnCode == kIorSuccess);

            // Per-mode UID bag / state matrix.
            SelectorAccessRequest devUid{kSelDeviceState, 1, uidBag501, 0};
            SelectorAccessRequest devSys{kSelDeviceState, 1, sysBag0, 0};
            SelectorAccessRequest lockUid{kSelLockState, 1, uidBag501, 1};
            if (mode == 1 || mode == 2) {
                CHECK(evaluateSelectorGate(d, devUid, mode).returnCode == kAksNotFound);
                CHECK(evaluateSelectorGate(d, lockUid, mode).returnCode == kAksNotFound);
                CHECK(evaluateSelectorGate(d, devSys, mode).returnCode == kIorSuccess);
            } else if (mode == 3) {
                CHECK(evaluateSelectorGate(d, devUid, mode).returnCode == kAksNotFound);
                CHECK(evaluateSelectorGate(d, devSys, mode).returnCode == kAksNotFound);
            } else if (mode == 4) {
                CHECK(evaluateSelectorGate(d, devSys, mode).returnCode == kAksUnsupported);
                CHECK(evaluateSelectorGate(d, {kSelGetSystem, 0, 0, 1}, mode).returnCode == kAksUnsupported);
            } else if (mode == 5) {
                const SelectorDecision s5 = evaluateSelectorGate(d, devUid, mode);
                CHECK(s5.returnCode == kIorSuccess);
                CHECK(s5.reportedSls == 3);
            }
        }
    }

    // 3. Role 2 caller (coreauthd) across modes 0..5.
    for (uint32_t mode = 0; mode <= 5; ++mode) {
        CallerContext ctx{};
        ctx.procName = "coreauthd";
        ctx.uiReadOnly = true;
        ctx.aksAuthMode = mode;
        const OpenDecision d = evaluateKeyStoreOpen(ctx);
        if (mode == 0 || mode == 2) {
            CHECK(!d.allowed);
            CHECK(d.returnCode == kIorNotReady);
        } else {
            CHECK(d.allowed);
            CHECK(d.readOnlyState);
            CHECK(!d.grantCanAccessKeys);
            CHECK(d.authRole == 2);
            if (mode == 1) {
                CHECK(evaluateSelectorGate(d, {kSelDeviceState, 1, uidBag501, 0}, mode).returnCode ==
                      kAksNotFound);
            }
        }
    }

    return 0;
}

int testCoreSystemSecdBluetoothAndHomeKit()
{
    const uint64_t uidBag501 = static_cast<uint64_t>(-501LL);
    const uint64_t sysBag0 = 0;

    // 1. Root entitled system daemon (securityd_system, UID 0): system bag 0/-3 works, per-UID/-2 rejected.
    {
        CallerContext ctx{"securityd_system", true, true, false, true, 1, true};
        ctx.callerUid = 0;
        const OpenDecision d = evaluateKeyStoreOpen(ctx);
        CHECK(d.allowed);
        CHECK(!d.readOnlyState);
        CHECK(d.grantCanAccessKeys);
        CHECK(d.authRole == 0);
        CHECK((d.capabilityMask & kCapKeys) != 0);
        CHECK(d.daemonClass == EcosystemDaemonClass::SystemKeychainAdmin);
        CHECK(evaluateSelectorGate(d, {kSelWrapKey, 1, sysBag0, 0}, 1).returnCode == kIorSuccess);
        CHECK(evaluateSelectorGate(d, {kSelUnwrapKey, 1, sysBag0, 0}, 1).returnCode == kIorSuccess);
        CHECK(evaluateSelectorGate(d, {kSelRefKeyOp, 1, sysBag0, 0}, 1).returnCode == kIorSuccess);
        CHECK(evaluateSelectorGate(d, {kSelWrapKey, 1, uidBag501, 0}, 1).returnCode == kAksError);
        CHECK(evaluateSelectorGate(d, {kSelCreateBag, 1, sysBag0, 1}, 1).returnCode == kIorNotPermitted);
        CHECK(evaluateSelectorGate(d, {kSelFvMultiplexer, 1, kFvOpSidpStatus, 0}, 1).returnCode ==
              kIorSuccess);
        CHECK(evaluateSelectorGate(d, {kSelFvMultiplexer, 1, 0x1c, 0}, 1).returnCode == kAksError);
    }

    // 2. UID 501 secd WITH com.apple.keystore.access-keychain-keys -> RefKey & per-UID 501/-2 ops enabled.
    {
        CallerContext ctx{"secd", false, true, false, true, 1, true};
        ctx.callerUid = 501;
        const OpenDecision d = evaluateKeyStoreOpen(ctx);
        CHECK(d.allowed);
        CHECK(!d.readOnlyState);
        CHECK(d.grantCanAccessKeys);
        CHECK(d.isUserSecd);
        CHECK(d.daemonClass == EcosystemDaemonClass::UserKeychainDaemon);
        CHECK(evaluateSelectorGate(d, {kSelWrapKey, 1, uidBag501, 0}, 1).returnCode == kIorSuccess);
        CHECK(evaluateSelectorGate(d, {kSelUnwrapKey, 1, static_cast<uint64_t>(-2LL), 0}, 1).returnCode == kIorSuccess);
        CHECK(evaluateSelectorGate(d, {kSelWrapKey, 1, static_cast<uint64_t>(-502LL), 0}, 1).returnCode == kAksError);
        CHECK(evaluateSelectorGate(d, {kSelRefKeyOp, 1, uidBag501, 0}, 1).returnCode == kIorSuccess);
        CHECK(evaluateSelectorGate(d, {kSelLockState, 1, uidBag501, 1}, 1).returnCode == kIorSuccess);
    }

    // 3. UID 501 secd WITHOUT access-keychain-keys must NOT be granted key ops.
    {
        CallerContext ctx{"secd", false, false, false, true, 1, true};
        ctx.callerUid = 501;
        const OpenDecision d = evaluateKeyStoreOpen(ctx);
        CHECK(d.allowed);
        CHECK(d.readOnlyState);
        CHECK(!d.grantCanAccessKeys);
        CHECK(!d.isUserSecd);
        CHECK(evaluateSelectorGate(d, {kSelRefKeyOp, 1, uidBag501, 0}, 1).returnCode == kAksUnsupported);
    }

    // 4. Root bluetoothd with com.apple.BluetoothServices (erhai kCapState only).
    {
        CallerContext ctx{"bluetoothd", true, false, true, true, 1, true};
        const OpenDecision d = evaluateKeyStoreOpen(ctx);
        CHECK(d.allowed);
        CHECK(!d.readOnlyState);
        CHECK(!d.grantCanAccessKeys);
        CHECK(d.capabilityMask == kCapState);
        CHECK(d.daemonClass == EcosystemDaemonClass::BluetoothAdmin);
        CHECK(evaluateSelectorGate(d, {kSelDeviceState, 1, sysBag0, 0}, 1).returnCode == kIorSuccess);
        CHECK(evaluateSelectorGate(d, {kSelDeviceState, 1, uidBag501, 0}, 1).returnCode == kAksNotFound);
        CHECK(evaluateSelectorGate(d, {kSelLockState, 1, uidBag501, 1}, 1).returnCode == kAksError);
        CHECK(evaluateSelectorGate(d, {kSelWrapKey, 1, sysBag0, 0}, 1).returnCode == kIorNotPermitted);
        CHECK(evaluateSelectorGate(d, {kSelRefKeyOp, 1, sysBag0, 0}, 1).returnCode == kIorNotPermitted);
        CHECK(evaluateSelectorGate(d, {kSelCreateBag, 1, sysBag0, 1}, 1).returnCode == kIorNotPermitted);
    }

    // 5. homed & willowd (entitled vs unentitled).
    for (const char *proc : {"homed", "willowd"}) {
        CallerContext ent{proc, false, true, false, true, 1, true};
        ent.callerUid = 501;
        const OpenDecision de = evaluateKeyStoreOpen(ent);
        CHECK(de.allowed);
        CHECK(!de.readOnlyState);
        CHECK(de.grantCanAccessKeys);
        CHECK(evaluateSelectorGate(de, {kSelRefKeyOp, 1, uidBag501, 0}, 1).returnCode == kIorSuccess);

        CallerContext ro{proc, false, false, false, true, 1, true};
        ro.callerUid = 501;
        const OpenDecision dr = evaluateKeyStoreOpen(ro);
        CHECK(dr.allowed);
        CHECK(dr.readOnlyState);
        CHECK(!dr.grantCanAccessKeys);
        CHECK(evaluateSelectorGate(dr, {kSelRefKeyOp, 1, uidBag501, 0}, 1).returnCode == kAksUnsupported);
        CHECK(evaluateSelectorGate(dr, {kSelDeviceState, 1, uidBag501, 0}, 1).returnCode == kIorSuccess);
    }

    return 0;
}

int testEcosystemDaemonsAdmissionAndSelectors()
{
    const uint64_t uidBag501 = static_cast<uint64_t>(-501LL);
    const uint64_t sysBag0 = 0;

    struct EcoCase {
        const char *name;
        bool isAdmin;
        bool hasKeysEntitlement;
    };

    static constexpr EcoCase kCases[] = {
        {"akd", false, false},
        {"akd", false, true},
        {"apsd", true, false},
        {"cloudd", false, false},
        {"bird", false, false},
        {"identityservicesd", false, false},
        {"identityservices", false, false}, // 16-char p_comm
        {"identityservices", false, true},
        {"imagent", false, false},
        {"sharingd", false, false},
        {"rapportd", false, false},
        {"findmydeviced", true, false},
        {"searchpartyd", false, false},
        {"searchpartyd", true, false},
        {"trustd", true, false},
        {"ctkd", true, false},
        {"fairplayd", true, false},
        {"fairplaydeviceidentityd", true, false},
        {"fairplaydeviceid", true, false}, // 16-char p_comm
        {"adid", true, false},
        {"accountsd", false, false},
        {"cdpd", false, false}
    };

    for (const EcoCase &tc : kCases) {
        CallerContext ctx{};
        ctx.procName = tc.name;
        ctx.isAdmin = tc.isAdmin;
        ctx.canAccessKeys = tc.hasKeysEntitlement;
        ctx.uiReadOnly = true;
        ctx.aksAuthMode = 1;
        ctx.enableEcosystemAllowlist = true;

        const OpenDecision d = evaluateKeyStoreOpen(ctx);
        CHECK(d.allowed);
        CHECK(d.returnCode == kIorSuccess);
        CHECK(d.readOnlyState);
        CHECK(!d.grantCanAccessKeys); // Never grant raw key access outside secd/sys/homed/willowd
        CHECK(d.authRole == 0);
        CHECK(d.isEcosystemReadOnly);
        CHECK(d.daemonClass == EcosystemDaemonClass::EcosystemIdentityOrSync);

        // Read-only state & config selectors must succeed for both system & UID bags (authRole == 0).
        CHECK(evaluateSelectorGate(d, {kSelNoop0, 0, 0, 0}, 1).returnCode == kIorSuccess);
        CHECK(evaluateSelectorGate(d, {kSelGetSystem, 0, 0, 1}, 1).returnCode == kIorSuccess);
        CHECK(evaluateSelectorGate(d, {kSelLockState, 1, sysBag0, 1}, 1).returnCode == kIorSuccess);
        CHECK(evaluateSelectorGate(d, {kSelLockState, 1, uidBag501, 1}, 1).returnCode == kIorSuccess);
        CHECK(evaluateSelectorGate(d, {kSelDeviceState, 1, sysBag0, 0}, 1).returnCode == kIorSuccess);
        CHECK(evaluateSelectorGate(d, {kSelDeviceState, 1, uidBag501, 0}, 1).returnCode == kIorSuccess);
        CHECK(evaluateSelectorGate(d, {kSelExtendedDeviceState, 1, uidBag501, 0}, 1).returnCode ==
              kIorSuccess);
        CHECK(evaluateSelectorGate(d, {kSelGetConfig, 0, 0, 0}, 1).returnCode == kIorSuccess);
        CHECK(evaluateSelectorGate(d, {kSelGeneration, 2, uidBag501, 1}, 1).returnCode == kIorSuccess);
        CHECK(evaluateSelectorGate(d, {kSelFvMultiplexer, 1, kFvOpSidpStatus, 0}, 1).returnCode ==
              kIorSuccess);
        CHECK(evaluateSelectorGate(d, {kSelFvMultiplexer, 1, kFvOpSidpStatus, 0}, 1)
                  .returnsSidpZeroBlob);
        CHECK(evaluateSelectorGate(d, {kSelFvMultiplexer, 1, 0x11, 0}, 1).returnCode == kAksError);
        CHECK(evaluateSelectorGate(d, {kSelFvMultiplexer, 0, 0, 0}, 1).returnCode == kAksError);

        // Key-op & unsupported selectors stay safely blocked with kAksUnsupported.
        CHECK(evaluateSelectorGate(d, {kSelWrapKey, 1, uidBag501, 0}, 1).returnCode == kAksUnsupported);
        CHECK(evaluateSelectorGate(d, {kSelUnwrapKey, 1, uidBag501, 0}, 1).returnCode ==
              kAksUnsupported);
        CHECK(evaluateSelectorGate(d, {kSelRefKeyOp, 1, uidBag501, 0}, 1).returnCode == kAksUnsupported);
        CHECK(evaluateSelectorGate(d, {42, 5, static_cast<uint64_t>(-3LL), 0}, 1).returnCode ==
              kAksUnsupported);
    }

    // Verify gap against baseline (enableEcosystemAllowlist = false):
    // Root ecosystem daemons without access-keychain-keys/BT were refused before!
    {
        CallerContext baseApsd{"apsd", true, false, false, true, 1, false};
        CHECK(!evaluateKeyStoreOpen(baseApsd).allowed);
        CallerContext baseAkdKeys{"akd", false, true, false, true, 1, false};
        CHECK(!evaluateKeyStoreOpen(baseAkdKeys).allowed);
    }

    // Unlisted processes remain strictly gated.
    {
        CallerContext unknownAdmin{"unknown_root_svc", true, false, false, true, 1, true};
        CHECK(!evaluateKeyStoreOpen(unknownAdmin).allowed);

        CallerContext unknownEntitledNonSecd{"rogue_user_helper", false, true, false, true, 1, true};
        CHECK(!evaluateKeyStoreOpen(unknownEntitledNonSecd).allowed);

        // Generic UI process (!isAdmin && !canAccessKeys) remains admitted in Path C3.
        CallerContext settingsUi{"SystemSettings", false, false, false, true, 1, true};
        const OpenDecision du = evaluateKeyStoreOpen(settingsUi);
        CHECK(du.allowed);
        CHECK(du.readOnlyState);
        CHECK(!du.grantCanAccessKeys);
        CHECK(!du.isEcosystemReadOnly);
        CHECK(du.authRole == 0);
    }

    return 0;
}

int testPlatformIdentityContract()
{
    // 1. Valid per-unit identity passes every check.
    const uint8_t goodMac[6] = {0x02, 0x50, 0x49, 0x9b, 0x42, 0x17};
    const uint8_t goodRom[6] = {0x02, 0x50, 0x49, 0x9b, 0x42, 0x18};
    const char goodMlb[] = "C02648701GUJ0PG1A"; // 17 chars

    PlatformIdentityInput valid{};
    valid.serialNumber = "C02P1A8N0001"; // 12 chars
    valid.wifiMac = goodMac;
    valid.wifiMacLen = sizeof(goodMac);
    valid.mlb = goodMlb;
    valid.mlbLen = sizeof(goodMlb) - 1;
    valid.rom = goodRom;
    valid.romLen = sizeof(goodRom);
    valid.uniqueChipId = 0x01004841594e5547ULL;

    const PlatformIdentityReport okRep = evaluatePlatformIdentity(valid);
    CHECK(okRep.serial.valid);
    CHECK(okRep.wifiMac.valid);
    CHECK(okRep.mlb.valid);
    CHECK(okRep.rom.valid);
    CHECK(okRep.chipId.valid);
    CHECK(okRep.readyForAppleIdServices);
    CHECK(okRep.readyForFairPlay0x899);

    // 10-char DRID v2 and 11-char Apple serials are also accepted.
    CHECK(validateSerial("F8Q9Z2X1M4").valid);
    CHECK(validateSerial("F17P1A8N001").valid);

    // 2. Live baseline placeholder identity (DVMPIANO001 + 02:50:49:41:4e:01 + missing MLB/ROM) fails Apple ID readiness.
    const uint8_t retiredMac1[6] = {0x02, 0x50, 0x49, 0x41, 0x4e, 0x01};
    PlatformIdentityInput baseline{};
    baseline.serialNumber = "DVMPIANO001";
    baseline.wifiMac = retiredMac1;
    baseline.wifiMacLen = 6;
    baseline.mlb = nullptr;
    baseline.mlbLen = 0;
    baseline.rom = nullptr;
    baseline.romLen = 0;
    baseline.uniqueChipId = 0x01004841594e5547ULL;

    const PlatformIdentityReport baseRep = evaluatePlatformIdentity(baseline);
    CHECK(!baseRep.serial.valid);
    CHECK(baseRep.serial.status == IdentityCheckStatus::PlaceholderConstant);
    CHECK(!baseRep.wifiMac.valid);
    CHECK(baseRep.wifiMac.status == IdentityCheckStatus::PlaceholderConstant);
    CHECK(!baseRep.mlb.valid);
    CHECK(baseRep.mlb.status == IdentityCheckStatus::Missing);
    CHECK(!baseRep.rom.valid);
    CHECK(baseRep.rom.status == IdentityCheckStatus::Missing);
    CHECK(baseRep.chipId.valid);
    CHECK(baseRep.readyForFairPlay0x899);
    CHECK(!baseRep.readyForAppleIdServices);

    // 3. Rejections for retired MACs (01..04), multicast, all-zeros, all-FF, malformed serials, MLBs, chip IDs.
    const uint8_t retiredMac4[6] = {0x02, 0x50, 0x49, 0x41, 0x4e, 0x04};
    const uint8_t mcastMac[6] = {0x03, 0x50, 0x49, 0x9b, 0x42, 0x17};
    const uint8_t zeroMac[6] = {0, 0, 0, 0, 0, 0};
    const uint8_t ffMac[6] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff};

    CHECK(validateWifiMac(retiredMac4, 6).status == IdentityCheckStatus::PlaceholderConstant);
    CHECK(validateWifiMac(mcastMac, 6).status == IdentityCheckStatus::MulticastOrInvalidAddress);
    CHECK(validateWifiMac(zeroMac, 6).status == IdentityCheckStatus::AllZerosOrAllOnes);
    CHECK(validateWifiMac(ffMac, 6).status == IdentityCheckStatus::AllZerosOrAllOnes);
    CHECK(validateWifiMac(goodMac, 5).status == IdentityCheckStatus::WrongLength);

    CHECK(validateSerial("dvmpiano001").status == IdentityCheckStatus::PlaceholderConstant);
    CHECK(validateSerial("SHORT123").status == IdentityCheckStatus::WrongLength);
    CHECK(validateSerial("SHORT1234").status == IdentityCheckStatus::WrongLength);
    CHECK(validateSerial("TOOLONGSERIAL1").status == IdentityCheckStatus::WrongLength);
    CHECK(validateSerial("c02p1a8n0001").status == IdentityCheckStatus::InvalidFormat);
    CHECK(validateSerial("C02P-A8N0001").status == IdentityCheckStatus::InvalidFormat);
    CHECK(validateSerial("AAAAAAAAAAA").status == IdentityCheckStatus::AllZerosOrAllOnes);

    CHECK(validateMlb("SHORTMLB", 8).status == IdentityCheckStatus::WrongLength);
    CHECK(validateMlb("AAAAAAAAAAAAAAAAA", 17).status == IdentityCheckStatus::AllZerosOrAllOnes);
    CHECK(validateMlb("DVMPIANO000000001", 17).status == IdentityCheckStatus::PlaceholderConstant);
    CHECK(validateMlb("c02648701guj0pg1a", 17).status == IdentityCheckStatus::InvalidFormat);

    CHECK(validateRom(zeroMac, 6).status == IdentityCheckStatus::AllZerosOrAllOnes);
    CHECK(validateRom(ffMac, 6).status == IdentityCheckStatus::AllZerosOrAllOnes);
    CHECK(validateRom(mcastMac, 6).status == IdentityCheckStatus::MulticastOrInvalidAddress);
    CHECK(validateRom(retiredMac1, 6).status == IdentityCheckStatus::PlaceholderConstant);

    CHECK(!validateChipId(0).valid);
    CHECK(!validateChipId(UINT64_MAX).valid);

    return 0;
}

int testAppleKeyStoredAndUkb2Routing()
{
    const uint64_t uidBag501 = static_cast<uint64_t>(-501LL);
    const uint64_t uidBag502 = static_cast<uint64_t>(-502LL);
    const uint64_t sessBag = static_cast<uint64_t>(kSessionHandle);

    // 1. applekeystored requires isAdmin + domain.select + config.set.user_uuid -> kCapState | kCapBags only.
    {
        CallerContext partial1{"applekeystored", true, false, false, true, 1, true, true, false, 0};
        CHECK(!evaluateKeyStoreOpen(partial1).allowed);
        CallerContext partial2{"applekeystored", true, false, false, true, 1, true, false, true, 0};
        CHECK(!evaluateKeyStoreOpen(partial2).allowed);
        CallerContext nonAdm{"applekeystored", false, false, false, false, 1, true, true, true, 501};
        CHECK(!evaluateKeyStoreOpen(nonAdm).allowed);

        CallerContext aksd{"applekeystored", true, false, false, true, 1, true, true, true, 0};
        const OpenDecision d = evaluateKeyStoreOpen(aksd);
        CHECK(d.allowed);
        CHECK(!d.readOnlyState);
        CHECK(!d.grantCanAccessKeys);
        CHECK(d.capabilityMask == (kCapState | kCapBags));
        CHECK(d.daemonClass == EcosystemDaemonClass::AppleKeyStoreBagAdmin);

        for (uint32_t sel : {kSelCreateBag, kSelSaveBag, kSelUnloadBag, kSelSetSystem,
                             kSelLoadBag, kSelUnlockBag, kSelLockBag}) {
            CHECK(evaluateSelectorGate(d, {sel, 1, 1, 1}, 1).returnCode == kIorSuccess);
        }
        CHECK(evaluateSelectorGate(d, {kSelWrapKey, 2, uidBag501, 0}, 1).returnCode == kIorNotPermitted);
        CHECK(evaluateSelectorGate(d, {kSelUnwrapKey, 2, uidBag501, 0}, 1).returnCode == kIorNotPermitted);
        CHECK(evaluateSelectorGate(d, {kSelRefKeyOp, 1, uidBag501, 0}, 1).returnCode == kIorNotPermitted);

        // UserBagStore handle routing across staging=1, session=-2, -501, -502.
        const UserBagSlotState slots[] = {{501, true, false}, {502, false, true}};
        auto rStage = routeUserBagHandle(1, d, 1, false, true, 501, false, slots, 2);
        CHECK(rStage.returnCode == kIorSuccess && rStage.canonicalHandle == 1 && rStage.resolvedUid == 501);
        auto r501Locked = routeUserBagHandle(uidBag501, d, 1, false, false, 0, false, slots, 2);
        CHECK(r501Locked.returnCode == kIorSuccess && !r501Locked.unlocked);
        auto r502Unreg = routeUserBagHandle(uidBag502, d, 1, false, false, 0, false, slots, 2);
        CHECK(r502Unreg.returnCode == kAksNotFound);
        auto rSessDenied = routeUserBagHandle(sessBag, d, 1, false, false, 0, false, slots, 2);
        CHECK(rSessDenied.returnCode == kAksError);
    }

    // 2. UID 501 secd vs coreauthd vs ecosystem RO routing under UserBagStore.
    {
        CallerContext u501Ctx{"secd", false, true, false, true, 1, true, false, false, 501};
        const OpenDecision d501 = evaluateKeyStoreOpen(u501Ctx);
        const UserBagSlotState lockedSlots[] = {{501, true, false}};
        const UserBagSlotState unlockedSlots[] = {{501, true, true}};

        auto rLockedCrypto = routeUserBagHandle(sessBag, d501, 1, true, false, 0, false, lockedSlots, 1);
        CHECK(rLockedCrypto.returnCode == kIorSuccess && !rLockedCrypto.unlocked && !rLockedCrypto.cryptoAllowed);
        auto rUnlockedCrypto = routeUserBagHandle(sessBag, d501, 1, true, false, 0, false, unlockedSlots, 1);
        CHECK(rUnlockedCrypto.returnCode == kIorSuccess && rUnlockedCrypto.resolvedUid == 501 &&
              rUnlockedCrypto.canonicalHandle == -501 && rUnlockedCrypto.cryptoAllowed);
        auto rCross502 = routeUserBagHandle(uidBag502, d501, 1, true, false, 0, false, unlockedSlots, 1);
        CHECK(rCross502.returnCode == kAksNotFound);

        // ADR-002: coreauthd even with isAdmin + access-keychain-keys stays authRole=2 and sees NotFound on -501/-2.
        CallerContext caCtx{"coreauthd", true, true, false, false, 1, true, false, false, 0};
        const OpenDecision dCa = evaluateKeyStoreOpen(caCtx);
        CHECK(dCa.allowed && dCa.readOnlyState && !dCa.grantCanAccessKeys && dCa.authRole == 2);
        CHECK(routeUserBagHandle(uidBag501, dCa, 1, false, false, 0, false, unlockedSlots, 1).returnCode ==
              kAksNotFound);
        CHECK(routeUserBagHandle(sessBag, dCa, 1, false, false, 0, false, unlockedSlots, 1).returnCode ==
              kAksNotFound);
    }

    // 3. UKB2 24-byte header validation.
    uint8_t blob[kUkb2BlobBytes] = {};
    std::memcpy(blob, "UKB2", 4);
    writeLe32(blob + 4, 1);
    writeLe32(blob + 8, 501);
    writeLe32(blob + 12, 0);
    CHECK(validateUkb2BlobHeader(blob, sizeof(blob)).valid);
    writeLe32(blob + 8, 0);
    CHECK(validateUkb2BlobHeader(blob, sizeof(blob)).valid);
    writeLe32(blob + 8, 499);
    CHECK(!validateUkb2BlobHeader(blob, sizeof(blob)).valid);
    writeLe32(blob + 8, 501);
    writeLe32(blob + 12, 1);
    CHECK(!validateUkb2BlobHeader(blob, sizeof(blob)).valid);
    writeLe32(blob + 12, 0);
    writeLe32(blob + 4, 2);
    CHECK(!validateUkb2BlobHeader(blob, sizeof(blob)).valid);
    writeLe32(blob + 4, 1);
    blob[3] = '1';
    CHECK(!validateUkb2BlobHeader(blob, sizeof(blob)).valid);
    CHECK(!validateUkb2BlobHeader(blob, 23).valid);

    return 0;
}

int testDridV2IdentityContract()
{
    const uint8_t checkMsg[] = "123456789";
    CHECK(ieeeCrc32(checkMsg, 9) == 0xcbf43926u);

    DridV2Identity id{};
    id.uniqueChipId = 0x01004841594e5547ULL;
    const uint8_t mac[6] = {0x02, 0x77, 0x88, 0x99, 0xaa, 0xbb};
    std::memcpy(id.wifiMac, mac, 6);
    std::memcpy(id.serial, "F8Q9Z2X1M4", 11);       // 10 uppercase chars
    std::memcpy(id.mlb, "C02648701GUJ0PG1A", 18);   // 17 uppercase chars

    uint8_t bin[kDridV2BlobSize] = {};
    CHECK(packDridV2Identity(id, bin));
    CHECK(std::memcmp(bin, "DRID", 4) == 0);
    CHECK(bin[4] == 2 && bin[5] == 0);

    DridV2Identity parsed{};
    CHECK(validateDridV2Blob(bin, sizeof(bin), &parsed).valid);
    CHECK(parsed.uniqueChipId == id.uniqueChipId);
    CHECK(std::memcmp(parsed.wifiMac, id.wifiMac, 6) == 0);
    CHECK(std::strcmp(parsed.serial, id.serial) == 0);
    CHECK(std::strcmp(parsed.mlb, id.mlb) == 0);

    // Corrupting any field invalidates IEEE CRC32 or layout validation.
    for (size_t off : {size_t(0), size_t(4), size_t(8), size_t(16), size_t(28), size_t(38), size_t(59), size_t(60)}) {
        bin[off] ^= 0x01u;
        CHECK(!validateDridV2Blob(bin, sizeof(bin)).valid);
        bin[off] ^= 0x01u;
    }

    // Re-computing valid CRC32 over corrupted reserved byte [22] still fails layout check.
    bin[22] = 0x01u;
    writeLe32(bin + 60, ieeeCrc32(bin, 60));
    CHECK(!validateDridV2Blob(bin, sizeof(bin)).valid);

    CHECK(!validateDridV2Blob(bin, 63).valid);
    return 0;
}

}  // namespace

int main()
{
    if (testAdr002AuthIsolation() != 0)
        return 1;
    if (testCoreSystemSecdBluetoothAndHomeKit() != 0)
        return 1;
    if (testEcosystemDaemonsAdmissionAndSelectors() != 0)
        return 1;
    if (testPlatformIdentityContract() != 0)
        return 1;
    if (testAppleKeyStoredAndUkb2Routing() != 0)
        return 1;
    if (testDridV2IdentityContract() != 0)
        return 1;

    std::printf("keystore_ecosystem_host: PASS (%d assertions across 6 suites)\n", gTestsRun);
    return 0;
}
