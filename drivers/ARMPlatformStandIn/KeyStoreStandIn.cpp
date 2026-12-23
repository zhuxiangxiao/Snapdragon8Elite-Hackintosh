// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, NativeKeyStoreEvents contributors. All rights reserved.
//
// Software-keyed AppleKeyStore stand-in combining piano-macos's verified auth/RefKey paths with
// UniXNU/AppleKeyStoreState's capability policy and UserBagStore lifecycle.
// Provides the device/system keybag (handles 0 and -3) and deterministic per-UID software keybags
// (UID >= 500, handles -uid and session alias -2) for secd and applekeystored (user.kb create/save/
// load/set_system/unlock/lock/unload), plus AppleKeyStore RefKey (sel=43) AEAD operations and
// grace-period config (sel=31). When piano-aks-ui=1 is set, exposes read-only system state and
// per-user NotFound lock state (handle <= -500) so Control Center and LocalAuthenticationCore stay
// functional alongside OpenDirectory / acm_fastsim=1 without a hardware SEP keybag.
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#ifndef PIANO_AKS_HOST_STUBS
#include <libkern/copyio.h>
#endif
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSData.h>
#include <libkern/crypto/sha2.h>
#include <string.h>
#include <sys/errno.h>
#include <sys/kauth.h>
#include <sys/random.h>
#include <sys/sysctl.h>

#include "SoftAksKem.h"

SYSCTL_DECL(_machdep);

extern "C" boolean_t PE_parse_boot_argn(const char *arg_string, void *arg_ptr, int max_arg);

namespace {
constexpr uint32_t kSelCreateBag = 2, kSelSaveBag = 3, kSelUnloadBag = 4, kSelSetSystem = 5, kSelLoadBag = 6;
constexpr uint32_t kSelLockState = 7, kSelLockDevice = 8, kSelUnlockDevice = 9, kSelWrapKey = 10, kSelUnwrapKey = 11;
constexpr uint32_t kSelUnlockBag = 12, kSelLockBag = 13, kSelGetSystem = 14, kSelGetConfiguration = 15, kSelDeviceState = 17;
constexpr uint32_t kSelBagUuid = 23, kSelSetConfig = 30, kSelGetConfig = 31, kSelLockDeviceNow = 32;
constexpr uint32_t kSelExtendedDeviceState = 35, kSelGeneration = 40, kSelRefKeyOp = 43;
constexpr uint32_t kSelFvNewVek = 74, kSelFvVerify = 75, kSelFvNewKek = 76, kSelFvRewrap = 77;
constexpr uint32_t kSelFvGetSize = 78, kSelFvSetProtection = 84, kSelFvGetBlobState = 85, kSelCacheFlow = 160;
constexpr uint64_t kFvOpSidpStatus = 0x1a;
// DER SEQUENCE(0x17){ OCTET STRING(0x15) } of 21 zero bytes: unprovisioned SIDP status (provisioned=0, initialized=0).
constexpr uint8_t kFvSidpStatusReply[25] = {0x30, 0x17, 0x04, 0x15};

constexpr size_t kMinChipIdBytes = 8, kTagBytes = 8, kMaxKeyBytes = 512, kUserBlobBytes = 24;
constexpr size_t kMaxRefKeyBytes = 65536, kRefKeyNonceBytes = 16, kRefKeyMacBytes = 16;
constexpr size_t kRefKeyOverhead = kRefKeyNonceBytes + kRefKeyMacBytes;
constexpr uint64_t kSystemHandle = 0, kLockedState = 1, kUnlockedSinceBoot = 4;
constexpr uint32_t kStateFlags = 4, kUnlockedState = 0, kMinUserUid = 500;
constexpr int32_t kStagingHandle = 1, kSessionHandle = -2;
constexpr IOReturn kAksError = static_cast<IOReturn>(0xe00002bc);
constexpr IOReturn kAksUnsupported = static_cast<IOReturn>(0xe00002c7);
constexpr IOReturn kAksAuthError = static_cast<IOReturn>(0xe00002ce);
constexpr IOReturn kAksUnsupportedMode = static_cast<IOReturn>(0xe00002e6);
#ifndef kIOReturnNotFound
constexpr IOReturn kAksNotFound = static_cast<IOReturn>(0xe00002f0);
#else
constexpr IOReturn kAksNotFound = kIOReturnNotFound;
#endif

constexpr int64_t kRefKeyTypeSym = 1, kRefKeyTypeEcP256 = 4, kRefKeyTypePkaP256 = 5;
constexpr bool isEcP256KeyType(int64_t kt)
{
    return kt == kRefKeyTypeEcP256 || kt == kRefKeyTypePkaP256;
}
constexpr bool isKemKeyType(int64_t kt)
{
    return softaks::kem::isKemKeyType(kt);
}
constexpr size_t kP256KeyBytes = 32, kP256MaxDerSigBytes = 72;
#if defined(__GNUC__) || defined(__clang__)
#define PIANO_AKS_NOINLINE __attribute__((noinline))
#else
#define PIANO_AKS_NOINLINE
#endif

constexpr uint32_t kCapState        = 1u << 0;  // read-only system keybag state
constexpr uint32_t kCapKeys         = 1u << 1;  // wrap/unwrap keys, RefKey, and own session/user keybag crypto
constexpr uint32_t kCapBags         = 1u << 2;  // create/save/load/set_system/unlock/lock/unload user keybags
constexpr uint32_t kCapRefKey       = 1u << 3;  // scoped CryptoTokenKit (ctkd / com.apple.setoken) RefKey sel=43 only
constexpr uint32_t kCapFileVault    = 1u << 4;  // com.apple.keystore.filevault: FV blob selectors 74..78/84/85
constexpr uint32_t kCapDevice       = 1u << 5;  // com.apple.keystore.device: device lock/config selectors
constexpr uint32_t kCapDomainSelect = 1u << 6;  // com.apple.keystore.domain.select: console-domain verifier
constexpr uint32_t kCapConfig       = 1u << 7;  // com.apple.keystore.config.set: configuration writes

struct ClientRule {
    const char *entitlement;
    const char *requiredAlso;
    bool requireAdmin;
    uint32_t caps;
};

constexpr ClientRule kClientPolicy[] = {
    {"com.apple.keystore.access-keychain-keys", nullptr, false, kCapState | kCapKeys},
    {"com.apple.keystore.domain.select", "com.apple.keystore.config.set.user_uuid", true, kCapState | kCapBags},
    {"com.apple.BluetoothServices", nullptr, true, kCapState},
    {"com.apple.keystore.info", nullptr, false, kCapState},
    {"com.apple.keystore.filevault", nullptr, true, kCapState | kCapFileVault},
    {"com.apple.keystore.device", nullptr, false, kCapState | kCapDevice},
    {"com.apple.keystore.domain.select", nullptr, true, kCapDomainSelect},
    {"com.apple.keystore.config.set", nullptr, false, kCapConfig},
};

volatile uint32_t gAksAuthMode = 1;
volatile uint32_t gAksSysctlRegistered = 0;
volatile uint32_t gAuthLogCount = 0;
volatile uint32_t gSecdLogCount = 0;
volatile uint32_t gConfigLogCount = 0;
volatile uint32_t gRefKeyLogCount = 0;
volatile uint32_t gUnknownSelLogCount = 0;
volatile uint32_t gEcoLogCount = 0;
volatile uint32_t gSeTokenLogCount = 0;
volatile uint32_t gSeTokenRefKeyErrLogCount = 0;
volatile uint32_t gRefuseLogCount = 0;
struct sysctl_oid gOidAksAuth;

int sysctlAksAuth(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req)
{
    int v = static_cast<int>(__atomic_load_n(&gAksAuthMode, __ATOMIC_ACQUIRE));
    const int err = sysctl_handle_int(oidp, &v, 0, req);
    if (err || !req->newptr)
        return err;
    if (v < 0 || v > 5)
        return EINVAL;
    __atomic_store_n(&gAksAuthMode, static_cast<uint32_t>(v), __ATOMIC_RELEASE);
    IOLog("AppleKeyStore: machdep.piano_aks_auth=%d\n", v);
    return 0;
}

void wipe(void *buf, size_t n)
{
    volatile uint8_t *p = static_cast<volatile uint8_t *>(buf);
    for (size_t i = 0; i < n; ++i)
        p[i] = 0;
}

void putLe32(uint8_t out[4], uint32_t v)
{
    out[0] = static_cast<uint8_t>(v & 0xff);
    out[1] = static_cast<uint8_t>((v >> 8) & 0xff);
    out[2] = static_cast<uint8_t>((v >> 16) & 0xff);
    out[3] = static_cast<uint8_t>((v >> 24) & 0xff);
}

uint32_t getLe32(const uint8_t in[4])
{
    return static_cast<uint32_t>(in[0]) | (static_cast<uint32_t>(in[1]) << 8) |
           (static_cast<uint32_t>(in[2]) << 16) | (static_cast<uint32_t>(in[3]) << 24);
}

void putLe64(uint8_t out[8], uint64_t v)
{
    for (int i = 0; i < 8; ++i)
        out[i] = static_cast<uint8_t>((v >> (8 * i)) & 0xff);
}

struct KeyBytes {
    uint8_t data[SHA256_DIGEST_LENGTH] = {};
    ~KeyBytes() { wipe(data, sizeof(data)); }
};

struct ScopedDataBuf {
    uint8_t *ptr = nullptr;
    size_t size = 0;

    ScopedDataBuf() = default;
    ~ScopedDataBuf() { reset(); }
    ScopedDataBuf(const ScopedDataBuf &) = delete;
    ScopedDataBuf &operator=(const ScopedDataBuf &) = delete;
    ScopedDataBuf(ScopedDataBuf &&o) noexcept : ptr(o.ptr), size(o.size)
    {
        o.ptr = nullptr;
        o.size = 0;
    }
    ScopedDataBuf &operator=(ScopedDataBuf &&o) noexcept
    {
        if (this != &o) {
            reset();
            ptr = o.ptr;
            size = o.size;
            o.ptr = nullptr;
            o.size = 0;
        }
        return *this;
    }

    void reset()
    {
        if (ptr) {
            wipe(ptr, size);
            IOFreeData(ptr, size);
            ptr = nullptr;
            size = 0;
        }
    }

    bool alloc(size_t sz)
    {
        reset();
        if (sz == 0)
            return true;
        void *p = IOMallocData(sz);
        if (!p)
            return false;
        ptr = static_cast<uint8_t *>(p);
        size = sz;
        return true;
    }
};

bool normHandle(uint64_t raw, int32_t &out)
{
    const uint64_t hi = raw >> 32;
    if (hi != 0 && hi != 0xffffffffULL)
        return false;
    out = static_cast<int32_t>(static_cast<uint32_t>(raw));
    return !(hi == 0xffffffffULL && out >= 0);
}

bool isSystemBag(uint64_t raw)
{
    int32_t h = 0;
    return normHandle(raw, h) && (h == 0 || h == -3);
}

bool isPerUserUidBag(uint64_t raw)
{
    int32_t h = 0;
    return normHandle(raw, h) ? (h <= -500) : (static_cast<int32_t>(raw) <= -500);
}

size_t readUniqueChipId(uint8_t *out, size_t capacity)
{
    IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
    OSData *data = chosen ? OSDynamicCast(OSData, chosen->getProperty("unique-chip-id")) : nullptr;
    size_t len = data ? data->getLength() : 0;
    const uint8_t *bytes = len ? static_cast<const uint8_t *>(data->getBytesNoCopy()) : nullptr;
    uint8_t nonZero = 0;
    if (bytes && len >= kMinChipIdBytes && len <= capacity) {
        for (size_t i = 0; i < len; ++i) {
            out[i] = bytes[i];
            nonZero |= bytes[i];
        }
    } else {
        len = 0;
    }
    if (chosen)
        chosen->release();
    return nonZero ? len : 0;
}

bool deviceKey(uint8_t key[SHA256_DIGEST_LENGTH])
{
    uint8_t id[32];
    size_t n = readUniqueChipId(id, sizeof(id));
    if (!n)
        return false;
    static const char kDomain[] = "UniXNU AppleKeyStore v1";
    SHA256_CTX ctx;
    SHA256_Init(&ctx);
    SHA256_Update(&ctx, kDomain, sizeof(kDomain) - 1);
    SHA256_Update(&ctx, id, n);
    SHA256_Final(key, &ctx);
    wipe(id, sizeof(id));
    wipe(&ctx, sizeof(ctx));
    return true;
}

bool userBagUuid(uint32_t uid, uint8_t uuid[16])
{
    uint8_t dev[SHA256_DIGEST_LENGTH], digest[SHA256_DIGEST_LENGTH], ule[4];
    if (!deviceKey(dev))
        return false;
    const uint8_t label = 'V';
    putLe32(ule, uid);
    SHA256_CTX ctx;
    SHA256_Init(&ctx);
    SHA256_Update(&ctx, dev, sizeof(dev));
    SHA256_Update(&ctx, &label, 1);
    SHA256_Update(&ctx, ule, sizeof(ule));
    SHA256_Final(digest, &ctx);
    memcpy(uuid, digest, 16);
    wipe(dev, sizeof(dev));
    wipe(digest, sizeof(digest));
    wipe(&ctx, sizeof(ctx));
    return true;
}

bool userClassKey(uint32_t uid, uint32_t keyclass, uint8_t key[SHA256_DIGEST_LENGTH])
{
    uint8_t dev[SHA256_DIGEST_LENGTH], uuid[16], ule[4], cle[4];
    if (!deviceKey(dev) || !userBagUuid(uid, uuid)) {
        wipe(dev, sizeof(dev));
        return false;
    }
    const uint8_t label = 'K';
    putLe32(ule, uid);
    putLe32(cle, keyclass);
    SHA256_CTX ctx;
    SHA256_Init(&ctx);
    SHA256_Update(&ctx, dev, sizeof(dev));
    SHA256_Update(&ctx, &label, 1);
    SHA256_Update(&ctx, ule, sizeof(ule));
    SHA256_Update(&ctx, uuid, sizeof(uuid));
    SHA256_Update(&ctx, cle, sizeof(cle));
    SHA256_Final(key, &ctx);
    wipe(dev, sizeof(dev));
    wipe(uuid, sizeof(uuid));
    wipe(&ctx, sizeof(ctx));
    return true;
}

bool encodeUserBlob(uint32_t uid, uint8_t blob[kUserBlobBytes])
{
    uint8_t dev[SHA256_DIGEST_LENGTH], digest[SHA256_DIGEST_LENGTH];
    if (!deviceKey(dev))
        return false;
    memcpy(blob, "UKB2", 4);
    putLe32(blob + 4, 1);
    putLe32(blob + 8, uid);
    putLe32(blob + 12, 0);
    const uint8_t label = 'B';
    SHA256_CTX ctx;
    SHA256_Init(&ctx);
    SHA256_Update(&ctx, dev, sizeof(dev));
    SHA256_Update(&ctx, &label, 1);
    SHA256_Update(&ctx, blob, 16);
    SHA256_Final(digest, &ctx);
    memcpy(blob + 16, digest, kTagBytes);
    wipe(dev, sizeof(dev));
    wipe(digest, sizeof(digest));
    wipe(&ctx, sizeof(ctx));
    return true;
}

bool decodeUserBlob(const uint8_t *blob, size_t len, uint32_t &uidOut)
{
    if (!blob || len != kUserBlobBytes || memcmp(blob, "UKB2", 4) != 0 ||
        getLe32(blob + 4) != 1 || getLe32(blob + 12) != 0)
        return false;
    const uint32_t uid = getLe32(blob + 8);
    if (uid != 0 && uid < kMinUserUid)
        return false;
    uint8_t expected[kUserBlobBytes];
    if (!encodeUserBlob(uid, expected))
        return false;
    uint8_t diff = 0;
    for (size_t i = 16; i < kUserBlobBytes; ++i)
        diff |= static_cast<uint8_t>(expected[i] ^ blob[i]);
    wipe(expected, sizeof(expected));
    if (diff)
        return false;
    uidOut = uid;
    return true;
}

class UserBagStore {
    struct Node {
        uint32_t uid;
        bool registered;
        bool unlocked;
        Node *next;
    };
    struct Staging {
        bool active;
        bool unlocked;
        uint32_t uid;
    };
    IOLock *fLock = nullptr;
    Node *fHead = nullptr;
    Staging fStaging{false, false, 0};
    // r8 -25308: per-boot login-unlock seed. Recorded ONLY when the staged bag (createBag/SetSystem
    // or UnlockBag) is actually unlocked for a uid >= kMinUserUid; cleared by LockBag/UnloadBag of
    // that uid. Never global: other uids and system bag are unaffected.
    uint32_t fLoginUid = 0;
    bool fLoginUnlocked = false;

    bool seedFor(uint32_t uid) const { return fLoginUnlocked && uid >= kMinUserUid && fLoginUid == uid; }

    void noteLoginLocked(uint32_t uid, bool unlocked)
    {
        if (uid < kMinUserUid)
            return;
        if (unlocked) {
            fLoginUid = uid;
            fLoginUnlocked = true;
        } else if (fLoginUid == uid) {
            fLoginUnlocked = false;
        }
    }

    Node *findLocked(uint32_t uid) const
    {
        for (Node *n = fHead; n; n = n->next) {
            if (n->uid == uid)
                return n;
        }
        return nullptr;
    }

    Node *ensureLocked(uint32_t uid, bool defaultUnlocked)
    {
        if (Node *n = findLocked(uid))
            return n;
        Node *n = static_cast<Node *>(IOMallocZero(sizeof(Node)));
        if (!n)
            return nullptr;
        n->uid = uid;
        n->registered = false;
        n->unlocked = defaultUnlocked || seedFor(uid);
        n->next = fHead;
        fHead = n;
        return n;
    }

public:
    bool init()
    {
        fLock = IOLockAlloc();
        return fLock != nullptr;
    }

    void destroy()
    {
        if (!fLock)
            return;
        IOLockLock(fLock);
        Node *n = fHead;
        fHead = nullptr;
        fStaging = Staging{false, false, 0};
        fLoginUid = 0;
        fLoginUnlocked = false;
        IOLockUnlock(fLock);
        while (n) {
            Node *next = n->next;
            IOFree(n, sizeof(Node));
            n = next;
        }
        IOLockFree(fLock);
        fLock = nullptr;
    }

    bool ready() const { return fLock != nullptr; }

    IOReturn createBag(int32_t &handleOut)
    {
        if (!fLock)
            return kAksError;
        KeyBytes dev;
        if (!deviceKey(dev.data))
            return kAksError;
        IOLockLock(fLock);
        fStaging = Staging{true, true, 0};
        IOLockUnlock(fLock);
        handleOut = kStagingHandle;
        return kIOReturnSuccess;
    }

    IOReturn loadBag(const uint8_t *blob, size_t len, int32_t &handleOut)
    {
        if (!fLock)
            return kAksError;
        uint32_t uid = 0;
        if (!decodeUserBlob(blob, len, uid))
            return kAksError;
        IOLockLock(fLock);
        fStaging = Staging{true, false, uid};
        IOLockUnlock(fLock);
        handleOut = kStagingHandle;
        return kIOReturnSuccess;
    }

    IOReturn saveBag(uint64_t rawHandle, uint8_t blob[kUserBlobBytes])
    {
        int32_t h = 0;
        if (!fLock || !normHandle(rawHandle, h))
            return kAksError;
        uint32_t uid = 0;
        bool ok = false;
        IOLockLock(fLock);
        if (h == kStagingHandle) {
            ok = fStaging.active;
            uid = fStaging.uid;
        } else if (h < -3) {
            int64_t neg = -static_cast<int64_t>(h);
            if (neg >= kMinUserUid && neg <= 0x7fffffffLL) {
                Node *n = findLocked(static_cast<uint32_t>(neg));
                if (n && n->registered) {
                    ok = true;
                    uid = n->uid;
                }
            }
        }
        IOLockUnlock(fLock);
        if (!ok)
            return kAksError;
        return encodeUserBlob(uid, blob) ? kIOReturnSuccess : kAksError;
    }

    IOReturn setSystem(uint64_t rawHandle, uint64_t rawTarget, uint32_t callerUid)
    {
        int32_t h = 0, t = 0;
        if (!fLock || !normHandle(rawHandle, h) || !normHandle(rawTarget, t) || h != kStagingHandle)
            return kAksError;
        uint32_t uid = 0;
        if (t == 0)
            uid = 0;
        else if (t == -3)
            uid = callerUid;
        else if (t >= static_cast<int32_t>(kMinUserUid))
            uid = static_cast<uint32_t>(t);
        else
            return kAksError;
        IOLockLock(fLock);
        if (!fStaging.active || (uid != 0 && fStaging.uid != 0 && fStaging.uid != uid)) {
            IOLockUnlock(fLock);
            return kAksError;
        }
        IOReturn rc = kIOReturnSuccess;
        if (uid >= kMinUserUid) {
            Node *n = ensureLocked(uid, fStaging.unlocked);
            if (!n) {
                rc = kIOReturnNoMemory;
            } else {
                n->registered = true;
                n->unlocked = fStaging.unlocked || seedFor(uid);
                if (fStaging.unlocked)
                    noteLoginLocked(uid, true);
                fStaging.uid = uid;
            }
        }
        IOLockUnlock(fLock);
        return rc;
    }

    IOReturn unloadBag(uint64_t rawHandle)
    {
        int32_t h = 0;
        if (!fLock || !normHandle(rawHandle, h))
            return kAksError;
        bool ok = false;
        IOLockLock(fLock);
        if (h == kStagingHandle) {
            ok = fStaging.active;
            fStaging = Staging{false, false, 0};
        } else if (h < -3) {
            int64_t neg = -static_cast<int64_t>(h);
            if (neg >= kMinUserUid && neg <= 0x7fffffffLL) {
                if (Node *n = findLocked(static_cast<uint32_t>(neg)); n && n->registered) {
                    n->registered = false;
                    n->unlocked = false;
                    noteLoginLocked(n->uid, false);
                    ok = true;
                }
            }
        }
        IOLockUnlock(fLock);
        return ok ? kIOReturnSuccess : kAksError;
    }

    IOReturn setUnlocked(uint64_t rawHandle, bool unlocked)
    {
        int32_t h = 0;
        if (!fLock || !normHandle(rawHandle, h))
            return kAksError;
        IOReturn rc = kAksError;
        IOLockLock(fLock);
        if (h == kStagingHandle) {
            if (fStaging.active) {
                fStaging.unlocked = unlocked;
                if (fStaging.uid >= kMinUserUid) {
                    if (Node *n = ensureLocked(fStaging.uid, unlocked))
                        n->unlocked = unlocked;
                    noteLoginLocked(fStaging.uid, unlocked);
                }
                rc = kIOReturnSuccess;
            }
        } else if (h < -3) {
            int64_t neg = -static_cast<int64_t>(h);
            if (neg >= kMinUserUid && neg <= 0x7fffffffLL) {
                Node *n = ensureLocked(static_cast<uint32_t>(neg), unlocked);
                if (!n) {
                    rc = kIOReturnNoMemory;
                } else {
                    n->unlocked = unlocked;
                    noteLoginLocked(static_cast<uint32_t>(neg), unlocked);
                    rc = kIOReturnSuccess;
                }
            }
        }
        IOLockUnlock(fLock);
        return rc;
    }

    bool queryStaging(uint32_t &uidOut, bool &unlockedOut) const
    {
        if (!fLock)
            return false;
        IOLockLock(fLock);
        const bool ok = fStaging.active;
        if (ok) {
            uidOut = fStaging.uid;
            unlockedOut = fStaging.unlocked;
        }
        IOLockUnlock(fLock);
        return ok;
    }

    bool queryUser(uint32_t uid, bool requireRegistered, bool &unlockedOut) const
    {
        if (!fLock || uid < kMinUserUid)
            return false;
        IOLockLock(fLock);
        const Node *n = findLocked(uid);
        bool ok = false;
        if (requireRegistered) {
            if (n && n->registered) {
                unlockedOut = n->unlocked;
                ok = true;
            }
        } else {
            unlockedOut = n ? n->unlocked : true;
            ok = true;
        }
        IOLockUnlock(fLock);
        return ok;
    }
};

void wrapTag(const uint8_t key[SHA256_DIGEST_LENGTH], const uint8_t *plain, size_t n, uint8_t tag[kTagBytes])
{
    uint8_t digest[SHA256_DIGEST_LENGTH];
    const uint8_t label = 'T';
    SHA256_CTX ctx;
    SHA256_Init(&ctx);
    SHA256_Update(&ctx, key, SHA256_DIGEST_LENGTH);
    SHA256_Update(&ctx, &label, 1);
    SHA256_Update(&ctx, plain, n);
    SHA256_Final(digest, &ctx);
    memcpy(tag, digest, kTagBytes);
    wipe(digest, sizeof(digest));
}

void wrapStream(const uint8_t key[SHA256_DIGEST_LENGTH], const uint8_t tag[kTagBytes],
                const uint8_t *in, uint8_t *out, size_t n)
{
    const uint8_t label = 'S';
    uint8_t digest[SHA256_DIGEST_LENGTH];
    for (size_t at = 0; at < n; at += SHA256_DIGEST_LENGTH) {
        uint8_t counter[4] = {
            static_cast<uint8_t>(at >> 5), static_cast<uint8_t>(at >> 13),
            static_cast<uint8_t>(at >> 21), static_cast<uint8_t>(at >> 29),
        };
        SHA256_CTX ctx;
        SHA256_Init(&ctx);
        SHA256_Update(&ctx, key, SHA256_DIGEST_LENGTH);
        SHA256_Update(&ctx, &label, 1);
        SHA256_Update(&ctx, tag, kTagBytes);
        SHA256_Update(&ctx, counter, sizeof(counter));
        SHA256_Final(digest, &ctx);
        for (size_t i = 0; i < SHA256_DIGEST_LENGTH && at + i < n; ++i)
            out[at + i] = in[at + i] ^ digest[i];
    }
    wipe(digest, sizeof(digest));
}

IOReturn copyArgInput(IOExternalMethodArguments *args, uint8_t *fixedBuf, size_t maxBytes,
                      size_t &lenOut, ScopedDataBuf *scopedOut)
{
    lenOut = 0;
    if (scopedOut)
        scopedOut->reset();
    size_t len = 0;
    const void *rawPtr = nullptr;
    IOMemoryDescriptor *desc = args->structureInputDescriptor;
    if (desc) {
        const IOByteCount rawLen = desc->getLength();
        if (rawLen == 0 || rawLen > maxBytes)
            return kIOReturnBadArgument;
        len = static_cast<size_t>(rawLen);
    } else if (args->structureInput && args->structureInputSize > 0 && args->structureInputSize <= maxBytes) {
        len = static_cast<size_t>(args->structureInputSize);
        rawPtr = args->structureInput;
    } else {
        return kIOReturnBadArgument;
    }

    uint8_t *dst = fixedBuf;
    if (scopedOut) {
        if (!scopedOut->alloc(len))
            return kIOReturnNoMemory;
        dst = scopedOut->ptr;
    }
    if (desc) {
        const IOReturn rc = desc->prepare();
        if (rc != kIOReturnSuccess) {
            if (scopedOut)
                scopedOut->reset();
            return rc;
        }
        const IOByteCount got = desc->readBytes(0, dst, len);
        desc->complete();
        if (got != len) {
            if (scopedOut)
                scopedOut->reset();
            return kIOReturnVMError;
        }
    } else {
        memcpy(dst, rawPtr, len);
    }
    lenOut = len;
    return kIOReturnSuccess;
}

IOReturn readInputFixed(IOExternalMethodArguments *args, uint8_t *buf, size_t cap, size_t &outLen)
{
    return copyArgInput(args, buf, cap, outLen, nullptr);
}

IOReturn readInput(IOExternalMethodArguments *args, ScopedDataBuf &out, size_t maxBytes)
{
    size_t dummy = 0;
    return copyArgInput(args, nullptr, maxBytes, dummy, &out);
}

IOReturn writeOutput(IOExternalMethodArguments *args, const uint8_t *data, size_t n)
{
    if (args->structureOutputDescriptor) {
        if (n > args->structureOutputDescriptor->getLength() || n > 0xffffffffU)
            return kIOReturnNoSpace;
        if (n == 0) {
            args->structureOutputDescriptorSize = 0;
            return kIOReturnSuccess;
        }
        if (!data)
            return kIOReturnBadArgument;
        const IOReturn rc = args->structureOutputDescriptor->prepare();
        if (rc != kIOReturnSuccess)
            return rc;
        const IOByteCount written = args->structureOutputDescriptor->writeBytes(0, data, n);
        args->structureOutputDescriptor->complete();
        if (written != n)
            return kIOReturnVMError;
        args->structureOutputDescriptorSize = static_cast<uint32_t>(n);
        return kIOReturnSuccess;
    }
    if (n == 0) {
        args->structureOutputSize = 0;
        return kIOReturnSuccess;
    }
    if (!args->structureOutput || n > args->structureOutputSize)
        return kIOReturnNoSpace;
    if (!data)
        return kIOReturnBadArgument;
    memcpy(args->structureOutput, data, n);
    args->structureOutputSize = static_cast<uint32_t>(n);
    return kIOReturnSuccess;
}

struct DerTlv {
    uint8_t tag = 0;
    const uint8_t *hdr = nullptr;
    const uint8_t *val = nullptr;
    size_t valLen = 0;
    const uint8_t *next = nullptr;
};

bool parseDerTlv(const uint8_t *p, const uint8_t *end, DerTlv &out)
{
    if (!p || !end || p >= end)
        return false;
    const uint8_t *hdr = p;
    const uint8_t tag = *p++;
    if (p >= end)
        return false;
    const uint8_t lb = *p++;
    size_t len = 0;
    if ((lb & 0x80) == 0) {
        len = lb;
    } else {
        const size_t nbytes = static_cast<size_t>(lb & 0x7f);
        if (nbytes == 0 || nbytes > 3 || static_cast<size_t>(end - p) < nbytes)
            return false;
        for (size_t i = 0; i < nbytes; ++i)
            len = (len << 8) | p[i];
        p += nbytes;
        if ((nbytes == 1 && len < 0x80) ||
            (nbytes == 2 && len < 0x100) ||
            (nbytes == 3 && len < 0x10000)) {
            return false;
        }
    }
    if (len > static_cast<size_t>(end - p))
        return false;
    out.tag = tag;
    out.hdr = hdr;
    out.val = p;
    out.valLen = len;
    out.next = p + len;
    return true;
}

bool scanDerDict(const uint8_t *dict, size_t dictLen, const char *key, DerTlv *valOut, bool *foundOut)
{
    if (foundOut)
        *foundOut = false;
    if (!dict || dictLen == 0)
        return false;
    DerTlv outer;
    if (!parseDerTlv(dict, dict + dictLen, outer) || outer.tag != 0x31 || outer.next != dict + dictLen)
        return false;
    const size_t keyLen = key ? strlen(key) : 0;
    bool matched = false;
    const uint8_t *cur = outer.val;
    while (cur < outer.next) {
        DerTlv entrySeq, kTlv, vTlv;
        if (!parseDerTlv(cur, outer.next, entrySeq) || entrySeq.tag != 0x30)
            return false;
        if (!parseDerTlv(entrySeq.val, entrySeq.next, kTlv) || kTlv.tag != 0x0c)
            return false;
        if (!parseDerTlv(kTlv.next, entrySeq.next, vTlv) || vTlv.next != entrySeq.next)
            return false;
        if (key && !matched && kTlv.valLen == keyLen &&
            (keyLen == 0 || memcmp(kTlv.val, key, keyLen) == 0)) {
            if (valOut)
                *valOut = vTlv;
            matched = true;
        }
        cur = entrySeq.next;
    }
    if (foundOut)
        *foundOut = matched;
    return true;
}

bool findDerDictValue(const uint8_t *dict, size_t dictLen, const char *key, DerTlv &valOut)
{
    bool found = false;
    return key && scanDerDict(dict, dictLen, key, &valOut, &found) && found;
}

bool validateDerDict(const uint8_t *dict, size_t dictLen)
{
    return scanDerDict(dict, dictLen, nullptr, nullptr, nullptr);
}

bool decodeDerInt64(const DerTlv &tlv, int64_t &out)
{
    if (tlv.tag != 0x02 || tlv.valLen < 1 || tlv.valLen > 8)
        return false;
    if (tlv.valLen >= 2) {
        if (tlv.val[0] == 0x00 && (tlv.val[1] & 0x80) == 0)
            return false;
        if (tlv.val[0] == 0xff && (tlv.val[1] & 0x80) != 0)
            return false;
    }
    uint64_t u = (tlv.val[0] & 0x80) ? ~uint64_t{0} : uint64_t{0};
    for (size_t i = 0; i < tlv.valLen; ++i)
        u = (u << 8) | tlv.val[i];
    out = static_cast<int64_t>(u);
    return true;
}

size_t derSignedIntContent(int64_t v, uint8_t out[9])
{
    const uint64_t u = static_cast<uint64_t>(v);
    uint8_t raw[8];
    for (int i = 0; i < 8; ++i)
        raw[i] = static_cast<uint8_t>(u >> (56 - 8 * i));
    size_t start = 0;
    if (v >= 0) {
        while (start < 7 && raw[start] == 0x00 && (raw[start + 1] & 0x80) == 0)
            ++start;
    } else {
        while (start < 7 && raw[start] == 0xff && (raw[start + 1] & 0x80) != 0)
            ++start;
    }
    const size_t n = 8 - start;
    for (size_t i = 0; i < n; ++i)
        out[i] = raw[start + i];
    return n;
}

size_t derLenSize(size_t len)
{
    if (len < 0x80)
        return 1;
    if (len < 0x100)
        return 2;
    if (len < 0x10000)
        return 3;
    return 4;
}

size_t derTlvSize(size_t valLen)
{
    return 1 + derLenSize(valLen) + valLen;
}

size_t derEntrySize(size_t keyLen, size_t valTlvSize)
{
    return derTlvSize(derTlvSize(keyLen) + valTlvSize);
}

struct DerBuf {
    ScopedDataBuf buf;
    size_t pos = 0;
    bool ok = true;

    bool init(size_t exactSize)
    {
        pos = 0;
        if (exactSize > 0xffffffU || !buf.alloc(exactSize)) {
            ok = false;
            return false;
        }
        ok = true;
        return true;
    }

    void putByte(uint8_t b)
    {
        if (!ok || pos >= buf.size) {
            ok = false;
            return;
        }
        buf.ptr[pos++] = b;
    }

    void putBytes(const void *data, size_t n)
    {
        if (n == 0)
            return;
        if (!ok || !data || n > buf.size - pos) {
            ok = false;
            return;
        }
        memcpy(buf.ptr + pos, data, n);
        pos += n;
    }

    void putLen(size_t len)
    {
        if (len < 0x80) {
            putByte(static_cast<uint8_t>(len));
        } else if (len < 0x100) {
            putByte(0x81);
            putByte(static_cast<uint8_t>(len));
        } else if (len < 0x10000) {
            putByte(0x82);
            putByte(static_cast<uint8_t>(len >> 8));
            putByte(static_cast<uint8_t>(len & 0xff));
        } else if (len <= 0xffffffU) {
            putByte(0x83);
            putByte(static_cast<uint8_t>(len >> 16));
            putByte(static_cast<uint8_t>((len >> 8) & 0xff));
            putByte(static_cast<uint8_t>(len & 0xff));
        } else {
            ok = false;
        }
    }

    void putTlvHeader(uint8_t tag, size_t len)
    {
        putByte(tag);
        putLen(len);
    }

    void putTlv(uint8_t tag, const void *val, size_t len)
    {
        putTlvHeader(tag, len);
        putBytes(val, len);
    }

    void putDictKey(const char *key, size_t valTlvSize)
    {
        const size_t keyLen = strlen(key);
        putTlvHeader(0x30, derTlvSize(keyLen) + valTlvSize);
        putTlv(0x0c, key, keyLen);
    }

    void putDictInt(const char *key, int64_t val)
    {
        uint8_t enc[9];
        const size_t encLen = derSignedIntContent(val, enc);
        putDictKey(key, derTlvSize(encLen));
        putTlv(0x02, enc, encLen);
    }

    void putDictOctet(const char *key, const void *val, size_t len)
    {
        putDictKey(key, derTlvSize(len));
        putTlv(0x04, val, len);
    }

    void putDictRawTlv(const char *key, const void *rawTlv, size_t rawTlvLen)
    {
        putDictKey(key, rawTlvLen);
        putBytes(rawTlv, rawTlvLen);
    }
};

struct DerSignedEntry {
    const char *key;
    int64_t value;
};

size_t encodeDerSignedMap(uint8_t *out, size_t capacity, const DerSignedEntry *entries, size_t count)
{
    size_t total = 0;
    for (size_t i = 0; i < count; ++i) {
        uint8_t c[9];
        total += 2 + (2 + strlen(entries[i].key)) + (2 + derSignedIntContent(entries[i].value, c));
    }
    const size_t needed = 1 + (total < 0x80 ? 1 : 2) + total;
    if (!out || total > 0xff || needed > capacity)
        return 0;
    size_t pos = 0;
    out[pos++] = 0x31;
    if (total < 0x80) {
        out[pos++] = static_cast<uint8_t>(total);
    } else {
        out[pos++] = 0x81;
        out[pos++] = static_cast<uint8_t>(total);
    }
    for (size_t i = 0; i < count; ++i) {
        uint8_t c[9];
        const size_t kl = strlen(entries[i].key);
        const size_t il = derSignedIntContent(entries[i].value, c);
        out[pos++] = 0x30;
        out[pos++] = static_cast<uint8_t>((2 + kl) + (2 + il));
        out[pos++] = 0x0c;
        out[pos++] = static_cast<uint8_t>(kl);
        memcpy(out + pos, entries[i].key, kl);
        pos += kl;
        out[pos++] = 0x02;
        out[pos++] = static_cast<uint8_t>(il);
        memcpy(out + pos, c, il);
        pos += il;
    }
    return pos;
}

size_t encodeDeviceState(uint8_t *out, size_t capacity, int64_t sls, int64_t bh, int64_t ss = kStateFlags)
{
    const DerSignedEntry entries[] = {{"ss", ss}, {"sls", sls}, {"sb", 0}, {"sfa", 0}, {"sgs", 0},
                                      {"sas", 0}, {"sgpe", 0}, {"srcd", 0}, {"sms", 0}, {"bh", bh}};
    return encodeDerSignedMap(out, capacity, entries, sizeof(entries) / sizeof(entries[0]));
}

size_t encodeDeviceConfig(uint8_t *out, size_t capacity, uint32_t gracePeriodSec = 300)
{
    const DerSignedEntry entries[] = {
        {"bd", 0}, {"cf", 1}, {"epp", 604800},
        {"etp", 172800}, {"gp", static_cast<int64_t>(gracePeriodSec)}, {"mua", 10},
    };
    return encodeDerSignedMap(out, capacity, entries, 6);
}

// ---------------------------------------------------------------------------------------- FileVault AKS wire primitives
constexpr size_t kFvBlobBytes = 128;
constexpr size_t kMaxFvDerBytes = 4096;
constexpr uint32_t kFvTypeAccessToken = 1, kFvTypeVerifier = 2;
constexpr uint32_t kFvFlagUnbound = 1u << 27;
constexpr uint32_t kFvVersion = 1;
constexpr size_t kFvTypeOff = 4, kFvFlagsOff = 8, kFvVersionOff = 12;
constexpr size_t kFvIdOff = 16, kFvKidOff = 32, kFvSaltOff = 48, kFvWrappedOff = 64;
constexpr size_t kFvInnerOff = 96, kFvDevOff = 112;

struct FvWorkCtx {
    SHA512_CTX sha;
    uint8_t ipad[128];
    uint8_t opad[128];
    uint8_t inner[64];
    uint8_t u[64];
    uint8_t next[64];
    uint8_t msg[132];
    uint8_t master[32];
    uint8_t salted[32];
    uint8_t pwKey[32];
    uint8_t tmp[32];
};

struct FvCtxGuard {
    FvWorkCtx *p = nullptr;
    ~FvCtxGuard()
    {
        if (p) {
            wipe(p, sizeof(*p));
            IOFreeData(p, sizeof(*p));
        }
    }
    bool alloc()
    {
        p = static_cast<FvWorkCtx *>(IOMallocZeroData(sizeof(FvWorkCtx)));
        return p != nullptr;
    }
};

void hmacSha256Parts(const uint8_t *key, size_t keyLen, const uint8_t *const *parts,
                     const size_t *lens, size_t nparts, uint8_t out[SHA256_DIGEST_LENGTH])
{
    uint8_t k[64];
    memset(k, 0, sizeof(k));
    if (key && keyLen > sizeof(k)) {
        SHA256_CTX hc;
        SHA256_Init(&hc);
        SHA256_Update(&hc, key, keyLen);
        SHA256_Final(k, &hc);
        wipe(&hc, sizeof(hc));
    } else if (key && keyLen) {
        memcpy(k, key, keyLen);
    }
    uint8_t ipad[64], opad[64];
    for (size_t i = 0; i < 64; ++i) {
        ipad[i] = static_cast<uint8_t>(k[i] ^ 0x36);
        opad[i] = static_cast<uint8_t>(k[i] ^ 0x5c);
    }
    uint8_t inner[SHA256_DIGEST_LENGTH];
    SHA256_CTX ctx;
    SHA256_Init(&ctx);
    SHA256_Update(&ctx, ipad, sizeof(ipad));
    for (size_t i = 0; i < nparts; ++i)
        if (parts[i] && lens[i])
            SHA256_Update(&ctx, parts[i], lens[i]);
    SHA256_Final(inner, &ctx);
    SHA256_Init(&ctx);
    SHA256_Update(&ctx, opad, sizeof(opad));
    SHA256_Update(&ctx, inner, sizeof(inner));
    SHA256_Final(out, &ctx);
    wipe(k, sizeof(k));
    wipe(ipad, sizeof(ipad));
    wipe(opad, sizeof(opad));
    wipe(inner, sizeof(inner));
    wipe(&ctx, sizeof(ctx));
}

bool deriveFvMasterKey(uint8_t out[SHA256_DIGEST_LENGTH])
{
    IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
    if (!chosen)
        return false;
    OSData *unique = OSDynamicCast(OSData, chosen->getProperty("unique-chip-id"));
    OSData *chip = OSDynamicCast(OSData, chosen->getProperty("chip-id"));
    bool ok = false;
    if (unique && chip && unique->getLength() >= 8 && chip->getLength() >= 4 &&
        unique->getBytesNoCopy() && chip->getBytesNoCopy()) {
        uint8_t ids[12];
        memcpy(ids, unique->getBytesNoCopy(), 8);
        memcpy(ids + 8, chip->getBytesNoCopy(), 4);
        uint8_t nzUnique = 0, nzChip = 0;
        for (size_t i = 0; i < 8; ++i)
            nzUnique |= ids[i];
        for (size_t i = 8; i < 12; ++i)
            nzChip |= ids[i];
        if (nzUnique && nzChip) {
            static const char kLabel[] = "Piano.AKS.FvMaster.v1";
            const uint8_t *parts[1] = {reinterpret_cast<const uint8_t *>(kLabel)};
            const size_t lens[1] = {sizeof(kLabel) - 1};
            hmacSha256Parts(ids, sizeof(ids), parts, lens, 1, out);
            ok = true;
        }
        wipe(ids, sizeof(ids));
    }
    chosen->release();
    return ok;
}

void fvInitHmacSha512(FvWorkCtx *ctx, const uint8_t *key, size_t keyLen)
{
    uint8_t k[128];
    memset(k, 0, sizeof(k));
    if (key && keyLen > sizeof(k)) {
        SHA512_Init(&ctx->sha);
        SHA512_Update(&ctx->sha, key, keyLen);
        SHA512_Final(k, &ctx->sha);
    } else if (key && keyLen) {
        memcpy(k, key, keyLen);
    }
    for (size_t i = 0; i < sizeof(k); ++i) {
        ctx->ipad[i] = static_cast<uint8_t>(k[i] ^ 0x36);
        ctx->opad[i] = static_cast<uint8_t>(k[i] ^ 0x5c);
    }
    wipe(k, sizeof(k));
}

void fvHmacSha512(FvWorkCtx *ctx, const uint8_t *data, size_t len, uint8_t out[64])
{
    SHA512_Init(&ctx->sha);
    SHA512_Update(&ctx->sha, ctx->ipad, sizeof(ctx->ipad));
    if (data && len)
        SHA512_Update(&ctx->sha, data, len);
    SHA512_Final(ctx->inner, &ctx->sha);
    SHA512_Init(&ctx->sha);
    SHA512_Update(&ctx->sha, ctx->opad, sizeof(ctx->opad));
    SHA512_Update(&ctx->sha, ctx->inner, sizeof(ctx->inner));
    SHA512_Final(out, &ctx->sha);
}

bool fvPbkdf2Sha512(FvWorkCtx *ctx, const uint8_t *pass, size_t passLen,
                    const uint8_t *salt, size_t saltLen, uint32_t iterations, uint8_t out[32])
{
    if (!ctx || !salt || saltLen > sizeof(ctx->msg) - 4 || passLen > 1024 || iterations == 0)
        return false;
    fvInitHmacSha512(ctx, pass, passLen);
    memcpy(ctx->msg, salt, saltLen);
    ctx->msg[saltLen] = 0;
    ctx->msg[saltLen + 1] = 0;
    ctx->msg[saltLen + 2] = 0;
    ctx->msg[saltLen + 3] = 1;
    fvHmacSha512(ctx, ctx->msg, saltLen + 4, ctx->u);
    memcpy(out, ctx->u, 32);
    for (uint32_t i = 1; i < iterations; ++i) {
        fvHmacSha512(ctx, ctx->u, sizeof(ctx->u), ctx->next);
        memcpy(ctx->u, ctx->next, sizeof(ctx->u));
        for (size_t j = 0; j < 32; ++j)
            out[j] ^= ctx->u[j];
    }
    wipe(ctx->msg, sizeof(ctx->msg));
    wipe(ctx->u, sizeof(ctx->u));
    wipe(ctx->next, sizeof(ctx->next));
    wipe(ctx->inner, sizeof(ctx->inner));
    wipe(ctx->ipad, sizeof(ctx->ipad));
    wipe(ctx->opad, sizeof(ctx->opad));
    return true;
}

void fvDeriveSalted(const FvWorkCtx *ctx, const uint8_t uuid[16], const uint8_t salt[16],
                    uint8_t out[SHA256_DIGEST_LENGTH])
{
    static const char kDomain[] = "PFV-SALT";
    const uint8_t *parts[3] = {reinterpret_cast<const uint8_t *>(kDomain), uuid, salt};
    const size_t lens[3] = {sizeof(kDomain) - 1, 16, 16};
    hmacSha256Parts(ctx->master, sizeof(ctx->master), parts, lens, 3, out);
}

void fvDerivePwKey(FvWorkCtx *ctx, const uint8_t passcode[], size_t passLen,
                   const uint8_t uuid[16], const uint8_t salt[16], uint8_t out[32])
{
    fvDeriveSalted(ctx, uuid, salt, ctx->salted);
    if (!fvPbkdf2Sha512(ctx, passcode, passLen, ctx->salted, 32, 100000, out))
        memset(out, 0, 32);
    wipe(ctx->salted, sizeof(ctx->salted));
}

void fvXorStream(const uint8_t wrapKey[32], const uint8_t salt[16], uint8_t out[SHA256_DIGEST_LENGTH])
{
    static const char kDomain[] = "PFV-XOR";
    const uint8_t *parts[2] = {reinterpret_cast<const uint8_t *>(kDomain), salt};
    const size_t lens[2] = {sizeof(kDomain) - 1, 16};
    hmacSha256Parts(wrapKey, 32, parts, lens, 2, out);
}

void fvInnerTag(const uint8_t wrapKey[32], const char *domain, const uint8_t *blob,
                uint8_t out[16])
{
    const uint8_t *parts[2] = {reinterpret_cast<const uint8_t *>(domain), blob};
    const size_t lens[2] = {strlen(domain), 96};
    uint8_t full[SHA256_DIGEST_LENGTH];
    hmacSha256Parts(wrapKey, 32, parts, lens, 2, full);
    memcpy(out, full, 16);
    wipe(full, sizeof(full));
}

void fvDevTag(const FvWorkCtx *ctx, const uint8_t *blob, uint8_t out[16])
{
    static const char kDomain[] = "PFV-DMAC";
    const uint8_t *parts[2] = {reinterpret_cast<const uint8_t *>(kDomain), blob};
    const size_t lens[2] = {sizeof(kDomain) - 1, 112};
    uint8_t full[SHA256_DIGEST_LENGTH];
    hmacSha256Parts(ctx->master, sizeof(ctx->master), parts, lens, 2, full);
    memcpy(out, full, 16);
    wipe(full, sizeof(full));
}

bool fvHeaderCheck(const uint8_t blob[kFvBlobBytes], uint32_t &type, uint32_t &flags, uint32_t &version)
{
    const bool verifier = memcmp(blob, "PFV1", 4) == 0;
    const bool token = memcmp(blob, "PFT1", 4) == 0;
    if (!verifier && !token)
        return false;
    type = getLe32(blob + kFvTypeOff);
    flags = getLe32(blob + kFvFlagsOff);
    version = getLe32(blob + kFvVersionOff);
    if (version != kFvVersion)
        return false;
    if (verifier)
        return type == kFvTypeVerifier && flags == 0;
    return type == kFvTypeAccessToken && (flags == 0 || flags == kFvFlagUnbound);
}

IOReturn fvValidateBlob(const FvWorkCtx *ctx, const uint8_t blob[kFvBlobBytes])
{
    uint32_t type = 0, flags = 0, version = 0;
    if (!fvHeaderCheck(blob, type, flags, version))
        return kAksError;
    uint8_t expected[16];
    fvDevTag(ctx, blob, expected);
    const IOReturn rc = (timingsafe_bcmp(expected, blob + kFvDevOff, 16) == 0) ? kIOReturnSuccess : kAksAuthError;
    wipe(expected, sizeof(expected));
    return rc;
}

void fvWrapVerifier(FvWorkCtx *ctx, const uint8_t uuid[16], const uint8_t passcode[], size_t passLen,
                    const uint8_t kek[32], const uint8_t kid[16], const uint8_t salt[16],
                    uint8_t out[kFvBlobBytes])
{
    memset(out, 0, kFvBlobBytes);
    memcpy(out, "PFV1", 4);
    putLe32(out + kFvTypeOff, kFvTypeVerifier);
    putLe32(out + kFvFlagsOff, 0);
    putLe32(out + kFvVersionOff, kFvVersion);
    memcpy(out + kFvIdOff, uuid, 16);
    memcpy(out + kFvKidOff, kid, 16);
    memcpy(out + kFvSaltOff, salt, 16);
    uint8_t pwKey[SHA256_DIGEST_LENGTH], stream[SHA256_DIGEST_LENGTH];
    fvDerivePwKey(ctx, passcode, passLen, uuid, salt, pwKey);
    memcpy(ctx->pwKey, pwKey, 32);
    fvXorStream(pwKey, salt, stream);
    for (size_t i = 0; i < 32; ++i)
        out[kFvWrappedOff + i] = static_cast<uint8_t>(kek[i] ^ stream[i]);
    fvInnerTag(pwKey, "PFV-VTAG", out, out + kFvInnerOff);
    fvDevTag(ctx, out, out + kFvDevOff);
    wipe(pwKey, sizeof(pwKey));
    wipe(stream, sizeof(stream));
    wipe(ctx->pwKey, sizeof(ctx->pwKey));
}

IOReturn fvUnwrapVerifier(FvWorkCtx *ctx, const uint8_t blob[kFvBlobBytes],
                          const uint8_t passcode[], size_t passLen, uint8_t kekOut[32])
{
    uint32_t type = 0, flags = 0, version = 0;
    if (!fvHeaderCheck(blob, type, flags, version) || type != kFvTypeVerifier)
        return kAksError;
    IOReturn rc = fvValidateBlob(ctx, blob);
    if (rc != kIOReturnSuccess)
        return rc;
    uint8_t pwKey[SHA256_DIGEST_LENGTH], expected[16], stream[SHA256_DIGEST_LENGTH];
    fvDerivePwKey(ctx, passcode, passLen, blob + kFvIdOff, blob + kFvSaltOff, pwKey);
    fvInnerTag(pwKey, "PFV-VTAG", blob, expected);
    if (timingsafe_bcmp(expected, blob + kFvInnerOff, 16) != 0) {
        wipe(pwKey, sizeof(pwKey));
        wipe(expected, sizeof(expected));
        return kAksAuthError;
    }
    fvXorStream(pwKey, blob + kFvSaltOff, stream);
    for (size_t i = 0; i < 32; ++i)
        kekOut[i] = static_cast<uint8_t>(blob[kFvWrappedOff + i] ^ stream[i]);
    wipe(pwKey, sizeof(pwKey));
    wipe(expected, sizeof(expected));
    wipe(stream, sizeof(stream));
    return kIOReturnSuccess;
}

void fvDeriveTokKey(FvWorkCtx *ctx, const uint8_t *kek, const uint8_t uuid[16], const uint8_t kid[16],
                    uint8_t out[32])
{
    static const char kBind[] = "PFV-BIND";
    static const char kUnbound[] = "PFV-UNBD";
    if (kek) {
        const uint8_t *parts[4] = {reinterpret_cast<const uint8_t *>(kBind), kek, uuid, kid};
        const size_t lens[4] = {sizeof(kBind) - 1, 32, 16, 16};
        hmacSha256Parts(ctx->master, sizeof(ctx->master), parts, lens, 4, out);
    } else {
        const uint8_t *parts[3] = {reinterpret_cast<const uint8_t *>(kUnbound), uuid, kid};
        const size_t lens[3] = {sizeof(kUnbound) - 1, 16, 16};
        hmacSha256Parts(ctx->master, sizeof(ctx->master), parts, lens, 3, out);
    }
}

void fvWrapToken(FvWorkCtx *ctx, const uint8_t uuid[16], uint32_t flags, const uint8_t *kek,
                 const uint8_t vek[32], const uint8_t kid[16], const uint8_t salt[16],
                 uint8_t out[kFvBlobBytes])
{
    memset(out, 0, kFvBlobBytes);
    memcpy(out, "PFT1", 4);
    putLe32(out + kFvTypeOff, kFvTypeAccessToken);
    putLe32(out + kFvFlagsOff, flags);
    putLe32(out + kFvVersionOff, kFvVersion);
    memcpy(out + kFvIdOff, uuid, 16);
    memcpy(out + kFvKidOff, kid, 16);
    memcpy(out + kFvSaltOff, salt, 16);
    uint8_t tokKey[32], stream[SHA256_DIGEST_LENGTH];
    fvDeriveTokKey(ctx, kek, uuid, kid, tokKey);
    fvXorStream(tokKey, salt, stream);
    for (size_t i = 0; i < 32; ++i)
        out[kFvWrappedOff + i] = static_cast<uint8_t>(vek[i] ^ stream[i]);
    fvInnerTag(tokKey, (flags & kFvFlagUnbound) ? "PFV-UTAG" : "PFV-BTAG", out, out + kFvInnerOff);
    fvDevTag(ctx, out, out + kFvDevOff);
    wipe(tokKey, sizeof(tokKey));
    wipe(stream, sizeof(stream));
}

struct FvTokenFields {
    uint8_t uuid[16];
    uint8_t kid[16];
    uint8_t salt[16];
    uint8_t vek[32];
    uint32_t flags;
};

IOReturn fvUnwrapToken(FvWorkCtx *ctx, const uint8_t blob[kFvBlobBytes], const uint8_t *kek,
                       FvTokenFields &out)
{
    uint32_t type = 0, flags = 0, version = 0;
    if (!fvHeaderCheck(blob, type, flags, version) || type != kFvTypeAccessToken)
        return kAksError;
    const uint32_t expectedFlags = kek ? 0u : kFvFlagUnbound;
    if (flags != expectedFlags)
        return kAksAuthError;
    IOReturn rc = fvValidateBlob(ctx, blob);
    if (rc != kIOReturnSuccess)
        return rc;
    uint8_t tokKey[32], expected[16], stream[SHA256_DIGEST_LENGTH];
    fvDeriveTokKey(ctx, kek, blob + kFvIdOff, blob + kFvKidOff, tokKey);
    fvInnerTag(tokKey, kek ? "PFV-BTAG" : "PFV-UTAG", blob, expected);
    if (timingsafe_bcmp(expected, blob + kFvInnerOff, 16) != 0) {
        wipe(tokKey, sizeof(tokKey));
        wipe(expected, sizeof(expected));
        return kAksAuthError;
    }
    fvXorStream(tokKey, blob + kFvSaltOff, stream);
    for (size_t i = 0; i < 32; ++i)
        out.vek[i] = static_cast<uint8_t>(blob[kFvWrappedOff + i] ^ stream[i]);
    memcpy(out.uuid, blob + kFvIdOff, 16);
    memcpy(out.kid, blob + kFvKidOff, 16);
    memcpy(out.salt, blob + kFvSaltOff, 16);
    out.flags = flags;
    wipe(tokKey, sizeof(tokKey));
    wipe(expected, sizeof(expected));
    wipe(stream, sizeof(stream));
    return kIOReturnSuccess;
}

struct FvTlvList {
    struct Item { const uint8_t *val; size_t len; } items[8];
    size_t count = 0;
};

bool fvParseDerSequence(const uint8_t *der, size_t len, FvTlvList &out)
{
    out.count = 0;
    if (!der || len == 0)
        return false;
    DerTlv outer;
    if (!parseDerTlv(der, der + len, outer) || outer.tag != 0x30 || outer.next != der + len)
        return false;
    const uint8_t *cur = outer.val;
    while (cur < outer.next) {
        if (out.count >= sizeof(out.items) / sizeof(out.items[0]))
            return false;
        DerTlv tlv;
        if (!parseDerTlv(cur, outer.next, tlv) || tlv.tag != 0x04)
            return false;
        out.items[out.count].val = tlv.val;
        out.items[out.count].len = tlv.valLen;
        ++out.count;
        cur = tlv.next;
    }
    return true;
}

IOReturn fvReadUserDer(uint64_t addr, uint64_t len, ScopedDataBuf &buf)
{
    if (len == 0 || len > kMaxFvDerBytes || addr == 0)
        return kIOReturnBadArgument;
    if (!buf.alloc(static_cast<size_t>(len)))
        return kIOReturnNoMemory;
    if (copyin(static_cast<user_addr_t>(addr), buf.ptr, static_cast<size_t>(len)) != 0) {
        buf.reset();
        return kIOReturnBadArgument;
    }
    return kIOReturnSuccess;
}

IOReturn fvWriteBlobResponse(IOExternalMethodArguments *args, const uint8_t blob[kFvBlobBytes])
{
    const size_t octetTlv = derTlvSize(kFvBlobBytes);
    DerBuf db;
    if (!db.init(derTlvSize(octetTlv)))
        return kIOReturnNoMemory;
    db.putTlvHeader(0x30, octetTlv);
    db.putTlv(0x04, blob, kFvBlobBytes);
    if (!db.ok)
        return kIOReturnError;
    return writeOutput(args, db.buf.ptr, db.pos);
}

IOReturn fvWriteEmptySequence(IOExternalMethodArguments *args)
{
    const uint8_t empty[] = {0x30, 0x00};
    return writeOutput(args, empty, sizeof(empty));
}

size_t fvDerIntTlvSize(int64_t v)
{
    uint8_t c[9];
    return derTlvSize(derSignedIntContent(v, c));
}

IOReturn fvWriteBlobState(IOExternalMethodArguments *args, const uint8_t blob[kFvBlobBytes])
{
    const uint32_t type = getLe32(blob + kFvTypeOff);
    const uint32_t flags = getLe32(blob + kFvFlagsOff);
    const uint32_t version = getLe32(blob + kFvVersionOff);
    const size_t sKt = fvDerIntTlvSize(type), sF = fvDerIntTlvSize(flags), sKv = fvDerIntTlvSize(version);
    const size_t sOct16 = derTlvSize(16), sSr = derTlvSize(8);
    const size_t sZero = fvDerIntTlvSize(0);
    const size_t content = derEntrySize(2, sKt) + derEntrySize(3, sOct16) + derEntrySize(2, sOct16) +
                           derEntrySize(1, sF) + derEntrySize(2, sKv) + derEntrySize(2, sSr) +
                           derEntrySize(3, sZero) + derEntrySize(4, sZero) + derEntrySize(3, sZero) +
                           derEntrySize(2, sZero) + derEntrySize(3, sZero) + derEntrySize(4, sZero);
    DerBuf db;
    if (!db.init(derTlvSize(content)))
        return kIOReturnNoMemory;
    db.putTlvHeader(0x31, content);
    db.putDictInt("kt", static_cast<int64_t>(type));
    db.putDictOctet("kid", blob + kFvKidOff, 16);
    db.putDictOctet("id", blob + kFvIdOff, 16);
    db.putDictInt("f", static_cast<int64_t>(flags));
    db.putDictInt("kv", static_cast<int64_t>(version));
    db.putDictOctet("sr", blob + kFvSaltOff, 8);
    db.putDictInt("sfa", 0);
    db.putDictInt("sfao", 0);
    db.putDictInt("mua", 0);
    db.putDictInt("sb", 0);
    db.putDictInt("sbo", 0);
    db.putDictInt("vgsg", 0);
    if (!db.ok)
        return kIOReturnError;
    return writeOutput(args, db.buf.ptr, db.pos);
}

void aeadCrypt(const uint8_t key[SHA256_DIGEST_LENGTH], const uint8_t nonce[kRefKeyNonceBytes],
               const uint8_t *in, uint8_t *out, size_t len)
{
    static const char kStreamDomain[] = "PianoAKS Stream v1";
    uint8_t digest[SHA256_DIGEST_LENGTH];
    SHA256_CTX ctx;
    uint32_t ctr = 0;
    for (size_t at = 0; at < len; at += SHA256_DIGEST_LENGTH) {
        uint8_t ctrLe[4];
        putLe32(ctrLe, ctr);
        SHA256_Init(&ctx);
        SHA256_Update(&ctx, kStreamDomain, sizeof(kStreamDomain) - 1);
        SHA256_Update(&ctx, key, SHA256_DIGEST_LENGTH);
        SHA256_Update(&ctx, nonce, kRefKeyNonceBytes);
        SHA256_Update(&ctx, ctrLe, sizeof(ctrLe));
        SHA256_Final(digest, &ctx);
        for (size_t i = 0; i < SHA256_DIGEST_LENGTH && at + i < len; ++i)
            out[at + i] = in[at + i] ^ digest[i];
        ++ctr;
    }
    wipe(digest, sizeof(digest));
    wipe(&ctx, sizeof(ctx));
}

void aeadComputeMac(const uint8_t key[SHA256_DIGEST_LENGTH], const uint8_t nonce[kRefKeyNonceBytes],
                    const uint8_t *aad, size_t aadLen, const uint8_t *ct, size_t ctLen,
                    uint8_t macOut[kRefKeyMacBytes])
{
    static const char kMacDomain[] = "PianoAKS MAC v1";
    uint8_t lenBuf[8];
    uint8_t digest[SHA256_DIGEST_LENGTH];
    SHA256_CTX ctx;
    SHA256_Init(&ctx);
    SHA256_Update(&ctx, kMacDomain, sizeof(kMacDomain) - 1);
    SHA256_Update(&ctx, key, SHA256_DIGEST_LENGTH);
    SHA256_Update(&ctx, nonce, kRefKeyNonceBytes);
    putLe64(lenBuf, static_cast<uint64_t>(aadLen));
    SHA256_Update(&ctx, lenBuf, sizeof(lenBuf));
    if (aadLen > 0)
        SHA256_Update(&ctx, aad, aadLen);
    putLe64(lenBuf, static_cast<uint64_t>(ctLen));
    SHA256_Update(&ctx, lenBuf, sizeof(lenBuf));
    if (ctLen > 0)
        SHA256_Update(&ctx, ct, ctLen);
    SHA256_Final(digest, &ctx);
    memcpy(macOut, digest, kRefKeyMacBytes);
    wipe(digest, sizeof(digest));
    wipe(&ctx, sizeof(ctx));
}

void aeadSeal(const uint8_t key[SHA256_DIGEST_LENGTH], const uint8_t *aad, size_t aadLen,
              const uint8_t *plain, size_t plainLen, uint8_t *out)
{
    uint8_t nonce[kRefKeyNonceBytes];
    read_random(nonce, static_cast<u_int>(sizeof(nonce)));
    memcpy(out, nonce, kRefKeyNonceBytes);
    uint8_t *ct = out + kRefKeyNonceBytes;
    aeadCrypt(key, nonce, plain, ct, plainLen);
    aeadComputeMac(key, nonce, aad, aadLen, ct, plainLen, ct + plainLen);
    wipe(nonce, sizeof(nonce));
}

bool aeadOpen(const uint8_t key[SHA256_DIGEST_LENGTH], const uint8_t *aad, size_t aadLen,
              const uint8_t *in, size_t inLen, uint8_t *plainOut)
{
    if (!in || inLen < kRefKeyOverhead)
        return false;
    const size_t plainLen = inLen - kRefKeyOverhead;
    if (plainLen > 0 && !plainOut)
        return false;
    const uint8_t *nonce = in;
    const uint8_t *ct = in + kRefKeyNonceBytes;
    const uint8_t *mac = ct + plainLen;
    uint8_t expectedMac[kRefKeyMacBytes];
    aeadComputeMac(key, nonce, aad, aadLen, ct, plainLen, expectedMac);
    const bool valid = (timingsafe_bcmp(expectedMac, mac, kRefKeyMacBytes) == 0);
    wipe(expectedMac, sizeof(expectedMac));
    if (!valid)
        return false;
    aeadCrypt(key, nonce, ct, plainOut, plainLen);
    return true;
}


struct P256Fe {
    uint64_t v[4];
};

constexpr P256Fe kP256P = {{0xffffffffffffffffULL, 0x00000000ffffffffULL, 0x0000000000000000ULL, 0xffffffff00000001ULL}};
constexpr P256Fe kP256B = {{0x3bce3c3e27d2604bULL, 0x651d06b0cc53b0f6ULL, 0xb3ebbd55769886bcULL, 0x5ac635d8aa3a93e7ULL}};
constexpr P256Fe kP256N = {{0xf3b9cac2fc632551ULL, 0xbce6faada7179e84ULL, 0xffffffffffffffffULL, 0xffffffff00000000ULL}};
constexpr P256Fe kP256NHalf = {{0x79dce5617e3192a8ULL, 0xde737d56d38bcf42ULL, 0x7fffffffffffffffULL, 0x7fffffff80000000ULL}};
constexpr P256Fe kP256Gx = {{0xf4a13945d898c296ULL, 0x77037d812deb33a0ULL, 0xf8bce6e563a440f2ULL, 0x6b17d1f2e12c4247ULL}};
constexpr P256Fe kP256Gy = {{0xcbb6406837bf51f5ULL, 0x2bce33576b315eceULL, 0x8ee7eb4a7c0f9e16ULL, 0x4fe342e2fe1a7f9bULL}};
constexpr P256Fe kP256PPlus1Div4 = {{0x0000000000000000ULL, 0x0000000040000000ULL, 0x4000000000000000ULL, 0x3fffffffc0000000ULL}};

inline bool p256IsZero(const P256Fe &a)
{
    return (a.v[0] | a.v[1] | a.v[2] | a.v[3]) == 0;
}

inline int p256Cmp(const P256Fe &a, const P256Fe &b)
{
    for (int i = 3; i >= 0; --i) {
        if (a.v[i] < b.v[i]) return -1;
        if (a.v[i] > b.v[i]) return 1;
    }
    return 0;
}

void p256FromBytes(const uint8_t be[32], P256Fe &out)
{
    for (int i = 0; i < 4; ++i) {
        const uint8_t *q = be + (3 - i) * 8;
        out.v[i] = (static_cast<uint64_t>(q[0]) << 56) | (static_cast<uint64_t>(q[1]) << 48) |
                   (static_cast<uint64_t>(q[2]) << 40) | (static_cast<uint64_t>(q[3]) << 32) |
                   (static_cast<uint64_t>(q[4]) << 24) | (static_cast<uint64_t>(q[5]) << 16) |
                   (static_cast<uint64_t>(q[6]) << 8)  |  static_cast<uint64_t>(q[7]);
    }
}

void p256ToBytes(const P256Fe &in, uint8_t be[32])
{
    for (int i = 0; i < 4; ++i) {
        uint8_t *q = be + (3 - i) * 8;
        const uint64_t w = in.v[i];
        q[0] = static_cast<uint8_t>(w >> 56); q[1] = static_cast<uint8_t>(w >> 48);
        q[2] = static_cast<uint8_t>(w >> 40); q[3] = static_cast<uint8_t>(w >> 32);
        q[4] = static_cast<uint8_t>(w >> 24); q[5] = static_cast<uint8_t>(w >> 16);
        q[6] = static_cast<uint8_t>(w >> 8);  q[7] = static_cast<uint8_t>(w);
    }
}

uint64_t p256AddRaw(P256Fe &r, const P256Fe &a, const P256Fe &b)
{
    unsigned __int128 c = 0;
    for (int i = 0; i < 4; ++i) {
        c += static_cast<unsigned __int128>(a.v[i]) + b.v[i];
        r.v[i] = static_cast<uint64_t>(c);
        c >>= 64;
    }
    return static_cast<uint64_t>(c);
}

uint64_t p256SubRaw(P256Fe &r, const P256Fe &a, const P256Fe &b)
{
    unsigned __int128 borrow = 0;
    for (int i = 0; i < 4; ++i) {
        const unsigned __int128 av = a.v[i];
        const unsigned __int128 bv = static_cast<unsigned __int128>(b.v[i]) + borrow;
        if (av >= bv) {
            r.v[i] = static_cast<uint64_t>(av - bv);
            borrow = 0;
        } else {
            r.v[i] = static_cast<uint64_t>((static_cast<unsigned __int128>(1) << 64) + av - bv);
            borrow = 1;
        }
    }
    return static_cast<uint64_t>(borrow);
}

void p256ModAdd(P256Fe &r, const P256Fe &a, const P256Fe &b, const P256Fe &mod)
{
    P256Fe t;
    const uint64_t c = p256AddRaw(t, a, b);
    if (c || p256Cmp(t, mod) >= 0)
        p256SubRaw(r, t, mod);
    else
        r = t;
}

void p256ModSub(P256Fe &r, const P256Fe &a, const P256Fe &b, const P256Fe &mod)
{
    P256Fe t;
    if (p256SubRaw(t, a, b))
        p256AddRaw(r, t, mod);
    else
        r = t;
}

inline void feAdd(P256Fe &r, const P256Fe &a, const P256Fe &b) { p256ModAdd(r, a, b, kP256P); }
inline void feSub(P256Fe &r, const P256Fe &a, const P256Fe &b) { p256ModSub(r, a, b, kP256P); }
inline void feNeg(P256Fe &r, const P256Fe &a) { if (p256IsZero(a)) r = a; else p256SubRaw(r, kP256P, a); }

PIANO_AKS_NOINLINE
void feMul(P256Fe &r, const P256Fe &a, const P256Fe &b)
{
    unsigned __int128 prod[8] = {};
    for (int i = 0; i < 4; ++i) {
        for (int j = 0; j < 4; ++j) {
            const unsigned __int128 m = static_cast<unsigned __int128>(a.v[i]) * b.v[j];
            prod[i + j] += static_cast<uint64_t>(m);
            prod[i + j + 1] += static_cast<uint64_t>(m >> 64);
        }
    }
    uint32_t c[16];
    unsigned __int128 carry = 0;
    for (int i = 0; i < 8; ++i) {
        carry += prod[i];
        const uint64_t w = static_cast<uint64_t>(carry);
        c[2 * i] = static_cast<uint32_t>(w);
        c[2 * i + 1] = static_cast<uint32_t>(w >> 32);
        carry >>= 64;
    }

    const int64_t s1[8] = {c[0], c[1], c[2], c[3], c[4], c[5], c[6], c[7]};
    const int64_t s2[8] = {0, 0, 0, c[11], c[12], c[13], c[14], c[15]};
    const int64_t s3[8] = {0, 0, 0, c[12], c[13], c[14], c[15], 0};
    const int64_t s4[8] = {c[8], c[9], c[10], 0, 0, 0, c[14], c[15]};
    const int64_t s5[8] = {c[9], c[10], c[11], c[13], c[14], c[15], c[13], c[8]};
    const int64_t d1[8] = {c[11], c[12], c[13], 0, 0, 0, c[8], c[10]};
    const int64_t d2[8] = {c[12], c[13], c[14], c[15], 0, 0, c[9], c[11]};
    const int64_t d3[8] = {c[13], c[14], c[15], c[8], c[9], c[10], 0, c[12]};
    const int64_t d4[8] = {c[14], c[15], 0, c[9], c[10], c[11], 0, c[13]};

    int64_t acc[9] = {};
    for (int i = 0; i < 8; ++i)
        acc[i] = s1[i] + 2 * s2[i] + 2 * s3[i] + s4[i] + s5[i] - d1[i] - d2[i] - d3[i] - d4[i];

    for (int i = 0; i < 8; ++i) {
        const int64_t cy = acc[i] >> 32;
        acc[i] -= cy * (1LL << 32);
        acc[i + 1] += cy;
    }
    while (acc[8] != 0) {
        const int64_t k = acc[8];
        acc[8] = 0;
        acc[0] += k;
        acc[3] -= k;
        acc[6] -= k;
        acc[7] += k;
        for (int i = 0; i < 8; ++i) {
            const int64_t cy = acc[i] >> 32;
            acc[i] -= cy * (1LL << 32);
            acc[i + 1] += cy;
        }
    }
    for (int i = 0; i < 4; ++i) {
        r.v[i] = static_cast<uint64_t>(static_cast<uint32_t>(acc[2 * i])) |
                 (static_cast<uint64_t>(static_cast<uint32_t>(acc[2 * i + 1])) << 32);
    }
    while (p256Cmp(r, kP256P) >= 0)
        p256SubRaw(r, r, kP256P);
}

inline void feSqr(P256Fe &r, const P256Fe &a) { feMul(r, a, a); }

PIANO_AKS_NOINLINE
void fePow(P256Fe &r, const P256Fe &base, const P256Fe &exp)
{
    P256Fe res = {{1, 0, 0, 0}};
    P256Fe cur = base;
    for (int i = 0; i < 256; ++i) {
        if ((exp.v[i >> 6] >> (i & 63)) & 1ULL)
            feMul(res, res, cur);
        feSqr(cur, cur);
    }
    r = res;
}

PIANO_AKS_NOINLINE
void feInv(P256Fe &r, const P256Fe &a)
{
    const P256Fe pm2 = {{0xfffffffffffffffdULL, 0x00000000ffffffffULL, 0x0000000000000000ULL, 0xffffffff00000001ULL}};
    fePow(r, a, pm2);
}

PIANO_AKS_NOINLINE
void scMul(P256Fe &r, const P256Fe &a, const P256Fe &b)
{
    P256Fe res = {};
    for (int i = 255; i >= 0; --i) {
        p256ModAdd(res, res, res, kP256N);
        if ((a.v[i >> 6] >> (i & 63)) & 1ULL)
            p256ModAdd(res, res, b, kP256N);
    }
    r = res;
}

PIANO_AKS_NOINLINE
void scInv(P256Fe &r, const P256Fe &a)
{
    const P256Fe nm2 = {{0xf3b9cac2fc63254fULL, 0xbce6faada7179e84ULL, 0xffffffffffffffffULL, 0xffffffff00000000ULL}};
    P256Fe res = {{1, 0, 0, 0}};
    P256Fe cur = a;
    for (int i = 0; i < 256; ++i) {
        if ((nm2.v[i >> 6] >> (i & 63)) & 1ULL)
            scMul(res, res, cur);
        scMul(cur, cur, cur);
    }
    r = res;
}

struct P256Jac {
    P256Fe x, y, z;
    bool inf() const { return p256IsZero(z); }
};

PIANO_AKS_NOINLINE
void ptDouble(P256Jac &r, const P256Jac &pt)
{
    if (pt.inf() || p256IsZero(pt.y)) {
        r = P256Jac{{}, {}, {}};
        return;
    }
    P256Fe delta, gamma, beta, alpha, t1, t2, x3, y3, z3;
    feSqr(delta, pt.z);
    feSqr(gamma, pt.y);
    feMul(beta, pt.x, gamma);
    feSub(t1, pt.x, delta);
    feAdd(t2, pt.x, delta);
    feMul(alpha, t1, t2);
    feAdd(t1, alpha, alpha);
    feAdd(alpha, t1, alpha);
    feSqr(x3, alpha);
    feAdd(t1, beta, beta);
    feAdd(t1, t1, t1);
    feAdd(t2, t1, t1);
    feSub(x3, x3, t2);
    feSub(t1, t1, x3);
    feMul(y3, alpha, t1);
    feSqr(t2, gamma);
    feAdd(t2, t2, t2);
    feAdd(t2, t2, t2);
    feAdd(t2, t2, t2);
    feSub(y3, y3, t2);
    feAdd(t1, pt.y, pt.z);
    feSqr(t1, t1);
    feSub(t1, t1, gamma);
    feSub(z3, t1, delta);
    r.x = x3; r.y = y3; r.z = z3;
}

PIANO_AKS_NOINLINE
void ptAdd(P256Jac &r, const P256Jac &pt1, const P256Jac &pt2)
{
    if (pt1.inf()) { r = pt2; return; }
    if (pt2.inf()) { r = pt1; return; }
    P256Fe z1z1, z2z2, u1, u2, s1, s2, h, ii, j, rval, v, t1, x3, y3, z3;
    feSqr(z1z1, pt1.z);
    feSqr(z2z2, pt2.z);
    feMul(u1, pt1.x, z2z2);
    feMul(u2, pt2.x, z1z1);
    feMul(t1, pt2.z, z2z2);
    feMul(s1, pt1.y, t1);
    feMul(t1, pt1.z, z1z1);
    feMul(s2, pt2.y, t1);
    if (p256Cmp(u1, u2) == 0) {
        if (p256Cmp(s1, s2) == 0)
            ptDouble(r, pt1);
        else
            r = P256Jac{{}, {}, {}};
        return;
    }
    feSub(h, u2, u1);
    feAdd(ii, h, h);
    feSqr(ii, ii);
    feMul(j, h, ii);
    feSub(rval, s2, s1);
    feAdd(rval, rval, rval);
    feMul(v, u1, ii);
    feSqr(x3, rval);
    feSub(x3, x3, j);
    feAdd(t1, v, v);
    feSub(x3, x3, t1);
    feSub(t1, v, x3);
    feMul(y3, rval, t1);
    feMul(t1, s1, j);
    feAdd(t1, t1, t1);
    feSub(y3, y3, t1);
    feAdd(t1, pt1.z, pt2.z);
    feSqr(t1, t1);
    feSub(t1, t1, z1z1);
    feSub(t1, t1, z2z2);
    feMul(z3, t1, h);
    r.x = x3; r.y = y3; r.z = z3;
}

PIANO_AKS_NOINLINE
bool ptMulAffine(const P256Fe &k, const P256Fe &px, const P256Fe &py, P256Fe &qxOut, P256Fe &qyOut)
{
    const P256Jac base{px, py, {{1, 0, 0, 0}}};
    P256Jac acc{{}, {}, {}};
    for (int i = 255; i >= 0; --i) {
        ptDouble(acc, acc);
        if ((k.v[i >> 6] >> (i & 63)) & 1ULL)
            ptAdd(acc, acc, base);
    }
    if (acc.inf())
        return false;
    P256Fe zi, zi2, zi3;
    feInv(zi, acc.z);
    feSqr(zi2, zi);
    feMul(zi3, zi2, zi);
    feMul(qxOut, acc.x, zi2);
    feMul(qyOut, acc.y, zi3);
    return true;
}

bool p256IsOnCurve(const P256Fe &x, const P256Fe &y)
{
    if (p256Cmp(x, kP256P) >= 0 || p256Cmp(y, kP256P) >= 0)
        return false;
    P256Fe y2, x2, x3, ax, rhs;
    feSqr(y2, y);
    feSqr(x2, x);
    feMul(x3, x2, x);
    feAdd(ax, x, x);
    feAdd(ax, ax, x);
    feSub(rhs, x3, ax);
    feAdd(rhs, rhs, kP256B);
    return p256Cmp(y2, rhs) == 0;
}

PIANO_AKS_NOINLINE
bool p256DecompressX(const P256Fe &x, bool oddY, P256Fe &yOut)
{
    if (p256Cmp(x, kP256P) >= 0)
        return false;
    P256Fe x2, x3, ax, rhs, y, check;
    feSqr(x2, x);
    feMul(x3, x2, x);
    feAdd(ax, x, x);
    feAdd(ax, ax, x);
    feSub(rhs, x3, ax);
    feAdd(rhs, rhs, kP256B);
    fePow(y, rhs, kP256PPlus1Div4);
    feSqr(check, y);
    if (p256Cmp(check, rhs) != 0)
        return false;
    if (((y.v[0] & 1ULL) != 0) != oddY)
        feNeg(y, y);
    yOut = y;
    return true;
}

bool p256ScalarValid(const uint8_t dBytes[32], P256Fe &dOut)
{
    p256FromBytes(dBytes, dOut);
    return !p256IsZero(dOut) && p256Cmp(dOut, kP256N) < 0;
}

PIANO_AKS_NOINLINE
bool p256DeriveCompactPub(const uint8_t dBytes[32], uint8_t pub32[32])
{
    P256Fe d, qx, qy;
    if (!p256ScalarValid(dBytes, d))
        return false;
    if (!ptMulAffine(d, kP256Gx, kP256Gy, qx, qy) || (qy.v[0] & 1ULL) != 0)
        return false;
    p256ToBytes(qx, pub32);
    return true;
}

PIANO_AKS_NOINLINE
bool p256GenerateKeyPair(uint8_t dBytes[32], uint8_t pub32[32])
{
    for (int attempt = 0; attempt < 32; ++attempt) {
        read_random(dBytes, 32);
        P256Fe d;
        p256FromBytes(dBytes, d);
        if (p256IsZero(d) || p256Cmp(d, kP256N) >= 0)
            continue;
        P256Fe qx, qy;
        if (!ptMulAffine(d, kP256Gx, kP256Gy, qx, qy))
            continue;
        if ((qy.v[0] & 1ULL) != 0) {
            p256SubRaw(d, kP256N, d);
            p256ToBytes(d, dBytes);
        }
        p256ToBytes(qx, pub32);
        wipe(&d, sizeof(d));
        return true;
    }
    wipe(dBytes, 32);
    return false;
}

PIANO_AKS_NOINLINE
void p256HmacSha256(const uint8_t key[32], const uint8_t *msg1, size_t len1,
                     const uint8_t *msg2, size_t len2,
                     const uint8_t *msg3, size_t len3, uint8_t out[32])
{
    uint8_t pad[64];
    uint8_t inner[32];
    SHA256_CTX ctx;

    for (size_t i = 0; i < 32; ++i)
        pad[i] = static_cast<uint8_t>(key[i] ^ 0x36U);
    for (size_t i = 32; i < 64; ++i)
        pad[i] = 0x36U;
    SHA256_Init(&ctx);
    SHA256_Update(&ctx, pad, sizeof(pad));
    if (msg1 && len1)
        SHA256_Update(&ctx, msg1, len1);
    if (msg2 && len2)
        SHA256_Update(&ctx, msg2, len2);
    if (msg3 && len3)
        SHA256_Update(&ctx, msg3, len3);
    SHA256_Final(inner, &ctx);

    for (size_t i = 0; i < 32; ++i)
        pad[i] = static_cast<uint8_t>(key[i] ^ 0x5cU);
    for (size_t i = 32; i < 64; ++i)
        pad[i] = 0x5cU;
    SHA256_Init(&ctx);
    SHA256_Update(&ctx, pad, sizeof(pad));
    SHA256_Update(&ctx, inner, sizeof(inner));
    SHA256_Final(out, &ctx);

    wipe(pad, sizeof(pad));
    wipe(inner, sizeof(inner));
    wipe(&ctx, sizeof(ctx));
}

size_t encodeDerUnsignedInt(const uint8_t in[32], uint8_t *out)
{
    size_t start = 0;
    while (start < 31 && in[start] == 0)
        ++start;
    const size_t rawLen = 32 - start;
    const bool needPad = (in[start] & 0x80U) != 0;
    out[0] = 0x02;
    out[1] = static_cast<uint8_t>(rawLen + (needPad ? 1U : 0U));
    size_t pos = 2;
    if (needPad)
        out[pos++] = 0x00;
    memcpy(out + pos, in + start, rawLen);
    return pos + rawLen;
}

PIANO_AKS_NOINLINE
bool p256SignDigest(const uint8_t dBytes[32], const uint8_t *digest, size_t digestLen,
                    uint8_t derOut[kP256MaxDerSigBytes], size_t &derLenOut)
{
    derLenOut = 0;
    if (!digest || digestLen == 0)
        return false;
    P256Fe d;
    if (!p256ScalarValid(dBytes, d))
        return false;

    uint8_t h1Bytes[32] = {};
    const size_t copyLen = (digestLen >= 32) ? 32 : digestLen;
    memcpy(h1Bytes + (32 - copyLen), digest, copyLen);
    P256Fe z;
    p256FromBytes(h1Bytes, z);
    while (p256Cmp(z, kP256N) >= 0)
        p256SubRaw(z, z, kP256N);
    p256ToBytes(z, h1Bytes);

    uint8_t V[32], K[32];
    memset(V, 0x01, sizeof(V));
    memset(K, 0x00, sizeof(K));
    const uint8_t zero = 0x00, one = 0x01;
    uint8_t privMsg[64];
    memcpy(privMsg, dBytes, 32);
    memcpy(privMsg + 32, h1Bytes, 32);

    p256HmacSha256(K, V, 32, &zero, 1, privMsg, 64, K);
    p256HmacSha256(K, V, 32, nullptr, 0, nullptr, 0, V);
    p256HmacSha256(K, V, 32, &one, 1, privMsg, 64, K);
    p256HmacSha256(K, V, 32, nullptr, 0, nullptr, 0, V);
    wipe(privMsg, sizeof(privMsg));

    bool ok = false;
    for (int attempt = 0; attempt < 32; ++attempt) {
        uint8_t T[32];
        p256HmacSha256(K, V, 32, nullptr, 0, nullptr, 0, T);
        memcpy(V, T, 32);
        P256Fe k;
        p256FromBytes(T, k);
        wipe(T, sizeof(T));
        if (!p256IsZero(k) && p256Cmp(k, kP256N) < 0) {
            P256Fe rx, ry, r, kinv, rd, zprd, s;
            if (ptMulAffine(k, kP256Gx, kP256Gy, rx, ry)) {
                r = rx;
                while (p256Cmp(r, kP256N) >= 0)
                    p256SubRaw(r, r, kP256N);
                if (!p256IsZero(r)) {
                    scInv(kinv, k);
                    scMul(rd, r, d);
                    p256ModAdd(zprd, z, rd, kP256N);
                    scMul(s, kinv, zprd);
                    if (!p256IsZero(s)) {
                        if (p256Cmp(s, kP256NHalf) > 0)
                            p256SubRaw(s, kP256N, s);
                        uint8_t rBytes[32], sBytes[32], intsBuf[70];
                        p256ToBytes(r, rBytes);
                        p256ToBytes(s, sBytes);
                        const size_t rLen = encodeDerUnsignedInt(rBytes, intsBuf);
                        const size_t sLen = encodeDerUnsignedInt(sBytes, intsBuf + rLen);
                        const size_t seqContent = rLen + sLen;
                        derOut[0] = 0x30;
                        derOut[1] = static_cast<uint8_t>(seqContent);
                        memcpy(derOut + 2, intsBuf, seqContent);
                        derLenOut = 2 + seqContent;
                        wipe(rBytes, sizeof(rBytes));
                        wipe(sBytes, sizeof(sBytes));
                        ok = true;
                    }
                    wipe(&kinv, sizeof(kinv));
                    wipe(&rd, sizeof(rd));
                    wipe(&zprd, sizeof(zprd));
                    wipe(&s, sizeof(s));
                }
            }
            wipe(&k, sizeof(k));
            if (ok)
                break;
        }
        p256HmacSha256(K, V, 32, &zero, 1, nullptr, 0, K);
        p256HmacSha256(K, V, 32, nullptr, 0, nullptr, 0, V);
    }

    wipe(V, sizeof(V));
    wipe(K, sizeof(K));
    wipe(&d, sizeof(d));
    return ok;
}

PIANO_AKS_NOINLINE
bool p256ComputeShared(const uint8_t dBytes[32], const uint8_t *peerPub, size_t peerLen,
                       uint8_t sharedOut[32])
{
    if (!peerPub)
        return false;
    P256Fe d, px, py;
    if (!p256ScalarValid(dBytes, d))
        return false;
    if (peerLen == 65 && peerPub[0] == 0x04) {
        p256FromBytes(peerPub + 1, px);
        p256FromBytes(peerPub + 33, py);
        if (!p256IsOnCurve(px, py)) {
            wipe(&d, sizeof(d));
            return false;
        }
    } else if (peerLen == 33 && (peerPub[0] == 0x02 || peerPub[0] == 0x03)) {
        p256FromBytes(peerPub + 1, px);
        if (!p256DecompressX(px, peerPub[0] == 0x03, py)) {
            wipe(&d, sizeof(d));
            return false;
        }
    } else if (peerLen == 32) {
        p256FromBytes(peerPub, px);
        if (!p256DecompressX(px, false, py)) {
            wipe(&d, sizeof(d));
            return false;
        }
    } else {
        wipe(&d, sizeof(d));
        return false;
    }

    P256Fe sx, sy;
    const bool ok = ptMulAffine(d, px, py, sx, sy);
    wipe(&d, sizeof(d));
    if (!ok)
        return false;
    p256ToBytes(sx, sharedOut);
    return true;
}

void buildWrapAad(int64_t bc, int64_t kt, const uint8_t kid[16], uint8_t aad[34])
{
    aad[0] = 'W';
    aad[1] = 'K';
    putLe64(aad + 2, static_cast<uint64_t>(bc));
    putLe64(aad + 10, static_cast<uint64_t>(kt));
    memcpy(aad + 18, kid, 16);
}

void buildDataAad(const char domain[3], const uint8_t kid[16], uint8_t aad[19])
{
    memcpy(aad, domain, 3);
    memcpy(aad + 3, kid, 16);
}

PIANO_AKS_NOINLINE bool kemDerivePub(int64_t kt, const uint8_t itemKey[32], ScopedDataBuf &pubOut)
{
    const size_t pubLen = softaks::kem::kemPubBytes(kt);
    if (pubLen == 0)
        return false;
    ScopedDataBuf wsBuf;
    if (!wsBuf.alloc(sizeof(softaks::kem::Workspace)) || !pubOut.alloc(pubLen))
        return false;
    auto *ws = reinterpret_cast<softaks::kem::Workspace *>(wsBuf.ptr);
    size_t gotLen = 0;
    return softaks::kem::derivePublicKey(kt, itemKey, *ws, pubOut.ptr, pubLen, gotLen) && gotLen == pubLen;
}

PIANO_AKS_NOINLINE bool kemEncapsulate(int64_t kt, const uint8_t *pubPtr, size_t pubLen,
                                       ScopedDataBuf &ctOut, uint8_t ssOut[32])
{
    const size_t ctLen = softaks::kem::kemCtBytes(kt);
    if (ctLen == 0)
        return false;
    ScopedDataBuf wsBuf;
    if (!wsBuf.alloc(sizeof(softaks::kem::Workspace)) || !ctOut.alloc(ctLen))
        return false;
    uint8_t rand32[32];
    read_random(rand32, sizeof(rand32));
    auto *ws = reinterpret_cast<softaks::kem::Workspace *>(wsBuf.ptr);
    size_t gotCtLen = 0;
    const bool ok = softaks::kem::encapsulate(kt, pubPtr, pubLen, rand32, *ws, ctOut.ptr, ctLen, gotCtLen, ssOut) &&
                    gotCtLen == ctLen;
    wipe(rand32, sizeof(rand32));
    return ok;
}

PIANO_AKS_NOINLINE bool kemDecapsulate(int64_t kt, const uint8_t itemKey[32],
                                       const uint8_t *ctPtr, size_t ctLen, uint8_t ssOut[32])
{
    ScopedDataBuf wsBuf;
    if (!wsBuf.alloc(sizeof(softaks::kem::Workspace)))
        return false;
    auto *ws = reinterpret_cast<softaks::kem::Workspace *>(wsBuf.ptr);
    return softaks::kem::decapsulate(kt, itemKey, ctPtr, ctLen, *ws, ssOut);
}

bool buildRefKeyBlob(const uint8_t devKey[SHA256_DIGEST_LENGTH], int64_t bc, int64_t kt,
                     const uint8_t kid[16], const uint8_t itemKey[32],
                     const uint8_t *edTlv, size_t edTlvLen,
                     ScopedDataBuf &out, size_t &outLen, const uint8_t *pubBytes = nullptr,
                     size_t pubLen = 0)
{
    uint8_t aad[34];
    uint8_t wrapped[32 + kRefKeyOverhead];
    buildWrapAad(bc, kt, kid, aad);
    aeadSeal(devKey, aad, sizeof(aad), itemKey, 32, wrapped);
    wipe(aad, sizeof(aad));

    uint8_t kvEnc[9], ktEnc[9], bcEnc[9];
    const size_t kvLen = derSignedIntContent(1, kvEnc);
    const size_t ktLen = derSignedIntContent(kt, ktEnc);
    const size_t bcLen = derSignedIntContent(bc, bcEnc);
    size_t rkContent = derEntrySize(2, derTlvSize(kvLen)) +
                       derEntrySize(2, derTlvSize(ktLen)) +
                       derEntrySize(2, derTlvSize(bcLen)) +
                       derEntrySize(3, derTlvSize(16)) +
                       derEntrySize(1, derTlvSize(sizeof(wrapped)));
    if (pubBytes && pubLen > 0)
        rkContent += derEntrySize(3, derTlvSize(pubLen));
    const size_t rkTlvSize = derTlvSize(rkContent);
    size_t outerContent = derEntrySize(2, rkTlvSize);
    if (edTlv && edTlvLen > 0)
        outerContent += derEntrySize(2, edTlvLen);
    const size_t totalSize = derTlvSize(outerContent);

    DerBuf db;
    if (!db.init(totalSize)) {
        wipe(wrapped, sizeof(wrapped));
        return false;
    }
    db.putTlvHeader(0x31, outerContent);
    db.putDictKey("rk", rkTlvSize);
    db.putTlvHeader(0x31, rkContent);
    db.putDictInt("kv", 1);
    db.putDictInt("kt", kt);
    db.putDictInt("bc", bc);
    db.putDictOctet("kid", kid, 16);
    db.putDictOctet("d", wrapped, sizeof(wrapped));
    wipe(wrapped, sizeof(wrapped));
    if (pubBytes && pubLen > 0)
        db.putDictOctet("pub", pubBytes, pubLen);
    if (edTlv && edTlvLen > 0)
        db.putDictRawTlv("ed", edTlv, edTlvLen);
    if (!db.ok || db.pos != totalSize)
        return false;
    out = static_cast<ScopedDataBuf &&>(db.buf);
    outLen = totalSize;
    return true;
}

bool parseAndUnsealRefKeyBlob(const uint8_t devKey[SHA256_DIGEST_LENGTH],
                              const uint8_t *blob, size_t blobLen,
                              int64_t &bc, int64_t &kt, uint8_t kid[16],
                              uint8_t itemKey[32], DerTlv &edOut, bool &hasEd,
                              ScopedDataBuf *pubOut = nullptr, bool *hasPubOut = nullptr)
{
    hasEd = false;
    if (hasPubOut)
        *hasPubOut = false;
    if (pubOut)
        pubOut->reset();
    DerTlv rkTlv;
    if (!findDerDictValue(blob, blobLen, "rk", rkTlv) || rkTlv.tag != 0x31)
        return false;
    hasEd = findDerDictValue(blob, blobLen, "ed", edOut);

    const uint8_t *rkBytes = rkTlv.hdr;
    const size_t rkBytesLen = static_cast<size_t>(rkTlv.next - rkTlv.hdr);
    DerTlv kvTlv, ktTlv, bcTlv, kidTlv, dTlv;
    int64_t kv = 0;
    if (!findDerDictValue(rkBytes, rkBytesLen, "kv", kvTlv) || !decodeDerInt64(kvTlv, kv) || kv < 1)
        return false;
    if (!findDerDictValue(rkBytes, rkBytesLen, "kt", ktTlv) || !decodeDerInt64(ktTlv, kt))
        return false;
    if (!findDerDictValue(rkBytes, rkBytesLen, "bc", bcTlv) || !decodeDerInt64(bcTlv, bc))
        return false;
    if (!findDerDictValue(rkBytes, rkBytesLen, "kid", kidTlv) || kidTlv.tag != 0x04 || kidTlv.valLen != 16)
        return false;
    if (!findDerDictValue(rkBytes, rkBytesLen, "d", dTlv) || dTlv.tag != 0x04 ||
        dTlv.valLen != 32 + kRefKeyOverhead)
        return false;

    DerTlv pubTlv;
    const bool hasPub = findDerDictValue(rkBytes, rkBytesLen, "pub", pubTlv);
    if (hasPub) {
        if (pubTlv.tag != 0x04)
            return false;
        if (isEcP256KeyType(kt)) {
            if (pubTlv.valLen != kP256KeyBytes)
                return false;
        } else if (isKemKeyType(kt)) {
            if (pubTlv.valLen != softaks::kem::kemPubBytes(kt))
                return false;
        } else if (pubTlv.valLen == 0 || pubTlv.valLen > softaks::kem::kMaxPubBytes) {
            return false;
        }
    }

    memcpy(kid, kidTlv.val, 16);
    uint8_t aad[34];
    buildWrapAad(bc, kt, kid, aad);
    const bool ok = aeadOpen(devKey, aad, sizeof(aad), dTlv.val, dTlv.valLen, itemKey);
    wipe(aad, sizeof(aad));
    if (!ok)
        return false;
    if (isEcP256KeyType(kt)) {
        if (!hasPub) {
            wipe(itemKey, 32);
            return false;
        }
        uint8_t expectedPub[kP256KeyBytes];
        const bool pubValid = p256DeriveCompactPub(itemKey, expectedPub) &&
                              timingsafe_bcmp(expectedPub, pubTlv.val, kP256KeyBytes) == 0;
        wipe(expectedPub, sizeof(expectedPub));
        if (!pubValid) {
            wipe(itemKey, 32);
            return false;
        }
    } else if (isKemKeyType(kt)) {
        if (!hasPub) {
            wipe(itemKey, 32);
            return false;
        }
        ScopedDataBuf expectedPub;
        const bool pubValid = kemDerivePub(kt, itemKey, expectedPub) &&
                              expectedPub.size == pubTlv.valLen &&
                              timingsafe_bcmp(expectedPub.ptr, pubTlv.val, pubTlv.valLen) == 0;
        if (!pubValid) {
            wipe(itemKey, 32);
            return false;
        }
    }
    if (pubOut && hasPub) {
        if (!pubOut->alloc(pubTlv.valLen)) {
            wipe(itemKey, 32);
            return false;
        }
        memcpy(pubOut->ptr, pubTlv.val, pubTlv.valLen);
    }
    if (hasPubOut)
        *hasPubOut = hasPub;
    return true;
}

void generateRefKeySecret(uint8_t itemKey[32], uint8_t kid[16])
{
    read_random(itemKey, 32);
    read_random(kid, 16);
    kid[6] = static_cast<uint8_t>((kid[6] & 0x0f) | 0x40);
    kid[8] = static_cast<uint8_t>((kid[8] & 0x3f) | 0x80);
}

bool parseCreateOptions(const uint8_t *req, size_t reqLen, int64_t &bc, int64_t &kt,
                        const uint8_t *&edPtr, size_t &edLen)
{
    bc = 0;
    kt = kRefKeyTypeSym;
    edPtr = nullptr;
    edLen = 0;
    DerTlv tlv;
    if (findDerDictValue(req, reqLen, "bc", tlv) && !decodeDerInt64(tlv, bc))
        return false;
    if (findDerDictValue(req, reqLen, "kt", tlv) && !decodeDerInt64(tlv, kt))
        return false;
    if (findDerDictValue(req, reqLen, "ed", tlv)) {
        edPtr = tlv.hdr;
        edLen = static_cast<size_t>(tlv.next - tlv.hdr);
    }
    return true;
}

IOReturn parseReqRk(const uint8_t *req, size_t reqLen, const uint8_t devKey[SHA256_DIGEST_LENGTH],
                    int64_t &bc, int64_t &kt, uint8_t kid[16], uint8_t itemKey[32],
                    DerTlv &edOut, bool &hasEd, ScopedDataBuf *pubOut = nullptr, bool *hasPubOut = nullptr)
{
    DerTlv rkTlv;
    if (!findDerDictValue(req, reqLen, "rk", rkTlv) || rkTlv.tag != 0x31)
        return kIOReturnBadArgument;
    if (!parseAndUnsealRefKeyBlob(devKey, rkTlv.hdr, static_cast<size_t>(rkTlv.next - rkTlv.hdr),
                                  bc, kt, kid, itemKey, edOut, hasEd, pubOut, hasPubOut)) {
        return kAksError;
    }
    return kIOReturnSuccess;
}

IOReturn writeOctetOrRaw(IOExternalMethodArguments *args, const uint8_t *bytes, size_t len,
                         bool rawOutput, size_t &outLenOut)
{
    if (rawOutput) {
        const IOReturn rc = writeOutput(args, bytes, len);
        if (rc == kIOReturnSuccess)
            outLenOut = len;
        return rc;
    }
    const size_t tlvLen = derTlvSize(len);
    DerBuf outDer;
    if (!outDer.init(tlvLen))
        return kIOReturnNoMemory;
    outDer.putTlv(0x04, bytes, len);
    if (!outDer.ok || outDer.pos != tlvLen)
        return kIOReturnError;
    const IOReturn rc = writeOutput(args, outDer.buf.ptr, tlvLen);
    if (rc == kIOReturnSuccess)
        outLenOut = tlvLen;
    return rc;
}

IOReturn writeRefKeyBlob(IOExternalMethodArguments *args, const uint8_t devKey[SHA256_DIGEST_LENGTH],
                         int64_t bc, int64_t kt, const uint8_t kid[16], const uint8_t itemKey[32],
                         const uint8_t *edPtr, size_t edLen, size_t &outLenOut,
                         const uint8_t *pubBytes = nullptr, size_t pubLen = 0)
{
    ScopedDataBuf blob;
    size_t blobLen = 0;
    if (!buildRefKeyBlob(devKey, bc, kt, kid, itemKey, edPtr, edLen, blob, blobLen, pubBytes, pubLen))
        return kIOReturnNoMemory;
    const IOReturn rc = writeOutput(args, blob.ptr, blobLen);
    if (rc == kIOReturnSuccess)
        outLenOut = blobLen;
    return rc;
}

IOReturn sealDataWithKey(const uint8_t itemKey[32], const uint8_t kid[16], bool isWrap,
                         const DerTlv &dataTlv, ScopedDataBuf &ctBuf, size_t &ctLenOut)
{
    if (dataTlv.tag != 0x04 || dataTlv.valLen > kMaxRefKeyBytes - 128)
        return kIOReturnBadArgument;
    ctLenOut = dataTlv.valLen + kRefKeyOverhead;
    if (!ctBuf.alloc(ctLenOut))
        return kIOReturnNoMemory;
    uint8_t aad[19];
    buildDataAad(isWrap ? "WRP" : "ENC", kid, aad);
    aeadSeal(itemKey, aad, sizeof(aad), dataTlv.val, dataTlv.valLen, ctBuf.ptr);
    wipe(aad, sizeof(aad));
    return kIOReturnSuccess;
}

IOReturn handleRefKeyOpImpl(IOExternalMethodArguments *args, char opOut[16], size_t &inLenOut, size_t &outLenOut,
                            uint8_t *inHeadOut = nullptr, size_t *inHeadLenOut = nullptr)
{
    opOut[0] = '?';
    opOut[1] = '\0';
    inLenOut = 0;
    outLenOut = 0;
    if (inHeadLenOut)
        *inHeadLenOut = 0;
    if (args->scalarInputCount != 1 || !args->scalarInput || args->scalarOutputCount != 0)
        return kIOReturnBadArgument;

    ScopedDataBuf reqBuf;
    IOReturn rc = readInput(args, reqBuf, kMaxRefKeyBytes);
    if (rc != kIOReturnSuccess)
        return rc;
    inLenOut = reqBuf.size;
    if (inHeadOut && inHeadLenOut) {
        const size_t headLen = reqBuf.size < 64 ? reqBuf.size : 64;
        if (headLen > 0)
            memcpy(inHeadOut, reqBuf.ptr, headLen);
        *inHeadLenOut = headLen;
    }

    DerTlv opTlv;
    if (!findDerDictValue(reqBuf.ptr, reqBuf.size, "o", opTlv) ||
        opTlv.tag != 0x0c || opTlv.valLen == 0 || opTlv.valLen >= 16) {
        return kIOReturnBadArgument;
    }
    memcpy(opOut, opTlv.val, opTlv.valLen);
    opOut[opTlv.valLen] = '\0';
    if (strlen(opOut) != opTlv.valLen) {
        opOut[0] = '?';
        opOut[1] = '\0';
        return kIOReturnBadArgument;
    }

    bool rawOutput = false;
    DerTlv roTlv;
    if (findDerDictValue(reqBuf.ptr, reqBuf.size, "ro", roTlv)) {
        int64_t roVal = 0;
        if (!decodeDerInt64(roTlv, roVal))
            return kIOReturnBadArgument;
        rawOutput = (roVal != 0);
    }

    KeyBytes devKey;
    if (!deviceKey(devKey.data))
        return kAksError;

    if (strcmp(opOut, "oc") == 0) {
        int64_t bc = 0, kt = kRefKeyTypeSym;
        const uint8_t *edPtr = nullptr;
        size_t edLen = 0;
        if (!parseCreateOptions(reqBuf.ptr, reqBuf.size, bc, kt, edPtr, edLen))
            return kIOReturnBadArgument;
        KeyBytes itemKey;
        uint8_t kid[16];
        if (isEcP256KeyType(kt)) {
            uint8_t pub32[kP256KeyBytes];
            generateRefKeySecret(itemKey.data, kid);
            if (!p256GenerateKeyPair(itemKey.data, pub32))
                return kAksError;
            const IOReturn wrc = writeRefKeyBlob(args, devKey.data, bc, kt, kid, itemKey.data, edPtr, edLen,
                                                 outLenOut, pub32, sizeof(pub32));
            wipe(pub32, sizeof(pub32));
            return wrc;
        } else if (isKemKeyType(kt)) {
            generateRefKeySecret(itemKey.data, kid);
            ScopedDataBuf kemPub;
            if (!kemDerivePub(kt, itemKey.data, kemPub))
                return kAksError;
            return writeRefKeyBlob(args, devKey.data, bc, kt, kid, itemKey.data, edPtr, edLen, outLenOut,
                                   kemPub.ptr, kemPub.size);
        } else if (kt == kRefKeyTypeSym) {
            generateRefKeySecret(itemKey.data, kid);
            return writeRefKeyBlob(args, devKey.data, bc, kt, kid, itemKey.data, edPtr, edLen, outLenOut);
        } else {
            return kAksUnsupported;
        }
    }

    const bool isEncrypt = (strcmp(opOut, "oe") == 0);
    const bool isWrap = (strcmp(opOut, "ow") == 0);
    if (isEncrypt || isWrap) {
        int64_t bc = 0, kt = 1;
        uint8_t kid[16];
        KeyBytes itemKey;
        DerTlv edOut;
        bool hasEd = false;
        rc = parseReqRk(reqBuf.ptr, reqBuf.size, devKey.data, bc, kt, kid, itemKey.data, edOut, hasEd);
        if (rc != kIOReturnSuccess)
            return rc;
        DerTlv dataTlv;
        if (!findDerDictValue(reqBuf.ptr, reqBuf.size, "d", dataTlv))
            return kIOReturnBadArgument;
        ScopedDataBuf ctBuf;
        size_t ctLen = 0;
        rc = sealDataWithKey(itemKey.data, kid, isWrap, dataTlv, ctBuf, ctLen);
        if (rc != kIOReturnSuccess)
            return rc;
        return writeOctetOrRaw(args, ctBuf.ptr, ctLen, rawOutput, outLenOut);
    }

    const bool isDecrypt = (strcmp(opOut, "od") == 0);
    const bool isUnwrap = (strcmp(opOut, "ouw") == 0);
    if (isDecrypt || isUnwrap) {
        int64_t bc = 0, kt = 1;
        uint8_t kid[16];
        KeyBytes itemKey;
        DerTlv edOut;
        bool hasEd = false;
        rc = parseReqRk(reqBuf.ptr, reqBuf.size, devKey.data, bc, kt, kid, itemKey.data, edOut, hasEd);
        if (rc != kIOReturnSuccess)
            return rc;
        DerTlv dataTlv;
        if (!findDerDictValue(reqBuf.ptr, reqBuf.size, "d", dataTlv) || dataTlv.tag != 0x04)
            return kIOReturnBadArgument;
        if (dataTlv.valLen < kRefKeyOverhead)
            return kAksError;
        const size_t ptLen = dataTlv.valLen - kRefKeyOverhead;
        ScopedDataBuf ptBuf;
        if (ptLen > 0 && !ptBuf.alloc(ptLen))
            return kIOReturnNoMemory;
        uint8_t aad[19];
        buildDataAad(isUnwrap ? "WRP" : "ENC", kid, aad);
        const bool ok = aeadOpen(itemKey.data, aad, sizeof(aad), dataTlv.val, dataTlv.valLen, ptBuf.ptr);
        wipe(aad, sizeof(aad));
        if (!ok)
            return kAksError;
        return writeOctetOrRaw(args, ptBuf.ptr, ptLen, rawOutput, outLenOut);
    }

    const bool isCreateEncrypt = (strcmp(opOut, "ocwe") == 0);
    const bool isCreateWrap = (strcmp(opOut, "ocww") == 0);
    if (isCreateEncrypt || isCreateWrap) {
        int64_t bc = 0, kt = 1;
        const uint8_t *edPtr = nullptr;
        size_t edLen = 0;
        if (!parseCreateOptions(reqBuf.ptr, reqBuf.size, bc, kt, edPtr, edLen))
            return kIOReturnBadArgument;
        DerTlv dataTlv;
        if (!findDerDictValue(reqBuf.ptr, reqBuf.size, "d", dataTlv))
            return kIOReturnBadArgument;
        KeyBytes itemKey;
        uint8_t kid[16];
        generateRefKeySecret(itemKey.data, kid);
        ScopedDataBuf rkBuf;
        size_t rkLen = 0;
        if (!buildRefKeyBlob(devKey.data, bc, kt, kid, itemKey.data, edPtr, edLen, rkBuf, rkLen))
            return kIOReturnNoMemory;
        ScopedDataBuf ctBuf;
        size_t ctLen = 0;
        rc = sealDataWithKey(itemKey.data, kid, isCreateWrap, dataTlv, ctBuf, ctLen);
        if (rc != kIOReturnSuccess)
            return rc;
        const size_t setContent = derEntrySize(2, rkLen) + derEntrySize(1, derTlvSize(ctLen));
        const size_t totalLen = derTlvSize(setContent);
        DerBuf outDer;
        if (!outDer.init(totalLen))
            return kIOReturnNoMemory;
        outDer.putTlvHeader(0x31, setContent);
        outDer.putDictRawTlv("rk", rkBuf.ptr, rkLen);
        outDer.putDictOctet("d", ctBuf.ptr, ctLen);
        if (!outDer.ok || outDer.pos != totalLen)
            return kIOReturnError;
        rc = writeOutput(args, outDer.buf.ptr, totalLen);
        if (rc == kIOReturnSuccess)
            outLenOut = totalLen;
        return rc;
    }

    if (strcmp(opOut, "odel") == 0) {
        DerTlv rkTlv;
        if (!findDerDictValue(reqBuf.ptr, reqBuf.size, "rk", rkTlv) || rkTlv.tag != 0x31 ||
            !validateDerDict(rkTlv.hdr, static_cast<size_t>(rkTlv.next - rkTlv.hdr))) {
            return kIOReturnBadArgument;
        }
        return writeOutput(args, nullptr, 0);
    }

    if (strcmp(opOut, "osgn") == 0) {
        int64_t bc = 0, kt = 1;
        uint8_t kid[16];
        KeyBytes itemKey;
        DerTlv edOut;
        bool hasEd = false;
        rc = parseReqRk(reqBuf.ptr, reqBuf.size, devKey.data, bc, kt, kid, itemKey.data, edOut, hasEd);
        if (rc != kIOReturnSuccess)
            return rc;
        if (!isEcP256KeyType(kt))
            return kAksUnsupported;
        DerTlv dataTlv;
        if (!findDerDictValue(reqBuf.ptr, reqBuf.size, "d", dataTlv) || dataTlv.tag != 0x04 ||
            dataTlv.valLen == 0 || dataTlv.valLen > 64) {
            return kIOReturnBadArgument;
        }
        uint8_t sigDer[kP256MaxDerSigBytes];
        size_t sigLen = 0;
        if (!p256SignDigest(itemKey.data, dataTlv.val, dataTlv.valLen, sigDer, sigLen))
            return kAksError;
        return writeOctetOrRaw(args, sigDer, sigLen, rawOutput, outLenOut);
    }

    if (strcmp(opOut, "ock") == 0) {
        int64_t bc = 0, kt = 1;
        uint8_t kid[16];
        KeyBytes itemKey;
        DerTlv edOut;
        bool hasEd = false;
        rc = parseReqRk(reqBuf.ptr, reqBuf.size, devKey.data, bc, kt, kid, itemKey.data, edOut, hasEd);
        if (rc != kIOReturnSuccess)
            return rc;
        if (!isEcP256KeyType(kt))
            return kAksUnsupported;
        DerTlv peerTlv;
        if (!findDerDictValue(reqBuf.ptr, reqBuf.size, "pub", peerTlv) &&
            !findDerDictValue(reqBuf.ptr, reqBuf.size, "d", peerTlv)) {
            return kIOReturnBadArgument;
        }
        if (peerTlv.tag != 0x04)
            return kIOReturnBadArgument;
        uint8_t shared[kP256KeyBytes];
        if (!p256ComputeShared(itemKey.data, peerTlv.val, peerTlv.valLen, shared))
            return kAksError;
        rc = writeOctetOrRaw(args, shared, sizeof(shared), rawOutput, outLenOut);
        wipe(shared, sizeof(shared));
        return rc;
    }

    if (strcmp(opOut, "okd") == 0) {
        int64_t bc = 0, kt = 1;
        uint8_t kid[16];
        KeyBytes itemKey;
        DerTlv edOut;
        bool hasEd = false;
        rc = parseReqRk(reqBuf.ptr, reqBuf.size, devKey.data, bc, kt, kid, itemKey.data, edOut, hasEd);
        if (rc != kIOReturnSuccess)
            return rc;
        if (!isKemKeyType(kt))
            return kAksUnsupported;
        DerTlv dataTlv;
        if (!findDerDictValue(reqBuf.ptr, reqBuf.size, "d", dataTlv) || dataTlv.tag != 0x04)
            return kIOReturnBadArgument;
        if (dataTlv.valLen != softaks::kem::kemCtBytes(kt))
            return kIOReturnBadArgument;
        uint8_t ss[softaks::kem::kSharedSecretBytes];
        if (!kemDecapsulate(kt, itemKey.data, dataTlv.val, dataTlv.valLen, ss)) {
            wipe(ss, sizeof(ss));
            return kAksError;
        }
        rc = writeOctetOrRaw(args, ss, sizeof(ss), rawOutput, outLenOut);
        wipe(ss, sizeof(ss));
        return rc;
    }

    if (strcmp(opOut, "oke") == 0) {
        int64_t kt = 0;
        const uint8_t *pubPtr = nullptr;
        size_t pubLen = 0;
        ScopedDataBuf unsealedPub;
        DerTlv rkTlv;
        if (findDerDictValue(reqBuf.ptr, reqBuf.size, "rk", rkTlv)) {
            if (rkTlv.tag != 0x31)
                return kIOReturnBadArgument;
            const uint8_t *rkDict = rkTlv.hdr;
            size_t rkDictLen = static_cast<size_t>(rkTlv.next - rkTlv.hdr);
            DerTlv innerRk;
            if (findDerDictValue(rkDict, rkDictLen, "rk", innerRk)) {
                if (innerRk.tag != 0x31)
                    return kIOReturnBadArgument;
                rkDict = innerRk.hdr;
                rkDictLen = static_cast<size_t>(innerRk.next - innerRk.hdr);
            }
            DerTlv dTlv;
            if (findDerDictValue(rkDict, rkDictLen, "d", dTlv)) {
                int64_t bc = 0;
                uint8_t kid[16];
                KeyBytes itemKey;
                DerTlv edOut;
                bool hasEd = false, hasPub = false;
                rc = parseReqRk(reqBuf.ptr, reqBuf.size, devKey.data, bc, kt, kid, itemKey.data, edOut, hasEd,
                                &unsealedPub, &hasPub);
                if (rc != kIOReturnSuccess)
                    return rc;
                if (!isKemKeyType(kt))
                    return kAksUnsupported;
                if (!hasPub)
                    return kIOReturnBadArgument;
                pubPtr = unsealedPub.ptr;
                pubLen = unsealedPub.size;
            } else {
                DerTlv ktTlv, pubTlv;
                if (!findDerDictValue(rkDict, rkDictLen, "kt", ktTlv) || !decodeDerInt64(ktTlv, kt))
                    return kIOReturnBadArgument;
                if (!isKemKeyType(kt))
                    return kAksUnsupported;
                if (!findDerDictValue(rkDict, rkDictLen, "pub", pubTlv) || pubTlv.tag != 0x04 ||
                    pubTlv.valLen != softaks::kem::kemPubBytes(kt)) {
                    return kIOReturnBadArgument;
                }
                pubPtr = pubTlv.val;
                pubLen = pubTlv.valLen;
            }
        } else {
            DerTlv ktTlv, pubTlv;
            if (!findDerDictValue(reqBuf.ptr, reqBuf.size, "kt", ktTlv) || !decodeDerInt64(ktTlv, kt))
                return kIOReturnBadArgument;
            if (!isKemKeyType(kt))
                return kAksUnsupported;
            if (!findDerDictValue(reqBuf.ptr, reqBuf.size, "pub", pubTlv) || pubTlv.tag != 0x04 ||
                pubTlv.valLen != softaks::kem::kemPubBytes(kt)) {
                return kIOReturnBadArgument;
            }
            pubPtr = pubTlv.val;
            pubLen = pubTlv.valLen;
        }
        ScopedDataBuf ctBuf;
        uint8_t ss[softaks::kem::kSharedSecretBytes];
        if (!kemEncapsulate(kt, pubPtr, pubLen, ctBuf, ss)) {
            wipe(ss, sizeof(ss));
            return kAksError;
        }
        const size_t setContent = derEntrySize(1, derTlvSize(ctBuf.size)) +
                                  derEntrySize(3, derTlvSize(sizeof(ss)));
        const size_t totalLen = derTlvSize(setContent);
        DerBuf outDer;
        if (!outDer.init(totalLen)) {
            wipe(ss, sizeof(ss));
            return kIOReturnNoMemory;
        }
        outDer.putTlvHeader(0x31, setContent);
        outDer.putDictOctet("d", ctBuf.ptr, ctBuf.size);
        outDer.putDictOctet("ock", ss, sizeof(ss));
        wipe(ss, sizeof(ss));
        if (!outDer.ok || outDer.pos != totalLen)
            return kIOReturnError;
        rc = writeOutput(args, outDer.buf.ptr, totalLen);
        if (rc == kIOReturnSuccess)
            outLenOut = totalLen;
        return rc;
    }

    if (strcmp(opOut, "oa") == 0)
        return kAksUnsupported;

    if (strcmp(opOut, "oskc") == 0) {
        int64_t oldBc = 0, kt = 1;
        uint8_t kid[16];
        ScopedDataBuf pubBuf;
        bool hasPub = false;
        KeyBytes itemKey;
        DerTlv edOut;
        bool hasEd = false;
        rc = parseReqRk(reqBuf.ptr, reqBuf.size, devKey.data, oldBc, kt, kid, itemKey.data, edOut, hasEd,
                        &pubBuf, &hasPub);
        if (rc != kIOReturnSuccess)
            return rc;
        DerTlv bcTlv;
        int64_t newBc = 0;
        if (!findDerDictValue(reqBuf.ptr, reqBuf.size, "bc", bcTlv) || !decodeDerInt64(bcTlv, newBc))
            return kIOReturnBadArgument;
        const uint8_t *edPtr = hasEd ? edOut.hdr : nullptr;
        size_t edLen = hasEd ? static_cast<size_t>(edOut.next - edOut.hdr) : 0;
        DerTlv topEd;
        if (findDerDictValue(reqBuf.ptr, reqBuf.size, "ed", topEd)) {
            edPtr = topEd.hdr;
            edLen = static_cast<size_t>(topEd.next - topEd.hdr);
        }
        return writeRefKeyBlob(args, devKey.data, newBc, kt, kid, itemKey.data, edPtr, edLen, outLenOut,
                               hasPub ? pubBuf.ptr : nullptr, hasPub ? pubBuf.size : 0);
    }

    if (strcmp(opOut, "orwk") == 0) {
        int64_t bc = 0, kt = 1;
        uint8_t kid[16];
        ScopedDataBuf pubBuf;
        bool hasPub = false;
        KeyBytes itemKey;
        DerTlv edOut;
        bool hasEd = false;
        rc = parseReqRk(reqBuf.ptr, reqBuf.size, devKey.data, bc, kt, kid, itemKey.data, edOut, hasEd,
                        &pubBuf, &hasPub);
        if (rc != kIOReturnSuccess)
            return rc;
        DerTlv dbhTlv;
        if (findDerDictValue(reqBuf.ptr, reqBuf.size, "dbh", dbhTlv)) {
            int64_t dbh = 0;
            if (!decodeDerInt64(dbhTlv, dbh))
                return kIOReturnBadArgument;
        }
        const uint8_t *edPtr = hasEd ? edOut.hdr : nullptr;
        const size_t edLen = hasEd ? static_cast<size_t>(edOut.next - edOut.hdr) : 0;
        return writeRefKeyBlob(args, devKey.data, bc, kt, kid, itemKey.data, edPtr, edLen, outLenOut,
                               hasPub ? pubBuf.ptr : nullptr, hasPub ? pubBuf.size : 0);
    }

    if (strcmp(opOut, "ovk") == 0) {
        int64_t bc = 0, kt = 1;
        uint8_t kid[16];
        KeyBytes itemKey;
        DerTlv edOut;
        bool hasEd = false;
        rc = parseReqRk(reqBuf.ptr, reqBuf.size, devKey.data, bc, kt, kid, itemKey.data, edOut, hasEd);
        if (rc != kIOReturnSuccess)
            return rc;
        return writeOutput(args, nullptr, 0);
    }

    return kAksUnsupported;
}

__attribute__((noinline)) void logSeTokenRefKeyErr(uint32_t errIdx, const char *op, int bh, size_t inLen,
                                                   size_t outLen, IOReturn rc, const uint8_t *inHead,
                                                   size_t inHeadLen)
{
    if (errIdx < 8 && inHead && inHeadLen > 0) {
        static const char kHexDigits[] = "0123456789abcdef";
        const size_t n = inHeadLen <= 64 ? inHeadLen : 64;
        char hex[129];
        for (size_t i = 0; i < n; ++i) {
            hex[i * 2] = kHexDigits[inHead[i] >> 4];
            hex[i * 2 + 1] = kHexDigits[inHead[i] & 0x0f];
        }
        hex[n * 2] = '\0';
        IOLog("AppleKeyStore[setoken-err]: pid=%d op=%s bh=%d in=%u out=%u rc=0x%x inBuf[%u]=%s\n",
              proc_selfpid(), op, bh, static_cast<unsigned>(inLen), static_cast<unsigned>(outLen),
              static_cast<unsigned>(rc), static_cast<unsigned>(n), hex);
        return;
    }
    IOLog("AppleKeyStore[setoken-err]: pid=%d op=%s bh=%d in=%u out=%u rc=0x%x\n",
          proc_selfpid(), op, bh, static_cast<unsigned>(inLen), static_cast<unsigned>(outLen),
          static_cast<unsigned>(rc));
}

IOReturn handleRefKeyOp(IOExternalMethodArguments *args, bool isSeToken = false)
{
    char op[16] = {'?', '\0'};
    size_t inLen = 0, outLen = 0;
    uint8_t inHead[64] = {};
    size_t inHeadLen = 0;
    const bool wantHead = isSeToken && __atomic_load_n(&gSeTokenRefKeyErrLogCount, __ATOMIC_RELAXED) < 8;
    const IOReturn rc = handleRefKeyOpImpl(args, op, inLen, outLen, wantHead ? inHead : nullptr,
                                           wantHead ? &inHeadLen : nullptr);
    const int bh = (args->scalarInputCount >= 1 && args->scalarInput)
                       ? static_cast<int>(static_cast<int32_t>(args->scalarInput[0]))
                       : 0;
    if (__atomic_load_n(&gRefKeyLogCount, __ATOMIC_RELAXED) < 32 &&
        __atomic_fetch_add(&gRefKeyLogCount, 1, __ATOMIC_RELAXED) < 32) {
        IOLog("AppleKeyStore[rk]: op=%s bh=%d in=%u out=%u rc=0x%x\n",
              op, bh, static_cast<unsigned>(inLen), static_cast<unsigned>(outLen),
              static_cast<unsigned>(rc));
    }
    if (isSeToken && rc != kIOReturnSuccess &&
        __atomic_load_n(&gSeTokenRefKeyErrLogCount, __ATOMIC_RELAXED) < 32) {
        const uint32_t errIdx = __atomic_fetch_add(&gSeTokenRefKeyErrLogCount, 1, __ATOMIC_RELAXED);
        if (errIdx < 32)
            logSeTokenRefKeyErr(errIdx, op, bh, inLen, outLen, rc, wantHead ? inHead : nullptr, inHeadLen);
    }
    return rc;
}

bool hasEntitlement(task_t task, const char *name)
{
    if (!task)
        return false;
    OSObject *value = IOUserClient::copyClientEntitlement(task, name);
    const bool ok = value == kOSBooleanTrue;
    if (value)
        value->release();
    return ok;
}

bool isAuthUiRole1Process(const char *who)
{
    return strcmp(who, "coreautha") == 0 ||
           strncmp(who, "LocalAuthentica", 15) == 0 ||
           strncmp(who, "CoreAuth", 8) == 0;
}

bool isAuthOrKeybagProcess(const char *who)
{
    return isAuthUiRole1Process(who) ||
           strcmp(who, "coreauthd") == 0 ||
           strcmp(who, "SecurityAgent") == 0 ||
           strncmp(who, "AuthorizationHos", 16) == 0 ||
           strcmp(who, "loginwindow") == 0 ||
           strcmp(who, "keybagd") == 0;
}

bool isSeTokenProcess(const char *who)
{
    if (!who || !who[0])
        return false;
    // proc_name() truncates 17-char "com.apple.setoken" to MAXCOMLEN-1 (15 chars: "com.apple.setok").
    return strcmp(who, "ctkd") == 0 ||
           strcmp(who, "setoken") == 0 ||
           (strncmp(who, "com.apple.setok", 15) == 0 &&
            (who[15] == '\0' || strcmp(who + 15, "en") == 0));
}

bool isIdentityServicesProcess(const char *who)
{
    return who && strncmp(who, "identityservices", 16) == 0 &&
           (who[16] == '\0' || strcmp(who + 16, "d") == 0);
}

bool isEcosystemServiceProcess(const char *who)
{
    if (!who || !who[0] || isAuthOrKeybagProcess(who))
        return false;
    // proc_name() truncates >16-char comm names to MAXCOMLEN=16 (e.g. "identityservices", "fairplaydeviceid").
    return strcmp(who, "akd") == 0 ||
           strcmp(who, "apsd") == 0 ||
           strcmp(who, "cloudd") == 0 ||
           strcmp(who, "bird") == 0 ||
           isIdentityServicesProcess(who) ||
           strcmp(who, "imagent") == 0 ||
           strcmp(who, "sharingd") == 0 ||
           strcmp(who, "rapportd") == 0 ||
           strcmp(who, "findmydeviced") == 0 ||
           strcmp(who, "searchpartyd") == 0 ||
           strcmp(who, "trustd") == 0 ||
           strcmp(who, "fairplayd") == 0 ||
           (strncmp(who, "fairplaydeviceid", 16) == 0 && (who[16] == '\0' || strcmp(who + 16, "entityd") == 0)) ||
           strcmp(who, "adid") == 0 ||
           strcmp(who, "accountsd") == 0 ||
           strcmp(who, "cdpd") == 0;
}
}  // namespace

class AppleKeyStoreUserClient final : public IOUserClient {
    OSDeclareDefaultStructors(AppleKeyStoreUserClient)
    UserBagStore *fStore = nullptr;
    uint32_t fCaps = 0;
    uint32_t fUid = 0;
    bool fReadOnlyState = false;
    bool fAllowUidState = false;
    bool fOwnUidStateOnly = false;
    uint8_t fAuthRole = 0;
    volatile uint32_t *fGracePeriod = nullptr;

    bool hasCap(uint32_t cap) const { return (fCaps & cap) != 0; }

    bool canQueryAllUidState(uint8_t role) const
    {
        return (fReadOnlyState && role == 0 && fAllowUidState) || (role == 0 && hasCap(kCapRefKey));
    }

    bool canQueryUidTarget(uint32_t uid) const
    {
        return fAllowUidState && (!fOwnUidStateOnly || uid == fUid);
    }

    IOReturn resolveUser(uint64_t raw, bool forCrypto, uint32_t &uidOut, int32_t &canonOut, bool &unlockedOut) const
    {
        int32_t h = 0;
        if (!fStore || !normHandle(raw, h))
            return kAksError;
        const bool stateQueryAllUids = canQueryAllUidState(fAuthRole);
        if (h == kStagingHandle) {
            if (!hasCap(kCapBags) || forCrypto)
                return kAksError;
            uint32_t uid = 0;
            bool unlocked = false;
            if (!fStore->queryStaging(uid, unlocked))
                return kAksError;
            uidOut = uid;
            canonOut = kStagingHandle;
            unlockedOut = unlocked;
            return kIOReturnSuccess;
        }
        if (h == kSessionHandle) {
            if (forCrypto && (!hasCap(kCapKeys) || fUid < kMinUserUid))
                return kAksError;
            if (!hasCap(kCapKeys) && !stateQueryAllUids)
                return kAksError;
            if (fUid < kMinUserUid) {
                if (!stateQueryAllUids)
                    return kAksError;
                uidOut = 0;
                canonOut = 0;
                unlockedOut = true;
                return kIOReturnSuccess;
            }
            bool unlocked = false;
            if (!fStore->queryUser(fUid, false, unlocked))
                return kAksError;
            uidOut = fUid;
            canonOut = static_cast<int32_t>(-static_cast<int64_t>(fUid));
            unlockedOut = unlocked;
            return kIOReturnSuccess;
        }
        if (h < -3) {
            const int64_t neg = -static_cast<int64_t>(h);
            if (neg < kMinUserUid || neg > 0x7fffffffLL)
                return kAksNotFound;
            const uint32_t uid = static_cast<uint32_t>(neg);
            if (hasCap(kCapBags) && !forCrypto) {
                bool unlocked = false;
                if (!fStore->queryUser(uid, true, unlocked))
                    return kAksNotFound;
                uidOut = uid;
                canonOut = h;
                unlockedOut = unlocked;
                return kIOReturnSuccess;
            }
            if (!forCrypto && stateQueryAllUids) {
                bool unlocked = false;
                if (!fStore->queryUser(uid, false, unlocked))
                    return kAksError;
                uidOut = uid;
                canonOut = h;
                unlockedOut = unlocked;
                return kIOReturnSuccess;
            }
            if (hasCap(kCapKeys) && fUid >= kMinUserUid && uid == fUid) {
                bool unlocked = false;
                if (!fStore->queryUser(uid, false, unlocked))
                    return kAksError;
                uidOut = uid;
                canonOut = h;
                unlockedOut = unlocked;
                return kIOReturnSuccess;
            }
            return kAksNotFound;
        }
        return kAksError;
    }

    bool resolveCryptoKey(uint64_t handle, uint64_t keyclass, uint8_t key[SHA256_DIGEST_LENGTH]) const
    {
        if (isSystemBag(handle))
            return deviceKey(key);
        uint32_t uid = 0;
        int32_t canon = 0;
        bool unlocked = false;
        return resolveUser(handle, true, uid, canon, unlocked) == kIOReturnSuccess && unlocked &&
               userClassKey(uid, static_cast<uint32_t>(keyclass), key);
    }

    IOReturn wrapKey(IOExternalMethodArguments *args) const
    {
        if (args->scalarInputCount != 2 || !args->scalarInput || !args->scalarOutput || args->scalarOutputCount != 1)
            return kIOReturnBadArgument;
        ScopedDataBuf plainBuf, blobBuf;
        IOReturn rc = readInput(args, plainBuf, kMaxKeyBytes);
        if (rc != kIOReturnSuccess)
            return rc;
        KeyBytes key;
        if (!resolveCryptoKey(args->scalarInput[0], args->scalarInput[1], key.data))
            return kAksError;
        if (!blobBuf.alloc(kTagBytes + plainBuf.size))
            return kIOReturnNoMemory;
        wrapTag(key.data, plainBuf.ptr, plainBuf.size, blobBuf.ptr);
        wrapStream(key.data, blobBuf.ptr, plainBuf.ptr, blobBuf.ptr + kTagBytes, plainBuf.size);
        rc = writeOutput(args, blobBuf.ptr, kTagBytes + plainBuf.size);
        if (rc == kIOReturnSuccess)
            args->scalarOutput[0] = args->scalarInput[1];
        return rc;
    }

    IOReturn unwrapKey(IOExternalMethodArguments *args) const
    {
        if (args->scalarInputCount != 2 || !args->scalarInput || args->scalarOutputCount != 0)
            return kIOReturnBadArgument;
        ScopedDataBuf blobBuf, plainBuf;
        IOReturn rc = readInput(args, blobBuf, kTagBytes + kMaxKeyBytes);
        if (rc != kIOReturnSuccess)
            return rc;
        if (blobBuf.size <= kTagBytes)
            return kIOReturnBadArgument;
        KeyBytes key;
        if (!resolveCryptoKey(args->scalarInput[0], args->scalarInput[1], key.data))
            return kAksError;
        const size_t plainLen = blobBuf.size - kTagBytes;
        if (!plainBuf.alloc(plainLen))
            return kIOReturnNoMemory;
        wrapStream(key.data, blobBuf.ptr, blobBuf.ptr + kTagBytes, plainBuf.ptr, plainLen);
        uint8_t tag[kTagBytes];
        wrapTag(key.data, plainBuf.ptr, plainLen, tag);
        const bool bad = (timingsafe_bcmp(tag, blobBuf.ptr, kTagBytes) != 0);
        wipe(tag, sizeof(tag));
        return bad ? kAksError : writeOutput(args, plainBuf.ptr, plainLen);
    }

    IOReturn bagUuid(IOExternalMethodArguments *args) const
    {
        if (args->scalarInputCount != 1 || !args->scalarInput)
            return kIOReturnBadArgument;
        const bool stateQueryAllUids = canQueryAllUidState(fAuthRole);
        uint32_t uid = 0;
        if (!isSystemBag(args->scalarInput[0])) {
            if (fReadOnlyState && stateQueryAllUids) {
                int32_t h = 0;
                if (!normHandle(args->scalarInput[0], h))
                    return kAksError;
                if (h == kSessionHandle)
                    uid = fUid;
                else if (h <= -static_cast<int32_t>(kMinUserUid))
                    uid = static_cast<uint32_t>(-static_cast<int64_t>(h));
                else
                    return kAksError;
                if (uid >= kMinUserUid && fAllowUidState && !canQueryUidTarget(uid))
                    return kAksNotFound;
            } else if (!fReadOnlyState) {
                int32_t canon = 0;
                bool unlocked = false;
                if (resolveUser(args->scalarInput[0], false, uid, canon, unlocked) != kIOReturnSuccess)
                    return kAksError;
            }
        }
        if (uid >= kMinUserUid) {
            uint8_t uuid[16];
            if (!userBagUuid(uid, uuid))
                return kAksError;
            args->scalarOutputCount = 0;
            const IOReturn rc = writeOutput(args, uuid, sizeof(uuid));
            wipe(uuid, sizeof(uuid));
            return rc;
        }
        KeyBytes key;
        if (!deviceKey(key.data))
            return kAksError;
        const uint8_t label = 'U';
        uint8_t digest[SHA256_DIGEST_LENGTH];
        SHA256_CTX ctx;
        SHA256_Init(&ctx);
        SHA256_Update(&ctx, key.data, SHA256_DIGEST_LENGTH);
        SHA256_Update(&ctx, &label, 1);
        SHA256_Final(digest, &ctx);
        args->scalarOutputCount = 0;
        const IOReturn rc = writeOutput(args, digest, 16);
        wipe(digest, sizeof(digest));
        return rc;
    }

    IOReturn handleConfigGet(IOExternalMethodArguments *args) const
    {
        if (args->scalarInputCount > 1 || (args->scalarInputCount == 1 && !args->scalarInput) ||
            args->scalarOutputCount != 0)
            return kIOReturnBadArgument;
        uint8_t der[128];
        const uint32_t gp = fGracePeriod ? __atomic_load_n(fGracePeriod, __ATOMIC_ACQUIRE) : 300u;
        const size_t n = encodeDeviceConfig(der, sizeof(der), gp);
        const IOReturn rc = n ? writeOutput(args, der, n) : kIOReturnNoSpace;
        if (__atomic_fetch_add(&gConfigLogCount, 1, __ATOMIC_RELAXED) < 8) {
            const uint64_t s0 = (args->scalarInputCount > 0 && args->scalarInput) ? args->scalarInput[0] : 0;
            IOLog("AppleKeyStore[cfg]: sel=31 in=%u s0=0x%llx rc=0x%x\n",
                  static_cast<unsigned>(args->scalarInputCount),
                  static_cast<unsigned long long>(s0), static_cast<unsigned>(rc));
        }
        return rc;
    }

    bool fvDeviceBag(uint64_t raw) const
    {
        int32_t h = 0;
        if (!normHandle(raw, h))
            return false;
        if (h == 0 || h == -3)
            return true;
        return h <= -static_cast<int32_t>(kMinUserUid);
    }

    IOReturn fvBegin(uint8_t master[SHA256_DIGEST_LENGTH]) const
    {
        if (fReadOnlyState)
            return kIOReturnNotPermitted;
        if (!hasCap(kCapFileVault))
            return kIOReturnNotPermitted;
        if (!deriveFvMasterKey(master))
            return kIOReturnNotReady;
        return kIOReturnSuccess;
    }

    IOReturn handleLockDevice(IOExternalMethodArguments *args) const
    {
        if (fReadOnlyState)
            return kIOReturnNotPermitted;
        if (!hasCap(kCapDevice))
            return kIOReturnNotPermitted;
        if (args->scalarInputCount != 1 || !args->scalarInput || args->scalarOutputCount != 0)
            return kIOReturnBadArgument;
        if (!fvDeviceBag(args->scalarInput[0]))
            return kIOReturnBadArgument;
        return kIOReturnSuccess;
    }

    IOReturn handleUnlockDevice(IOExternalMethodArguments *args) const
    {
        if (fReadOnlyState)
            return kIOReturnNotPermitted;
        if (!hasCap(kCapDevice))
            return kIOReturnNotPermitted;
        if (!args->scalarInput || args->scalarOutputCount != 0)
            return kIOReturnBadArgument;
        if (args->scalarInputCount != 3 && args->scalarInputCount != 4)
            return kIOReturnBadArgument;
        if (args->scalarInputCount == 4 && args->scalarInput[3] != 0)
            return kIOReturnNotPermitted;
        if (!fvDeviceBag(args->scalarInput[0]))
            return kIOReturnBadArgument;
        if (args->scalarInput[2] > 1024)
            return kIOReturnBadArgument;
        return kIOReturnSuccess;
    }

    IOReturn handleSetConfiguration(IOExternalMethodArguments *args) const
    {
        if (fReadOnlyState)
            return kIOReturnNotPermitted;
        if (!hasCap(kCapDevice) && !hasCap(kCapConfig))
            return kIOReturnNotPermitted;
        if (args->scalarInputCount != 3 || !args->scalarInput || args->scalarOutputCount != 0)
            return kIOReturnBadArgument;
        if (!fvDeviceBag(args->scalarInput[0]))
            return kIOReturnBadArgument;
        const uint64_t len = args->scalarInput[2];
        if (len == 0 || len > 1024)
            return kIOReturnBadArgument;
        ScopedDataBuf der;
        IOReturn rc = fvReadUserDer(args->scalarInput[1], len, der);
        if (rc != kIOReturnSuccess)
            return rc;
        DerTlv outer;
        if (!parseDerTlv(der.ptr, der.ptr + der.size, outer) || outer.tag != 0x31 || outer.next != der.ptr + der.size)
            return kIOReturnBadArgument;
        bool hasGp = false, hasPass = false, hasAcm = false;
        int64_t grace = 0;
        const uint8_t *cur = outer.val;
        while (cur < outer.next) {
            DerTlv entry, key, val;
            if (!parseDerTlv(cur, outer.next, entry) || entry.tag != 0x30)
                return kIOReturnBadArgument;
            if (!parseDerTlv(entry.val, entry.next, key) || key.tag != 0x0c)
                return kIOReturnBadArgument;
            if (!parseDerTlv(key.next, entry.next, val) || val.next != entry.next)
                return kIOReturnBadArgument;
            if (key.valLen == 2 && memcmp(key.val, "gp", 2) == 0) {
                int64_t v = 0;
                if (!decodeDerInt64(val, v) || v < 0 || v > 0x7fffffffLL)
                    return kIOReturnBadArgument;
                grace = v;
                hasGp = true;
            } else if (key.valLen == 1 && key.val[0] == 'p' && val.tag == 0x04 && val.valLen > 0) {
                hasPass = true;
            } else if (key.valLen == 4 && memcmp(key.val, "acmh", 4) == 0 && val.tag == 0x04 && val.valLen > 0) {
                hasAcm = true;
            }
            cur = entry.next;
        }
        if (hasAcm && !hasPass && !hasCap(kCapConfig) && !hasCap(kCapDevice))
            return kIOReturnNotPermitted;
        if (hasGp && fGracePeriod)
            __atomic_store_n(fGracePeriod, static_cast<uint32_t>(grace), __ATOMIC_RELEASE);
        return kIOReturnSuccess;
    }

    IOReturn handleGetConfiguration15(IOExternalMethodArguments *args) const
    {
        if ((fCaps & (kCapState | kCapDevice)) != (kCapState | kCapDevice))
            return kIOReturnNotPermitted;
        return handleConfigGet(args);
    }

    IOReturn handleFvGetSize(IOExternalMethodArguments *args) const
    {
        uint8_t master[SHA256_DIGEST_LENGTH];
        IOReturn rc = fvBegin(master);
        wipe(master, sizeof(master));
        if (rc != kIOReturnSuccess)
            return rc;
        if (args->scalarInputCount != 1 || !args->scalarInput || args->scalarOutputCount != 1 || !args->scalarOutput)
            return kIOReturnBadArgument;
        if (args->scalarInput[0] != kFvTypeAccessToken && args->scalarInput[0] != kFvTypeVerifier)
            return kIOReturnBadArgument;
        ScopedDataBuf in;
        rc = readInput(args, in, 128);
        if (rc != kIOReturnSuccess)
            return rc;
        FvTlvList tl;
        if (!fvParseDerSequence(in.ptr, in.size, tl) || tl.count != 1 || tl.items[0].len > 24)
            return kIOReturnBadArgument;
        args->scalarOutput[0] = kFvBlobBytes;
        return kIOReturnSuccess;
    }

    IOReturn handleFvNewKek(IOExternalMethodArguments *args) const
    {
        uint8_t master[SHA256_DIGEST_LENGTH];
        IOReturn rc = fvBegin(master);
        FvCtxGuard guard;
        ScopedDataBuf der;
        FvTlvList tl;
        uint8_t kek[32], kid[16], salt[16], blob[kFvBlobBytes];
        if (rc == kIOReturnSuccess && !guard.alloc())
            rc = kIOReturnNoMemory;
        if (rc == kIOReturnSuccess)
            memcpy(guard.p->master, master, sizeof(master));
        do {
            if (rc != kIOReturnSuccess)
                break;
            if (args->scalarInputCount != 3 || !args->scalarInput || args->scalarOutputCount != 0) {
                rc = kIOReturnBadArgument;
                break;
            }
            if ((args->scalarInput[0] >> 32) != 0) {
                rc = kIOReturnBadArgument;
                break;
            }
            rc = fvReadUserDer(args->scalarInput[1], args->scalarInput[2], der);
            if (rc != kIOReturnSuccess)
                break;
            if (!fvParseDerSequence(der.ptr, der.size, tl) || tl.count != 3 ||
                tl.items[0].len > 24 || tl.items[1].len > 1024 || tl.items[2].len != 16) {
                rc = kIOReturnBadArgument;
                break;
            }
            read_random(kek, static_cast<u_int>(sizeof(kek)));
            read_random(kid, static_cast<u_int>(sizeof(kid)));
            read_random(salt, static_cast<u_int>(sizeof(salt)));
            fvWrapVerifier(guard.p, tl.items[2].val, tl.items[1].val, tl.items[1].len, kek, kid, salt, blob);
            rc = fvWriteBlobResponse(args, blob);
        } while (0);
        wipe(master, sizeof(master));
        wipe(kek, sizeof(kek));
        wipe(kid, sizeof(kid));
        wipe(salt, sizeof(salt));
        wipe(blob, sizeof(blob));
        return rc;
    }

    IOReturn handleFvNewVek(IOExternalMethodArguments *args) const
    {
        uint8_t master[SHA256_DIGEST_LENGTH];
        IOReturn rc = fvBegin(master);
        FvCtxGuard guard;
        ScopedDataBuf der;
        FvTlvList tl;
        uint8_t kek[32], vek[32], kid[16], salt[16], blob[kFvBlobBytes];
        if (rc == kIOReturnSuccess && !guard.alloc())
            rc = kIOReturnNoMemory;
        if (rc == kIOReturnSuccess)
            memcpy(guard.p->master, master, sizeof(master));
        do {
            if (rc != kIOReturnSuccess)
                break;
            if (args->scalarInputCount != 2 || !args->scalarInput || args->scalarOutputCount != 0) {
                rc = kIOReturnBadArgument;
                break;
            }
            rc = fvReadUserDer(args->scalarInput[0], args->scalarInput[1], der);
            if (rc != kIOReturnSuccess)
                break;
            if (!fvParseDerSequence(der.ptr, der.size, tl) || tl.count != 4 ||
                tl.items[0].len > 24 || tl.items[1].len > 1024 ||
                (tl.items[2].len != 0 && tl.items[2].len != kFvBlobBytes) || tl.items[3].len != 16) {
                rc = kIOReturnBadArgument;
                break;
            }
            const bool bound = tl.items[2].len == kFvBlobBytes;
            if (!bound && tl.items[1].len != 0) {
                rc = kIOReturnBadArgument;
                break;
            }
            if (bound) {
                rc = fvUnwrapVerifier(guard.p, tl.items[2].val, tl.items[1].val, tl.items[1].len, kek);
                if (rc != kIOReturnSuccess)
                    break;
            }
            read_random(vek, static_cast<u_int>(sizeof(vek)));
            read_random(kid, static_cast<u_int>(sizeof(kid)));
            read_random(salt, static_cast<u_int>(sizeof(salt)));
            fvWrapToken(guard.p, tl.items[3].val, bound ? 0u : kFvFlagUnbound, bound ? kek : nullptr,
                        vek, kid, salt, blob);
            rc = fvWriteBlobResponse(args, blob);
        } while (0);
        wipe(master, sizeof(master));
        wipe(kek, sizeof(kek));
        wipe(vek, sizeof(vek));
        wipe(kid, sizeof(kid));
        wipe(salt, sizeof(salt));
        wipe(blob, sizeof(blob));
        return rc;
    }

    IOReturn handleFvRewrap(IOExternalMethodArguments *args) const
    {
        uint8_t master[SHA256_DIGEST_LENGTH];
        IOReturn rc = fvBegin(master);
        FvCtxGuard guard;
        ScopedDataBuf der;
        FvTlvList tl;
        uint8_t kek[32], kid[16], salt[16], blob[kFvBlobBytes];
        if (rc == kIOReturnSuccess && !guard.alloc())
            rc = kIOReturnNoMemory;
        if (rc == kIOReturnSuccess)
            memcpy(guard.p->master, master, sizeof(master));
        do {
            if (rc != kIOReturnSuccess)
                break;
            if (args->scalarInputCount != 2 || !args->scalarInput || args->scalarOutputCount != 0) {
                rc = kIOReturnBadArgument;
                break;
            }
            rc = fvReadUserDer(args->scalarInput[0], args->scalarInput[1], der);
            if (rc != kIOReturnSuccess)
                break;
            if (!fvParseDerSequence(der.ptr, der.size, tl) || tl.count != 5 ||
                tl.items[0].len > 24 || tl.items[1].len > 1024 || tl.items[2].len != kFvBlobBytes ||
                tl.items[3].len != 16 || tl.items[4].len > 1024) {
                rc = kIOReturnBadArgument;
                break;
            }
            rc = fvUnwrapVerifier(guard.p, tl.items[2].val, tl.items[1].val, tl.items[1].len, kek);
            if (rc != kIOReturnSuccess)
                break;
            read_random(kid, static_cast<u_int>(sizeof(kid)));
            read_random(salt, static_cast<u_int>(sizeof(salt)));
            fvWrapVerifier(guard.p, tl.items[3].val, tl.items[4].val, tl.items[4].len, kek, kid, salt, blob);
            rc = fvWriteBlobResponse(args, blob);
        } while (0);
        wipe(master, sizeof(master));
        wipe(kek, sizeof(kek));
        wipe(kid, sizeof(kid));
        wipe(salt, sizeof(salt));
        wipe(blob, sizeof(blob));
        return rc;
    }

    IOReturn handleFvVerify(IOExternalMethodArguments *args) const
    {
        uint8_t master[SHA256_DIGEST_LENGTH];
        IOReturn rc = fvBegin(master);
        FvCtxGuard guard;
        ScopedDataBuf der;
        FvTlvList tl;
        FvTokenFields tok{};
        uint8_t kek[32];
        if (rc == kIOReturnSuccess && !guard.alloc())
            rc = kIOReturnNoMemory;
        if (rc == kIOReturnSuccess)
            memcpy(guard.p->master, master, sizeof(master));
        do {
            if (rc != kIOReturnSuccess)
                break;
            if (args->scalarInputCount != 3 || !args->scalarInput || args->scalarOutputCount != 0) {
                rc = kIOReturnBadArgument;
                break;
            }
            if ((args->scalarInput[2] >> 32) != 0) {
                rc = kIOReturnBadArgument;
                break;
            }
            if ((args->scalarInput[2] & 2u) != 0 && !hasCap(kCapDomainSelect)) {
                rc = kIOReturnNotPermitted;
                break;
            }
            rc = fvReadUserDer(args->scalarInput[0], args->scalarInput[1], der);
            if (rc != kIOReturnSuccess)
                break;
            if (!fvParseDerSequence(der.ptr, der.size, tl) || tl.count != 5 ||
                tl.items[0].len > 24 || tl.items[1].len > 1024 || tl.items[2].len != kFvBlobBytes ||
                tl.items[3].len != kFvBlobBytes) {
                rc = kIOReturnBadArgument;
                break;
            }
            if (tl.items[4].len != 0) {
                rc = kIOReturnNotPermitted;
                break;
            }
            rc = fvUnwrapVerifier(guard.p, tl.items[2].val, tl.items[1].val, tl.items[1].len, kek);
            if (rc != kIOReturnSuccess)
                break;
            rc = fvUnwrapToken(guard.p, tl.items[3].val, kek, tok);
            if (rc != kIOReturnSuccess)
                break;
            rc = fvWriteEmptySequence(args);
        } while (0);
        wipe(master, sizeof(master));
        wipe(kek, sizeof(kek));
        wipe(&tok, sizeof(tok));
        return rc;
    }

    IOReturn handleFvSetProtection(IOExternalMethodArguments *args) const
    {
        if (args->scalarInputCount >= 1 && args->scalarInput &&
            args->scalarInput[0] == kFvOpSidpStatus && args->scalarOutputCount == 0) {
            return writeOutput(args, kFvSidpStatusReply, sizeof(kFvSidpStatusReply));
        }
        if (fReadOnlyState)
            return kIOReturnNotPermitted;
        if (!hasCap(kCapFileVault))
            return kIOReturnNotPermitted;
        uint8_t master[SHA256_DIGEST_LENGTH];
        if (!deriveFvMasterKey(master))
            return kIOReturnNotReady;
        IOReturn rc = kIOReturnSuccess;
        FvCtxGuard guard;
        ScopedDataBuf der;
        FvTlvList tl;
        FvTokenFields tok{};
        uint8_t kek[32], blob[kFvBlobBytes];
        if (!guard.alloc())
            rc = kIOReturnNoMemory;
        if (rc == kIOReturnSuccess)
            memcpy(guard.p->master, master, sizeof(master));
        do {
            if (rc != kIOReturnSuccess)
                break;
            if (args->scalarInputCount != 4 || !args->scalarInput || args->scalarOutputCount != 0) {
                rc = kIOReturnBadArgument;
                break;
            }
            const uint64_t op = args->scalarInput[0], flags = args->scalarInput[1];
            if ((op >> 32) != 0 || (flags >> 32) != 0) {
                rc = kIOReturnBadArgument;
                break;
            }
            if (op == 16 || op == 17) {
                rc = kAksUnsupportedMode;
                break;
            }
            if (op != 3) {
                rc = kAksError;
                break;
            }
            if (flags != 0) {
                rc = kIOReturnBadArgument;
                break;
            }
            rc = fvReadUserDer(args->scalarInput[2], args->scalarInput[3], der);
            if (rc != kIOReturnSuccess)
                break;
            if (!fvParseDerSequence(der.ptr, der.size, tl) || tl.count != 4 ||
                tl.items[0].len > 24 || tl.items[1].len > 1024 || tl.items[2].len != kFvBlobBytes ||
                tl.items[3].len != kFvBlobBytes) {
                rc = kIOReturnBadArgument;
                break;
            }
            rc = fvUnwrapVerifier(guard.p, tl.items[2].val, tl.items[1].val, tl.items[1].len, kek);
            if (rc != kIOReturnSuccess)
                break;
            rc = fvUnwrapToken(guard.p, tl.items[3].val, nullptr, tok);
            if (rc != kIOReturnSuccess)
                break;
            fvWrapToken(guard.p, tok.uuid, 0u, kek, tok.vek, tok.kid, tok.salt, blob);
            rc = fvWriteBlobResponse(args, blob);
        } while (0);
        wipe(master, sizeof(master));
        wipe(kek, sizeof(kek));
        wipe(blob, sizeof(blob));
        wipe(&tok, sizeof(tok));
        return rc;
    }

    IOReturn handleFvGetBlobState(IOExternalMethodArguments *args) const
    {
        if (fReadOnlyState)
            return kIOReturnNotPermitted;
        if (!hasCap(kCapFileVault))
            return kIOReturnNotPermitted;
        uint8_t master[SHA256_DIGEST_LENGTH];
        if (!deriveFvMasterKey(master))
            return kIOReturnNotReady;
        IOReturn rc = kIOReturnSuccess;
        FvCtxGuard guard;
        ScopedDataBuf in;
        FvTlvList tl;
        if (args->scalarInputCount != 0 || args->scalarOutputCount != 0)
            rc = kIOReturnBadArgument;
        else
            rc = readInput(args, in, 512);
        if (rc == kIOReturnSuccess && !guard.alloc())
            rc = kIOReturnNoMemory;
        if (rc == kIOReturnSuccess)
            memcpy(guard.p->master, master, sizeof(master));
        if (rc == kIOReturnSuccess) {
            if (!fvParseDerSequence(in.ptr, in.size, tl) || tl.count != 2 ||
                tl.items[0].len > 24 || tl.items[1].len != kFvBlobBytes)
                rc = kIOReturnBadArgument;
        }
        if (rc == kIOReturnSuccess)
            rc = fvValidateBlob(guard.p, tl.items[1].val);
        if (rc == kIOReturnSuccess)
            rc = fvWriteBlobState(args, tl.items[1].val);
        wipe(master, sizeof(master));
        return rc;
    }

    IOReturn dispatchReadOnlyMethod(uint32_t selector, IOExternalMethodArguments *args, uint8_t role, uint32_t mode)
    {
        const bool allowUidState = (role == 0 && fAllowUidState) || (role != 0 && mode == 5);
        const bool returnNotFoundOnUidBag = !allowUidState;
        int64_t sls = kUnlockedState;
        uint64_t lockVal = kUnlockedSinceBoot;
        if (role != 0) {
            if (mode == 3 &&
                (selector == kSelDeviceState || selector == kSelExtendedDeviceState ||
                 selector == kSelLockState)) {
                return kAksNotFound;
            }
            if (mode == 4 &&
                (selector == kSelDeviceState || selector == kSelExtendedDeviceState ||
                 selector == kSelLockState || selector == kSelGetSystem)) {
                return kAksUnsupported;
            }
            if (mode == 5)
                sls = 3;
        }
        switch (selector) {
        case 0: case 26: case 27: case 55: case 101: case 102:
        case kSelCacheFlow:
            args->scalarOutputCount = 0;
            return kIOReturnSuccess;
        case kSelLockDevice: case kSelUnlockDevice: case kSelSetConfig: case kSelLockDeviceNow:
        case kSelFvNewVek: case kSelFvVerify: case kSelFvNewKek: case kSelFvRewrap:
        case kSelFvGetSize: case kSelFvGetBlobState:
            return kIOReturnNotPermitted;
        case kSelGetConfiguration:
            return kIOReturnNotPermitted;
        case kSelGetSystem: {
            if (args->scalarOutputCount < 1 || !args->scalarOutput)
                return kIOReturnBadArgument;
            if (args->scalarInputCount == 0) {
                args->scalarOutput[0] = kSystemHandle;
                args->scalarOutputCount = 1;
                return kIOReturnSuccess;
            }
            if (args->scalarInputCount != 1 || !args->scalarInput)
                return kIOReturnBadArgument;
            int32_t req = 0;
            if (!normHandle(args->scalarInput[0], req))
                return kAksError;
            if (role == 0 && fAllowUidState) {
                if (req == 0 || (req == -3 && fUid < kMinUserUid)) {
                    args->scalarOutput[0] = kSystemHandle;
                    args->scalarOutputCount = 1;
                    return kIOReturnSuccess;
                }
                const uint32_t targetUid = (req == -3 && fUid >= kMinUserUid)
                                               ? fUid
                                               : (req >= static_cast<int32_t>(kMinUserUid) ? static_cast<uint32_t>(req) : 0u);
                bool unlocked = false;
                if (!targetUid || !canQueryUidTarget(targetUid) || !fStore || !fStore->queryUser(targetUid, false, unlocked))
                    return kAksNotFound;
                args->scalarOutput[0] = static_cast<uint64_t>(-static_cast<int64_t>(targetUid));
                args->scalarOutputCount = 1;
                return kIOReturnSuccess;
            }
            if (returnNotFoundOnUidBag &&
                (req >= static_cast<int32_t>(kMinUserUid) || req <= -500)) {
                return kAksNotFound;
            }
            args->scalarOutput[0] = kSystemHandle;
            args->scalarOutputCount = 1;
            return kIOReturnSuccess;
        }
        case kSelLockState: {
            if (args->scalarInputCount != 1 || !args->scalarInput || args->scalarOutputCount != 1 || !args->scalarOutput)
                return kIOReturnBadArgument;
            int32_t h = 0;
            if (role != 0 && mode != 5 &&
                (isPerUserUidBag(args->scalarInput[0]) || (normHandle(args->scalarInput[0], h) && h == kSessionHandle)))
                return kAksNotFound;
            if (returnNotFoundOnUidBag && isPerUserUidBag(args->scalarInput[0]))
                return kAksNotFound;
            if (role == 0 && fAllowUidState && !isSystemBag(args->scalarInput[0])) {
                if (!normHandle(args->scalarInput[0], h))
                    return kAksError;
                const uint32_t uid = (h == kSessionHandle)
                                         ? fUid
                                         : (h <= -static_cast<int32_t>(kMinUserUid) ? static_cast<uint32_t>(-static_cast<int64_t>(h)) : 0u);
                if (uid >= kMinUserUid) {
                    if (!canQueryUidTarget(uid))
                        return kAksNotFound;
                    bool unlocked = false;
                    if (!fStore || !fStore->queryUser(uid, false, unlocked))
                        return kAksError;
                    args->scalarOutput[0] = unlocked ? kUnlockedSinceBoot : kLockedState;
                    return kIOReturnSuccess;
                }
            }
            args->scalarOutput[0] = lockVal;
            return kIOReturnSuccess;
        }
        case kSelDeviceState:
        case kSelExtendedDeviceState: {
            if (args->scalarInputCount > 1 || args->scalarOutputCount != 0)
                return kIOReturnBadArgument;
            if (args->scalarInputCount == 1 && !args->scalarInput)
                return kIOReturnBadArgument;
            int32_t h = 0;
            if (role != 0 && mode != 5 && args->scalarInputCount == 1 &&
                (isPerUserUidBag(args->scalarInput[0]) || (normHandle(args->scalarInput[0], h) && h == kSessionHandle)))
                return kAksNotFound;
            if (returnNotFoundOnUidBag && args->scalarInputCount == 1 && isPerUserUidBag(args->scalarInput[0]))
                return kAksNotFound;
            int64_t bh = 0;
            if (role == 0 && fAllowUidState && args->scalarInputCount == 1 && !isSystemBag(args->scalarInput[0])) {
                if (!normHandle(args->scalarInput[0], h))
                    return kAksError;
                const uint32_t uid = (h == kSessionHandle)
                                         ? fUid
                                         : (h <= -static_cast<int32_t>(kMinUserUid) ? static_cast<uint32_t>(-static_cast<int64_t>(h)) : 0u);
                if (uid >= kMinUserUid) {
                    if (!canQueryUidTarget(uid))
                        return kAksNotFound;
                    bool unlocked = false;
                    if (!fStore || !fStore->queryUser(uid, false, unlocked))
                        return kAksError;
                    sls = unlocked ? kUnlockedState : kLockedState;
                    bh = -static_cast<int64_t>(uid);
                }
            }
            uint8_t der[160];
            const size_t n = encodeDeviceState(der, sizeof(der), sls, bh);
            return n ? writeOutput(args, der, n) : kIOReturnNoSpace;
        }
        case kSelGetConfig:
            return handleConfigGet(args);
        case kSelBagUuid:
            return bagUuid(args);
        case kSelGeneration:
            if (args->scalarInputCount != 2 || !args->scalarInput || !args->scalarOutput || args->scalarOutputCount != 1)
                return kIOReturnBadArgument;
            args->scalarOutput[0] = 0;
            return kIOReturnSuccess;
        case kSelFvSetProtection:
            return handleFvSetProtection(args);
        case kSelRefKeyOp:
            return hasCap(kCapRefKey) ? handleRefKeyOp(args, true) : kAksUnsupported;
        default:
            return kAksUnsupported;
        }
    }

    IOReturn dispatchMethod(uint32_t selector, IOExternalMethodArguments *args, uint8_t role, uint32_t mode)
    {
        if (role != 0 && mode == 0)
            return kIOReturnNotReady;
        if (fReadOnlyState)
            return dispatchReadOnlyMethod(selector, args, role, mode);
        switch (selector) {
        case 0: case 26: case 27: case 55: case 101: case 102:
            args->scalarOutputCount = 0;
            return kIOReturnSuccess;
        case kSelLockDevice: case kSelLockDeviceNow:
            return handleLockDevice(args);
        case kSelUnlockDevice:
            return handleUnlockDevice(args);
        case kSelSetConfig:
            return handleSetConfiguration(args);
        case kSelGetConfiguration:
            return handleGetConfiguration15(args);
        case kSelCreateBag: {
            if (!hasCap(kCapBags))
                return kIOReturnNotPermitted;
            if (args->scalarInputCount > 7 || !args->scalarOutput || args->scalarOutputCount != 1)
                return kIOReturnBadArgument;
            int32_t handle = 0;
            const IOReturn rc = fStore ? fStore->createBag(handle) : kAksError;
            if (rc == kIOReturnSuccess)
                args->scalarOutput[0] = static_cast<uint64_t>(static_cast<int64_t>(handle));
            return rc;
        }
        case kSelSaveBag: {
            if (!hasCap(kCapBags))
                return kIOReturnNotPermitted;
            if (args->scalarInputCount != 1 || !args->scalarInput || args->scalarOutputCount != 0)
                return kIOReturnBadArgument;
            uint8_t blob[kUserBlobBytes];
            IOReturn rc = fStore ? fStore->saveBag(args->scalarInput[0], blob) : kAksError;
            if (rc == kIOReturnSuccess)
                rc = writeOutput(args, blob, sizeof(blob));
            wipe(blob, sizeof(blob));
            return rc;
        }
        case kSelUnloadBag:
            if (!hasCap(kCapBags))
                return kIOReturnNotPermitted;
            if (args->scalarInputCount != 1 || !args->scalarInput || args->scalarOutputCount != 0)
                return kIOReturnBadArgument;
            return fStore ? fStore->unloadBag(args->scalarInput[0]) : kAksError;
        case kSelSetSystem:
            if (!hasCap(kCapBags))
                return kIOReturnNotPermitted;
            if (args->scalarInputCount < 2 || args->scalarInputCount > 5 || !args->scalarInput ||
                args->scalarOutputCount != 0)
                return kIOReturnBadArgument;
            return fStore ? fStore->setSystem(args->scalarInput[0], args->scalarInput[1], fUid) : kAksError;
        case kSelLoadBag: {
            if (!hasCap(kCapBags))
                return kIOReturnNotPermitted;
            if (args->scalarInputCount != 0 || !args->scalarOutput || args->scalarOutputCount != 1)
                return kIOReturnBadArgument;
            uint8_t blob[kUserBlobBytes];
            size_t n = 0;
            IOReturn rc = readInputFixed(args, blob, sizeof(blob), n);
            if (rc != kIOReturnSuccess)
                return rc;
            int32_t handle = 0;
            rc = fStore ? fStore->loadBag(blob, n, handle) : kAksError;
            wipe(blob, sizeof(blob));
            if (rc == kIOReturnSuccess)
                args->scalarOutput[0] = static_cast<uint64_t>(static_cast<int64_t>(handle));
            return rc;
        }
        case kSelUnlockBag:
            if (!hasCap(kCapBags))
                return kIOReturnNotPermitted;
            if (args->scalarInputCount < 1 || args->scalarInputCount > 5 || !args->scalarInput ||
                args->scalarOutputCount != 0)
                return kIOReturnBadArgument;
            return fStore ? fStore->setUnlocked(args->scalarInput[0], true) : kAksError;
        case kSelLockBag:
            if (!hasCap(kCapBags))
                return kIOReturnNotPermitted;
            if (args->scalarInputCount != 1 || !args->scalarInput || args->scalarOutputCount != 0)
                return kIOReturnBadArgument;
            return fStore ? fStore->setUnlocked(args->scalarInput[0], false) : kAksError;
        case kSelCacheFlow: {
            if (args->scalarInputCount > 0) {
                if (!args->scalarInput)
                    return kAksError;
                uint32_t uid = 0;
                int32_t canon = 0;
                bool unlocked = false;
                if (!isSystemBag(args->scalarInput[0]) &&
                    resolveUser(args->scalarInput[0], false, uid, canon, unlocked) != kIOReturnSuccess)
                    return kAksError;
            }
            args->scalarOutputCount = 0;
            return kIOReturnSuccess;
        }
        case kSelGetSystem: {
            if (args->scalarOutputCount < 1 || !args->scalarOutput)
                return kIOReturnBadArgument;
            if (args->scalarInputCount == 0) {
                args->scalarOutput[0] = kSystemHandle;
                args->scalarOutputCount = 1;
                return kIOReturnSuccess;
            }
            if (args->scalarInputCount != 1 || !args->scalarInput)
                return kIOReturnBadArgument;
            int32_t req = 0;
            if (!normHandle(args->scalarInput[0], req))
                return kAksError;
            const bool stateQueryAllUids = canQueryAllUidState(role);
            if (req == 0 || (req == -3 && fUid < kMinUserUid) ||
                (req == kSessionHandle && stateQueryAllUids && fUid < kMinUserUid)) {
                args->scalarOutput[0] = kSystemHandle;
                args->scalarOutputCount = 1;
                return kIOReturnSuccess;
            }
            uint32_t targetUid = 0;
            if ((req == -3 || (req == kSessionHandle && stateQueryAllUids)) && fUid >= kMinUserUid)
                targetUid = fUid;
            else if (req >= static_cast<int32_t>(kMinUserUid))
                targetUid = static_cast<uint32_t>(req);
            else if (stateQueryAllUids && req <= -static_cast<int32_t>(kMinUserUid)) {
                const int64_t neg = -static_cast<int64_t>(req);
                if (neg > 0x7fffffffLL)
                    return kAksNotFound;
                targetUid = static_cast<uint32_t>(neg);
            } else
                return kAksError;
            bool unlocked = false;
            bool ok = false;
            if (hasCap(kCapBags))
                ok = fStore && fStore->queryUser(targetUid, true, unlocked);
            else if (stateQueryAllUids)
                ok = fStore && fStore->queryUser(targetUid, false, unlocked);
            else if (hasCap(kCapKeys) && fUid >= kMinUserUid && targetUid == fUid)
                ok = fStore && fStore->queryUser(targetUid, false, unlocked);
            if (!ok)
                return kAksNotFound;
            args->scalarOutput[0] = static_cast<uint64_t>(-static_cast<int64_t>(targetUid));
            args->scalarOutputCount = 1;
            return kIOReturnSuccess;
        }
        case kSelLockState: {
            if (args->scalarInputCount != 1 || !args->scalarInput || args->scalarOutputCount != 1 || !args->scalarOutput)
                return kIOReturnBadArgument;
            if (isSystemBag(args->scalarInput[0])) {
                args->scalarOutput[0] = kUnlockedSinceBoot;
                return kIOReturnSuccess;
            }
            uint32_t uid = 0;
            int32_t canon = 0;
            bool unlocked = false;
            if (resolveUser(args->scalarInput[0], false, uid, canon, unlocked) != kIOReturnSuccess)
                return kAksError;
            args->scalarOutput[0] = unlocked ? kUnlockedSinceBoot : kLockedState;
            return kIOReturnSuccess;
        }
        case kSelDeviceState:
        case kSelExtendedDeviceState: {
            if (args->scalarInputCount > 1 || args->scalarOutputCount != 0)
                return kIOReturnBadArgument;
            int64_t sls = kUnlockedState, bh = 0;
            if (args->scalarInputCount == 1) {
                if (!args->scalarInput)
                    return kAksError;
                if (!isSystemBag(args->scalarInput[0])) {
                    uint32_t uid = 0;
                    int32_t canon = 0;
                    bool unlocked = false;
                    const IOReturn rc = resolveUser(args->scalarInput[0], false, uid, canon, unlocked);
                    if (rc != kIOReturnSuccess)
                        return rc;
                    sls = unlocked ? kUnlockedState : kLockedState;
                    bh = canon;
                }
            }
            uint8_t der[160];
            const size_t n = encodeDeviceState(der, sizeof(der), sls, bh);
            return n ? writeOutput(args, der, n) : kIOReturnNoSpace;
        }
        case kSelGetConfig:
            return handleConfigGet(args);
        case kSelWrapKey:
            return hasCap(kCapKeys) ? wrapKey(args) : kIOReturnNotPermitted;
        case kSelUnwrapKey:
            return hasCap(kCapKeys) ? unwrapKey(args) : kIOReturnNotPermitted;
        case kSelRefKeyOp:
            return (hasCap(kCapKeys) || hasCap(kCapRefKey))
                       ? handleRefKeyOp(args, hasCap(kCapRefKey))
                       : kIOReturnNotPermitted;
        case kSelBagUuid:
            return bagUuid(args);
        case kSelGeneration: {
            if (args->scalarInputCount != 2 || !args->scalarInput || !args->scalarOutput || args->scalarOutputCount != 1)
                return kIOReturnBadArgument;
            if (!isSystemBag(args->scalarInput[0])) {
                uint32_t uid = 0;
                int32_t canon = 0;
                bool unlocked = false;
                if (resolveUser(args->scalarInput[0], false, uid, canon, unlocked) != kIOReturnSuccess)
                    return kAksError;
            }
            args->scalarOutput[0] = 0;
            return kIOReturnSuccess;
        }
        case kSelFvNewVek:
            return handleFvNewVek(args);
        case kSelFvVerify:
            return handleFvVerify(args);
        case kSelFvNewKek:
            return handleFvNewKek(args);
        case kSelFvRewrap:
            return handleFvRewrap(args);
        case kSelFvGetSize:
            return handleFvGetSize(args);
        case kSelFvSetProtection:
            return handleFvSetProtection(args);
        case kSelFvGetBlobState:
            return handleFvGetBlobState(args);
        default:
            if (__atomic_load_n(&gUnknownSelLogCount, __ATOMIC_RELAXED) < 32 &&
                __atomic_fetch_add(&gUnknownSelLogCount, 1, __ATOMIC_RELAXED) < 32) {
                IOLog("AppleKeyStore[unk]: sel=%u in=%u out=%u\n",
                      static_cast<unsigned>(selector),
                      static_cast<unsigned>(args->scalarInputCount),
                      static_cast<unsigned>(args->scalarOutputCount));
            }
            return kAksError;
        }
    }

public:
    void configure(UserBagStore *store, uint32_t caps, uint32_t uid, bool readOnlyState, uint8_t authRole,
                   bool allowUidState = false, volatile uint32_t *gracePeriod = nullptr,
                   bool ownUidStateOnly = false)
    {
        fStore = store;
        fCaps = caps;
        fUid = uid;
        fReadOnlyState = readOnlyState;
        fAllowUidState = allowUidState;
        fOwnUidStateOnly = ownUidStateOnly;
        fAuthRole = authRole;
        fGracePeriod = gracePeriod;
    }

    IOReturn clientClose() override { terminate(); return kIOReturnSuccess; }

    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args, IOExternalMethodDispatch *,
                            OSObject *, void *) override
    {
        if (!args)
            return kAksError;
        const uint8_t role = fAuthRole;
        const uint32_t mode = role ? __atomic_load_n(&gAksAuthMode, __ATOMIC_RELAXED) : 0;
        const uint32_t inCount = args->scalarInputCount;
        const uint64_t s0 = (inCount > 0 && args->scalarInput) ? args->scalarInput[0] : 0;
        const IOReturn rc = dispatchMethod(selector, args, role, mode);
        if (role != 0 && __atomic_fetch_add(&gAuthLogCount, 1, __ATOMIC_RELAXED) < 64) {
            IOLog("AppleKeyStore[auth]: role=%u mode=%u sel=%u in=%u s0=0x%llx rc=0x%x\n",
                  static_cast<unsigned>(role), static_cast<unsigned>(mode),
                  static_cast<unsigned>(selector), static_cast<unsigned>(inCount),
                  static_cast<unsigned long long>(s0), static_cast<unsigned>(rc));
        }
        return rc;
    }
};
OSDefineMetaClassAndStructors(AppleKeyStoreUserClient, IOUserClient)

class AppleKeyStore final : public IOService {
    OSDeclareDefaultStructors(AppleKeyStore)
    UserBagStore fStore;
    bool fUiReadOnly = false;
    bool fFvHwKeyReady = false;
    volatile uint32_t fGracePeriodSec = 300;
    uint32_t fOpenedSys = 0;
    uint32_t fOpenedUserSecd = 0;
    uint32_t fOpenedUi = 0;
    uint32_t fOpenedAuth = 0;
    uint32_t fOpenedEco = 0;
    uint32_t fOpenedSeToken = 0;
    uint32_t fRefused = 0;

    IOReturn refuseOpen(IOReturn err, const char *who = nullptr, bool isAdmin = false, bool canAccessKeys = false)
    {
        const uint32_t count = __atomic_add_fetch(&fRefused, 1, __ATOMIC_RELAXED);
        setProperty("AksRefused", static_cast<unsigned long long>(count), 32);
        if (who && __atomic_fetch_add(&gRefuseLogCount, 1, __ATOMIC_RELAXED) < 32) {
            IOLog("AppleKeyStore[refuse]: pid=%d who=%s admin=%d keys=%d err=0x%x\n",
                  proc_selfpid(), who[0] ? who : "?", isAdmin ? 1 : 0, canAccessKeys ? 1 : 0,
                  static_cast<unsigned>(err));
        }
        return err;
    }

    IOReturn open(task_t task, void *security, UInt32 type, OSDictionary *properties, IOUserClient **out)
    {
        if (out)
            *out = nullptr;
        if (!out || !task || !fStore.ready())
            return refuseOpen(kIOReturnNotReady);
        const bool isAdmin =
            IOUserClient::clientHasPrivilege(security, kIOClientPrivilegeAdministrator) == kIOReturnSuccess;
        const bool canAccessKeys = hasEntitlement(task, "com.apple.keystore.access-keychain-keys");
        char who[32] = {};
        proc_name(proc_selfpid(), who, static_cast<int>(sizeof(who)));
        const uint32_t mode = __atomic_load_n(&gAksAuthMode, __ATOMIC_RELAXED);
        uint32_t caps = 0;
        bool readOnlyState = false;
        bool allowUidState = false;
        bool ownUidStateOnly = false;
        bool userSecd = false;
        bool ecoReadOnly = false;
        bool seTokenClient = false;
        uint8_t authRole = 0;

        if (isAuthUiRole1Process(who)) {
            if (!fUiReadOnly || mode == 0)
                return refuseOpen(kIOReturnNotReady, who, isAdmin, canAccessKeys);
            caps = kCapState;
            readOnlyState = true;
            authRole = 1;
        } else if (strcmp(who, "coreauthd") == 0) {
            if ((!fUiReadOnly && !(isAdmin && canAccessKeys)) || mode == 0 || mode == 2)
                return refuseOpen(kIOReturnNotReady, who, isAdmin, canAccessKeys);
            caps = kCapState;
            readOnlyState = true;
            authRole = 2;
        } else if (isAuthOrKeybagProcess(who)) {
            return refuseOpen(kIOReturnNotReady, who, isAdmin, canAccessKeys);
        } else if (isSeTokenProcess(who)) {
            const bool isCtkd = (strcmp(who, "ctkd") == 0);
            if (isCtkd ? canAccessKeys : (canAccessKeys || fUiReadOnly)) {
                caps = kCapState | kCapRefKey;
                readOnlyState = false;
                allowUidState = false;
                seTokenClient = true;
            } else if (isCtkd && !isAdmin && fUiReadOnly) {
                caps = kCapState;
                readOnlyState = true;
                allowUidState = false;
                authRole = 0;
            } else {
                return refuseOpen(kIOReturnNotReady, who, isAdmin, canAccessKeys);
            }
        } else if (fUiReadOnly && isEcosystemServiceProcess(who)) {
            caps = kCapState | ((canAccessKeys && isIdentityServicesProcess(who)) ? kCapRefKey : 0u);
            readOnlyState = true;
            allowUidState = true;
            ecoReadOnly = true;
        } else if (isAdmin) {
            for (const ClientRule &rule : kClientPolicy) {
                if (strcmp(rule.entitlement, "com.apple.keystore.info") == 0 &&
                    (strcmp(who, "opendirectoryd") == 0 || strcmp(who, "authd") == 0))
                    continue;
                if (!hasEntitlement(task, rule.entitlement))
                    continue;
                if (rule.requiredAlso && !hasEntitlement(task, rule.requiredAlso))
                    continue;
                caps |= rule.caps;
            }
            if (caps == kCapState && hasEntitlement(task, "com.apple.keystore.info")) {
                readOnlyState = true;
                allowUidState = true;
            }
            // fix14: sysadminctl's Secure Token and screen-lock paths run as root but carry no com.apple.keystore.* entitlement, so
            // they used to fall through to the refusal below. Grant them read-only state plus configuration writes, gated on three
            // things at once so a forged p_comm cannot reach it: euid 0, the exact process name, and a private admin entitlement.
            // Deliberately no kCapKeys and no kCapDevice: the gate never unlocks bare key or device-key operations, and every other
            // caller keeps the refusal below, which is what holds ADR-002's zero -536870212 for the auth callers.
            if (!caps && kauth_getuid() == 0 && strcmp(who, "sysadminctl") == 0 &&
                hasEntitlement(task, "com.apple.private.admin.writeconfig")) {
                caps = kCapState | kCapConfig;
            }
            if (!caps && kauth_getuid() == 0 &&
                (strcmp(who, "coreduetd") == 0 || strcmp(who, "contextstored") == 0) &&
                hasEntitlement(task, "com.apple.rootless.storage.coreduet_knowledge_store")) {
                caps = kCapState;
                readOnlyState = true;
                allowUidState = true;
                ecoReadOnly = true;
            }
            if (!caps)
                return refuseOpen(kIOReturnNotReady, who, isAdmin, canAccessKeys);
        } else {
            if (strcmp(who, "opendirectoryd") == 0 || strcmp(who, "authd") == 0) {
                return refuseOpen(kIOReturnNotReady, who, isAdmin, canAccessKeys);
            } else if (canAccessKeys && strcmp(who, "secd") == 0) {
                caps = kCapState | kCapKeys;
                readOnlyState = false;
                authRole = 0;
                userSecd = true;
            } else if (strcmp(who, "homed") == 0 || strcmp(who, "willowd") == 0) {
                caps = kCapState | (canAccessKeys ? kCapKeys : 0u);
                readOnlyState = !canAccessKeys;
                allowUidState = readOnlyState;
            } else if (!canAccessKeys && hasEntitlement(task, "com.apple.keystore.info") &&
                       !hasEntitlement(task, "com.apple.BluetoothServices") &&
                       !(hasEntitlement(task, "com.apple.keystore.domain.select") &&
                         hasEntitlement(task, "com.apple.keystore.config.set.user_uuid"))) {
                caps = kCapState;
                readOnlyState = true;
                allowUidState = true;
                ownUidStateOnly = true;
                authRole = 0;
            } else if (fUiReadOnly && !canAccessKeys &&
                       !hasEntitlement(task, "com.apple.BluetoothServices") &&
                       !(hasEntitlement(task, "com.apple.keystore.domain.select") &&
                         hasEntitlement(task, "com.apple.keystore.config.set.user_uuid"))) {
                caps = kCapState;
                readOnlyState = true;
                authRole = 0;
            } else {
                return refuseOpen(kIOReturnNotReady, who, isAdmin, canAccessKeys);
            }
        }

        AppleKeyStoreUserClient *client = new AppleKeyStoreUserClient;
        if (!client)
            return refuseOpen(kIOReturnNoMemory, who, isAdmin, canAccessKeys);
        client->configure(&fStore, caps, static_cast<uint32_t>(kauth_getuid()), readOnlyState, authRole, allowUidState,
                          &fGracePeriodSec, ownUidStateOnly);
        if (!client->initWithTask(task, security, type, properties) || !client->attach(this)) {
            client->release();
            return refuseOpen(kIOReturnError, who, isAdmin, canAccessKeys);
        }
        if (!client->start(this)) {
            client->detach(this);
            client->release();
            return refuseOpen(kIOReturnError, who, isAdmin, canAccessKeys);
        }
        if (authRole != 0) {
            const uint32_t count = __atomic_add_fetch(&fOpenedAuth, 1, __ATOMIC_RELAXED);
            setProperty("AksOpenedAuth", static_cast<unsigned long long>(count), 32);
        } else if (ecoReadOnly) {
            const uint32_t count = __atomic_add_fetch(&fOpenedEco, 1, __ATOMIC_RELAXED);
            setProperty("AksOpenedEco", static_cast<unsigned long long>(count), 32);
            if (__atomic_fetch_add(&gEcoLogCount, 1, __ATOMIC_RELAXED) < 32) {
                IOLog("AppleKeyStore[eco]: opened ro pid=%d who=%s admin=%d keys=%d\n",
                      proc_selfpid(), who[0] ? who : "?", isAdmin ? 1 : 0, canAccessKeys ? 1 : 0);
            }
        } else if (readOnlyState) {
            const uint32_t count = __atomic_add_fetch(&fOpenedUi, 1, __ATOMIC_RELAXED);
            setProperty("AksOpenedUi", static_cast<unsigned long long>(count), 32);
        } else if (seTokenClient) {
            const uint32_t count = __atomic_add_fetch(&fOpenedSeToken, 1, __ATOMIC_RELAXED);
            setProperty("AksOpenedSeToken", static_cast<unsigned long long>(count), 32);
            if (__atomic_fetch_add(&gSeTokenLogCount, 1, __ATOMIC_RELAXED) < 16)
                IOLog("AppleKeyStore[setoken]: opened SoftAKS RefKey pid=%d who=%s keys=%d\n",
                      proc_selfpid(), who[0] ? who : "?", canAccessKeys ? 1 : 0);
        } else if (userSecd) {
            const uint32_t count = __atomic_add_fetch(&fOpenedUserSecd, 1, __ATOMIC_RELAXED);
            setProperty("AksOpenedUserSecd", static_cast<unsigned long long>(count), 32);
            if (__atomic_fetch_add(&gSecdLogCount, 1, __ATOMIC_RELAXED) < 16)
                IOLog("AppleKeyStore[secd]: opened user secd pid=%d\n", proc_selfpid());
        } else {
            const uint32_t count = __atomic_add_fetch(&fOpenedSys, 1, __ATOMIC_RELAXED);
            setProperty("AksOpenedSys", static_cast<unsigned long long>(count), 32);
        }
        *out = client;
        return kIOReturnSuccess;
    }

public:
    bool start(IOService *provider) override
    {
        if (!IOService::start(provider) || !fStore.init())
            return false;
        uint8_t fvKey[SHA256_DIGEST_LENGTH];
        fFvHwKeyReady = deriveFvMasterKey(fvKey);
        wipe(fvKey, sizeof(fvKey));
        uint32_t uiMode = 0;
        if (PE_parse_boot_argn("piano-aks-ui", &uiMode, sizeof(uiMode)) && uiMode != 0)
            fUiReadOnly = true;
        int32_t authModeArg = 1;
        if (PE_parse_boot_argn("piano-aks-auth", &authModeArg, sizeof(authModeArg))) {
            if (authModeArg < 0)
                authModeArg = 0;
            else if (authModeArg > 5)
                authModeArg = 5;
            __atomic_store_n(&gAksAuthMode, static_cast<uint32_t>(authModeArg), __ATOMIC_RELEASE);
        }
        setName("Native keystore state service");
        if (!setProperty("NativeKeyStoreEvents", true) || !setProperty("KeyOperationsAvailable", true) ||
            !setProperty("AksUiReadOnly", fUiReadOnly) || !setProperty("AksFvHwKeyReady", fFvHwKeyReady) ||
            !setProperty("AksOpenedSys", static_cast<unsigned long long>(0), 32) ||
            !setProperty("AksOpenedUserSecd", static_cast<unsigned long long>(0), 32) ||
            !setProperty("AksOpenedUi", static_cast<unsigned long long>(0), 32) ||
            !setProperty("AksOpenedAuth", static_cast<unsigned long long>(0), 32) ||
            !setProperty("AksOpenedEco", static_cast<unsigned long long>(0), 32) ||
            !setProperty("AksOpenedSeToken", static_cast<unsigned long long>(0), 32) ||
            !setProperty("AksRefused", static_cast<unsigned long long>(0), 32)) {
            fStore.destroy();
            IOService::stop(provider);
            return false;
        }
        if (__atomic_exchange_n(&gAksSysctlRegistered, 1, __ATOMIC_ACQ_REL) == 0) {
            memset(&gOidAksAuth, 0, sizeof(gOidAksAuth));
            gOidAksAuth.oid_parent = &sysctl__machdep_children;
            gOidAksAuth.oid_number = OID_AUTO;
            gOidAksAuth.oid_kind = int(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
            gOidAksAuth.oid_arg1 = nullptr;
            gOidAksAuth.oid_arg2 = 0;
            gOidAksAuth.oid_name = "piano_aks_auth";
            gOidAksAuth.oid_handler = sysctlAksAuth;
            gOidAksAuth.oid_fmt = "I";
            gOidAksAuth.oid_descr = "AppleKeyStore stand-in auth mode (0=refuse, 1=NotFound on <=-500, 2=no coreauthd, 3=NotFound all, 4=unsup, 5=sls3)";
            gOidAksAuth.oid_version = SYSCTL_OID_VERSION;
            sysctl_register_oid(&gOidAksAuth);
        }
        registerService();
        return true;
    }

    void stop(IOService *provider) override
    {
        fStore.destroy();
        IOService::stop(provider);
    }

    void free() override
    {
        fStore.destroy();
        IOService::free();
    }

    IOReturn newUserClient(task_t t, void *s, UInt32 type, OSDictionary *p, IOUserClient **out) override
    {
        return open(t, s, type, p, out);
    }

    IOReturn newUserClient(task_t t, void *s, UInt32 type, IOUserClient **out) override
    {
        return open(t, s, type, nullptr, out);
    }
};
OSDefineMetaClassAndStructors(AppleKeyStore, IOService)

