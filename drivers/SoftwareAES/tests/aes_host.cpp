// SPDX-License-Identifier: BSD-2-Clause-Patent
// Build: c++ -std=c++20 -O1 -g -UNDEBUG -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer -I.. -Istubs aes_host.cpp -o /tmp/aes_host && /tmp/aes_host

#include <cassert>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "../NativeAES.cpp"

// Out-of-line vtable stubs for IOAESAccelerator base virtual methods declared in OriginalAESABI.h.
bool IOAESAccelerator::start(IOService *p)
{
  (void)originalFields;
  return IOService::start(p);
}
IOWorkLoop *IOAESAccelerator::getWorkLoop() const { return IOService::getWorkLoop(); }
IOReturn IOAESAccelerator::callPlatformFunction(const OSSymbol *n, bool w, void *a, void *b, void *c, void *d)
{
  return IOService::callPlatformFunction(n, w, a, b, c, d);
}
const char *IOAESAccelerator::getAlgorithmName() { return "IOAESAccelerator"; }
IOReturn IOAESAccelerator::performAES(void *, void *, task_t, unsigned long long, IOAESIV *,
                                      IOAESOperation, IOAESKeyData *, IOAESCompletion, void *)
{
  return kIOReturnUnsupported;
}
IOReturn IOAESAccelerator::performAES(IOMemoryDescriptor *, IOMemoryDescriptor *, unsigned long long,
                                      IOAESIV *, IOAESOperation, IOAESKeyData *, unsigned long long,
                                      unsigned long long, IOAESCompletion, void *)
{
  return kIOReturnUnsupported;
}
bool IOAESAccelerator::isKeySupported(unsigned) { return false; }
unsigned IOAESAccelerator::getSupportedOptions() { return 0; }
IOReturn IOAESAccelerator::performAESQuantum(IOAESAcceleratorCommand *) { return kIOReturnUnsupported; }
void IOAESAccelerator::completeAESQuantum(IOAESAcceleratorCommand *) {}
IOReturn IOAESAccelerator::performImmediateAES(IOAESAcceleratorCommand *) { return kIOReturnUnsupported; }
void IOAESAccelerator::disableHardwareKey(unsigned) {}
void IOAESAccelerator::createSpecialKeys() {}
IOReturn IOAESAccelerator::_queueLocked(IOAESAcceleratorCommand *) { return kIOReturnUnsupported; }
void IOAESAccelerator::_startCommand() {}
void IOAESAccelerator::_completeAES(IOAESAcceleratorCommand *) {}

namespace {

void setChipId(uint64_t chip)
{
  gMockChosenPresent = true;
  gMockChipIdPresent = true;
  gMockChipIdData.bytes.resize(sizeof(chip));
  std::memcpy(gMockChipIdData.bytes.data(), &chip, sizeof(chip));
}

void resetGlobals()
{
  native_aes_kat_status = 0;
  native_aes_registered = 0;
  native_aes_interface_status = 0;
  native_aes_completed = 0;
  native_aes_unsupported_key = 0;
  native_aes_fairplay_key_uses = 0;
  native_aes_fp_0x899_uses = 0;
  native_aes_fp_0x89c_uses = 0;
  native_aes_fp_0x89d_uses = 0;
  native_aes_nonce_key_uses = 0;
  native_aes_last_unsupported_selector = 0;
  gMockFailMallocOver4k = false;
  g_crypto_funcs = &gDefaultCryptoFuncs;
  setChipId(0x0123456789abcdefULL);
}

void testStartAndKat()
{
  resetGlobals();
  // Missing corecrypto dispatch table fails start cleanly.
  g_crypto_funcs = nullptr;
  {
    NativeAES broken;
    assert(!broken.start(nullptr));
  }
  g_crypto_funcs = &gDefaultCryptoFuncs;

  NativeAES aes;
  assert(aes.start(nullptr));
  assert(native_aes_kat_status == 1);
  assert(native_aes_interface_status == 1);
  assert(native_aes_registered == 1);
  assert(aes.hasSoftwareKeysOnly());
  assert(aes.isRegisteredService());
  assert(std::strcmp(aes.getAlgorithmName(), "AES-CBC") == 0);
  assert(aes.getSupportedOptions() == 1);
  assert(gRegisteredSysctlOid != nullptr);
  assert(std::strcmp(gRegisteredSysctlOid->oid_name, "piano_fairplay_diag") == 0);

  // Second instance does not re-register the global sysctl OID.
  const unsigned regBefore = gSysctlRegisterCount;
  NativeAES aes2;
  assert(aes2.start(nullptr));
  assert(gSysctlRegisterCount == regBefore);
}

void testDerivedSelectorsAndFairPlayDiag()
{
  resetGlobals();
  NativeAES aes;
  assert(aes.start(nullptr));
  const uint32_t baseCompleted = native_aes_completed;

  const uint32_t derivedSels[4] = {0x899u, 0x89cu, 0x89du, 0x8a4u};
  std::vector<std::vector<uint8_t>> ciphertexts;
  uint8_t plain[48];
  for (size_t i = 0; i < sizeof(plain); ++i) plain[i] = static_cast<uint8_t>(0xa5u ^ (i * 7u));

  for (uint32_t sel : derivedSels) {
    assert(aes.isKeySupported(sel));
    // 128-bit UID-derived selectors succeed and leave caller IOAESKeyData intact.
    {
      IOAESKeyData k{};
      k.bits = 128u;
      k.selector = sel;
      IOAESIV iv{};
      for (unsigned i = 0; i < 16; ++i) iv.bytes[i] = static_cast<unsigned char>(i + 1);
      std::vector<uint8_t> ct(sizeof(plain), 0), rt(sizeof(plain), 0);
      assert(aes.performAES(plain, ct.data(), kernel_task, sizeof(plain), &iv, IOAESEncrypt, &k, nullptr, nullptr) ==
             kIOReturnSuccess);
      assert(k.selector == sel);
      for (unsigned char b : k.bytes) assert(b == 0);
      ciphertexts.push_back(ct);

      for (unsigned i = 0; i < 16; ++i) iv.bytes[i] = static_cast<unsigned char>(i + 1);
      assert(aes.performAES(ct.data(), rt.data(), kernel_task, sizeof(plain), &iv, IOAESDecrypt, &k, nullptr, nullptr) ==
             kIOReturnSuccess);
      assert(std::memcmp(rt.data(), plain, sizeof(plain)) == 0);
    }
    // 192-bit and 256-bit requests on 128-bit UID-derived selectors are rejected with kIOReturnUnsupported.
    for (uint32_t badBits : {192u, 256u}) {
      IOAESKeyData k{};
      k.bits = badBits;
      k.selector = sel;
      IOAESIV iv{};
      uint8_t out[16]{};
      assert(aes.performAES(plain, out, kernel_task, 16, &iv, IOAESEncrypt, &k, nullptr, nullptr) ==
             kIOReturnUnsupported);
      assert(native_aes_last_unsupported_selector == sel);
    }
  }

  // Domain separation: all four selectors produce distinct ciphertexts for identical plaintext/IV.
  assert(ciphertexts.size() == 4);
  for (size_t i = 0; i < ciphertexts.size(); ++i)
    for (size_t j = i + 1; j < ciphertexts.size(); ++j)
      assert(ciphertexts[i] != ciphertexts[j]);

  // Chip-ID binding: changing unique-chip-id changes derived key.
  setChipId(0xfedcba9876543210ULL);
  {
    IOAESKeyData k{};
    k.bits = 128u;
    k.selector = 0x899u;
    IOAESIV iv{};
    for (unsigned i = 0; i < 16; ++i) iv.bytes[i] = static_cast<unsigned char>(i + 1);
    std::vector<uint8_t> otherCt(sizeof(plain), 0);
    assert(aes.performAES(plain, otherCt.data(), kernel_task, sizeof(plain), &iv, IOAESEncrypt, &k, nullptr, nullptr) ==
           kIOReturnSuccess);
    assert(otherCt != ciphertexts[0]);
  }

  // Missing or zero /chosen/unique-chip-id refuses derived selectors cleanly while software selector 0 still works.
  setChipId(0);
  for (uint32_t sel : derivedSels) {
    assert(!aes.isKeySupported(sel));
    IOAESKeyData k{};
    k.bits = 128;
    k.selector = sel;
    IOAESIV iv{};
    uint8_t out[16]{};
    assert(aes.performAES(plain, out, kernel_task, 16, &iv, IOAESEncrypt, &k, nullptr, nullptr) == kIOReturnUnsupported);
    assert(native_aes_last_unsupported_selector == sel);
  }
  assert(aes.isKeySupported(0));
  setChipId(0x0123456789abcdefULL);

  // Shared GID / DKEY / wrapped-bit / unknown selectors and bad operations are rejected and counted.
  for (uint32_t badSel : {0x8a1u, 0xbb8u, 0xc1cu, 0x80000899u}) {
    assert(!aes.isKeySupported(badSel));
    IOAESKeyData k{};
    k.bits = 128;
    k.selector = badSel;
    IOAESIV iv{};
    uint8_t out[16]{};
    assert(aes.performAES(plain, out, kernel_task, 16, &iv, IOAESEncrypt, &k, nullptr, nullptr) == kIOReturnUnsupported);
    assert(native_aes_last_unsupported_selector == badSel);
  }
  {
    IOAESKeyData k{};
    k.bits = 128;
    k.selector = 0;
    IOAESIV iv{};
    uint8_t out[16]{};
    assert(aes.performAES(plain, out, kernel_task, 16, &iv, static_cast<IOAESOperation>(99), &k, nullptr, nullptr) ==
           kIOReturnUnsupported);
  }

  assert(native_aes_fp_0x899_uses == 3);
  assert(native_aes_fp_0x89c_uses == 2);
  assert(native_aes_fp_0x89d_uses == 2);
  assert(native_aes_fairplay_key_uses == 7);
  assert(native_aes_nonce_key_uses == 2);
  assert(native_aes_completed == baseCompleted + 9);

  sysctl_req req;
  assert(gRegisteredSysctlOid->oid_handler(gRegisteredSysctlOid, nullptr, 0, &req) == 0);
  assert(req.out.find("aes_reg=1") != std::string::npos);
  assert(req.out.find("fp_0x899=3") != std::string::npos);
  assert(req.out.find("fp_total=7") != std::string::npos);
  assert(req.out.find("nonce_0x8a4=2") != std::string::npos);
  assert(req.out.find("last_unsup=0x80000899") != std::string::npos);
}

void testMultiChunkOverlapAndErrorPaths()
{
  resetGlobals();
  NativeAES aes;
  assert(aes.start(nullptr));

  constexpr size_t kPayLen = 10240;  // 2.5 x 4096-byte chunks (640 AES blocks)
  std::vector<uint8_t> plain(kPayLen), refCt(kPayLen);
  for (size_t i = 0; i < kPayLen; ++i) plain[i] = static_cast<uint8_t>((i * 131u + 17u) & 0xffu);

  IOAESKeyData key{};
  key.bits = 256;
  for (unsigned i = 0; i < 32; ++i) key.bytes[i] = static_cast<unsigned char>(0x10u + i);

  const auto makeIv = []() {
    IOAESIV iv{};
    for (unsigned i = 0; i < 16; ++i) iv.bytes[i] = static_cast<unsigned char>(0xe0u + i);
    return iv;
  };

  // Compute non-overlapping multi-chunk reference ciphertext + final IV.
  IOAESIV refIv = makeIv();
  assert(aes.performAES(plain.data(), refCt.data(), kernel_task, kPayLen, &refIv, IOAESEncrypt, &key, nullptr, nullptr) ==
         kIOReturnSuccess);

  // Test forward overlap, exact in-place, and backward overlap on BOTH IOMemoryDescriptor(input == output)
  // and raw pointer performAES(void *, void *, ...) across 4096-byte chunk boundaries!
  const size_t shifts[] = {0, 16, 4080, 4096, 4112, 8192};
  for (size_t shift : shifts) {
    // 1. Forward shift (inputOffset = 32, outputOffset = 32 + shift) via shared IOBufferMemoryDescriptor.
    const size_t arenaBytes = 64 + kPayLen + shift;
    IOBufferMemoryDescriptor *arena = IOBufferMemoryDescriptor::withCapacity(arenaBytes, kIODirectionInOut);
    std::memset(arena->storage.data(), 0x5a, arenaBytes);
    std::memcpy(arena->storage.data() + 32, plain.data(), kPayLen);
    IOAESIV iv = makeIv();
    assert(aes.performAES(arena, arena, kPayLen, &iv, IOAESEncrypt, &key, 32, 32 + shift, nullptr, nullptr) ==
           kIOReturnSuccess);
    assert(arena->prepared == arena->completed);
    assert(std::memcmp(arena->storage.data() + 32 + shift, refCt.data(), kPayLen) == 0);
    assert(std::memcmp(iv.bytes, refIv.bytes, 16) == 0);
    // Sentinel bytes outside written window stay intact.
    for (size_t g = 0; g < 32; ++g) assert(arena->storage[g] == 0x5au);
    for (size_t g = 32 + shift + kPayLen; g < arenaBytes; ++g) assert(arena->storage[g] == 0x5au);

    // Now decrypt forward-shifted again if room, or backward-shifted back to offset 32!
    iv = makeIv();
    assert(aes.performAES(arena, arena, kPayLen, &iv, IOAESDecrypt, &key, 32 + shift, 32, nullptr, nullptr) ==
           kIOReturnSuccess);
    assert(std::memcmp(arena->storage.data() + 32, plain.data(), kPayLen) == 0);
    arena->release();

    // 2. Forward & backward overlap via raw pointer performAES(void *in, void *out, ...).
    std::vector<uint8_t> rawBuf(arenaBytes, 0xa5);
    std::memcpy(rawBuf.data() + 16, plain.data(), kPayLen);
    iv = makeIv();
    assert(aes.performAES(rawBuf.data() + 16, rawBuf.data() + 16 + shift, kernel_task, kPayLen, &iv,
                          IOAESEncrypt, &key, nullptr, nullptr) == kIOReturnSuccess);
    assert(std::memcmp(rawBuf.data() + 16 + shift, refCt.data(), kPayLen) == 0);
    iv = makeIv();
    assert(aes.performAES(rawBuf.data() + 16 + shift, rawBuf.data() + 16, kernel_task, kPayLen, &iv,
                          IOAESDecrypt, &key, nullptr, nullptr) == kIOReturnSuccess);
    assert(std::memcmp(rawBuf.data() + 16, plain.data(), kPayLen) == 0);
  }

  // Error & boundary validation paths.
  IOBufferMemoryDescriptor *d = IOBufferMemoryDescriptor::withCapacity(8192, kIODirectionInOut);
  IOAESIV iv = makeIv();
  assert(aes.performAES(nullptr, d, 16, &iv, IOAESEncrypt, &key, 0, 0, nullptr, nullptr) == kIOReturnBadArgument);
  assert(aes.performAES(d, d, 0, &iv, IOAESEncrypt, &key, 0, 0, nullptr, nullptr) == kIOReturnBadArgument);
  assert(aes.performAES(d, d, 15, &iv, IOAESEncrypt, &key, 0, 0, nullptr, nullptr) == kIOReturnBadArgument);
  assert(aes.performAES(d, d, 4096, &iv, IOAESEncrypt, &key, 4097, 0, nullptr, nullptr) == kIOReturnBadArgument);

  gMockFailMallocOver4k = true;
  assert(aes.performAES(d, d, 4112, &iv, IOAESEncrypt, &key, 0, 16, nullptr, nullptr) == kIOReturnNoMemory);
  gMockFailMallocOver4k = false;

  d->failPrepare = kIOReturnNoMemory;
  assert(aes.performAES(d, d, 64, &iv, IOAESEncrypt, &key, 0, 0, nullptr, nullptr) == kIOReturnNoMemory);
  d->failPrepare = kIOReturnSuccess;

  d->failRead = true;
  int cbStatus = 0;
  unsigned cbCount = 0;
  auto cb = [](void *ctx, int st) {
    auto *p = static_cast<std::pair<unsigned, int> *>(ctx);
    ++p->first;
    p->second = st;
  };
  std::pair<unsigned, int> cbCtx{0, 0};
  assert(aes.performAES(d, d, 64, &iv, IOAESEncrypt, &key, 0, 0, cb, &cbCtx) == kIOReturnSuccess);
  assert(cbCtx.first == 1 && cbCtx.second == kIOReturnIOError);
  assert(d->prepared == d->completed);
  (void)cbStatus;
  (void)cbCount;
  d->release();
}

}  // namespace

int main()
{
  testStartAndKat();
  testDerivedSelectorsAndFairPlayDiag();
  testMultiChunkOverlapAndErrorPaths();
  std::puts("PASS SoftwareAES host tests (NIST KAT 128/192/256, UID1 derived selectors, FairPlay sysctl, multi-chunk overlap)");
  return 0;
}
