// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, NativeKeyStoreEvents contributors. All rights reserved.
//
// Clean-room freestanding implementation of CRYSTALS-Kyber (Round 3, kt=9/10) and FIPS 203 ML-KEM
// (kt=13/14) for SoftAKS KeyStoreStandIn RefKey (sel=43) operations (oc / okd / oke).
// Uses heap-backed caller Workspace exclusively so arm64e kernel stack frames remain small (< 512 B).
#pragma once

#include <stddef.h>
#include <stdint.h>

#if defined(__GNUC__) || defined(__clang__)
#define PIANO_AKS_KEM_NOINLINE __attribute__((noinline))
#else
#define PIANO_AKS_KEM_NOINLINE
#endif

namespace softaks::kem {

constexpr int64_t kRefKeyTypeKyber768 = 9;
constexpr int64_t kRefKeyTypeKyber1024 = 10;
constexpr int64_t kRefKeyTypeMlkem768 = 13;
constexpr int64_t kRefKeyTypeMlkem1024 = 14;

constexpr int16_t kQ = 3329;
constexpr size_t kN = 256;
constexpr size_t kMaxK = 4;
constexpr size_t kMaxPubBytes = 1568;
constexpr size_t kMaxCtBytes = 1568;
constexpr size_t kSharedSecretBytes = 32;
constexpr size_t kSeedBytes = 32;

struct Params {
    uint8_t k;
    uint8_t du;
    uint8_t dv;
    bool isMlkem;
    size_t pubBytes;
    size_t dkPkeBytes;
    size_t ctBytes;
};

constexpr bool isKemKeyType(int64_t kt)
{
    return kt == kRefKeyTypeKyber768 || kt == kRefKeyTypeKyber1024 ||
           kt == kRefKeyTypeMlkem768 || kt == kRefKeyTypeMlkem1024;
}

constexpr size_t kemPubBytes(int64_t kt)
{
    if (kt == kRefKeyTypeKyber768 || kt == kRefKeyTypeMlkem768)
        return 1184;
    if (kt == kRefKeyTypeKyber1024 || kt == kRefKeyTypeMlkem1024)
        return 1568;
    return 0;
}

constexpr size_t kemCtBytes(int64_t kt)
{
    if (kt == kRefKeyTypeKyber768 || kt == kRefKeyTypeMlkem768)
        return 1088;
    if (kt == kRefKeyTypeKyber1024 || kt == kRefKeyTypeMlkem1024)
        return 1568;
    return 0;
}

inline bool getParams(int64_t kt, Params &out)
{
    switch (kt) {
    case kRefKeyTypeKyber768:
        out = {3, 10, 4, false, 1184, 1152, 1088};
        return true;
    case kRefKeyTypeKyber1024:
        out = {4, 11, 5, false, 1568, 1536, 1568};
        return true;
    case kRefKeyTypeMlkem768:
        out = {3, 10, 4, true, 1184, 1152, 1088};
        return true;
    case kRefKeyTypeMlkem1024:
        out = {4, 11, 5, true, 1568, 1536, 1568};
        return true;
    default:
        return false;
    }
}

struct Workspace {
    int16_t aPoly[kN];
    int16_t vecA[kMaxK][kN];
    int16_t vecB[kMaxK][kN];
    int16_t vecC[kMaxK][kN];
    int16_t poly1[kN];
    int16_t poly2[kN];
    uint8_t dkPke[384 * kMaxK];
    uint8_t ek[kMaxPubBytes];
    uint8_t ctPrime[kMaxCtBytes];
    uint8_t rhoSigma[64];
    uint8_t d[32];
    uint8_t z[32];
    uint8_t hEk[32];
    uint8_t msg[32];
    uint8_t kPrimeR[64];
    uint8_t kRej[32];
    uint8_t prfIn[33];
    uint8_t prfOut[128];
    uint8_t xofSeed[34];
    uint8_t seedIn[33];
    uint8_t xofBlock[168];
    uint64_t keccakState[25];
    uint8_t keccakBlock[168];
};

namespace detail {

constexpr uint64_t kKeccakRoundConstants[24] = {
    0x0000000000000001ULL, 0x0000000000008082ULL, 0x800000000000808aULL, 0x8000000080008000ULL,
    0x000000000000808bULL, 0x0000000080000001ULL, 0x8000000080008081ULL, 0x8000000000008009ULL,
    0x000000000000008aULL, 0x0000000000000088ULL, 0x0000000080008009ULL, 0x000000008000000aULL,
    0x000000008000808bULL, 0x800000000000008bULL, 0x8000000000008089ULL, 0x8000000000008003ULL,
    0x8000000000008002ULL, 0x8000000000000080ULL, 0x000000000000800aULL, 0x800000008000000aULL,
    0x8000000080008081ULL, 0x8000000000008080ULL, 0x0000000080000001ULL, 0x8000000080008008ULL,
};

constexpr uint8_t kKeccakRot[24] = {
    1,  3,  6,  10, 15, 21, 28, 36, 45, 55, 2,  14,
    27, 41, 56, 8,  25, 43, 62, 18, 39, 61, 20, 44,
};

constexpr uint8_t kKeccakPiLane[24] = {
    10, 7,  11, 17, 18, 3,  5,  16, 8,  21, 24, 4,
    15, 23, 19, 13, 12, 2,  20, 14, 22, 9,  6,  1,
};

// 17^{bitrev7(i)} mod 3329 for i = 0..127.
constexpr int16_t kZetas[128] = {
       1, 1729, 2580, 3289, 2642,  630, 1897,  848, 1062, 1919,  193,  797, 2786, 3260,  569, 1746,
     296, 2447, 1339, 1476, 3046,   56, 2240, 1333, 1426, 2094,  535, 2882, 2393, 2879, 1974,  821,
     289,  331, 3253, 1756, 1197, 2304, 2277, 2055,  650, 1977, 2513,  632, 2865,   33, 1320, 1915,
    2319, 1435,  807,  452, 1438, 2868, 1534, 2402, 2647, 2617, 1481,  648, 2474, 3110, 1227,  910,
      17, 2761,  583, 2649, 1637,  723, 2288, 1100, 1409, 2662, 3281,  233,  756, 2156, 3015, 3050,
    1703, 1651, 2789, 1789, 1847,  952, 1461, 2687,  939, 2308, 2437, 2388,  733, 2337,  268,  641,
    1584, 2298, 2037, 3220,  375, 2549, 2090, 1645, 1063,  319, 2773,  757, 2099,  561, 2466, 2594,
    2804, 1092,  403, 1026, 1143, 2150, 2775,  886, 1722, 1212, 1874, 1029, 2110, 2935,  885, 2154,
};

inline void wipeMem(void *buf, size_t n)
{
    volatile uint8_t *p = static_cast<volatile uint8_t *>(buf);
    for (size_t i = 0; i < n; ++i)
        p[i] = 0;
}

inline void copyMem(void *dst, const void *src, size_t n)
{
    uint8_t *d = static_cast<uint8_t *>(dst);
    const uint8_t *s = static_cast<const uint8_t *>(src);
    for (size_t i = 0; i < n; ++i)
        d[i] = s[i];
}

inline uint8_t ctNotEqual(const uint8_t *a, const uint8_t *b, size_t n)
{
    uint8_t diff = 0;
    for (size_t i = 0; i < n; ++i)
        diff |= static_cast<uint8_t>(a[i] ^ b[i]);
    const uint32_t nz = static_cast<uint32_t>(diff);
    return static_cast<uint8_t>((nz | (0u - nz)) >> 31);
}

inline void ctSelectBytes(uint8_t *out, const uint8_t *ifZero, const uint8_t *ifOne, size_t n, uint8_t cond)
{
    const uint8_t mask = static_cast<uint8_t>(0u - (cond & 1u));
    for (size_t i = 0; i < n; ++i)
        out[i] = static_cast<uint8_t>((ifZero[i] & static_cast<uint8_t>(~mask)) | (ifOne[i] & mask));
}

inline uint64_t rotl64(uint64_t x, uint8_t s)
{
    return (x << s) | (x >> (64 - s));
}

inline uint64_t loadLe64(const uint8_t *p)
{
    uint64_t v = 0;
    for (size_t i = 0; i < 8; ++i)
        v |= static_cast<uint64_t>(p[i]) << (8u * i);
    return v;
}

inline void storeLe64(uint8_t *p, uint64_t v)
{
    for (size_t i = 0; i < 8; ++i)
        p[i] = static_cast<uint8_t>((v >> (8u * i)) & 0xffu);
}

PIANO_AKS_KEM_NOINLINE inline void keccakF1600(uint64_t st[25])
{
    uint64_t bc[5];
    for (size_t round = 0; round < 24; ++round) {
        for (size_t i = 0; i < 5; ++i)
            bc[i] = st[i] ^ st[i + 5] ^ st[i + 10] ^ st[i + 15] ^ st[i + 20];
        for (size_t i = 0; i < 5; ++i) {
            const uint64_t t = bc[(i + 4) % 5] ^ rotl64(bc[(i + 1) % 5], 1);
            for (size_t j = 0; j < 25; j += 5)
                st[j + i] ^= t;
        }
        uint64_t t = st[1];
        for (size_t i = 0; i < 24; ++i) {
            const size_t j = kKeccakPiLane[i];
            const uint64_t tmp = st[j];
            st[j] = rotl64(t, kKeccakRot[i]);
            t = tmp;
        }
        for (size_t j = 0; j < 25; j += 5) {
            for (size_t i = 0; i < 5; ++i)
                bc[i] = st[j + i];
            for (size_t i = 0; i < 5; ++i)
                st[j + i] ^= (~bc[(i + 1) % 5]) & bc[(i + 2) % 5];
        }
        st[0] ^= kKeccakRoundConstants[round];
    }
    wipeMem(bc, sizeof(bc));
}

PIANO_AKS_KEM_NOINLINE inline void keccakAbsorbInit(Workspace &ws, size_t rate, uint8_t domainSep,
                                                    const uint8_t *in1, size_t len1,
                                                    const uint8_t *in2 = nullptr, size_t len2 = 0)
{
    for (size_t i = 0; i < 25; ++i)
        ws.keccakState[i] = 0;

    size_t bufPos = 0;
    const uint8_t *parts[2] = {in1, in2};
    const size_t lens[2] = {len1, len2};
    for (size_t p = 0; p < 2; ++p) {
        const uint8_t *src = parts[p];
        size_t rem = lens[p];
        if (!src || rem == 0)
            continue;
        while (rem > 0) {
            const size_t take = (rate - bufPos < rem) ? (rate - bufPos) : rem;
            copyMem(ws.keccakBlock + bufPos, src, take);
            bufPos += take;
            src += take;
            rem -= take;
            if (bufPos == rate) {
                for (size_t w = 0; w < rate / 8; ++w)
                    ws.keccakState[w] ^= loadLe64(ws.keccakBlock + w * 8);
                keccakF1600(ws.keccakState);
                bufPos = 0;
            }
        }
    }

    for (size_t i = bufPos; i < rate; ++i)
        ws.keccakBlock[i] = 0;
    ws.keccakBlock[bufPos] ^= domainSep;
    ws.keccakBlock[rate - 1] ^= 0x80u;
    for (size_t w = 0; w < rate / 8; ++w)
        ws.keccakState[w] ^= loadLe64(ws.keccakBlock + w * 8);
}

inline void keccakSqueezeBlock(Workspace &ws, size_t rate, uint8_t *out, size_t outLen)
{
    size_t off = 0;
    while (off < outLen) {
        keccakF1600(ws.keccakState);
        const size_t chunk = (outLen - off < rate) ? (outLen - off) : rate;
        for (size_t w = 0; w < (chunk + 7) / 8; ++w) {
            uint8_t lane[8];
            storeLe64(lane, ws.keccakState[w]);
            const size_t bytesInLane = (chunk - w * 8 < 8) ? (chunk - w * 8) : 8;
            copyMem(out + off + w * 8, lane, bytesInLane);
        }
        off += chunk;
    }
}

inline void sha3_256(Workspace &ws, uint8_t out[32], const uint8_t *in, size_t len)
{
    keccakAbsorbInit(ws, 136, 0x06, in, len);
    keccakSqueezeBlock(ws, 136, out, 32);
}

inline void sha3_512(Workspace &ws, uint8_t out[64], const uint8_t *in1, size_t len1,
                     const uint8_t *in2 = nullptr, size_t len2 = 0)
{
    keccakAbsorbInit(ws, 72, 0x06, in1, len1, in2, len2);
    keccakSqueezeBlock(ws, 72, out, 64);
}

inline void shake256(Workspace &ws, uint8_t *out, size_t outLen,
                     const uint8_t *in1, size_t len1, const uint8_t *in2 = nullptr, size_t len2 = 0)
{
    keccakAbsorbInit(ws, 136, 0x1f, in1, len1, in2, len2);
    keccakSqueezeBlock(ws, 136, out, outLen);
}

inline int16_t fqAdd(int16_t a, int16_t b)
{
    const int32_t s = static_cast<int32_t>(a) + static_cast<int32_t>(b);
    const int32_t d = s - kQ;
    const uint32_t neg = static_cast<uint32_t>(d >> 31);
    return static_cast<int16_t>(d + (static_cast<int32_t>(kQ) & static_cast<int32_t>(neg)));
}

inline int16_t fqSub(int16_t a, int16_t b)
{
    const int32_t d = static_cast<int32_t>(a) - static_cast<int32_t>(b);
    const uint32_t neg = static_cast<uint32_t>(d >> 31);
    return static_cast<int16_t>(d + (static_cast<int32_t>(kQ) & static_cast<int32_t>(neg)));
}

inline int16_t fqMul(int16_t a, int16_t b)
{
    const uint32_t p = static_cast<uint32_t>(static_cast<uint16_t>(a)) *
                       static_cast<uint32_t>(static_cast<uint16_t>(b));
    return static_cast<int16_t>(p % static_cast<uint32_t>(kQ));
}

PIANO_AKS_KEM_NOINLINE inline void ntt(int16_t f[kN])
{
    size_t k = 1;
    for (size_t len = 128; len >= 2; len >>= 1) {
        for (size_t start = 0; start < kN; start += 2 * len) {
            const int16_t zeta = kZetas[k++];
            for (size_t j = start; j < start + len; ++j) {
                const int16_t t = fqMul(zeta, f[j + len]);
                f[j + len] = fqSub(f[j], t);
                f[j] = fqAdd(f[j], t);
            }
        }
    }
}

PIANO_AKS_KEM_NOINLINE inline void invNtt(int16_t f[kN])
{
    size_t k = 127;
    for (size_t len = 2; len <= 128; len <<= 1) {
        for (size_t start = 0; start < kN; start += 2 * len) {
            const int16_t zeta = kZetas[k--];
            for (size_t j = start; j < start + len; ++j) {
                const int16_t t = f[j];
                f[j] = fqAdd(t, f[j + len]);
                f[j + len] = fqMul(zeta, fqSub(f[j + len], t));
            }
        }
    }
    for (size_t i = 0; i < kN; ++i)
        f[i] = fqMul(f[i], 3303);  // 128^{-1} mod 3329
}

inline void multiplyNttAccumulate(int16_t acc[kN], const int16_t a[kN], const int16_t b[kN], bool initAcc)
{
    for (size_t p = 0; p < kN / 2; ++p) {
        const size_t idx = 2 * p;
        const int16_t zeta = kZetas[64 + (p >> 1)];
        const int16_t gamma = ((p & 1u) == 0u) ? zeta : static_cast<int16_t>(kQ - zeta);
        const int16_t c0 = fqAdd(fqMul(a[idx], b[idx]), fqMul(fqMul(a[idx + 1], b[idx + 1]), gamma));
        const int16_t c1 = fqAdd(fqMul(a[idx], b[idx + 1]), fqMul(a[idx + 1], b[idx]));
        if (initAcc) {
            acc[idx] = c0;
            acc[idx + 1] = c1;
        } else {
            acc[idx] = fqAdd(acc[idx], c0);
            acc[idx + 1] = fqAdd(acc[idx + 1], c1);
        }
    }
}

PIANO_AKS_KEM_NOINLINE inline void sampleNtt(Workspace &ws, const uint8_t rho[32], uint8_t colByte,
                                             uint8_t rowByte, int16_t out[kN])
{
    copyMem(ws.xofSeed, rho, 32);
    ws.xofSeed[32] = colByte;
    ws.xofSeed[33] = rowByte;
    keccakAbsorbInit(ws, 168, 0x1f, ws.xofSeed, 34);

    size_t pos = 0;
    while (pos < kN) {
        keccakF1600(ws.keccakState);
        for (size_t w = 0; w < 21; ++w)
            storeLe64(ws.xofBlock + w * 8, ws.keccakState[w]);
        for (size_t off = 0; off + 3 <= 168 && pos < kN; off += 3) {
            const uint16_t d1 = static_cast<uint16_t>(
                static_cast<uint16_t>(ws.xofBlock[off]) |
                ((static_cast<uint16_t>(ws.xofBlock[off + 1]) & 0x0fu) << 8));
            const uint16_t d2 = static_cast<uint16_t>(
                (static_cast<uint16_t>(ws.xofBlock[off + 1]) >> 4) |
                (static_cast<uint16_t>(ws.xofBlock[off + 2]) << 4));
            if (d1 < static_cast<uint16_t>(kQ))
                out[pos++] = static_cast<int16_t>(d1);
            if (pos < kN && d2 < static_cast<uint16_t>(kQ))
                out[pos++] = static_cast<int16_t>(d2);
        }
    }
}

inline void cbd2(Workspace &ws, const uint8_t seed[32], uint8_t nonce, int16_t out[kN])
{
    copyMem(ws.prfIn, seed, 32);
    ws.prfIn[32] = nonce;
    shake256(ws, ws.prfOut, 128, ws.prfIn, 33);
    for (size_t i = 0; i < 128; ++i) {
        const uint8_t b = ws.prfOut[i];
        const int16_t a0 = static_cast<int16_t>((b & 1u) + ((b >> 1) & 1u));
        const int16_t b0 = static_cast<int16_t>(((b >> 2) & 1u) + ((b >> 3) & 1u));
        const int16_t a1 = static_cast<int16_t>(((b >> 4) & 1u) + ((b >> 5) & 1u));
        const int16_t b1 = static_cast<int16_t>(((b >> 6) & 1u) + ((b >> 7) & 1u));
        out[2 * i] = fqSub(a0, b0);
        out[2 * i + 1] = fqSub(a1, b1);
    }
}

inline uint16_t compressCoeff(int16_t x, uint8_t d)
{
    const uint32_t ux = static_cast<uint32_t>(static_cast<uint16_t>(x));
    return static_cast<uint16_t>((((ux << d) + 1664u) / static_cast<uint32_t>(kQ)) & ((1u << d) - 1u));
}

inline int16_t decompressCoeff(uint16_t y, uint8_t d)
{
    return static_cast<int16_t>(((static_cast<uint32_t>(y) * static_cast<uint32_t>(kQ)) + (1u << (d - 1u))) >> d);
}

inline void byteEncode(uint8_t *out, const int16_t poly[kN], uint8_t d, bool applyCompress)
{
    uint32_t acc = 0;
    int bits = 0;
    size_t pos = 0;
    const uint32_t mask = (1u << d) - 1u;
    for (size_t i = 0; i < kN; ++i) {
        const uint32_t v = applyCompress ? compressCoeff(poly[i], d) : (static_cast<uint32_t>(poly[i]) & mask);
        acc |= (v << bits);
        bits += d;
        while (bits >= 8) {
            out[pos++] = static_cast<uint8_t>(acc & 0xffu);
            acc >>= 8;
            bits -= 8;
        }
    }
}

inline bool byteDecode(const uint8_t *in, int16_t poly[kN], uint8_t d, bool checkModulus, bool applyDecompress)
{
    uint32_t acc = 0;
    int bits = 0;
    size_t pos = 0;
    const uint32_t mask = (1u << d) - 1u;
    uint32_t invalid = 0;
    for (size_t i = 0; i < kN; ++i) {
        while (bits < d) {
            acc |= static_cast<uint32_t>(in[pos++]) << bits;
            bits += 8;
        }
        const uint16_t raw = static_cast<uint16_t>(acc & mask);
        acc >>= d;
        bits -= d;
        if (checkModulus && raw >= static_cast<uint16_t>(kQ))
            invalid |= 1u;
        poly[i] = applyDecompress ? decompressCoeff(raw, d) : static_cast<int16_t>(raw);
    }
    return invalid == 0;
}

PIANO_AKS_KEM_NOINLINE inline bool validateEkAndDecode(const uint8_t *ek, const Params &p, Workspace &ws)
{
    for (size_t i = 0; i < p.k; ++i) {
        if (!byteDecode(ek + i * 384u, ws.vecA[i], 12, true, false))
            return false;
    }
    return true;
}

PIANO_AKS_KEM_NOINLINE inline void pkeEncrypt(Workspace &ws, const Params &p, const uint8_t *ek,
                                            const uint8_t m[32], const uint8_t r[32], uint8_t *ctOut)
{
    // Caller validated ek via validateEkAndDecode(), or ek came from internal keygen.
    for (size_t i = 0; i < p.k; ++i)
        byteDecode(ek + i * 384u, ws.vecA[i], 12, false, false);  // t_hat[0..k-1]
    const uint8_t *rho = ek + 384u * p.k;

    for (size_t j = 0; j < p.k; ++j) {
        cbd2(ws, r, static_cast<uint8_t>(j), ws.vecB[j]);  // y[j]
        ntt(ws.vecB[j]);
    }

    // u[i] = InvNTT(sum_j A^T[i][j] * y[j]) + e1[i], where A^T[i][j] absorbs (rho, i, j).
    for (size_t i = 0; i < p.k; ++i) {
        for (size_t j = 0; j < p.k; ++j) {
            sampleNtt(ws, rho, static_cast<uint8_t>(i), static_cast<uint8_t>(j), ws.aPoly);
            multiplyNttAccumulate(ws.poly1, ws.aPoly, ws.vecB[j], j == 0);
        }
        invNtt(ws.poly1);
        cbd2(ws, r, static_cast<uint8_t>(p.k + i), ws.poly2);  // e1[i]
        for (size_t n = 0; n < kN; ++n)
            ws.poly1[n] = fqAdd(ws.poly1[n], ws.poly2[n]);
        byteEncode(ctOut + i * (32u * p.du), ws.poly1, p.du, true);
    }

    // v = InvNTT(sum_i t_hat[i] * y[i]) + e2 + mu
    for (size_t i = 0; i < p.k; ++i)
        multiplyNttAccumulate(ws.poly1, ws.vecA[i], ws.vecB[i], i == 0);
    invNtt(ws.poly1);
    cbd2(ws, r, static_cast<uint8_t>(2u * p.k), ws.poly2);  // e2
    byteDecode(m, ws.aPoly, 1, false, true);               // mu = Decompress_1(ByteDecode_1(m))
    for (size_t n = 0; n < kN; ++n)
        ws.poly1[n] = fqAdd(fqAdd(ws.poly1[n], ws.poly2[n]), ws.aPoly[n]);
    byteEncode(ctOut + p.k * (32u * p.du), ws.poly1, p.dv, true);
}

PIANO_AKS_KEM_NOINLINE inline void pkeDecrypt(Workspace &ws, const Params &p, const uint8_t *dkPke,
                                            const uint8_t *ct, uint8_t mOut[32])
{
    for (size_t i = 0; i < p.k; ++i) {
        byteDecode(ct + i * (32u * p.du), ws.poly1, p.du, false, true);  // u'[i]
        ntt(ws.poly1);
        byteDecode(dkPke + i * 384u, ws.poly2, 12, false, false);  // s_hat[i]
        multiplyNttAccumulate(ws.aPoly, ws.poly2, ws.poly1, i == 0);
    }
    invNtt(ws.aPoly);
    byteDecode(ct + p.k * (32u * p.du), ws.poly1, p.dv, false, true);  // v'
    for (size_t n = 0; n < kN; ++n)
        ws.poly1[n] = fqSub(ws.poly1[n], ws.aPoly[n]);
    byteEncode(mOut, ws.poly1, 1, true);
}

PIANO_AKS_KEM_NOINLINE inline void deriveInternalState(Workspace &ws, const Params &p, const uint8_t itemKey[32])
{
    copyMem(ws.seedIn, itemKey, 32);
    ws.seedIn[32] = 0x01;
    sha3_256(ws, ws.d, ws.seedIn, 33);
    ws.seedIn[32] = 0x02;
    sha3_256(ws, ws.z, ws.seedIn, 33);

    if (p.isMlkem) {
        copyMem(ws.seedIn, ws.d, 32);
        ws.seedIn[32] = p.k;
        sha3_512(ws, ws.rhoSigma, ws.seedIn, 33);
    } else {
        sha3_512(ws, ws.rhoSigma, ws.d, 32);
    }
    const uint8_t *rho = ws.rhoSigma;
    const uint8_t *sigma = ws.rhoSigma + 32;

    for (size_t i = 0; i < p.k; ++i) {
        cbd2(ws, sigma, static_cast<uint8_t>(i), ws.vecB[i]);  // s[i]
        ntt(ws.vecB[i]);
        byteEncode(ws.dkPke + i * 384u, ws.vecB[i], 12, false);
    }
    for (size_t i = 0; i < p.k; ++i) {
        for (size_t j = 0; j < p.k; ++j) {
            sampleNtt(ws, rho, static_cast<uint8_t>(j), static_cast<uint8_t>(i), ws.aPoly);
            multiplyNttAccumulate(ws.vecC[i], ws.aPoly, ws.vecB[j], j == 0);
        }
        cbd2(ws, sigma, static_cast<uint8_t>(p.k + i), ws.poly1);  // e[i]
        ntt(ws.poly1);
        for (size_t n = 0; n < kN; ++n)
            ws.vecC[i][n] = fqAdd(ws.vecC[i][n], ws.poly1[n]);
        byteEncode(ws.ek + i * 384u, ws.vecC[i], 12, false);
    }
    copyMem(ws.ek + 384u * p.k, rho, 32);
}

}  // namespace detail

PIANO_AKS_KEM_NOINLINE inline bool derivePublicKey(int64_t kt, const uint8_t itemKey[32], Workspace &ws,
                                                   uint8_t *ekOut, size_t ekCap, size_t &ekLenOut)
{
    Params p{};
    if (!getParams(kt, p) || !itemKey || !ekOut || ekCap < p.pubBytes)
        return false;
    detail::deriveInternalState(ws, p, itemKey);
    detail::copyMem(ekOut, ws.ek, p.pubBytes);
    ekLenOut = p.pubBytes;
    detail::wipeMem(&ws, sizeof(ws));
    return true;
}

PIANO_AKS_KEM_NOINLINE inline bool encapsulate(int64_t kt, const uint8_t *ek, size_t ekLen,
                                               const uint8_t rand32[32], Workspace &ws,
                                               uint8_t *ctOut, size_t ctCap, size_t &ctLenOut,
                                               uint8_t ssOut[32])
{
    Params p{};
    if (!getParams(kt, p) || !ek || ekLen != p.pubBytes || !rand32 || !ctOut || ctCap < p.ctBytes || !ssOut)
        return false;
    if (!detail::validateEkAndDecode(ek, p, ws)) {
        detail::wipeMem(&ws, sizeof(ws));
        return false;
    }

    if (p.isMlkem) {
        detail::copyMem(ws.msg, rand32, 32);
    } else {
        detail::sha3_256(ws, ws.msg, rand32, 32);
    }
    detail::sha3_256(ws, ws.hEk, ek, ekLen);
    detail::sha3_512(ws, ws.kPrimeR, ws.msg, 32, ws.hEk, 32);
    detail::pkeEncrypt(ws, p, ek, ws.msg, ws.kPrimeR + 32, ctOut);
    ctLenOut = p.ctBytes;

    // Apple corecrypto (both cckem_kyber* and cckem_mlkem*) outputs K directly from G(m || H(ek)).
    detail::copyMem(ssOut, ws.kPrimeR, 32);
    detail::wipeMem(&ws, sizeof(ws));
    return true;
}

PIANO_AKS_KEM_NOINLINE inline bool decapsulate(int64_t kt, const uint8_t itemKey[32],
                                               const uint8_t *ct, size_t ctLen, Workspace &ws,
                                               uint8_t ssOut[32])
{
    Params p{};
    if (!getParams(kt, p) || !itemKey || !ct || ctLen != p.ctBytes || !ssOut)
        return false;

    detail::deriveInternalState(ws, p, itemKey);
    detail::sha3_256(ws, ws.hEk, ws.ek, p.pubBytes);
    detail::pkeDecrypt(ws, p, ws.dkPke, ct, ws.msg);
    detail::sha3_512(ws, ws.kPrimeR, ws.msg, 32, ws.hEk, 32);
    detail::pkeEncrypt(ws, p, ws.ek, ws.msg, ws.kPrimeR + 32, ws.ctPrime);

    const uint8_t mismatch = detail::ctNotEqual(ct, ws.ctPrime, p.ctBytes);
    detail::shake256(ws, ws.kRej, 32, ws.z, 32, ct, p.ctBytes);
    detail::ctSelectBytes(ssOut, ws.kPrimeR, ws.kRej, 32, mismatch);
    detail::wipeMem(&ws, sizeof(ws));
    return true;
}

}  // namespace softaks::kem
