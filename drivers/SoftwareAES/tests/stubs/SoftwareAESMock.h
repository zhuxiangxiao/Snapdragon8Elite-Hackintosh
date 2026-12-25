// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <strings.h>
#include <string>
#include <vector>

using IOReturn = int;
using mach_vm_address_t = uintptr_t;
using vm_size_t = size_t;
using task_t = void *;

constexpr IOReturn kIOReturnSuccess = 0;
constexpr IOReturn kIOReturnError = static_cast<IOReturn>(0xe00002bc);
constexpr IOReturn kIOReturnNoMemory = static_cast<IOReturn>(0xe00002bd);
constexpr IOReturn kIOReturnBadArgument = static_cast<IOReturn>(0xe00002c2);
constexpr IOReturn kIOReturnUnsupported = static_cast<IOReturn>(0xe00002c7);
constexpr IOReturn kIOReturnIOError = static_cast<IOReturn>(0xe00002ca);

enum : unsigned {
  kIODirectionIn = 1,
  kIODirectionOut = 2,
  kIODirectionInOut = 3,
};

inline task_t kernel_task = reinterpret_cast<task_t>(uintptr_t(1));
inline int gIODTPlane = 1;

#define OSDeclareDefaultStructors(cls) \
public:                                \
  cls() = default;                     \
  ~cls() override = default;           \
private:

#define OSDefineMetaClassAndStructors(cls, super)
#define OSDynamicCast(T, obj) dynamic_cast<T *>(obj)

class OSSymbol;
class IOWorkLoop;

class OSObject {
public:
  virtual ~OSObject() = default;
  virtual void retain() { ++refCount_; }
  virtual void release()
  {
    if (--refCount_ <= 0) delete this;
  }

protected:
  int refCount_ = 1;
  uint32_t objFlags_ = 0;
};

class OSData : public OSObject {
public:
  std::vector<uint8_t> bytes;
  size_t getLength() const { return bytes.size(); }
  const void *getBytesNoCopy() const { return bytes.empty() ? nullptr : bytes.data(); }
};

inline bool gMockChosenPresent = true;
inline bool gMockChipIdPresent = true;
inline OSData gMockChipIdData;

class IORegistryEntry : public OSObject {
public:
  static IORegistryEntry *fromPath(const char *path, int)
  {
    if (!gMockChosenPresent || !path || std::strcmp(path, "/chosen") != 0) return nullptr;
    return new IORegistryEntry;
  }
  OSObject *getProperty(const char *key) const
  {
    if (gMockChipIdPresent && key && std::strcmp(key, "unique-chip-id") == 0) return &gMockChipIdData;
    return nullptr;
  }
};

class IOService : public IORegistryEntry {
  uint8_t _ioservice_pad[0x78]{};

public:
  virtual bool start(IOService *)
  {
    (void)_ioservice_pad;
    return true;
  }
  virtual IOWorkLoop *getWorkLoop() const { return nullptr; }
  virtual IOReturn callPlatformFunction(const OSSymbol *, bool, void *, void *, void *, void *)
  {
    return kIOReturnUnsupported;
  }
  void setProperty(const char *key, bool val)
  {
    if (key && std::strcmp(key, "NativeAESSoftwareKeysOnly") == 0 && val) objFlags_ |= 1u;
  }
  void registerService() { objFlags_ |= 2u; }
  bool hasSoftwareKeysOnly() const { return (objFlags_ & 1u) != 0; }
  bool isRegisteredService() const { return (objFlags_ & 2u) != 0; }
};

inline bool gMockFailMallocOver4k = false;

inline void *IOMalloc(vm_size_t sz)
{
  if (!sz || (gMockFailMallocOver4k && sz > 4096)) return nullptr;
  return std::calloc(1, sz);
}
inline void IOFree(void *p, vm_size_t) { std::free(p); }
inline void IOLog(const char *, ...) {}

class IOMemoryDescriptor : public OSObject {
public:
  uint8_t *ptr = nullptr;
  size_t len = 0;
  int prepared = 0;
  int completed = 0;
  IOReturn failPrepare = kIOReturnSuccess;
  bool failRead = false;
  bool failWrite = false;

  size_t getLength() const { return len; }
  IOReturn prepare()
  {
    if (failPrepare) return failPrepare;
    ++prepared;
    return kIOReturnSuccess;
  }
  IOReturn complete()
  {
    ++completed;
    return kIOReturnSuccess;
  }
  size_t readBytes(unsigned long long off, void *dst, size_t cnt)
  {
    if (failRead || off > len || cnt > len - off) return 0;
    if (cnt) std::memcpy(dst, ptr + off, cnt);
    return cnt;
  }
  size_t writeBytes(unsigned long long off, const void *src, size_t cnt)
  {
    if (failWrite || off > len || cnt > len - off) return 0;
    if (cnt) std::memcpy(ptr + off, src, cnt);
    return cnt;
  }
  static IOMemoryDescriptor *withAddressRange(mach_vm_address_t addr, unsigned long long bytes, unsigned, task_t t)
  {
    if (!t || !addr) return nullptr;
    auto *d = new IOMemoryDescriptor;
    d->ptr = reinterpret_cast<uint8_t *>(addr);
    d->len = static_cast<size_t>(bytes);
    return d;
  }
};

class IOBufferMemoryDescriptor : public IOMemoryDescriptor {
public:
  std::vector<uint8_t> storage;
  static IOBufferMemoryDescriptor *withCapacity(size_t cap, unsigned)
  {
    auto *b = new IOBufferMemoryDescriptor;
    b->storage.assign(cap, 0);
    b->ptr = b->storage.data();
    b->len = cap;
    return b;
  }
  void *getBytesNoCopy() { return ptr; }
};

// --- sysctl stubs ---
struct sysctl_oid_list {
  int dummy;
};
struct sysctl_req {
  std::string out;
};
struct sysctl_oid {
  sysctl_oid_list *oid_parent;
  int oid_number;
  int oid_kind;
  void *oid_arg1;
  int oid_arg2;
  const char *oid_name;
  int (*oid_handler)(sysctl_oid *, void *, int, sysctl_req *);
  const char *oid_fmt;
  const char *oid_descr;
  int oid_version;
};

#define SYSCTL_HANDLER_ARGS (struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
#define SYSCTL_DECL(name) extern sysctl_oid_list sysctl_##name##_children
inline sysctl_oid_list sysctl__machdep_children{};
constexpr int OID_AUTO = -1;
constexpr unsigned CTLTYPE_STRING = 3;
constexpr unsigned CTLFLAG_RD = 0x80000000u;
constexpr unsigned CTLFLAG_LOCKED = 0x00800000u;
constexpr unsigned CTLFLAG_OID2 = 0x00400000u;
constexpr int SYSCTL_OID_VERSION = 1;
inline sysctl_oid *gRegisteredSysctlOid = nullptr;
inline unsigned gSysctlRegisterCount = 0;

inline void sysctl_register_oid(sysctl_oid *oid)
{
  gRegisteredSysctlOid = oid;
  ++gSysctlRegisterCount;
}
inline int SYSCTL_OUT(sysctl_req *req, const void *p, size_t len)
{
  const char *s = static_cast<const char *>(p);
  const size_t n = (len > 0 && s[len - 1] == '\0') ? (len - 1) : len;
  req->out.assign(s, n);
  return 0;
}

// --- corecrypto / libkern crypto stubs (portable FIPS-180-4 SHA-256 + FIPS-197 AES-128/192/256) ---
inline void cc_clear(size_t len, void *dst)
{
  volatile uint8_t *p = static_cast<volatile uint8_t *>(dst);
  while (len--) *p++ = 0;
}

struct crypto_functions {
  const void *ccaes_cbc_encrypt;
  const void *ccaes_cbc_decrypt;
};
inline crypto_functions gDefaultCryptoFuncs{reinterpret_cast<const void *>(1), reinterpret_cast<const void *>(1)};
inline crypto_functions *g_crypto_funcs = &gDefaultCryptoFuncs;

constexpr size_t SHA256_DIGEST_LENGTH = 32;
struct SHA256_CTX {
  uint32_t state[8];
  uint64_t bitcount;
  uint8_t buffer[64];
};

inline void sha256_transform(uint32_t st[8], const uint8_t blk[64])
{
  static const uint32_t k[64] = {
    0x428a2f98u,0x71374491u,0xb5c0fbcfu,0xe9b5dba5u,0x3956c25bu,0x59f111f1u,0x923f82a4u,0xab1c5ed5u,
    0xd807aa98u,0x12835b01u,0x243185beu,0x550c7dc3u,0x72be5d74u,0x80deb1feu,0x9bdc06a7u,0xc19bf174u,
    0xe49b69c1u,0xefbe4786u,0x0fc19dc6u,0x240ca1ccu,0x2de92c6fu,0x4a7484aau,0x5cb0a9dcu,0x76f988dau,
    0x983e5152u,0xa831c66du,0xb00327c8u,0xbf597fc7u,0xc6e00bf3u,0xd5a79147u,0x06ca6351u,0x14292967u,
    0x27b70a85u,0x2e1b2138u,0x4d2c6dfcu,0x53380d13u,0x650a7354u,0x766a0abbu,0x81c2c92eu,0x92722c85u,
    0xa2bfe8a1u,0xa81a664bu,0xc24b8b70u,0xc76c51a3u,0xd192e819u,0xd6990624u,0xf40e3585u,0x106aa070u,
    0x19a4c116u,0x1e376c08u,0x2748774cu,0x34b0bcb5u,0x391c0cb3u,0x4ed8aa4au,0x5b9cca4fu,0x682e6ff3u,
    0x748f82eeu,0x78a5636fu,0x84c87814u,0x8cc70208u,0x90befffau,0xa4506cebu,0xbef9a3f7u,0xc67178f2u};
  auto rotr = [](uint32_t x, unsigned n) -> uint32_t { return (x >> n) | (x << (32 - n)); };
  uint32_t w[64];
  for (unsigned i = 0; i < 16; ++i)
    w[i] = (uint32_t(blk[4 * i]) << 24) | (uint32_t(blk[4 * i + 1]) << 16) |
           (uint32_t(blk[4 * i + 2]) << 8) | uint32_t(blk[4 * i + 3]);
  for (unsigned i = 16; i < 64; ++i) {
    const uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
    const uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
    w[i] = w[i - 16] + s0 + w[i - 7] + s1;
  }
  uint32_t a = st[0], b = st[1], c = st[2], d = st[3], e = st[4], f = st[5], g = st[6], h = st[7];
  for (unsigned i = 0; i < 64; ++i) {
    const uint32_t S1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
    const uint32_t ch = (e & f) ^ ((~e) & g);
    const uint32_t t1 = h + S1 + ch + k[i] + w[i];
    const uint32_t S0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
    const uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
    const uint32_t t2 = S0 + maj;
    h = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
  }
  st[0] += a; st[1] += b; st[2] += c; st[3] += d;
  st[4] += e; st[5] += f; st[6] += g; st[7] += h;
}

inline void SHA256_Init(SHA256_CTX *ctx)
{
  ctx->state[0] = 0x6a09e667u; ctx->state[1] = 0xbb67ae85u;
  ctx->state[2] = 0x3c6ef372u; ctx->state[3] = 0xa54ff53au;
  ctx->state[4] = 0x510e527fu; ctx->state[5] = 0x9b05688cu;
  ctx->state[6] = 0x1f83d9abu; ctx->state[7] = 0x5be0cd19u;
  ctx->bitcount = 0;
  std::memset(ctx->buffer, 0, sizeof(ctx->buffer));
}

inline void SHA256_Update(SHA256_CTX *ctx, const void *data, size_t len)
{
  const uint8_t *p = static_cast<const uint8_t *>(data);
  size_t idx = static_cast<size_t>((ctx->bitcount >> 3) & 63u);
  ctx->bitcount += uint64_t(len) * 8u;
  while (len > 0) {
    const size_t take = (64u - idx < len) ? (64u - idx) : len;
    std::memcpy(ctx->buffer + idx, p, take);
    idx += take;
    p += take;
    len -= take;
    if (idx == 64u) {
      sha256_transform(ctx->state, ctx->buffer);
      idx = 0;
    }
  }
}

inline void SHA256_Final(unsigned char out[32], SHA256_CTX *ctx)
{
  const uint64_t bits = ctx->bitcount;
  size_t idx = static_cast<size_t>((bits >> 3) & 63u);
  ctx->buffer[idx++] = 0x80u;
  if (idx > 56u) {
    std::memset(ctx->buffer + idx, 0, 64u - idx);
    sha256_transform(ctx->state, ctx->buffer);
    idx = 0;
  }
  std::memset(ctx->buffer + idx, 0, 56u - idx);
  for (int i = 0; i < 8; ++i)
    ctx->buffer[56 + i] = static_cast<uint8_t>(bits >> (56 - 8 * i));
  sha256_transform(ctx->state, ctx->buffer);
  for (int i = 0; i < 8; ++i) {
    out[4 * i] = static_cast<unsigned char>(ctx->state[i] >> 24);
    out[4 * i + 1] = static_cast<unsigned char>(ctx->state[i] >> 16);
    out[4 * i + 2] = static_cast<unsigned char>(ctx->state[i] >> 8);
    out[4 * i + 3] = static_cast<unsigned char>(ctx->state[i]);
  }
}

// FIPS-197 AES-128/192/256 block + CBC
struct aes_encrypt_ctx {
  uint8_t rk[240];
  unsigned rounds;
};
struct aes_decrypt_ctx {
  uint8_t rk[240];
  unsigned rounds;
};

namespace mock_aes {
inline const uint8_t kSbox[256] = {
  0x63,0x7c,0x77,0x7b,0xf2,0x6b,0x6f,0xc5,0x30,0x01,0x67,0x2b,0xfe,0xd7,0xab,0x76,
  0xca,0x82,0xc9,0x7d,0xfa,0x59,0x47,0xf0,0xad,0xd4,0xa2,0xaf,0x9c,0xa4,0x72,0xc0,
  0xb7,0xfd,0x93,0x26,0x36,0x3f,0xf7,0xcc,0x34,0xa5,0xe5,0xf1,0x71,0xd8,0x31,0x15,
  0x04,0xc7,0x23,0xc3,0x18,0x96,0x05,0x9a,0x07,0x12,0x80,0xe2,0xeb,0x27,0xb2,0x75,
  0x09,0x83,0x2c,0x1a,0x1b,0x6e,0x5a,0xa0,0x52,0x3b,0xd6,0xb3,0x29,0xe3,0x2f,0x84,
  0x53,0xd1,0x00,0xed,0x20,0xfc,0xb1,0x5b,0x6a,0xcb,0xbe,0x39,0x4a,0x4c,0x58,0xcf,
  0xd0,0xef,0xaa,0xfb,0x43,0x4d,0x33,0x85,0x45,0xf9,0x02,0x7f,0x50,0x3c,0x9f,0xa8,
  0x51,0xa3,0x40,0x8f,0x92,0x9d,0x38,0xf5,0xbc,0xb6,0xda,0x21,0x10,0xff,0xf3,0xd2,
  0xcd,0x0c,0x13,0xec,0x5f,0x97,0x44,0x17,0xc4,0xa7,0x7e,0x3d,0x64,0x5d,0x19,0x73,
  0x60,0x81,0x4f,0xdc,0x22,0x2a,0x90,0x88,0x46,0xee,0xb8,0x14,0xde,0x5e,0x0b,0xdb,
  0xe0,0x32,0x3a,0x0a,0x49,0x06,0x24,0x5c,0xc2,0xd3,0xac,0x62,0x91,0x95,0xe4,0x79,
  0xe7,0xc8,0x37,0x6d,0x8d,0xd5,0x4e,0xa9,0x6c,0x56,0xf4,0xea,0x65,0x7a,0xae,0x08,
  0xba,0x78,0x25,0x2e,0x1c,0xa6,0xb4,0xc6,0xe8,0xdd,0x74,0x1f,0x4b,0xbd,0x8b,0x8a,
  0x70,0x3e,0xb5,0x66,0x48,0x03,0xf6,0x0e,0x61,0x35,0x57,0xb9,0x86,0xc1,0x1d,0x9e,
  0xe1,0xf8,0x98,0x11,0x69,0xd9,0x8e,0x94,0x9b,0x1e,0x87,0xe9,0xce,0x55,0x28,0xdf,
  0x8c,0xa1,0x89,0x0d,0xbf,0xe6,0x42,0x68,0x41,0x99,0x2d,0x0f,0xb0,0x54,0xbb,0x16};

inline const uint8_t kInvSbox[256] = {
  0x52,0x09,0x6a,0xd5,0x30,0x36,0xa5,0x38,0xbf,0x40,0xa3,0x9e,0x81,0xf3,0xd7,0xfb,
  0x7c,0xe3,0x39,0x82,0x9b,0x2f,0xff,0x87,0x34,0x8e,0x43,0x44,0xc4,0xde,0xe9,0xcb,
  0x54,0x7b,0x94,0x32,0xa6,0xc2,0x23,0x3d,0xee,0x4c,0x95,0x0b,0x42,0xfa,0xc3,0x4e,
  0x08,0x2e,0xa1,0x66,0x28,0xd9,0x24,0xb2,0x76,0x5b,0xa2,0x49,0x6d,0x8b,0xd1,0x25,
  0x72,0xf8,0xf6,0x64,0x86,0x68,0x98,0x16,0xd4,0xa4,0x5c,0xcc,0x5d,0x65,0xb6,0x92,
  0x6c,0x70,0x48,0x50,0xfd,0xed,0xb9,0xda,0x5e,0x15,0x46,0x57,0xa7,0x8d,0x9d,0x84,
  0x90,0xd8,0xab,0x00,0x8c,0xbc,0xd3,0x0a,0xf7,0xe4,0x58,0x05,0xb8,0xb3,0x45,0x06,
  0xd0,0x2c,0x1e,0x8f,0xca,0x3f,0x0f,0x02,0xc1,0xaf,0xbd,0x03,0x01,0x13,0x8a,0x6b,
  0x3a,0x91,0x11,0x41,0x4f,0x67,0xdc,0xea,0x97,0xf2,0xcf,0xce,0xf0,0xb4,0xe6,0x73,
  0x96,0xac,0x74,0x22,0xe7,0xad,0x35,0x85,0xe2,0xf9,0x37,0xe8,0x1c,0x75,0xdf,0x6e,
  0x47,0xf1,0x1a,0x71,0x1d,0x29,0xc5,0x89,0x6f,0xb7,0x62,0x0e,0xaa,0x18,0xbe,0x1b,
  0xfc,0x56,0x3e,0x4b,0xc6,0xd2,0x79,0x20,0x9a,0xdb,0xc0,0xfe,0x78,0xcd,0x5a,0xf4,
  0x1f,0xdd,0xa8,0x33,0x88,0x07,0xc7,0x31,0xb1,0x12,0x10,0x59,0x27,0x80,0xec,0x5f,
  0x60,0x51,0x7f,0xa9,0x19,0xb5,0x4a,0x0d,0x2d,0xe5,0x7a,0x9f,0x93,0xc9,0x9c,0xef,
  0xa0,0xe0,0x3b,0x4d,0xae,0x2a,0xf5,0xb0,0xc8,0xeb,0xbb,0x3c,0x83,0x53,0x99,0x61,
  0x17,0x2b,0x04,0x7e,0xba,0x77,0xd6,0x26,0xe1,0x69,0x14,0x63,0x55,0x21,0x0c,0x7d};

inline uint8_t xtime(uint8_t x) { return static_cast<uint8_t>((x << 1) ^ ((x & 0x80u) ? 0x1bu : 0u)); }
inline uint8_t gmul(uint8_t a, uint8_t b)
{
  uint8_t p = 0;
  for (int i = 0; i < 8; ++i) {
    if (b & 1u) p ^= a;
    a = xtime(a);
    b >>= 1;
  }
  return p;
}

inline int expandKey(const unsigned char *key, unsigned keyLen, uint8_t rk[240], unsigned *roundsOut)
{
  if (keyLen != 16 && keyLen != 24 && keyLen != 32) return -1;
  const unsigned nk = keyLen / 4;
  const unsigned nr = nk + 6;
  *roundsOut = nr;
  std::memcpy(rk, key, keyLen);
  uint8_t rcon = 0x01;
  for (unsigned i = nk; i < 4 * (nr + 1); ++i) {
    uint8_t tmp[4];
    std::memcpy(tmp, rk + 4 * (i - 1), 4);
    if (i % nk == 0) {
      const uint8_t t = tmp[0];
      tmp[0] = static_cast<uint8_t>(kSbox[tmp[1]] ^ rcon);
      tmp[1] = kSbox[tmp[2]];
      tmp[2] = kSbox[tmp[3]];
      tmp[3] = kSbox[t];
      rcon = xtime(rcon);
    } else if (nk > 6 && (i % nk) == 4) {
      for (int j = 0; j < 4; ++j) tmp[j] = kSbox[tmp[j]];
    }
    for (int j = 0; j < 4; ++j) rk[4 * i + j] = static_cast<uint8_t>(rk[4 * (i - nk) + j] ^ tmp[j]);
  }
  return 0;
}

inline void encBlock(const uint8_t in[16], uint8_t out[16], const aes_encrypt_ctx *ctx)
{
  uint8_t s[16];
  for (int i = 0; i < 16; ++i) s[i] = static_cast<uint8_t>(in[i] ^ ctx->rk[i]);
  for (unsigned r = 1; r <= ctx->rounds; ++r) {
    uint8_t t[16];
    for (int i = 0; i < 16; ++i) t[i] = kSbox[s[i]];
    // ShiftRows
    s[0]=t[0]; s[1]=t[5]; s[2]=t[10]; s[3]=t[15];
    s[4]=t[4]; s[5]=t[9]; s[6]=t[14]; s[7]=t[3];
    s[8]=t[8]; s[9]=t[13]; s[10]=t[2]; s[11]=t[7];
    s[12]=t[12]; s[13]=t[1]; s[14]=t[6]; s[15]=t[11];
    if (r < ctx->rounds) {
      for (int c = 0; c < 4; ++c) {
        const uint8_t a0 = s[4*c], a1 = s[4*c+1], a2 = s[4*c+2], a3 = s[4*c+3];
        s[4*c+0] = static_cast<uint8_t>(gmul(a0,2) ^ gmul(a1,3) ^ a2 ^ a3);
        s[4*c+1] = static_cast<uint8_t>(a0 ^ gmul(a1,2) ^ gmul(a2,3) ^ a3);
        s[4*c+2] = static_cast<uint8_t>(a0 ^ a1 ^ gmul(a2,2) ^ gmul(a3,3));
        s[4*c+3] = static_cast<uint8_t>(gmul(a0,3) ^ a1 ^ a2 ^ gmul(a3,2));
      }
    }
    for (int i = 0; i < 16; ++i) s[i] ^= ctx->rk[16 * r + i];
  }
  std::memcpy(out, s, 16);
}

inline void decBlock(const uint8_t in[16], uint8_t out[16], const aes_decrypt_ctx *ctx)
{
  uint8_t s[16];
  for (int i = 0; i < 16; ++i) s[i] = static_cast<uint8_t>(in[i] ^ ctx->rk[16 * ctx->rounds + i]);
  for (unsigned r = ctx->rounds; r >= 1; --r) {
    uint8_t t[16];
    // InvShiftRows
    t[0]=s[0]; t[5]=s[1]; t[10]=s[2]; t[15]=s[3];
    t[4]=s[4]; t[9]=s[5]; t[14]=s[6]; t[3]=s[7];
    t[8]=s[8]; t[13]=s[9]; t[2]=s[10]; t[7]=s[11];
    t[12]=s[12]; t[1]=s[13]; t[6]=s[14]; t[11]=s[15];
    for (int i = 0; i < 16; ++i) s[i] = static_cast<uint8_t>(kInvSbox[t[i]] ^ ctx->rk[16 * (r - 1) + i]);
    if (r > 1) {
      for (int c = 0; c < 4; ++c) {
        const uint8_t a0 = s[4*c], a1 = s[4*c+1], a2 = s[4*c+2], a3 = s[4*c+3];
        s[4*c+0] = static_cast<uint8_t>(gmul(a0,0x0e) ^ gmul(a1,0x0b) ^ gmul(a2,0x0d) ^ gmul(a3,0x09));
        s[4*c+1] = static_cast<uint8_t>(gmul(a0,0x09) ^ gmul(a1,0x0e) ^ gmul(a2,0x0b) ^ gmul(a3,0x0d));
        s[4*c+2] = static_cast<uint8_t>(gmul(a0,0x0d) ^ gmul(a1,0x09) ^ gmul(a2,0x0e) ^ gmul(a3,0x0b));
        s[4*c+3] = static_cast<uint8_t>(gmul(a0,0x0b) ^ gmul(a1,0x0d) ^ gmul(a2,0x09) ^ gmul(a3,0x0e));
      }
    }
  }
  std::memcpy(out, s, 16);
}
}  // namespace mock_aes

inline int aes_encrypt_key(const unsigned char *key, int len, aes_encrypt_ctx *ctx)
{
  return mock_aes::expandKey(key, static_cast<unsigned>(len), ctx->rk, &ctx->rounds);
}
inline int aes_decrypt_key(const unsigned char *key, int len, aes_decrypt_ctx *ctx)
{
  return mock_aes::expandKey(key, static_cast<unsigned>(len), ctx->rk, &ctx->rounds);
}
inline int aes_encrypt_cbc(const unsigned char *in, const unsigned char iv[16], unsigned num_blk,
                           unsigned char *out, const aes_encrypt_ctx *ctx)
{
  uint8_t chain[16];
  std::memcpy(chain, iv, 16);
  for (unsigned b = 0; b < num_blk; ++b) {
    uint8_t x[16];
    for (int i = 0; i < 16; ++i) x[i] = static_cast<uint8_t>(in[16 * b + i] ^ chain[i]);
    mock_aes::encBlock(x, chain, ctx);
    std::memcpy(out + 16 * b, chain, 16);
  }
  return 0;
}
inline int aes_decrypt_cbc(const unsigned char *in, const unsigned char iv[16], unsigned num_blk,
                           unsigned char *out, const aes_decrypt_ctx *ctx)
{
  uint8_t chain[16];
  std::memcpy(chain, iv, 16);
  for (unsigned b = 0; b < num_blk; ++b) {
    uint8_t curIn[16], dec[16];
    std::memcpy(curIn, in + 16 * b, 16);
    mock_aes::decBlock(curIn, dec, ctx);
    for (int i = 0; i < 16; ++i) out[16 * b + i] = static_cast<unsigned char>(dec[i] ^ chain[i]);
    std::memcpy(chain, curIn, 16);
  }
  return 0;
}
