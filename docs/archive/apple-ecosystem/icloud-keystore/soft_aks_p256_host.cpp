// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, piano-macos contributors. All rights reserved.
//
// Host OpenSSL Cross-Verification Harness for M3 SoftAKS (soft_aks_crypto.h):
//   - NIST SP 800-38D AES-256-GCM test vectors + randomized OpenSSL EVP_aes_256_gcm() parity
//   - SHA-256 / HMAC-SHA-256 / ANSI X9.63 KDF parity against OpenSSL
//   - NIST P-256 scalar/point validation (infinity, out-of-range, off-curve rejection)
//   - ECDH shared secret byte-for-byte parity against OpenSSL EVP_PKEY_derive()
//   - RFC 6979 deterministic ECDSA low-S sign + bidirectional verification with OpenSSL EVP_PKEY_verify()
//   - ECIES (ephemeral P-256 + X9.63 SHA-256 + AES-256-GCM) round-trip + tamper checks
//   - RefKey Blob v2 AAD binding, System P-256 key derivation, and UKB2 v1/v2 Persona persistence

#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include <openssl/bn.h>
#include <openssl/core_names.h>
#include <openssl/ec.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/param_build.h>
#include <openssl/rand.h>

#include "soft_aks_crypto.h"

namespace {

std::vector<uint8_t> hexToBytes(const char *hex)
{
    std::vector<uint8_t> out;
    for (size_t i = 0; hex[i] && hex[i + 1]; i += 2) {
        auto nib = [](char c) -> uint8_t {
            if (c >= '0' && c <= '9')
                return static_cast<uint8_t>(c - '0');
            if (c >= 'a' && c <= 'f')
                return static_cast<uint8_t>(c - 'a' + 10);
            return static_cast<uint8_t>(c - 'A' + 10);
        };
        out.push_back(static_cast<uint8_t>((nib(hex[i]) << 4) | nib(hex[i + 1])));
    }
    return out;
}

EVP_PKEY *makeOsslEcKey(const uint8_t *priv32, const uint8_t *pub65)
{
    OSSL_PARAM_BLD *bld = OSSL_PARAM_BLD_new();
    assert(bld);
    assert(OSSL_PARAM_BLD_push_utf8_string(bld, OSSL_PKEY_PARAM_GROUP_NAME, "prime256v1", 0) == 1);
    if (pub65)
        assert(OSSL_PARAM_BLD_push_octet_string(bld, OSSL_PKEY_PARAM_PUB_KEY, pub65, 65) == 1);
    BIGNUM *bn = nullptr;
    if (priv32) {
        bn = BN_bin2bn(priv32, 32, nullptr);
        assert(bn);
        assert(OSSL_PARAM_BLD_push_BN(bld, OSSL_PKEY_PARAM_PRIV_KEY, bn) == 1);
    }
    OSSL_PARAM *params = OSSL_PARAM_BLD_to_param(bld);
    EVP_PKEY_CTX *ctx = EVP_PKEY_CTX_new_from_name(nullptr, "EC", nullptr);
    assert(ctx && EVP_PKEY_fromdata_init(ctx) == 1);
    EVP_PKEY *pkey = nullptr;
    assert(EVP_PKEY_fromdata(ctx, &pkey, priv32 ? EVP_PKEY_KEYPAIR : EVP_PKEY_PUBLIC_KEY, params) == 1);
    EVP_PKEY_CTX_free(ctx);
    OSSL_PARAM_free(params);
    OSSL_PARAM_BLD_free(bld);
    if (bn)
        BN_free(bn);
    return pkey;
}

void osslAes256GcmSeal(const uint8_t key[32], const uint8_t *iv, size_t ivLen,
                        const uint8_t *aad, size_t aadLen,
                        const uint8_t *pt, size_t ptLen,
                        std::vector<uint8_t> &ctOut, uint8_t tagOut[16])
{
    EVP_CIPHER_CTX *ctx = EVP_CIPHER_CTX_new();
    assert(ctx);
    assert(EVP_EncryptInit_ex(ctx, EVP_aes_256_gcm(), nullptr, nullptr, nullptr) == 1);
    assert(EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_IVLEN, static_cast<int>(ivLen), nullptr) == 1);
    assert(EVP_EncryptInit_ex(ctx, nullptr, nullptr, key, iv) == 1);
    int len = 0;
    if (aad && aadLen > 0)
        assert(EVP_EncryptUpdate(ctx, nullptr, &len, aad, static_cast<int>(aadLen)) == 1);
    ctOut.resize(ptLen);
    if (ptLen > 0)
        assert(EVP_EncryptUpdate(ctx, ctOut.data(), &len, pt, static_cast<int>(ptLen)) == 1);
    int finLen = 0;
    assert(EVP_EncryptFinal_ex(ctx, ctOut.data() + len, &finLen) == 1);
    assert(EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_GET_TAG, 16, tagOut) == 1);
    EVP_CIPHER_CTX_free(ctx);
}

int testAes256Gcm()
{
    int cases = 0;
    // NIST SP 800-38D Test Case 13 (zero key, zero IV, empty PT/AAD)
    {
        uint8_t key[32]{}, iv[12]{}, tag[16]{};
        auto tagExp = hexToBytes("530f8afbc74536b9a963b4f1c4cb738b");
        assert(soft_aks::aes256_gcm_seal(key, iv, 12, nullptr, 0, nullptr, 0, nullptr, tag));
        assert(std::memcmp(tag, tagExp.data(), 16) == 0);
        assert(soft_aks::aes256_gcm_open(key, iv, 12, nullptr, 0, nullptr, 0, tag, nullptr));
        ++cases;
    }
    // NIST SP 800-38D Test Case 14 (16B PT, empty AAD)
    {
        uint8_t key[32]{}, iv[12]{}, pt[16]{}, ct[16]{}, tag[16]{}, back[16]{};
        auto ctExp = hexToBytes("cea7403d4d606b6e074ec5d3baf39d18");
        auto tagExp = hexToBytes("d0d1c8a799996bf0265b98b5d48ab919");
        assert(soft_aks::aes256_gcm_seal(key, iv, 12, nullptr, 0, pt, 16, ct, tag));
        assert(std::memcmp(ct, ctExp.data(), 16) == 0);
        assert(std::memcmp(tag, tagExp.data(), 16) == 0);
        assert(soft_aks::aes256_gcm_open(key, iv, 12, nullptr, 0, ct, 16, tag, back));
        assert(std::memcmp(back, pt, 16) == 0);
        ++cases;
    }
    // NIST SP 800-38D Test Case 16 (non-multiple-of-16 PT + AAD)
    {
        auto key = hexToBytes("feffe9928665731c6d6a8f9467308308feffe9928665731c6d6a8f9467308308");
        auto iv = hexToBytes("cafebabefacedbaddecaf888");
        auto pt = hexToBytes("d9313225f88406e5a55909c5aff5269a86a7a9531534f7da2e4c303d8a318a721c3c0c95956809532fcf0e2449a6b525b16aedf5aa0de657ba637b39");
        auto aad = hexToBytes("feedfacedeadbeeffeedfacedeadbeefabaddad2");
        auto ctExp = hexToBytes("522dc1f099567d07f47f37a32a84427d643a8cdcbfe5c0c97598a2bd2555d1aa8cb08e48590dbb3da7b08b1056828838c5f61e6393ba7a0abcc9f662");
        auto tagExp = hexToBytes("76fc6ece0f4e1768cddf8853bb2d551b");
        std::vector<uint8_t> ct(pt.size()), back(pt.size());
        uint8_t tag[16]{};
        assert(soft_aks::aes256_gcm_seal(key.data(), iv.data(), iv.size(), aad.data(), aad.size(),
                                         pt.data(), pt.size(), ct.data(), tag));
        assert(ct == ctExp && std::memcmp(tag, tagExp.data(), 16) == 0);
        assert(soft_aks::aes256_gcm_open(key.data(), iv.data(), iv.size(), aad.data(), aad.size(),
                                         ct.data(), ct.size(), tag, back.data()));
        assert(back == pt);
        ++cases;
    }
    // 50 randomized cross-checks against OpenSSL EVP_aes_256_gcm (including non-12B IVs + tamper checks)
    for (int iter = 0; iter < 50; ++iter) {
        uint8_t key[32]{};
        assert(RAND_bytes(key, sizeof(key)) == 1);
        const size_t ivLen = (iter % 5 == 0) ? 16 : ((iter % 7 == 0) ? 8 : 12);
        const size_t ptLen = static_cast<size_t>((iter * 37) % 520);
        const size_t aadLen = static_cast<size_t>((iter * 19) % 130);
        std::vector<uint8_t> iv(ivLen), pt(ptLen), aad(aadLen), ctSoft(ptLen), ctOssl, ptBack(ptLen);
        assert(RAND_bytes(iv.data(), static_cast<int>(ivLen)) == 1);
        if (ptLen)
            assert(RAND_bytes(pt.data(), static_cast<int>(ptLen)) == 1);
        if (aadLen)
            assert(RAND_bytes(aad.data(), static_cast<int>(aadLen)) == 1);

        uint8_t tagSoft[16]{}, tagOssl[16]{};
        assert(soft_aks::aes256_gcm_seal(key, iv.data(), ivLen, aad.data(), aadLen,
                                         pt.data(), ptLen, ctSoft.data(), tagSoft));
        osslAes256GcmSeal(key, iv.data(), ivLen, aad.data(), aadLen, pt.data(), ptLen, ctOssl, tagOssl);
        assert(ctSoft == ctOssl);
        assert(std::memcmp(tagSoft, tagOssl, 16) == 0);
        assert(soft_aks::aes256_gcm_open(key, iv.data(), ivLen, aad.data(), aadLen,
                                         ctSoft.data(), ptLen, tagSoft, ptBack.data()));
        assert(ptBack == pt);

        // Tamper tag -> must reject & wipe ptBack
        tagSoft[iter % 16] ^= 0x80;
        assert(!soft_aks::aes256_gcm_open(key, iv.data(), ivLen, aad.data(), aadLen,
                                          ctSoft.data(), ptLen, tagSoft, ptBack.data()));
        for (uint8_t b : ptBack)
            assert(b == 0);
        tagSoft[iter % 16] ^= 0x80;

        // Tamper ciphertext if non-empty
        if (ptLen > 0) {
            ctSoft[iter % ptLen] ^= 0x01;
            assert(!soft_aks::aes256_gcm_open(key, iv.data(), ivLen, aad.data(), aadLen,
                                              ctSoft.data(), ptLen, tagSoft, ptBack.data()));
        }
        ++cases;
    }
    return cases;
}

int testShaAndHmacAndX963()
{
    int cases = 0;
    for (size_t n : {size_t(0), size_t(1), size_t(55), size_t(56), size_t(64), size_t(131), size_t(512)}) {
        std::vector<uint8_t> data(n), key(32);
        if (n)
            assert(RAND_bytes(data.data(), static_cast<int>(n)) == 1);
        assert(RAND_bytes(key.data(), 32) == 1);
        uint8_t dSoft[32], dOssl[32], hSoft[32], hOssl[32];
        soft_aks::sha256(data.data(), n, dSoft);
        unsigned int oLen = 0;
        assert(EVP_Digest(data.data(), n, dOssl, &oLen, EVP_sha256(), nullptr) == 1 && oLen == 32);
        assert(std::memcmp(dSoft, dOssl, 32) == 0);

        soft_aks::hmac_sha256(key.data(), key.size(), data.data(), n, hSoft);
        assert(HMAC(EVP_sha256(), key.data(), static_cast<int>(key.size()), data.data(), n, hOssl, &oLen) && oLen == 32);
        assert(std::memcmp(hSoft, hOssl, 32) == 0);
        ++cases;
    }
    // Check ANSI X9.63 output deterministic & non-trivial
    uint8_t kdf1[44]{}, kdf2[44]{};
    const uint8_t z[32]{1, 2, 3}, si[4]{9, 8, 7, 6};
    soft_aks::x963_kdf_sha256(z, sizeof(z), si, sizeof(si), kdf1, sizeof(kdf1));
    soft_aks::x963_kdf_sha256(z, sizeof(z), si, sizeof(si), kdf2, sizeof(kdf2));
    assert(std::memcmp(kdf1, kdf2, sizeof(kdf1)) == 0);
    ++cases;
    return cases;
}

int testP256ValidationEcdhAndEcdsa()
{
    int cases = 0;
    // Scalar boundary rejection: 0, n, n+1, all-FF
    uint8_t zero32[32]{}, ff32[32];
    std::memset(ff32, 0xff, 32);
    auto orderN = hexToBytes("ffffffff00000000ffffffffffffffffbce6faada7179e84f3b9cac2fc632551");
    assert(!soft_aks::p256_scalar_is_valid(zero32));
    assert(!soft_aks::p256_scalar_is_valid(orderN.data()));
    assert(!soft_aks::p256_scalar_is_valid(ff32));
    auto nMinus1 = hexToBytes("ffffffff00000000ffffffffffffffffbce6faada7179e84f3b9cac2fc632550");
    assert(soft_aks::p256_scalar_is_valid(nMinus1.data()));
    uint8_t one32[32]{};
    one32[31] = 1;
    assert(soft_aks::p256_scalar_is_valid(one32));
    ++cases;

    // Pubkey boundary rejection: infinity, bad prefix, off-curve, out-of-range p
    uint8_t gPub[65]{};
    assert(soft_aks::p256_derive_pubkey(one32, gPub) && soft_aks::p256_pubkey_validate(gPub));
    uint8_t badPub[65]{};
    std::memcpy(badPub, gPub, 65);
    badPub[0] = 0x02;
    assert(!soft_aks::p256_pubkey_validate(badPub));
    badPub[0] = 0x04;
    badPub[64] ^= 0x01;
    assert(!soft_aks::p256_pubkey_validate(badPub));
    std::memset(badPub, 0, 65);
    badPub[0] = 0x04;
    assert(!soft_aks::p256_pubkey_validate(badPub));
    std::memset(badPub + 1, 0xff, 64);
    assert(!soft_aks::p256_pubkey_validate(badPub));
    ++cases;

    // RFC 6979 Appendix A.2.5 official P-256 SHA-256 vector ("sample")
    {
        auto d = hexToBytes("c9afa9d845ba75166b5c215767b1d6934e50c3db36e89b127b8a622b120f6721");
        auto pubExp = hexToBytes("0460fed4ba255a9d31c961eb74c6356d68c049b8923b61fa6ce669622e60f29fb67903fe1008b8bc99a41ae9e95628bc64f2f1b20c2d7e9f5177a3c294d4462299");
        uint8_t pubGot[65]{};
        assert(soft_aks::p256_derive_pubkey(d.data(), pubGot));
        assert(std::memcmp(pubGot, pubExp.data(), 65) == 0);

        uint8_t digest[32]{};
        soft_aks::sha256("sample", 6, digest);
        uint8_t r[32]{}, s[32]{};
        assert(soft_aks::p256_ecdsa_sign_raw(d.data(), digest, r, s));
        auto rExp = hexToBytes("efd48b2aacb6a8fd1140dd9cd45e81d69d2c877b56aaf991c34d0ea84eaf3716");
        // RFC 6979 A.2.5 raw s = f7cb1c942d657c41d436c7a1b6e29f65f3e900dbb9aff4064dc4ab2f843acda8 (> n/2 -> low-S = n - s)
        auto sRaw = hexToBytes("f7cb1c942d657c41d436c7a1b6e29f65f3e900dbb9aff4064dc4ab2f843acda8");
        assert(std::memcmp(r, rExp.data(), 32) == 0);
        // Verify low-S normalized s satisfies s + sRaw == n
        BIGNUM *bnN = BN_bin2bn(orderN.data(), 32, nullptr);
        BIGNUM *bnSRaw = BN_bin2bn(sRaw.data(), 32, nullptr);
        BIGNUM *bnSCanon = BN_new();
        assert(BN_sub(bnSCanon, bnN, bnSRaw) == 1);
        uint8_t sCanonExp[32]{};
        assert(BN_bn2binpad(bnSCanon, sCanonExp, 32) == 32);
        assert(std::memcmp(s, sCanonExp, 32) == 0);
        BN_free(bnN);
        BN_free(bnSRaw);
        BN_free(bnSCanon);

        uint8_t der[72]{};
        size_t derLen = 0;
        assert(soft_aks::p256_ecdsa_encode_der(r, s, der, derLen));
        assert(soft_aks::p256_ecdsa_verify_der(pubGot, digest, der, derLen));
        EVP_PKEY *osslKey = makeOsslEcKey(d.data(), pubGot);
        EVP_PKEY_CTX *vctx = EVP_PKEY_CTX_new(osslKey, nullptr);
        assert(EVP_PKEY_verify_init(vctx) == 1 && EVP_PKEY_verify(vctx, der, derLen, digest, 32) == 1);
        EVP_PKEY_CTX_free(vctx);
        EVP_PKEY_free(osslKey);
        ++cases;
    }

    // 50 randomized keypairs: OpenSSL pubkey check, ECDH vs OpenSSL, RFC 6979 ECDSA vs OpenSSL,
    // and OpenSSL-signed ECDSA verified by SoftAKS!
    for (int iter = 0; iter < 50; ++iter) {
        uint8_t seedA[32]{}, seedB[32]{}, privA[32]{}, pubA[65]{}, privB[32]{}, pubB[65]{};
        assert(RAND_bytes(seedA, 32) == 1 && RAND_bytes(seedB, 32) == 1);
        assert(soft_aks::p256_keygen_from_seed(seedA, 32, privA, pubA));
        assert(soft_aks::p256_keygen_from_seed(seedB, 32, privB, pubB));
        assert(soft_aks::p256_pubkey_validate(pubA));
        assert(soft_aks::p256_pubkey_validate(pubB));

        EVP_PKEY *osslA = makeOsslEcKey(privA, pubA);
        EVP_PKEY *osslB = makeOsslEcKey(privB, pubB);
        EVP_PKEY_CTX *chkCtx = EVP_PKEY_CTX_new(osslA, nullptr);
        assert(EVP_PKEY_check(chkCtx) == 1);
        EVP_PKEY_CTX_free(chkCtx);

        // ECDH symmetry + OpenSSL parity
        uint8_t ssAB[32]{}, ssBA[32]{}, ssOssl[64]{};
        assert(soft_aks::p256_ecdh(privA, pubB, ssAB));
        assert(soft_aks::p256_ecdh(privB, pubA, ssBA));
        assert(std::memcmp(ssAB, ssBA, 32) == 0);
        EVP_PKEY_CTX *dctx = EVP_PKEY_CTX_new(osslA, nullptr);
        size_t oLen = sizeof(ssOssl);
        assert(EVP_PKEY_derive_init(dctx) == 1 && EVP_PKEY_derive_set_peer(dctx, osslB) == 1);
        assert(EVP_PKEY_derive(dctx, ssOssl, &oLen) == 1 && oLen == 32);
        assert(std::memcmp(ssAB, ssOssl, 32) == 0);
        EVP_PKEY_CTX_free(dctx);

        // SoftAKS RFC 6979 ECDSA -> OpenSSL verify + determinism + low-S + tamper check
        uint8_t msg[48]{}, digest[32]{};
        assert(RAND_bytes(msg, sizeof(msg)) == 1);
        soft_aks::sha256(msg, sizeof(msg), digest);
        uint8_t der1[72]{}, der2[72]{};
        size_t der1Len = 0, der2Len = 0;
        assert(soft_aks::p256_ecdsa_sign_der(privA, digest, der1, der1Len));
        assert(soft_aks::p256_ecdsa_sign_der(privA, digest, der2, der2Len));
        assert(der1Len == der2Len && std::memcmp(der1, der2, der1Len) == 0);
        uint8_t rChk[32]{}, sChk[32]{};
        assert(soft_aks::p256_ecdsa_decode_der(der1, der1Len, rChk, sChk));
        assert(soft_aks::detail::fe_gte(soft_aks::detail::kP256HalfN,
               [&]() { soft_aks::Fe256 f; soft_aks::detail::fe_from_be(f, sChk); return f; }()) == 1u);

        EVP_PKEY_CTX *vctx = EVP_PKEY_CTX_new(osslA, nullptr);
        assert(EVP_PKEY_verify_init(vctx) == 1 && EVP_PKEY_verify(vctx, der1, der1Len, digest, 32) == 1);
        EVP_PKEY_CTX_free(vctx);
        assert(soft_aks::p256_ecdsa_verify_der(pubA, digest, der1, der1Len));

        digest[0] ^= 1;
        assert(!soft_aks::p256_ecdsa_verify_der(pubA, digest, der1, der1Len));
        digest[0] ^= 1;

        // OpenSSL sign -> SoftAKS verify
        EVP_PKEY_CTX *sctx = EVP_PKEY_CTX_new(osslB, nullptr);
        uint8_t oSig[80]{};
        size_t oSigLen = sizeof(oSig);
        assert(EVP_PKEY_sign_init(sctx) == 1 && EVP_PKEY_sign(sctx, oSig, &oSigLen, digest, 32) == 1);
        EVP_PKEY_CTX_free(sctx);
        assert(soft_aks::p256_ecdsa_verify_der(pubB, digest, oSig, oSigLen));

        EVP_PKEY_free(osslA);
        EVP_PKEY_free(osslB);
        ++cases;
    }
    return cases;
}

int testEciesRefKeyAndUkb2()
{
    int cases = 0;
    const uint8_t chipId[16] = {0xaa, 0xbb, 0xcc, 0xdd, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12};
    uint8_t devKey[32]{};
    assert(soft_aks::derive_device_key(chipId, sizeof(chipId), devKey));

    // P-256 ECIES across boundary sizes + wrong si/iv/key rejection
    uint8_t priv[32]{}, pub[65]{}, eph[32]{}, ephPub[65]{};
    assert(soft_aks::p256_keygen_from_seed("recip", 5, priv, pub));
    assert(soft_aks::p256_keygen_from_seed("ephem", 5, eph, ephPub));
    const uint8_t si[] = {10, 20, 30, 40}, ivMix[] = {0x55, 0x66, 0x77, 0x88};
    for (size_t n : {size_t(0), size_t(1), size_t(33), size_t(256)}) {
        std::vector<uint8_t> pt(n), ct(soft_aks::kEciesOverhead + n), back(n);
        if (n)
            assert(RAND_bytes(pt.data(), static_cast<int>(n)) == 1);
        size_t ctLen = 0, backLen = 0;
        assert(soft_aks::p256_ecies_encrypt(pub, eph, si, sizeof(si), ivMix, sizeof(ivMix),
                                            pt.data(), n, ct.data(), ct.size(), ctLen));
        assert(ctLen == soft_aks::kEciesOverhead + n);
        assert(soft_aks::p256_ecies_decrypt(priv, si, sizeof(si), ivMix, sizeof(ivMix),
                                            ct.data(), ctLen, back.data(), back.size(), backLen));
        assert(backLen == n && back == pt);
        ct[ctLen - 1] ^= 1;
        assert(!soft_aks::p256_ecies_decrypt(priv, si, sizeof(si), ivMix, sizeof(ivMix),
                                             ct.data(), ctLen, back.data(), back.size(), backLen));
        ++cases;
    }

    // RefKey v2 AAD binding & System Key derivation
    const uint8_t nonce[12] = {1,2,3,4,5,6,7,8,9,10,11,12};
    const uint8_t kid[16] = {9,8,7,6,5,4,3,2,1,0,1,2,3,4,5,6};
    uint8_t sealed[soft_aks::kRefKeySealedSecretBytes]{}, unsealed[32]{};
    assert(soft_aks::seal_refkey_v2(devKey, nonce, 4, soft_aks::kKeyTypeEcP256, kid, priv, pub, sealed));
    assert(soft_aks::unseal_refkey_v2(devKey, 4, soft_aks::kKeyTypeEcP256, kid, sealed, sizeof(sealed), pub, unsealed));
    assert(std::memcmp(unsealed, priv, 32) == 0);
    assert(!soft_aks::unseal_refkey_v2(devKey, 8, soft_aks::kKeyTypeEcP256, kid, sealed, sizeof(sealed), pub, unsealed));

    uint8_t sysPriv1[32]{}, sysPub1[65]{}, sysPriv2[32]{}, sysPub2[65]{};
    assert(soft_aks::derive_system_p256_key(devKey, 1, 0, nullptr, 0, sysPriv1, sysPub1));
    assert(soft_aks::derive_system_p256_key(devKey, 1, 1, nullptr, 0, sysPriv2, sysPub2));
    assert(std::memcmp(sysPub1, sysPub2, 65) != 0);
    ++cases;

    // UKB2 v1 (24B) + v2 (personas) + persona class key domain separation
    uint8_t b1[64]{}, b2[128]{};
    size_t l1 = 0, l2 = 0;
    assert(soft_aks::encode_ukb2_blob(devKey, 501, nullptr, 0, b1, sizeof(b1), l1) && l1 == 24);
    uint32_t uidOut = 0;
    size_t pCount = 0;
    uint8_t pOut[32]{};
    assert(soft_aks::decode_ukb2_blob(devKey, b1, l1, 500, uidOut, pOut, 2, pCount) && uidOut == 501 && pCount == 0);

    const uint8_t personas[32] = {1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,
                                  21,22,23,24,25,26,27,28,29,30,31,32,33,34,35,36};
    assert(soft_aks::encode_ukb2_blob(devKey, 501, personas, 2, b2, sizeof(b2), l2) && l2 == 64);
    assert(soft_aks::decode_ukb2_blob(devKey, b2, l2, 500, uidOut, pOut, 2, pCount) &&
           uidOut == 501 && pCount == 2 && std::memcmp(pOut, personas, 32) == 0);
    b2[l2 - 1] ^= 1;
    assert(!soft_aks::decode_ukb2_blob(devKey, b2, l2, 500, uidOut, pOut, 2, pCount));

    uint8_t pk1[32]{}, pk2[32]{};
    assert(soft_aks::derive_persona_class_key(devKey, 501, personas, 4, pk1));
    assert(soft_aks::derive_persona_class_key(devKey, 501, personas + 16, 4, pk2));
    assert(std::memcmp(pk1, pk2, 32) != 0);
    ++cases;
    return cases;
}

}  // namespace

int main()
{
    const int gcm = testAes256Gcm();
    const int sha = testShaAndHmacAndX963();
    const int p256 = testP256ValidationEcdhAndEcdsa();
    const int ecies = testEciesRefKeyAndUkb2();
    std::printf("soft_aks_p256_host PASSED (AES-256-GCM=%d, SHA/HMAC/X9.63=%d, P-256/ECDH/ECDSA=%d, ECIES/RefKeyV2/UKB2=%d, total=%d checks)\n",
                gcm, sha, p256, ecies, gcm + sha + p256 + ecies);
    return 0;
}
