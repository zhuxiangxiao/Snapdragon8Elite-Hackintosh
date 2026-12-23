// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <cassert>
#include <cstdio>
#include <initializer_list>
#include <map>
#include <thread>
#include <vector>
#include <openssl/bn.h>
#include <openssl/core_names.h>
#include <openssl/ec.h>
#include <openssl/obj_mac.h>
#include <openssl/param_build.h>
#ifdef __APPLE__
#include <dlfcn.h>
#endif

#include "../KeyStoreStandIn.cpp"

using softaks::kem::kRefKeyTypeKyber768;
using softaks::kem::kRefKeyTypeKyber1024;
using softaks::kem::kRefKeyTypeMlkem768;
using softaks::kem::kRefKeyTypeMlkem1024;

namespace {
constexpr const char *kExpectedBlob =
    "deae15d1873f2b1701e41805bedb2770e9dabc838fde699ff49c8b5f74731fc54a32da1825f165deb081fc2b4ecaf1a0";
constexpr const char *kExpectedUuid = "1ed1f7c957a7fdc4b189dcc76e3b706f";
constexpr const char *kExpectedConfigDer =
    "313e30070c02626402010030070c026366020101300a0c036570700203093a80300a0c03657470020302a30030080c0267700202012c30080c036d756102010a";

std::string hex(const uint8_t *p, size_t n)
{
    static const char kDigits[] = "0123456789abcdef";
    std::string out;
    for (size_t i = 0; i < n; ++i) {
        out += kDigits[p[i] >> 4];
        out += kDigits[p[i] & 15];
    }
    return out;
}

bool decodeDerState(const uint8_t *p, size_t n, std::map<std::string, int64_t> &out)
{
    out.clear();
    size_t i = 0;
    auto readLen = [&](size_t &l) {
        if (i >= n)
            return false;
        uint8_t b = p[i++];
        if (b < 0x80) { l = b; return true; }
        if (b != 0x81 || i >= n)
            return false;
        l = p[i++];
        return true;
    };
    size_t total = 0;
    if (n < 2 || p[i++] != 0x31 || !readLen(total) || i + total != n)
        return false;
    while (i < n) {
        size_t sl = 0, kl = 0, il = 0;
        if (p[i++] != 0x30 || !readLen(sl) || i + sl > n)
            return false;
        size_t end = i + sl;
        if (p[i++] != 0x0c || !readLen(kl) || i + kl > end)
            return false;
        std::string key(reinterpret_cast<const char *>(p + i), kl);
        i += kl;
        if (p[i++] != 0x02 || !readLen(il) || i + il != end || il == 0 || il > 8)
            return false;
        uint64_t v = static_cast<uint64_t>(static_cast<int64_t>(static_cast<int8_t>(p[i])));
        for (size_t k = 1; k < il; ++k)
            v = (v << 8) | p[i + k];
        i = end;
        out[key] = static_cast<int64_t>(v);
    }
    return true;
}

std::vector<uint8_t> makeDerDict(const std::vector<std::pair<std::string, std::vector<uint8_t>>> &kvs)
{
    std::vector<uint8_t> inner;
    for (const auto &kv : kvs) {
        std::vector<uint8_t> entry;
        entry.push_back(0x0c);
        entry.push_back(static_cast<uint8_t>(kv.first.size()));
        entry.insert(entry.end(), kv.first.begin(), kv.first.end());
        entry.insert(entry.end(), kv.second.begin(), kv.second.end());
        inner.push_back(0x30);
        if (entry.size() < 0x80) {
            inner.push_back(static_cast<uint8_t>(entry.size()));
        } else if (entry.size() < 0x100) {
            inner.push_back(0x81);
            inner.push_back(static_cast<uint8_t>(entry.size()));
        } else {
            inner.push_back(0x82);
            inner.push_back(static_cast<uint8_t>(entry.size() >> 8));
            inner.push_back(static_cast<uint8_t>(entry.size() & 0xff));
        }
        inner.insert(inner.end(), entry.begin(), entry.end());
    }
    std::vector<uint8_t> out;
    out.push_back(0x31);
    if (inner.size() < 0x80) {
        out.push_back(static_cast<uint8_t>(inner.size()));
    } else if (inner.size() < 0x100) {
        out.push_back(0x81);
        out.push_back(static_cast<uint8_t>(inner.size()));
    } else {
        out.push_back(0x82);
        out.push_back(static_cast<uint8_t>(inner.size() >> 8));
        out.push_back(static_cast<uint8_t>(inner.size() & 0xff));
    }
    out.insert(out.end(), inner.begin(), inner.end());
    return out;
}

std::vector<uint8_t> derUtf8(const std::string &s)
{
    std::vector<uint8_t> v = {0x0c, static_cast<uint8_t>(s.size())};
    v.insert(v.end(), s.begin(), s.end());
    return v;
}

std::vector<uint8_t> derInt(int64_t x)
{
    uint8_t enc[9];
    size_t n = derSignedIntContent(x, enc);
    std::vector<uint8_t> v = {0x02, static_cast<uint8_t>(n)};
    v.insert(v.end(), enc, enc + n);
    return v;
}

std::vector<uint8_t> derOctet(const uint8_t *p, size_t n)
{
    std::vector<uint8_t> v = {0x04};
    if (n < 0x80) {
        v.push_back(static_cast<uint8_t>(n));
    } else if (n < 0x100) {
        v.push_back(0x81);
        v.push_back(static_cast<uint8_t>(n));
    } else {
        v.push_back(0x82);
        v.push_back(static_cast<uint8_t>(n >> 8));
        v.push_back(static_cast<uint8_t>(n & 0xff));
    }
    if (n) v.insert(v.end(), p, p + n);
    return v;
}

std::vector<uint8_t> derSeq(const std::vector<std::vector<uint8_t>> &items)
{
    std::vector<uint8_t> body;
    for (const auto &item : items) body.insert(body.end(), item.begin(), item.end());
    std::vector<uint8_t> out = {0x30};
    if (body.size() < 0x80) {
        out.push_back(static_cast<uint8_t>(body.size()));
    } else if (body.size() < 0x100) {
        out.push_back(0x81);
        out.push_back(static_cast<uint8_t>(body.size()));
    } else {
        out.push_back(0x82);
        out.push_back(static_cast<uint8_t>(body.size() >> 8));
        out.push_back(static_cast<uint8_t>(body.size() & 0xff));
    }
    out.insert(out.end(), body.begin(), body.end());
    return out;
}

std::vector<uint8_t> bytesOf(const char *s)
{
    return std::vector<uint8_t>(s, s + std::strlen(s));
}

std::vector<uint8_t> octetOf(const std::vector<uint8_t> &v)
{
    return derOctet(v.empty() ? nullptr : v.data(), v.size());
}

bool extractFvBlob(const uint8_t *der, size_t len, uint8_t blob[128])
{
    DerTlv outer, inner;
    if (!parseDerTlv(der, der + len, outer) || outer.tag != 0x30 || outer.next != der + len) return false;
    if (!parseDerTlv(outer.val, outer.next, inner) || inner.tag != 0x04 || inner.next != outer.next) return false;
    if (inner.valLen != 128) return false;
    std::memcpy(blob, inner.val, 128);
    return true;
}

std::vector<uint8_t> fvDer(const std::vector<std::vector<uint8_t>> &items) { return derSeq(items); }

IOUserClient *openAs(AppleKeyStore *service, MockTask &task, uid_t uid, const char *procName = "")
{
    gCurrentUid = uid;
    gMockProcName = procName ? procName : "";
    IOUserClient *client = nullptr;
    IOReturn rc = service->newUserClient(&task, &task, 0, nullptr, &client);
    assert(rc == kIOReturnSuccess && client);
    return client;
}

void destroyService(AppleKeyStore *service)
{
    service->stop(nullptr);
    service->free();
    service->release();
}

void testClosedWhitelistAndUserBagStore()
{
    gUiBootArg = 0;
    gAuthModeBootArg = 1;
    gChosenChipId.data = {1, 2, 3, 4, 5, 6, 7, 8};

    auto *service = new AppleKeyStore;
    assert(service->start(nullptr) && service->publications == 1);
    assert(service->boolProps["AksUiReadOnly"] == false);

    MockTask loginwindow{true, {"com.apple.keystore.console", "com.apple.keystore.domain.console",
                                "com.apple.keystore.config.set", "com.apple.keystore.stash.access"}};
    MockTask keybagd{true, {"com.apple.keystore.config.bind_kek_to_kb", "com.apple.keystore.config.set.user_uuid",
                            "com.apple.keystore.stash.access", "com.apple.keystore.filevault"}};
    MockTask opendirectoryd{true, {"com.apple.keystore.domain.select", "com.apple.keystore.filevault"}};
    MockTask apfs{true, {"com.apple.keystore.filevault"}};
    MockTask laRemote{false, {"com.apple.keystore.console", "com.apple.keystore.device",
                              "com.apple.keystore.device.verify", "com.apple.keystore.filevault"}};
    MockTask authd{true, {"com.apple.keystore.console", "com.apple.keystore.filevault"}};
    MockTask securityAgent{false, {"com.apple.keystore.console"}};
    MockTask plainNonRoot{false, {}};
    MockTask userBt{false, {"com.apple.BluetoothServices"}};
    MockTask nonRootAksd{false, {"com.apple.keystore.domain.select", "com.apple.keystore.config.set.user_uuid"}};
    MockTask nonRootCoreauthd{false, {"com.apple.keystore.access-keychain-keys"}};

    MockTask bluetoothd{true, {"com.apple.BluetoothServices"}};
    MockTask systemSecd{true, {"com.apple.keystore.access-keychain-keys"}};
    MockTask rootCoreauthd{true, {"com.apple.keystore.access-keychain-keys", "com.apple.keystore.device",
                                  "com.apple.keystore.device.verify", "com.apple.keystore.filevault"}};
    MockTask userSecd{false, {"com.apple.keystore.access-keychain-keys"}};
    MockTask applekeystored{true, {"com.apple.keystore.domain.select", "com.apple.keystore.config.set.user_uuid",
                                   "com.apple.keystore.config.bind_kek_to_kb", "com.apple.keystore.device",
                                   "com.apple.keystore.filevault", "com.apple.keystore.stash.access"}};

    gMockProcName = "loginwindow";
    for (MockTask *caller : {&loginwindow, &keybagd, &opendirectoryd, &apfs, &laRemote, &authd,
                             &securityAgent, &plainNonRoot, &userBt, &nonRootAksd}) {
        IOUserClient *out = reinterpret_cast<IOUserClient *>(1);
        assert(service->newUserClient(caller, caller, 0, nullptr, &out) == kIOReturnNotReady && !out);
        out = reinterpret_cast<IOUserClient *>(1);
        assert(service->newUserClient(caller, caller, 0, &out) == kIOReturnNotReady && !out);
    }
    // Non-root coreauthd (even with access-keychain-keys) must NOT get user secd access.
    gMockProcName = "coreauthd";
    {
        IOUserClient *out = nullptr;
        assert(service->newUserClient(&nonRootCoreauthd, &nonRootCoreauthd, 0, nullptr, &out) == kIOReturnNotReady && !out);
    }
    assert(service->newUserClient(nullptr, &systemSecd, 0, nullptr, nullptr) == kIOReturnNotReady);

    // 1. bluetoothd (root + BluetoothServices -> kCapState)
    IOUserClient *btClient = openAs(service, bluetoothd, 0, "bluetoothd");
    for (uint64_t bag : {uint64_t(0), static_cast<uint64_t>(static_cast<uint32_t>(-3)),
                         static_cast<uint64_t>(static_cast<int64_t>(-3))}) {
        uint64_t outScalar = 0;
        IOExternalMethodArguments lockArgs{&bag, 1, &outScalar, 1};
        assert(btClient->externalMethod(7, &lockArgs) == kIOReturnSuccess && outScalar == 4);
    }
    for (int64_t badBag : {int64_t(-2), int64_t(-501), int64_t(1)}) {
        uint64_t raw = static_cast<uint64_t>(badBag), outScalar = 0;
        IOExternalMethodArguments lockArgs{&raw, 1, &outScalar, 1};
        assert(btClient->externalMethod(7, &lockArgs) == kAksError);
    }
    {
        uint64_t uid501Bag = static_cast<uint64_t>(static_cast<int64_t>(-501));
        uint8_t stateBuf[256]{};
        for (uint32_t sel : {17u, 35u}) {
            IOExternalMethodArguments s{&uid501Bag, 1, nullptr, 0, stateBuf, sizeof(stateBuf)};
            assert(btClient->externalMethod(sel, &s) == kIOReturnNotFound);
        }
        uint64_t wrapIn[2] = {0, 7}, wrapOut = 0;
        uint8_t key[16]{1}, blob[32]{};
        IOExternalMethodArguments w{wrapIn, 2, &wrapOut, 1, blob, sizeof(blob), nullptr, 0, key, sizeof(key)};
        assert(btClient->externalMethod(10, &w) == kIOReturnNotPermitted);
        IOExternalMethodArguments u{wrapIn, 2, nullptr, 0, key, sizeof(key), nullptr, 0, blob, 24};
        assert(btClient->externalMethod(11, &u) == kIOReturnNotPermitted);
        IOExternalMethodArguments rk{wrapIn, 1, nullptr, 0, stateBuf, sizeof(stateBuf)};
        assert(btClient->externalMethod(43, &rk) == kIOReturnNotPermitted);
        for (uint32_t bagSel : {2u, 3u, 4u, 5u, 6u, 12u, 13u}) {
            IOExternalMethodArguments b{wrapIn, 1, &wrapOut, 1};
            assert(btClient->externalMethod(bagSel, &b) == kIOReturnNotPermitted);
        }
    }
    assert(btClient->clientClose() == kIOReturnSuccess && btClient->terminated);
    btClient->release();

    // 2. root coreauthd -> querying -501 returns kIOReturnNotFound
    {
        IOUserClient *ca = openAs(service, rootCoreauthd, 0, "coreauthd");
        uint64_t uid501Bag = static_cast<uint64_t>(static_cast<int64_t>(-501));
        uint8_t stateBuf[256]{};
        for (uint32_t sel : {17u, 35u}) {
            IOExternalMethodArguments s{&uid501Bag, 1, nullptr, 0, stateBuf, sizeof(stateBuf)};
            assert(ca->externalMethod(sel, &s) == kIOReturnNotFound);
        }
        uint64_t uid501 = 501, sysOut = 0;
        IOExternalMethodArguments gs{&uid501, 1, &sysOut, 1};
        assert(ca->externalMethod(14, &gs) == kIOReturnNotFound);
        ca->release();
    }

    // 3. System secd
    IOUserClient *secd = openAs(service, systemSecd, 0, "secd");
    assert(secd->externalMethod(7, nullptr) == kAksError);
    for (uint32_t sel : {0u, 26u, 27u, 55u, 101u, 102u, 160u}) {
        IOExternalMethodArguments h{};
        assert(secd->externalMethod(sel, &h) == kIOReturnSuccess);
    }
    {
        uint64_t unlock[3] = {0, 0, 0};
        IOExternalMethodArguments h{unlock, 3};
        assert(secd->externalMethod(9, &h) == kIOReturnNotPermitted);
    }
    for (uint32_t bagSel : {2u, 3u, 4u, 5u, 6u, 12u, 13u}) {
        uint64_t hIn[2] = {1, 501}, hOut = 0;
        IOExternalMethodArguments b{hIn, 1, &hOut, 1};
        assert(secd->externalMethod(bagSel, &b) == kIOReturnNotPermitted);
    }
    uint64_t sysOut = 99, devBag = static_cast<uint64_t>(static_cast<int64_t>(-3));
    uint64_t userBag = static_cast<uint64_t>(static_cast<int64_t>(-2));
    IOExternalMethodArguments getSys{&devBag, 1, &sysOut, 1};
    assert(secd->externalMethod(14, &getSys) == kIOReturnSuccess && sysOut == 0);
    IOExternalMethodArguments badSys{&userBag, 1, &sysOut, 1};
    assert(secd->externalMethod(14, &badSys) == kAksError);
    IOExternalMethodArguments badCache{&userBag, 1};
    assert(secd->externalMethod(160, &badCache) == kAksError);

    uint8_t stateBuf[256]{};
    for (uint32_t sel : {17u, 35u}) {
        uint64_t bag0 = 0;
        IOExternalMethodArguments s{&bag0, 1, nullptr, 0, stateBuf, sizeof(stateBuf)};
        assert(secd->externalMethod(sel, &s) == kIOReturnSuccess);
        std::map<std::string, int64_t> decoded;
        assert(decodeDerState(stateBuf, s.structureOutputSize, decoded));
        assert(decoded.size() == 10 && decoded["sls"] == 0 && decoded["ss"] == 4 && decoded["bh"] == 0);

        IOMemoryDescriptor desc;
        IOExternalMethodArguments d{&bag0, 1, nullptr, 0, nullptr, 0, &desc, 0};
        assert(secd->externalMethod(sel, &d) == kIOReturnSuccess && d.structureOutputDescriptorSize == s.structureOutputSize);
        assert(desc.prepared == 1 && desc.completed == 1);

        IOExternalMethodArguments uState{&userBag, 1, nullptr, 0, stateBuf, sizeof(stateBuf)};
        assert(secd->externalMethod(sel, &uState) == kAksError);
    }

    // sel=31 returns the 64-byte device config DER (bd=0 cf=1 epp=604800 etp=172800 gp=300 mua=10)
    {
        uint64_t bag0 = 0;
        uint8_t cfgBuf[64]{};
        IOExternalMethodArguments cfg{&bag0, 1, nullptr, 0, cfgBuf, sizeof(cfgBuf)};
        assert(secd->externalMethod(31, &cfg) == kIOReturnSuccess);
        assert(cfg.structureOutputSize == 64 && hex(cfgBuf, 64) == kExpectedConfigDer);
        std::map<std::string, int64_t> dec;
        assert(decodeDerState(cfgBuf, cfg.structureOutputSize, dec) && dec.size() == 6);
        assert(dec["bd"] == 0 && dec["cf"] == 1 && dec["epp"] == 604800 && dec["etp"] == 172800 &&
               dec["gp"] == 300 && dec["mua"] == 10);
    }

    // Upstream 58e5461 compatibility + tamper + chip-id binding
    gChosenChipId.data.assign(8, 0);
    uint64_t wrapIn[2] = {0, 7}, wrapOut = 0;
    uint8_t plain40[40], blob[64]{}, back[64]{};
    for (size_t i = 0; i < sizeof(plain40); ++i)
        plain40[i] = static_cast<uint8_t>(i);
    {
        IOExternalMethodArguments w{wrapIn, 2, &wrapOut, 1, blob, sizeof(blob), nullptr, 0, plain40, sizeof(plain40)};
        assert(secd->externalMethod(10, &w) == kAksError);
    }

    gChosenChipId.data = {1, 2, 3, 4, 5, 6, 7, 8};
    {
        IOExternalMethodArguments w{wrapIn, 2, &wrapOut, 1, blob, sizeof(blob), nullptr, 0, plain40, sizeof(plain40)};
        assert(secd->externalMethod(10, &w) == kIOReturnSuccess && w.structureOutputSize == 48 && wrapOut == 7);
        assert(hex(blob, 48) == kExpectedBlob);

        IOExternalMethodArguments u{wrapIn, 2, nullptr, 0, back, sizeof(back), nullptr, 0, blob, 48};
        assert(secd->externalMethod(11, &u) == kIOReturnSuccess && u.structureOutputSize == 40);
        assert(std::memcmp(back, plain40, 40) == 0);

        for (size_t pos : {size_t(0), size_t(7), size_t(8), size_t(47)}) {
            blob[pos] ^= 1;
            IOExternalMethodArguments bad{wrapIn, 2, nullptr, 0, back, sizeof(back), nullptr, 0, blob, 48};
            assert(secd->externalMethod(11, &bad) == kAksError);
            blob[pos] ^= 1;
        }

        gChosenChipId.data[0] = 9;
        IOExternalMethodArguments wrongId{wrapIn, 2, nullptr, 0, back, sizeof(back), nullptr, 0, blob, 48};
        assert(secd->externalMethod(11, &wrongId) == kAksError);
        gChosenChipId.data[0] = 1;

        uint8_t uuid[16]{};
        uint64_t bag0 = 0;
        IOExternalMethodArguments idArgs{&bag0, 1, nullptr, 0, uuid, sizeof(uuid)};
        assert(secd->externalMethod(23, &idArgs) == kIOReturnSuccess && hex(uuid, 16) == kExpectedUuid);

        uint64_t genOut = 9;
        IOExternalMethodArguments genArgs{wrapIn, 2, &genOut, 1};
        assert(secd->externalMethod(40, &genArgs) == kIOReturnSuccess && genOut == 0);
    }

    // Boundary lengths (1, 33, 256, 512)
    uint8_t large[513]{}, wrapped[560]{}, recovered[560]{};
    for (size_t n : {size_t(1), size_t(33), size_t(256), size_t(512)}) {
        for (size_t i = 0; i < n; ++i)
            large[i] = static_cast<uint8_t>(i * 5 + 1);
        IOExternalMethodArguments w{wrapIn, 2, &wrapOut, 1, wrapped, sizeof(wrapped), nullptr, 0, large, static_cast<uint32_t>(n)};
        assert(secd->externalMethod(10, &w) == kIOReturnSuccess && w.structureOutputSize == n + 8);
        IOExternalMethodArguments u{wrapIn, 2, nullptr, 0, recovered, sizeof(recovered), nullptr, 0, wrapped, w.structureOutputSize};
        assert(secd->externalMethod(11, &u) == kIOReturnSuccess && u.structureOutputSize == n);
        assert(std::memcmp(recovered, large, n) == 0);
    }
    for (int64_t badBag : {int64_t(-2), int64_t(-501), int64_t(1)}) {
        uint64_t userWrap[2] = {static_cast<uint64_t>(badBag), 7}, genOut = 0;
        IOExternalMethodArguments w{userWrap, 2, &wrapOut, 1, wrapped, sizeof(wrapped), nullptr, 0, plain40, sizeof(plain40)};
        assert(secd->externalMethod(10, &w) == kAksError);
        IOExternalMethodArguments u{userWrap, 2, nullptr, 0, back, sizeof(back), nullptr, 0, blob, 48};
        assert(secd->externalMethod(11, &u) == kAksError);
        IOExternalMethodArguments idArgs{&userWrap[0], 1, nullptr, 0, back, 16};
        assert(secd->externalMethod(23, &idArgs) == kAksError);
        IOExternalMethodArguments genArgs{userWrap, 2, &genOut, 1};
        assert(secd->externalMethod(40, &genArgs) == kAksError);
    }
    for (uint32_t sel : {1u, 16u, 18u, 36u, 73u, 142u, 1000u}) {
        IOExternalMethodArguments x{wrapIn, 2, &wrapOut, 1, stateBuf, sizeof(stateBuf)};
        assert(secd->externalMethod(sel, &x) == kAksError);
    }
    for (uint32_t sel : {8u, 15u, 74u, 78u}) {
        IOExternalMethodArguments x{wrapIn, 2, &wrapOut, 1, stateBuf, sizeof(stateBuf)};
        assert(secd->externalMethod(sel, &x) == kIOReturnNotPermitted);
    }

    // 4. Per-user secd (UID 501 & 502)
    IOUserClient *secd501 = openAs(service, userSecd, 501, "secd");
    IOUserClient *secd502 = openAs(service, userSecd, 502, "secd");
    assert(service->intProps["AksOpenedUserSecd"] == 2);
    const uint64_t hSession = static_cast<uint64_t>(static_cast<int64_t>(-2));
    const uint64_t h501 = static_cast<uint64_t>(static_cast<int64_t>(-501));
    const uint64_t h502 = static_cast<uint64_t>(static_cast<int64_t>(-502));
    uint8_t uuid501a[16]{}, uuid501b[16]{}, uuid502[16]{}, wrapped501[64]{}, wrapped501c6[64]{};
    {
        IOExternalMethodArguments a{&hSession, 1, nullptr, 0, uuid501a, sizeof(uuid501a)};
        IOExternalMethodArguments b{&h501, 1, nullptr, 0, uuid501b, sizeof(uuid501b)};
        IOExternalMethodArguments c{&h502, 1, nullptr, 0, uuid502, sizeof(uuid502)};
        assert(secd501->externalMethod(23, &a) == kIOReturnSuccess);
        assert(secd501->externalMethod(23, &b) == kIOReturnSuccess);
        assert(secd502->externalMethod(23, &c) == kIOReturnSuccess);
        assert(std::memcmp(uuid501a, uuid501b, 16) == 0);
        assert(std::memcmp(uuid501a, uuid502, 16) != 0);
        assert(hex(uuid501a, 16) != kExpectedUuid);

        uint64_t wIn7[2] = {hSession, 7}, wIn6[2] = {hSession, 6}, uIn501[2] = {h501, 7}, uIn502[2] = {h502, 7};
        IOExternalMethodArguments w7{wIn7, 2, &wrapOut, 1, wrapped501, sizeof(wrapped501), nullptr, 0, plain40, 40};
        IOExternalMethodArguments w6{wIn6, 2, &wrapOut, 1, wrapped501c6, sizeof(wrapped501c6), nullptr, 0, plain40, 40};
        assert(secd501->externalMethod(10, &w7) == kIOReturnSuccess && w7.structureOutputSize == 48 && wrapOut == 7);
        assert(secd501->externalMethod(10, &w6) == kIOReturnSuccess && w6.structureOutputSize == 48 && wrapOut == 6);
        assert(std::memcmp(wrapped501, wrapped501c6, 48) != 0);
        assert(std::memcmp(wrapped501, blob, 48) != 0);

        IOExternalMethodArguments u501{uIn501, 2, nullptr, 0, back, sizeof(back), nullptr, 0, wrapped501, 48};
        assert(secd501->externalMethod(11, &u501) == kIOReturnSuccess && u501.structureOutputSize == 40);
        assert(std::memcmp(back, plain40, 40) == 0);

        IOExternalMethodArguments wrongClass{wIn6, 2, nullptr, 0, back, sizeof(back), nullptr, 0, wrapped501, 48};
        assert(secd501->externalMethod(11, &wrongClass) == kAksError);
        IOExternalMethodArguments crossUid{uIn502, 2, nullptr, 0, back, sizeof(back), nullptr, 0, wrapped501, 48};
        assert(secd502->externalMethod(11, &crossUid) == kAksError);

        IOExternalMethodArguments badOther{&h502, 1, nullptr, 0, stateBuf, sizeof(stateBuf)};
        assert(secd501->externalMethod(17, &badOther) == kIOReturnNotFound);
        assert(secd501->externalMethod(35, &badOther) == kIOReturnNotFound);

        IOExternalMethodArguments ownState{&h501, 1, nullptr, 0, stateBuf, sizeof(stateBuf)};
        assert(secd501->externalMethod(35, &ownState) == kIOReturnSuccess);
        std::map<std::string, int64_t> decoded;
        assert(decodeDerState(stateBuf, ownState.structureOutputSize, decoded));
        assert(decoded["sls"] == 0 && decoded["bh"] == -501);

        uint64_t outH = 0, reqSelf = 501, reqOther = 502;
        IOExternalMethodArguments gs1{&devBag, 1, &outH, 1};
        assert(secd501->externalMethod(14, &gs1) == kIOReturnSuccess && static_cast<int64_t>(outH) == -501);
        IOExternalMethodArguments gs2{&reqSelf, 1, &outH, 1};
        assert(secd501->externalMethod(14, &gs2) == kIOReturnSuccess && static_cast<int64_t>(outH) == -501);
        IOExternalMethodArguments gs3{&reqOther, 1, &outH, 1};
        assert(secd501->externalMethod(14, &gs3) == kIOReturnNotFound);
    }

    // 5. applekeystored create/save/set_system/unload/lock/unlock + >16 UIDs + concurrency
    IOUserClient *aksd = openAs(service, applekeystored, 0, "applekeystored");
    uint8_t userKbBlob[32]{};
    size_t userKbLen = 0;
    {
        uint64_t wIn[2] = {h501, 7};
        IOExternalMethodArguments w{wIn, 2, &wrapOut, 1, wrapped, sizeof(wrapped), nullptr, 0, plain40, 40};
        assert(aksd->externalMethod(10, &w) == kIOReturnNotPermitted);
        IOExternalMethodArguments u{wIn, 2, nullptr, 0, back, sizeof(back), nullptr, 0, wrapped501, 48};
        assert(aksd->externalMethod(11, &u) == kIOReturnNotPermitted);

        uint64_t req501 = 501, outH = 0;
        IOExternalMethodArguments gs{&req501, 1, &outH, 1};
        assert(aksd->externalMethod(14, &gs) == kIOReturnNotFound);
        IOExternalMethodArguments ds0{&h501, 1, nullptr, 0, stateBuf, sizeof(stateBuf)};
        assert(aksd->externalMethod(35, &ds0) == kIOReturnNotFound);

        uint64_t createIn[6] = {1, 0, 0, 0, 0, 0}, stagedH = 0;
        IOExternalMethodArguments cr{createIn, 6, &stagedH, 1};
        assert(aksd->externalMethod(2, &cr) == kIOReturnSuccess && stagedH == 1);

        IOExternalMethodArguments sv{&stagedH, 1, nullptr, 0, userKbBlob, sizeof(userKbBlob)};
        assert(aksd->externalMethod(3, &sv) == kIOReturnSuccess && sv.structureOutputSize == kUserBlobBytes);
        userKbLen = sv.structureOutputSize;

        uint64_t setIn[4] = {stagedH, 501, 0, 0};
        IOExternalMethodArguments ss{setIn, 4};
        assert(aksd->externalMethod(5, &ss) == kIOReturnSuccess);

        IOExternalMethodArguments gsAfter{&req501, 1, &outH, 1};
        assert(aksd->externalMethod(14, &gsAfter) == kIOReturnSuccess && static_cast<int64_t>(outH) == -501);

        IOExternalMethodArguments unl{&stagedH, 1};
        assert(aksd->externalMethod(4, &unl) == kIOReturnSuccess);
        assert(aksd->externalMethod(4, &unl) == kAksError);
        assert(aksd->externalMethod(14, &gsAfter) == kIOReturnSuccess && static_cast<int64_t>(outH) == -501);

        IOExternalMethodArguments lk{&h501, 1};
        assert(aksd->externalMethod(13, &lk) == kIOReturnSuccess);
        uint64_t lockSt = 0;
        IOExternalMethodArguments ls{&h501, 1, &lockSt, 1};
        assert(aksd->externalMethod(7, &ls) == kIOReturnSuccess && lockSt == kLockedState);
        uint64_t uIn501[2] = {h501, 7};
        IOExternalMethodArguments blocked{uIn501, 2, nullptr, 0, back, sizeof(back), nullptr, 0, wrapped501, 48};
        assert(secd501->externalMethod(11, &blocked) == kAksError);

        uint64_t unlkIn[3] = {h501, 0, 0};
        IOExternalMethodArguments ulk{unlkIn, 3};
        assert(aksd->externalMethod(12, &ulk) == kIOReturnSuccess);
        assert(aksd->externalMethod(7, &ls) == kIOReturnSuccess && lockSt == kUnlockedSinceBoot);
        assert(secd501->externalMethod(11, &blocked) == kIOReturnSuccess && std::memcmp(back, plain40, 40) == 0);

        for (uint32_t uid = 502; uid <= 525; ++uid) {
            uint64_t h = 0;
            IOExternalMethodArguments c{createIn, 6, &h, 1};
            assert(aksd->externalMethod(2, &c) == kIOReturnSuccess && h == 1);
            uint64_t si[4] = {h, uid, 0, 0};
            IOExternalMethodArguments s{si, 4};
            assert(aksd->externalMethod(5, &s) == kIOReturnSuccess);
            IOExternalMethodArguments u1{&h, 1};
            assert(aksd->externalMethod(4, &u1) == kIOReturnSuccess);
            uint64_t req = uid, got = 0;
            IOExternalMethodArguments g{&req, 1, &got, 1};
            assert(aksd->externalMethod(14, &g) == kIOReturnSuccess && static_cast<int64_t>(got) == -static_cast<int64_t>(uid));
        }

        std::vector<std::thread> workers;
        for (int t = 0; t < 4; ++t) {
            workers.emplace_back([&]() {
                for (int iter = 0; iter < 50; ++iter) {
                    uint64_t uIn[2] = {h501, 7};
                    uint8_t outBuf[64]{};
                    IOExternalMethodArguments uReq{uIn, 2, nullptr, 0, outBuf, sizeof(outBuf), nullptr, 0, wrapped501, 48};
                    assert(secd501->externalMethod(11, &uReq) == kIOReturnSuccess);
                    assert(std::memcmp(outBuf, plain40, 40) == 0);
                }
            });
        }
        for (auto &th : workers)
            th.join();
    }

    secd->release();
    secd501->release();
    secd502->release();
    aksd->release();
    destroyService(service);

    // 6. Simulated reboot
    auto *rebooted = new AppleKeyStore;
    assert(rebooted->start(nullptr));
    IOUserClient *aksd2 = openAs(rebooted, applekeystored, 0, "applekeystored");
    IOUserClient *secd501r = openAs(rebooted, userSecd, 501, "secd");
    {
        userKbBlob[userKbLen - 1] ^= 1;
        uint64_t badH = 0;
        IOExternalMethodArguments badLoad{nullptr, 0, &badH, 1, nullptr, 0, nullptr, 0, userKbBlob, static_cast<uint32_t>(userKbLen)};
        assert(aksd2->externalMethod(6, &badLoad) == kAksError);
        userKbBlob[userKbLen - 1] ^= 1;

        gChosenChipId.data[0] ^= 1;
        assert(aksd2->externalMethod(6, &badLoad) == kAksError);
        gChosenChipId.data[0] ^= 1;

        IOMemoryDescriptor inDesc;
        std::memcpy(inDesc.bytes, userKbBlob, userKbLen);
        inDesc.length = userKbLen;
        uint64_t loadedH = 0;
        IOExternalMethodArguments loadArgs{nullptr, 0, &loadedH, 1, nullptr, 0, nullptr, 0, nullptr, 0, &inDesc, static_cast<uint32_t>(userKbLen)};
        assert(aksd2->externalMethod(6, &loadArgs) == kIOReturnSuccess && loadedH == 1);
        assert(inDesc.prepared == 1 && inDesc.completed == 1);

        uint64_t setIn[4] = {loadedH, 501, 0, 0};
        IOExternalMethodArguments ss{setIn, 4};
        assert(aksd2->externalMethod(5, &ss) == kIOReturnSuccess);

        uint8_t boundBlob[32]{};
        IOExternalMethodArguments sv501{&h501, 1, nullptr, 0, boundBlob, sizeof(boundBlob)};
        assert(aksd2->externalMethod(3, &sv501) == kIOReturnSuccess && sv501.structureOutputSize == kUserBlobBytes);

        IOExternalMethodArguments dsLocked{&h501, 1, nullptr, 0, stateBuf, sizeof(stateBuf)};
        assert(aksd2->externalMethod(35, &dsLocked) == kIOReturnSuccess);
        std::map<std::string, int64_t> decoded;
        assert(decodeDerState(stateBuf, dsLocked.structureOutputSize, decoded));
        assert(decoded["sls"] == 1 && decoded["bh"] == -501);

        uint64_t unlkIn[3] = {h501, 0, 0};
        IOExternalMethodArguments ulk{unlkIn, 3};
        assert(aksd2->externalMethod(12, &ulk) == kIOReturnSuccess);
        IOExternalMethodArguments unl{&loadedH, 1};
        assert(aksd2->externalMethod(4, &unl) == kIOReturnSuccess);

        uint64_t uIn501[2] = {h501, 7};
        IOExternalMethodArguments u501{uIn501, 2, nullptr, 0, back, sizeof(back), nullptr, 0, wrapped501, 48};
        assert(secd501r->externalMethod(11, &u501) == kIOReturnSuccess && u501.structureOutputSize == 40);
        assert(std::memcmp(back, plain40, 40) == 0);

        uint64_t h2 = 0;
        IOExternalMethodArguments l2{nullptr, 0, &h2, 1, nullptr, 0, nullptr, 0, boundBlob, kUserBlobBytes};
        assert(aksd2->externalMethod(6, &l2) == kIOReturnSuccess && h2 == 1);
        uint64_t crossSet[4] = {h2, 502, 0, 0};
        IOExternalMethodArguments cs{crossSet, 4};
        assert(aksd2->externalMethod(5, &cs) == kAksError);
    }

    secd501r->release();
    aksd2->release();
    destroyService(rebooted);
}

void testPianoUiAuthAndRefKey()
{
    gUiBootArg = 1;
    gAuthModeBootArg = 1;
    gChosenChipId.data = {0x01, 0x00, 0x48, 0x41, 0x59, 0x4e, 0x55, 0x47};

    auto *service = new AppleKeyStore;
    assert(service->start(nullptr));
    assert(service->boolProps["AksUiReadOnly"] == true);

    MockTask plainUi{false, {}};
    MockTask authUi{false, {}};
    MockTask nonRootCoreauthd{false, {"com.apple.keystore.access-keychain-keys"}};
    MockTask userSecd{false, {"com.apple.keystore.access-keychain-keys"}};
    MockTask userBt{false, {"com.apple.BluetoothServices"}};
    MockTask nonRootAksd{false, {"com.apple.keystore.domain.select", "com.apple.keystore.config.set.user_uuid"}};

    // Refused non-root auth/keybag daemons and Bluetooth/AKSd impostors even when piano-aks-ui=1.
    for (const char *name : {"SecurityAgent", "AuthorizationHos", "authd", "loginwindow", "opendirectoryd", "keybagd"}) {
        gMockProcName = name;
        IOUserClient *out = nullptr;
        assert(service->newUserClient(&plainUi, &plainUi, 0, nullptr, &out) == kIOReturnNotReady && !out);
    }
    gMockProcName = "bluetoothd";
    {
        IOUserClient *out = nullptr;
        assert(service->newUserClient(&userBt, &userBt, 0, nullptr, &out) == kIOReturnNotReady && !out);
    }
    gMockProcName = "applekeystored";
    {
        IOUserClient *out = nullptr;
        assert(service->newUserClient(&nonRootAksd, &nonRootAksd, 0, nullptr, &out) == kIOReturnNotReady && !out);
    }

    // Control Center / Widget UI (Path C)
    IOUserClient *ui = openAs(service, plainUi, 501, "ControlCenter");
    assert(service->intProps["AksOpenedUi"] == 1);
    {
        uint64_t bag0 = 0, bag501 = static_cast<uint64_t>(static_cast<int64_t>(-501)), lockOut = 0, sysOut = 9;
        uint8_t buf[256]{};
        IOExternalMethodArguments ls0{&bag0, 1, &lockOut, 1};
        assert(ui->externalMethod(7, &ls0) == kIOReturnSuccess && lockOut == 4);
        IOExternalMethodArguments ls501{&bag501, 1, &lockOut, 1};
        assert(ui->externalMethod(7, &ls501) == kAksNotFound);
        IOExternalMethodArguments ds0{&bag0, 1, nullptr, 0, buf, sizeof(buf)};
        assert(ui->externalMethod(35, &ds0) == kIOReturnSuccess);
        std::map<std::string, int64_t> dec;
        assert(decodeDerState(buf, ds0.structureOutputSize, dec) && dec["sls"] == 0 && dec["ss"] == 4 && dec["bh"] == 0);
        IOExternalMethodArguments ds501{&bag501, 1, nullptr, 0, buf, sizeof(buf)};
        assert(ui->externalMethod(35, &ds501) == kAksNotFound);
        IOExternalMethodArguments cfg{&bag0, 1, nullptr, 0, buf, sizeof(buf)};
        assert(ui->externalMethod(31, &cfg) == kIOReturnSuccess);
        assert(cfg.structureOutputSize == 64 && hex(buf, 64) == kExpectedConfigDer);
        assert(decodeDerState(buf, cfg.structureOutputSize, dec) && dec["gp"] == 300);
        uint64_t req501 = 501;
        IOExternalMethodArguments gs501{&req501, 1, &sysOut, 1};
        assert(ui->externalMethod(14, &gs501) == kAksNotFound);
        uint64_t wrapIn[2] = {0, 7}, wrapOut = 0;
        IOExternalMethodArguments w{wrapIn, 2, &wrapOut, 1, buf, sizeof(buf), nullptr, 0, "abc", 3};
        assert(ui->externalMethod(10, &w) == kAksUnsupported);
        IOExternalMethodArguments rk{&bag0, 1, nullptr, 0, buf, sizeof(buf), nullptr, 0, "abc", 3};
        assert(ui->externalMethod(43, &rk) == kAksUnsupported);
        IOExternalMethodArguments cb{wrapIn, 1, &wrapOut, 1};
        assert(ui->externalMethod(2, &cb) == kAksUnsupported);
    }
    ui->release();

    // coreautha (role=1) & non-root coreauthd (role=2) + machdep.piano_aks_auth modes 0..5
    IOUserClient *ca = openAs(service, authUi, 501, "coreautha");
    IOUserClient *cd = openAs(service, nonRootCoreauthd, 501, "coreauthd");
    assert(service->intProps["AksOpenedAuth"] == 2);
    {
        uint64_t bag0 = 0, bag501 = static_cast<uint64_t>(static_cast<int64_t>(-501)), lockOut = 0;
        uint8_t buf[256]{};
        IOExternalMethodArguments ls501{&bag501, 1, &lockOut, 1};
        assert(ca->externalMethod(7, &ls501) == kAksNotFound);
        assert(cd->externalMethod(7, &ls501) == kAksNotFound);
        IOExternalMethodArguments ds0{&bag0, 1, nullptr, 0, buf, sizeof(buf)};
        assert(ca->externalMethod(35, &ds0) == kIOReturnSuccess);

        // Sysctl boundary tests: -1 and 6 rejected with EINVAL
        int badMode = 6;
        struct sysctl_req reqBad{&badMode, sizeof(badMode)};
        assert(gOidAksAuth.oid_handler(&gOidAksAuth, nullptr, 0, &reqBad) == EINVAL);

        int m3 = 3;
        struct sysctl_req req3{&m3, sizeof(m3)};
        assert(gOidAksAuth.oid_handler(&gOidAksAuth, nullptr, 0, &req3) == 0);
        IOExternalMethodArguments dsSys{&bag0, 1, nullptr, 0, buf, sizeof(buf)};
        assert(ca->externalMethod(35, &dsSys) == kAksNotFound);

        int m4 = 4;
        struct sysctl_req req4{&m4, sizeof(m4)};
        assert(gOidAksAuth.oid_handler(&gOidAksAuth, nullptr, 0, &req4) == 0);
        assert(ca->externalMethod(35, &dsSys) == kAksUnsupported);

        int m5 = 5;
        struct sysctl_req req5{&m5, sizeof(m5)};
        assert(gOidAksAuth.oid_handler(&gOidAksAuth, nullptr, 0, &req5) == 0);
        assert(ca->externalMethod(35, &dsSys) == kIOReturnSuccess);
        std::map<std::string, int64_t> dec;
        assert(decodeDerState(buf, dsSys.structureOutputSize, dec) && dec["sls"] == 3);

        int m2 = 2;
        struct sysctl_req req2{&m2, sizeof(m2)};
        assert(gOidAksAuth.oid_handler(&gOidAksAuth, nullptr, 0, &req2) == 0);
        gMockProcName = "coreauthd";
        IOUserClient *refusedCd = nullptr;
        assert(service->newUserClient(&nonRootCoreauthd, &nonRootCoreauthd, 0, nullptr, &refusedCd) == kIOReturnNotReady);
        IOUserClient *okCa = openAs(service, authUi, 501, "LocalAuthentica");
        okCa->release();

        int m1 = 1;
        struct sysctl_req req1{&m1, sizeof(m1)};
        assert(gOidAksAuth.oid_handler(&gOidAksAuth, nullptr, 0, &req1) == 0);
    }
    ca->release();
    cd->release();

    // User secd RefKey (sel=43) complete round-trip: ocwe, od, oe, ow, ouw, oskc, orwk, ovk, odel + tamper rejection
    IOUserClient *secd501 = openAs(service, userSecd, 501, "secd");
    assert(service->intProps["AksOpenedUserSecd"] == 1);
    {
        uint64_t h501 = static_cast<uint64_t>(static_cast<int64_t>(-501));
        const uint8_t secret[24] = {0xde,0xad,0xbe,0xef,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20};
        auto reqOcwe = makeDerDict({{"o", derUtf8("ocwe")}, {"bc", derInt(4)}, {"kt", derInt(1)},
                                    {"d", derOctet(secret, sizeof(secret))}});
        uint8_t outOcwe[512]{};
        IOExternalMethodArguments aOcwe{&h501, 1, nullptr, 0, outOcwe, sizeof(outOcwe), nullptr, 0,
                                        reqOcwe.data(), static_cast<uint32_t>(reqOcwe.size())};
        assert(secd501->externalMethod(43, &aOcwe) == kIOReturnSuccess && aOcwe.structureOutputSize > 0);

        DerTlv rkTlv, ctTlv;
        assert(findDerDictValue(outOcwe, aOcwe.structureOutputSize, "rk", rkTlv));
        assert(findDerDictValue(outOcwe, aOcwe.structureOutputSize, "d", ctTlv));
        std::vector<uint8_t> rkRaw(rkTlv.hdr, rkTlv.next);
        std::vector<uint8_t> ctRaw(ctTlv.hdr, ctTlv.next);

        // od (ro=1 -> raw plaintext)
        auto reqOd = makeDerDict({{"o", derUtf8("od")}, {"ro", derInt(1)}, {"rk", rkRaw}, {"d", ctRaw}});
        uint8_t ptOut[128]{};
        IOExternalMethodArguments aOd{&h501, 1, nullptr, 0, ptOut, sizeof(ptOut), nullptr, 0,
                                      reqOd.data(), static_cast<uint32_t>(reqOd.size())};
        assert(secd501->externalMethod(43, &aOd) == kIOReturnSuccess && aOd.structureOutputSize == sizeof(secret));
        assert(std::memcmp(ptOut, secret, sizeof(secret)) == 0);

        // ouw on ENC ciphertext must fail MAC/AAD domain separation
        auto reqWrongOp = makeDerDict({{"o", derUtf8("ouw")}, {"ro", derInt(1)}, {"rk", rkRaw}, {"d", ctRaw}});
        IOExternalMethodArguments aWrongOp{&h501, 1, nullptr, 0, ptOut, sizeof(ptOut), nullptr, 0,
                                           reqWrongOp.data(), static_cast<uint32_t>(reqWrongOp.size())};
        assert(secd501->externalMethod(43, &aWrongOp) == kAksError);

        // ow -> ouw round-trip
        auto reqOw = makeDerDict({{"o", derUtf8("ow")}, {"ro", derInt(1)}, {"rk", rkRaw},
                                  {"d", derOctet(secret, sizeof(secret))}});
        uint8_t wrpBuf[256]{};
        IOExternalMethodArguments aOw{&h501, 1, nullptr, 0, wrpBuf, sizeof(wrpBuf), nullptr, 0,
                                      reqOw.data(), static_cast<uint32_t>(reqOw.size())};
        assert(secd501->externalMethod(43, &aOw) == kIOReturnSuccess);
        auto reqOuw = makeDerDict({{"o", derUtf8("ouw")}, {"ro", derInt(1)}, {"rk", rkRaw},
                                   {"d", derOctet(wrpBuf, aOw.structureOutputSize)}});
        IOExternalMethodArguments aOuw{&h501, 1, nullptr, 0, ptOut, sizeof(ptOut), nullptr, 0,
                                       reqOuw.data(), static_cast<uint32_t>(reqOuw.size())};
        assert(secd501->externalMethod(43, &aOuw) == kIOReturnSuccess && aOuw.structureOutputSize == sizeof(secret));
        assert(std::memcmp(ptOut, secret, sizeof(secret)) == 0);

        // oskc reclass + ovk + odel
        auto reqOskc = makeDerDict({{"o", derUtf8("oskc")}, {"rk", rkRaw}, {"bc", derInt(8)}});
        uint8_t rk2Buf[256]{};
        IOExternalMethodArguments aOskc{&h501, 1, nullptr, 0, rk2Buf, sizeof(rk2Buf), nullptr, 0,
                                        reqOskc.data(), static_cast<uint32_t>(reqOskc.size())};
        assert(secd501->externalMethod(43, &aOskc) == kIOReturnSuccess);
        std::vector<uint8_t> rk2Raw(rk2Buf, rk2Buf + aOskc.structureOutputSize);
        auto reqOrwk = makeDerDict({{"o", derUtf8("orwk")}, {"rk", rk2Raw}, {"dbh", derInt(-501)}});
        uint8_t rk3Buf[256]{};
        IOExternalMethodArguments aOrwk{&h501, 1, nullptr, 0, rk3Buf, sizeof(rk3Buf), nullptr, 0,
                                        reqOrwk.data(), static_cast<uint32_t>(reqOrwk.size())};
        assert(secd501->externalMethod(43, &aOrwk) == kIOReturnSuccess);
        rk2Raw.assign(rk3Buf, rk3Buf + aOrwk.structureOutputSize);

        auto reqOvk = makeDerDict({{"o", derUtf8("ovk")}, {"rk", rk2Raw}});
        IOExternalMethodArguments aOvk{&h501, 1, nullptr, 0, ptOut, sizeof(ptOut), nullptr, 0,
                                       reqOvk.data(), static_cast<uint32_t>(reqOvk.size())};
        assert(secd501->externalMethod(43, &aOvk) == kIOReturnSuccess);

        auto reqOdel = makeDerDict({{"o", derUtf8("odel")}, {"rk", rk2Raw}});
        IOExternalMethodArguments aOdel{&h501, 1, nullptr, 0, ptOut, sizeof(ptOut), nullptr, 0,
                                        reqOdel.data(), static_cast<uint32_t>(reqOdel.size())};
        assert(secd501->externalMethod(43, &aOdel) == kIOReturnSuccess);

        // Tampered RefKey fails ovk
        rk2Raw.back() ^= 1;
        auto reqBadOvk = makeDerDict({{"o", derUtf8("ovk")}, {"rk", rk2Raw}});
        IOExternalMethodArguments aBadOvk{&h501, 1, nullptr, 0, ptOut, sizeof(ptOut), nullptr, 0,
                                          reqBadOvk.data(), static_cast<uint32_t>(reqBadOvk.size())};
        assert(secd501->externalMethod(43, &aBadOvk) == kAksError);
    }
    secd501->release();
    destroyService(service);
}

void testEcosystemAllowlistHomeKitAndSidp()
{
    gUiBootArg = 1;
    gAuthModeBootArg = 1;
    gChosenChipId.data = {0x01, 0x00, 0x48, 0x41, 0x59, 0x4e, 0x55, 0x47};

    auto *service = new AppleKeyStore;
    assert(service->start(nullptr) && service->publications == 1);
    assert(service->intProps["AksOpenedEco"] == 0);

    MockTask entitledUser{false, {"com.apple.keystore.access-keychain-keys"}};
    MockTask plainUser{false, {}};
    MockTask plainRoot{true, {}};
    MockTask rootKeys{true, {"com.apple.keystore.access-keychain-keys"}};

    // 1. homed & willowd: entitled gets kCapState | kCapKeys + sel=43 RefKey; unentitled gets read-only state.
    const uint64_t h501 = static_cast<uint64_t>(static_cast<int64_t>(-501));
    const uint64_t hSess = static_cast<uint64_t>(static_cast<int64_t>(-2));
    for (const char *proc : {"homed", "willowd"}) {
        IOUserClient *hk = openAs(service, entitledUser, 501, proc);
        const uint8_t secret[16] = {0x42, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15};
        auto reqOcwe = makeDerDict({{"o", derUtf8("ocwe")}, {"bc", derInt(4)}, {"kt", derInt(1)},
                                    {"d", derOctet(secret, sizeof(secret))}});
        uint8_t outOcwe[512]{};
        IOExternalMethodArguments aOcwe{&h501, 1, nullptr, 0, outOcwe, sizeof(outOcwe), nullptr, 0,
                                        reqOcwe.data(), static_cast<uint32_t>(reqOcwe.size())};
        assert(hk->externalMethod(43, &aOcwe) == kIOReturnSuccess && aOcwe.structureOutputSize > 0);
        DerTlv rkTlv, ctTlv;
        assert(findDerDictValue(outOcwe, aOcwe.structureOutputSize, "rk", rkTlv));
        assert(findDerDictValue(outOcwe, aOcwe.structureOutputSize, "d", ctTlv));
        auto reqOd = makeDerDict({{"o", derUtf8("od")}, {"ro", derInt(1)},
                                  {"rk", std::vector<uint8_t>(rkTlv.hdr, rkTlv.next)},
                                  {"d", std::vector<uint8_t>(ctTlv.hdr, ctTlv.next)}});
        uint8_t ptOut[64]{};
        IOExternalMethodArguments aOd{&hSess, 1, nullptr, 0, ptOut, sizeof(ptOut), nullptr, 0,
                                      reqOd.data(), static_cast<uint32_t>(reqOd.size())};
        assert(hk->externalMethod(43, &aOd) == kIOReturnSuccess && aOd.structureOutputSize == sizeof(secret));
        assert(std::memcmp(ptOut, secret, sizeof(secret)) == 0);

        // sel=84 op=0x1a returns 25-byte DER SIDP zero stub on entitled client too.
        uint64_t fvOp = 0x1a;
        uint8_t sidpBuf[64]{};
        IOExternalMethodArguments sidp{&fvOp, 1, nullptr, 0, sidpBuf, sizeof(sidpBuf)};
        assert(hk->externalMethod(84, &sidp) == kIOReturnSuccess && sidp.structureOutputSize == 25);
        assert(sidpBuf[0] == 0x30 && sidpBuf[1] == 0x17 && sidpBuf[2] == 0x04 && sidpBuf[3] == 0x15);
        for (size_t i = 4; i < 25; ++i) assert(sidpBuf[i] == 0);
        hk->release();

        IOUserClient *hkRo = openAs(service, plainUser, 501, proc);
        uint8_t buf[160]{};
        IOExternalMethodArguments aRkBlocked{&h501, 1, nullptr, 0, buf, sizeof(buf), nullptr, 0,
                                             reqOcwe.data(), static_cast<uint32_t>(reqOcwe.size())};
        assert(hkRo->externalMethod(43, &aRkBlocked) == kAksUnsupported);
        IOExternalMethodArguments ds501{&h501, 1, nullptr, 0, buf, sizeof(buf)};
        assert(hkRo->externalMethod(35, &ds501) == kIOReturnSuccess);
        std::map<std::string, int64_t> dec;
        assert(decodeDerState(buf, ds501.structureOutputSize, dec) && dec["sls"] == 0 && dec["bh"] == -501);
        hkRo->release();
    }
    assert(service->intProps["AksOpenedEco"] == 0);

    // 2. Ecosystem daemon allowlist (16 daemons + 16-char MAXCOMLEN truncations; ctkd moved to SoftAKS) -> AksOpenedEco, strict RO, sel=84 op=0x1a.
    // Entitled identityservices/identityservicesd additionally receive narrow kCapRefKey on sel=43 (ML-KEM / SoftAKS RefKey),
    // while unentitled identityservicesd and all other ecosystem daemons (even when entitled) stay blocked on sel=43.
    struct EcoCase { const char *name; MockTask *task; uid_t uid; bool expectRefKey; };
    EcoCase cases[] = {
        {"akd", &entitledUser, 501, false},
        {"apsd", &plainRoot, 0, false},
        {"cloudd", &plainUser, 501, false},
        {"bird", &plainUser, 501, false},
        {"identityservices", &entitledUser, 501, true},
        {"identityservicesd", &entitledUser, 501, true},
        {"identityservicesd", &plainUser, 501, false},
        {"imagent", &plainUser, 501, false},
        {"sharingd", &plainUser, 501, false},
        {"rapportd", &plainUser, 501, false},
        {"findmydeviced", &plainRoot, 0, false},
        {"searchpartyd", &plainRoot, 0, false},
        {"trustd", &plainRoot, 0, false},
        {"fairplayd", &plainRoot, 0, false},
        {"fairplaydeviceid", &plainRoot, 0, false},
        {"fairplaydeviceidentityd", &plainRoot, 0, false},
        {"adid", &plainRoot, 0, false},
        {"accountsd", &plainUser, 501, false},
        {"cdpd", &plainUser, 501, false},
    };
    const uint64_t uiBefore = service->intProps["AksOpenedUi"];
    uint64_t expectedEco = 0;
    for (const EcoCase &ec : cases) {
        IOUserClient *c = openAs(service, *ec.task, ec.uid, ec.name);
        ++expectedEco;
        assert(service->intProps["AksOpenedEco"] == expectedEco);
        assert(service->intProps["AksOpenedUi"] == uiBefore);

        uint8_t buf[256]{};
        uint64_t fvOp = 0x1a, badOp = 0x11, lockOut = 0, sysOut = 0, req501 = 501;
        IOExternalMethodArguments sidp{&fvOp, 1, nullptr, 0, buf, sizeof(buf)};
        assert(c->externalMethod(84, &sidp) == kIOReturnSuccess && sidp.structureOutputSize == 25);
        assert(buf[0] == 0x30 && buf[1] == 0x17 && buf[2] == 0x04 && buf[3] == 0x15);
        for (size_t i = 4; i < 25; ++i) assert(buf[i] == 0);

        IOExternalMethodArguments sidpBad{&badOp, 1, nullptr, 0, buf, sizeof(buf)};
        assert(c->externalMethod(84, &sidpBad) == kIOReturnNotPermitted);
        IOExternalMethodArguments sidpEmpty{nullptr, 0, nullptr, 0, buf, sizeof(buf)};
        assert(c->externalMethod(84, &sidpEmpty) == kIOReturnNotPermitted);
        IOExternalMethodArguments sidpScalarOut{&fvOp, 1, &lockOut, 1, buf, sizeof(buf)};
        assert(c->externalMethod(84, &sidpScalarOut) == kIOReturnNotPermitted);

        IOExternalMethodArguments ls501{&h501, 1, &lockOut, 1};
        assert(c->externalMethod(7, &ls501) == kIOReturnSuccess && lockOut == kUnlockedSinceBoot);
        IOExternalMethodArguments gs501{&req501, 1, &sysOut, 1};
        assert(c->externalMethod(14, &gs501) == kIOReturnSuccess && static_cast<int64_t>(sysOut) == -501);
        IOExternalMethodArguments ds501{&h501, 1, nullptr, 0, buf, sizeof(buf)};
        assert(c->externalMethod(35, &ds501) == kIOReturnSuccess);
        std::map<std::string, int64_t> dec;
        assert(decodeDerState(buf, ds501.structureOutputSize, dec) && dec["sls"] == 0 && dec["bh"] == -501);

        // Bag mutations, wrap/unwrap, and device/FV mutations remain strictly blocked in dispatchReadOnlyMethod.
        uint64_t wIn[2] = {h501, 7}, wOut = 0;
        IOExternalMethodArguments w{wIn, 2, &wOut, 1, buf, sizeof(buf), nullptr, 0, "abc", 3};
        assert(c->externalMethod(10, &w) == kAksUnsupported);
        assert(c->externalMethod(11, &w) == kAksUnsupported);
        for (uint32_t bagSel : {2u, 3u, 4u, 5u, 6u, 12u, 13u}) {
            IOExternalMethodArguments bagArg{&h501, 1, &wOut, 1, buf, sizeof(buf)};
            assert(c->externalMethod(bagSel, &bagArg) == kAksUnsupported);
        }
        for (uint32_t permSel : {8u, 9u, 30u, 32u, 74u, 75u, 76u, 77u, 78u, 85u}) {
            IOExternalMethodArguments permArg{&h501, 1, &wOut, 1, buf, sizeof(buf)};
            assert(c->externalMethod(permSel, &permArg) == kIOReturnNotPermitted);
        }

        IOExternalMethodArguments rk{&h501, 1, nullptr, 0, buf, sizeof(buf), nullptr, 0, "abc", 3};
        if (ec.expectRefKey) {
            assert(c->externalMethod(43, &rk) == kIOReturnBadArgument);
            auto reqKem = makeDerDict({{"o", derUtf8("oc")}, {"bc", derInt(4)}, {"kt", derInt(14)}});
            std::vector<uint8_t> kemOut(4096, 0);
            IOExternalMethodArguments aKem{&h501, 1, nullptr, 0, kemOut.data(), static_cast<uint32_t>(kemOut.size()),
                                           nullptr, 0, reqKem.data(), static_cast<uint32_t>(reqKem.size())};
            assert(c->externalMethod(43, &aKem) == kIOReturnSuccess && aKem.structureOutputSize > 1568);
            DerTlv rkSet, ekTlv;
            assert(findDerDictValue(kemOut.data(), aKem.structureOutputSize, "rk", rkSet) && rkSet.tag == 0x31);
            assert(findDerDictValue(rkSet.hdr, static_cast<size_t>(rkSet.next - rkSet.hdr), "pub", ekTlv) &&
                   ekTlv.valLen == 1568);
            auto reqEnc = makeDerDict({{"o", derUtf8("oke")}, {"kt", derInt(14)},
                                       {"pub", std::vector<uint8_t>(ekTlv.hdr, ekTlv.next)}});
            std::vector<uint8_t> encOut(4096, 0);
            IOExternalMethodArguments aEnc{&h501, 1, nullptr, 0, encOut.data(), static_cast<uint32_t>(encOut.size()),
                                           nullptr, 0, reqEnc.data(), static_cast<uint32_t>(reqEnc.size())};
            assert(c->externalMethod(43, &aEnc) == kIOReturnSuccess);
            DerTlv ctTlv, ssTlv;
            assert(findDerDictValue(encOut.data(), aEnc.structureOutputSize, "d", ctTlv) && ctTlv.valLen == 1568);
            assert(findDerDictValue(encOut.data(), aEnc.structureOutputSize, "ock", ssTlv) && ssTlv.valLen == 32);
            auto reqDec = makeDerDict({{"o", derUtf8("okd")}, {"ro", derInt(1)},
                                       {"rk", std::vector<uint8_t>(kemOut.data(), kemOut.data() + aKem.structureOutputSize)},
                                       {"d", std::vector<uint8_t>(ctTlv.hdr, ctTlv.next)}});
            uint8_t ssDec[32]{};
            IOExternalMethodArguments aDec{&h501, 1, nullptr, 0, ssDec, sizeof(ssDec), nullptr, 0,
                                           reqDec.data(), static_cast<uint32_t>(reqDec.size())};
            assert(c->externalMethod(43, &aDec) == kIOReturnSuccess && std::memcmp(ssDec, ssTlv.val, 32) == 0);
            auto reqSik = makeDerDict({{"o", derUtf8("oskc2")}, {"bc", derInt(4)}, {"kt", derInt(1)}});
            IOExternalMethodArguments aSik{&h501, 1, nullptr, 0, buf, sizeof(buf), nullptr, 0,
                                           reqSik.data(), static_cast<uint32_t>(reqSik.size())};
            assert(c->externalMethod(43, &aSik) == kAksUnsupported);
        } else {
            assert(c->externalMethod(43, &rk) == kAksUnsupported);
        }
        c->release();
    }

    // 3. ADR-002: root auth/keybag daemons (even with access-keychain-keys) must never get key ops or eco admission.
    for (const char *blocked : {"SecurityAgent", "AuthorizationHost", "AuthorizationHos", "loginwindow", "keybagd"}) {
        gMockProcName = blocked;
        IOUserClient *out = nullptr;
        assert(service->newUserClient(&rootKeys, &rootKeys, 0, nullptr, &out) == kIOReturnNotReady && !out);
    }
    IOUserClient *cdRoot = openAs(service, rootKeys, 0, "coreauthd");
    uint8_t buf[256]{};
    IOExternalMethodArguments cd501{&h501, 1, nullptr, 0, buf, sizeof(buf)};
    assert(cdRoot->externalMethod(35, &cd501) == kAksNotFound);
    cdRoot->release();
    assert(service->intProps["AksOpenedEco"] == expectedEco);

    destroyService(service);
}
void verifyCompactP256SignAndEcdhWithOpenSsl(IOUserClient *client, uint64_t bagHandle, int64_t kt)
{
    uint8_t ocOut[512]{};
    auto reqOc = makeDerDict({{"o", derUtf8("oc")}, {"bc", derInt(4)}, {"kt", derInt(kt)}});
    IOExternalMethodArguments aOc{&bagHandle, 1, nullptr, 0, ocOut, sizeof(ocOut), nullptr, 0,
                                    reqOc.data(), static_cast<uint32_t>(reqOc.size())};
    assert(client->externalMethod(43, &aOc) == kIOReturnSuccess && aOc.structureOutputSize > 0);

    DerTlv rkSet, pubTlv;
    std::vector<uint8_t> blobRaw(ocOut, ocOut + aOc.structureOutputSize);
    assert(findDerDictValue(blobRaw.data(), blobRaw.size(), "rk", rkSet) && rkSet.tag == 0x31);
    const uint8_t *rkBytes = rkSet.hdr;
    const size_t rkLen = static_cast<size_t>(rkSet.next - rkSet.hdr);
    assert(findDerDictValue(rkBytes, rkLen, "pub", pubTlv) && pubTlv.tag == 0x04 && pubTlv.valLen == 32);

    // Verify pub32 decompresses with even Y and verifies RFC 6979 osgn signature via OpenSSL 3 EVP_PKEY.
    EC_GROUP *grp = EC_GROUP_new_by_curve_name(NID_X9_62_prime256v1);
    assert(grp != nullptr);
    BIGNUM *bnX = BN_bin2bn(pubTlv.val, 32, nullptr);
    EC_POINT *pt = EC_POINT_new(grp);
    assert(bnX && pt && EC_POINT_set_compressed_coordinates(grp, pt, bnX, 0, nullptr) == 1);
    uint8_t pub65[65]{};
    assert(EC_POINT_point2oct(grp, pt, POINT_CONVERSION_UNCOMPRESSED, pub65, sizeof(pub65), nullptr) == 65);
    EC_POINT_free(pt);
    BN_free(bnX);
    EC_GROUP_free(grp);

    OSSL_PARAM_BLD *bld = OSSL_PARAM_BLD_new();
    assert(bld && OSSL_PARAM_BLD_push_utf8_string(bld, OSSL_PKEY_PARAM_GROUP_NAME, "prime256v1", 0) == 1);
    assert(OSSL_PARAM_BLD_push_octet_string(bld, OSSL_PKEY_PARAM_PUB_KEY, pub65, sizeof(pub65)) == 1);
    OSSL_PARAM *params = OSSL_PARAM_BLD_to_param(bld);
    EVP_PKEY_CTX *fromCtx = EVP_PKEY_CTX_new_from_name(nullptr, "EC", nullptr);
    EVP_PKEY *evpPub = nullptr;
    assert(params && fromCtx && EVP_PKEY_fromdata_init(fromCtx) == 1);
    assert(EVP_PKEY_fromdata(fromCtx, &evpPub, EVP_PKEY_PUBLIC_KEY, params) == 1 && evpPub != nullptr);
    EVP_PKEY_CTX_free(fromCtx);
    OSSL_PARAM_free(params);
    OSSL_PARAM_BLD_free(bld);

    uint8_t digest[32]{};
    for (size_t i = 0; i < sizeof(digest); ++i)
        digest[i] = static_cast<uint8_t>(0xa5 ^ (i + static_cast<size_t>(kt)));
    auto reqOsgn = makeDerDict({{"o", derUtf8("osgn")}, {"ro", derInt(1)}, {"rk", blobRaw},
                                {"d", derOctet(digest, sizeof(digest))}});
    uint8_t sigBuf[128]{};
    IOExternalMethodArguments aOsgn{&bagHandle, 1, nullptr, 0, sigBuf, sizeof(sigBuf), nullptr, 0,
                                      reqOsgn.data(), static_cast<uint32_t>(reqOsgn.size())};
    assert(client->externalMethod(43, &aOsgn) == kIOReturnSuccess &&
           aOsgn.structureOutputSize > 0 && aOsgn.structureOutputSize <= 72);

    EVP_PKEY_CTX *vCtx = EVP_PKEY_CTX_new(evpPub, nullptr);
    assert(vCtx && EVP_PKEY_verify_init(vCtx) == 1);
    assert(EVP_PKEY_verify(vCtx, sigBuf, aOsgn.structureOutputSize, digest, sizeof(digest)) == 1);
    EVP_PKEY_CTX_free(vCtx);

    // Verify ock ECDH matches OpenSSL EVP_PKEY_derive.
    EVP_PKEY *peerKey = EVP_EC_gen("prime256v1");
    assert(peerKey != nullptr);
    uint8_t peerPub[65]{};
    size_t peerPubLen = sizeof(peerPub);
    assert(EVP_PKEY_get_octet_string_param(peerKey, OSSL_PKEY_PARAM_ENCODED_PUBLIC_KEY,
                                           peerPub, sizeof(peerPub), &peerPubLen) == 1 && peerPubLen == 65);

    auto reqOck = makeDerDict({{"o", derUtf8("ock")}, {"ro", derInt(1)}, {"rk", blobRaw},
                               {"pub", derOctet(peerPub, peerPubLen)}});
    uint8_t aksShared[32]{};
    IOExternalMethodArguments aOck{&bagHandle, 1, nullptr, 0, aksShared, sizeof(aksShared), nullptr, 0,
                                     reqOck.data(), static_cast<uint32_t>(reqOck.size())};
    assert(client->externalMethod(43, &aOck) == kIOReturnSuccess && aOck.structureOutputSize == 32);

    EVP_PKEY_CTX *dCtx = EVP_PKEY_CTX_new(peerKey, nullptr);
    uint8_t osslShared[32]{};
    size_t osslLen = sizeof(osslShared);
    assert(dCtx && EVP_PKEY_derive_init(dCtx) == 1 && EVP_PKEY_derive_set_peer(dCtx, evpPub) == 1);
    assert(EVP_PKEY_derive(dCtx, osslShared, &osslLen) == 1 && osslLen == 32);
    assert(std::memcmp(aksShared, osslShared, 32) == 0);
    EVP_PKEY_CTX_free(dCtx);
    EVP_PKEY_free(peerKey);
    EVP_PKEY_free(evpPub);

    // Verify oskc / orwk / ovk / odel preserve kt & pub, tampered pub fails, and oa stays unsupported.
    auto reqOskc = makeDerDict({{"o", derUtf8("oskc")}, {"rk", blobRaw}, {"bc", derInt(8)}});
    uint8_t rk2Buf[256]{};
    IOExternalMethodArguments aOskc{&bagHandle, 1, nullptr, 0, rk2Buf, sizeof(rk2Buf), nullptr, 0,
                                    reqOskc.data(), static_cast<uint32_t>(reqOskc.size())};
    assert(client->externalMethod(43, &aOskc) == kIOReturnSuccess);
    std::vector<uint8_t> rk2Raw(rk2Buf, rk2Buf + aOskc.structureOutputSize);

    auto reqOrwk = makeDerDict({{"o", derUtf8("orwk")}, {"rk", rk2Raw}, {"dbh", derInt(-501)}});
    uint8_t rk3Buf[256]{};
    IOExternalMethodArguments aOrwk{&bagHandle, 1, nullptr, 0, rk3Buf, sizeof(rk3Buf), nullptr, 0,
                                    reqOrwk.data(), static_cast<uint32_t>(reqOrwk.size())};
    assert(client->externalMethod(43, &aOrwk) == kIOReturnSuccess);
    std::vector<uint8_t> rk3Raw(rk3Buf, rk3Buf + aOrwk.structureOutputSize);

    uint8_t tmpOut[64]{};
    auto reqOvk = makeDerDict({{"o", derUtf8("ovk")}, {"rk", rk3Raw}});
    IOExternalMethodArguments aOvk{&bagHandle, 1, nullptr, 0, tmpOut, sizeof(tmpOut), nullptr, 0,
                                   reqOvk.data(), static_cast<uint32_t>(reqOvk.size())};
    assert(client->externalMethod(43, &aOvk) == kIOReturnSuccess);

    std::vector<uint8_t> rkTampered = rk3Raw;
    rkTampered.back() ^= 1;
    auto reqBadOvk = makeDerDict({{"o", derUtf8("ovk")}, {"rk", rkTampered}});
    IOExternalMethodArguments aBadOvk{&bagHandle, 1, nullptr, 0, tmpOut, sizeof(tmpOut), nullptr, 0,
                                      reqBadOvk.data(), static_cast<uint32_t>(reqBadOvk.size())};
    assert(client->externalMethod(43, &aBadOvk) == kAksError);

    auto reqOdel = makeDerDict({{"o", derUtf8("odel")}, {"rk", rk3Raw}});
    IOExternalMethodArguments aOdel{&bagHandle, 1, nullptr, 0, tmpOut, sizeof(tmpOut), nullptr, 0,
                                    reqOdel.data(), static_cast<uint32_t>(reqOdel.size())};
    assert(client->externalMethod(43, &aOdel) == kIOReturnSuccess);

    auto reqOa = makeDerDict({{"o", derUtf8("oa")}, {"rk", rk3Raw}});
    IOExternalMethodArguments aOa{&bagHandle, 1, nullptr, 0, tmpOut, sizeof(tmpOut), nullptr, 0,
                                  reqOa.data(), static_cast<uint32_t>(reqOa.size())};
    assert(client->externalMethod(43, &aOa) == kAksUnsupported);
}

void verifySoftAksKemAllVariants(IOUserClient *client, uint64_t bagHandle)
{
    struct KemCase {
        int64_t kt;
        size_t pubBytes;
        size_t ctBytes;
        const char *ccSym;
    };
    const KemCase cases[] = {
        {kRefKeyTypeKyber768, 1184, 1088, "cckem_kyber768"},
        {kRefKeyTypeKyber1024, 1568, 1568, "cckem_kyber1024"},
        {kRefKeyTypeMlkem768, 1184, 1088, "cckem_mlkem768"},
        {kRefKeyTypeMlkem1024, 1568, 1568, "cckem_mlkem1024"},
    };

#ifdef __APPLE__
    void *ccHandle = dlopen("/usr/lib/system/libcorecrypto.dylib", RTLD_LAZY);
    assert(ccHandle);
    using CcrngFn = void *(*)(int *);
    using CckemInfoFn = const void *(*)();
    using CckemFullInitFn = void (*)(void *, const void *);
    using CckemGenFn = int (*)(void *, void *);
    using CckemExportFn = int (*)(void *, size_t *, void *);
    using CckemImportFn = int (*)(const void *, size_t, const void *, void *);
    using CckemEncapFn = int (*)(void *, size_t, void *, size_t, void *, void *);
    using CckemDecapFn = int (*)(void *, size_t, const void *, size_t, void *);
    using CckemPublicCtxFn = void *(*)(void *);

    auto pCcrng = reinterpret_cast<CcrngFn>(dlsym(ccHandle, "ccrng"));
    auto pFullInit = reinterpret_cast<CckemFullInitFn>(dlsym(ccHandle, "cckem_full_ctx_init"));
    auto pPublicCtx = reinterpret_cast<CckemPublicCtxFn>(dlsym(ccHandle, "cckem_public_ctx"));
    auto pGenKey = reinterpret_cast<CckemGenFn>(dlsym(ccHandle, "cckem_generate_key"));
    auto pExportPub = reinterpret_cast<CckemExportFn>(dlsym(ccHandle, "cckem_export_pubkey"));
    auto pImportPub = reinterpret_cast<CckemImportFn>(dlsym(ccHandle, "cckem_import_pubkey"));
    auto pEncap = reinterpret_cast<CckemEncapFn>(dlsym(ccHandle, "cckem_encapsulate"));
    auto pDecap = reinterpret_cast<CckemDecapFn>(dlsym(ccHandle, "cckem_decapsulate"));
    assert(pCcrng && pFullInit && pPublicCtx && pGenKey && pExportPub && pImportPub && pEncap && pDecap);
    int rngErr = 0;
    void *rng = pCcrng(&rngErr);
    assert(rng && rngErr == 0);
#endif

    for (const KemCase &tc : cases) {
        // 1. op=oc creates KEM RefKey with exact ek pub length.
        auto reqOc = makeDerDict({{"o", derUtf8("oc")}, {"bc", derInt(4)}, {"kt", derInt(tc.kt)}});
        std::vector<uint8_t> blobBuf(4096, 0);
        IOExternalMethodArguments aOc{&bagHandle, 1, nullptr, 0, blobBuf.data(),
                                        static_cast<uint32_t>(blobBuf.size()), nullptr, 0,
                                        reqOc.data(), static_cast<uint32_t>(reqOc.size())};
        assert(client->externalMethod(43, &aOc) == kIOReturnSuccess);
        std::vector<uint8_t> blobRaw(blobBuf.data(), blobBuf.data() + aOc.structureOutputSize);
        DerTlv rkTlv, ktTlv, pubTlv;
        assert(findDerDictValue(blobRaw.data(), blobRaw.size(), "rk", rkTlv) && rkTlv.tag == 0x31);
        const uint8_t *rkInner = rkTlv.hdr;
        const size_t rkInnerLen = static_cast<size_t>(rkTlv.next - rkTlv.hdr);
        int64_t outKt = 0;
        assert(findDerDictValue(rkInner, rkInnerLen, "kt", ktTlv) && decodeDerInt64(ktTlv, outKt) && outKt == tc.kt);
        assert(findDerDictValue(rkInner, rkInnerLen, "pub", pubTlv) && pubTlv.tag == 0x04 &&
               pubTlv.valLen == tc.pubBytes);
        std::vector<uint8_t> ekBytes(pubTlv.val, pubTlv.val + pubTlv.valLen);

        // 2. Self-roundtrip: op=oke (with rk, public-only rk, and top-level kt/pub) -> op=okd (ro=0 and ro=1).
        auto reqOke = makeDerDict({{"o", derUtf8("oke")}, {"rk", blobRaw}});
        std::vector<uint8_t> okeBuf(4096, 0);
        IOExternalMethodArguments aOke{&bagHandle, 1, nullptr, 0, okeBuf.data(),
                                         static_cast<uint32_t>(okeBuf.size()), nullptr, 0,
                                         reqOke.data(), static_cast<uint32_t>(reqOke.size())};
        assert(client->externalMethod(43, &aOke) == kIOReturnSuccess);
        DerTlv ctTlv, ssTlv;
        assert(findDerDictValue(okeBuf.data(), aOke.structureOutputSize, "d", ctTlv) &&
               ctTlv.tag == 0x04 && ctTlv.valLen == tc.ctBytes);
        assert(findDerDictValue(okeBuf.data(), aOke.structureOutputSize, "ock", ssTlv) &&
               ssTlv.tag == 0x04 && ssTlv.valLen == 32);
        std::vector<uint8_t> ctBytes(ctTlv.val, ctTlv.val + ctTlv.valLen);
        std::vector<uint8_t> ssEncap(ssTlv.val, ssTlv.val + 32);

        uint8_t decDerOut[64]{};
        auto reqOkdDer = makeDerDict({{"o", derUtf8("okd")}, {"rk", blobRaw}, {"d", octetOf(ctBytes)}});
        IOExternalMethodArguments aOkdDer{&bagHandle, 1, nullptr, 0, decDerOut, sizeof(decDerOut), nullptr, 0,
                                            reqOkdDer.data(), static_cast<uint32_t>(reqOkdDer.size())};
        assert(client->externalMethod(43, &aOkdDer) == kIOReturnSuccess && aOkdDer.structureOutputSize == 34);
        assert(decDerOut[0] == 0x04 && decDerOut[1] == 32);
        assert(std::memcmp(decDerOut + 2, ssEncap.data(), 32) == 0);

        uint8_t decRawOut[32]{};
        auto reqOkdRaw = makeDerDict({{"o", derUtf8("okd")}, {"ro", derInt(1)}, {"rk", blobRaw}, {"d", octetOf(ctBytes)}});
        IOExternalMethodArguments aOkdRaw{&bagHandle, 1, nullptr, 0, decRawOut, sizeof(decRawOut), nullptr, 0,
                                            reqOkdRaw.data(), static_cast<uint32_t>(reqOkdRaw.size())};
        assert(client->externalMethod(43, &aOkdRaw) == kIOReturnSuccess && aOkdRaw.structureOutputSize == 32);
        assert(std::memcmp(decRawOut, ssEncap.data(), 32) == 0);

        // Top-level kt+pub and public-only rk for op=oke both succeed and decapsulate via op=okd.
        for (const auto &reqAltOke : {
                 makeDerDict({{"o", derUtf8("oke")}, {"kt", derInt(tc.kt)}, {"pub", octetOf(ekBytes)}}),
                 makeDerDict({{"o", derUtf8("oke")}, {"rk", makeDerDict({{"kt", derInt(tc.kt)}, {"pub", octetOf(ekBytes)}})}})
             }) {
            std::vector<uint8_t> altOut(4096, 0);
            IOExternalMethodArguments aAlt{&bagHandle, 1, nullptr, 0, altOut.data(),
                                             static_cast<uint32_t>(altOut.size()), nullptr, 0,
                                             reqAltOke.data(), static_cast<uint32_t>(reqAltOke.size())};
            assert(client->externalMethod(43, &aAlt) == kIOReturnSuccess);
            DerTlv altCt, altSs;
            assert(findDerDictValue(altOut.data(), aAlt.structureOutputSize, "d", altCt) && altCt.valLen == tc.ctBytes);
            assert(findDerDictValue(altOut.data(), aAlt.structureOutputSize, "ock", altSs) && altSs.valLen == 32);
            std::vector<uint8_t> altCtVec(altCt.val, altCt.val + altCt.valLen);
            auto reqAltOkd = makeDerDict({{"o", derUtf8("okd")}, {"ro", derInt(1)}, {"rk", blobRaw}, {"d", octetOf(altCtVec)}});
            uint8_t gotAltSs[32]{};
            IOExternalMethodArguments aAltOkd{&bagHandle, 1, nullptr, 0, gotAltSs, sizeof(gotAltSs), nullptr, 0,
                                              reqAltOkd.data(), static_cast<uint32_t>(reqAltOkd.size())};
            assert(client->externalMethod(43, &aAltOkd) == kIOReturnSuccess && aAltOkd.structureOutputSize == 32);
            assert(std::memcmp(gotAltSs, altSs.val, 32) == 0);
        }

        // 3. Implicit rejection: tampered ct returns deterministic fallback ss != ssEncap.
        std::vector<uint8_t> badCt = ctBytes;
        badCt[0] ^= 0x5a;
        uint8_t rej1[32]{}, rej2[32]{};
        auto reqRej = makeDerDict({{"o", derUtf8("okd")}, {"ro", derInt(1)}, {"rk", blobRaw}, {"d", octetOf(badCt)}});
        IOExternalMethodArguments aRej1{&bagHandle, 1, nullptr, 0, rej1, sizeof(rej1), nullptr, 0,
                                        reqRej.data(), static_cast<uint32_t>(reqRej.size())};
        IOExternalMethodArguments aRej2{&bagHandle, 1, nullptr, 0, rej2, sizeof(rej2), nullptr, 0,
                                        reqRej.data(), static_cast<uint32_t>(reqRej.size())};
        assert(client->externalMethod(43, &aRej1) == kIOReturnSuccess && aRej1.structureOutputSize == 32);
        assert(client->externalMethod(43, &aRej2) == kIOReturnSuccess && aRej2.structureOutputSize == 32);
        assert(std::memcmp(rej1, rej2, 32) == 0);
        assert(std::memcmp(rej1, ssEncap.data(), 32) != 0);

        // Wrong ct size or tampered pub fails; osgn/ock remain P-256 only.
        std::vector<uint8_t> shortCt(ctBytes.size() - 1, 0);
        auto reqShort = makeDerDict({{"o", derUtf8("okd")}, {"rk", blobRaw}, {"d", octetOf(shortCt)}});
        IOExternalMethodArguments aShort{&bagHandle, 1, nullptr, 0, rej1, sizeof(rej1), nullptr, 0,
                                         reqShort.data(), static_cast<uint32_t>(reqShort.size())};
        assert(client->externalMethod(43, &aShort) == kIOReturnBadArgument);

        std::vector<uint8_t> tamperedBlob = blobRaw;
        auto pubOff = static_cast<size_t>(pubTlv.val - blobRaw.data());
        tamperedBlob[pubOff] ^= 0x01;
        auto reqTamper = makeDerDict({{"o", derUtf8("ovk")}, {"rk", tamperedBlob}});
        IOExternalMethodArguments aTamper{&bagHandle, 1, nullptr, 0, rej1, sizeof(rej1), nullptr, 0,
                                          reqTamper.data(), static_cast<uint32_t>(reqTamper.size())};
        assert(client->externalMethod(43, &aTamper) == kAksError);

        auto reqWrongOsgn = makeDerDict({{"o", derUtf8("osgn")}, {"rk", blobRaw}, {"d", derOctet(ssEncap.data(), 32)}});
        IOExternalMethodArguments aWrongOsgn{&bagHandle, 1, nullptr, 0, rej1, sizeof(rej1), nullptr, 0,
                                             reqWrongOsgn.data(), static_cast<uint32_t>(reqWrongOsgn.size())};
        assert(client->externalMethod(43, &aWrongOsgn) == kAksUnsupported);

        // 4. oskc & orwk preserve large KEM pub and decapsulate cleanly afterwards.
        std::vector<uint8_t> rk2Buf(4096, 0), rk3Buf(4096, 0);
        auto reqOskc = makeDerDict({{"o", derUtf8("oskc")}, {"rk", blobRaw}, {"bc", derInt(8)}});
        IOExternalMethodArguments aOskc{&bagHandle, 1, nullptr, 0, rk2Buf.data(),
                                        static_cast<uint32_t>(rk2Buf.size()), nullptr, 0,
                                        reqOskc.data(), static_cast<uint32_t>(reqOskc.size())};
        assert(client->externalMethod(43, &aOskc) == kIOReturnSuccess);
        std::vector<uint8_t> rk2Raw(rk2Buf.data(), rk2Buf.data() + aOskc.structureOutputSize);

        auto reqOrwk = makeDerDict({{"o", derUtf8("orwk")}, {"rk", rk2Raw}, {"dbh", derInt(-501)}});
        IOExternalMethodArguments aOrwk{&bagHandle, 1, nullptr, 0, rk3Buf.data(),
                                        static_cast<uint32_t>(rk3Buf.size()), nullptr, 0,
                                        reqOrwk.data(), static_cast<uint32_t>(reqOrwk.size())};
        assert(client->externalMethod(43, &aOrwk) == kIOReturnSuccess);
        std::vector<uint8_t> rk3Raw(rk3Buf.data(), rk3Buf.data() + aOrwk.structureOutputSize);

        auto reqOkd3 = makeDerDict({{"o", derUtf8("okd")}, {"ro", derInt(1)}, {"rk", rk3Raw}, {"d", octetOf(ctBytes)}});
        uint8_t ss3[32]{};
        IOExternalMethodArguments aOkd3{&bagHandle, 1, nullptr, 0, ss3, sizeof(ss3), nullptr, 0,
                                        reqOkd3.data(), static_cast<uint32_t>(reqOkd3.size())};
        assert(client->externalMethod(43, &aOkd3) == kIOReturnSuccess && std::memcmp(ss3, ssEncap.data(), 32) == 0);

        // Negative ML-KEM checks: FIPS 203 modulus check (ek coeff >= 3329), bad lengths, tampered ct implicit rejection, tampered rk tag.
        std::vector<uint8_t> badEk = ekBytes;
        badEk[0] = 0xff;
        badEk[1] = static_cast<uint8_t>((badEk[1] & 0xf0u) | 0x0fu);  // coeff0 = 4095 >= 3329
        auto reqBadEk = makeDerDict({{"o", derUtf8("oke")}, {"kt", derInt(tc.kt)}, {"pub", octetOf(badEk)}});
        std::vector<uint8_t> badOut(4096, 0);
        IOExternalMethodArguments aBadEk{&bagHandle, 1, nullptr, 0, badOut.data(), static_cast<uint32_t>(badOut.size()),
                                         nullptr, 0, reqBadEk.data(), static_cast<uint32_t>(reqBadEk.size())};
        assert(client->externalMethod(43, &aBadEk) == kAksError);

        std::vector<uint8_t> shortEk(ekBytes.begin(), ekBytes.end() - 1);
        auto reqShortEk = makeDerDict({{"o", derUtf8("oke")}, {"kt", derInt(tc.kt)}, {"pub", octetOf(shortEk)}});
        IOExternalMethodArguments aShortEk{&bagHandle, 1, nullptr, 0, badOut.data(), static_cast<uint32_t>(badOut.size()),
                                           nullptr, 0, reqShortEk.data(), static_cast<uint32_t>(reqShortEk.size())};
        assert(client->externalMethod(43, &aShortEk) == kIOReturnBadArgument);

        std::vector<uint8_t> tamperedCt = ctBytes;
        tamperedCt[0] ^= 0x01;
        auto reqTamperedCt = makeDerDict({{"o", derUtf8("okd")}, {"ro", derInt(1)}, {"rk", blobRaw}, {"d", octetOf(tamperedCt)}});
        uint8_t ssImplicit[32]{};
        IOExternalMethodArguments aTamperedCt{&bagHandle, 1, nullptr, 0, ssImplicit, sizeof(ssImplicit), nullptr, 0,
                                              reqTamperedCt.data(), static_cast<uint32_t>(reqTamperedCt.size())};
        assert(client->externalMethod(43, &aTamperedCt) == kIOReturnSuccess && std::memcmp(ssImplicit, ssEncap.data(), 32) != 0);

        std::vector<uint8_t> tamperedRk = blobRaw;
        tamperedRk.back() ^= 0x80;
        auto reqTamperedRk = makeDerDict({{"o", derUtf8("okd")}, {"ro", derInt(1)}, {"rk", tamperedRk}, {"d", octetOf(ctBytes)}});
        IOExternalMethodArguments aTamperedRk{&bagHandle, 1, nullptr, 0, ssImplicit, sizeof(ssImplicit), nullptr, 0,
                                              reqTamperedRk.data(), static_cast<uint32_t>(reqTamperedRk.size())};
        assert(client->externalMethod(43, &aTamperedRk) == kAksError);

#ifdef __APPLE__
        // 5. Bidirectional cross-verification with Apple's live libcorecrypto.dylib (exact identityservicesd/ctkd wire contract).
        auto pInfo = reinterpret_cast<CckemInfoFn>(dlsym(ccHandle, tc.ccSym));
        assert(pInfo);
        const void *info = pInfo();
        assert(info);

        // Direction A: SoftAKS oc -> Apple cckem_import_pubkey + cckem_encapsulate -> SoftAKS okd.
        alignas(64) uint8_t ccPubCtx[16384]{};
        assert(pImportPub(info, ekBytes.size(), ekBytes.data(), ccPubCtx) == 0);
        std::vector<uint8_t> appleCt(tc.ctBytes, 0);
        uint8_t appleSsA[32]{};
        assert(pEncap(ccPubCtx, appleCt.size(), appleCt.data(), sizeof(appleSsA), appleSsA, rng) == 0);

        uint8_t aksSsA[32]{};
        auto reqDirA = makeDerDict({{"o", derUtf8("okd")}, {"ro", derInt(1)}, {"rk", blobRaw}, {"d", octetOf(appleCt)}});
        IOExternalMethodArguments aDirA{&bagHandle, 1, nullptr, 0, aksSsA, sizeof(aksSsA), nullptr, 0,
                                        reqDirA.data(), static_cast<uint32_t>(reqDirA.size())};
        assert(client->externalMethod(43, &aDirA) == kIOReturnSuccess && aDirA.structureOutputSize == 32);
        assert(std::memcmp(aksSsA, appleSsA, 32) == 0);

        // Direction B: Apple cckem_generate_key + cckem_export_pubkey -> SoftAKS oke -> Apple cckem_decapsulate.
        alignas(64) uint8_t ccFullCtx[32768]{};
        pFullInit(ccFullCtx, info);
        assert(pGenKey(ccFullCtx, rng) == 0);
        std::vector<uint8_t> appleEk(tc.pubBytes, 0);
        size_t ekOutLen = appleEk.size();
        assert(pExportPub(pPublicCtx(ccFullCtx), &ekOutLen, appleEk.data()) == 0 && ekOutLen == tc.pubBytes);

        auto reqDirB = makeDerDict({{"o", derUtf8("oke")}, {"kt", derInt(tc.kt)}, {"pub", octetOf(appleEk)}});
        std::vector<uint8_t> dirBOut(4096, 0);
        IOExternalMethodArguments aDirB{&bagHandle, 1, nullptr, 0, dirBOut.data(),
                                        static_cast<uint32_t>(dirBOut.size()), nullptr, 0,
                                        reqDirB.data(), static_cast<uint32_t>(reqDirB.size())};
        assert(client->externalMethod(43, &aDirB) == kIOReturnSuccess);
        DerTlv bCtTlv, bSsTlv;
        assert(findDerDictValue(dirBOut.data(), aDirB.structureOutputSize, "d", bCtTlv) && bCtTlv.valLen == tc.ctBytes);
        assert(findDerDictValue(dirBOut.data(), aDirB.structureOutputSize, "ock", bSsTlv) && bSsTlv.valLen == 32);

        uint8_t appleSsB[32]{};
        assert(pDecap(ccFullCtx, bCtTlv.valLen, bCtTlv.val, sizeof(appleSsB), appleSsB) == 0);
        assert(std::memcmp(appleSsB, bSsTlv.val, 32) == 0);
#endif
    }
}

void testCtkdAndSeTokenSoftAksP256()
{
    gUiBootArg = 1;
    gAuthModeBootArg = 1;
    gChosenChipId.data = {1, 2, 3, 4, 5, 6, 7, 8};

    auto *service = new AppleKeyStore;
    assert(service->start(nullptr) && service->boolProps["AksUiReadOnly"] == true);

    MockTask rootKeys{true, {"com.apple.keystore.access-keychain-keys"}};
    MockTask rootPlain{true, {}};
    MockTask userKeys{false, {"com.apple.keystore.access-keychain-keys"}};
    MockTask userPlain{false, {}};

    const uint64_t h0 = 0;
    const uint64_t hDev = static_cast<uint64_t>(static_cast<int64_t>(-3));
    const uint64_t hSess = static_cast<uint64_t>(static_cast<int64_t>(-2));
    const uint64_t h501 = static_cast<uint64_t>(static_cast<int64_t>(-501));
    uint8_t expectedUid501Uuid[16]{};
    assert(userBagUuid(501, expectedUid501Uuid));

    // 1. Admin ctkd without access-keychain-keys MUST be refused (admin=1 keys=0).
    {
        gCurrentUid = 0;
        gMockProcName = "ctkd";
        IOUserClient *out = nullptr;
        assert(service->newUserClient(&rootPlain, &rootPlain, 0, nullptr, &out) == kIOReturnNotReady && !out);
    }

    // 2. Non-admin ctkd without access-keychain-keys falls back to UI RO state (AksOpenedUi, no kCapRefKey).
    {
        const uint64_t seBefore = service->intProps["AksOpenedSeToken"];
        const uint64_t uiBefore = service->intProps["AksOpenedUi"];
        IOUserClient *ctkdRo = openAs(service, userPlain, 501, "ctkd");
        assert(service->intProps["AksOpenedSeToken"] == seBefore);
        assert(service->intProps["AksOpenedUi"] == uiBefore + 1);
        uint8_t buf[160]{};
        IOExternalMethodArguments rk{&h0, 1, nullptr, 0, buf, sizeof(buf), nullptr, 0, "abc", 3};
        assert(ctkdRo->externalMethod(43, &rk) == kAksUnsupported);
        IOExternalMethodArguments ds501{&h501, 1, nullptr, 0, buf, sizeof(buf)};
        assert(ctkdRo->externalMethod(35, &ds501) == kAksNotFound);
        ctkdRo->release();
    }

    // 3. ctkd as root (uid=0, admin=1, keys=1), _ctkd (uid=279, admin=0, keys=1), and user (uid=501, admin=0, keys=1).
    struct CtkdCase { const char *name; MockTask *task; uid_t uid; bool expectUserSession; };
    CtkdCase ctkdCases[] = {
        {"ctkd", &rootKeys, 0, false},
        {"ctkd", &userKeys, 279, false},
        {"ctkd", &userKeys, 501, true},
        {"com.apple.setok", &userPlain, 0, false},
        {"com.apple.setoken", &userKeys, 501, true},
        {"setoken", &userKeys, 279, false},
    };
    uint64_t expectedSeToken = 0;
    for (const CtkdCase &tc : ctkdCases) {
        IOUserClient *c = openAs(service, *tc.task, tc.uid, tc.name);
        ++expectedSeToken;
        assert(service->intProps["AksOpenedSeToken"] == expectedSeToken);
        assert(service->intProps["AksOpenedEco"] == 0);

        uint8_t buf[256]{};
        uint64_t lockOut = 0, sysOut = 99, req501 = 501;

        // System (0, -3), session (-2), and UID (-501 / 501) state queries work without crypto escalation.
        IOExternalMethodArguments gs0{&h0, 1, &sysOut, 1};
        assert(c->externalMethod(14, &gs0) == kIOReturnSuccess && sysOut == 0);
        IOExternalMethodArguments gsDev{&hDev, 1, &sysOut, 1};
        assert(c->externalMethod(14, &gsDev) == kIOReturnSuccess);
        assert(tc.expectUserSession ? (static_cast<int64_t>(sysOut) == -501) : (sysOut == 0));
        IOExternalMethodArguments gsSess{&hSess, 1, &sysOut, 1};
        assert(c->externalMethod(14, &gsSess) == kIOReturnSuccess);
        assert(tc.expectUserSession ? (static_cast<int64_t>(sysOut) == -501) : (sysOut == 0));
        IOExternalMethodArguments gs501{&req501, 1, &sysOut, 1};
        assert(c->externalMethod(14, &gs501) == kIOReturnSuccess && static_cast<int64_t>(sysOut) == -501);

        for (uint64_t h : {h0, hSess, h501}) {
            IOExternalMethodArguments ls{&h, 1, &lockOut, 1};
            assert(c->externalMethod(7, &ls) == kIOReturnSuccess && lockOut == kUnlockedSinceBoot);
            IOExternalMethodArguments ds{&h, 1, nullptr, 0, buf, sizeof(buf)};
            assert(c->externalMethod(35, &ds) == kIOReturnSuccess);
            std::map<std::string, int64_t> dec;
            assert(decodeDerState(buf, ds.structureOutputSize, dec) && dec["sls"] == 0);
            if (h == h0 || (!tc.expectUserSession && h == hSess))
                assert(dec["bh"] == 0);
            else
                assert(dec["bh"] == -501);
        }

        uint8_t uuidOut[16]{};
        IOExternalMethodArguments u0{&h0, 1, nullptr, 0, uuidOut, sizeof(uuidOut)};
        assert(c->externalMethod(23, &u0) == kIOReturnSuccess && hex(uuidOut, 16) == kExpectedUuid);
        IOExternalMethodArguments uSess{&hSess, 1, nullptr, 0, uuidOut, sizeof(uuidOut)};
        assert(c->externalMethod(23, &uSess) == kIOReturnSuccess);
        if (tc.expectUserSession)
            assert(std::memcmp(uuidOut, expectedUid501Uuid, 16) == 0);
        else
            assert(hex(uuidOut, 16) == kExpectedUuid);
        IOExternalMethodArguments u501{&h501, 1, nullptr, 0, uuidOut, sizeof(uuidOut)};
        assert(c->externalMethod(23, &u501) == kIOReturnSuccess &&
               std::memcmp(uuidOut, expectedUid501Uuid, 16) == 0);

        // wrapKey/unwrapKey and UserBagStore selectors stay locked down (kIOReturnNotPermitted).
        uint64_t wrapIn[2] = {h0, 7}, wrapOut = 0;
        IOExternalMethodArguments w{wrapIn, 2, &wrapOut, 1, buf, sizeof(buf), nullptr, 0, "abc", 3};
        assert(c->externalMethod(10, &w) == kIOReturnNotPermitted);
        IOExternalMethodArguments uw{wrapIn, 2, nullptr, 0, buf, sizeof(buf), nullptr, 0, "0123456789", 10};
        assert(c->externalMethod(11, &uw) == kIOReturnNotPermitted);
        for (uint32_t bagSel : {2u, 3u, 4u, 5u, 6u, 12u, 13u}) {
            IOExternalMethodArguments b{&h0, 1, &wrapOut, 1};
            assert(c->externalMethod(bagSel, &b) == kIOReturnNotPermitted);
        }

        // SoftAKS P-256 sel=43 supports both kt=4 (ecP256) and kt=5 (pkaP256), plus Kyber/ML-KEM kt=9/10/13/14.
        verifyCompactP256SignAndEcdhWithOpenSsl(c, h0, kRefKeyTypeEcP256);
        verifyCompactP256SignAndEcdhWithOpenSsl(c, h501, kRefKeyTypePkaP256);
        verifySoftAksKemAllVariants(c, h0);
        verifySoftAksKemAllVariants(c, h501);

        // op=oc allows only P-256 (kt=4/5), KEM (kt=9/10/13/14), and symmetric (kt=1 / omitted); other kt must return kAksUnsupported.
        for (const auto &reqSym : {
                 makeDerDict({{"o", derUtf8("oc")}, {"bc", derInt(4)}}),
                 makeDerDict({{"o", derUtf8("oc")}, {"bc", derInt(4)}, {"kt", derInt(kRefKeyTypeSym)}})
             }) {
            uint8_t symOut[512]{};
            IOExternalMethodArguments aSym{&h501, 1, nullptr, 0, symOut, sizeof(symOut), nullptr, 0,
                                             reqSym.data(), static_cast<uint32_t>(reqSym.size())};
            assert(c->externalMethod(43, &aSym) == kIOReturnSuccess && aSym.structureOutputSize > 0);
            DerTlv symRk, symPub;
            assert(findDerDictValue(symOut, aSym.structureOutputSize, "rk", symRk) && symRk.tag == 0x31);
            assert(!findDerDictValue(symRk.hdr, static_cast<size_t>(symRk.next - symRk.hdr), "pub", symPub));
        }

        for (int64_t badKt : {int64_t(0), int64_t(2), int64_t(3), int64_t(6), int64_t(7), int64_t(8),
                              int64_t(11), int64_t(12), int64_t(15), int64_t(768), int64_t(1024), int64_t(-1)}) {
            auto reqBadKt = makeDerDict({{"o", derUtf8("oc")}, {"bc", derInt(4)}, {"kt", derInt(badKt)}});
            uint8_t badOut[512]{};
            IOExternalMethodArguments aBad{&h501, 1, nullptr, 0, badOut, sizeof(badOut), nullptr, 0,
                                             reqBadKt.data(), static_cast<uint32_t>(reqBadKt.size())};
            assert(c->externalMethod(43, &aBad) == kAksUnsupported);
            for (uint8_t b : badOut)
                assert(b == 0);
        }
        c->release();
    }

    destroyService(service);

    // 4. With piano-aks-ui=0, unentitled ctkd (even non-admin) and unentitled setoken are refused.
    gUiBootArg = 0;
    auto *strictSvc = new AppleKeyStore;
    assert(strictSvc->start(nullptr));
    gCurrentUid = 501;
    gMockProcName = "ctkd";
    IOUserClient *out = nullptr;
    assert(strictSvc->newUserClient(&userPlain, &userPlain, 0, nullptr, &out) == kIOReturnNotReady && !out);
    gMockProcName = "com.apple.setoken";
    assert(strictSvc->newUserClient(&userPlain, &userPlain, 0, nullptr, &out) == kIOReturnNotReady && !out);
    destroyService(strictSvc);
}

void testFileVaultAndDeviceSelectors()
{
    gUiBootArg = 1;
    gAuthModeBootArg = 1;
    const uint64_t uniqueId = 0x47554e5941480001ULL;
    const uint32_t chipId = 0x6050;
    setChosenChipIdData(&uniqueId, sizeof(uniqueId), &chipId, sizeof(chipId));

    auto *service = new AppleKeyStore;
    assert(service->start(nullptr) && service->publications == 1);
    assert(service->boolProps["AksFvHwKeyReady"] == true);

    MockTask fvTask{true, {"com.apple.keystore.filevault", "com.apple.keystore.domain.select"}};
    MockTask fvNoDomain{true, {"com.apple.keystore.filevault"}};
    MockTask devTask{true, {"com.apple.keystore.device"}};
    MockTask cfgTask{true, {"com.apple.keystore.config.set"}};
    MockTask rootKeys{true, {"com.apple.keystore.access-keychain-keys"}};
    MockTask nonRootFv{false, {"com.apple.keystore.filevault"}};
    MockTask plain{false, {}};

    // ADR-002: auth roles stay read-only; non-root opendirectoryd/authd stay refused; entitled root opens succeed.
    {
        IOUserClient *ca = openAs(service, plain, 501, "coreautha");
        IOUserClient *cd = openAs(service, rootKeys, 0, "coreauthd");
        for (IOUserClient *ro : {ca, cd}) {
            uint64_t sc32[4] = {0, 0, 0, 0};
            IOExternalMethodArguments a32{sc32, 4};
            assert(ro->externalMethod(32, &a32) == kIOReturnNotPermitted);
            uint64_t sc74[2] = {0, 0};
            IOExternalMethodArguments a74{sc74, 2};
            assert(ro->externalMethod(74, &a74) == kIOReturnNotPermitted);
            uint64_t sc75[3] = {0, 0, 0};
            IOExternalMethodArguments a75{sc75, 3};
            assert(ro->externalMethod(75, &a75) == kIOReturnNotPermitted);
            uint64_t sidpOp = 0x1a;
            uint8_t sidpBuf[32]{};
            IOExternalMethodArguments s84{&sidpOp, 1, nullptr, 0, sidpBuf, sizeof(sidpBuf)};
            assert(ro->externalMethod(84, &s84) == kIOReturnSuccess && s84.structureOutputSize == 25);
        }
        ca->release();
        cd->release();
    }
    {
        gCurrentUid = 501;
        gMockProcName = "opendirectoryd";
        IOUserClient *out = nullptr;
        assert(service->newUserClient(&nonRootFv, &nonRootFv, 0, nullptr, &out) == kIOReturnNotReady && !out);
        out = nullptr;
        gMockProcName = "authd";
        assert(service->newUserClient(&nonRootFv, &nonRootFv, 0, nullptr, &out) == kIOReturnNotReady && !out);
    }

    IOUserClient *opend = openAs(service, fvTask, 0, "opendirectoryd");
    IOUserClient *fvNoDom = openAs(service, fvNoDomain, 0, "storagekitd");
    IOUserClient *devAuth = openAs(service, devTask, 0, "authd");
    IOUserClient *devSys = openAs(service, devTask, 0, "sysadminctl");
    IOUserClient *cfgClient = openAs(service, cfgTask, 0, "diskmanagementd");
    IOUserClient *opendNew = openAs(service, fvTask, 0, "opendirectoryd");

    // sel 78: FvGetSize == 128 with a DER params octet sequence.
    std::vector<uint8_t> params = {0x01, 0x02};
    auto req78 = fvDer({octetOf(params)});
    uint64_t s78[1] = {2}, out78 = 0;
    IOExternalMethodArguments a78{s78, 1, &out78, 1, nullptr, 0, nullptr, 0, req78.data(), static_cast<uint32_t>(req78.size())};
    assert(opend->externalMethod(78, &a78) == kIOReturnSuccess && out78 == 128);

    // sel 76: new verifier (PBKDF2-HMAC-SHA512, 100000 rounds) -> 128B verifier blob.
    std::vector<uint8_t> pass1 = bytesOf("piano123");
    std::vector<uint8_t> userUuid(16);
    for (size_t i = 0; i < 16; ++i) userUuid[i] = static_cast<uint8_t>(0x10 + i);
    auto req76 = fvDer({octetOf(params), octetOf(pass1), octetOf(userUuid)});
    uint64_t s76[3] = {0, reinterpret_cast<uint64_t>(req76.data()), static_cast<uint64_t>(req76.size())};
    uint8_t out76[512]{};
    IOExternalMethodArguments a76{s76, 3, nullptr, 0, out76, sizeof(out76)};
    assert(opend->externalMethod(76, &a76) == kIOReturnSuccess && a76.structureOutputSize > 0);
    uint8_t verifier[128]{};
    assert(extractFvBlob(out76, a76.structureOutputSize, verifier));
    std::vector<uint8_t> verVec(verifier, verifier + 128);

    // sel 74: bound access token (verifier non-empty).
    std::vector<uint8_t> tokenUuid(16);
    for (size_t i = 0; i < 16; ++i) tokenUuid[i] = static_cast<uint8_t>(0x30 + i);
    auto req74b = fvDer({octetOf(params), octetOf(pass1), octetOf(verVec), octetOf(tokenUuid)});
    uint64_t s74b[2] = {reinterpret_cast<uint64_t>(req74b.data()), static_cast<uint64_t>(req74b.size())};
    uint8_t out74b[512]{};
    IOExternalMethodArguments a74b{s74b, 2, nullptr, 0, out74b, sizeof(out74b)};
    assert(opend->externalMethod(74, &a74b) == kIOReturnSuccess);
    uint8_t token[128]{};
    assert(extractFvBlob(out74b, a74b.structureOutputSize, token));
    std::vector<uint8_t> tokVec(token, token + 128);
    std::vector<uint8_t> emptyVec;

    auto doVerify = [&](IOUserClient *c, const std::vector<uint8_t> &pass, const std::vector<uint8_t> &ver,
                        const std::vector<uint8_t> &tok, const std::vector<uint8_t> &acm, uint64_t opts,
                        std::vector<uint8_t> &out) -> IOReturn {
        auto req = fvDer({octetOf(params), octetOf(pass), octetOf(ver), octetOf(tok), octetOf(acm)});
        uint64_t sc[3] = {reinterpret_cast<uint64_t>(req.data()), static_cast<uint64_t>(req.size()), opts};
        uint8_t buf[128]{};
        IOExternalMethodArguments a{sc, 3, nullptr, 0, buf, sizeof(buf)};
        const IOReturn rc = c->externalMethod(75, &a);
        out.assign(buf, buf + a.structureOutputSize);
        return rc;
    };

    std::vector<uint8_t> verifyOut;
    assert(doVerify(opend, pass1, verVec, tokVec, emptyVec, 0, verifyOut) == kIOReturnSuccess);
    assert(verifyOut.size() == 2 && verifyOut[0] == 0x30 && verifyOut[1] == 0x00);
    std::vector<uint8_t> wrongPass = bytesOf("wrongpass");
    assert(doVerify(opend, wrongPass, verVec, tokVec, emptyVec, 0, verifyOut) == kAksAuthError);
    {
        const auto savedChip = gChosenChipId.data;
        gChosenChipId.data[0] ^= 0x01;
        assert(doVerify(opend, pass1, verVec, tokVec, emptyVec, 0, verifyOut) == kAksAuthError);
        gChosenChipId.data = savedChip;
    }
    std::vector<uint8_t> acmData = {0xaa};
    assert(doVerify(opend, pass1, verVec, tokVec, acmData, 0, verifyOut) == kIOReturnNotPermitted);
    assert(doVerify(opend, pass1, verVec, tokVec, emptyVec, 2, verifyOut) == kIOReturnSuccess);
    assert(doVerify(fvNoDom, pass1, verVec, tokVec, emptyVec, 2, verifyOut) == kIOReturnNotPermitted);

    // sel 77: rewrap with a new password/salt/uuid; new password verifies, old password is rejected.
    std::vector<uint8_t> pass2 = bytesOf("newpass456");
    std::vector<uint8_t> newUuid(16);
    for (size_t i = 0; i < 16; ++i) newUuid[i] = static_cast<uint8_t>(0x50 + i);
    auto req77 = fvDer({octetOf(params), octetOf(pass1), octetOf(verVec), octetOf(newUuid), octetOf(pass2)});
    uint64_t s77[2] = {reinterpret_cast<uint64_t>(req77.data()), static_cast<uint64_t>(req77.size())};
    uint8_t out77[512]{};
    IOExternalMethodArguments a77{s77, 2, nullptr, 0, out77, sizeof(out77)};
    assert(opend->externalMethod(77, &a77) == kIOReturnSuccess);
    uint8_t verifier2[128]{};
    assert(extractFvBlob(out77, a77.structureOutputSize, verifier2));
    std::vector<uint8_t> verVec2(verifier2, verifier2 + 128);
    assert(doVerify(opend, pass2, verVec2, tokVec, emptyVec, 0, verifyOut) == kIOReturnSuccess);
    assert(doVerify(opend, pass1, verVec2, tokVec, emptyVec, 0, verifyOut) == kAksAuthError);

    // sel 84: SIDP op=0x1a still works; op=16/17 -> UnsupportedMode; op=3 binds an unbound token.
    {
        uint64_t sidpOp = 0x1a;
        uint8_t sidpBuf[64]{};
        IOExternalMethodArguments s{&sidpOp, 1, nullptr, 0, sidpBuf, sizeof(sidpBuf)};
        assert(opend->externalMethod(84, &s) == kIOReturnSuccess && s.structureOutputSize == 25);
        assert(sidpBuf[0] == 0x30 && sidpBuf[1] == 0x17 && sidpBuf[2] == 0x04 && sidpBuf[3] == 0x15);
        for (uint32_t op : {16u, 17u}) {
            uint64_t sc[4] = {op, 0, 0, 0};
            IOExternalMethodArguments u{sc, 4};
            assert(opend->externalMethod(84, &u) == kAksUnsupportedMode);
        }
        uint64_t sc7[4] = {7, 0, 0, 0};
        IOExternalMethodArguments u7{sc7, 4};
        assert(opend->externalMethod(84, &u7) == kAksError);
    }
    auto req74u = fvDer({octetOf(params), octetOf(emptyVec), octetOf(emptyVec), octetOf(tokenUuid)});
    uint64_t s74u[2] = {reinterpret_cast<uint64_t>(req74u.data()), static_cast<uint64_t>(req74u.size())};
    uint8_t out74u[512]{};
    IOExternalMethodArguments a74u{s74u, 2, nullptr, 0, out74u, sizeof(out74u)};
    assert(opend->externalMethod(74, &a74u) == kIOReturnSuccess);
    uint8_t unboundTok[128]{};
    assert(extractFvBlob(out74u, a74u.structureOutputSize, unboundTok));
    std::vector<uint8_t> unboundVec(unboundTok, unboundTok + 128);
    auto reqBind = fvDer({octetOf(params), octetOf(pass1), octetOf(verVec), octetOf(unboundVec)});
    uint64_t sBind[4] = {3, 0, reinterpret_cast<uint64_t>(reqBind.data()), static_cast<uint64_t>(reqBind.size())};
    uint8_t outBind[512]{};
    IOExternalMethodArguments aBind{sBind, 4, nullptr, 0, outBind, sizeof(outBind)};
    assert(opendNew->externalMethod(84, &aBind) == kIOReturnSuccess);
    uint8_t boundTok[128]{};
    assert(extractFvBlob(outBind, aBind.structureOutputSize, boundTok));
    std::vector<uint8_t> boundVec(boundTok, boundTok + 128);
    assert(doVerify(opendNew, pass1, verVec, boundVec, emptyVec, 0, verifyOut) == kIOReturnSuccess);

    // sel 85: blob state dictionary.
    {
        auto req85 = fvDer({octetOf(params), octetOf(verVec)});
        uint8_t out85[512]{};
        IOExternalMethodArguments a{nullptr, 0, nullptr, 0, out85, sizeof(out85), nullptr, 0,
                                    req85.data(), static_cast<uint32_t>(req85.size())};
        assert(opend->externalMethod(85, &a) == kIOReturnSuccess && a.structureOutputSize > 0);
        assert(validateDerDict(out85, a.structureOutputSize));
        DerTlv ktTlv, kidTlv, idTlv, fTlv, kvTlv, srTlv;
        int64_t iv = 0;
        assert(findDerDictValue(out85, a.structureOutputSize, "kt", ktTlv) && decodeDerInt64(ktTlv, iv) && iv == 2);
        assert(findDerDictValue(out85, a.structureOutputSize, "kid", kidTlv) && kidTlv.tag == 0x04 && kidTlv.valLen == 16);
        assert(findDerDictValue(out85, a.structureOutputSize, "id", idTlv) && idTlv.tag == 0x04 && idTlv.valLen == 16 &&
               std::memcmp(idTlv.val, userUuid.data(), 16) == 0);
        assert(findDerDictValue(out85, a.structureOutputSize, "f", fTlv) && decodeDerInt64(fTlv, iv) && iv == 0);
        assert(findDerDictValue(out85, a.structureOutputSize, "kv", kvTlv) && decodeDerInt64(kvTlv, iv) && iv == 1);
        assert(findDerDictValue(out85, a.structureOutputSize, "sr", srTlv) && srTlv.tag == 0x04 && srTlv.valLen == 8);
        for (const char *zeroKey : {"sfa", "sfao", "mua", "sb", "sbo", "vgsg"}) {
            DerTlv z;
            assert(findDerDictValue(out85, a.structureOutputSize, zeroKey, z) && decodeDerInt64(z, iv) && iv == 0);
        }
    }

    // sel 30 -> sel 31/15 gp=60 readback.
    {
        auto reqCfg = makeDerDict({{"gp", derInt(60)}});
        uint64_t sCfg[3] = {0, reinterpret_cast<uint64_t>(reqCfg.data()), static_cast<uint64_t>(reqCfg.size())};
        IOExternalMethodArguments aCfg{sCfg, 3};
        assert(devSys->externalMethod(30, &aCfg) == kIOReturnSuccess);
        assert(cfgClient->externalMethod(30, &aCfg) == kIOReturnSuccess);
        uint8_t cfgOut[128]{};
        IOExternalMethodArguments a31{nullptr, 0, nullptr, 0, cfgOut, sizeof(cfgOut)};
        assert(devSys->externalMethod(31, &a31) == kIOReturnSuccess);
        std::map<std::string, int64_t> dec;
        assert(decodeDerState(cfgOut, a31.structureOutputSize, dec) && dec["gp"] == 60);
        IOExternalMethodArguments a15{nullptr, 0, nullptr, 0, cfgOut, sizeof(cfgOut)};
        assert(devSys->externalMethod(15, &a15) == kIOReturnSuccess);
        assert(decodeDerState(cfgOut, a15.structureOutputSize, dec) && dec["gp"] == 60);
        IOExternalMethodArguments a15op{nullptr, 0, nullptr, 0, cfgOut, sizeof(cfgOut)};
        assert(opend->externalMethod(15, &a15op) == kIOReturnNotPermitted);
    }

    // sel 8/9/32 device selectors and ACM rejection.
    {
        uint64_t sc9bad[4] = {0, 0, 0, 1};
        IOExternalMethodArguments a9bad{sc9bad, 4};
        assert(devAuth->externalMethod(9, &a9bad) == kIOReturnNotPermitted);
        uint64_t sc9ok[3] = {0, 0, 0};
        IOExternalMethodArguments a9ok{sc9ok, 3};
        assert(devAuth->externalMethod(9, &a9ok) == kIOReturnSuccess);
        uint64_t sc9ok4[4] = {0, 0, 0, 0};
        IOExternalMethodArguments a9ok4{sc9ok4, 4};
        assert(devAuth->externalMethod(9, &a9ok4) == kIOReturnSuccess);
        uint64_t sc8[1] = {0};
        IOExternalMethodArguments a8{sc8, 1};
        assert(devAuth->externalMethod(8, &a8) == kIOReturnSuccess);
        IOExternalMethodArguments a32{sc8, 1};
        assert(devAuth->externalMethod(32, &a32) == kIOReturnSuccess);
        IOExternalMethodArguments a8op{sc8, 1};
        assert(opend->externalMethod(8, &a8op) == kIOReturnNotPermitted);
        uint64_t badBag = 1;
        IOExternalMethodArguments a8bad{&badBag, 1};
        assert(devAuth->externalMethod(8, &a8bad) == kIOReturnBadArgument);
        uint64_t sc9long[3] = {0, 0, 1025};
        IOExternalMethodArguments a9long{sc9long, 3};
        assert(devAuth->externalMethod(9, &a9long) == kIOReturnBadArgument);
    }

    // Missing chip-id => FV selectors return NotReady (no unbound fallback).
    {
        const auto savedChipId = gChosenChipIdValue.data;
        gChosenChipIdValue.data.assign(4, 0);
        uint64_t s78z[1] = {2}, outZ = 0;
        IOExternalMethodArguments a78z{s78z, 1, &outZ, 1, nullptr, 0, nullptr, 0, req78.data(), static_cast<uint32_t>(req78.size())};
        assert(opend->externalMethod(78, &a78z) == kIOReturnNotReady);
        gChosenChipIdValue.data = savedChipId;
    }

    for (IOUserClient *c : {opend, fvNoDom, devAuth, devSys, cfgClient, opendNew}) c->release();
    destroyService(service);
}
// fix14: the root sysadminctl admission gate. It sits in the isAdmin branch right above the caps == 0 refusal, so the
// three gates are tested together: the real sysadminctl (euid 0, exact p_comm, private admin entitlement) opens with the
// read-only state plus configuration writes and nothing else, while a forged p_comm, a non-root euid and any other name
// all keep the old kIOReturnNotReady refusal.
void testSysadminctlAdminGate()
{
    gUiBootArg = 1;
    gAuthModeBootArg = 1;
    const uint64_t uniqueId = 0x47554e5941480001ULL;
    const uint32_t chipId = 0x6050;
    setChosenChipIdData(&uniqueId, sizeof(uniqueId), &chipId, sizeof(chipId));

    auto *service = new AppleKeyStore;
    assert(service->start(nullptr) && service->publications == 1);

    MockTask sysRoot{true, {"com.apple.private.admin.writeconfig"}};
    MockTask sysRootNoEnt{true, {}};
    MockTask sysRootOtherKeys{true, {"com.apple.private.admin.writeconfig", "com.apple.keystore.access-keychain-keys"}};

    // 1. The real sysadminctl opens, and only gets state + config: a device-key selector stays refused.
    IOUserClient *sys = openAs(service, sysRoot, 0, "sysadminctl");
    {
        const auto reqCfg = makeDerDict({{"gp", derInt(60)}});
        uint64_t sCfg[3] = {0, reinterpret_cast<uint64_t>(reqCfg.data()), static_cast<uint64_t>(reqCfg.size())};
        IOExternalMethodArguments aCfg{sCfg, 3};
        assert(sys->externalMethod(30, &aCfg) == kIOReturnSuccess);
        uint64_t sc9[3] = {0, 0, 0};
        IOExternalMethodArguments a9{sc9, 3};
        assert(sys->externalMethod(9, &a9) == kIOReturnNotPermitted);
    }

    // 2. A forged p_comm: the same name as root without the private entitlement stays refused.
    gCurrentUid = 0;
    gMockProcName = "sysadminctl";
    {
        IOUserClient *out = nullptr;
        assert(service->newUserClient(&sysRootNoEnt, &sysRootNoEnt, 0, nullptr, &out) == kIOReturnNotReady && !out);
    }
    // 3. The uid gate: the same name and entitlement from a non-root euid stays refused.
    gCurrentUid = 501;
    gMockProcName = "sysadminctl";
    {
        IOUserClient *out = nullptr;
        assert(service->newUserClient(&sysRoot, &sysRoot, 0, nullptr, &out) == kIOReturnNotReady && !out);
    }
    // 4. The name gate: root with the entitlement under any other p_comm stays refused.
    gCurrentUid = 0;
    gMockProcName = "sysadminct2";
    {
        IOUserClient *out = nullptr;
        assert(service->newUserClient(&sysRoot, &sysRoot, 0, nullptr, &out) == kIOReturnNotReady && !out);
    }
    // 5. The gate adds no key access: even an entitled root sysadminctl keeps the config-only caps.
    gCurrentUid = 0;
    gMockProcName = "sysadminctl";
    {
        IOUserClient *keys = nullptr;
        assert(service->newUserClient(&sysRootOtherKeys, &sysRootOtherKeys, 0, nullptr, &keys) == kIOReturnSuccess && keys);
        uint64_t sc9[3] = {0, 0, 0};
        IOExternalMethodArguments a9{sc9, 3};
        assert(keys->externalMethod(9, &a9) == kIOReturnNotPermitted);
        keys->release();
    }

    sys->release();
    destroyService(service);
}

void testKeystoreInfoReadOnlyGate()
{
    gUiBootArg = 0;  // Must work even with piano-aks-ui=0 (dasd/coreduetd start regardless of UI mode)
    gAuthModeBootArg = 1;
    gChosenChipId.data = {1, 2, 3, 4, 5, 6, 7, 8};

    auto *service = new AppleKeyStore;
    assert(service->start(nullptr));

    const uint64_t h0 = 0;
    const uint64_t hSess = static_cast<uint64_t>(static_cast<int64_t>(-2));
    const uint64_t h501 = static_cast<uint64_t>(static_cast<int64_t>(-501));
    const uint64_t h502 = static_cast<uint64_t>(static_cast<int64_t>(-502));
    MockTask rootInfo{true, {"com.apple.keystore.info"}};
    MockTask userInfo{false, {"com.apple.keystore.info"}};
    MockTask rootAksd{true, {"com.apple.keystore.domain.select", "com.apple.keystore.config.set.user_uuid"}};

    // Unlock UID 501 in UserBagStore; leave UID 502 absent/default.
    IOUserClient *aksd = openAs(service, rootAksd, 0, "applekeystored");
    {
        uint64_t bagH = 0;
        IOExternalMethodArguments cr{nullptr, 0, &bagH, 1};
        assert(aksd->externalMethod(2, &cr) == kIOReturnSuccess);
        uint64_t ss[4] = {bagH, 501, 0, 0};
        IOExternalMethodArguments a5{ss, 4};
        assert(aksd->externalMethod(5, &a5) == kIOReturnSuccess);
        uint64_t unl[3] = {h501, 0, 0};
        IOExternalMethodArguments a12{unl, 3};
        assert(aksd->externalMethod(12, &a12) == kIOReturnSuccess);
    }

    // 1. Root dasd with com.apple.keystore.info reads system bag and UID 501 as unlocked (ClassC ready).
    {
        IOUserClient *c = openAs(service, rootInfo, 0, "dasd");
        uint64_t lockOut = 0, sysOut = 99, req501 = 501;
        uint8_t buf[256]{};
        std::map<std::string, int64_t> dec;

        IOExternalMethodArguments gs501{&req501, 1, &sysOut, 1};
        assert(c->externalMethod(14, &gs501) == kIOReturnSuccess && static_cast<int64_t>(sysOut) == -501);

        for (uint64_t h : {h0, hSess, h501}) {
            IOExternalMethodArguments ls{&h, 1, &lockOut, 1};
            assert(c->externalMethod(7, &ls) == kIOReturnSuccess && lockOut == 4);
            for (uint32_t sel : {17u, 35u}) {
                IOExternalMethodArguments ds{&h, 1, nullptr, 0, buf, sizeof(buf)};
                assert(c->externalMethod(sel, &ds) == kIOReturnSuccess);
                assert(decodeDerState(buf, ds.structureOutputSize, dec) && dec["sls"] == 0);
                if (h == h501) assert(dec["bh"] == -501);
                else assert(dec["bh"] == 0);
            }
        }

        // Write, bag, device, config, key, and FV selectors stay rejected.
        uint64_t outTmp = 0;
        for (uint32_t denied : {2u, 3u, 4u, 5u, 6u, 8u, 9u, 10u, 11u, 12u, 13u, 15u, 30u, 32u, 43u, 74u, 75u, 76u, 77u, 78u, 85u}) {
            IOExternalMethodArguments d{&h0, 1, &outTmp, 1};
            const IOReturn rc = c->externalMethod(denied, &d);
            assert(rc == kIOReturnNotPermitted || rc == kAksUnsupported);
        }
        c->release();
    }

    // 2. Root coreduetd / contextstored run as uid=0 WITHOUT com.apple.keystore.* entitlements and WITH
    //    com.apple.rootless.storage.coreduet_knowledge_store; triple-gated read-only state opens as AksOpenedEco.
    MockTask rootCoreduet{true, {"com.apple.rootless.storage.coreduet_knowledge_store"}};
    MockTask rootPlain{true, {}};
    for (const char *duetDaemon : {"coreduetd", "contextstored"}) {
        const uint64_t ecoBefore = service->intProps["AksOpenedEco"];
        IOUserClient *c = openAs(service, rootCoreduet, 0, duetDaemon);
        assert(service->intProps["AksOpenedEco"] == ecoBefore + 1);
        uint64_t lockOut = 0, sysOut = 99, req501 = 501;
        uint8_t buf[256]{};
        std::map<std::string, int64_t> dec;

        IOExternalMethodArguments gs501{&req501, 1, &sysOut, 1};
        assert(c->externalMethod(14, &gs501) == kIOReturnSuccess && static_cast<int64_t>(sysOut) == -501);

        for (uint64_t h : {h0, hSess, h501}) {
            IOExternalMethodArguments ls{&h, 1, &lockOut, 1};
            assert(c->externalMethod(7, &ls) == kIOReturnSuccess && lockOut == 4);
            IOExternalMethodArguments ds{&h, 1, nullptr, 0, buf, sizeof(buf)};
            assert(c->externalMethod(35, &ds) == kIOReturnSuccess);
            assert(decodeDerState(buf, ds.structureOutputSize, dec) && dec["sls"] == 0);
        }

        uint64_t outTmp = 0;
        for (uint32_t denied : {2u, 8u, 9u, 10u, 11u, 30u, 43u}) {
            IOExternalMethodArguments d{&h0, 1, &outTmp, 1};
            const IOReturn rc = c->externalMethod(denied, &d);
            assert(rc == kIOReturnNotPermitted || rc == kAksUnsupported);
        }
        c->release();

        // Missing entitlement as root coreduetd/contextstored must still be refused.
        IOUserClient *refused = nullptr;
        gCurrentUid = 0;
        gMockProcName = duetDaemon;
        assert(service->newUserClient(&rootPlain, &rootPlain, 0, nullptr, &refused) == kIOReturnNotReady && !refused);
    }
    {
        // Other root processes carrying coreduet_knowledge_store and non-root UID 501 coreduetd stay refused unless info-entitled.
        IOUserClient *refused = nullptr;
        gCurrentUid = 0;
        gMockProcName = "otherdaemon";
        assert(service->newUserClient(&rootCoreduet, &rootCoreduet, 0, nullptr, &refused) == kIOReturnNotReady && !refused);
        MockTask userCoreduet{false, {"com.apple.rootless.storage.coreduet_knowledge_store"}};
        gCurrentUid = 501;
        gMockProcName = "coreduetd";
        assert(service->newUserClient(&userCoreduet, &userCoreduet, 0, nullptr, &refused) == kIOReturnNotReady && !refused);
    }

    // 3. Non-root client (UID 501) with com.apple.keystore.info reads system bag & own UID -501, blocked from -502 and writes.
    {
        IOUserClient *c = openAs(service, userInfo, 501, "photolibraryd");
        uint64_t lockOut = 0, sysOut = 99, req501 = 501, req502 = 502;
        uint8_t buf[256]{};
        std::map<std::string, int64_t> dec;

        IOExternalMethodArguments gs501{&req501, 1, &sysOut, 1};
        assert(c->externalMethod(14, &gs501) == kIOReturnSuccess && static_cast<int64_t>(sysOut) == -501);
        IOExternalMethodArguments gs502{&req502, 1, &sysOut, 1};
        assert(c->externalMethod(14, &gs502) == kAksNotFound);

        for (uint64_t h : {h0, hSess, h501}) {
            IOExternalMethodArguments ls{&h, 1, &lockOut, 1};
            assert(c->externalMethod(7, &ls) == kIOReturnSuccess && lockOut == 4);
            IOExternalMethodArguments ds{&h, 1, nullptr, 0, buf, sizeof(buf)};
            assert(c->externalMethod(35, &ds) == kIOReturnSuccess);
            assert(decodeDerState(buf, ds.structureOutputSize, dec) && dec["sls"] == 0);
        }

        IOExternalMethodArguments ls502{&h502, 1, &lockOut, 1};
        assert(c->externalMethod(7, &ls502) == kAksNotFound);
        IOExternalMethodArguments ds502{&h502, 1, nullptr, 0, buf, sizeof(buf)};
        assert(c->externalMethod(35, &ds502) == kAksNotFound);

        uint64_t outTmp = 0;
        for (uint32_t denied : {2u, 8u, 9u, 10u, 11u, 30u, 43u}) {
            IOExternalMethodArguments d{&h0, 1, &outTmp, 1};
            const IOReturn rc = c->externalMethod(denied, &d);
            assert(rc == kIOReturnNotPermitted || rc == kAksUnsupported);
        }
        c->release();
    }

    // 4. ADR-002 auth/keybag daemons stay refused even if given com.apple.keystore.info or coreduet_knowledge_store.
    for (const char *authProc : {"opendirectoryd", "authd", "coreauthd", "coreautha", "SecurityAgent", "AuthorizationHos", "loginwindow", "keybagd"}) {
        for (uid_t u : {0u, 501u}) {
            MockTask authTask{u == 0, {"com.apple.keystore.info", "com.apple.rootless.storage.coreduet_knowledge_store"}};
            gCurrentUid = u;
            gMockProcName = authProc;
            IOUserClient *out = nullptr;
            assert(service->newUserClient(&authTask, &authTask, 0, nullptr, &out) == kIOReturnNotReady && !out);
        }
    }

    aksd->release();
    destroyService(service);
}
}  // namespace


int main()
{
    testClosedWhitelistAndUserBagStore();
    testPianoUiAuthAndRefKey();
    testEcosystemAllowlistHomeKitAndSidp();
    testCtkdAndSeTokenSoftAksP256();
    testFileVaultAndDeviceSelectors();
    testSysadminctlAdminGate();
    testKeystoreInfoReadOnlyGate();
    std::printf("KeyStoreStandIn host unit tests PASSED (whitelist, UserBagStore, multi-UID/reboot/concurrency, piano-aks-ui/auth, RefKey AEAD, HomeKit/SIDP/AksOpenedEco, ctkd/setoken SoftAKS P-256 kt=4/5 and Kyber/ML-KEM kt=9/10/13/14, op=oc kt whitelist, FileVault PFV1/PFT1 verifier/token bind/verify/rewrap/state, device config gp, lock/unlock/device selectors, sysadminctl root state+config gate, root coreduetd/contextstored eco gate, com.apple.keystore.info read-only ClassC state gate)\n");
    return 0;
}

