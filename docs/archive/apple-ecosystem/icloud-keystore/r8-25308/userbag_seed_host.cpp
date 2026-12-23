// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test: KeyStoreStandIn UserBagStore login-unlock seed (-25308). The class body is extracted
// verbatim from KeyStoreStandIn.cpp into userbag.inc by run_host.sh. -DBASELINE = unpatched r7 file.
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
typedef int IOReturn;
struct IOLock { int x; };
static IOLock *IOLockAlloc() { return new IOLock{0}; }
static void IOLockLock(IOLock *) {}
static void IOLockUnlock(IOLock *) {}
static void IOLockFree(IOLock *l) { delete l; }
static void *IOMallocZero(size_t n) { return calloc(1, n); }
static void IOFree(void *p, size_t) { free(p); }
static void IOFreeData(void *p, size_t) { free(p); }
#define IOFreeType(p, T) free(p)
constexpr IOReturn kIOReturnSuccess = 0, kIOReturnNoMemory = (int)0xe00002bd;
constexpr IOReturn kAksError = (int)0xe007c000;
constexpr uint32_t kMinUserUid = 500;
constexpr int32_t kStagingHandle = 1;
constexpr size_t kUserBlobBytes = 64;
#define SHA256_DIGEST_LENGTH 32
struct KeyBytes { uint8_t data[32]; };
static bool deviceKey(uint8_t *k) { memset(k, 7, 32); return true; }
static void wipe(void *p, size_t n) { memset(p, 0, n); }
static bool normHandle(uint64_t raw, int32_t &h) { h = (int32_t)(uint32_t)raw; return true; }
static bool decodeUserBlob(const uint8_t *b, size_t len, uint32_t &uid) { if (len < 4) return false; memcpy(&uid, b, 4); return true; }
static bool encodeUserBlob(uint32_t uid, uint8_t *b) { memset(b, 0, kUserBlobBytes); memcpy(b, &uid, 4); return true; }
#include "userbag.inc"

static int fails = 0, runs = 0;
#define CHECK(c) do { ++runs; if (!(c)) { ++fails; printf("FAIL %d: %s\n", __LINE__, #c); } } while (0)
static uint64_t H(int32_t h) { return (uint64_t)(int64_t)h; }
static bool st(UserBagStore &s, uint32_t uid) { bool u = false; s.queryUser(uid, false, u); return u; }
static void loginReload(UserBagStore &s, uint32_t uid) { // loginwindow-less reload: LoadBag(blob) -> SetSystem
    uint8_t b[kUserBlobBytes]; encodeUserBlob(uid, b); int32_t h; s.loadBag(b, sizeof b, h); s.setSystem(H(h), uid, uid);
}

int main()
{
    { // C1 no prior unlock: reload stays locked (no global unlock)
        UserBagStore s; s.init(); loginReload(s, 501); CHECK(!st(s, 501)); s.destroy();
    }
    { // C2 core -25308: unlocked createBag->SetSystem(501), unload, reload => seeded unlocked
        UserBagStore s; s.init(); int32_t h; s.createBag(h); s.setSystem(H(h), 501, 501); CHECK(st(s, 501));
        s.unloadBag(H(kStagingHandle)); loginReload(s, 501);
#ifdef BASELINE
        CHECK(!st(s, 501)); // r7 bug reproduced: locked -> errSecInteractionNotAllowed
#else
        CHECK(st(s, 501));
#endif
        s.destroy();
    }
    { // C3 seed must not leak to another uid
        UserBagStore s; s.init(); int32_t h; s.createBag(h); s.setSystem(H(h), 501, 501);
        s.unloadBag(H(kStagingHandle)); loginReload(s, 502); CHECK(!st(s, 502)); s.destroy();
    }
    { // C4 explicit LockBag(-501) wins and clears seed
        UserBagStore s; s.init(); s.setUnlocked(H(-501), true); s.setUnlocked(H(-501), false); CHECK(!st(s, 501));
        loginReload(s, 501); CHECK(!st(s, 501)); s.destroy();
    }
    { // C5 UnloadBag(-501) (logout) clears seed
        UserBagStore s; s.init(); int32_t h; s.createBag(h); s.setSystem(H(h), 501, 501);
        s.unloadBag(H(kStagingHandle)); s.unloadBag(H(-501)); loginReload(s, 501); CHECK(!st(s, 501)); s.destroy();
    }
    { // C6 UnlockBag(-501) seeds lazily-created node via LoadBag path
        UserBagStore s; s.init(); s.setUnlocked(H(-501), true); loginReload(s, 501);
#ifdef BASELINE
        CHECK(!st(s, 501));
#else
        CHECK(st(s, 501));
#endif
        s.destroy();
    }
    { // C7 uid < 500 never seeded; system bag untouched
        UserBagStore s; s.init(); s.setUnlocked(H(-499), true); bool u = true; CHECK(!s.queryUser(499, false, u)); s.destroy();
    }
    printf("userbag_seed_host%s: %d checks, %d failed\n",
#ifdef BASELINE
           "[BASELINE r7]",
#else
           "[r8 patched]",
#endif
           runs, fails);
    return fails ? 1 : 0;
}
