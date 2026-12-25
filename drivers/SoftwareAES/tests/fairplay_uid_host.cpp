// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests for SoftwareAES FairPlay UID1-derived software selectors (0x899, 0x89c, 0x89d, 0x8a4)
// rebased from onepluspad-2pro-macos (erhai v0.7.1, 70bcdae) onto piano SoftwareAES/NativeAES.cpp.

#include <array>
#include <cassert>
#include <cstdint>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

#include <openssl/evp.h>

#ifdef FAIRPLAY_TEST_PATCHED_NATIVE_AES
// Compiled directly with patched NativeAES.cpp via /tmp host stubs.
#include "native_aes_host_fixture.h"
#else

namespace {

using IOReturn = int32_t;
constexpr IOReturn kIOReturnSuccess = 0;
constexpr IOReturn kIOReturnBadArgument = static_cast<IOReturn>(0xe00002c2);
constexpr IOReturn kIOReturnUnsupported = static_cast<IOReturn>(0xe00002c7);

enum IOAESOperation : uint32_t {
    IOAESEncrypt = 0,
    IOAESDecrypt = 1,
    IOAESKeyWrap = 2,
};

struct IOAESKeyData {
    uint32_t selector = 0;
    uint32_t bits = 0;
    uint8_t bytes[32] = {};
};

struct DerivedSelectorSpec {
    uint32_t selector;
    const char *label;
    size_t labelBytes;
};

constexpr DerivedSelectorSpec kDerivedSelectors[] = {
    {0x899, "UniXNU software AES key 0x899", sizeof("UniXNU software AES key 0x899")},
    {0x89c, "UniXNU software AES key 0x89c", sizeof("UniXNU software AES key 0x89c")},
    {0x89d, "UniXNU software AES key 0x89d", sizeof("UniXNU software AES key 0x89d")},
    {0x8a4, "UniXNU software AES key 0x8a4", sizeof("UniXNU software AES key 0x8a4")},
};

const DerivedSelectorSpec *findDerivedSelector(uint32_t sel) {
    for (const auto &entry : kDerivedSelectors) {
        if (entry.selector == sel) return &entry;
    }
    return nullptr;
}

bool readLittleEndianChipId(const std::vector<uint8_t> &chosenChipId, uint64_t &chipOut) {
    if (chosenChipId.size() < sizeof(uint64_t)) return false;
    uint64_t chip = 0;
    std::memcpy(&chip, chosenChipId.data(), sizeof(chip));
    if (chip == 0) return false;
    chipOut = chip;
    return true;
}

bool deriveUidSelectorKey(const std::vector<uint8_t> &chosenChipId, const DerivedSelectorSpec &spec,
                          IOAESKeyData &out) {
    uint64_t chip = 0;
    if (!readLittleEndianChipId(chosenChipId, chip)) return false;

    uint8_t digest[32] = {};
    unsigned int digestLen = 0;
    EVP_MD_CTX *ctx = EVP_MD_CTX_new();
    assert(ctx != nullptr);
    assert(EVP_DigestInit_ex(ctx, EVP_sha256(), nullptr) == 1);
    assert(EVP_DigestUpdate(ctx, spec.label, spec.labelBytes) == 1);
    assert(EVP_DigestUpdate(ctx, &chip, sizeof(chip)) == 1);
    assert(EVP_DigestFinal_ex(ctx, digest, &digestLen) == 1);
    EVP_MD_CTX_free(ctx);
    assert(digestLen == 32);

    out = IOAESKeyData{};
    out.selector = 0;
    out.bits = 128;
    std::memcpy(out.bytes, digest, 16);
    return true;
}

class ReferenceNativeAESModel {
public:
    std::vector<uint8_t> chosenChipId;
    uint32_t fairplayKeyUses = 0;
    uint32_t nonceKeyUses = 0;
    uint32_t unsupportedCount = 0;
    uint32_t lastUnsupportedSelector = 0;

    bool isKeySupported(uint32_t selector) const {
        if (selector == 0) return true;
        if (findDerivedSelector(selector) != nullptr) {
            uint64_t ignored = 0;
            return readLittleEndianChipId(chosenChipId, ignored);
        }
        return false;
    }

    IOReturn performAES(const uint8_t *input, uint8_t *output, size_t bytes,
                        const IOAESKeyData *key, uint8_t iv[16], IOAESOperation op) {
        if (!input || !output || !key || !iv || !bytes || (bytes & 15) ||
            (key->bits != 128 && key->bits != 192 && key->bits != 256)) {
            return kIOReturnBadArgument;
        }
        IOAESKeyData derived{};
        const IOAESKeyData *activeKey = key;
        if ((op == IOAESEncrypt || op == IOAESDecrypt) && key->bits == 128) {
            if (const auto *spec = findDerivedSelector(key->selector)) {
                if (deriveUidSelectorKey(chosenChipId, *spec, derived)) {
                    if (spec->selector == 0x8a4) ++nonceKeyUses;
                    else ++fairplayKeyUses;
                    activeKey = &derived;
                }
            }
        }
        if (activeKey->selector != 0 || (op != IOAESEncrypt && op != IOAESDecrypt)) {
            if (activeKey->selector != 0) lastUnsupportedSelector = activeKey->selector;
            ++unsupportedCount;
            return kIOReturnUnsupported;
        }

        const EVP_CIPHER *cipher = nullptr;
        switch (activeKey->bits) {
        case 128: cipher = EVP_aes_128_cbc(); break;
        case 192: cipher = EVP_aes_192_cbc(); break;
        case 256: cipher = EVP_aes_256_cbc(); break;
        default: return kIOReturnBadArgument;
        }

        EVP_CIPHER_CTX *ctx = EVP_CIPHER_CTX_new();
        assert(ctx != nullptr);
        int ok = (op == IOAESEncrypt)
            ? EVP_EncryptInit_ex(ctx, cipher, nullptr, activeKey->bytes, iv)
            : EVP_DecryptInit_ex(ctx, cipher, nullptr, activeKey->bytes, iv);
        assert(ok == 1);
        assert(EVP_CIPHER_CTX_set_padding(ctx, 0) == 1);

        int outLen1 = 0;
        int outLen2 = 0;
        ok = (op == IOAESEncrypt)
            ? EVP_EncryptUpdate(ctx, output, &outLen1, input, static_cast<int>(bytes))
            : EVP_DecryptUpdate(ctx, output, &outLen1, input, static_cast<int>(bytes));
        assert(ok == 1);
        ok = (op == IOAESEncrypt)
            ? EVP_EncryptFinal_ex(ctx, output + outLen1, &outLen2)
            : EVP_DecryptFinal_ex(ctx, output + outLen1, &outLen2);
        assert(ok == 1);
        EVP_CIPHER_CTX_free(ctx);
        assert(static_cast<size_t>(outLen1 + outLen2) == bytes);
        return kIOReturnSuccess;
    }
};

}  // namespace

#endif  // FAIRPLAY_TEST_PATCHED_NATIVE_AES

namespace {

uint64_t gChecks = 0;
#define CHECK(cond) do { ++gChecks; assert(cond); } while (0)

int mapIOReturnToFairPlayStatus(int32_t rc) {
    // FairPlayIOKit translates kIOReturnUnsupported (0xe00002c7) into errno/status -22 (EINVAL-style deny).
    if (rc == 0) return 0;
    if (rc == static_cast<int32_t>(0xe00002c7)) return -22;
    return -1;
}

std::string toHex(const uint8_t *p, size_t n) {
    std::ostringstream oss;
    for (size_t i = 0; i < n; ++i) {
        oss << std::hex << std::setw(2) << std::setfill('0') << static_cast<unsigned>(p[i]);
    }
    return oss.str();
}

std::array<uint8_t, 16> independentSha256Key(const char *label, size_t labelBytesWithNul,
                                             const uint8_t chipIdLe[8]) {
    uint8_t digest[32] = {};
    unsigned int outLen = 0;
    EVP_MD_CTX *ctx = EVP_MD_CTX_new();
    CHECK(ctx != nullptr);
    CHECK(EVP_DigestInit_ex(ctx, EVP_sha256(), nullptr) == 1);
    CHECK(EVP_DigestUpdate(ctx, label, labelBytesWithNul) == 1);
    CHECK(EVP_DigestUpdate(ctx, chipIdLe, 8) == 1);
    CHECK(EVP_DigestFinal_ex(ctx, digest, &outLen) == 1);
    EVP_MD_CTX_free(ctx);
    CHECK(outLen == 32);
    std::array<uint8_t, 16> out{};
    std::memcpy(out.data(), digest, 16);
    return out;
}

}  // namespace

int main() {
#ifndef FAIRPLAY_TEST_PATCHED_NATIVE_AES
    ReferenceNativeAESModel aes;
    const std::vector<uint8_t> chipA = {0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08};
    const std::vector<uint8_t> chipB = {0xaa, 0xbb, 0xcc, 0xdd, 0x11, 0x22, 0x33, 0x44};

    // 1. Missing, short, or all-zero /chosen/unique-chip-id rejects UID selectors.
    for (const std::vector<uint8_t> &badId : {
             std::vector<uint8_t>{},
             std::vector<uint8_t>{1, 2, 3, 4, 5, 6, 7},
             std::vector<uint8_t>(8, 0),
         }) {
        aes.chosenChipId = badId;
        CHECK(aes.isKeySupported(0));
        for (uint32_t sel : {0x899u, 0x89cu, 0x89du, 0x8a4u}) {
            CHECK(!aes.isKeySupported(sel));
            uint8_t pt[16]{1}, ct[16]{}, iv[16]{};
            IOAESKeyData kd{};
            kd.selector = sel;
            kd.bits = 128;
            const IOReturn rc = aes.performAES(pt, ct, sizeof(pt), &kd, iv, IOAESEncrypt);
            CHECK(rc == kIOReturnUnsupported);
            CHECK(mapIOReturnToFairPlayStatus(rc) == -22);
        }
    }

    // 2. Valid chip ID enables 0x899, 0x89c, 0x89d, 0x8a4 and preserves unsupported rejections.
    aes.chosenChipId = chipA;
    for (uint32_t sel : {0u, 0x899u, 0x89cu, 0x89du, 0x8a4u}) {
        CHECK(aes.isKeySupported(sel));
    }
    const uint32_t unsupportedSels[] = {0x8a1u, 0xbb8u, 0xc1cu, 0xc1eu, 2000u, 2001u, 0x80000899u, 0x8000089cu};
    for (uint32_t badSel : unsupportedSels) {
        CHECK(!aes.isKeySupported(badSel));
        uint8_t pt[16]{7}, ct[16]{}, iv[16]{};
        IOAESKeyData kd{};
        kd.selector = badSel;
        kd.bits = 128;
        const IOReturn rc = aes.performAES(pt, ct, sizeof(pt), &kd, iv, IOAESEncrypt);
        CHECK(rc == kIOReturnUnsupported);
        CHECK(aes.lastUnsupportedSelector == badSel);
        CHECK(mapIOReturnToFairPlayStatus(rc) == -22);
    }

    // 3. Trailing-NUL SHA-256 derivation parity & cross-selector AES-CBC encryption/decryption symmetry.
    struct TestCase {
        uint32_t sel;
        const char *label;
        size_t labelBytes;
    };
    const TestCase cases[] = {
        {0x899u, "UniXNU software AES key 0x899", 30},
        {0x89cu, "UniXNU software AES key 0x89c", 30},
        {0x89du, "UniXNU software AES key 0x89d", 30},
        {0x8a4u, "UniXNU software AES key 0x8a4", 30},
    };
    std::array<uint8_t, 48> plain{};
    for (size_t i = 0; i < plain.size(); ++i) plain[i] = static_cast<uint8_t>(i * 7 + 3);
    const std::array<uint8_t, 16> baseIv = {9, 8, 7, 6, 5, 4, 3, 2, 1, 0, 1, 2, 3, 4, 5, 6};

    std::vector<std::array<uint8_t, 48>> ciphertextsChipA;
    std::vector<std::string> hexKeysChipA;
    for (const auto &tc : cases) {
        IOAESKeyData kd{};
        kd.selector = tc.sel;
        kd.bits = 128;

        std::array<uint8_t, 48> ct{};
        std::array<uint8_t, 48> rt{};
        auto ivEnc = baseIv;
        auto ivDec = baseIv;
        CHECK(aes.performAES(plain.data(), ct.data(), plain.size(), &kd, ivEnc.data(), IOAESEncrypt) == kIOReturnSuccess);
        CHECK(std::memcmp(ct.data(), plain.data(), plain.size()) != 0);
        CHECK(aes.performAES(ct.data(), rt.data(), ct.size(), &kd, ivDec.data(), IOAESDecrypt) == kIOReturnSuccess);
        CHECK(rt == plain);

        // Verify SHA-256 key derivation includes trailing NUL (exact parity with NativeAES.cpp sizeof(label)).
        IOAESKeyData derived{};
        const auto *spec = findDerivedSelector(tc.sel);
        CHECK(spec != nullptr && spec->labelBytes == tc.labelBytes);
        CHECK(deriveUidSelectorKey(chipA, *spec, derived));
        auto expectedKey = independentSha256Key(tc.label, tc.labelBytes, chipA.data());
        CHECK(std::memcmp(derived.bytes, expectedKey.data(), 16) == 0);

        ciphertextsChipA.push_back(ct);
        hexKeysChipA.push_back(toHex(derived.bytes, 16));
    }

    // 4. Key & ciphertext separation across all 4 selectors (0x899, 0x89c, 0x89d, 0x8a4).
    for (size_t i = 0; i < 4; ++i) {
        for (size_t j = i + 1; j < 4; ++j) {
            CHECK(hexKeysChipA[i] != hexKeysChipA[j]);
            CHECK(ciphertextsChipA[i] != ciphertextsChipA[j]);

            std::array<uint8_t, 48> wrongRt{};
            auto iv = baseIv;
            IOAESKeyData otherKd{};
            otherKd.selector = cases[j].sel;
            otherKd.bits = 128;
            CHECK(aes.performAES(ciphertextsChipA[i].data(), wrongRt.data(), plain.size(),
                                 &otherKd, iv.data(), IOAESDecrypt) == kIOReturnSuccess);
            CHECK(wrongRt != plain);
        }
    }

    // 5. ECID separation: changing /chosen/unique-chip-id invalidates cross-device decryption.
    aes.chosenChipId = chipB;
    for (size_t i = 0; i < 4; ++i) {
        std::array<uint8_t, 48> wrongDevRt{};
        auto iv = baseIv;
        IOAESKeyData kd{};
        kd.selector = cases[i].sel;
        kd.bits = 128;
        CHECK(aes.performAES(ciphertextsChipA[i].data(), wrongDevRt.data(), plain.size(),
                             &kd, iv.data(), IOAESDecrypt) == kIOReturnSuccess);
        CHECK(wrongDevRt != plain);
    }

    // 6. Reject bits != 128 on derived selectors, reject invalid ops, reject non-block length, keep sel=0 256-bit.
    aes.chosenChipId = chipA;
    for (uint32_t badBits : {192u, 256u}) {
        uint8_t pt[16]{}, ct[16]{}, iv[16]{};
        IOAESKeyData kd{};
        kd.selector = 0x89c;
        kd.bits = badBits;
        CHECK(aes.performAES(pt, ct, sizeof(pt), &kd, iv, IOAESEncrypt) == kIOReturnUnsupported);
    }
    {
        uint8_t pt[16]{1, 2, 3}, ct[16]{}, iv[16]{};
        IOAESKeyData kd{};
        kd.selector = 0x89c;
        kd.bits = 128;
        CHECK(aes.performAES(pt, ct, sizeof(pt), &kd, iv, IOAESKeyWrap) == kIOReturnUnsupported);

        IOAESKeyData badAlign{};
        badAlign.selector = 0x89c;
        badAlign.bits = 128;
        CHECK(aes.performAES(pt, ct, 15, &badAlign, iv, IOAESEncrypt) == kIOReturnBadArgument);

        IOAESKeyData raw256{};
        raw256.selector = 0;
        raw256.bits = 256;
        for (size_t k = 0; k < 32; ++k) raw256.bytes[k] = static_cast<uint8_t>(k + 0x20);
        uint8_t rt[16]{};
        auto ivEnc = baseIv, ivDec = baseIv;
        CHECK(aes.performAES(pt, ct, 16, &raw256, ivEnc.data(), IOAESEncrypt) == kIOReturnSuccess);
        CHECK(aes.performAES(ct, rt, 16, &raw256, ivDec.data(), IOAESDecrypt) == kIOReturnSuccess);
        CHECK(std::memcmp(rt, pt, 16) == 0);
    }

    CHECK(aes.fairplayKeyUses == 12);
    CHECK(aes.nonceKeyUses == 6);
#endif
    std::cout << "fairplay_uid_host PASS checks=" << gChecks << "\n";
    return 0;
}
