// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host tests for QcomTeeMsg, PianoRpmb, PianoDevAuthSession, and PianoErofsSuper.
// Build: cc -std=c11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -I.. -c ../QcomTeeMsg.c -o "${devauth_objs:=$(mktemp -d "${TMPDIR:-/tmp}/devauth.XXXXXXXX")}/QcomTeeMsg.o" && trap 'rm -rf "$devauth_objs"' EXIT && cc -std=c11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -I.. -c ../PianoRpmb.c -o "$devauth_objs/PianoRpmb.o" && cc -std=c11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -I.. -c ../PianoQteeFs.c -o "$devauth_objs/PianoQteeFs.o" && cc -std=c11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -I.. -c ../PianoDevAuthSession.c -o "$devauth_objs/PianoDevAuthSession.o" && cc -std=c11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -c ../../PianoPower/QcomMdt.c -o "$devauth_objs/QcomMdt.o" && c++ -std=c++20 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -I.. -I../../PianoPower devauth_host.cpp "$devauth_objs"/*.o -o /tmp/devauth_host && /tmp/devauth_host
#include "QcomTeeMsg.h"
#include "PianoRpmb.h"
#include "PianoQteeFs.h"
#include "PianoDevAuthSession.h"
#include "PianoErofsSuper.h"
#include "QcomMdt.h"
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

static int gFailures;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++gFailures; } } while (0)

static void wr16(uint8_t *p, uint16_t v) { p[0] = uint8_t(v); p[1] = uint8_t(v >> 8); }
static void wr32(uint8_t *p, uint32_t v) { std::memcpy(p, &v, 4); }
static void wr64(uint8_t *p, uint64_t v) { std::memcpy(p, &v, 8); }
static uint32_t rd32(const uint8_t *p) { uint32_t v; std::memcpy(&v, p, 4); return v; }

// ---- 1 & 2 & 3: QcomTeeMsg + PianoRpmb + PianoDevAuthSession ----------------------------------------------------
struct MockTee {
  uint8_t in[256 * 1024]{};
  uint8_t out[16 * 1024]{};
  uint8_t rpmb[24 * 1024]{};
  uint8_t fsBuf[PIANO_FS_BUF_LEN]{};
  uint64_t rpmbPa = 0x90000000ULL;
  uint64_t fsPa = 0x91000000ULL;
  uint32_t rpmbSectors = 4096;
  uint32_t rpmbRelWr = 2;   // small rel_wr so multi-batch READ overlap cache triggers
  std::vector<uint8_t> rpmbMedia = std::vector<uint8_t>(32 * 512, 0x3cu);
  std::vector<uint8_t> lastSpo;
  bool forceTokenDeny = false;
  bool forceFsUnavail = false;
  bool forceZeroToken = false;
  bool forceBlackUidFound = false;
  bool forceKeyCheckFail = false;
  bool forceOnlineVerifyFail = false;
  bool simulateOnlineFsRoundtrip = false;
  int loadResult = 0;
  int busy0x2000Count = 0;
  int busyFsCount = 0;
  int32_t probeResult = 0;
  int invokeStep = 0;
  uint32_t expectedMapObj = PIANO_DEVAUTH_RPMB_MAP;
  uint32_t expectedFsMapObj = PIANO_DEVAUTH_FS_MAP;
  uint32_t lastMappedObj = 0;
  uint32_t lastOnlineCmd = 0;
  int32_t activeFsFd = -1;
  uint8_t savedUid[16]{};
  uint8_t savedChal[16]{};
  uint8_t savedHostChal[16]{};
  uint8_t savedKbdToken[16]{};
  std::vector<uint8_t> expectedOnlineKey;
};

static int mockInfo(void *ctx, uint32_t *sectors512, uint32_t *relWr) {
  auto *t = static_cast<MockTee *>(ctx);
  *sectors512 = t->rpmbSectors;
  *relWr = t->rpmbRelWr;
  return 0;
}

static int mockTransfer(void *ctx, int toDevice, void *buf, uint32_t frames) {
  auto *t = static_cast<MockTee *>(ctx);
  auto *b = static_cast<uint8_t *>(buf);
  if (toDevice) {
    t->lastSpo.assign(b, b + frames * 512u);
    return 0;
  }
  for (uint32_t i = 0; i < frames; ++i) {
    std::memset(b + i * 512u, 0, 512);
    if (!t->lastSpo.empty() && t->lastSpo.size() == 512 && t->lastSpo[511] == 0x05) {
      // READ_RESULT_REG response
      b[510] = 0x00; b[511] = 0x00;
    } else {
      std::memcpy(b + i * 512u, t->rpmbMedia.data() + ((i * 512u) % t->rpmbMedia.size()), 512);
    }
  }
  return 0;
}

static void buildCb(uint8_t *out, uint32_t outSize, uint32_t cxt, uint32_t op, uint32_t counts,
                    const uint32_t words[][2], unsigned n, uint32_t asyncReleaseId = 0) {
  std::memset(out, 0, outSize);
  wr32(out + 0, 0);
  wr32(out + 4, cxt);
  wr32(out + 8, op);
  wr32(out + 12, counts);
  uint32_t maxPayloadEnd = 16u + 8u * n;
  for (unsigned i = 0; i < n; ++i) {
    wr32(out + 16u + 8u * i, words[i][0]);
    wr32(out + 16u + 8u * i + 4, words[i][1]);
    uint8_t type = 0;
    unsigned t = 0, rem = i;
    while (t < 3 && rem >= ((counts >> (4 * t)) & 0xf)) rem -= ((counts >> (4 * t++)) & 0xf);
    type = uint8_t(t);
    if (type == QteeIB || type == QteeOB) {
      uint32_t end = (words[i][0] + words[i][1] + 7u) & ~7u;
      if (end > maxPayloadEnd) maxPayloadEnd = end;
    }
  }
  if (asyncReleaseId) {
    wr32(out + maxPayloadEnd, 1u << 16);
    wr32(out + maxPayloadEnd + 4, QTEE_OP_RELEASE);
    wr32(out + maxPayloadEnd + 8, 1);
    wr32(out + maxPayloadEnd + 12, asyncReleaseId);
  }
}

static piano_devauth *gActiveDevauth = nullptr;
static MockTee *gActiveTee = nullptr;

static int mockSmc(void *, int cbRsp, uint64_t *type, int64_t *result) {
  MockTee *t = gActiveTee;
  uint32_t cxt = rd32(t->in + 0);
  uint32_t op = rd32(t->in + 4);
  if (!cbRsp) {
    t->invokeStep = 0;
  }
  // 1) ROOT.openWithCred (1, 5)
  if (cxt == QTEE_OBJ_ROOT && op == 5) {
    wr32(t->in + 12 + 8, 0x101u);  // OO client_env
    *type = 0; *result = 0;
    return 0;
  }
  // 2) client_env.openService (0x101, 0)
  if (cxt == 0x101u && op == 0) {
    uint32_t off = rd32(t->in + 12);
    uint32_t svc = rd32(t->in + off);
    wr32(t->in + 12 + 8, svc == 87u ? 0x102u : 0x103u);
    *type = 0; *result = 0;
    return 0;
  }
  // 3) registerListener (0x102, 0) -> triggers Primordial.MAP_REGION + Primordial.YIELD + ListenerRequest(CMD_INIT)
  if (cxt == 0x102u && op == 0) {
    uint32_t lid = rd32(t->in + rd32(t->in + 12));
    uint32_t memObj = (lid == PIANO_DEVAUTH_PROBE_LISTENER) ? PIANO_DEVAUTH_PROBE_MEM
                    : (lid == PIANO_FS_LISTENER)           ? PIANO_DEVAUTH_FS_MEM
                                                           : PIANO_DEVAUTH_RPMB_MEM;
    if (t->invokeStep == 0) {
      ++t->invokeStep;
      uint32_t words[3][2] = {{64, 20}, {memObj, 0}, {0, 0}};
      buildCb(t->out, sizeof(t->out), PIANO_DEVAUTH_PRIMORDIAL, 0, (1u << 4) | (1u << 8) | (1u << 12), words, 3);
      *type = QTEE_RESULT_CALLBACK; *result = 0;
      return 0;
    }
    if (t->invokeStep == 1) {
      CHECK(rd32(t->out) == 0);
      uint32_t mapObj = rd32(t->out + 16 + 16);
      if (lid == PIANO_FS_LISTENER) {
        CHECK(mapObj == t->expectedFsMapObj);
        ++t->expectedFsMapObj;
      } else {
        CHECK(mapObj == t->expectedMapObj);
        ++t->expectedMapObj;
      }
      t->lastMappedObj = mapObj;
      // Check mapped info
      uint64_t pa = 0, sz = 0;
      std::memcpy(&pa, t->out + 64, 8);
      std::memcpy(&sz, t->out + 72, 8);
      if (lid == PIANO_FS_LISTENER) {
        CHECK(pa == t->fsPa && sz == sizeof(t->fsBuf));
        if (t->busyFsCount > 0) {
          --t->busyFsCount;
          *type = 0; *result = QTEE_ERR_BUSY;
          return 0;
        }
        *type = 0; *result = 0;
        return 0;
      }
      CHECK(pa == t->rpmbPa && sz == sizeof(t->rpmb));
      if (lid == PIANO_DEVAUTH_PROBE_LISTENER) {
        *type = 0; *result = t->probeResult;
        return 0;
      }
      if (t->busy0x2000Count > 0) {
        --t->busy0x2000Count;
        *type = 0; *result = QTEE_ERR_BUSY;
        return 0;
      }
      ++t->invokeStep;
      uint32_t words[1][2] = {};
      buildCb(t->out, sizeof(t->out), PIANO_DEVAUTH_PRIMORDIAL, 1, 0, words, 0, memObj);
      *type = QTEE_RESULT_CALLBACK; *result = 0;
      return 0;
    }
    if (t->invokeStep == 2) {
      CHECK(rd32(t->out) == 0);
      ++t->invokeStep;
      // Write CMD_INIT into rpmb shared buf
      std::memset(t->rpmb, 0, 64);
      wr32(t->rpmb + 0, 0x101u);
      wr32(t->rpmb + 4, 2u);
      uint32_t words[6][2] = {{128, 16}, {144, 4}, {0, 0}, {0, 0}, {0, 0}, {0, 0}};
      buildCb(t->out, sizeof(t->out), PIANO_DEVAUTH_RPMB_CBO, 0, (2u << 4) | (4u << 12), words, 6);
      *type = QTEE_RESULT_CALLBACK; *result = 0;
      return 0;
    }
    CHECK(rd32(t->out) == 0);
    CHECK(rd32(t->rpmb + 0) == 0x101u && rd32(t->rpmb + 8) == 0 && rd32(t->rpmb + 12) == 4096 && rd32(t->rpmb + 20) == 9);
    *type = 0; *result = 0;
    return 0;
  }
  // 4) appLoader.loadFromBuffer (0x103, 1) -> returns app 0x104
  if (cxt == 0x103u && op == 1) {
    if (t->loadResult != 0) {
      wr32(t->in + 12 + 24, QTEE_OBJ_NULL);
      *type = 0; *result = t->loadResult;
      return 0;
    }
    wr32(t->in + 12 + 24, 0x104u);
    *type = 0; *result = 0;
    return 0;
  }
  // 5) app.sendRequest (0x104, 0) -> handles Online V2 (0x2000..0x2010), 0x2003, and Offline (0x2020)
  if (cxt == 0x104u && op == 0) {
    uint32_t reqOff = rd32(t->in + 12), reqLen = rd32(t->in + 12 + 4);
    uint32_t rspInOff = rd32(t->in + 12 + 8), rspInLen = rd32(t->in + 12 + 12);
    CHECK(reqLen == 4160u && rspInLen == 4160u && rd32(t->in + rspInOff + 4) == 4096u);
    const uint8_t *req = t->in + reqOff;
    uint32_t cmd = rd32(req + 4);
    t->lastOnlineCmd = cmd;
    uint32_t rspOff = rd32(t->in + 12 + 8 * 5);
    uint8_t *rsp = t->in + rspOff;
    static const char lhex[] = "0123456789abcdef";

    if (cmd == PIANO_DEVAUTH_CMD_KEY_VERSION) {
      wr32(t->in + 12 + 8 * 5 + 4, 128u);
      std::memset(rsp, 0, 128);
      wr32(rsp + 0, 0u);
      wr32(rsp + 4, 8u);
      std::memcpy(rsp + 8, "00000002", 8);
      *type = 0; *result = 0;
      return 0;
    }

    if (cmd == PIANO_DEVAUTH_CMD_BLACK_UID_CHECK) {
      for (unsigned i = 0; i < 16; ++i) {
        CHECK(req[12 + 2 * i] == uint8_t(lhex[t->savedUid[i] >> 4]));
        CHECK(req[13 + 2 * i] == uint8_t(lhex[t->savedUid[i] & 0xf]));
      }
      CHECK(std::memcmp(req + 44, "40000002", 8) == 0);
      if (t->simulateOnlineFsRoundtrip) {
        uint32_t words[6][2] = {{128, 16}, {144, 4}, {0, 0}, {0, 0}, {0, 0}, {0, 0}};
        if (t->invokeStep == 0) {
          ++t->invokeStep;
          std::memset(t->fsBuf, 0, sizeof(t->fsBuf));
          wr32(t->fsBuf + 0, PianoFsOpen);
          std::memcpy(t->fsBuf + 4, "/mnt/vendor/persist/data/devauth/" PIANO_FS_ONLINE_V2_FILE,
                      sizeof("/mnt/vendor/persist/data/devauth/" PIANO_FS_ONLINE_V2_FILE));
          wr32(t->fsBuf + 4 + PIANO_FS_MAX_NAME, 0x40u);  // O_CREAT | O_RDONLY
          buildCb(t->out, sizeof(t->out), PIANO_DEVAUTH_FS_CBO, 0, (2u << 4) | (4u << 12), words, 6);
          *type = QTEE_RESULT_CALLBACK; *result = 0;
          return 0;
        }
        if (t->invokeStep == 1) {
          CHECK(rd32(t->out) == 0);
          t->activeFsFd = int32_t(rd32(t->fsBuf + 4));
          CHECK(t->activeFsFd >= 3);
          ++t->invokeStep;
          std::memset(t->fsBuf, 0, sizeof(t->fsBuf));
          wr32(t->fsBuf + 0, PianoFsFstat);
          wr32(t->fsBuf + 4, uint32_t(t->activeFsFd));
          buildCb(t->out, sizeof(t->out), PIANO_DEVAUTH_FS_CBO, 0, (2u << 4) | (4u << 12), words, 6);
          *type = QTEE_RESULT_CALLBACK; *result = 0;
          return 0;
        }
        if (t->invokeStep == 2) {
          CHECK(rd32(t->out) == 0);
          CHECK(int32_t(rd32(t->fsBuf + 4 + 96)) == 0);
          uint64_t fsz = 0;
          std::memcpy(&fsz, t->fsBuf + 4 + 44, 8);
          CHECK(fsz == t->expectedOnlineKey.size());
          ++t->invokeStep;
          std::memset(t->fsBuf, 0, sizeof(t->fsBuf));
          wr32(t->fsBuf + 0, PianoFsRead);
          wr32(t->fsBuf + 4, uint32_t(t->activeFsFd));
          wr32(t->fsBuf + 8, uint32_t(t->expectedOnlineKey.size()));
          buildCb(t->out, sizeof(t->out), PIANO_DEVAUTH_FS_CBO, 0, (2u << 4) | (4u << 12), words, 6);
          *type = QTEE_RESULT_CALLBACK; *result = 0;
          return 0;
        }
        if (t->invokeStep == 3) {
          CHECK(rd32(t->out) == 0);
          CHECK(int32_t(rd32(t->fsBuf + 4 + PIANO_FS_MAX_DATA)) == int32_t(t->expectedOnlineKey.size()));
          CHECK(std::memcmp(t->fsBuf + 4, t->expectedOnlineKey.data(), t->expectedOnlineKey.size()) == 0);
          ++t->invokeStep;
          std::memset(t->fsBuf, 0, sizeof(t->fsBuf));
          wr32(t->fsBuf + 0, PianoFsClose);
          wr32(t->fsBuf + 4, uint32_t(t->activeFsFd));
          buildCb(t->out, sizeof(t->out), PIANO_DEVAUTH_FS_CBO, 0, (2u << 4) | (4u << 12), words, 6);
          *type = QTEE_RESULT_CALLBACK; *result = 0;
          return 0;
        }
        CHECK(rd32(t->out) == 0);
        CHECK(int32_t(rd32(t->fsBuf + 4)) == 0);
      }
      wr32(t->in + 12 + 8 * 5 + 4, 128u);
      std::memset(rsp, 0, 128);
      wr32(rsp, t->forceBlackUidFound ? 0u : PIANO_DEVAUTH_ERR_EMPTY);
      *type = 0; *result = 0;
      return 0;
    }

    if (cmd == PIANO_DEVAUTH_CMD_ONLINE_KEY_CHECK) {
      CHECK(std::memcmp(req + 44, "40000002", 8) == 0);
      wr32(t->in + 12 + 8 * 5 + 4, 128u);
      std::memset(rsp, 0, 128);
      wr32(rsp, t->forceKeyCheckFail ? 0xaa000001u : 0u);
      *type = 0; *result = 0;
      return 0;
    }

    if (cmd == PIANO_DEVAUTH_CMD_CHALLENGE_GET) {
      CHECK(rd32(req + 12) == 16u);
      wr32(t->in + 12 + 8 * 5 + 4, 128u);
      std::memset(rsp, 0, 128);
      wr32(rsp + 0, 0u);
      wr32(rsp + 4, 16u);
      std::memcpy(rsp + 8, t->savedHostChal, 16);
      *type = 0; *result = 0;
      return 0;
    }

    if (cmd == PIANO_DEVAUTH_CMD_ONLINE_VERIFY) {
      CHECK(std::memcmp(req + 44, "40000002", 8) == 0);
      CHECK(std::memcmp(req + 52, t->savedHostChal, 16) == 0);
      for (unsigned i = 0; i < 16; ++i) {
        CHECK(req[68 + 2 * i] == uint8_t(lhex[t->savedKbdToken[i] >> 4]));
        CHECK(req[69 + 2 * i] == uint8_t(lhex[t->savedKbdToken[i] & 0xf]));
      }
      wr32(t->in + 12 + 8 * 5 + 4, 128u);
      std::memset(rsp, 0, 128);
      wr32(rsp + 0, t->forceOnlineVerifyFail ? 0xaa000012u : 0u);
      *type = 0; *result = 0;
      return 0;
    }

    if (cmd == PIANO_DEVAUTH_CMD_ONLINE_TOKEN) {
      CHECK(std::memcmp(req + 44, "40000002", 8) == 0);
      CHECK(std::memcmp(req + 52, t->savedChal, 16) == 0);
      wr32(t->in + 12 + 8 * 5 + 4, 128u);
      std::memset(rsp, 0, 128);
      wr32(rsp + 0, 0u);
      wr32(rsp + 4, 16u);
      for (int i = 0; i < 16; ++i) rsp[8 + i] = uint8_t(0xa0 + i);
      *type = 0; *result = 0;
      return 0;
    }

    if (t->invokeStep == 0) {
      CHECK(rd32(req) == 1 && cmd == PIANO_DEVAUTH_OFFLINE_TOKEN);
      CHECK(std::memcmp(req + 44, "00000002", 8) == 0);
      CHECK(std::memcmp(req + 52, t->savedChal, 16) == 0);
      for (unsigned i = 0; i < 16; ++i) {
        CHECK(req[12 + 2 * i] == uint8_t(lhex[t->savedUid[i] >> 4]));
        CHECK(req[13 + 2 * i] == uint8_t(lhex[t->savedUid[i] & 0xf]));
      }
      ++t->invokeStep;
      // Trigger multi-batch CMD_READ (5 frames with rel=2 -> 3 batches, req at off=24 overlaps rsp at 20..2580)
      std::memset(t->rpmb, 0, sizeof(t->rpmb));
      wr32(t->rpmb + 0, 0x102u);
      wr32(t->rpmb + 4, 5u);
      wr32(t->rpmb + 12, 24u);
      wr32(t->rpmb + 16, 2u);
      // Put JEDEC RPMB Read Data request type (0x0004) and addr (0x0001) in the first request frame
      t->rpmb[24 + 504] = 0x00; t->rpmb[24 + 505] = 0x01;
      t->rpmb[24 + 510] = 0x00; t->rpmb[24 + 511] = 0x04;
      uint32_t words[6][2] = {{128, 16}, {144, 4}, {0, 0}, {0, 0}, {0, 0}, {0, 0}};
      buildCb(t->out, sizeof(t->out), PIANO_DEVAUTH_RPMB_CBO, 0, (2u << 4) | (4u << 12), words, 6);
      *type = QTEE_RESULT_CALLBACK; *result = 0;
      return 0;
    }
    if (t->invokeStep == 1) {
      CHECK(rd32(t->out) == 0);
      CHECK(rd32(t->rpmb + 0) == 0x102u && rd32(t->rpmb + 4) == 0 && rd32(t->rpmb + 8) == 5 * 512u);
      CHECK(t->rpmb[20] == 0x3cu && t->rpmb[20 + 5 * 512u - 1] == 0x3cu);
      ++t->invokeStep;
      // Trigger CMD_WRITE (1 frame, off=24)
      std::memset(t->rpmb, 0, sizeof(t->rpmb));
      wr32(t->rpmb + 0, 0x103u);
      wr32(t->rpmb + 4, 1u);
      wr32(t->rpmb + 12, 24u);
      wr32(t->rpmb + 16, 2u);
      wr32(t->rpmb + 20, 1u);
      t->rpmb[24] = 0x77u;
      // JEDEC RPMB Authenticated Data Write request type (0x0003) and addr (0x0003)
      t->rpmb[24 + 504] = 0x00; t->rpmb[24 + 505] = 0x03;
      t->rpmb[24 + 510] = 0x00; t->rpmb[24 + 511] = 0x03;
      uint32_t words[6][2] = {{128, 16}, {144, 4}, {0, 0}, {0, 0}, {0, 0}, {0, 0}};
      buildCb(t->out, sizeof(t->out), PIANO_DEVAUTH_RPMB_CBO, 0, (2u << 4) | (4u << 12), words, 6);
      *type = QTEE_RESULT_CALLBACK; *result = 0;
      return 0;
    }
    CHECK(rd32(t->out) == 0);
    CHECK(rd32(t->rpmb + 0) == 0x103u && rd32(t->rpmb + 4) == 0 && rd32(t->rpmb + 8) == 512u);
    wr32(t->in + 12 + 8 * 5 + 4, 128u);
    std::memset(rsp, 0, 128);
    if (t->forceTokenDeny) wr32(rsp, 0xdead0001u);
    else if (t->forceFsUnavail) wr32(rsp, PIANO_DEVAUTH_FS_UNAVAILABLE);
    else wr32(rsp, 0);
    wr32(rsp + 4, 16u);
    if (!t->forceZeroToken) {
      for (int i = 0; i < 16; ++i) rsp[8 + i] = uint8_t(0x90 + i);
    }
    *type = 0; *result = 0;
    return 0;
  }
  return -5;
}

static void testQteeAndDevAuth() {
  MockTee tee;
  piano_devauth d{};
  gActiveTee = &tee;
  gActiveDevauth = &d;

  d.qtee.in = tee.in; d.qtee.in_size = sizeof(tee.in);
  d.qtee.out = tee.out; d.qtee.out_size = sizeof(tee.out);
  d.qtee.smc = mockSmc;
  d.storage = {&tee, mockInfo, mockTransfer};
  d.rpmb = tee.rpmb; d.rpmb_size = sizeof(tee.rpmb); d.rpmb_pa = tee.rpmbPa;
  piano_devauth_init(&d);

  CHECK(piano_devauth_open(&d) == 0 && d.stage == DevauthListener);
  CHECK(d.qtee.releases == 1 && d.rpmb_stats.inits == 1);

  static const uint8_t fakeElf[512] = {0x7f, 'E', 'L', 'F'};
  CHECK(piano_devauth_load(&d, fakeElf, sizeof(fakeElf)) == 0 && d.stage == DevauthLoaded);

  for (int i = 0; i < 16; ++i) { tee.savedUid[i] = uint8_t(0xa0 + i); tee.savedChal[i] = uint8_t(0x10 + i); }
  uint8_t tok[16]{};
  CHECK(piano_devauth_token(&d, tee.savedUid, tee.savedChal, tok) == 0);
  CHECK(d.tokens == 1 && d.rpmb_stats.reads == 1 && d.rpmb_stats.writes == 1);
  CHECK(d.last_tok_nz == 16 && d.last_tail_nz == 0 && d.last_rsp_size == 128 && d.empty_tokens == 0);
  CHECK(d.rpmb_stats.last_req_type == 0x0003u && d.rpmb_stats.last_blocks == 1u && d.rpmb_stats.last_rpmb_result == 0x0000u);
  for (int i = 0; i < 16; ++i) CHECK(tok[i] == uint8_t(0x90 + i));
  // Request buffer wiped after call
  for (uint32_t i = 0; i < 256; ++i) CHECK(tee.in[i] == 0);

  // FS_UNAVAILABLE status (0xaa00000d) must be rejected even if response_out contains non-zero scratch bytes
  tee.forceFsUnavail = true;
  std::memset(tok, 0xaa, sizeof(tok));
  CHECK(piano_devauth_token(&d, tee.savedUid, tee.savedChal, tok) == -5 && d.tokens == 1 &&
        d.token_failures == 1 && d.last_ta_status == PIANO_DEVAUTH_FS_UNAVAILABLE);
  for (int i = 0; i < 16; ++i) CHECK(tok[i] == 0);
  // Zero token with status == 0 must also be rejected as empty_tokens (non-fatal)
  tee.forceFsUnavail = false;
  tee.forceZeroToken = true;
  CHECK(piano_devauth_token(&d, tee.savedUid, tee.savedChal, tok) == -5);
  CHECK(d.empty_tokens == 1 && d.last_tok_nz == 0 && d.last_ta_status == 0 && d.stage == DevauthLoaded);
  tee.forceZeroToken = false;

  // Non-fatal refusal keeps DevauthLoaded intact
  tee.forceTokenDeny = true;
  CHECK(piano_devauth_token(&d, tee.savedUid, tee.savedChal, tok) == -5 && d.stage == DevauthLoaded && d.token_failures == 3);
  CHECK(tok[0] == 0);
  tee.forceTokenDeny = false;
  CHECK(piano_devauth_token(&d, tee.savedUid, tee.savedChal, tok) == 0 && d.tokens == 2);

  // Direct CMD_READ updates request type, addr, blocks, and response result frame diagnostics
  std::memset(tee.rpmb, 0, sizeof(tee.rpmb));
  wr32(tee.rpmb + 0, 0x102u);
  wr32(tee.rpmb + 4, 2u);
  wr32(tee.rpmb + 12, 24u);
  wr32(tee.rpmb + 16, 2u);
  tee.rpmb[24 + 504] = 0x00; tee.rpmb[24 + 505] = 0x02;
  tee.rpmb[24 + 510] = 0x00; tee.rpmb[24 + 511] = 0x04;
  CHECK(piano_rpmb_dispatch(&d.storage, tee.rpmb, sizeof(tee.rpmb), &d.rpmb_stats) == 0);
  CHECK(d.rpmb_stats.last_req_type == 0x0004u && d.rpmb_stats.last_addr == 0x0002u && d.rpmb_stats.last_blocks == 2u);
  CHECK(d.rpmb_stats.last_rpmb_result == 0x3c3cu);

  // Unknown RPMB command -> -1
  std::memset(tee.rpmb, 0, 64);
  wr32(tee.rpmb, 0x9999u);
  CHECK(piano_rpmb_dispatch(&d.storage, tee.rpmb, sizeof(tee.rpmb), &d.rpmb_stats) == -1);

  // Non-fatal ELF load rejection keeps DevauthListener intact for fallback ELF load
  {
    MockTee tee2;
    piano_devauth d2{};
    gActiveTee = &tee2;
    gActiveDevauth = &d2;
    d2.qtee.in = tee2.in; d2.qtee.in_size = sizeof(tee2.in);
    d2.qtee.out = tee2.out; d2.qtee.out_size = sizeof(tee2.out);
    d2.qtee.smc = mockSmc;
    d2.storage = {&tee2, mockInfo, mockTransfer};
    d2.rpmb = tee2.rpmb; d2.rpmb_size = sizeof(tee2.rpmb); d2.rpmb_pa = tee2.rpmbPa;
    piano_devauth_init(&d2);
    CHECK(piano_devauth_open(&d2) == 0);
    tee2.loadResult = -1;
    CHECK(piano_devauth_load(&d2, fakeElf, sizeof(fakeElf)) == -5 && d2.stage == DevauthListener && d2.loader != QTEE_OBJ_NULL);
    tee2.loadResult = 0;
    CHECK(piano_devauth_load(&d2, fakeElf, sizeof(fakeElf)) == 0 && d2.stage == DevauthLoaded);
  }
}

static void testPrebootListenerBusyRecovery() {
  static const uint8_t fakeElf[512] = {0x7f, 'E', 'L', 'F'};
  // Case A: 0x2000 initially busy (-99), probe succeeds (0), retry after deregister succeeds.
  {
    MockTee tee;
    tee.busy0x2000Count = 1;
    piano_devauth d{};
    gActiveTee = &tee;
    gActiveDevauth = &d;
    d.qtee.in = tee.in; d.qtee.in_size = sizeof(tee.in);
    d.qtee.out = tee.out; d.qtee.out_size = sizeof(tee.out);
    d.qtee.smc = mockSmc;
    d.storage = {&tee, mockInfo, mockTransfer};
    d.rpmb = tee.rpmb; d.rpmb_size = sizeof(tee.rpmb); d.rpmb_pa = tee.rpmbPa;
    piano_devauth_init(&d);

    CHECK(piano_devauth_open(&d) == -5 && d.stage == DevauthFailed && d.failed_step == 3);
    CHECK(d.last_result == QTEE_ERR_BUSY && d.probe_tried == 1 && d.probe_result == 0);
    CHECK(piano_devauth_retry_register(&d) == 0 && d.stage == DevauthListener && d.listener_preexisting == 0);
    CHECK(piano_devauth_load(&d, fakeElf, sizeof(fakeElf)) == 0 && d.stage == DevauthLoaded);
    uint8_t tok[16]{};
    for (int i = 0; i < 16; ++i) { tee.savedUid[i] = uint8_t(0xb0 + i); tee.savedChal[i] = uint8_t(0x20 + i); }
    CHECK(piano_devauth_token(&d, tee.savedUid, tee.savedChal, tok) == 0 && d.tokens == 1);
    for (int i = 0; i < 16; ++i) CHECK(tok[i] == uint8_t(0x90 + i));
  }
  // Case B: 0x2000 stays busy (-99) on retry, bypass advances to DevauthListener and serves 0x2020.
  {
    MockTee tee;
    tee.busy0x2000Count = 2;
    piano_devauth d{};
    gActiveTee = &tee;
    gActiveDevauth = &d;
    d.qtee.in = tee.in; d.qtee.in_size = sizeof(tee.in);
    d.qtee.out = tee.out; d.qtee.out_size = sizeof(tee.out);
    d.qtee.smc = mockSmc;
    d.storage = {&tee, mockInfo, mockTransfer};
    d.rpmb = tee.rpmb; d.rpmb_size = sizeof(tee.rpmb); d.rpmb_pa = tee.rpmbPa;
    piano_devauth_init(&d);

    CHECK(piano_devauth_open(&d) == -5 && d.stage == DevauthFailed && d.failed_step == 3 && d.last_result == QTEE_ERR_BUSY);
    CHECK(d.probe_tried == 1 && d.probe_result == 0);
    CHECK(piano_devauth_retry_register(&d) == -5 && d.stage == DevauthFailed && d.last_result == QTEE_ERR_BUSY);
    CHECK(piano_devauth_bypass_listener(&d) == 0 && d.stage == DevauthListener && d.listener_preexisting == 1);
    CHECK(piano_devauth_load(&d, fakeElf, sizeof(fakeElf)) == 0 && d.stage == DevauthLoaded);
    uint8_t tok[16]{};
    for (int i = 0; i < 16; ++i) { tee.savedUid[i] = uint8_t(0xc0 + i); tee.savedChal[i] = uint8_t(0x30 + i); }
    CHECK(piano_devauth_token(&d, tee.savedUid, tee.savedChal, tok) == 0 && d.tokens == 1);
    for (int i = 0; i < 16; ++i) CHECK(tok[i] == uint8_t(0x90 + i));
  }
  // Case C: negative guard rejects bypass when probe_result != 0 or listener is already open.
  {
    MockTee tee;
    tee.busy0x2000Count = 1;
    tee.probeResult = QTEE_ERR_UNAVAIL;
    piano_devauth d{};
    gActiveTee = &tee;
    gActiveDevauth = &d;
    d.qtee.in = tee.in; d.qtee.in_size = sizeof(tee.in);
    d.qtee.out = tee.out; d.qtee.out_size = sizeof(tee.out);
    d.qtee.smc = mockSmc;
    d.storage = {&tee, mockInfo, mockTransfer};
    d.rpmb = tee.rpmb; d.rpmb_size = sizeof(tee.rpmb); d.rpmb_pa = tee.rpmbPa;
    piano_devauth_init(&d);

    CHECK(piano_devauth_open(&d) == -5 && d.probe_tried == 1 && d.probe_result == QTEE_ERR_UNAVAIL);
    CHECK(piano_devauth_bypass_listener(&d) == -22 && d.stage == DevauthFailed && d.listener_preexisting == 0);
  }
}

// ---- 4: PianoErofsSuper ----------------------------------------------------------------------------------------
struct VecMem { std::vector<uint8_t> disk; };
static int vecRead(void *ctx, uint64_t off, void *dst, size_t len) {
  const auto *v = static_cast<const VecMem *>(ctx);
  if (off > v->disk.size() || len > v->disk.size() - off) return -1;
  std::memcpy(dst, v->disk.data() + off, len);
  return 0;
}
static void *hAlloc(void *, size_t n) { return std::malloc(n); }
static void hFree(void *, void *p, size_t) { std::free(p); }

static void writeCompactInode(uint8_t *p, uint8_t layout, uint16_t mode, uint32_t size, uint32_t blkaddr, uint16_t icount = 0) {
  wr16(p + 0, uint16_t((layout & 7u) << 1));
  wr16(p + 2, icount);
  wr16(p + 4, mode);
  wr16(p + 6, 1);
  wr32(p + 8, size);
  wr32(p + 16, blkaddr);
}

static void writeDirBlock(uint8_t *blk, const std::vector<std::pair<uint64_t, std::string>> &ents) {
  uint16_t off = uint16_t(ents.size() * 12u);
  for (size_t i = 0; i < ents.size(); ++i) {
    wr64(blk + i * 12u, ents[i].first);
    wr16(blk + i * 12u + 8, off);
    blk[i * 12u + 10] = 1;
    std::memcpy(blk + off, ents[i].second.data(), ents[i].second.size());
    off = uint16_t(off + ents[i].second.size());
  }
}

static void testErofsAndSuper() {
  // Build a 1 MiB synthetic `super` image:
  // Extents of `vendor_a`: 32 KiB at 0x20000 and 32 KiB at 0x60000 (proves multi-extent read crossing!)
  // Extents of `odm_a`: 32 KiB at 0x40000 (compressed EROFS rejection)
  VecMem mem;
  mem.disk.assign(1024u * 1024u, 0);
  uint8_t *d = mem.disk.data();

  // LpMetadataGeometry at 4096
  wr32(d + 4096 + 0, 0x616c4467u);
  wr32(d + 4096 + 4, 52u);
  wr32(d + 4096 + 40, 4096u);   // metadata_max_size
  wr32(d + 4096 + 44, 2u);      // slot count
  wr32(d + 4096 + 48, 4096u);   // logical block size

  // LpMetadataHeader at 12288 (slot 0)
  uint8_t *h = d + 12288;
  wr32(h + 0, 0x414c5030u);
  wr16(h + 4, 10u);
  wr32(h + 8, 128u);
  wr32(h + 44, 512u);
  // partitions: offset 0, 2 entries, 52B each
  wr32(h + 80, 0u); wr32(h + 84, 2u); wr32(h + 88, 52u);
  // extents: offset 128, 3 entries, 24B each
  wr32(h + 92, 128u); wr32(h + 96, 3u); wr32(h + 100, 24u);

  uint8_t *tbl = h + 128;
  std::memcpy(tbl + 0, "vendor_a", 8);
  wr32(tbl + 40, 0); wr32(tbl + 44, 2);
  std::memcpy(tbl + 52 + 0, "odm_a", 5);
  wr32(tbl + 52 + 40, 2); wr32(tbl + 52 + 44, 1);

  uint8_t *ext = tbl + 128;
  // ext0: 64 sectors (32 KiB) at 0x20000 (sector 256)
  wr64(ext + 0, 64); wr32(ext + 8, 0); wr64(ext + 12, 0x20000 / 512); wr32(ext + 20, 0);
  // ext1: 64 sectors (32 KiB) at 0x60000 (sector 768)
  wr64(ext + 24 + 0, 64); wr32(ext + 24 + 8, 0); wr64(ext + 24 + 12, 0x60000 / 512); wr32(ext + 24 + 20, 0);
  // ext2 (`odm_a`): 64 sectors at 0x40000 (sector 512)
  wr64(ext + 48 + 0, 64); wr32(ext + 48 + 8, 0); wr64(ext + 48 + 12, 0x40000 / 512); wr32(ext + 48 + 20, 0);

  // Build EROFS in vendor_a's logical blocks:
  // Logical blocks 0..7 are at 0x20000..0x27fff, blocks 8..15 at 0x60000..0x67fff.
  auto logBlk = [&](uint32_t blk) -> uint8_t * {
    return blk < 8 ? (d + 0x20000 + blk * 4096u) : (d + 0x60000 + (blk - 8) * 4096u);
  };
  uint8_t *sb = logBlk(0) + 1024;
  wr32(sb + 0, 0xe0f5e1e2u);
  sb[12] = 12;            // 4096-byte blocks
  wr16(sb + 14, 0);       // root_nid = 0
  wr32(sb + 40, 1);       // meta_blkaddr = block 1 (logical offset 4096)

  uint8_t *meta = logBlk(1);
  // nid 0: root dir (`firmware` -> nid 2), data in block 2 (FLAT_PLAIN)
  writeCompactInode(meta + 0 * 32, 0, 0040755, 24, 2);
  writeDirBlock(logBlk(2), {{2, "firmware"}});
  // nid 2: firmware dir, FLAT_INLINE right after nid 2! Suppose xattr icount = 2 (16B inline header/id), size = 12+11 + 12+9 = 44
  // Wait: nid 2 = offset 64, size 32 + 16 xattr = 48 -> inline dir at offset 64+48 = 112 (occupying nid 3.5..6), so put children at nid 8, 12
  uint8_t *fwDirInline = meta + 2 * 32 + 32 + 16;
  std::vector<std::pair<uint64_t, std::string>> fwEnts = {{8, "devauth.mbn"}, {12, "inline.txt"}, {16, "split.mdt"}, {22, "split.b01"}};
  const uint32_t fwDirSz = 4 * 12 + 11 + 10 + 9 + 9;
  writeCompactInode(meta + 2 * 32, 2, 0040755, fwDirSz, 0xffffffffu, 2);
  writeDirBlock(fwDirInline, fwEnts);

  // nid 8: `devauth.mbn` stored in blocks 7, 8, 9 (crosses extent boundary between logical block 7 and logical block 8!), 10000 bytes
  writeCompactInode(meta + 8 * 32, 0, 0100644, 10000, 7);
  std::vector<uint8_t> devauthPayload(10000);
  devauthPayload[0] = 0x7f; devauthPayload[1] = 'E'; devauthPayload[2] = 'L'; devauthPayload[3] = 'F';
  for (size_t i = 4; i < devauthPayload.size(); ++i) devauthPayload[i] = uint8_t((i * 13 + 7) & 0xff);
  std::memcpy(logBlk(7), devauthPayload.data(), 4096);
  std::memcpy(logBlk(8), devauthPayload.data() + 4096, 4096);
  std::memcpy(logBlk(9), devauthPayload.data() + 8192, 10000 - 8192);

  // nid 12: inline regular file `inline.txt` (FLAT_INLINE, 17 bytes)
  writeCompactInode(meta + 12 * 32, 2, 0100644, 17, 0xffffffffu, 0);
  std::memcpy(meta + 12 * 32 + 32, "hello-piano-erofs", 17);

  // nid 16 & 22: split ELF `split.mdt` (2 ELF32 program headers: hdr=116 + seg1=128) + `split.b01` (128 bytes)
  uint8_t mdt[128]{};
  mdt[0] = 0x7f; mdt[1] = 'E'; mdt[2] = 'L'; mdt[3] = 'F'; mdt[4] = 1; mdt[5] = 1; mdt[6] = 1;
  wr16(mdt + 16, 2); wr16(mdt + 18, 40); wr32(mdt + 20, 1);
  wr32(mdt + 28, 52); wr16(mdt + 40, 52); wr16(mdt + 42, 32); wr16(mdt + 44, 2);
  // phdr 0: p_type=1, offset=0, filesz=116
  wr32(mdt + 52 + 0, 1); wr32(mdt + 52 + 4, 0); wr32(mdt + 52 + 16, 116); wr32(mdt + 52 + 20, 116);
  // phdr 1: p_type=1, offset=0x100, filesz=128
  wr32(mdt + 84 + 0, 1); wr32(mdt + 84 + 4, 0x100); wr32(mdt + 84 + 16, 128); wr32(mdt + 84 + 20, 128);
  writeCompactInode(meta + 16 * 32, 2, 0100644, 116, 0xffffffffu, 0);
  std::memcpy(meta + 16 * 32 + 32, mdt, 116);
  uint8_t b01[128];
  for (size_t i = 0; i < sizeof(b01); ++i) b01[i] = uint8_t(0x50 + i);
  writeCompactInode(meta + 22 * 32, 2, 0100644, sizeof(b01), 0xffffffffu, 0);
  std::memcpy(meta + 22 * 32 + 32, b01, sizeof(b01));

  // Compressed EROFS root inode inside odm_a (at 0x40000) -> must reject cleanly with -45 (-ENOTSUP)
  wr32(d + 0x40000 + 1024, 0xe0f5e1e2u);
  (d + 0x40000 + 1024)[12] = 12;
  wr16(d + 0x40000 + 1024 + 14, 0);
  wr32(d + 0x40000 + 1024 + 40, 1);
  writeCompactInode(d + 0x40000 + 4096, 1 /* COMPRESSED_FULL */, 0040755, 64, 2);

  piano_erofs::Partition part;
  CHECK(piano_erofs::lpFindPartition(vecRead, &mem, mem.disk.size(), hAlloc, hFree, nullptr, "vendor_a", &part) == 0);
  CHECK(part.totalBytes == 65536ULL && part.extentCount == 2);
  CHECK(piano_erofs::lpFindPartition(vecRead, &mem, mem.disk.size(), hAlloc, hFree, nullptr, "missing", &part) == -2);

  uint8_t scratch[4096]{};
  piano_erofs::ErofsVolume vol;
  CHECK(piano_erofs::erofsMount(part, scratch, sizeof(scratch), &vol) == 0);

  piano_erofs::ErofsInode in{};
  CHECK(piano_erofs::erofsLookup(vol, "firmware/devauth.mbn", &in) == 0 && vol.isReg(in) && in.size == 10000);
  std::vector<uint8_t> got(in.size);
  CHECK(piano_erofs::erofsReadFile(vol, in, 0, got.data(), got.size()) == 0 && got == devauthPayload);

  CHECK(piano_erofs::erofsLookup(vol, "firmware/inline.txt", &in) == 0 && in.size == 17);
  char txt[18]{};
  CHECK(piano_erofs::erofsReadFile(vol, in, 0, txt, 17) == 0 && std::strcmp(txt, "hello-piano-erofs") == 0);

  CHECK(piano_erofs::erofsLookup(vol, "firmware/nope.mbn", &in) == -2);

  // Split ELF reassembly over EROFS
  piano_erofs::ErofsInode mdtIn{}, b01In{};
  CHECK(piano_erofs::erofsLookup(vol, "firmware/split.mdt", &mdtIn) == 0);
  CHECK(piano_erofs::erofsLookup(vol, "firmware/split.b01", &b01In) == 0);
  std::vector<uint8_t> mdtGot(mdtIn.size);
  CHECK(piano_erofs::erofsReadFile(vol, mdtIn, 0, mdtGot.data(), mdtGot.size()) == 0);
  QcomMdtSplit split{};
  CHECK(qcom_mdt_split(&split, mdtGot.data(), mdtGot.size()) == QcomMdtOk && split.size == 0x100 + 128);
  struct Ctx { piano_erofs::ErofsVolume *v; piano_erofs::ErofsInode p[2]; } ctx{&vol, {mdtIn, b01In}};
  auto pr = [](void *c, unsigned idx, uint64_t o, void *to, size_t l) -> int {
    auto *k = static_cast<Ctx *>(c);
    return piano_erofs::erofsReadFile(*k->v, k->p[idx], o, to, l);
  };
  std::vector<uint8_t> joined(split.size, 0xff);
  CHECK(qcom_mdt_split_read(&split, pr, &ctx, 0, joined.data(), joined.size()) == QcomMdtOk);
  CHECK(std::memcmp(joined.data(), mdt, 116) == 0 && std::memcmp(joined.data() + 0x100, b01, 128) == 0);
  for (size_t i = 116; i < 0x100; ++i) CHECK(joined[i] == 0);

  // odm_a compressed EROFS rejection
  piano_erofs::Partition odmPart;
  CHECK(piano_erofs::lpFindPartition(vecRead, &mem, mem.disk.size(), hAlloc, hFree, nullptr, "odm_a", &odmPart) == 0);
  piano_erofs::ErofsVolume odmVol;
  CHECK(piano_erofs::erofsMount(odmPart, scratch, sizeof(scratch), &odmVol) == 0);
  CHECK(piano_erofs::erofsLookup(odmVol, "firmware/devauth.mbn", &in) == -45);

  // Guard checks: oversize EROFS directory (> 4 MiB) is rejected, and corrupt tblSize == 0 LpMetadata slot is skipped
  {
    VecMem badDisk = mem;
    uint8_t *bd = badDisk.disk.data();
    // Set root inode (at offset 4096 inside vendor_a = 0x20000) size to 8 MiB
    wr32(bd + 0x20000 + 4096 + 8, 8u * 1024u * 1024u);
    piano_erofs::Partition bp{};
    CHECK(piano_erofs::lpFindPartition(vecRead, &badDisk, badDisk.disk.size(), hAlloc, hFree, nullptr, "vendor_a", &bp) == 0);
    piano_erofs::ErofsVolume bv{};
    CHECK(piano_erofs::erofsMount(bp, scratch, sizeof(scratch), &bv) == 0);
    CHECK(piano_erofs::erofsLookup(bv, "firmware/devauth.mbn", &in) == -5);

    // Zero out tblSize at +44 of both LpMetadata slots (0x3000 + 44 and 0x4000 + 44) -> skipped cleanly (-2)
    wr32(bd + 12288 + 44, 0);
    wr32(bd + 12288 + 4096 + 44, 0);
    CHECK(piano_erofs::lpFindPartition(vecRead, &badDisk, badDisk.disk.size(), hAlloc, hFree, nullptr, "vendor_a", &bp) == -2);

    // Direct erofsReadInode / erofsReadFile / erofsLookup underflow & partition-end boundary hardening checks:
    piano_erofs::ErofsVolume underflowVol = vol;
    underflowVol.metaOffset = underflowVol.part.totalBytes + 32;
    CHECK(piano_erofs::erofsReadInode(underflowVol, 0, &in) == -22);

    // Extended 64-byte inode placed 32 bytes before partition end -> rejected (-5) without reading past totalBytes.
    VecMem edgeDisk = mem;
    piano_erofs::Partition edgePart{};
    CHECK(piano_erofs::lpFindPartition(vecRead, &edgeDisk, edgeDisk.disk.size(), hAlloc, hFree, nullptr, "vendor_a", &edgePart) == 0);
    piano_erofs::ErofsVolume edgeVol{};
    CHECK(piano_erofs::erofsMount(edgePart, scratch, sizeof(scratch), &edgeVol) == 0);
    const uint64_t last32Nid = (edgeVol.part.totalBytes - edgeVol.metaOffset - 32u) / 32u;
    // Logical offset of last32Nid in vendor_a is 65536 - 32 = block 15 + 4064 -> physical 0x60000 + 7*4096 + 4064.
    uint8_t *lastIno = edgeDisk.disk.data() + 0x60000 + 7 * 4096u + 4064u;
    wr16(lastIno + 0, 0x0001u);  // ext=1 (64-byte header), flat plain layout=0
    CHECK(piano_erofs::erofsReadInode(edgeVol, last32Nid, &in) == -5);
    // Compact 32-byte inode at last slot with nonzero xattr icount -> xattrBytes crosses totalBytes -> rejected (-5).
    wr16(lastIno + 0, 0x0000u);  // compact 32-byte header
    wr16(lastIno + 2, 4u);       // xattr icount = 4 -> 24 B past partition end
    CHECK(piano_erofs::erofsReadInode(edgeVol, last32Nid, &in) == -5);

    // erofsReadFile inline tail overflow / out-of-bounds guard:
    piano_erofs::ErofsInode badTail{};
    badTail.size = 12;
    badTail.layout = piano_erofs::kErofsLayoutFlatInline;
    badTail.inoOffset = edgeVol.part.totalBytes - 16u;
    badTail.inlineOffset = 12u;  // only 4 bytes left before totalBytes, reading 12 B must fail (-5)
    uint8_t tmpOut[16]{};
    CHECK(piano_erofs::erofsReadFile(edgeVol, badTail, 0, tmpOut, 12) == -5);

    // Corrupt directory entry offsets (nameoff0 not multiple of 12, or eoff < noff) rejected with -5.
    VecMem dirBad = mem;
    wr16(dirBad.disk.data() + 0x20000 + 2 * 4096u + 8, 14u);  // root dir block 2 nameoff0 = 14 (% 12 != 0)
    piano_erofs::Partition dirPart{};
    CHECK(piano_erofs::lpFindPartition(vecRead, &dirBad, dirBad.disk.size(), hAlloc, hFree, nullptr, "vendor_a", &dirPart) == 0);
    piano_erofs::ErofsVolume dirVol{};
    CHECK(piano_erofs::erofsMount(dirPart, scratch, sizeof(scratch), &dirVol) == 0);
    CHECK(piano_erofs::erofsLookup(dirVol, "firmware/devauth.mbn", &in) == -5);
  }
}

static void testQteeFs() {
  piano_qtee_fs fs{};
  piano_qtee_fs_init(&fs);
  uint8_t key[84];
  for (size_t i = 0; i < sizeof(key); ++i) key[i] = uint8_t((i * 7 + 3) & 0xff);
  CHECK(piano_qtee_fs_preload(&fs, PIANO_FS_ONLINE_V2_FILE, key, sizeof(key)) == 0);
  CHECK(fs.stats.preloaded_files == 1 && fs.stats.online_v2_bytes == 84);
  // Path traversal & outside directory must fail with EINVAL/ENOENT and report via GetErrno
  std::vector<uint8_t> buf(PIANO_FS_BUF_LEN, 0);
  auto runFs = [&](uint32_t cmd) -> int32_t {
    wr32(buf.data(), cmd);
    CHECK(piano_qtee_fs_dispatch(&fs, buf.data(), uint32_t(buf.size())) == 0);
    return cmd == PianoFsRead ? int32_t(rd32(buf.data() + 4 + PIANO_FS_MAX_DATA))
         : cmd == PianoFsFstat ? int32_t(rd32(buf.data() + 4 + 96))
                               : int32_t(rd32(buf.data() + 4));
  };
  std::memset(buf.data(), 0, buf.size());
  std::memcpy(buf.data() + 4, "/mnt/vendor/persist/data/devauth/../evil", 41);
  wr32(buf.data() + 4 + PIANO_FS_MAX_NAME, 0);
  CHECK(runFs(PianoFsOpen) == -1);
  std::memset(buf.data(), 0, 16);
  CHECK(runFs(PianoFsGetErrno) == 2);

  // Open preloaded Online V2 key with O_CREAT | O_RDONLY (0x40), check fstat tz_stat.st_size at +44 (+48 in msg), read, seek, close
  std::memset(buf.data(), 0, buf.size());
  std::memcpy(buf.data() + 4, "/mnt/vendor/persist/data/devauth/" PIANO_FS_ONLINE_V2_FILE,
              sizeof("/mnt/vendor/persist/data/devauth/" PIANO_FS_ONLINE_V2_FILE));
  wr32(buf.data() + 4 + PIANO_FS_MAX_NAME, 0x40u);
  int32_t fd = runFs(PianoFsOpen);
  CHECK(fd >= 3);
  std::memset(buf.data(), 0, buf.size());
  wr32(buf.data() + 4, uint32_t(fd));
  CHECK(runFs(PianoFsFstat) == 0);
  uint64_t fsz = 0;
  std::memcpy(&fsz, buf.data() + 4 + 44, 8);
  CHECK(fsz == 84ULL);

  std::memset(buf.data(), 0, buf.size());
  wr32(buf.data() + 4, uint32_t(fd));
  wr32(buf.data() + 8, 256u);
  CHECK(runFs(PianoFsRead) == 84);
  CHECK(std::memcmp(buf.data() + 4, key, 84) == 0);

  // O_RDONLY write rejected cleanly with EBADF
  std::memset(buf.data(), 0, buf.size());
  wr32(buf.data() + 4, uint32_t(fd));
  wr32(buf.data() + 8 + PIANO_FS_MAX_DATA, 4u);
  CHECK(runFs(PianoFsWrite) == -1);
  CHECK(runFs(PianoFsGetErrno) == 9);
  std::memset(buf.data(), 0, buf.size());
  wr32(buf.data() + 4, uint32_t(fd));
  CHECK(runFs(PianoFsClose) == 0);

  // Missing file opened with O_CREAT (0x40) creates 0-byte overlay entry (Devauth_ReadFile -> empty list)
  std::memset(buf.data(), 0, buf.size());
  std::memcpy(buf.data() + 4, "/persist/data/devauth/devauth_uid_list", sizeof("/persist/data/devauth/devauth_uid_list"));
  wr32(buf.data() + 4 + PIANO_FS_MAX_NAME, 0x42u);  // O_RDWR | O_CREAT
  int32_t wfd = runFs(PianoFsOpen);
  CHECK(wfd >= 3);
  std::memset(buf.data(), 0, buf.size());
  wr32(buf.data() + 4, uint32_t(wfd));
  std::memcpy(buf.data() + 8, "uid1", 4);
  wr32(buf.data() + 8 + PIANO_FS_MAX_DATA, 4u);
  CHECK(runFs(PianoFsWrite) == 4);
  std::memset(buf.data(), 0, buf.size());
  wr32(buf.data() + 4, uint32_t(wfd));
  wr32(buf.data() + 8, 0u);  // offset
  wr32(buf.data() + 12, 0u); // SEEK_SET
  CHECK(runFs(PianoFsLseek) == 0);
  std::memset(buf.data(), 0, buf.size());
  wr32(buf.data() + 4, uint32_t(wfd));
  wr32(buf.data() + 8, 8u);
  CHECK(runFs(PianoFsRead) == 4 && std::memcmp(buf.data() + 4, "uid1", 4) == 0);
  std::memset(buf.data(), 0, buf.size());
  wr32(buf.data() + 4, uint32_t(wfd));
  CHECK(runFs(PianoFsClose) == 0);
  std::memset(buf.data(), 0, buf.size());
  std::memcpy(buf.data() + 4, "/persist/data/devauth/devauth_uid_list", sizeof("/persist/data/devauth/devauth_uid_list"));
  CHECK(runFs(PianoFsUnlink) == 0);
  CHECK(fs.stats.online_v2_bytes == 84);

  // Path outside devauth/ under /persist/data/ must be rejected, and rename overwrite must close orphaned FDs
  std::memset(buf.data(), 0, buf.size());
  std::memcpy(buf.data() + 4, "/persist/data/other_file", sizeof("/persist/data/other_file"));
  wr32(buf.data() + 4 + PIANO_FS_MAX_NAME, 0x42u);
  CHECK(runFs(PianoFsOpen) == -1);

  std::memset(buf.data(), 0, buf.size());
  std::memcpy(buf.data() + 4, "/persist/data/devauth/target_tmp", sizeof("/persist/data/devauth/target_tmp"));
  wr32(buf.data() + 4 + PIANO_FS_MAX_NAME, 0x42u);
  int32_t tfd = runFs(PianoFsOpen);
  CHECK(tfd >= 3);

  std::memset(buf.data(), 0, buf.size());
  std::memcpy(buf.data() + 4, "/persist/data/devauth/src_tmp", sizeof("/persist/data/devauth/src_tmp"));
  wr32(buf.data() + 4 + PIANO_FS_MAX_NAME, 0x42u);
  int32_t sfd = runFs(PianoFsOpen);
  CHECK(sfd >= 3);
  std::memset(buf.data(), 0, buf.size());
  wr32(buf.data() + 4, uint32_t(sfd));
  CHECK(runFs(PianoFsClose) == 0);

  std::memset(buf.data(), 0, buf.size());
  std::memcpy(buf.data() + 4, "/persist/data/devauth/src_tmp", sizeof("/persist/data/devauth/src_tmp"));
  std::memcpy(buf.data() + 4 + PIANO_FS_MAX_NAME, "/persist/data/devauth/target_tmp", sizeof("/persist/data/devauth/target_tmp"));
  CHECK(runFs(PianoFsRename) == 0);

  // Overwritten tfd must have been closed (read fails cleanly with EBADF)
  std::memset(buf.data(), 0, buf.size());
  wr32(buf.data() + 4, uint32_t(tfd));
  wr32(buf.data() + 8, 8u);
  CHECK(runFs(PianoFsRead) == -1 && runFs(PianoFsGetErrno) == 9);
}

static void testOnlineV2DevAuth() {
  static const uint8_t fakeElf[512] = {0x7f, 'E', 'L', 'F'};
  MockTee tee;
  tee.simulateOnlineFsRoundtrip = true;
  tee.busyFsCount = 1;  // verify QTEE_ERR_BUSY retry behavior on FILE_SERVICE (0x0a)
  tee.expectedOnlineKey.assign(84, 0x55);
  piano_devauth d{};
  gActiveTee = &tee;
  gActiveDevauth = &d;

  d.qtee.in = tee.in; d.qtee.in_size = sizeof(tee.in);
  d.qtee.out = tee.out; d.qtee.out_size = sizeof(tee.out);
  d.qtee.smc = mockSmc;
  d.storage = {&tee, mockInfo, mockTransfer};
  d.rpmb = tee.rpmb; d.rpmb_size = sizeof(tee.rpmb); d.rpmb_pa = tee.rpmbPa;
  d.fs_buf = tee.fsBuf; d.fs_size = sizeof(tee.fsBuf); d.fs_pa = tee.fsPa;
  piano_devauth_init(&d);
  piano_qtee_fs_init(&d.fs);
  CHECK(piano_qtee_fs_preload(&d.fs, PIANO_FS_ONLINE_V2_FILE, tee.expectedOnlineKey.data(),
                              uint32_t(tee.expectedOnlineKey.size())) == 0);

  CHECK(piano_devauth_open(&d) == 0 && d.stage == DevauthListener);
  CHECK(piano_devauth_register_fs(&d) == -5 && d.fs_reg_result == QTEE_ERR_BUSY && d.fs_registered == 0);
  CHECK(piano_devauth_register_fs(&d) == 0 && d.fs_reg_result == 0 && d.fs_registered == 1);
  CHECK(piano_devauth_load(&d, fakeElf, sizeof(fakeElf)) == 0 && d.stage == DevauthLoaded);
  CHECK(piano_devauth_probe_key_version(&d) == 0 && d.offline_key_present == 1 && std::strcmp(d.keyver, "00000002") == 0);

  for (int i = 0; i < 16; ++i) {
    tee.savedUid[i] = uint8_t(0x10 + i);
    tee.savedHostChal[i] = uint8_t(0x40 + i);
    tee.savedKbdToken[i] = uint8_t(0x60 + i);
    tee.savedChal[i] = uint8_t(0x80 + i);
  }
  uint8_t hostChal[16]{}, hostTok[16]{};
  CHECK(piano_devauth_prepare_online(&d, tee.savedUid, hostChal) == 0);
  CHECK(std::memcmp(hostChal, tee.savedHostChal, 16) == 0);
  CHECK(d.fs.stats.opens >= 1 && d.fs.stats.fstats >= 1 && d.fs.stats.reads >= 1 && d.fs.stats.closes >= 1);

  CHECK(piano_devauth_online_token(&d, tee.savedUid, hostChal, tee.savedKbdToken, tee.savedChal, hostTok) == 0);
  for (int i = 0; i < 16; ++i) CHECK(hostTok[i] == uint8_t(0xa0 + i));
  CHECK(d.tokens == 1 && d.last_cmd == PIANO_DEVAUTH_CMD_ONLINE_TOKEN && d.last_verify_status == 0);

  // Error cases: blacklisted UID -> rejected; OnlineKeyCheck fail -> rejected; OnlineVerify fail -> rejected
  tee.simulateOnlineFsRoundtrip = false;
  tee.forceBlackUidFound = true;
  CHECK(piano_devauth_prepare_online(&d, tee.savedUid, hostChal) == -5 && d.stage == DevauthLoaded);
  tee.forceBlackUidFound = false;
  tee.forceKeyCheckFail = true;
  CHECK(piano_devauth_prepare_online(&d, tee.savedUid, hostChal) == -5 && d.last_check_status == 0xaa000001u);
  tee.forceKeyCheckFail = false;
  tee.forceOnlineVerifyFail = true;
  CHECK(piano_devauth_online_token(&d, tee.savedUid, tee.savedHostChal, tee.savedKbdToken, tee.savedChal, hostTok) == -5 &&
        d.last_verify_status == 0xaa000012u && hostTok[0] == 0);
}

int main() {
  testQteeAndDevAuth();
  testPrebootListenerBusyRecovery();
  testQteeFs();
  testOnlineV2DevAuth();
  testErofsAndSuper();
  if (gFailures) {
    std::printf("devauth_host: %d failure(s)\n", gFailures);
    return 1;
  }
  std::puts("devauth_host: all passed (QcomTeeMsg, PianoRpmb, PianoQteeFs, PianoDevAuthSession, PianoErofsSuper)");
  return 0;
}
