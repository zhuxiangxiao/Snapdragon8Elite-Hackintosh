// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, piano-macos contributors. All rights reserved.
//
// Freestanding Pure-Software Cryptography for AppleKeyStore Stand-In (M3 SoftAKS):
//   - Constant-time utilities, SHA-256, HMAC-SHA-256, ANSI X9.63 SHA-256 KDF
//   - NIST SP 800-38D AES-256-GCM AEAD (constant-time GF(2^128) GHASH + AES-256)
//   - NIST P-256 (secp256r1) CIOS Montgomery field/scalar arithmetic +
//     complete projective addition (Bosma-Lenstra / Renes-Costello-Batina) +
//     constant-time Montgomery ladder scalar multiplication
//   - RFC 6979 deterministic ECDSA sign (canonical low-S ASN.1 DER) & verify
//   - ECDH shared secret (strict on-curve peer key validation)
//   - ECIES encrypt / decrypt (ephemeral P-256 + X9.63 SHA-256 + AES-256-GCM)
//   - RefKey Blob v2 & UKB2/Persona keybag persistence helpers
//
// Zero external dependencies; kernel-safe freestanding C++17 (no STL, no exceptions,
// bounded small stack frames < 1 KiB).

#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#if defined(__clang__) || defined(__GNUC__)
#define SOFT_AKS_NOINLINE __attribute__((noinline))
#else
#define SOFT_AKS_NOINLINE
#endif

namespace soft_aks {

constexpr size_t kSha256Bytes = 32;
constexpr size_t kAes256KeyBytes = 32;
constexpr size_t kAesBlockBytes = 16;
constexpr size_t kGcmNonceBytes = 12;
constexpr size_t kGcmTagBytes = 16;
constexpr size_t kGcmOverhead = kGcmNonceBytes + kGcmTagBytes;  // 28 B

constexpr size_t kP256ScalarBytes = 32;
constexpr size_t kP256CoordBytes = 32;
constexpr size_t kP256PubKeyBytes = 65;     // 0x04 || X(32) || Y(32)
constexpr size_t kP256MaxDerSigBytes = 72; // 30 len 02 <=33 r 02 <=33 s
constexpr size_t kEciesOverhead = kP256PubKeyBytes + kGcmTagBytes;  // 81 B

constexpr int64_t kKeyTypeSym = 1;
constexpr int64_t kKeyTypeEd25519 = 3;
constexpr int64_t kKeyTypeEcP256 = 4;
constexpr int64_t kKeyTypePkaP256 = 5;
constexpr int64_t kKeyTypeEcP384 = 7;
constexpr int64_t kKeyTypePkaP384 = 8;

constexpr size_t kRefKeySecretBytes = 32;
constexpr size_t kRefKeySealedSecretBytes = kRefKeySecretBytes + kGcmOverhead;  // 60 B
constexpr size_t kUuidBytes = 16;
constexpr size_t kUserBlobV1Bytes = 24;
constexpr size_t kMinChipIdBytes = 8;

inline bool is_p256_key_type(int64_t kt)
{
    return kt == kKeyTypeEcP256 || kt == kKeyTypePkaP256;
}

inline void ct_wipe(void *ptr, size_t len)
{
    if (!ptr || len == 0)
        return;
    volatile uint8_t *p = static_cast<volatile uint8_t *>(ptr);
    for (size_t i = 0; i < len; ++i)
        p[i] = 0;
}

inline bool ct_equal(const uint8_t *a, const uint8_t *b, size_t len)
{
    if ((!a || !b) && len != 0)
        return false;
    uint8_t diff = 0;
    for (size_t i = 0; i < len; ++i)
        diff |= static_cast<uint8_t>(a[i] ^ b[i]);
    return diff == 0;
}

inline void ct_cmov_words(uint32_t *dst, const uint32_t *src, size_t count, uint32_t mask)
{
    for (size_t i = 0; i < count; ++i)
        dst[i] = (dst[i] & ~mask) | (src[i] & mask);
}

inline void ct_cswap_words(uint32_t *a, uint32_t *b, size_t count, uint32_t mask)
{
    for (size_t i = 0; i < count; ++i) {
        const uint32_t t = (a[i] ^ b[i]) & mask;
        a[i] ^= t;
        b[i] ^= t;
    }
}

template <size_t N>
struct SecretBuf {
    uint8_t data[N]{};
    ~SecretBuf() { ct_wipe(data, sizeof(data)); }
};

inline uint32_t load_be32(const uint8_t p[4])
{
    return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
}

inline void store_be32(uint8_t out[4], uint32_t v)
{
    out[0] = static_cast<uint8_t>((v >> 24) & 0xffu);
    out[1] = static_cast<uint8_t>((v >> 16) & 0xffu);
    out[2] = static_cast<uint8_t>((v >> 8) & 0xffu);
    out[3] = static_cast<uint8_t>(v & 0xffu);
}

inline void store_be64(uint8_t out[8], uint64_t v)
{
    for (int i = 0; i < 8; ++i)
        out[i] = static_cast<uint8_t>((v >> (56 - 8 * i)) & 0xffu);
}

inline uint32_t load_le32(const uint8_t p[4])
{
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

inline void store_le32(uint8_t out[4], uint32_t v)
{
    out[0] = static_cast<uint8_t>(v & 0xffu);
    out[1] = static_cast<uint8_t>((v >> 8) & 0xffu);
    out[2] = static_cast<uint8_t>((v >> 16) & 0xffu);
    out[3] = static_cast<uint8_t>((v >> 24) & 0xffu);
}

inline void store_le64(uint8_t out[8], uint64_t v)
{
    for (int i = 0; i < 8; ++i)
        out[i] = static_cast<uint8_t>((v >> (8 * i)) & 0xffu);
}

inline uint32_t rotr32(uint32_t x, uint32_t n)
{
    return (x >> n) | (x << (32u - n));
}

// ============================================================================
// SHA-256, HMAC-SHA-256, ANSI X9.63 SHA-256 KDF
// ============================================================================

struct Sha256Ctx {
    uint32_t state[8]{};
    uint64_t totalBits = 0;
    uint8_t buf[64]{};
    size_t bufLen = 0;
    ~Sha256Ctx() { ct_wipe(this, sizeof(*this)); }
};

namespace detail {

constexpr uint32_t kSha256K[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
};

inline SOFT_AKS_NOINLINE void sha256_compress(uint32_t state[8], const uint8_t block[64])
{
    uint32_t w[64];
    for (int i = 0; i < 16; ++i)
        w[i] = load_be32(block + i * 4);
    for (int i = 16; i < 64; ++i) {
        const uint32_t s0 = rotr32(w[i - 15], 7) ^ rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
        const uint32_t s1 = rotr32(w[i - 2], 17) ^ rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = state[0], b = state[1], c = state[2], d = state[3];
    uint32_t e = state[4], f = state[5], g = state[6], h = state[7];
    for (int i = 0; i < 64; ++i) {
        const uint32_t S1 = rotr32(e, 6) ^ rotr32(e, 11) ^ rotr32(e, 25);
        const uint32_t ch = (e & f) ^ ((~e) & g);
        const uint32_t temp1 = h + S1 + ch + kSha256K[i] + w[i];
        const uint32_t S0 = rotr32(a, 2) ^ rotr32(a, 13) ^ rotr32(a, 22);
        const uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        const uint32_t temp2 = S0 + maj;
        h = g; g = f; f = e; e = d + temp1;
        d = c; c = b; b = a; a = temp1 + temp2;
    }
    state[0] += a; state[1] += b; state[2] += c; state[3] += d;
    state[4] += e; state[5] += f; state[6] += g; state[7] += h;
    ct_wipe(w, sizeof(w));
}

}  // namespace detail

inline void sha256_init(Sha256Ctx &ctx)
{
    ctx.state[0] = 0x6a09e667u; ctx.state[1] = 0xbb67ae85u;
    ctx.state[2] = 0x3c6ef372u; ctx.state[3] = 0xa54ff53au;
    ctx.state[4] = 0x510e527fu; ctx.state[5] = 0x9b05688cu;
    ctx.state[6] = 0x1f83d9abu; ctx.state[7] = 0x5be0cd19u;
    ctx.totalBits = 0;
    ctx.bufLen = 0;
}

inline void sha256_update(Sha256Ctx &ctx, const void *data, size_t len)
{
    if (!data || len == 0)
        return;
    const uint8_t *p = static_cast<const uint8_t *>(data);
    ctx.totalBits += static_cast<uint64_t>(len) * 8u;
    if (ctx.bufLen > 0) {
        const size_t need = 64u - ctx.bufLen;
        const size_t take = (len < need) ? len : need;
        memcpy(ctx.buf + ctx.bufLen, p, take);
        ctx.bufLen += take;
        p += take;
        len -= take;
        if (ctx.bufLen == 64u) {
            detail::sha256_compress(ctx.state, ctx.buf);
            ctx.bufLen = 0;
        }
    }
    while (len >= 64u) {
        detail::sha256_compress(ctx.state, p);
        p += 64u;
        len -= 64u;
    }
    if (len > 0) {
        memcpy(ctx.buf, p, len);
        ctx.bufLen = len;
    }
}

inline void sha256_final(Sha256Ctx &ctx, uint8_t out[kSha256Bytes])
{
    ctx.buf[ctx.bufLen++] = 0x80u;
    if (ctx.bufLen > 56u) {
        memset(ctx.buf + ctx.bufLen, 0, 64u - ctx.bufLen);
        detail::sha256_compress(ctx.state, ctx.buf);
        ctx.bufLen = 0;
    }
    memset(ctx.buf + ctx.bufLen, 0, 56u - ctx.bufLen);
    store_be64(ctx.buf + 56, ctx.totalBits);
    detail::sha256_compress(ctx.state, ctx.buf);
    for (int i = 0; i < 8; ++i)
        store_be32(out + i * 4, ctx.state[i]);
    ct_wipe(&ctx, sizeof(ctx));
}

inline void sha256(const void *data, size_t len, uint8_t out[kSha256Bytes])
{
    Sha256Ctx ctx;
    sha256_init(ctx);
    sha256_update(ctx, data, len);
    sha256_final(ctx, out);
}

struct HmacSha256Ctx {
    Sha256Ctx inner;
    uint8_t opad[64]{};
    ~HmacSha256Ctx() { ct_wipe(opad, sizeof(opad)); }
};

inline void hmac_sha256_init(HmacSha256Ctx &ctx, const uint8_t *key, size_t keyLen)
{
    uint8_t k0[64]{};
    if (keyLen > 64u) {
        sha256(key, keyLen, k0);
    } else if (keyLen > 0 && key) {
        memcpy(k0, key, keyLen);
    }
    uint8_t ipad[64];
    for (size_t i = 0; i < 64u; ++i) {
        ipad[i] = static_cast<uint8_t>(k0[i] ^ 0x36u);
        ctx.opad[i] = static_cast<uint8_t>(k0[i] ^ 0x5cu);
    }
    ct_wipe(k0, sizeof(k0));
    sha256_init(ctx.inner);
    sha256_update(ctx.inner, ipad, sizeof(ipad));
    ct_wipe(ipad, sizeof(ipad));
}

inline void hmac_sha256_update(HmacSha256Ctx &ctx, const void *data, size_t len)
{
    sha256_update(ctx.inner, data, len);
}

inline void hmac_sha256_final(HmacSha256Ctx &ctx, uint8_t out[kSha256Bytes])
{
    uint8_t innerHash[kSha256Bytes];
    sha256_final(ctx.inner, innerHash);
    Sha256Ctx outer;
    sha256_init(outer);
    sha256_update(outer, ctx.opad, sizeof(ctx.opad));
    sha256_update(outer, innerHash, sizeof(innerHash));
    sha256_final(outer, out);
    ct_wipe(innerHash, sizeof(innerHash));
    ct_wipe(ctx.opad, sizeof(ctx.opad));
}

inline void hmac_sha256(const uint8_t *key, size_t keyLen, const void *data, size_t dataLen, uint8_t out[kSha256Bytes])
{
    HmacSha256Ctx ctx;
    hmac_sha256_init(ctx, key, keyLen);
    hmac_sha256_update(ctx, data, dataLen);
    hmac_sha256_final(ctx, out);
}

inline void x963_kdf_sha256(const uint8_t *z, size_t zLen,
                            const uint8_t *sharedInfo, size_t sharedInfoLen,
                            uint8_t *out, size_t outLen)
{
    uint32_t ctr = 1;
    size_t pos = 0;
    uint8_t digest[kSha256Bytes];
    while (pos < outLen) {
        uint8_t ctrBe[4];
        store_be32(ctrBe, ctr++);
        Sha256Ctx ctx;
        sha256_init(ctx);
        sha256_update(ctx, z, zLen);
        sha256_update(ctx, ctrBe, sizeof(ctrBe));
        if (sharedInfo && sharedInfoLen > 0)
            sha256_update(ctx, sharedInfo, sharedInfoLen);
        sha256_final(ctx, digest);
        const size_t take = (outLen - pos < kSha256Bytes) ? (outLen - pos) : kSha256Bytes;
        memcpy(out + pos, digest, take);
        pos += take;
    }
    ct_wipe(digest, sizeof(digest));
}

// ============================================================================
// AES-256 & NIST SP 800-38D AES-256-GCM AEAD
// ============================================================================

struct Aes256Key {
    uint32_t rk[60]{};
    ~Aes256Key() { ct_wipe(rk, sizeof(rk)); }
};

namespace detail {

constexpr uint8_t kAesSbox[256] = {
    0x63u,0x7cu,0x77u,0x7bu,0xf2u,0x6bu,0x6fu,0xc5u,0x30u,0x01u,0x67u,0x2bu,0xfeu,0xd7u,0xabu,0x76u,
    0xcau,0x82u,0xc9u,0x7du,0xfau,0x59u,0x47u,0xf0u,0xadu,0xd4u,0xa2u,0xafu,0x9cu,0xa4u,0x72u,0xc0u,
    0xb7u,0xfdu,0x93u,0x26u,0x36u,0x3fu,0xf7u,0xccu,0x34u,0xa5u,0xe5u,0xf1u,0x71u,0xd8u,0x31u,0x15u,
    0x04u,0xc7u,0x23u,0xc3u,0x18u,0x96u,0x05u,0x9au,0x07u,0x12u,0x80u,0xe2u,0xebu,0x27u,0xb2u,0x75u,
    0x09u,0x83u,0x2cu,0x1au,0x1bu,0x6eu,0x5au,0xa0u,0x52u,0x3bu,0xd6u,0xb3u,0x29u,0xe3u,0x2fu,0x84u,
    0x53u,0xd1u,0x00u,0xedu,0x20u,0xfcu,0xb1u,0x5bu,0x6au,0xcbu,0xbeu,0x39u,0x4au,0x4cu,0x58u,0xcfu,
    0xd0u,0xefu,0xaau,0xfbu,0x43u,0x4du,0x33u,0x85u,0x45u,0xf9u,0x02u,0x7fu,0x50u,0x3cu,0x9fu,0xa8u,
    0x51u,0xa3u,0x40u,0x8fu,0x92u,0x9du,0x38u,0xf5u,0xbcu,0xb6u,0xdau,0x21u,0x10u,0xffu,0xf3u,0xd2u,
    0xcdu,0x0cu,0x13u,0xecu,0x5fu,0x97u,0x44u,0x17u,0xc4u,0xa7u,0x7eu,0x3du,0x64u,0x5du,0x19u,0x73u,
    0x60u,0x81u,0x4fu,0xdcu,0x22u,0x2au,0x90u,0x88u,0x46u,0xeeu,0xb8u,0x14u,0xdeu,0x5eu,0x0bu,0xdbu,
    0xe0u,0x32u,0x3au,0x0au,0x49u,0x06u,0x24u,0x5cu,0xc2u,0xd3u,0xacu,0x62u,0x91u,0x95u,0xe4u,0x79u,
    0xe7u,0xc8u,0x37u,0x6du,0x8du,0xd5u,0x4eu,0xa9u,0x6cu,0x56u,0xf4u,0xeau,0x65u,0x7au,0xaeu,0x08u,
    0xbau,0x78u,0x25u,0x2eu,0x1cu,0xa6u,0xb4u,0xc6u,0xe8u,0xddu,0x74u,0x1fu,0x4bu,0xbdu,0x8bu,0x8au,
    0x70u,0x3eu,0xb5u,0x66u,0x48u,0x03u,0xf6u,0x0eu,0x61u,0x35u,0x57u,0xb9u,0x86u,0xc1u,0x1du,0x9eu,
    0xe1u,0xf8u,0x98u,0x11u,0x69u,0xd9u,0x8eu,0x94u,0x9bu,0x1eu,0x87u,0xe9u,0xceu,0x55u,0x28u,0xdfu,
    0x8cu,0xa1u,0x89u,0x0du,0xbfu,0xe6u,0x42u,0x68u,0x41u,0x99u,0x2du,0x0fu,0xb0u,0x54u,0xbbu,0x16u,
};

inline uint32_t sub_word(uint32_t w)
{
    return (static_cast<uint32_t>(kAesSbox[(w >> 24) & 0xffu]) << 24) |
           (static_cast<uint32_t>(kAesSbox[(w >> 16) & 0xffu]) << 16) |
           (static_cast<uint32_t>(kAesSbox[(w >> 8) & 0xffu]) << 8) |
           static_cast<uint32_t>(kAesSbox[w & 0xffu]);
}

inline uint8_t xtime(uint8_t x)
{
    return static_cast<uint8_t>((x << 1) ^ ((x & 0x80u) ? 0x1bu : 0x00u));
}

inline void gf128_mul(uint8_t x[16], const uint8_t y[16])
{
    uint8_t z[16]{};
    uint8_t v[16];
    memcpy(v, y, 16);
    for (int i = 0; i < 128; ++i) {
        const uint8_t bit = static_cast<uint8_t>((x[i >> 3] >> (7 - (i & 7))) & 1u);
        const uint8_t mask = static_cast<uint8_t>(0u - bit);
        for (int j = 0; j < 16; ++j)
            z[j] ^= static_cast<uint8_t>(v[j] & mask);
        const uint8_t lsb = static_cast<uint8_t>(v[15] & 1u);
        for (int j = 15; j > 0; --j)
            v[j] = static_cast<uint8_t>((v[j] >> 1) | ((v[j - 1] & 1u) << 7));
        v[0] = static_cast<uint8_t>(v[0] >> 1);
        v[0] ^= static_cast<uint8_t>(0xe1u & (0u - lsb));
    }
    memcpy(x, z, 16);
    ct_wipe(z, sizeof(z));
    ct_wipe(v, sizeof(v));
}

inline void ghash_update(uint8_t y[16], const uint8_t h[16], const uint8_t *data, size_t len)
{
    while (len >= 16u) {
        for (size_t i = 0; i < 16u; ++i)
            y[i] ^= data[i];
        gf128_mul(y, h);
        data += 16u;
        len -= 16u;
    }
    if (len > 0) {
        for (size_t i = 0; i < len; ++i)
            y[i] ^= data[i];
        gf128_mul(y, h);
    }
}

}  // namespace detail

inline void aes256_init(Aes256Key &ctx, const uint8_t key[kAes256KeyBytes])
{
    static constexpr uint8_t rcon[7] = {0x01u, 0x02u, 0x04u, 0x08u, 0x10u, 0x20u, 0x40u};
    for (int i = 0; i < 8; ++i)
        ctx.rk[i] = load_be32(key + i * 4);
    for (int i = 8; i < 60; ++i) {
        uint32_t temp = ctx.rk[i - 1];
        if ((i & 7) == 0) {
            temp = detail::sub_word((temp << 8) | (temp >> 24)) ^
                   (static_cast<uint32_t>(rcon[(i / 8) - 1]) << 24);
        } else if ((i & 7) == 4) {
            temp = detail::sub_word(temp);
        }
        ctx.rk[i] = ctx.rk[i - 8] ^ temp;
    }
}

inline void aes256_encrypt_block(const Aes256Key &ctx, const uint8_t in[16], uint8_t out[16])
{
    uint8_t s[16];
    for (int i = 0; i < 4; ++i) {
        const uint32_t k = ctx.rk[i];
        s[i * 4 + 0] = static_cast<uint8_t>(in[i * 4 + 0] ^ ((k >> 24) & 0xffu));
        s[i * 4 + 1] = static_cast<uint8_t>(in[i * 4 + 1] ^ ((k >> 16) & 0xffu));
        s[i * 4 + 2] = static_cast<uint8_t>(in[i * 4 + 2] ^ ((k >> 8) & 0xffu));
        s[i * 4 + 3] = static_cast<uint8_t>(in[i * 4 + 3] ^ (k & 0xffu));
    }
    for (int round = 1; round <= 14; ++round) {
        uint8_t t[16];
        for (int i = 0; i < 16; ++i)
            t[i] = detail::kAesSbox[s[i]];
        // ShiftRows (column-major layout)
        uint8_t sr[16] = {
            t[0], t[5], t[10], t[15],
            t[4], t[9], t[14], t[3],
            t[8], t[13], t[2], t[7],
            t[12], t[1], t[6], t[11],
        };
        if (round < 14) {
            for (int c = 0; c < 4; ++c) {
                const uint8_t a0 = sr[c * 4 + 0], a1 = sr[c * 4 + 1];
                const uint8_t a2 = sr[c * 4 + 2], a3 = sr[c * 4 + 3];
                const uint8_t tmp = static_cast<uint8_t>(a0 ^ a1 ^ a2 ^ a3);
                s[c * 4 + 0] = static_cast<uint8_t>(a0 ^ tmp ^ detail::xtime(a0 ^ a1));
                s[c * 4 + 1] = static_cast<uint8_t>(a1 ^ tmp ^ detail::xtime(a1 ^ a2));
                s[c * 4 + 2] = static_cast<uint8_t>(a2 ^ tmp ^ detail::xtime(a2 ^ a3));
                s[c * 4 + 3] = static_cast<uint8_t>(a3 ^ tmp ^ detail::xtime(a3 ^ a0));
            }
        } else {
            memcpy(s, sr, 16);
        }
        for (int c = 0; c < 4; ++c) {
            const uint32_t k = ctx.rk[round * 4 + c];
            s[c * 4 + 0] ^= static_cast<uint8_t>((k >> 24) & 0xffu);
            s[c * 4 + 1] ^= static_cast<uint8_t>((k >> 16) & 0xffu);
            s[c * 4 + 2] ^= static_cast<uint8_t>((k >> 8) & 0xffu);
            s[c * 4 + 3] ^= static_cast<uint8_t>(k & 0xffu);
        }
    }
    memcpy(out, s, 16);
    ct_wipe(s, sizeof(s));
}

namespace detail {

inline void gcm_init_j0(const Aes256Key &aes, const uint8_t h[16],
                        const uint8_t *iv, size_t ivLen, uint8_t j0[16])
{
    memset(j0, 0, 16);
    if (ivLen == 12u) {
        memcpy(j0, iv, 12);
        j0[15] = 1u;
        return;
    }
    ghash_update(j0, h, iv, ivLen);
    uint8_t lenBlk[16]{};
    store_be64(lenBlk + 8, static_cast<uint64_t>(ivLen) * 8u);
    ghash_update(j0, h, lenBlk, 16);
    (void)aes;
}

inline void gcm_gctr(const Aes256Key &aes, const uint8_t icb[16],
                     const uint8_t *in, uint8_t *out, size_t len)
{
    if (len == 0)
        return;
    uint8_t cb[16];
    uint8_t ks[16];
    memcpy(cb, icb, 16);
    size_t pos = 0;
    while (pos < len) {
        aes256_encrypt_block(aes, cb, ks);
        const size_t take = (len - pos < 16u) ? (len - pos) : 16u;
        for (size_t i = 0; i < take; ++i)
            out[pos + i] = static_cast<uint8_t>(in[pos + i] ^ ks[i]);
        pos += take;
        const uint32_t next = load_be32(cb + 12) + 1u;
        store_be32(cb + 12, next);
    }
    ct_wipe(cb, sizeof(cb));
    ct_wipe(ks, sizeof(ks));
}

inline void gcm_compute_tag(const Aes256Key &aes, const uint8_t h[16], const uint8_t j0[16],
                            const uint8_t *aad, size_t aadLen,
                            const uint8_t *ct, size_t ctLen, uint8_t tag[16])
{
    uint8_t s[16]{};
    if (aad && aadLen > 0)
        ghash_update(s, h, aad, aadLen);
    if (ct && ctLen > 0)
        ghash_update(s, h, ct, ctLen);
    uint8_t lenBlk[16];
    store_be64(lenBlk, static_cast<uint64_t>(aadLen) * 8u);
    store_be64(lenBlk + 8, static_cast<uint64_t>(ctLen) * 8u);
    ghash_update(s, h, lenBlk, 16);
    uint8_t e0[16];
    aes256_encrypt_block(aes, j0, e0);
    for (int i = 0; i < 16; ++i)
        tag[i] = static_cast<uint8_t>(s[i] ^ e0[i]);
    ct_wipe(s, sizeof(s));
    ct_wipe(e0, sizeof(e0));
}

}  // namespace detail

inline SOFT_AKS_NOINLINE bool aes256_gcm_seal(const uint8_t key[kAes256KeyBytes],
                            const uint8_t *iv, size_t ivLen,
                            const uint8_t *aad, size_t aadLen,
                            const uint8_t *pt, size_t ptLen,
                            uint8_t *ctOut, uint8_t tagOut[kGcmTagBytes])
{
    if (!key || !iv || ivLen == 0 || (ptLen > 0 && (!pt || !ctOut)))
        return false;
    Aes256Key aes;
    aes256_init(aes, key);
    uint8_t zero[16]{}, h[16]{}, j0[16]{}, icb[16]{};
    aes256_encrypt_block(aes, zero, h);
    detail::gcm_init_j0(aes, h, iv, ivLen, j0);
    memcpy(icb, j0, 16);
    store_be32(icb + 12, load_be32(j0 + 12) + 1u);
    detail::gcm_gctr(aes, icb, pt, ctOut, ptLen);
    detail::gcm_compute_tag(aes, h, j0, aad, aadLen, ctOut, ptLen, tagOut);
    ct_wipe(h, sizeof(h));
    ct_wipe(j0, sizeof(j0));
    ct_wipe(icb, sizeof(icb));
    return true;
}

inline SOFT_AKS_NOINLINE bool aes256_gcm_open(const uint8_t key[kAes256KeyBytes],
                            const uint8_t *iv, size_t ivLen,
                            const uint8_t *aad, size_t aadLen,
                            const uint8_t *ct, size_t ctLen,
                            const uint8_t tag[kGcmTagBytes], uint8_t *ptOut)
{
    if (!key || !iv || ivLen == 0 || !tag || (ctLen > 0 && (!ct || !ptOut)))
        return false;
    Aes256Key aes;
    aes256_init(aes, key);
    uint8_t zero[16]{}, h[16]{}, j0[16]{}, expectedTag[16]{};
    aes256_encrypt_block(aes, zero, h);
    detail::gcm_init_j0(aes, h, iv, ivLen, j0);
    detail::gcm_compute_tag(aes, h, j0, aad, aadLen, ct, ctLen, expectedTag);
    const bool ok = ct_equal(expectedTag, tag, kGcmTagBytes);
    if (ok && ctLen > 0) {
        uint8_t icb[16];
        memcpy(icb, j0, 16);
        store_be32(icb + 12, load_be32(j0 + 12) + 1u);
        detail::gcm_gctr(aes, icb, ct, ptOut, ctLen);
        ct_wipe(icb, sizeof(icb));
    } else if (ptOut && ctLen > 0) {
        ct_wipe(ptOut, ctLen);
    }
    ct_wipe(h, sizeof(h));
    ct_wipe(j0, sizeof(j0));
    ct_wipe(expectedTag, sizeof(expectedTag));
    return ok;
}

// ============================================================================
// NIST P-256 (secp256r1) Arithmetic, ECDH, RFC 6979 ECDSA, and ECIES
// ============================================================================

struct Fe256 {
    uint32_t v[8]{};  // Little-endian 32-bit limbs
};

struct Proj256 {
    Fe256 x, y, z;
};

namespace detail {

constexpr Fe256 kP256P = {{0xffffffffu, 0xffffffffu, 0xffffffffu, 0x00000000u,
                           0x00000000u, 0x00000000u, 0x00000001u, 0xffffffffu}};
constexpr Fe256 kP256N = {{0xfc632551u, 0xf3b9cac2u, 0xa7179e84u, 0xbce6faadu,
                           0xffffffffu, 0xffffffffu, 0x00000000u, 0xffffffffu}};
constexpr Fe256 kP256HalfN = {{0x7e3192a8u, 0x79dce561u, 0xd38bcf42u, 0xde737d56u,
                               0xffffffffu, 0x7fffffffu, 0x80000000u, 0x7fffffffu}};
constexpr Fe256 kP256B = {{0x27d2604bu, 0x3bce3c3eu, 0xcc53b0f6u, 0x651d06b0u,
                           0x769886bcu, 0xb3ebbd55u, 0xaa3a93e7u, 0x5ac635d8u}};
constexpr Fe256 kP256B3 = {{0x777720e2u, 0xb36ab4bau, 0x64fb12e2u, 0x2f571411u,
                            0x63c99435u, 0x1bc33800u, 0xfeafbbb6u, 0x1052a18au}};
constexpr Fe256 kP256Gx = {{0xd898c296u, 0xf4a13945u, 0x2deb33a0u, 0x77037d81u,
                            0x63a440f2u, 0xf8bce6e5u, 0xe12c4247u, 0x6b17d1f2u}};
constexpr Fe256 kP256Gy = {{0x37bf51f5u, 0xcbb64068u, 0x6b315eceu, 0x2bce3357u,
                            0x7c0f9e16u, 0x8ee7eb4au, 0xfe1a7f9bu, 0x4fe342e2u}};
constexpr Fe256 kP256R2P = {{0x00000003u, 0x00000000u, 0xffffffffu, 0xfffffffbu,
                             0xfffffffeu, 0xffffffffu, 0xfffffffdu, 0x00000004u}};
constexpr Fe256 kP256R2N = {{0xbe79eea2u, 0x83244c95u, 0x49bd6fa6u, 0x4699799cu,
                             0x2b6bec59u, 0x2845b239u, 0xf3d95620u, 0x66e12d94u}};
constexpr Fe256 kP256One = {{1u, 0u, 0u, 0u, 0u, 0u, 0u, 0u}};
constexpr uint32_t kP256P0Inv = 0x00000001u;
constexpr uint32_t kP256N0Inv = 0xee00bc4fu;

inline void fe_from_be(Fe256 &out, const uint8_t in[32])
{
    for (int i = 0; i < 8; ++i)
        out.v[7 - i] = load_be32(in + i * 4);
}

inline void fe_to_be(const Fe256 &in, uint8_t out[32])
{
    for (int i = 0; i < 8; ++i)
        store_be32(out + i * 4, in.v[7 - i]);
}

inline uint32_t fe_is_zero(const Fe256 &a)
{
    uint32_t acc = 0;
    for (int i = 0; i < 8; ++i)
        acc |= a.v[i];
    return acc == 0 ? 1u : 0u;
}

inline uint32_t fe_gte(const Fe256 &a, const Fe256 &b)
{
    uint64_t borrow = 0;
    for (int i = 0; i < 8; ++i) {
        const uint64_t diff = static_cast<uint64_t>(a.v[i]) - static_cast<uint64_t>(b.v[i]) - borrow;
        borrow = (diff >> 63) & 1u;
    }
    return static_cast<uint32_t>(1u - borrow);
}

inline void fe_add_mod(Fe256 &r, const Fe256 &a, const Fe256 &b, const Fe256 &mod)
{
    uint64_t carry = 0;
    uint32_t sum[8];
    for (int i = 0; i < 8; ++i) {
        const uint64_t s = static_cast<uint64_t>(a.v[i]) + static_cast<uint64_t>(b.v[i]) + carry;
        sum[i] = static_cast<uint32_t>(s);
        carry = s >> 32;
    }
    uint64_t borrow = 0;
    uint32_t sub[8];
    for (int i = 0; i < 8; ++i) {
        const uint64_t d = static_cast<uint64_t>(sum[i]) - static_cast<uint64_t>(mod.v[i]) - borrow;
        sub[i] = static_cast<uint32_t>(d);
        borrow = (d >> 63) & 1u;
    }
    const uint32_t useSub = static_cast<uint32_t>(0u - (static_cast<uint32_t>(carry) | static_cast<uint32_t>(1u - borrow)));
    for (int i = 0; i < 8; ++i)
        r.v[i] = (sub[i] & useSub) | (sum[i] & ~useSub);
}

inline void fe_sub_mod(Fe256 &r, const Fe256 &a, const Fe256 &b, const Fe256 &mod)
{
    uint64_t borrow = 0;
    uint32_t diff[8];
    for (int i = 0; i < 8; ++i) {
        const uint64_t d = static_cast<uint64_t>(a.v[i]) - static_cast<uint64_t>(b.v[i]) - borrow;
        diff[i] = static_cast<uint32_t>(d);
        borrow = (d >> 63) & 1u;
    }
    const uint32_t needAdd = static_cast<uint32_t>(0u - static_cast<uint32_t>(borrow));
    uint64_t carry = 0;
    for (int i = 0; i < 8; ++i) {
        const uint64_t s = static_cast<uint64_t>(diff[i]) + static_cast<uint64_t>(mod.v[i] & needAdd) + carry;
        r.v[i] = static_cast<uint32_t>(s);
        carry = s >> 32;
    }
}

inline void fe_reduce_once(Fe256 &a, const Fe256 &mod)
{
    const uint32_t ge = fe_gte(a, mod);
    const uint32_t mask = static_cast<uint32_t>(0u - ge);
    uint64_t borrow = 0;
    for (int i = 0; i < 8; ++i) {
        const uint64_t d = static_cast<uint64_t>(a.v[i]) - static_cast<uint64_t>(mod.v[i] & mask) - borrow;
        a.v[i] = static_cast<uint32_t>(d);
        borrow = (d >> 63) & 1u;
    }
}

// Constant-time CIOS Montgomery multiplication: r = a * b * R^-1 mod mod, R = 2^256
inline SOFT_AKS_NOINLINE void mont_mul(Fe256 &r, const Fe256 &a, const Fe256 &b, const Fe256 &mod, uint32_t mod0inv)
{
    uint32_t t[10]{};
    for (int i = 0; i < 8; ++i) {
        uint64_t carry = 0;
        const uint64_t ai = a.v[i];
        for (int j = 0; j < 8; ++j) {
            const uint64_t s = static_cast<uint64_t>(t[j]) + ai * b.v[j] + carry;
            t[j] = static_cast<uint32_t>(s);
            carry = s >> 32;
        }
        const uint64_t sTop = static_cast<uint64_t>(t[8]) + carry;
        t[8] = static_cast<uint32_t>(sTop);
        t[9] = static_cast<uint32_t>(sTop >> 32);

        const uint32_t m = t[0] * mod0inv;
        uint64_t mCarry = (static_cast<uint64_t>(t[0]) + static_cast<uint64_t>(m) * mod.v[0]) >> 32;
        for (int j = 1; j < 8; ++j) {
            const uint64_t s = static_cast<uint64_t>(t[j]) + static_cast<uint64_t>(m) * mod.v[j] + mCarry;
            t[j - 1] = static_cast<uint32_t>(s);
            mCarry = s >> 32;
        }
        const uint64_t s8 = static_cast<uint64_t>(t[8]) + mCarry;
        t[7] = static_cast<uint32_t>(s8);
        t[8] = t[9] + static_cast<uint32_t>(s8 >> 32);
        t[9] = 0;
    }
    uint64_t borrow = 0;
    uint32_t sub[8];
    for (int i = 0; i < 8; ++i) {
        const uint64_t d = static_cast<uint64_t>(t[i]) - static_cast<uint64_t>(mod.v[i]) - borrow;
        sub[i] = static_cast<uint32_t>(d);
        borrow = (d >> 63) & 1u;
    }
    const uint64_t top = static_cast<uint64_t>(t[8]) - borrow;
    const uint32_t useSub = static_cast<uint32_t>(0u - static_cast<uint32_t>(((top >> 63) & 1u) ^ 1u));
    for (int i = 0; i < 8; ++i)
        r.v[i] = (sub[i] & useSub) | (t[i] & ~useSub);
    ct_wipe(t, sizeof(t));
    ct_wipe(sub, sizeof(sub));
}

// Constant-time modular exponentiation in Montgomery domain: out = base_mont^exp_fe mod mod
inline SOFT_AKS_NOINLINE void mont_pow(Fe256 &out, const Fe256 &baseMont, const Fe256 &expFe,
                     const Fe256 &r2, const Fe256 &mod, uint32_t mod0inv)
{
    Fe256 acc, tmp;
    mont_mul(acc, kP256One, r2, mod, mod0inv);
    for (int bit = 255; bit >= 0; --bit) {
        mont_mul(acc, acc, acc, mod, mod0inv);
        mont_mul(tmp, acc, baseMont, mod, mod0inv);
        const uint32_t b = (expFe.v[bit >> 5] >> (bit & 31)) & 1u;
        ct_cmov_words(acc.v, tmp.v, 8, static_cast<uint32_t>(0u - b));
    }
    out = acc;
    ct_wipe(&acc, sizeof(acc));
    ct_wipe(&tmp, sizeof(tmp));
}

inline void fp_to_mont(Fe256 &r, const Fe256 &a) { mont_mul(r, a, kP256R2P, kP256P, kP256P0Inv); }
inline void fp_from_mont(Fe256 &r, const Fe256 &a) { mont_mul(r, a, kP256One, kP256P, kP256P0Inv); }
inline void fp_mul(Fe256 &r, const Fe256 &a, const Fe256 &b) { mont_mul(r, a, b, kP256P, kP256P0Inv); }
inline void fp_add(Fe256 &r, const Fe256 &a, const Fe256 &b) { fe_add_mod(r, a, b, kP256P); }
inline void fp_sub(Fe256 &r, const Fe256 &a, const Fe256 &b) { fe_sub_mod(r, a, b, kP256P); }

inline void fp_inv_mont(Fe256 &out, const Fe256 &aMont)
{
    Fe256 expPMinus2 = kP256P;
    expPMinus2.v[0] = 0xfffffffdu;
    mont_pow(out, aMont, expPMinus2, kP256R2P, kP256P, kP256P0Inv);
}

inline void fn_to_mont(Fe256 &r, const Fe256 &a) { mont_mul(r, a, kP256R2N, kP256N, kP256N0Inv); }
inline void fn_from_mont(Fe256 &r, const Fe256 &a) { mont_mul(r, a, kP256One, kP256N, kP256N0Inv); }
inline void fn_mul(Fe256 &r, const Fe256 &a, const Fe256 &b) { mont_mul(r, a, b, kP256N, kP256N0Inv); }

inline void fn_inv_mont(Fe256 &out, const Fe256 &aMont)
{
    Fe256 expNMinus2 = kP256N;
    expNMinus2.v[0] = 0xfc63254fu;
    mont_pow(out, aMont, expNMinus2, kP256R2N, kP256N, kP256N0Inv);
}

// Bosma-Lenstra / Renes-Costello-Batina complete projective addition on a = -3 (Montgomery domain).
inline SOFT_AKS_NOINLINE void proj_add_mont(Proj256 &out, const Proj256 &P, const Proj256 &Q, const Fe256 &b3Mont)
{
    Fe256 xx, yy, zz, xy, yz, xz, t0, t1, t2, t3, t4;
    fp_mul(xx, P.x, Q.x);
    fp_mul(yy, P.y, Q.y);
    fp_mul(zz, P.z, Q.z);

    fp_add(t0, P.x, P.y);
    fp_add(t1, Q.x, Q.y);
    fp_mul(xy, t0, t1);
    fp_add(t2, xx, yy);
    fp_sub(xy, xy, t2);

    fp_add(t0, P.y, P.z);
    fp_add(t1, Q.y, Q.z);
    fp_mul(yz, t0, t1);
    fp_add(t2, yy, zz);
    fp_sub(yz, yz, t2);

    fp_add(t0, P.x, P.z);
    fp_add(t1, Q.x, Q.z);
    fp_mul(xz, t0, t1);
    fp_add(t2, xx, zz);
    fp_sub(xz, xz, t2);

    // t0 = 3 * xz - b3 * zz; w1 = yy + t0 (t1), w2 = yy - t0 (t2)
    fp_add(t3, xz, xz);
    fp_add(t3, t3, xz);
    fp_mul(t4, b3Mont, zz);
    fp_sub(t0, t3, t4);
    fp_add(t1, yy, t0);
    fp_sub(t2, yy, t0);

    // t3 = 3 * zz; v = 3 * xx - 3 * zz (t4); u = b3 * xz - 3*(xx + 3*zz) (t0)
    fp_add(t3, zz, zz);
    fp_add(t3, t3, zz);
    fp_add(t0, xx, xx);
    fp_add(t0, t0, xx);
    fp_sub(t4, t0, t3);  // v = 3*xx - 3*zz

    fp_add(t0, xx, t3);
    fp_add(t3, t0, t0);
    fp_add(t3, t3, t0);  // 3*(xx + 3*zz)
    fp_mul(t0, b3Mont, xz);
    fp_sub(t0, t0, t3);  // u

    // X3 = xy*w1 - yz*u, Y3 = w1*w2 + v*u, Z3 = yz*w2 + xy*v
    fp_mul(xx, xy, t1);
    fp_mul(yy, yz, t0);
    fp_sub(out.x, xx, yy);

    fp_mul(xx, t1, t2);
    fp_mul(yy, t4, t0);
    fp_add(out.y, xx, yy);

    fp_mul(xx, yz, t2);
    fp_mul(yy, xy, t4);
    fp_add(out.z, xx, yy);
}

inline void proj_cswap(Proj256 &a, Proj256 &b, uint32_t mask)
{
    ct_cswap_words(a.x.v, b.x.v, 8, mask);
    ct_cswap_words(a.y.v, b.y.v, 8, mask);
    ct_cswap_words(a.z.v, b.z.v, 8, mask);
}

// Constant-time Montgomery ladder in Montgomery field domain
inline SOFT_AKS_NOINLINE void proj_scalarmul_mont(Proj256 &out, const Fe256 &scalar, const Proj256 &baseMont, const Fe256 &b3Mont)
{
    Proj256 R0, R1, tmp;
    memset(&R0.x, 0, sizeof(Fe256));
    fp_to_mont(R0.y, kP256One);
    memset(&R0.z, 0, sizeof(Fe256));
    R1 = baseMont;
    for (int bit = 255; bit >= 0; --bit) {
        const uint32_t b = (scalar.v[bit >> 5] >> (bit & 31)) & 1u;
        const uint32_t mask = static_cast<uint32_t>(0u - b);
        proj_cswap(R0, R1, mask);
        proj_add_mont(tmp, R0, R1, b3Mont);
        R1 = tmp;
        proj_add_mont(tmp, R0, R0, b3Mont);
        R0 = tmp;
        proj_cswap(R0, R1, mask);
    }
    out = R0;
    ct_wipe(&R0, sizeof(R0));
    ct_wipe(&R1, sizeof(R1));
    ct_wipe(&tmp, sizeof(tmp));
}

inline bool proj_to_affine_bytes(const Proj256 &ptMont, uint8_t xOut[32], uint8_t yOut[32])
{
    if (fe_is_zero(ptMont.z))
        return false;
    Fe256 zInv, xMont, yMont, x, y;
    fp_inv_mont(zInv, ptMont.z);
    fp_mul(xMont, ptMont.x, zInv);
    fp_mul(yMont, ptMont.y, zInv);
    fp_from_mont(x, xMont);
    fp_from_mont(y, yMont);
    if (xOut) fe_to_be(x, xOut);
    if (yOut) fe_to_be(y, yOut);
    ct_wipe(&zInv, sizeof(zInv));
    ct_wipe(&xMont, sizeof(xMont));
    ct_wipe(&yMont, sizeof(yMont));
    ct_wipe(&x, sizeof(x));
    ct_wipe(&y, sizeof(y));
    return true;
}

inline void rfc6979_drbg_gen(const uint8_t priv32[32], const Fe256 &zModN,
                             const uint8_t *msgHash32, Fe256 &kOut,
                             bool (*trySign)(const Fe256 &k, const Fe256 &d, const Fe256 &z,
                                             const void *ctx, uint8_t r[32], uint8_t s[32]),
                             const void *ctx, uint8_t rOut[32], uint8_t sOut[32], bool &okOut)
{
    okOut = false;
    uint8_t zBytes[32];
    fe_to_be(zModN, zBytes);
    uint8_t V[32], K[32];
    memset(V, 0x01u, 32);
    memset(K, 0x00u, 32);

    auto rekey = [&](uint8_t tag, bool includeExtra) {
        HmacSha256Ctx hm;
        hmac_sha256_init(hm, K, 32);
        hmac_sha256_update(hm, V, 32);
        hmac_sha256_update(hm, &tag, 1);
        if (includeExtra) {
            hmac_sha256_update(hm, priv32, 32);
            hmac_sha256_update(hm, zBytes, 32);
        }
        hmac_sha256_final(hm, K);
        hmac_sha256(K, 32, V, 32, V);
    };
    rekey(0x00u, true);
    rekey(0x01u, true);

    Fe256 dFe;
    fe_from_be(dFe, priv32);
    for (int attempt = 0; attempt < 64; ++attempt) {
        hmac_sha256(K, 32, V, 32, V);
        fe_from_be(kOut, V);
        if (!fe_is_zero(kOut) && fe_gte(kOut, kP256N) == 0u) {
            if (trySign(kOut, dFe, zModN, ctx, rOut, sOut)) {
                okOut = true;
                break;
            }
        }
        rekey(0x00u, false);
    }
    (void)msgHash32;
    ct_wipe(zBytes, sizeof(zBytes));
    ct_wipe(V, sizeof(V));
    ct_wipe(K, sizeof(K));
    ct_wipe(&dFe, sizeof(dFe));
}

inline bool p256_try_sign_k(const Fe256 &k, const Fe256 &d, const Fe256 &z,
                            const void *, uint8_t rOut[32], uint8_t sOut[32])
{
    Fe256 b3Mont, gxMont, gyMont;
    fp_to_mont(b3Mont, kP256B3);
    fp_to_mont(gxMont, kP256Gx);
    fp_to_mont(gyMont, kP256Gy);
    Proj256 G;
    G.x = gxMont;
    G.y = gyMont;
    fp_to_mont(G.z, kP256One);

    Proj256 R;
    proj_scalarmul_mont(R, k, G, b3Mont);
    uint8_t rx[32];
    if (!proj_to_affine_bytes(R, rx, nullptr))
        return false;

    Fe256 rFe;
    fe_from_be(rFe, rx);
    fe_reduce_once(rFe, kP256N);
    if (fe_is_zero(rFe))
        return false;

    Fe256 kMont, kInvMont, rMont, dMont, zMont, prod, sMont, sFe;
    fn_to_mont(kMont, k);
    fn_inv_mont(kInvMont, kMont);
    fn_to_mont(rMont, rFe);
    fn_to_mont(dMont, d);
    fn_to_mont(zMont, z);
    fn_mul(prod, rMont, dMont);
    fe_add_mod(prod, zMont, prod, kP256N);
    fn_mul(sMont, kInvMont, prod);
    fn_from_mont(sFe, sMont);
    if (fe_is_zero(sFe))
        return false;

    // Canonical low-S normalization: if s > n/2, replace s with n - s
    if (fe_gte(kP256HalfN, sFe) == 0u)
        fe_sub_mod(sFe, kP256N, sFe, kP256N);

    fe_to_be(rFe, rOut);
    fe_to_be(sFe, sOut);
    ct_wipe(rx, sizeof(rx));
    ct_wipe(&kMont, sizeof(kMont));
    ct_wipe(&kInvMont, sizeof(kInvMont));
    ct_wipe(&dMont, sizeof(dMont));
    ct_wipe(&prod, sizeof(prod));
    ct_wipe(&sMont, sizeof(sMont));
    ct_wipe(&sFe, sizeof(sFe));
    return true;
}

}  // namespace detail

inline bool p256_scalar_is_valid(const uint8_t scalar32[kP256ScalarBytes])
{
    if (!scalar32)
        return false;
    Fe256 d;
    detail::fe_from_be(d, scalar32);
    const bool ok = (detail::fe_is_zero(d) == 0u) && (detail::fe_gte(d, detail::kP256N) == 0u);
    ct_wipe(&d, sizeof(d));
    return ok;
}

inline bool p256_pubkey_validate(const uint8_t pub65[kP256PubKeyBytes])
{
    if (!pub65 || pub65[0] != 0x04u)
        return false;
    Fe256 x, y;
    detail::fe_from_be(x, pub65 + 1);
    detail::fe_from_be(y, pub65 + 33);
    if (detail::fe_gte(x, detail::kP256P) != 0u || detail::fe_gte(y, detail::kP256P) != 0u)
        return false;
    Fe256 xM, yM, bM, lhs, rhs, t;
    detail::fp_to_mont(xM, x);
    detail::fp_to_mont(yM, y);
    detail::fp_to_mont(bM, detail::kP256B);
    detail::fp_mul(lhs, yM, yM);
    detail::fp_mul(rhs, xM, xM);
    detail::fp_mul(rhs, rhs, xM);
    detail::fp_add(t, xM, xM);
    detail::fp_add(t, t, xM);
    detail::fp_sub(rhs, rhs, t);
    detail::fp_add(rhs, rhs, bM);
    for (int i = 0; i < 8; ++i) {
        if (lhs.v[i] != rhs.v[i])
            return false;
    }
    return true;
}

inline bool p256_derive_pubkey(const uint8_t priv32[kP256ScalarBytes], uint8_t pub65[kP256PubKeyBytes])
{
    if (!p256_scalar_is_valid(priv32) || !pub65)
        return false;
    Fe256 d, b3Mont;
    detail::fe_from_be(d, priv32);
    detail::fp_to_mont(b3Mont, detail::kP256B3);
    Proj256 G, Q;
    detail::fp_to_mont(G.x, detail::kP256Gx);
    detail::fp_to_mont(G.y, detail::kP256Gy);
    detail::fp_to_mont(G.z, detail::kP256One);
    detail::proj_scalarmul_mont(Q, d, G, b3Mont);
    ct_wipe(&d, sizeof(d));
    pub65[0] = 0x04u;
    const bool ok = detail::proj_to_affine_bytes(Q, pub65 + 1, pub65 + 33);
    if (!ok)
        ct_wipe(pub65, kP256PubKeyBytes);
    return ok;
}

// Deterministically derive a valid P-256 keypair from arbitrary secret seed material
// using domain-separated counter hashing (PKCS#11 / FIPS 186-4 extra random bits style).
inline bool p256_keygen_from_seed(const void *seed, size_t seedLen,
                                  uint8_t priv32[kP256ScalarBytes],
                                  uint8_t pub65[kP256PubKeyBytes])
{
    if (!seed || seedLen == 0 || !priv32 || !pub65)
        return false;
    static constexpr char kDomain[] = "SoftAKS P256 KeyGen v1";
    for (uint32_t ctr = 0; ctr < 64; ++ctr) {
        uint8_t ctrBe[4];
        store_be32(ctrBe, ctr);
        Sha256Ctx ctx;
        sha256_init(ctx);
        sha256_update(ctx, kDomain, sizeof(kDomain) - 1);
        sha256_update(ctx, ctrBe, sizeof(ctrBe));
        sha256_update(ctx, seed, seedLen);
        sha256_final(ctx, priv32);
        if (p256_scalar_is_valid(priv32) && p256_derive_pubkey(priv32, pub65))
            return true;
    }
    ct_wipe(priv32, kP256ScalarBytes);
    return false;
}

inline bool p256_ecdh(const uint8_t priv32[kP256ScalarBytes],
                      const uint8_t peerPub65[kP256PubKeyBytes],
                      uint8_t sharedOut32[kP256CoordBytes])
{
    if (!sharedOut32 || !p256_scalar_is_valid(priv32) || !p256_pubkey_validate(peerPub65))
        return false;
    Fe256 d, px, py, b3Mont;
    detail::fe_from_be(d, priv32);
    detail::fe_from_be(px, peerPub65 + 1);
    detail::fe_from_be(py, peerPub65 + 33);
    detail::fp_to_mont(b3Mont, detail::kP256B3);
    Proj256 P, R;
    detail::fp_to_mont(P.x, px);
    detail::fp_to_mont(P.y, py);
    detail::fp_to_mont(P.z, detail::kP256One);
    detail::proj_scalarmul_mont(R, d, P, b3Mont);
    ct_wipe(&d, sizeof(d));
    const bool ok = detail::proj_to_affine_bytes(R, sharedOut32, nullptr);
    ct_wipe(&R, sizeof(R));
    if (!ok)
        ct_wipe(sharedOut32, kP256CoordBytes);
    return ok;
}

inline SOFT_AKS_NOINLINE bool p256_ecdsa_sign_raw(const uint8_t priv32[kP256ScalarBytes],
                                const uint8_t msgHash32[32],
                                uint8_t rOut[32], uint8_t sOut[32])
{
    if (!msgHash32 || !rOut || !sOut || !p256_scalar_is_valid(priv32))
        return false;
    Fe256 z, kOut;
    detail::fe_from_be(z, msgHash32);
    detail::fe_reduce_once(z, detail::kP256N);
    bool ok = false;
    detail::rfc6979_drbg_gen(priv32, z, msgHash32, kOut, detail::p256_try_sign_k, nullptr, rOut, sOut, ok);
    ct_wipe(&kOut, sizeof(kOut));
    return ok;
}

inline bool p256_ecdsa_encode_der(const uint8_t r[32], const uint8_t s[32],
                                  uint8_t derOut[kP256MaxDerSigBytes], size_t &derLenOut)
{
    if (!r || !s || !derOut)
        return false;
    auto encInt = [](const uint8_t in[32], uint8_t *dst, size_t &lenOut) {
        size_t i = 0;
        while (i < 31 && in[i] == 0u)
            ++i;
        const bool pad = (in[i] & 0x80u) != 0u;
        const size_t bodyLen = (32u - i) + (pad ? 1u : 0u);
        dst[0] = 0x02u;
        dst[1] = static_cast<uint8_t>(bodyLen);
        size_t p = 2;
        if (pad)
            dst[p++] = 0x00u;
        memcpy(dst + p, in + i, 32u - i);
        lenOut = 2u + bodyLen;
    };
    uint8_t tmp[kP256MaxDerSigBytes];
    size_t rLen = 0, sLen = 0;
    encInt(r, tmp + 2, rLen);
    encInt(s, tmp + 2 + rLen, sLen);
    tmp[0] = 0x30u;
    tmp[1] = static_cast<uint8_t>(rLen + sLen);
    derLenOut = 2u + rLen + sLen;
    memcpy(derOut, tmp, derLenOut);
    return true;
}

inline bool p256_ecdsa_decode_der(const uint8_t *der, size_t derLen,
                                  uint8_t rOut[32], uint8_t sOut[32])
{
    if (!der || derLen < 8 || derLen > kP256MaxDerSigBytes || !rOut || !sOut)
        return false;
    if (der[0] != 0x30u || static_cast<size_t>(der[1]) + 2u != derLen)
        return false;
    size_t pos = 2;
    auto decInt = [&](uint8_t out[32]) -> bool {
        if (pos + 2u > derLen || der[pos] != 0x02u)
            return false;
        const size_t len = der[pos + 1];
        pos += 2u;
        if (len == 0 || len > 33u || pos + len > derLen)
            return false;
        if ((der[pos] & 0x80u) != 0u)
            return false;  // negative ASN.1 integer rejected
        if (len > 1 && der[pos] == 0x00u && (der[pos + 1] & 0x80u) == 0u)
            return false;  // non-minimal leading zero
        size_t start = 0;
        if (len == 33u) {
            if (der[pos] != 0x00u)
                return false;
            start = 1u;
        }
        memset(out, 0, 32);
        memcpy(out + (32u - (len - start)), der + pos + start, len - start);
        pos += len;
        return true;
    };
    if (!decInt(rOut) || !decInt(sOut) || pos != derLen)
        return false;
    return p256_scalar_is_valid(rOut) && p256_scalar_is_valid(sOut);
}

inline bool p256_ecdsa_sign_der(const uint8_t priv32[kP256ScalarBytes],
                                const uint8_t msgHash32[32],
                                uint8_t derOut[kP256MaxDerSigBytes], size_t &derLenOut)
{
    uint8_t r[32], s[32];
    const bool ok = p256_ecdsa_sign_raw(priv32, msgHash32, r, s) &&
                    p256_ecdsa_encode_der(r, s, derOut, derLenOut);
    ct_wipe(r, sizeof(r));
    ct_wipe(s, sizeof(s));
    return ok;
}

inline SOFT_AKS_NOINLINE bool p256_ecdsa_verify_raw(const uint8_t pub65[kP256PubKeyBytes],
                                  const uint8_t msgHash32[32],
                                  const uint8_t r[32], const uint8_t s[32])
{
    if (!msgHash32 || !p256_pubkey_validate(pub65) || !p256_scalar_is_valid(r) || !p256_scalar_is_valid(s))
        return false;
    Fe256 rFe, wMont, t1, t2, u1, u2;
    detail::fe_from_be(rFe, r);
    detail::fe_from_be(t1, s);
    detail::fn_to_mont(t2, t1);
    detail::fn_inv_mont(wMont, t2);

    detail::fe_from_be(t1, msgHash32);
    detail::fe_reduce_once(t1, detail::kP256N);
    detail::fn_to_mont(t2, t1);
    detail::fn_mul(t1, t2, wMont);
    detail::fn_from_mont(u1, t1);

    detail::fn_to_mont(t2, rFe);
    detail::fn_mul(t1, t2, wMont);
    detail::fn_from_mont(u2, t1);

    detail::fp_to_mont(t1, detail::kP256B3);  // b3Mont
    Proj256 base, acc1, acc2;
    detail::fp_to_mont(base.x, detail::kP256Gx);
    detail::fp_to_mont(base.y, detail::kP256Gy);
    detail::fp_to_mont(base.z, detail::kP256One);
    detail::proj_scalarmul_mont(acc1, u1, base, t1);

    detail::fe_from_be(t2, pub65 + 1);
    detail::fp_to_mont(base.x, t2);
    detail::fe_from_be(t2, pub65 + 33);
    detail::fp_to_mont(base.y, t2);
    detail::fp_to_mont(base.z, detail::kP256One);
    detail::proj_scalarmul_mont(acc2, u2, base, t1);
    detail::proj_add_mont(base, acc1, acc2, t1);

    uint8_t rx[32];
    if (!detail::proj_to_affine_bytes(base, rx, nullptr))
        return false;
    detail::fe_from_be(t1, rx);
    detail::fe_reduce_once(t1, detail::kP256N);
    for (int i = 0; i < 8; ++i) {
        if (t1.v[i] != rFe.v[i])
            return false;
    }
    return true;
}

inline bool p256_ecdsa_verify_der(const uint8_t pub65[kP256PubKeyBytes],
                                  const uint8_t msgHash32[32],
                                  const uint8_t *der, size_t derLen)
{
    uint8_t r[32], s[32];
    const bool ok = p256_ecdsa_decode_der(der, derLen, r, s) &&
                    p256_ecdsa_verify_raw(pub65, msgHash32, r, s);
    ct_wipe(r, sizeof(r));
    ct_wipe(s, sizeof(s));
    return ok;
}

// ECIES-P256-X9.63-SHA256-AES256-GCM:
// Ciphertext envelope: R_eph[65] || ct[ptLen] || tag[16]
// KDF: X9.63-SHA256(ECDH_X, sharedInfo) -> 32B AES-256 key || 12B GCM IV (XORed with optional ecdhIv)
// AAD: R_eph[65] (binds ephemeral public key to GCM tag).
inline SOFT_AKS_NOINLINE bool p256_ecies_encrypt(const uint8_t recipPub65[kP256PubKeyBytes],
                               const uint8_t ephPriv32[kP256ScalarBytes],
                               const uint8_t *sharedInfo, size_t sharedInfoLen,
                               const uint8_t *ecdhIv, size_t ecdhIvLen,
                               const uint8_t *pt, size_t ptLen,
                               uint8_t *out, size_t outCap, size_t &outLen)
{
    outLen = 0;
    if (!out || outCap < kEciesOverhead + ptLen || (ptLen > 0 && !pt))
        return false;
    uint8_t ephPub[kP256PubKeyBytes];
    uint8_t shared[kP256CoordBytes];
    uint8_t keyIv[kAes256KeyBytes + kGcmNonceBytes];
    if (!p256_derive_pubkey(ephPriv32, ephPub) ||
        !p256_ecdh(ephPriv32, recipPub65, shared)) {
        ct_wipe(ephPub, sizeof(ephPub));
        ct_wipe(shared, sizeof(shared));
        return false;
    }
    x963_kdf_sha256(shared, sizeof(shared), sharedInfo, sharedInfoLen, keyIv, sizeof(keyIv));
    if (ecdhIv && ecdhIvLen > 0) {
        const size_t mixLen = (ecdhIvLen < kGcmNonceBytes) ? ecdhIvLen : kGcmNonceBytes;
        for (size_t i = 0; i < mixLen; ++i)
            keyIv[kAes256KeyBytes + i] ^= ecdhIv[i];
    }
    memcpy(out, ephPub, kP256PubKeyBytes);
    const bool ok = aes256_gcm_seal(keyIv, keyIv + kAes256KeyBytes, kGcmNonceBytes,
                                    ephPub, kP256PubKeyBytes,
                                    pt, ptLen,
                                    out + kP256PubKeyBytes,
                                    out + kP256PubKeyBytes + ptLen);
    if (ok)
        outLen = kEciesOverhead + ptLen;
    ct_wipe(ephPub, sizeof(ephPub));
    ct_wipe(shared, sizeof(shared));
    ct_wipe(keyIv, sizeof(keyIv));
    return ok;
}

inline SOFT_AKS_NOINLINE bool p256_ecies_decrypt(const uint8_t recipPriv32[kP256ScalarBytes],
                               const uint8_t *sharedInfo, size_t sharedInfoLen,
                               const uint8_t *ecdhIv, size_t ecdhIvLen,
                               const uint8_t *in, size_t inLen,
                               uint8_t *ptOut, size_t ptCap, size_t &ptLenOut)
{
    ptLenOut = 0;
    if (!in || inLen < kEciesOverhead)
        return false;
    const size_t ptLen = inLen - kEciesOverhead;
    if (ptLen > ptCap || (ptLen > 0 && !ptOut))
        return false;
    const uint8_t *ephPub = in;
    const uint8_t *ct = in + kP256PubKeyBytes;
    const uint8_t *tag = ct + ptLen;
    uint8_t shared[kP256CoordBytes];
    uint8_t keyIv[kAes256KeyBytes + kGcmNonceBytes];
    if (!p256_ecdh(recipPriv32, ephPub, shared)) {
        ct_wipe(shared, sizeof(shared));
        return false;
    }
    x963_kdf_sha256(shared, sizeof(shared), sharedInfo, sharedInfoLen, keyIv, sizeof(keyIv));
    if (ecdhIv && ecdhIvLen > 0) {
        const size_t mixLen = (ecdhIvLen < kGcmNonceBytes) ? ecdhIvLen : kGcmNonceBytes;
        for (size_t i = 0; i < mixLen; ++i)
            keyIv[kAes256KeyBytes + i] ^= ecdhIv[i];
    }
    const bool ok = aes256_gcm_open(keyIv, keyIv + kAes256KeyBytes, kGcmNonceBytes,
                                    ephPub, kP256PubKeyBytes,
                                    ct, ptLen, tag, ptOut);
    if (ok)
        ptLenOut = ptLen;
    ct_wipe(shared, sizeof(shared));
    ct_wipe(keyIv, sizeof(keyIv));
    return ok;
}

// ============================================================================
// RefKey Blob v2, System Keys, & UKB2/Persona Persistence Helpers
// ============================================================================

inline bool derive_device_key(const uint8_t *chipId, size_t chipIdLen, uint8_t devKey[kSha256Bytes])
{
    if (!chipId || chipIdLen < kMinChipIdBytes || !devKey)
        return false;
    uint8_t nonZero = 0;
    for (size_t i = 0; i < chipIdLen; ++i)
        nonZero |= chipId[i];
    if (nonZero == 0)
        return false;
    static constexpr char kDomain[] = "UniXNU AppleKeyStore v1";
    Sha256Ctx ctx;
    sha256_init(ctx);
    sha256_update(ctx, kDomain, sizeof(kDomain) - 1);
    sha256_update(ctx, chipId, chipIdLen);
    sha256_final(ctx, devKey);
    return true;
}

inline bool derive_system_p256_key(const uint8_t devKey[kSha256Bytes],
                                   int64_t skt, int64_t skg,
                                   const uint8_t *clientSeed, size_t clientSeedLen,
                                   uint8_t privOut[kP256ScalarBytes],
                                   uint8_t pubOut[kP256PubKeyBytes])
{
    if (!devKey || !privOut || !pubOut)
        return false;
    static constexpr char kDom[] = "SoftAKS SystemKey v1";
    uint8_t seedDigest[kSha256Bytes];
    HmacSha256Ctx hm;
    hmac_sha256_init(hm, devKey, kSha256Bytes);
    hmac_sha256_update(hm, kDom, sizeof(kDom) - 1);
    uint8_t sktLe[8], skgLe[8];
    store_le64(sktLe, static_cast<uint64_t>(skt));
    store_le64(skgLe, static_cast<uint64_t>(skg));
    hmac_sha256_update(hm, sktLe, sizeof(sktLe));
    hmac_sha256_update(hm, skgLe, sizeof(skgLe));
    if (clientSeed && clientSeedLen > 0)
        hmac_sha256_update(hm, clientSeed, clientSeedLen);
    hmac_sha256_final(hm, seedDigest);
    const bool ok = p256_keygen_from_seed(seedDigest, sizeof(seedDigest), privOut, pubOut);
    ct_wipe(seedDigest, sizeof(seedDigest));
    return ok;
}

inline size_t build_refkey_v2_aad(int64_t bc, int64_t kt, const uint8_t kid[kUuidBytes],
                                  const uint8_t *pub65OrNull, uint8_t aadOut[102])
{
    // Format: "SAKS2"(5) || bc(8) || kt(8) || kid(16) || optional pub(65) -> 37 or 102 B
    memcpy(aadOut, "SAKS2", 5);
    store_le64(aadOut + 5, static_cast<uint64_t>(bc));
    store_le64(aadOut + 13, static_cast<uint64_t>(kt));
    memcpy(aadOut + 21, kid, kUuidBytes);
    if (pub65OrNull) {
        memcpy(aadOut + 37, pub65OrNull, kP256PubKeyBytes);
        return 102u;
    }
    return 37u;
}

inline bool seal_refkey_v2(const uint8_t devKey[kSha256Bytes],
                           const uint8_t nonce12[kGcmNonceBytes],
                           int64_t bc, int64_t kt, const uint8_t kid[kUuidBytes],
                           const uint8_t secret32[kRefKeySecretBytes],
                           const uint8_t *pub65OrNull,
                           uint8_t sealedOut[kRefKeySealedSecretBytes])
{
    if (!devKey || !nonce12 || !kid || !secret32 || !sealedOut)
        return false;
    uint8_t aad[102];
    const size_t aadLen = build_refkey_v2_aad(bc, kt, kid, pub65OrNull, aad);
    memcpy(sealedOut, nonce12, kGcmNonceBytes);
    const bool ok = aes256_gcm_seal(devKey, nonce12, kGcmNonceBytes, aad, aadLen,
                                    secret32, kRefKeySecretBytes,
                                    sealedOut + kGcmNonceBytes,
                                    sealedOut + kGcmNonceBytes + kRefKeySecretBytes);
    ct_wipe(aad, sizeof(aad));
    return ok;
}

inline bool unseal_refkey_v2(const uint8_t devKey[kSha256Bytes],
                             int64_t bc, int64_t kt, const uint8_t kid[kUuidBytes],
                             const uint8_t *sealedIn, size_t sealedLen,
                             const uint8_t *pub65OrNull,
                             uint8_t secretOut[kRefKeySecretBytes])
{
    if (!devKey || !kid || !sealedIn || sealedLen != kRefKeySealedSecretBytes || !secretOut)
        return false;
    uint8_t aad[102];
    const size_t aadLen = build_refkey_v2_aad(bc, kt, kid, pub65OrNull, aad);
    const uint8_t *nonce = sealedIn;
    const uint8_t *ct = sealedIn + kGcmNonceBytes;
    const uint8_t *tag = ct + kRefKeySecretBytes;
    const bool ok = aes256_gcm_open(devKey, nonce, kGcmNonceBytes, aad, aadLen,
                                    ct, kRefKeySecretBytes, tag, secretOut);
    ct_wipe(aad, sizeof(aad));
    return ok;
}

inline bool derive_persona_class_key(const uint8_t devKey[kSha256Bytes],
                                     uint32_t uid, const uint8_t personaUuid[kUuidBytes],
                                     uint32_t keyclass, uint8_t outKey[kSha256Bytes])
{
    if (!devKey || !personaUuid || !outKey)
        return false;
    static constexpr char kDom[] = "SoftAKS PersonaKey v1";
    uint8_t ule[4], cle[4];
    store_le32(ule, uid);
    store_le32(cle, keyclass);
    HmacSha256Ctx hm;
    hmac_sha256_init(hm, devKey, kSha256Bytes);
    hmac_sha256_update(hm, kDom, sizeof(kDom) - 1);
    hmac_sha256_update(hm, ule, sizeof(ule));
    hmac_sha256_update(hm, personaUuid, kUuidBytes);
    hmac_sha256_update(hm, cle, sizeof(cle));
    hmac_sha256_final(hm, outKey);
    return true;
}

// UKB2 Persistence Codec:
// - Version 1 (24 B, legacy-compatible when personaCount == 0):
//     "UKB2"(4) || ver=1(4 LE) || uid(4 LE) || flags=0(4 LE) || SHA256(devKey || 'B' || header[16])[0..8]
// - Version 2 (32 + personaCount*16 B, persists attached persona UUIDs across reboot):
//     "UKB2"(4) || ver=2(4 LE) || uid(4 LE) || count(4 LE) || uuids[count*16] || HMAC_SHA256(devKey, "UKB2-P" || payload)[0..16]
inline bool encode_ukb2_blob(const uint8_t devKey[kSha256Bytes], uint32_t uid,
                             const uint8_t *personaUuids, size_t personaCount,
                             uint8_t *out, size_t outCap, size_t &outLen)
{
    outLen = 0;
    if (!devKey || !out)
        return false;
    if (personaCount == 0) {
        if (outCap < kUserBlobV1Bytes)
            return false;
        memcpy(out, "UKB2", 4);
        store_le32(out + 4, 1u);
        store_le32(out + 8, uid);
        store_le32(out + 12, 0u);
        uint8_t digest[kSha256Bytes];
        const uint8_t label = 'B';
        Sha256Ctx ctx;
        sha256_init(ctx);
        sha256_update(ctx, devKey, kSha256Bytes);
        sha256_update(ctx, &label, 1);
        sha256_update(ctx, out, 16);
        sha256_final(ctx, digest);
        memcpy(out + 16, digest, 8);
        ct_wipe(digest, sizeof(digest));
        outLen = kUserBlobV1Bytes;
        return true;
    }
    if (!personaUuids || personaCount > 64u)
        return false;
    const size_t bodyLen = 16u + personaCount * kUuidBytes;
    const size_t total = bodyLen + 16u;
    if (outCap < total)
        return false;
    memcpy(out, "UKB2", 4);
    store_le32(out + 4, 2u);
    store_le32(out + 8, uid);
    store_le32(out + 12, static_cast<uint32_t>(personaCount));
    memcpy(out + 16, personaUuids, personaCount * kUuidBytes);
    uint8_t mac[kSha256Bytes];
    static constexpr char kDom[] = "UKB2-P";
    HmacSha256Ctx hm;
    hmac_sha256_init(hm, devKey, kSha256Bytes);
    hmac_sha256_update(hm, kDom, sizeof(kDom) - 1);
    hmac_sha256_update(hm, out, bodyLen);
    hmac_sha256_final(hm, mac);
    memcpy(out + bodyLen, mac, 16);
    ct_wipe(mac, sizeof(mac));
    outLen = total;
    return true;
}

inline bool decode_ukb2_blob(const uint8_t devKey[kSha256Bytes],
                             const uint8_t *blob, size_t blobLen,
                             uint32_t minUserUid,
                             uint32_t &uidOut,
                             uint8_t *personaOut, size_t maxPersonas, size_t &personaCountOut)
{
    uidOut = 0;
    personaCountOut = 0;
    if (!devKey || !blob || blobLen < kUserBlobV1Bytes || memcmp(blob, "UKB2", 4) != 0)
        return false;
    const uint32_t ver = load_le32(blob + 4);
    const uint32_t uid = load_le32(blob + 8);
    if (uid != 0 && uid < minUserUid)
        return false;
    if (ver == 1u) {
        if (blobLen != kUserBlobV1Bytes || load_le32(blob + 12) != 0u)
            return false;
        uint8_t expected[kUserBlobV1Bytes];
        size_t expectedLen = 0;
        if (!encode_ukb2_blob(devKey, uid, nullptr, 0, expected, sizeof(expected), expectedLen))
            return false;
        const bool ok = ct_equal(expected + 16, blob + 16, 8);
        ct_wipe(expected, sizeof(expected));
        if (!ok)
            return false;
        uidOut = uid;
        return true;
    }
    if (ver == 2u) {
        if (blobLen < 32u)
            return false;
        const uint32_t count = load_le32(blob + 12);
        if (count == 0 || count > 64u || count > maxPersonas)
            return false;
        const size_t bodyLen = 16u + static_cast<size_t>(count) * kUuidBytes;
        if (blobLen != bodyLen + 16u)
            return false;
        uint8_t mac[kSha256Bytes];
        static constexpr char kDom[] = "UKB2-P";
        HmacSha256Ctx hm;
        hmac_sha256_init(hm, devKey, kSha256Bytes);
        hmac_sha256_update(hm, kDom, sizeof(kDom) - 1);
        hmac_sha256_update(hm, blob, bodyLen);
        hmac_sha256_final(hm, mac);
        const bool ok = ct_equal(mac, blob + bodyLen, 16);
        ct_wipe(mac, sizeof(mac));
        if (!ok)
            return false;
        if (personaOut)
            memcpy(personaOut, blob + 16, static_cast<size_t>(count) * kUuidBytes);
        uidOut = uid;
        personaCountOut = count;
        return true;
    }
    return false;
}

}  // namespace soft_aks
