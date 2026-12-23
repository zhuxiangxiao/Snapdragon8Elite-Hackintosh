// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 OnePlus Pad 2 Pro macOS Port Contributors.
// Host ASan+UBSan unit tests for SM8750 Iris VPU 3.5 H.264 encoder geometry,
// 256 MiB SMMU arena layout, and scripted HFI Gen2 EncSession state machine.
#include <cassert>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <functional>
#include <string>
#include <vector>
#include "VideoArena.h"
#include "VideoEncGeometry.h"
#include "VideoEncSession.h"

using namespace pianovideo;
using namespace pianovideo::session;

namespace {

void testGeometryAndArena()
{
  // Reject uninitialized geometry, out-of-range/odd dimensions, and invalid bit-depth combinations.
  EncGeometry g;
  { Layout uninit; assert(!populateEncLayout(uninit, g)); }
  assert(!g.configure(0, 0));
  assert(!g.configure(126, 128));
  assert(!g.configure(127, 128));
  assert(!g.configure(128, 126));
  assert(!g.configure(128, 127));
  assert(!g.configure(129, 128));
  assert(!g.configure(128, 129));
  assert(!g.configure(3841, 2160));
  assert(!g.configure(3842, 2160));
  assert(!g.configure(3840, 2161));
  assert(!g.configure(3840, 2162));
  assert(!g.configure(UINT32_MAX, UINT32_MAX));
  for (uint32_t badDepth : {0u, 7u, 9u, 11u, 12u, 16u}) {
    assert(!g.configure(1920, 1080, false, false, false, badDepth));
    assert(!g.configure(1920, 1080, false, false, true, badDepth));
  }
  // 10-bit is valid only for HEVC Main10, never AVC; verify HDR10 LUT delta and 4K10 2-slot input cap.
  assert(!g.configure(1920, 1080, false, false, false, 10));
  {
    EncGeometry h8, h10, k8, k10;
    assert(h8.configure(1920, 1080, false, false, true, 8) && h8.inputSlots == 4);
    assert(h10.configure(1920, 1080, false, false, true, 10) && h10.inputSlots == 4);
    assert(h10.nonComv == h8.nonComv + EncGeometry::kHdr10LutBytes && h10.nonComv == 353792u);
    assert(k8.configure(3840, 2160, false, false, true, 8) && k8.inputSlots == 4);
    assert(k10.configure(3840, 2160, false, false, true, 10) && k10.inputSlots == 2);
    assert(k10.nonComv == k8.nonComv + EncGeometry::kHdr10LutBytes && k10.nonComv == 551168u);
  }

  struct Case {
    uint32_t w, h;
    bool stage1, cq;
    uint32_t maxArenaMiB;
  };
  const Case cases[] = {
    {128, 128, false, false, 16},
    {320, 240, false, false, 16},
    {1280, 720, false, false, 28},
    {1920, 1080, false, false, 56},
    {1920, 1080, true, false, 48},
    {3840, 2160, false, false, 212},
    {3840, 2160, true, false, 180},
    {3840, 2160, true, true, 210},
  };
  // Verify Arena ceiling enforcement: 4K Stage 2 + CQ exceeds 256 MiB and must be rejected.
  assert(g.configure(3840, 2160, false, true));
  { Layout over; assert(!populateEncLayout(over, g)); }

  // Backing SMMU tables for the dynamic per-session arena up to 256 MiB (kAvcArenaBytes).
  const unsigned arenaPages = kAvcArenaBytes / 4096;
  const unsigned tablePages = vsmmu::tablePagesForRange(kIovaBase, uint64_t(kArenaBase) + kAvcArenaBytes);
  std::vector<uint64_t> tableMem(tablePages * 512, 0);
  std::vector<uint64_t> ucPages(vsmmu::kUcPages);
  std::vector<uint64_t> backingPages(arenaPages);
  const uint64_t basePa = kXnuDramBase + (16ull << 20);
  for (unsigned i = 0; i < vsmmu::kUcPages; ++i) ucPages[i] = basePa + 4096ull * i;
  const uint64_t scratchPa = basePa + (16ull << 20);
  const uint64_t tablePa = basePa + (32ull << 20);
  for (unsigned i = 0; i < arenaPages; ++i) backingPages[i] = basePa + (64ull << 20) + 4096ull * i;

  for (const auto &c : cases) {
    assert(g.configure(c.w, c.h, c.stage1, c.cq));
    // Four-pipe AVC LINE from linux-sm8750 hfi_buffer_line_enc_vpu33.
    if (c.w == 1920) assert(g.line == 984576);
    if (c.w == 3840) assert(g.line == 1422080);
    Layout layout;
    assert(populateEncLayout(layout, g));
    assert(layout.used == 14);
    assert(layout.bytes <= kAvcArenaBytes);
    assert(layout.bytes <= c.maxArenaMiB * 1024u * 1024u);
    assert(layout.arenaBytes() >= layout.bytes && layout.arenaBytes() <= kAvcArenaBytes &&
           (layout.arenaBytes() & 0x1fffffu) == 0);

    // Verify all 14 slots: ARP(0), BIN/COMV/NON_COMV/LINE/DPB(1), 4xRAW(2), 4xBS(1), 16 KiB aligned + guards.
    assert(layout.find(Arp, 0) && layout.find(Arp, 0)->port == 0 && layout.find(Arp, 0)->capacity == EncGeometry::kArpBytes);
    assert(layout.find(Bin, 0) && layout.find(Bin, 0)->port == 1);
    assert(layout.find(Comv, 0) && layout.find(Comv, 0)->port == 1);
    assert(layout.find(NonComv, 0) && layout.find(NonComv, 0)->port == 1);
    assert(layout.find(Line, 0) && layout.find(Line, 0)->port == 1);
    assert(layout.find(Dpb, 0) && layout.find(Dpb, 0)->port == 1);
    for (unsigned i = 0; i < 4; ++i) {
      assert(layout.find(Raw, i) && layout.find(Raw, i)->port == 2);
      assert(layout.find(Bitstream, i) && layout.find(Bitstream, i)->port == 1);
    }
    for (unsigned i = 0; i < layout.used; ++i) {
      assert((layout.buf[i].off & 16383u) == 0);
      const uint32_t guardPage = (layout.buf[i].off + ((layout.buf[i].capacity + 16383u) & ~16383u)) / 4096;
      assert(!layout.mapped(guardPage));
    }

    // Build real ARM64 stage-1 SMMU tables for the 4K8 VBR layout and walk every mapped/guard page.
    if (c.w == 3840 && c.h == 2160 && !c.stage1 && !c.cq) {
      vsmmu::Tables t;
      t.cpu = tableMem.data();
      t.pa = tablePa;
      t.pageCount = tablePages;
      assert(vsmmu::build(t, ucPages.data(), vsmmu::kUcPages, scratchPa));
      assert(buildArena(t, layout, backingPages.data(), kAvcArenaBytes));
      const Buffer *arp = layout.find(Arp, 0);
      assert(vsmmu::walk(t, arp->iova()) == backingPages[arp->off / 4096]);
      const uint32_t arpGuard = arp->off + ((arp->capacity + 16383u) & ~16383u);
      assert(vsmmu::walk(t, kArenaBase + arpGuard) == 0);
    }

    // Verify HEVC 8-bit Main (LCU=32) fits inside the same 256 MiB SMMU arena.
    assert(g.configure(c.w, c.h, c.stage1, c.cq, true));
    assert(g.hevc && g.codedWidth == ((c.w + 31u) & ~31u) && g.codedHeight == ((c.h + 31u) & ~31u));
    Layout hLayout;
    assert(populateEncLayout(hLayout, g));
    assert(hLayout.used == 14 && hLayout.bytes <= kAvcArenaBytes &&
           hLayout.arenaBytes() >= hLayout.bytes && hLayout.arenaBytes() <= kAvcArenaBytes &&
           (hLayout.arenaBytes() & 0x1fffffu) == 0);
    if (c.w == 3840 && c.h == 2160 && !c.stage1 && !c.cq) {
      vsmmu::Tables t;
      t.cpu = tableMem.data(); t.pa = tablePa; t.pageCount = tablePages;
      assert(vsmmu::build(t, ucPages.data(), vsmmu::kUcPages, scratchPa));
      assert(buildArena(t, hLayout, backingPages.data(), kAvcArenaBytes));
      std::printf("enc_host: HEVC 4K8 S2 arena %.2f MiB (bin=%u comv=%u nonComv=%u line=%u dpb=%u)\n",
                  double(hLayout.bytes) / (1024.0 * 1024.0), g.bin, g.comv, g.nonComv, g.line, g.dpb);
    }
  }
  assert(g.configure(3840, 2160, false, true, true));
  { Layout over; assert(!populateEncLayout(over, g)); }

  // HEVC 10-bit Main10 (P010 + TP10/QC10C DPB): 4K uses RAW=2 slots to fit inside the 256 MiB arena.
  assert(!g.configure(1920, 1080, false, false, false, 10)); // H.264 10-bit unsupported
  const struct { uint32_t w, h; bool s1, cq; unsigned wantRaw; } cases10[] = {
    {128, 128, false, false, 4},
    {1280, 720, false, false, 4},
    {1920, 1080, false, false, 4},
    {3840, 2160, false, false, 2},
    {3840, 2160, true, false, 2},
    {3840, 2160, true, true, 2},
  };
  for (const auto &c : cases10) {
    assert(g.configure(c.w, c.h, c.s1, c.cq, true, 10));
    assert(g.hevc && g.bitDepth == 10 && g.inputSlots == c.wantRaw && g.stride == ((c.w * 2u + 255u) & ~255u));
    Layout l10;
    assert(populateEncLayout(l10, g));
    assert(l10.used == 6 + c.wantRaw + 4 && l10.bytes <= kAvcArenaBytes &&
           l10.arenaBytes() >= l10.bytes && l10.arenaBytes() <= kAvcArenaBytes &&
           (l10.arenaBytes() & 0x1fffffu) == 0);
    if (c.w == 3840 && c.h == 2160 && !c.s1 && !c.cq) {
      vsmmu::Tables t;
      t.cpu = tableMem.data(); t.pa = tablePa; t.pageCount = tablePages;
      assert(vsmmu::build(t, ucPages.data(), vsmmu::kUcPages, scratchPa));
      assert(buildArena(t, l10, backingPages.data(), kAvcArenaBytes));
      std::printf("enc_host: HEVC10 4K10 S2 (RAW=%u) arena %.2f MiB (raw=%u bin=%u dpb=%u)\n",
                  g.inputSlots, double(l10.bytes) / (1024.0 * 1024.0), g.raw, g.bin, g.dpb);
    }
  }
  std::printf("enc_host: geometry & 256 MiB SMMU arena PASS (%zu AVC+HEVC + 6 HEVC10 configs)\n", sizeof(cases) / sizeof(cases[0]));
}

struct RecordedPkt {
  uint32_t session = 0, type = 0, flags = 0, payloadInfo = 0, port = 0;
  std::vector<uint32_t> words;
};

template <bool WithInvalidate>
struct MockHw {
  uint64_t now = 0;
  unsigned cleans = 0, invalidates = 0, barriers = 0;
  std::vector<std::string> notes;
  uint64_t nowUs() const { return now; }
  std::function<void(uint32_t)> onSleep;
  std::function<void(const std::string &)> onNote;
  void sleepMs(uint32_t ms) {
    now += uint64_t(ms) * 1000ull;
    if (onSleep) onSleep(ms);
  }
  void barrier() { ++barriers; }
  void cleanToPoc(const void *, uint64_t) { ++cleans; }
  void note(const char *fmt, ...)
  {
    char buf[480];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    notes.emplace_back(buf);
    if (onNote) onNote(notes.back());
  }
};

struct MockHwCached : MockHw<true> {
  void invalidateFromPoc(const void *, uint64_t) { ++invalidates; }
};

template <class HwT>
struct MockOwner {
  HwT hw;
  struct Ops {
    uint32_t intrStatus = 0;
    uint32_t rd(uint64_t) const { return intrStatus; }
  } ops;
  struct Dma {
    volatile uint8_t *arena = nullptr;
  } dma;
  std::vector<uint32_t> ucBuf;
  std::vector<uint8_t> arenaBuf;
  hfi::Mem mem;
  hfi::Ids ids;
  uint32_t tx[hfi::kBufferWords] = {};
  uint32_t rx[hfi::kBufferWords] = {};
  uint32_t watchdogSeen = 0;
  int faultRc = 0;
  std::vector<RecordedPkt> seen;

  // Scripted firmware responses.
  uint32_t bsHeld[4] = {};
  bool bsAvail[4] = {};
  unsigned bsNext = 0;
  bool autoRespondStart = true;
  bool autoRespondStop = true;
  bool autoRespondClose = true;
  bool autoRespondRaw = true;
  bool failStopOnce = false;
  bool injectZeroLenOnce = false;
  bool injectSessionError = false;
  bool injectBadBsOffset = false;
  uint32_t encSessionId = 0;

  MockOwner() : ucBuf(kUcBytes / 4, 0), arenaBuf(16u << 20, 0)
  {
    mem.uc = ucBuf.data();
    mem.iova = kIovaBase;
    hfi::initQueues(mem);
    dma.arena = arenaBuf.data();
  }

  int checkFault() const { return faultRc; }

  void pushMsg(uint32_t sid, uint32_t type, uint32_t flags, uint32_t port,
               uint32_t payloadInfo, const uint32_t *words, unsigned nWords)
  {
    uint32_t pkt[64] = {};
    hfi::Ids fwIds;
    hfi::begin(pkt, sid, fwIds);
    hfi::add(pkt, type, flags, payloadInfo, words, nWords, fwIds, port);
    assert(hfi::write(mem, hfi::kMsgq, pkt, pkt[0], [] {}) == 0);
  }

  void ring()
  {
    // Consume every command written to CMDQ and simulate Iris VPU 3.5 firmware behavior.
    for (;;) {
      uint32_t pkt[hfi::kBufferWords] = {};
      uint32_t bytes = 0;
      const int rc = hfi::read(mem, hfi::kCmdq, pkt, sizeof pkt, &bytes, [] {});
      if (rc == 1) break;
      assert(rc == 0);
      const uint32_t sid = pkt[1], count = pkt[7];
      uint32_t at = kHfiHeaderBytes;
      for (uint32_t i = 0; i < count; ++i) {
        const uint32_t *p = pkt + at / 4;
        const uint32_t sz = p[0], type = p[1], flags = p[2], pinfo = p[3], port = p[4];
        RecordedPkt rec{sid, type, flags, pinfo, port, {}};
        const unsigned wcnt = (sz - kHfiPacketBytes) / 4;
        rec.words.assign(p + 8, p + 8 + wcnt);
        seen.push_back(rec);

        if (type == enc_hfi::kCmdOpen && wcnt >= 1) {
          encSessionId = rec.words[0];
        } else if (type == enc_hfi::kCmdBuffer && wcnt >= 16) {
          assert(pinfo == enc_hfi::kPayloadBuffer && enc_hfi::kPayloadBuffer == 5);
          assert(wcnt == 16 && rec.words[4] == 0); // addr_offset == 0
          const uint32_t btype = rec.words[0], idx = rec.words[1];
          if (btype == Bitstream && port == enc_hfi::kPortBitstream && idx < 4) {
            bsAvail[idx] = true;
            bsHeld[idx] = rec.words[2];
          } else if (btype == Raw && port == enc_hfi::kPortRaw && autoRespondRaw) {
            if (injectSessionError) {
              pushMsg(encSessionId, 0x04000001u, enc_hfi::kFwError, enc_hfi::kPortRaw, enc_hfi::kPayloadNone, nullptr, 0);
            } else {
              // Emit EBD for RAW input immediately (16-word HFI Gen2 hfi_buffer).
              uint32_t ebd[16];
              memcpy(ebd, rec.words.data(), sizeof ebd);
              ebd[7] = 0; // data_size = 0
              pushMsg(encSessionId, enc_hfi::kCmdBuffer, enc_hfi::kFwSuccess, enc_hfi::kPortRaw, enc_hfi::kPayloadBuffer, ebd, 16);

              // Find an available BITSTREAM buffer and emit FBD with synthetic Annex-B payload.
              unsigned chosen = 4;
              for (unsigned k = 0; k < 4; ++k) {
                const unsigned cand = (bsNext + k) % 4;
                if (bsAvail[cand]) { chosen = cand; bsNext = (cand + 1) % 4; break; }
              }
              if (chosen < 4) {
                bsAvail[chosen] = false;
                uint32_t fbd[16] = {};
                fbd[0] = Bitstream;
                fbd[1] = chosen;
                fbd[2] = bsHeld[chosen];
                fbd[5] = 245760; // buffer_size
                fbd[6] = injectBadBsOffset ? 0x0fffffffu : 0u; // data_offset
                fbd[7] = injectZeroLenOnce ? 0u : 64u;         // data_size
                injectZeroLenOnce = false;
                fbd[8] = rec.words[8]; // ts_lo
                fbd[9] = rec.words[9]; // ts_hi
                fbd[10] = 1;           // flags
                if (fbd[7] == 64u && fbd[6] == 0u) {
                  const uint32_t off = bsHeld[chosen] - kArenaBase;
                  for (uint32_t b = 0; b < 64; ++b) arenaBuf[off + b] = uint8_t(0xa0 + (b & 0x1f));
                }
                pushMsg(encSessionId, enc_hfi::kCmdBuffer, enc_hfi::kFwSuccess, enc_hfi::kPortBitstream, enc_hfi::kPayloadBuffer, fbd, 16);
              }
            }
          }
        } else if (type == enc_hfi::kCmdStart && autoRespondStart) {
          assert(flags & kHfiHostResponse);
          pushMsg(sid, type, enc_hfi::kFwSuccess, port, enc_hfi::kPayloadNone, nullptr, 0);
        } else if (type == enc_hfi::kCmdStop && autoRespondStop) {
          const uint32_t stFlags = failStopOnce ? enc_hfi::kFwError : enc_hfi::kFwSuccess;
          failStopOnce = false;
          pushMsg(encSessionId, enc_hfi::kCmdStop, stFlags, port, enc_hfi::kPayloadNone, nullptr, 0);
        } else if (type == enc_hfi::kCmdClose && autoRespondClose) {
          pushMsg(encSessionId, enc_hfi::kCmdClose, enc_hfi::kFwSuccess, enc_hfi::kPortNone, enc_hfi::kPayloadNone, nullptr, 0);
        }
        at += sz;
      }
    }
  }
};

template <class HwT>
void testScriptedEncodeSession(bool expectInvalidate)
{
  MockOwner<HwT> owner;
  Layout layout;
  EncSession<MockOwner<HwT>> enc(owner, layout);

  EncParams p;
  p.width = 320;
  p.height = 240;
  p.fps = 30;
  p.bitrate = 4000000;
  p.profile = 4;
  p.level = 9;
  p.rateControl = 0;
  p.gopFrames = 59;
  p.cabac = 1;
  p.stage1 = false;

  assert(enc.start(0x56360001u, p) == 0);
  assert(enc.stats.opened && enc.stats.started);
  assert(enc.stats.bsQueued == 4);

  // Verify protocol invariants: OPEN -> CODEC=2, NO DEC_DEFAULT_HEADER (0x03000168), NO SUBSCRIBE_MODE (0x0100000b),
  // ARP(9), COMV_BUFFER_COUNT=4, START(2), START(1).
  bool sawCodec2 = false, sawArp = false, sawComvCnt = false, sawStartRaw = false, sawStartBs = false;
  for (const auto &pkt : owner.seen) {
    assert(pkt.type != 0x03000168u); // DEC_DEFAULT_HEADER forbidden on encoder
    assert(pkt.type != 0x0100000bu); // SUBSCRIBE_MODE not used on encoder
    if (pkt.type == enc_hfi::kPropCodec && pkt.words.size() == 1 && pkt.words[0] == enc_hfi::kCodecEncodeAvc)
      sawCodec2 = true;
    if (pkt.type == enc_hfi::kCmdBuffer && pkt.words.size() >= 10 && pkt.words[0] == Arp && pkt.port == 0)
      sawArp = true;
    if (pkt.type == enc_hfi::kPropComvBufCount && pkt.words.size() == 1 && pkt.words[0] == 4)
      sawComvCnt = true;
    if (pkt.type == enc_hfi::kCmdStart && pkt.port == enc_hfi::kPortRaw) sawStartRaw = true;
    if (pkt.type == enc_hfi::kCmdStart && pkt.port == enc_hfi::kPortBitstream) sawStartBs = true;
  }
  assert(sawCodec2 && sawArp && sawComvCnt && sawStartRaw && sawStartBs);

  // Test 60-frame continuous encode including dynamic bitrate, dynamic GOP, forced IDR, and zero-length recycle.
  owner.injectZeroLenOnce = true;
  unsigned delivered = 0;
  for (unsigned f = 0; f < 60; ++f) {
    uint32_t idx = 0, cap = 0;
    uint8_t *dst = nullptr;
    assert(enc.acquireInput(idx, dst, cap) == 0);
    assert(cap >= enc.geom.raw);
    memset(dst, int(0x10 + (f & 0x3f)), enc.geom.raw);
    const bool forceIdr = (f == 15);
    const uint32_t dynBr = (f == 20) ? 6000000u : 0u;
    const int32_t dynGop = (f == 25) ? 29 : -1;
    assert(enc.submitInput(idx, 1000 + f, forceIdr, dynBr, dynGop) == 0);
    assert(enc.pump() == 0);
    EncOutput out;
    while (enc.popOutput(out)) {
      assert(out.bytes == 64);
      assert(out.index < 4);
      assert(enc.releaseOutput(out.index) == 0);
      ++delivered;
    }
  }
  assert(delivered == 59); // frame 0 was zero-length recycled; frames 1..59 produced 59 outputs
  assert(enc.stats.rawQueued == 60 && enc.stats.rawDone == 60);
  assert(owner.hw.barriers >= 60 + 59);
  (void)expectInvalidate;

  // Verify dynamic controls were transmitted.
  bool sawSyncReq = false, sawDynBr = false, sawDynGop = false;
  for (const auto &pkt : owner.seen) {
    if (pkt.type == enc_hfi::kPropRequestSyncFrame && pkt.port == enc_hfi::kPortRaw && pkt.words[0] == 2) sawSyncReq = true;
    if (pkt.type == enc_hfi::kPropTotalBitrate && pkt.words[0] == 6000000u) sawDynBr = true;
    if (pkt.type == enc_hfi::kPropMaxGopFrames && pkt.words[0] == 29u) sawDynGop = true;
  }
  assert(sawSyncReq && sawDynBr && sawDynGop);

  // Verify clean shutdown order: STOP(Port 2) -> STOP(Port 1) -> CLOSE(Port 0).
  const size_t beforeStop = owner.seen.size();
  assert(enc.shutdown() == 0);
  assert(enc.stats.stopRawAck && enc.stats.stopBsAck && enc.stats.closeAck);
  assert(owner.seen.size() == beforeStop + 3);
  assert(owner.seen[beforeStop + 0].type == enc_hfi::kCmdStop && owner.seen[beforeStop + 0].port == enc_hfi::kPortRaw);
  assert(owner.seen[beforeStop + 1].type == enc_hfi::kCmdStop && owner.seen[beforeStop + 1].port == enc_hfi::kPortBitstream);
  assert(owner.seen[beforeStop + 2].type == enc_hfi::kCmdClose && owner.seen[beforeStop + 2].port == enc_hfi::kPortNone);
}

void testScriptedHevcSession()
{
  MockOwner<MockHwCached> owner;
  Layout layout;
  EncSession<MockOwner<MockHwCached>> enc(owner, layout);

  EncParams p;
  p.hevc = true;
  p.width = 320;
  p.height = 240;
  p.fps = 30;
  p.bitrate = 4000000;
  p.profile = 0; // HEVC Main (8-bit)
  p.level = 4;   // HEVC Level 3.1 (PianoVideoHEVC.h level(93))
  p.tier = 0;    // Main tier
  p.rateControl = 0;
  p.gopFrames = 59;
  p.stage1 = false;

  assert(enc.start(0x56360010u, p) == 0);
  assert(enc.stats.opened && enc.stats.started && enc.geom.hevc);

  // HEVC invariants: CODEC=4, PROFILE=0, LEVEL=5, TIER=0, and NO CABAC_SESSION.
  bool sawCodec4 = false, sawTier0 = false, sawCabac = false;
  for (const auto &pkt : owner.seen) {
    assert(pkt.type != 0x03000168u && pkt.type != 0x0100000bu);
    if (pkt.type == enc_hfi::kPropCodec && pkt.words.size() == 1 && pkt.words[0] == enc_hfi::kCodecEncodeHevc)
      sawCodec4 = true;
    if (pkt.type == enc_hfi::kPropTier && pkt.port == enc_hfi::kPortBitstream &&
        pkt.words.size() == 1 && pkt.words[0] == 0)
      sawTier0 = true;
    if (pkt.type == enc_hfi::kPropCabacSession) sawCabac = true;
  }
  assert(sawCodec4 && sawTier0 && !sawCabac);

  uint32_t idx = 0, cap = 0; uint8_t *dst = nullptr;
  assert(enc.acquireInput(idx, dst, cap) == 0);
  memset(dst, 0x33, enc.geom.raw);
  assert(enc.submitInput(idx, 2000, true) == 0);
  assert(enc.pump() == 0);
  EncOutput out;
  assert(enc.popOutput(out) && out.bytes == 64 && out.token == 2000);
  assert(enc.releaseOutput(out.index) == 0);
  assert(enc.shutdown() == 0);
  assert(enc.stats.stopRawAck && enc.stats.stopBsAck && enc.stats.closeAck);
  std::printf("enc_host: scripted HEVC session (CODEC=4, TIER=0, no CABAC) PASS\n");
}

void testScriptedHevc10Session()
{
  MockOwner<MockHwCached> owner;
  Layout layout;
  EncSession<MockOwner<MockHwCached>> enc(owner, layout);

  EncParams p;
  p.hevc = true;
  p.bitDepth = 10;
  p.width = 320;
  p.height = 240;
  p.fps = 30;
  p.bitrate = 6000000;
  p.profile = 2; // HEVC Main10
  p.level = 4;   // HEVC Level 3.1
  p.tier = 0;
  p.qpValid = true;
  p.minQp = 18;
  p.maxQp = 42;

  assert(enc.start(0x56360011u, p) == 0);
  assert(enc.stats.opened && enc.stats.started && enc.geom.bitDepth == 10);

  bool sawDbgCfg = false, sawDbgLvl = false, sawOpen = false;
  bool sawCodec4 = false, sawP010 = false, sawProfile2 = false, sawBitDepth = false, sawPxStride = false, sawCabac = false;
  bool sawMinQp10 = false, sawMaxQp10 = false;
  const uint32_t wantYPlane = ((enc.geom.stride / 2u) << 16) | enc.geom.scanlines;
  const uint32_t wantMinQp = 30u | (30u << 8) | (30u << 16) | (0x7u << 24); // 18 + 12 (10-bit wire offset)
  const uint32_t wantMaxQp = 54u | (54u << 8) | (54u << 16) | (0x7u << 24); // 42 + 12 (10-bit wire offset)
  for (const auto &pkt : owner.seen) {
    if (pkt.type == enc_hfi::kPropDebugConfig && pkt.session == 0 && pkt.port == enc_hfi::kPortNone &&
        pkt.payloadInfo == enc_hfi::kPayloadU32Enum && pkt.words.size() == 1 &&
        pkt.words[0] == enc_hfi::kDebugConfigDefault && !sawOpen)
      sawDbgCfg = true;
    if (pkt.type == enc_hfi::kPropDebugLogLevel && pkt.session == 0 && pkt.port == enc_hfi::kPortNone &&
        pkt.payloadInfo == enc_hfi::kPayloadU32Enum && pkt.words.size() == 1 &&
        pkt.words[0] == enc_hfi::kDebugLogErrFatalHigh && !sawOpen)
      sawDbgLvl = true;
    if (pkt.type == enc_hfi::kCmdOpen) sawOpen = true;
    if (pkt.type == enc_hfi::kPropCodec && pkt.words.size() == 1 && pkt.words[0] == enc_hfi::kCodecEncodeHevc) sawCodec4 = true;
    if (pkt.type == enc_hfi::kPropColorFormat && pkt.port == enc_hfi::kPortRaw &&
        pkt.payloadInfo == enc_hfi::kPayloadU32Enum && pkt.words.size() == 1 &&
        pkt.words[0] == enc_hfi::kColorFmtP010)
      sawP010 = true;
    if (pkt.type == enc_hfi::kPropProfile && pkt.port == enc_hfi::kPortBitstream &&
        pkt.payloadInfo == enc_hfi::kPayloadU32Enum && pkt.words.size() == 1 && pkt.words[0] == 2)
      sawProfile2 = true;
    if (pkt.type == enc_hfi::kPropBitDepth) sawBitDepth = true;
    if (pkt.type == enc_hfi::kPropLinearStrideScanline && pkt.port == enc_hfi::kPortRaw &&
        pkt.payloadInfo == enc_hfi::kPayload64Packed && pkt.words.size() == 2 && pkt.words[0] == wantYPlane)
      sawPxStride = true;
    if (pkt.type == enc_hfi::kPropCabacSession) sawCabac = true;
    if (pkt.type == enc_hfi::kPropMinQpPacked && pkt.port == enc_hfi::kPortBitstream &&
        pkt.words.size() == 1 && pkt.words[0] == wantMinQp)
      sawMinQp10 = true;
    if (pkt.type == enc_hfi::kPropMaxQpPacked && pkt.port == enc_hfi::kPortBitstream &&
        pkt.words.size() == 1 && pkt.words[0] == wantMaxQp)
      sawMaxQp10 = true;
  }
  // HFI_PROP_LUMA_CHROMA_BIT_DEPTH (kPropBitDepth) is decoder-only and must NOT be sent by encoder.
  assert(sawDbgCfg && sawDbgLvl && sawOpen);
  assert(sawCodec4 && sawP010 && sawProfile2 && !sawBitDepth && sawPxStride && !sawCabac && sawMinQp10 && sawMaxQp10);

  // Verify exact SM8750 Iris VPU 3.5 10-bit BITSTREAM, NON_COMV (+8192 B HDR10 LUT), LINE & DPB sizing.
  EncGeometry g1080_8, g1080, g4k;
  assert(g1080_8.configure(1920, 1080, false, false, true, 8));
  assert(g1080_8.nonComv == 345600u);
  assert(g1080.configure(1920, 1080, false, false, true, 10));
  assert(g1080.bitstream == 1961984u && g1080.nonComv == 353792u && g1080.line == 998144u && g1080.dpb == 16879616u);
  assert(g4k.configure(3840, 2160, false, false, true, 10));
  assert(g4k.bitstream == 7835648u && g4k.nonComv == 551168u && g4k.line == 1448448u && g4k.dpb == 67407872u);
  Layout l4k;
  assert(populateEncLayout(l4k, g4k) && l4k.arenaBytes() <= kAvcArenaBytes);

  uint32_t idx = 0, cap = 0; uint8_t *dst = nullptr;
  assert(enc.acquireInput(idx, dst, cap) == 0);
  memset(dst, 0x44, enc.geom.raw);
  assert(enc.submitInput(idx, 2010, true) == 0);
  assert(enc.pump() == 0);
  EncOutput out;
  assert(enc.popOutput(out) && out.bytes == 64 && out.token == 2010);
  assert(enc.releaseOutput(out.index) == 0);
  assert(enc.shutdown() == 0);
  assert(enc.stats.stopRawAck && enc.stats.stopBsAck && enc.stats.closeAck);
  std::printf("enc_host: scripted HEVC10 session (P010=3, Main10=2, HDR10 LUT +8K, Q2 dbg, +12 QP) PASS\n");
}

void testVgaPrepare()
{
  using namespace enc_hfi;
  constexpr uint32_t sid = 301;
  enum Result { Accept, Reject, Missing };
  struct Case { uint32_t lastPort, flags; Result result; };
  const Case cases[] = {
    {kPortRaw, kFwSuccess, Accept}, {kPortBitstream, kFwSuccess, Accept},
    {kPortRaw, 0, Reject}, {kPortBitstream, kFwError, Reject},
    {kPortRaw, kFwError | kFwSuccess, Reject},
    {kPortRaw, 0, Missing}, {kPortBitstream, 0, Missing},
  };
  for (const auto &c : cases) {
    MockOwner<MockHw<false>> owner;
    Layout layout;
    EncSession<decltype(owner)> enc(owner, layout);
    EncParams p;
    p.width = 640; p.height = 480; p.bitrate = 6000000; p.level = 9;
    owner.autoRespondStart = false;
    auto reply = [&](uint32_t session, uint32_t port, uint32_t flags) {
      owner.pushMsg(session, kCmdStart, flags, port, kPayloadNone, nullptr, 0);
    };
    unsigned polls = 0;
    owner.hw.onSleep = [&](uint32_t ms) {
      if (ms != kPollSleepMs) return;
      ++polls;
      assert(!enc.stats.started && enc.stats.bsQueued == 0);
      if (polls == 1) {
        reply(sid + 1, c.lastPort, kFwError);
        reply(sid + 1, c.lastPort, kFwSuccess);
        reply(sid, kPortNone, kFwSuccess);
        const auto first = c.lastPort == kPortRaw ? kPortBitstream : kPortRaw;
        reply(sid, first, kFwSuccess);
        reply(sid, first, kFwSuccess);
        if (c.result == Missing) owner.hw.now += kCmdWaitMs * 500;
      }
      if (polls == 3 && c.result != Missing) reply(sid, c.lastPort, c.flags);
    };
    const int rc = enc.start(sid, p);
    assert(polls >= 3);
    unsigned outputBuffers = 0, lineBuffers = 0;
    for (const auto &pkt : owner.seen) {
      if (pkt.type != kCmdBuffer) continue;
      if (pkt.words[0] == Bitstream) ++outputBuffers;
      if (pkt.words[0] == Line) {
        ++lineBuffers;
        assert(pkt.port == kPortBitstream && pkt.words[5] == 700928);
      }
    }
    assert(lineBuffers == 1);
    if (c.result == Accept) {
      assert(rc == 0 && enc.stats.started && outputBuffers == 4);
    } else {
      assert(rc == (c.result == Reject ? kErrHfi : kErrHfiTimeout));
      assert(!enc.stats.started && !outputBuffers && enc.shutdown() == rc);
      assert(enc.stats.errorType == kCmdStart && enc.stats.errorPort == c.lastPort);
      assert(enc.stats.errorFlags == c.flags);
      if (c.result == Missing) {
        const auto deadline = kCmdWaitMs * 1000;
        assert(owner.hw.now >= deadline && owner.hw.now <= deadline + 3000);
      }
    }
  }
}

void testDebugSnapshots()
{
  MockOwner<MockHw<false>> owner;
  Layout layout;
  EncSession<decltype(owner)> enc(owner, layout);
  auto enqueue = [&](const std::string &msg) {
    std::vector<uint32_t> pkt((17 + msg.size() + 4) / 4);
    pkt[0] = uint32_t(pkt.size() * 4);
    pkt[1] = 2;
    std::memcpy(reinterpret_cast<char *>(pkt.data()) + 17, msg.c_str(), msg.size() + 1);
    assert(hfi::write(owner.mem, hfi::kDbgq, pkt.data(), pkt[0], [] {}) == 0);
  };
  const auto qh = hfi::qhdr(hfi::kDbgq);
  owner.mem.st(qh + hfi::kQRead, kHfiQueueBytes / 4 - 5);
  owner.mem.st(qh + hfi::kQWrite, kHfiQueueBytes / 4 - 5);
  for (unsigned i = 0; i < 24; ++i) enqueue("backlog");
  enqueue(std::string(800, 'x') + "rejection detail");
  // An incomplete record at the snapshot boundary must not discard later publications.
  const uint32_t incomplete = 0;
  assert(hfi::write(owner.mem, hfi::kDbgq, &incomplete, sizeof incomplete, [] {}) == 0);
  const auto initialEnd = owner.mem.ld(qh + hfi::kQWrite);
  uint32_t trailingEnd = 0;
  unsigned sleeps = 0, emitted = 0;
  bool sawDetail = false, sawLate = false;
  owner.hw.onNote = [&](const std::string &note) {
    if (note.find("fw-dbg") == std::string::npos) return;
    assert(++emitted < 256); // An unbounded drain would chase this producer forever.
    sawDetail |= note.find("rejection detail") != std::string::npos;
    sawLate |= note.find("late diagnostic") != std::string::npos;
    enqueue("still publishing");
  };
  owner.hw.onSleep = [&](uint32_t ms) {
    assert(++sleeps == 1 && ms == 2 && sawDetail);
    assert(owner.mem.ld(qh + hfi::kQRead) == initialEnd);
    enqueue("late diagnostic");
    trailingEnd = owner.mem.ld(qh + hfi::kQWrite);
  };
  enc.dumpFwDiag();
  assert(sleeps == 1 && sawLate && owner.mem.ld(qh + hfi::kQRead) == trailingEnd);
  assert(trailingEnd != owner.mem.ld(qh + hfi::kQWrite));
}

void testSubpacketSizeWraparound()
{
  MockOwner<MockHw<false>> owner;
  Layout layout;
  EncSession<decltype(owner)> enc(owner, layout);
  enc.sessionId = 1;

  uint32_t msg[(kHfiHeaderBytes + kHfiPacketBytes) / 4] = {};
  hfi::Ids fwIds;
  hfi::begin(msg, enc.sessionId, fwIds);
  hfi::add(msg, enc_hfi::kCmdStart, enc_hfi::kFwSuccess, enc_hfi::kPayloadNone,
           nullptr, 0, fwIds, enc_hfi::kPortRaw);
  // At the first subpacket, the old offset + size check wrapped to zero.
  msg[kHfiHeaderBytes / 4] = UINT32_MAX - kHfiHeaderBytes + 1;
  assert(hfi::write(owner.mem, hfi::kMsgq, msg, msg[0], [] {}) == 0);
  assert(enc.pump() == kErrHfi);
  assert(!enc.stats.startRawAck);
  std::printf("enc_host: HFI subpacket size wraparound rejected\n");
}

void testSubpacketCountUnderrun()
{
  MockOwner<MockHw<false>> owner;
  Layout layout;
  EncSession<decltype(owner)> enc(owner, layout);
  enc.sessionId = 1;

  uint32_t msg[(kHfiHeaderBytes + 2 * kHfiPacketBytes) / 4] = {};
  hfi::Ids fwIds;
  hfi::begin(msg, enc.sessionId, fwIds);
  hfi::add(msg, enc_hfi::kCmdStart, enc_hfi::kFwSuccess, enc_hfi::kPayloadNone,
           nullptr, 0, fwIds, enc_hfi::kPortRaw);
  hfi::add(msg, enc_hfi::kCmdStart, enc_hfi::kFwSuccess, enc_hfi::kPayloadNone,
           nullptr, 0, fwIds, enc_hfi::kPortBitstream);
  --msg[7]; // The header advertises one START reply, but the bytes include both.
  assert(hfi::write(owner.mem, hfi::kMsgq, msg, msg[0], [] {}) == 0);
  assert(enc.pump() == kErrHfi);
  assert(!enc.stats.startRawAck && !enc.stats.startBsAck);
}

void testBackpressureAndErrorPaths()
{
  // 1. Backpressure when all 4 RAW slots are occupied + abortInput releases slot.
  {
    MockOwner<MockHw<false>> owner;
    Layout layout;
    EncSession<MockOwner<MockHw<false>>> enc(owner, layout);
    EncParams p; p.width = 320; p.height = 240;
    assert(enc.start(0x56360002u, p) == 0);
    uint32_t ids[4], cap = 0; uint8_t *cpu = nullptr;
    for (unsigned i = 0; i < 4; ++i) assert(enc.acquireInput(ids[i], cpu, cap) == 0);
    uint32_t extra = 0;
    assert(enc.acquireInput(extra, cpu, cap) == 1); // backpressure
    enc.abortInput(ids[2]);
    assert(enc.acquireInput(extra, cpu, cap) == 0 && extra == ids[2]);
    for (unsigned i = 0; i < 4; ++i) enc.abortInput(ids[i]);
    assert(enc.shutdown() == 0);
  }

  // 2. Firmware session error fails closed and drains Q2 (DBG) + SFR diagnostics.
  {
    MockOwner<MockHw<false>> owner;
    Layout layout;
    EncSession<MockOwner<MockHw<false>>> enc(owner, layout);
    EncParams p; p.width = 320; p.height = 240;
    assert(enc.start(0x56360003u, p) == 0);
    // Seed a firmware debug queue message (16B hfi_debug_header + 1B tag + ASCII) and SFR string.
    uint32_t dbgPkt[16] = {};
    const char *dbgMsg = "unsupported prop 0x0300010f";
    const uint32_t dbgSize = uint32_t((17u + std::strlen(dbgMsg) + 4u) & ~3u);
    dbgPkt[0] = dbgSize;
    dbgPkt[1] = 0x2u; // error debug level
    std::memcpy(reinterpret_cast<uint8_t *>(dbgPkt) + 17, dbgMsg, std::strlen(dbgMsg));
    assert(hfi::write(owner.mem, hfi::kDbgq, dbgPkt, dbgSize, [] {}) == 0);
    const char *sfrMsg = "VENC_ERR_PROP";
    owner.mem.st(kSfrOffset, uint32_t(std::strlen(sfrMsg)));
    std::memcpy(const_cast<uint8_t *>(reinterpret_cast<const volatile uint8_t *>(owner.mem.uc)) + kSfrOffset + 4,
                sfrMsg, std::strlen(sfrMsg) + 1);

    owner.injectSessionError = true;
    uint32_t idx = 0, cap = 0; uint8_t *cpu = nullptr;
    assert(enc.acquireInput(idx, cpu, cap) == 0);
    assert(enc.submitInput(idx, 42) == 0);
    assert(enc.pump() == kErrHfi);
    assert(enc.stats.error == kErrHfi);
    bool sawDbgNote = false, sawSfrNote = false;
    for (const auto &line : owner.hw.notes) {
      if (line.find("V11 enc fw-dbg") != std::string::npos && line.find(dbgMsg) != std::string::npos) sawDbgNote = true;
      if (line.find("V11 enc SFR") != std::string::npos && line.find(sfrMsg) != std::string::npos) sawSfrNote = true;
    }
    assert(sawDbgNote && sawSfrNote);
  }

  // 3. Out-of-bounds FBD offset rejected before memory access.
  {
    MockOwner<MockHw<false>> owner;
    Layout layout;
    EncSession<MockOwner<MockHw<false>>> enc(owner, layout);
    EncParams p; p.width = 320; p.height = 240;
    assert(enc.start(0x56360004u, p) == 0);
    owner.injectBadBsOffset = true;
    uint32_t idx = 0, cap = 0; uint8_t *cpu = nullptr;
    assert(enc.acquireInput(idx, cpu, cap) == 0);
    assert(enc.submitInput(idx, 43) == 0);
    assert(enc.pump() == kErrHfi);
  }

  // 4. Watchdog interrupt fails closed.
  {
    MockOwner<MockHw<false>> owner;
    Layout layout;
    EncSession<MockOwner<MockHw<false>>> enc(owner, layout);
    EncParams p; p.width = 320; p.height = 240;
    assert(enc.start(0x56360005u, p) == 0);
    owner.ops.intrStatus = 1u << 3;
    assert(enc.pump() == kErrWatchdog);
  }

  // 5. Shutdown STOP timeout fails closed.
  {
    MockOwner<MockHw<false>> owner;
    Layout layout;
    EncSession<MockOwner<MockHw<false>>> enc(owner, layout);
    EncParams p; p.width = 320; p.height = 240;
    assert(enc.start(0x56360006u, p) == 0);
    owner.autoRespondStop = false;
    assert(enc.shutdown() == kErrHfiTimeout);
  }

  // 6. Idle 0-frame session (rawQueued == 0) tolerates STOP error and finishes CLOSE cleanly (no global quarantine).
  {
    MockOwner<MockHw<false>> owner;
    Layout layout;
    EncSession<MockOwner<MockHw<false>>> enc(owner, layout);
    EncParams p; p.width = 320; p.height = 240;
    assert(enc.start(0x56360007u, p) == 0);
    assert(enc.stats.rawQueued == 0);
    owner.failStopOnce = true;
    assert(enc.shutdown() == 0);
    assert(enc.stats.stopRawAck && enc.stats.stopBsAck && enc.stats.closeAck && enc.stats.error == 0);
  }

  // 7. Software progress deadline in pump(): idle stays UINT64_MAX; silent firmware stall fails closed at 5 s.
  {
    MockOwner<MockHw<false>> owner;
    Layout layout;
    EncSession<MockOwner<MockHw<false>>> enc(owner, layout);
    EncParams p; p.width = 320; p.height = 240;
    assert(enc.start(0x56360008u, p) == 0);
    assert(enc.deadlineUs() == UINT64_MAX);
    owner.hw.now += 10000000ull;
    assert(enc.pump() == 0);

    uint32_t idx = 0, cap = 0; uint8_t *cpu = nullptr;
    owner.autoRespondRaw = false;
    assert(enc.acquireInput(idx, cpu, cap) == 0);
    assert(enc.submitInput(idx, 55, false, 0, -1, 0x16020901u) == 0);
    bool sawColorProp = false;
    for (const auto &pkt : owner.seen) {
      if (pkt.type == enc_hfi::kPropSignalColorInfo && pkt.words.size() == 1 && pkt.words[0] == 0x16020901u)
        sawColorProp = true;
    }
    assert(sawColorProp);
    // Firmware silent: input slot is held and pendingOutputs == 1.
    const uint64_t dl = enc.deadlineUs();
    assert(dl != UINT64_MAX && dl == owner.hw.now + enc_hfi::kProgressTimeoutMs * 1000ull);
    owner.hw.now = dl - 1;
    assert(enc.pump() == 0);
    owner.hw.now = dl;
    assert(enc.pump() == kErrHfiTimeout);
    assert(enc.stats.error == kErrHfiTimeout);
  }
  {
    // Completing rawDone + bsDone returns deadlineUs() to UINT64_MAX.
    MockOwner<MockHw<false>> owner;
    Layout layout;
    EncSession<MockOwner<MockHw<false>>> enc(owner, layout);
    EncParams p; p.width = 320; p.height = 240;
    assert(enc.start(0x56360009u, p) == 0);
    uint32_t idx = 0, cap = 0; uint8_t *cpu = nullptr;
    assert(enc.acquireInput(idx, cpu, cap) == 0);
    assert(enc.submitInput(idx, 56) == 0);
    assert(enc.pump() == 0);
    assert(enc.deadlineUs() == UINT64_MAX);
  }
  std::printf("enc_host: backpressure & fail-closed error paths PASS\n");
}

void testV11DecodeToEncodeDynamicArenaLifecycle()
{
  // Regression for v0.6.1 V11 dynamic session arena + L1[1] zero-copy lifecycle:
  // 5 consecutive decode sessions (1080p60 HEVC, 4K60 HEVC10, 4K30 AV1, 8K30 HEVC, 8K30 HEVC10)
  // allocating/unmapping/releasing dynamic arenas and L1[1] slots -> immediate 1080p30 H.264 encode
  // -> immediate 1080p30 H.264 loopback decode on the same resident SMMU table pool.
  const uint64_t basePa = kXnuDramBase + (16ull << 20);
  std::vector<uint64_t> tableBuf(vsmmu::kMaxSessionTablePages * 512, 0);
  vsmmu::Tables t{tableBuf.data(), basePa + (32ull << 20), vsmmu::kMaxSessionTablePages, 0};
  std::vector<uint64_t> ucPages(vsmmu::kUcPages);
  for (unsigned i = 0; i < vsmmu::kUcPages; ++i) ucPages[i] = basePa + 4096ull * i;
  assert(vsmmu::build(t, ucPages.data(), vsmmu::kUcPages, basePa + (16ull << 20)));

  struct DecSpec { caps::CodecId codec; uint32_t w, h, depth; };
  const DecSpec decSpecs[] = {
    {caps::CodecId::Hevc, 1920, 1080, 8},
    {caps::CodecId::Hevc, 3840, 2160, 10},
    {caps::CodecId::Av1,  3840, 2160, 8},
    {caps::CodecId::Hevc, 7680, 4320, 8},
    {caps::CodecId::Hevc, 7680, 4320, 10},
  };
  for (unsigned s = 0; s < sizeof(decSpecs) / sizeof(decSpecs[0]); ++s) {
    Layout decLayout;
    assert(decLayout.initCodec(decSpecs[s].codec, decSpecs[s].w, decSpecs[s].h, decSpecs[s].depth));
    const uint32_t span = decLayout.arenaBytes();
    assert(span != 0 && span <= kArenaBytes);
    std::vector<uint64_t> arenaPages(span / 4096u);
    for (size_t i = 0; i < arenaPages.size(); ++i) arenaPages[i] = basePa + (64ull << 20) + 4096ull * i;
    assert(buildArena(t, decLayout, arenaPages.data(), span));
    const uint32_t zcIova = vsmmu::kZeroCopyBase + (s * 4u) * 4096u;
    for (unsigned p = 0; p < 4u; ++p) assert(vsmmu::map(t, zcIova + 4096u * p, basePa + (48ull << 20) + 4096ull * p));
    for (unsigned p = 0; p < 4u; ++p) assert(vsmmu::walk(t, zcIova + 4096u * p) == basePa + (48ull << 20) + 4096ull * p);
    vsmmu::unmap(t, zcIova, 4u);
    for (unsigned p = 0; p < 4u; ++p) assert(vsmmu::walk(t, zcIova + 4096u * p) == 0);
    clearArena(t);
    assert(vsmmu::walk(t, kArenaBase) == 0);
  }

  EncGeometry eg;
  assert(eg.configure(1920, 1080, false, false));
  Layout encLayout;
  assert(populateEncLayout(encLayout, eg));
  const uint32_t encSpan = encLayout.arenaBytes();
  assert(encSpan != 0 && encSpan <= kAvcArenaBytes);
  std::vector<uint64_t> encPages(encSpan / 4096u);
  for (size_t i = 0; i < encPages.size(); ++i) encPages[i] = basePa + (64ull << 20) + 4096ull * i;
  assert(buildArena(t, encLayout, encPages.data(), encSpan));
  for (unsigned i = 0; i < encLayout.used; ++i) {
    const Buffer &b = encLayout.buf[i];
    assert(vsmmu::walk(t, b.iova()) == encPages[b.off / 4096u]);
  }
  assert(vsmmu::walk(t, kIovaBase) == ucPages[0]);
  clearArena(t);
  assert(vsmmu::walk(t, kArenaBase) == 0);

  Layout lbLayout;
  assert(lbLayout.initCodec(caps::CodecId::Avc, 1920, 1080, 8));
  const uint32_t lbSpan = lbLayout.arenaBytes();
  std::vector<uint64_t> lbPages(lbSpan / 4096u);
  for (size_t i = 0; i < lbPages.size(); ++i) lbPages[i] = basePa + (64ull << 20) + 4096ull * i;
  assert(buildArena(t, lbLayout, lbPages.data(), lbSpan));
  assert(vsmmu::walk(t, kIovaBase) == ucPages[0]);
  clearArena(t);
  std::printf("enc_host: V11 5x decode->encode->loopback dynamic arena lifecycle PASS\n");
}

} // namespace

int main()
{
  testGeometryAndArena();
  testScriptedEncodeSession<MockHw<false>>(false);
  testScriptedEncodeSession<MockHwCached>(true);
  testScriptedHevcSession();
  testScriptedHevc10Session();
  testVgaPrepare();
  testDebugSnapshots();
  testSubpacketSizeWraparound();
  testSubpacketCountUnderrun();
  testBackpressureAndErrorPaths();
  testV11DecodeToEncodeDynamicArenaLifecycle();
  {
    MockOwner<MockHw<false>> owner;
    owner.dma.arena = nullptr;
    Layout layout;
    EncSession<MockOwner<MockHw<false>>> enc(owner, layout);
    enc.arena = owner.arenaBuf.data();
    EncParams p{};
    p.width = 320; p.height = 240; p.fps = 30; p.bitrate = 4000000;
    p.profile = 4; p.level = 9; p.gopFrames = 59; p.cabac = 1;
    assert(enc.start(0x5636e001u, p) == 0);
    uint32_t idx = 0, cap = 0; uint8_t *dst = nullptr;
    assert(enc.acquireInput(idx, dst, cap) == 0 && dst >= owner.arenaBuf.data());
    assert(enc.submitInput(idx, 9001) == 0);
    assert(enc.pump() == 0);
    EncOutput out;
    assert(enc.popOutput(out) && enc.releaseOutput(out.index) == 0);
    assert(enc.shutdown() == 0);
    // Null arena fails closed instead of dereferencing nullptr, and shutdown(true) recovers the HFI session
    // cleanly without quarantining the VPU core.
    enc.arena = nullptr;
    assert(enc.acquireInput(idx, dst, cap) == kErrNoMemory);
    assert(enc.sessionRecoverable());
    assert(enc.shutdown(true) == 0 && enc.stats.closeAck);
    std::printf("enc_host: multi-session EncSession::arena PASS\n");
  }
  {
    // Regression for V11 chunked per-slot backing (arena == nullptr, per-slot b.cpu + custom sliceBase):
    // piano_video_native_enc_prepare() pre-populates Layout, assigns sliceBase, and attaches b.cpu only on
    // RAW + BITSTREAM slots before calling EncSession::start(). EncSession::start() MUST preserve b.cpu and
    // sliceBase so acquireInput() succeeds and HFI buffer packets carry sliceBase + off IOVAs.
    MockOwner<MockHw<false>> owner;
    owner.dma.arena = nullptr;
    Layout layout;
    EncParams p{};
    p.width = 1280; p.height = 720; p.fps = 30; p.bitrate = 4000000;
    p.profile = 4; p.level = 11; p.gopFrames = 59; p.cabac = 1;
    EncGeometry prepGeom;
    assert(prepGeom.configure(p.width, p.height, p.stage1, false, p.hevc, p.bitDepth));
    assert(populateEncLayout(layout, prepGeom));
    const uint32_t sliceBase = kArenaBase + (64u << 20);
    layout.setArenaBase(sliceBase);
    std::vector<std::vector<uint8_t>> slotMems(layout.used);
    for (unsigned k = 0; k < layout.used; ++k) {
      Buffer &b = layout.buf[k];
      if (b.type == Raw || b.type == Bitstream) {
        slotMems[k].assign((b.capacity + 4095u) & ~4095u, 0);
        b.cpu = slotMems[k].data();
      }
    }
    assert(encLayoutMatches(layout, prepGeom));

    // Disable autoRespondRaw so MockOwner doesn't index owner.arenaBuf with shifted sliceBase.
    owner.autoRespondRaw = false;
    EncSession<MockOwner<MockHw<false>>> enc(owner, layout);
    enc.arena = nullptr;
    assert(enc.start(0x5636e002u, p) == 0);
    for (unsigned k = 0; k < layout.used; ++k) {
      const Buffer &b = layout.buf[k];
      assert(b.arenaBase == sliceBase);
      if (b.type == Raw || b.type == Bitstream)
        assert(b.cpu == slotMems[k].data());
    }
    uint32_t idx = 0, cap = 0; uint8_t *dst = nullptr;
    assert(enc.acquireInput(idx, dst, cap) == 0 && dst == layout.find(Raw, idx)->cpu);
    memset(dst, 0x5a, enc.geom.raw);
    assert(enc.submitInput(idx, 9101) == 0);
    bool sawSliceRawIova = false;
    for (const auto &pkt : owner.seen) {
      if (pkt.type == enc_hfi::kCmdBuffer && pkt.port == enc_hfi::kPortRaw && pkt.words.size() == 16)
        sawSliceRawIova |= (pkt.words[2] == sliceBase + layout.find(Raw, idx)->off);
    }
    assert(sawSliceRawIova);

    // Inject a recoverable firmware session error and verify shutdown(true) tolerates STOP SESSION_ERROR
    // and completes HFI_CMD_CLOSE cleanly without marking coreFatal.
    owner.pushMsg(0x5636e002u, 0x04000002u, enc_hfi::kFwError, enc_hfi::kPortRaw, enc_hfi::kPayloadNone, nullptr, 0);
    assert(enc.pump() == kErrHfi);
    assert(enc.sessionRecoverable() && !enc.coreFatal);
    owner.failStopOnce = true;
    assert(enc.shutdown(true) == 0);
    assert(enc.stats.stopRawAck && enc.stats.stopBsAck && enc.stats.closeAck && !enc.coreFatal);
    std::printf("enc_host: V11 pre-populated per-slot b.cpu preservation & recoverable shutdown PASS\n");
  }
  {
    // Round-1/Round-2 hardening regressions:
    // 1. encLayoutMatches() strictly validates arenaBase != 0, 16 KiB monotonic offsets + guard pages,
    //    extIova == 0, and exact layout.bytes.
    EncGeometry g720;
    assert(g720.configure(1280, 720, false, false));
    Layout validLayout;
    assert(populateEncLayout(validLayout, g720));
    assert(encLayoutMatches(validLayout, g720));
    assert(!encLayoutMatches(validLayout, g720, true));
    {
      Layout zeroBase = validLayout;
      zeroBase.setArenaBase(0);
      assert(!encLayoutMatches(zeroBase, g720));
    }
    {
      Layout overlap = validLayout;
      overlap.buf[1].off = overlap.buf[0].off; // violates monotonic 16 KiB + guard offset
      assert(!encLayoutMatches(overlap, g720));
    }
    {
      Layout noGuard = validLayout;
      noGuard.bytes -= 4096u; // shrinks final guard page from layout.bytes
      assert(!encLayoutMatches(noGuard, g720));
    }
    {
      Layout extSet = validLayout;
      extSet.buf[6].extIova = kArenaBase + 0x10000u;
      assert(!encLayoutMatches(extSet, g720));
    }

    // 2. Multi-session lockedSendFn + txScratch + lockedDiagFn + lockedFaultFn + chunkedBacking + CMDQ ring wrap:
    //    - txDebugConfig() routes through lockedSendFn & txScratch without touching owner.tx or owner.ids;
    //    - waitCmdqDrained() handles CMDQ ring wraparound AND concurrent writes advancing wrNow > after;
    //    - dumpFwDiag() invokes lockedDiagFn when set, and is a safe no-op when lockedSendFn is set without lockedDiagFn;
    //    - chunkedBacking refuses fallback to owner.dma.arena when b.cpu == nullptr;
    //    - start() refuses to wipe a mismatched pre-populated/chunked layout (fails with kErrHfi);
    //    - kHfiFwSystemError records kErrSysError, sets coreFatal, and disables sessionRecoverable().
    struct MultiCtx {
      MockOwner<MockHw<false>> *owner = nullptr;
      unsigned sendCount = 0, dbgSendCount = 0, diagCount = 0, faultChecks = 0;
      int injectedFault = 0;
      bool wrapAndConcurrentWriteOnOpen = false;
    } mctx;

    MockOwner<MockHw<false>> owner;
    mctx.owner = &owner;
    mctx.wrapAndConcurrentWriteOnOpen = true;
    // Seed owner.tx with poison sentinel and owner.ids with fixed values to prove multi-session callbacks never touch them.
    for (unsigned i = 0; i < hfi::kBufferWords; ++i) owner.tx[i] = 0xdeadbeefu;
    owner.ids.header = 77u;
    owner.ids.packet = 88u;

    // Position CMDQ near the ring wrap boundary so OPEN wraps around kHfiQueueBytes/4.
    const uint32_t cmdQh = hfi::qhdr(hfi::kCmdq);
    const uint32_t qwords = kHfiQueueBytes / 4u;
    owner.mem.st(cmdQh + hfi::kQRead, qwords - 6u);
    owner.mem.st(cmdQh + hfi::kQWrite, qwords - 6u);

    Layout mLayout;
    assert(populateEncLayout(mLayout, g720));
    mLayout.setArenaBase(kArenaBase + (32u << 20));
    std::vector<std::vector<uint8_t>> mSlots(mLayout.used);
    for (unsigned k = 0; k < mLayout.used; ++k) {
      Buffer &b = mLayout.buf[k];
      if (b.type == Raw || b.type == Bitstream) {
        mSlots[k].assign((b.capacity + 4095u) & ~4095u, 0);
        b.cpu = mSlots[k].data();
      }
    }
    uint32_t scratchTx[hfi::kBufferWords] = {};
    uint32_t scratchRx[hfi::kBufferWords] = {};
    EncSession<MockOwner<MockHw<false>>> menc(owner, mLayout);
    menc.txScratch = scratchTx;
    menc.rxScratch = scratchRx;
    menc.chunkedBacking = true;
    menc.demuxCtx = &mctx;
    menc.lockedSendFn = [](void *ctx, uint32_t, uint32_t *pkt, uint32_t bytes, const char *what,
                           uint32_t *beforeW, uint32_t *afterW) -> int {
      auto *c = static_cast<MultiCtx *>(ctx);
      auto &o = *c->owner;
      ++c->sendCount;
      if (what && std::strcmp(what, "V11-enc-dbg") == 0) ++c->dbgSendCount;
      const uint32_t qh = hfi::qhdr(hfi::kCmdq);
      if (beforeW) *beforeW = o.mem.ld(qh + hfi::kQWrite);
      if (hfi::write(o.mem, hfi::kCmdq, pkt, bytes, [&] { o.hw.barrier(); })) return kErrHfi;
      const uint32_t wAfter = o.mem.ld(qh + hfi::kQWrite);
      if (afterW) *afterW = wAfter;
      const uint32_t firstSubType = pkt[kHfiHeaderBytes / 4u + 1u];
      if (c->wrapAndConcurrentWriteOnOpen && firstSubType == enc_hfi::kCmdOpen) {
        // Simulate firmware draining up to wAfter while another concurrent session appends a dummy packet after wAfter!
        o.ring();
        uint32_t extraPkt[32] = {};
        hfi::Ids extraIds{};
        const uint32_t dummy = 1u;
        hfi::begin(extraPkt, 0x99990001u, extraIds);
        hfi::add(extraPkt, enc_hfi::kPropStage, 0, enc_hfi::kPayloadU32, &dummy, 1, extraIds, enc_hfi::kPortNone);
        assert(hfi::write(o.mem, hfi::kCmdq, extraPkt, extraPkt[0], [] {}) == 0);
        // Leave extraPkt unread in CMDQ during waitCmdqDrained() to verify lastOff >= unread succeeds immediately!
        return 0;
      }
      // Drain any prior unread dummy packet before ringing normal commands.
      o.ring();
      return 0;
    };
    menc.demuxReadFn = [](void *ctx, uint32_t, uint32_t *out, uint32_t capBytes, uint32_t *outBytes) -> int {
      auto *c = static_cast<MultiCtx *>(ctx);
      return hfi::read(c->owner->mem, hfi::kMsgq, out, capBytes, outBytes, [] {});
    };
    menc.lockedDiagFn = [](void *ctx, uint32_t) { ++static_cast<MultiCtx *>(ctx)->diagCount; };
    menc.lockedFaultFn = [](void *ctx) -> int {
      auto *c = static_cast<MultiCtx *>(ctx);
      ++c->faultChecks;
      return c->injectedFault;
    };

    EncParams mp{};
    mp.width = 1280; mp.height = 720; mp.fps = 30; mp.bitrate = 4000000;
    mp.profile = 4; mp.level = 11; mp.gopFrames = 59; mp.cabac = 1;
    owner.autoRespondRaw = false;
    assert(menc.start(0x5636e010u, mp) == 0);
    assert(mctx.dbgSendCount == 1u && mctx.sendCount > 10u && mctx.faultChecks > 0u);
    assert(owner.ids.header == 77u && owner.ids.packet == 88u);
    for (unsigned i = 0; i < hfi::kBufferWords; ++i) assert(owner.tx[i] == 0xdeadbeefu);

    // chunkedBacking=true MUST NOT fall back to owner.dma.arena (which is non-null!) when a RAW slot has b.cpu == nullptr.
    assert(owner.dma.arena != nullptr);
    Buffer *raw0 = mLayout.find(Raw, 0);
    assert(raw0 && raw0->cpu != nullptr);
    volatile uint8_t *savedCpu = raw0->cpu;
    raw0->cpu = nullptr;
    uint32_t aIdx = 0, aCap = 0; uint8_t *aPtr = nullptr;
    assert(menc.acquireInput(aIdx, aPtr, aCap) == kErrNoMemory);
    assert(mctx.diagCount == 1u); // fail() routed through lockedDiagFn
    raw0->cpu = savedCpu;

    // Verify dumpFwDiag() is a no-op when lockedSendFn is active without lockedDiagFn (never racing unlocked on Q2).
    menc.lockedDiagFn = nullptr;
    const size_t notesBefore = owner.hw.notes.size();
    menc.dumpFwDiag();
    assert(owner.hw.notes.size() == notesBefore);

    // Verify kHfiFwSystemError records kErrSysError (not kErrHfi) and marks coreFatal / !sessionRecoverable().
    MockOwner<MockHw<false>> sysOwner;
    Layout sysLayout;
    EncSession<MockOwner<MockHw<false>>> sysEnc(sysOwner, sysLayout);
    EncParams sp{}; sp.width = 320; sp.height = 240;
    assert(sysEnc.start(0x5636e011u, sp) == 0);
    sysOwner.pushMsg(0, 0x05000001u, kHfiFwSystemError, enc_hfi::kPortNone, enc_hfi::kPayloadNone, nullptr, 0);
    assert(sysEnc.pump() == kErrSysError);
    assert(sysEnc.stats.error == kErrSysError && sysEnc.coreFatal && !sysEnc.sessionRecoverable());

    // Verify start() rejects mismatched pre-populated/chunked layout with kErrHfi instead of wiping b.cpu via populateEncLayout().
    Layout mismatchLayout = mLayout;
    volatile uint8_t *sentinelCpu = mismatchLayout.find(Raw, 0)->cpu;
    EncSession<MockOwner<MockHw<false>>> badStartEnc(sysOwner, mismatchLayout);
    badStartEnc.chunkedBacking = true;
    assert(badStartEnc.start(0x5636e012u, sp) == kErrHfi); // sp is 320x240, mismatchLayout is 1280x720
    assert(mismatchLayout.find(Raw, 0)->cpu == sentinelCpu); // b.cpu preserved!
    std::printf("enc_host: multi-session lock/scratch/ring-wrap/chunked/sys-error regressions PASS\n");
  }
  std::printf("enc_host: ALL PASS\n");
  return 0;
}
