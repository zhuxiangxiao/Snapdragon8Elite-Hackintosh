// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host tests of PianoBluetooth's portable code:
//   GeniUart.h  what level 1 loads and when (GCC/TLMM always; the wrapper and SE6 only with all five branches running, never a FIFO
//               window; the SMMU stream scan), the decoders (RCG and DFS rates, FIFO geometry, serial clock), the clock plan for
//               115200 and 3.2 Mbit/s on both QUP generations, the UART set-up plan, FIFO word packing and the RX status decode
//   HciH4.h     the encoder and the byte-stream decoder (split packets, IBS bytes between packets, resynchronisation, oversized);
//               the LE event mask patcher (bluetoothd's own command order, split at every offset, look-alike ACL payload, switch)
//   QcaCodec.h  the commands' bytes, the reply parsers, the file names, the NVM tag patcher and its bounds, the download plan, and
//               the whole set-up sequence against a simulated controller, with faults (no answer at the new speed, a missing board
//               NVM, no NVM at all, a hardware error during the download, a failing reset, a malformed version, a stop request)
//   c++ -std=c++20 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -I.. bt_host.cpp -o /tmp/bt_host && /tmp/bt_host
#include "BtUartRing.h"
#include "ErhaiBtHciShim.h"
#include "GeniUart.h"
#include "HciH4.h"
#include "QcaCodec.h"
#include "QcaSim.h"
#include <cstdio>
#include <cstring>
#include <deque>
#include <map>
#include <string>
#include <vector>

using namespace pianobt;
using namespace pianobt::sim;
static int failures;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

// ------------------------------------------------------------------------------------------------------------ the MMIO model
struct Soc {
  std::map<uint64_t, uint32_t> regs;
  std::vector<uint64_t> loads;
  uint32_t load(uint64_t pa)
  {
    loads.push_back(pa);
    auto it = regs.find(pa);
    return it == regs.end() ? 0 : it->second;
  }
  unsigned in(uint64_t base, uint64_t bytes) const
  {
    unsigned n = 0;
    for (uint64_t pa : loads) n += pa >= base && pa < base + bytes;
    return n;
  }
  void clocks(bool on, bool ahbHwGated = false)
  {
    regs[kGcc + kGccQup2Vote] = on ? kVoteBits : 0;
    for (const Branch &b : kBranches) {
      uint32_t v = on ? 1u : kCbcrClkOff;
      if (ahbHwGated && b.hwcg) v = kCbcrClkOff | kCbcrHwCtl | 1u;
      regs[kGcc + b.cbcr] = v;
    }
  }
};
static auto loader(Soc &s)
{
  return [&s](uint64_t pa) { return s.load(pa); };
}

static void testSurveyGates()
{
  Soc s;
  s.clocks(false);
  Clocks c = surveyClocks(loader(s), false);
  CHECK(!c.seOn);
  Pins p = surveyPins(loader(s));
  Se se = surveySe(c, true, loader(s));
  CHECK(!se.read);
  CHECK(s.in(kSe6, kSe6Bytes) == 0);
  CHECK(s.in(kQup2, kQup2Bytes) == 0);
  CHECK(s.in(kTlmm, 0x200000) == 2 * kPinCount);
  for (uint64_t pa : s.loads) CHECK((pa >= kGcc && pa < kGcc + 0x100000) || (pa >= kTlmm && pa < kTlmm + 0x200000));
  (void)p;

  // Hardware-gated AHB branches: not running by default, running with the hwcg rule (their vote bits are set).
  s.loads.clear();
  s.clocks(true, true);
  c = surveyClocks(loader(s), false);
  CHECK(!c.on[kBrMAhb] && !c.on[kBrSAhb] && c.on[kBrS6] && !c.seOn);
  c = surveyClocks(loader(s), true);
  CHECK(c.on[kBrMAhb] && c.on[kBrSAhb] && c.seOn);
  s.regs[kGcc + kGccQup2Vote] = kVoteBits & ~kVoteMAhb;   // not voted: hardware gating alone does not count
  c = surveyClocks(loader(s), true);
  CHECK(!c.on[kBrMAhb] && !c.seOn);

  // All on: the SE is read, the FIFO windows never.
  s.loads.clear();
  s.clocks(true);
  s.regs[kQup2 + kQupHwVersion] = 0x30090000;
  s.regs[kSe6 + kFwRevision] = 0x0204;
  s.regs[kSe6 + kHwParam0] = 0x20100000;   // 32-bit words, depth 16
  c = surveyClocks(loader(s), false);
  CHECK(c.seOn);
  se = surveySe(c, true, loader(s));
  CHECK(se.read);
  CHECK(decodeFwRevision(se.fwRevision).protocol == kProtoUart && decodeFwRevision(se.fwRevision).version == 4);
  CHECK(s.in(kSe6 + kTxFifo, kTxFifoStatus - kTxFifo) == 0);
  CHECK(s.in(kQup2, kQup2Bytes) == 1);
  for (uint32_t off : kSeSurveyOffsets) CHECK(!inFifoWindow(off));
  // Not wanted (piano-bt-se=0): nothing of the SE.
  s.loads.clear();
  se = surveySe(c, false, loader(s));
  CHECK(!se.read && s.in(kSe6, kSe6Bytes) == 0);
}

static void testDecoders()
{
  // 7.3728 MHz: GPLL0 even (300 MHz) x 384 / 15625, half divider field 1 (divide by 1), dual-edge M/N mode.
  const uint32_t cfg = (6u << 8) | (2u << 12) | 1u, m = 384, n = ~(15625u - 384u);
  CHECK(rcgRate(cfg, m, n) == 7372800);
  CHECK(rcgRate((6u << 8) | (2u << 12) | 1u, 64, ~(375u - 64u)) == 51200000);
  CHECK(rcgRate(0, 0, 0) == 19200000);                         // TCXO, no divider
  CHECK(rcgRate((1u << 8) | 11u, 0, 0) == 100000000);          // GPLL0 / 6 (field 2 x 6 - 1)
  CHECK(rcgRate(2u << 8, 0, 0) == 0);                          // GPLL7: unknown rate
  CHECK(rcgRate((6u << 8) | (2u << 12), 0, 0) == 0);           // M/N mode with M = 0
  // DFS: levels read only when enabled.
  Soc s;
  s.clocks(false);
  const uint64_t r = kGcc + kGccS6Rcg;
  s.regs[r + kRcgDfsCmd] = 1u | (3u << 1);
  s.regs[r + kRcgDfsPerf + 0] = cfg;
  s.regs[r + kRcgDfsM + 0] = m;
  s.regs[r + kRcgDfsN + 0] = n;
  s.regs[r + kRcgDfsPerf + 4] = (6u << 8) | (2u << 12) | 1u;
  s.regs[r + kRcgDfsM + 4] = 64;
  s.regs[r + kRcgDfsN + 4] = ~(375u - 64u);
  Clocks c = surveyClocks(loader(s), false);
  CHECK(c.dfs && c.dfsLevel == 3 && c.dfsHz[0] == 7372800 && c.dfsHz[1] == 51200000);
  uint32_t levels[16];
  CHECK(clockLevels(c, levels, 16) == 8);                      // levels 2..7 are TCXO (all-zero registers): 19.2 MHz
  s.regs[r + kRcgDfsCmd] = 0;
  s.loads.clear();
  c = surveyClocks(loader(s), false);
  CHECK(!c.dfs && s.in(r + kRcgDfsPerf, 0x80) == 0);
  CHECK(clockLevels(c, levels, 16) == 16 && levels[0] == 7372800 && levels[6] == 51200000);
  // FIFO geometry: the 6-bit depth before QUP 3.10, the 8-bit one from it on.
  CHECK(decodeFifo(0x20400000, 0x30090000).depth == 0 && decodeFifo(0x20400000, 0x300a0000).depth == 64);
  CHECK(decodeFifo(0x20100000, 0x20050000).depth == 16 && decodeFifo(0x20100000, 0x20050000).widthBits == 32);
  CHECK(decodeSerClk(1u | (4u << 4)).enabled && decodeSerClk(1u | (4u << 4)).divider == 4);
  CHECK(sampling(0x20050000) == 16 && sampling(0x20040000) == 32);
  Se se;
  se.qupVersion = 0x30090000;
  se.mClk = 1u | (4u << 4);
  CHECK(seBaud(se, 7372800) == 115200);
  // Pins: the DT's states.
  CHECK(pinAsDt(kPins[kPinTx], decodePin((1u << 2) | 3u, 0)));
  CHECK(!pinAsDt(kPins[kPinTx], decodePin(0, 0)));
  CHECK(pinAsDt(kPins[kPinWlanEn], decodePin(0x201, 0)));
}

static void testSmmu()
{
  Soc s;
  s.regs[kSmmu + 0x20] = 4;            // 4 stream-match groups
  s.regs[kSmmu + 0x24] = 0x60000053;   // 83 banks, 128 pages
  auto rd = [&](uint32_t off) { return s.load(kSmmu + off); };
  SmmuStream m = surveySmmu(kStreamQup2, rd);
  CHECK(!m.error && m.count == 0 && m.banks == 83 && m.pages == 128);
  s.regs[kSmmu + 0x800 + 4] = 0x80000000u | kStreamQup2;
  s.regs[kSmmu + 0xc00 + 4] = 1u << 16;   // bypass
  s.regs[kSmmu + 0x800 + 8] = 0x80000000u | (0x3u << 16) | 0x420;   // a masked group covering 0x420..0x423
  s.regs[kSmmu + 0xc00 + 8] = 5;          // translate through bank 5
  s.regs[kSmmu + (128 + 5) * 4096] = 1;   // its SCTLR: translation on
  m = surveySmmu(kStreamQup2, rd);
  CHECK(m.count == 2 && m.found[0].group == 1 && ((m.found[0].s2cr >> 16) & 3) == 1);
  CHECK(m.found[1].group == 2 && m.found[1].sctlr == 1);
  s.regs[kSmmu + 0x24] = 0x80000053;      // unsupported geometry
  CHECK(surveySmmu(kStreamQup2, rd).error != nullptr);
}

static void testClockPlan()
{
  const ClockPlan a = planClock(115200, 0x30090000, kS6Rates, kS6RateCount);
  CHECK(a.ok && a.sampling == 16 && a.sourceHz == 7372800 && a.divider == 4 && a.baud == 115200 && a.errorPpm == 0);
  CHECK(a.serClkCfg == (1u | (4u << 4)) && a.level == 0);
  const ClockPlan b = planClock(3200000, 0x30090000, kS6Rates, kS6RateCount);
  CHECK(b.ok && b.sourceHz == 51200000 && b.divider == 1 && b.baud == 3200000 && b.level == 6);
  const ClockPlan c = planClock(115200, 0x20040000, kS6Rates, kS6RateCount);   // an older QUP: 32 samples a bit
  CHECK(c.ok && c.sampling == 32 && c.sourceHz == 7372800 && c.divider == 2);
  const ClockPlan d = planClock(3200000, 0x20040000, kS6Rates, kS6RateCount);
  CHECK(d.ok && d.sourceHz == 102400000 && d.divider == 1);
  const uint32_t fast[1] = {128000000};
  CHECK(!planClock(300, 0x30090000, fast, 1).ok);   // 128 MHz / 4800 Hz needs a divider above 4095
  CHECK(!planClock(115200, 0x30090000, fast, 0).ok);
  const ClockPlan e = planClock(1000000, 0x30090000, kS6Rates, kS6RateCount);
  CHECK(e.ok && e.baud == 1000000 && e.errorPpm == 0);
}

static void testUartPlan()
{
  const Packing k = uartPacking();
  CHECK(k.cfg0 == 0x4380e && k.cfg1 == 0xc3e0e && k.byteGran == 0);
  UartOptions o;
  UartPlan p = planUart(o, 0x30090000, 16, kS6Rates, kS6RateCount);
  CHECK(p.ok && p.count > 20);
  auto value = [&](uint32_t off) -> long long {
    for (unsigned i = 0; i < p.count; ++i)
      if (p.writes[i].offset == off) return p.writes[i].value;
    return -1;
  };
  for (unsigned i = 0; i < p.count; ++i) CHECK(!inFifoWindow(p.writes[i].offset));
  CHECK(value(kUartTxTransCfg) == 0 && value(kUartManualRfr) == -1 && value(kRxRfrWatermark) == 14);
  CHECK(value(kSerMClkCfg) == (1 | (4 << 4)) && value(kClkSel) == 0 && value(kSeIrqEn) == 0 && value(kDmaModeEn) == 0);
  CHECK(value(kUartTxWordLen) == 8 && value(kUartTxStopBits) == 0 && value(kUartLoopback) == 0 && value(kUartRxStale) == 160);
  CHECK(planOrs(kCgcCtrl) && planOrs(kMIrqEn) && !planOrs(kUartTxTransCfg));
  o.hwFlow = false;
  o.loopback = true;
  o.baud = 3200000;
  p = planUart(o, 0x30090000, 16, kS6Rates, kS6RateCount);
  CHECK(p.ok && value(kUartTxTransCfg) == kUartCtsMask && value(kUartLoopback) == 3 && value(kClkSel) == 6);
  CHECK(!planUart(o, 0x30090000, 2, kS6Rates, kS6RateCount).ok);
  // FIFO words and the RX status.
  const uint8_t bytes[5] = {0x04, 0x0e, 0x04, 0x01, 0x99};
  CHECK(packWord(bytes, 4) == 0x01040e04 && packWord(bytes + 4, 1) == 0x99);
  uint8_t back[4] = {};
  CHECK(unpackWord(0x01040e04, back, 4) == 4 && back[0] == 0x04 && back[3] == 0x01);
  RxStatus rs = decodeRxStatus(kRxLast | (2u << kRxLastValidShift) | 3);
  CHECK(rs.words == 3 && rs.last && rs.lastBytes == 2 && rxBytes(rs) == 10);
  rs = decodeRxStatus(kRxLast | 2);
  CHECK(rs.lastBytes == 4 && rxBytes(rs) == 8);
  CHECK(rxBytes(decodeRxStatus(5)) == 20 && rxBytes(decodeRxStatus(0)) == 0);
}

// -------------------------------------------------------------------------------------------------------------- H4
struct Seen {
  std::vector<std::pair<uint8_t, std::vector<uint8_t>>> packets;
  std::vector<uint8_t> ibs;
};
static auto sinkFor(Seen &seen)
{
  return [&seen](uint8_t type, const uint8_t *p, size_t n) {
    if (!p) seen.ibs.push_back(type);
    else seen.packets.push_back({type, std::vector<uint8_t>(p, p + n)});
  };
}

static void testH4()
{
  uint8_t f[16];
  const uint8_t sub = 0x19;
  CHECK(h4Command(f, sizeof f, 0xfc00, &sub, 1) == 5 && f[0] == 1 && f[1] == 0x00 && f[2] == 0xfc && f[3] == 1 && f[4] == 0x19);
  CHECK(h4Command(f, 4, 0xfc00, &sub, 1) == 0);
  const uint8_t d[3] = {1, 2, 3};
  CHECK(h4Acl(f, sizeof f, 0x002a, 2, d, 3) == 8 && f[1] == 0x2a && f[2] == 0x20 && f[3] == 3 && f[4] == 0);
  CHECK(h4Acl(f, sizeof f, 0xf00, 0, d, 3) == 0);

  H4Decoder dec;
  Seen seen;
  // A Command Complete split in three, an IBS sleep between packets, a junk byte, an ACL packet, a zero-length event.
  const uint8_t a[] = {0x04, 0x0e, 0x04};
  const uint8_t b[] = {0x01, 0x03, 0x0c};
  const uint8_t c[] = {0x00, 0xfe, 0x77, 0x02, 0x2a, 0x20, 0x02, 0x00, 0xaa, 0xbb, 0x04, 0xff, 0x00, 0xfd};
  dec.feed(a, sizeof a, sinkFor(seen));
  CHECK(seen.packets.empty() && !dec.idle());
  dec.feed(b, sizeof b, sinkFor(seen));
  dec.feed(c, sizeof c, sinkFor(seen));
  CHECK(seen.packets.size() == 3 && dec.idle());
  CHECK(seen.packets[0].first == kH4Event && seen.packets[0].second.size() == 6 && seen.packets[0].second[0] == 0x0e);
  CommandComplete cc;
  CHECK(parseCommandComplete(seen.packets[0].second.data(), 6, cc) && cc.opcode == 0x0c03 && cc.retLen == 1 && cc.ret[0] == 0);
  CHECK(seen.packets[1].first == kH4Acl && seen.packets[1].second.size() == 6);
  CHECK(seen.packets[2].first == kH4Event && seen.packets[2].second.size() == 2);
  CHECK(seen.ibs.size() == 2 && seen.ibs[0] == kIbsSleepInd && seen.ibs[1] == kIbsWakeInd);
  CHECK(dec.stats().resyncs == 1 && dec.stats().packets == 3 && dec.stats().ibs == 2);
  // An ACL packet longer than the buffer is skipped whole; the next packet decodes.
  std::vector<uint8_t> big = {0x02, 0x01, 0x00, 0x00, 0x08};   // 2048 bytes
  big.resize(big.size() + 2048, 0x55);
  big.insert(big.end(), {0x04, 0x10, 0x01, 0x42});
  seen = {};
  dec.feed(big.data(), big.size(), sinkFor(seen));
  CHECK(dec.stats().oversized == 1 && seen.packets.size() == 1 && seen.packets[0].second[0] == kEvHardwareError);
  CommandStatus cs;
  const uint8_t st[6] = {0x0f, 0x04, 0x0c, 0x01, 0x48, 0xfc};
  CHECK(parseCommandStatus(st, 6, cs) && cs.status == 0x0c && cs.opcode == 0xfc48);
  const uint8_t bad[5] = {0x0e, 0x04, 0x01, 0x03, 0x0c};
  CHECK(!parseCommandComplete(bad, 5, cc));   // its length byte says 4 parameters, only 3 are there
}

static void testH4LengthLimits()
{
  const std::vector<std::vector<uint8_t>> frames = {
    {kH4Command, 0x03, 0x0c, 255},
    {kH4Event, kEvVendor, 255},
    {kH4Acl, 1, 0x20, 0, 4},
    {kH4Acl, 1, 0x20, 1, 4},
    {kH4Acl, 1, 0x20, 0xff, 0xff},
  };
  const size_t payloads[] = {255, 255, 1024, 1025, 65535};
  const uint8_t next[] = {kH4Event, kEvVendor, 0};
  for (size_t i = 0; i < frames.size(); ++i) {
    auto frame = frames[i];
    frame.resize(frame.size() + payloads[i], kIbsWakeInd);
    H4Decoder decoder;
    Seen seen;
    decoder.feed(frame.data(), frame.size() - 1, sinkFor(seen));
    CHECK(!decoder.idle() && seen.packets.empty() && seen.ibs.empty());
    decoder.feed(frame.data() + frame.size() - 1, 1, sinkFor(seen));
    const bool fits = frame.size() - 1 <= H4Decoder::kMax;
    CHECK(decoder.idle() && decoder.stats().oversized == unsigned(!fits));
    CHECK(seen.packets.size() == size_t(fits) && seen.ibs.empty());
    if (fits && !seen.packets.empty())
      CHECK(seen.packets.front().first == frame[0] &&
            seen.packets.front().second == std::vector<uint8_t>(frame.begin() + 1, frame.end()));
    decoder.feed(next, sizeof next, sinkFor(seen));
    CHECK(decoder.idle() && seen.packets.size() == size_t(fits) + 1);

    // Losing a transport mid-header or mid-payload discards the partial frame.
    for (size_t cut : {size_t(1), frames[i].size() - 1, frame.size() - 1}) {
      seen = {};
      decoder.feed(frame.data(), cut, sinkFor(seen));
      CHECK(!decoder.idle() && seen.packets.empty());
      decoder.reset();
      decoder.feed(next, sizeof next, sinkFor(seen));
      CHECK(decoder.idle() && seen.packets.size() == 1);
    }
  }
  const uint8_t badComplete[] = {kEvCommandComplete, 2, 1, 0};
  const uint8_t badStatus[] = {kEvCommandStatus, 3, 0, 1, 3, 0};
  CommandComplete complete;
  CommandStatus status;
  CHECK(!parseCommandComplete(badComplete, sizeof badComplete, complete));
  CHECK(!parseCommandStatus(badStatus, sizeof badStatus, status));
}

static void testUartRing()
{
  std::vector<uint8_t> ring(BT_TTY_FIFO), in(BT_TTY_FIFO), out(BT_TTY_FIFO);
  for (size_t i = 0; i < in.size(); ++i) in[i] = uint8_t(i ^ (i >> 8));
  uint32_t head = BT_TTY_FIFO - 2, len = 0;
  bt_tty_fifo_put(ring.data(), head, &len, nullptr, 0);
  bt_tty_fifo_get(ring.data(), &head, &len, nullptr, 0);
  CHECK(head == BT_TTY_FIFO - 2 && len == 0);
  bt_tty_fifo_put(ring.data(), head, &len, in.data(), BT_TTY_FIFO);
  CHECK(len == BT_TTY_FIFO && ring[BT_TTY_FIFO - 2] == in[0] && ring[0] == in[2]);
  uint8_t prefix[3] = {};
  bt_tty_fifo_get(ring.data(), &head, &len, prefix, sizeof prefix);
  CHECK(head == 1 && len == BT_TTY_FIFO - sizeof prefix && !memcmp(prefix, in.data(), sizeof prefix));
  bt_tty_fifo_put(ring.data(), head, &len, prefix, sizeof prefix);
  CHECK(len == BT_TTY_FIFO);
  bt_tty_fifo_get(ring.data(), &head, &len, out.data(), BT_TTY_FIFO);
  CHECK(head == 1 && len == 0 && !memcmp(out.data(), in.data() + sizeof prefix, BT_TTY_FIFO - sizeof prefix) &&
        !memcmp(out.data() + BT_TTY_FIFO - sizeof prefix, prefix, sizeof prefix));
}

// ------------------------------------------------------------------------------------------------------------ LE event mask patch
static std::vector<uint8_t> leMaskStream()
{
  // bluetoothd's own order on 11-20 (pklg): Set Event Mask 0x0c01 (also 8 bytes), Page 2, LE Set Event Mask 0x101f, an ACL packet
  // whose payload looks like an LE Set Event Mask, an IBS byte, the sleep mask 0x61a7b (bits already there), a mask without LE
  // Connection Complete, an LE Set Event Mask with a wrong length (left alone), a 300-byte ACL packet, a SCO and an ISO packet.
  std::vector<uint8_t> s = {0x01, 0x01, 0x0c, 0x08, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x3f,
                            0x01, 0x63, 0x0c, 0x08, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x00,
                            0x01, 0x01, 0x20, 0x08, 0x1f, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                            0x02, 0x40, 0x00, 0x0c, 0x00, 0x01, 0x01, 0x20, 0x08, 0x1f, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                            0xfd,
                            0x01, 0x01, 0x20, 0x08, 0x7b, 0x1a, 0x06, 0x00, 0x00, 0x00, 0x00, 0x00,
                            0x01, 0x01, 0x20, 0x08, 0x02, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                            0x01, 0x01, 0x20, 0x07, 0x1f, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00,
                            0x02, 0x41, 0x20, 0x2c, 0x01};
  for (unsigned i = 0; i < 300; ++i) s.push_back(i % 7 ? 0x01 : 0x20);
  const uint8_t tail[] = {0x03, 0x05, 0x00, 0x02, 0xaa, 0xbb, 0x05, 0x01, 0x00, 0x02, 0x00, 0x01, 0x01,
                          0x01, 0x01, 0x20, 0x08, 0x1f, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
  s.insert(s.end(), tail, tail + sizeof tail);
  return s;
}

static void testLeMask()
{
  const std::vector<uint8_t> in = leMaskStream();
  // Disabled: nothing changes; every LE Set Event Mask with 8 bytes is still reported (four of them).
  {
    H4LeMaskPatcher p;
    std::vector<uint8_t> s = in;
    std::vector<H4LeMaskPatcher::Seen> seen;
    p.patch(s.data(), s.size(), false, [&](const H4LeMaskPatcher::Seen &x) { seen.push_back(x); });
    CHECK(s == in && seen.size() == 4 && p.stats().masks == 4 && p.stats().patched == 0 && p.stats().resyncs == 0);
    CHECK(seen.size() == 4 && seen[0].from == 0x101f && seen[0].to == 0x101f && seen[1].from == 0x061a7b);
  }
  // Enabled, whole and split at every offset: 0x101f -> 0x185f (twice), 0x61a7b and 0x1002 unchanged, no other byte touched.
  for (size_t cut = 0; cut <= in.size(); ++cut) {
    H4LeMaskPatcher p;
    std::vector<uint8_t> s = in;
    std::vector<H4LeMaskPatcher::Seen> seen;
    auto sink = [&](const H4LeMaskPatcher::Seen &x) { seen.push_back(x); };
    p.patch(s.data(), cut, true, sink);
    p.patch(s.data() + cut, s.size() - cut, true, sink);
    std::vector<size_t> diff;
    for (size_t i = 0; i < s.size(); ++i)
      if (s[i] != in[i]) diff.push_back(i);
    const size_t first = 28, last = in.size() - 8;   // the two 0x101f masks' first parameter bytes
    const bool ok = diff.size() == 4 && diff[0] == first && diff[1] == first + 1 && diff[2] == last && diff[3] == last + 1 &&
                    s[first] == 0x5f && s[first + 1] == 0x18 && s[last] == 0x5f && s[last + 1] == 0x18;
    const bool reports = seen.size() == 4 && seen[0].from == 0x101f && seen[0].to == 0x185f && seen[1].from == seen[1].to &&
                         seen[1].to == 0x061a7b && seen[2].from == 0x1002 && seen[2].to == 0x1002 && seen[3].from == 0x101f && seen[3].to == 0x185f;
    if (!ok || !reports || p.stats().patched != 2) {
      std::printf("FAIL le mask split at %zu: %zu diff(s)\n", cut, diff.size());
      ++failures;
      break;
    }
  }
  // Byte by byte, enabled: the same result.
  {
    H4LeMaskPatcher p;
    std::vector<uint8_t> s = in;
    unsigned reports = 0;
    for (size_t i = 0; i < s.size(); ++i) p.patch(s.data() + i, 1, true, [&](const H4LeMaskPatcher::Seen &) { ++reports; });
    CHECK(reports == 4 && p.stats().patched == 2 && s[28] == 0x5f && s[29] == 0x18);
  }
  // A switch between two commands takes effect at the next mask; one inside a command does not split it.
  {
    H4LeMaskPatcher p;
    uint8_t a[] = {0x01, 0x01, 0x20, 0x08, 0x1f, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
    p.patch(a, 6, false, [](const H4LeMaskPatcher::Seen &) {});
    p.patch(a + 6, sizeof a - 6, true, [](const H4LeMaskPatcher::Seen &) {});
    CHECK(a[4] == 0x1f && a[5] == 0x10);
    uint8_t b[] = {0x01, 0x01, 0x20, 0x08, 0x1f, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
    p.patch(b, sizeof b, true, [](const H4LeMaskPatcher::Seen &) {});
    CHECK(b[4] == 0x5f && b[5] == 0x18 && p.stats().patched == 1);
  }
  // A junk byte between packets is counted and passed on; framing resumes at the next indicator.
  {
    H4LeMaskPatcher p;
    uint8_t c[] = {0x99, 0x01, 0x01, 0x20, 0x08, 0x1f, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
    p.patch(c, sizeof c, true, [](const H4LeMaskPatcher::Seen &) {});
    CHECK(c[0] == 0x99 && c[5] == 0x5f && c[6] == 0x18 && p.stats().resyncs == 1);
  }
  // After a transport reset a truncated ACL or mask must give way to the first new command.
  const std::vector<uint8_t> mask = {kH4Command, 1, 0x20, 8, 1, 0, 0, 0, 0, 0, 0, 0x80};
  const std::vector<uint8_t> acl = {kH4Acl, 1, 0x20, 0xff, 0xff};
  for (const auto *frame : {&mask, &acl}) {
    for (size_t cut = 1; cut < frame->size(); ++cut) {
      H4LeMaskPatcher p;
      auto partial = *frame;
      auto next = mask;
      p.patch(partial.data(), cut, true, [](const H4LeMaskPatcher::Seen &) {});
      CHECK(p.stats().masks == 0);
      p.reset();
      p.patch(next.data(), next.size(), true, [](const H4LeMaskPatcher::Seen &seen) {
        CHECK(seen.from == 0x8000000000000001ull && seen.to == 0x8000000000000841ull);
      });
      CHECK(p.stats().masks == 1 && p.stats().patched == 1 && next[4] == 0x41 && next[5] == 0x08 && next.back() == 0x80);
    }
  }
}

// ------------------------------------------------------------------------------------------------------------ LE link-ready assist
static void testLeReady()
{
  // Packets without the H4 indicator, as the decoders hand them over. The 11-20 owner device: LE Connection Complete handle 1, remote
  // features 21 00 .. (encryption + data length extension, no 2M).
  const uint8_t conn[] = {0x3e, 0x13, 0x01, 0x00, 0x01, 0x00, 0x00, 0x00, 1, 2, 3, 4, 5, 6, 0x18, 0x00, 0x00, 0x00, 0x48, 0x00, 0x00};
  const uint8_t feat[] = {0x3e, 0x0c, 0x04, 0x00, 0x01, 0x00, 0x21, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
  const uint8_t feat2m[] = {0x3e, 0x0c, 0x04, 0x00, 0x01, 0x00, 0x21, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
  const uint8_t featBad[] = {0x3e, 0x0c, 0x04, 0x1a, 0x01, 0x00, 0x21, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
  const uint8_t dlc[] = {0x3e, 0x0b, 0x07, 0x01, 0x00, 0xfb, 0x00, 0x48, 0x08, 0xfb, 0x00, 0x48, 0x08};
  const uint8_t phy[] = {0x3e, 0x06, 0x0c, 0x00, 0x01, 0x00, 0x02, 0x02};
  const uint8_t disc[] = {0x05, 0x04, 0x00, 0x01, 0x00, 0x08};
  const uint8_t mtuReq[] = {0x01, 0x00, 0x07, 0x00, 0x03, 0x00, 0x04, 0x00, 0x02, 0xf7, 0x00};
  const uint8_t mtuRsp[] = {0x01, 0x00, 0x07, 0x00, 0x03, 0x00, 0x04, 0x00, 0x03, 0xf7, 0x00};
  const uint8_t smpReq[] = {0x01, 0x00, 0x0b, 0x00, 0x07, 0x00, 0x06, 0x00, 0x01, 0x04, 0x00, 0x2d, 0x10, 0x0f, 0x0f};
  const uint8_t smpRsp[] = {0x01, 0x00, 0x0b, 0x00, 0x07, 0x00, 0x06, 0x00, 0x02, 0x04, 0x00, 0x2d, 0x10, 0x0f, 0x0f};
  const uint8_t contFrag[] = {0x01, 0x10, 0x07, 0x00, 0x03, 0x00, 0x04, 0x00, 0x02, 0xf7, 0x00};
  const uint8_t wantLength[] = {0x04, 0x3e, 0x0b, 0x07, 0x01, 0x00, 0x1b, 0x00, 0x48, 0x01, 0x1b, 0x00, 0x48, 0x01};
  const uint8_t wantPhy[] = {0x04, 0x3e, 0x06, 0x0c, 0x00, 0x01, 0x00, 0x01, 0x01};
  auto run = [](LeReadyAssist &a, uint64_t from, uint64_t to, bool on, std::vector<LeReadyAssist::Inject> &out) {
    for (uint64_t t = from; t <= to; t += 10) {
      LeReadyAssist::Inject i;
      while (a.due(t, on, i)) out.push_back(i);
    }
  };
  // The owner's case: no length change from anyone, no GATT: Data Length Change at +0.75 s and again at +2.25 s; no PHY (no 2M).
  {
    LeReadyAssist a;
    a.onEvent(conn, sizeof conn, 1000);
    a.onEvent(feat, sizeof feat, 1100);
    std::vector<LeReadyAssist::Inject> got;
    run(a, 1100, 9000, true, got);
    CHECK(got.size() == 2 && got[0].step == 1 && got[1].step == 3 && got[0].kind == LeReadyAssist::kInjectLength);
    CHECK(got.size() == 2 && got[0].len == sizeof wantLength && !memcmp(got[0].bytes, wantLength, sizeof wantLength) &&
          !memcmp(got[1].bytes, wantLength, sizeof wantLength));
    CHECK(a.stats().links == 1 && a.stats().features == 1 && a.stats().injectedLength == 2 && a.stats().injectedPhy == 0);
    // Each injected event is a well-formed H4 event for the host's decoder.
    H4Decoder d;
    unsigned events = 0;
    d.feed(got[0].bytes, got[0].len, [&](uint8_t type, const uint8_t *pk, size_t n) { events += pk && type == kH4Event && n == 13; });
    CHECK(events == 1 && d.idle());
  }
  // The first step is not early: nothing before +0.75 s.
  {
    LeReadyAssist a;
    a.onEvent(conn, sizeof conn, 0);
    a.onEvent(feat, sizeof feat, 5000);
    std::vector<LeReadyAssist::Inject> got;
    run(a, 5000, 5740, true, got);
    CHECK(got.empty());
    run(a, 5750, 5750, true, got);
    CHECK(got.size() == 1);
  }
  // A real length change (here before the features, as bluetoothd also accepts) cancels every length injection.
  {
    LeReadyAssist a;
    a.onEvent(conn, sizeof conn, 0);
    a.onEvent(dlc, sizeof dlc, 50);
    a.onEvent(feat, sizeof feat, 100);
    std::vector<LeReadyAssist::Inject> got;
    run(a, 100, 9000, true, got);
    CHECK(got.empty() && a.stats().realLength == 1);
  }
  // A 2M peer whose length change came but whose PHY procedure did not: one PHY Update Complete at +1.5 s, 1M both ways.
  {
    LeReadyAssist a;
    a.onEvent(conn, sizeof conn, 0);
    a.onEvent(feat2m, sizeof feat2m, 100);
    a.onEvent(dlc, sizeof dlc, 150);
    std::vector<LeReadyAssist::Inject> got;
    run(a, 100, 9000, true, got);
    CHECK(got.size() == 1 && got[0].kind == LeReadyAssist::kInjectPhy && got[0].step == 2 && got[0].len == sizeof wantPhy &&
          !memcmp(got[0].bytes, wantPhy, sizeof wantPhy));
    // With the real PHY update too, nothing.
    LeReadyAssist b;
    b.onEvent(conn, sizeof conn, 0);
    b.onEvent(feat2m, sizeof feat2m, 100);
    b.onEvent(phy, sizeof phy, 120);
    b.onEvent(dlc, sizeof dlc, 150);
    got.clear();
    run(b, 100, 9000, true, got);
    CHECK(got.empty() && b.stats().realPhy == 1);
  }
  // The host started GATT (an Exchange MTU request) or SMP (a Pairing Request): the link is ready, nothing is injected. Responses,
  // a continuing fragment and another handle do not count.
  {
    LeReadyAssist a;
    a.onEvent(conn, sizeof conn, 0);
    a.onEvent(feat, sizeof feat, 100);
    a.onHostAcl(mtuRsp, sizeof mtuRsp);
    a.onHostAcl(smpRsp, sizeof smpRsp);
    a.onHostAcl(contFrag, sizeof contFrag);
    a.onHostAcl(mtuReq, sizeof mtuReq - 1);   // ACL payload shorter than the header says
    uint8_t badL2cap[] = {1, 0, 5, 0, 0, 0, 4, 0, 0x02};
    a.onHostAcl(badL2cap, sizeof badL2cap);   // L2CAP header declares no data
    CHECK(a.stats().hostStarted == 0);
    a.onHostAcl(mtuReq, sizeof mtuReq);
    std::vector<LeReadyAssist::Inject> got;
    run(a, 100, 9000, true, got);
    CHECK(got.empty() && a.stats().hostStarted == 1);
    LeReadyAssist b;
    b.onEvent(conn, sizeof conn, 0);
    b.onEvent(feat, sizeof feat, 100);
    b.onHostAcl(smpReq, sizeof smpReq);
    got.clear();
    run(b, 100, 9000, true, got);
    CHECK(got.empty() && b.stats().hostStarted == 1);
    // GATT after the first injection stops the third step.
    LeReadyAssist c;
    c.onEvent(conn, sizeof conn, 0);
    c.onEvent(feat, sizeof feat, 100);
    got.clear();
    run(c, 100, 900, true, got);
    c.onHostAcl(mtuReq, sizeof mtuReq);
    run(c, 900, 9000, true, got);
    CHECK(got.size() == 1 && got[0].step == 1);
  }
  // Off: nothing, and no step is used up; switched on later, the due steps follow one per call.
  {
    LeReadyAssist a;
    a.onEvent(conn, sizeof conn, 0);
    a.onEvent(feat, sizeof feat, 100);
    std::vector<LeReadyAssist::Inject> got;
    run(a, 100, 9000, false, got);
    CHECK(got.empty());
    LeReadyAssist::Inject i;
    CHECK(a.due(9000, true, i) && i.step == 1);
    CHECK(a.due(9000, true, i) && i.step == 3);   // step 2 has nothing to do (no 2M) and is passed over
    CHECK(!a.due(9000, true, i));
  }
  // Failed remote features, an unknown handle, a disconnection and a reconnection on the same handle.
  {
    LeReadyAssist a;
    a.onEvent(conn, sizeof conn, 0);
    a.onEvent(featBad, sizeof featBad, 100);
    std::vector<LeReadyAssist::Inject> got;
    run(a, 100, 9000, true, got);
    CHECK(got.empty() && a.stats().features == 0);
    a.onEvent(disc, sizeof disc, 9000);
    a.onEvent(feat, sizeof feat, 9100);   // no link: ignored
    run(a, 9100, 20000, true, got);
    CHECK(got.empty() && a.stats().disconnects == 1);
    a.onEvent(conn, sizeof conn, 20000);
    a.onEvent(feat, sizeof feat, 20100);
    a.onEvent(disc, sizeof disc, 20200);   // gone before the first step
    run(a, 20100, 30000, true, got);
    CHECK(got.empty() && a.stats().links == 2);
  }
  // Eight links fit, the ninth is counted; malformed lengths are ignored.
  {
    LeReadyAssist a;
    for (uint8_t h = 1; h <= 9; ++h) {
      uint8_t c[sizeof conn];
      memcpy(c, conn, sizeof conn);
      c[4] = h;
      a.onEvent(c, sizeof c, 0);
    }
    CHECK(a.stats().links == 8 && a.stats().full == 1);
    const uint8_t shortFeat[] = {0x3e, 0x05, 0x04, 0x00, 0x01, 0x00, 0x21};
    a.onEvent(shortFeat, sizeof shortFeat, 10);
    const uint8_t lying[] = {0x3e, 0x20, 0x04, 0x00, 0x01, 0x00, 0x21, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
    a.onEvent(lying, sizeof lying, 10);
    CHECK(a.stats().features == 0);
  }
}

// ------------------------------------------------------------------------------------------------------------ QCA codec
static void testCodec()
{
  CHECK(baudCode(115200) == 0 && baudCode(3200000) == 0x11 && baudCode(3500000) == 0x12 && baudCode(12345) == -1);
  uint8_t f[300];
  CHECK(cmdEdl(f, sizeof f, kEdlVersion) == 5 && f[4] == 0x19);
  CHECK(cmdSetBaud(f, sizeof f, 0x11) == 5 && f[1] == 0x48 && f[2] == 0xfc && f[4] == 0x11);
  CHECK(cmdSetBaud(f, sizeof f, 0x12) == 0);   // above 3.2 Mbit/s: refused, as Linux does
  CHECK(periBaudFrame(f, sizeof f, 0x11) == 7 && f[0] == 0x31 && f[2] == 0xf1 && f[3] == 0xff && f[6] == 0x11);
  CHECK(cmdDisableLogging(f, sizeof f) == 6 && f[1] == 0x17 && f[2] == 0xfc && f[3] == 2 && f[4] == 0x14 && f[5] == 0);
  uint8_t seg[243];
  for (unsigned i = 0; i < 243; ++i) seg[i] = uint8_t(i);
  CHECK(cmdSegment(f, sizeof f, seg, 243) == 249 && f[3] == 245 && f[4] == 0x1e && f[5] == 243 && f[6] == 0 && f[248] == 242);
  CHECK(cmdSegment(f, sizeof f, seg, 0) == 0 && cmdSegment(f, 100, seg, 243) == 0);
  const uint8_t addr[6] = {0xa1, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6};
  CHECK(cmdWriteBdAddr(f, sizeof f, addr) == 10 && f[1] == 0x14 && f[4] == 0xa1 && f[9] == 0xa6);

  // The version reply, as Command Complete return parameters.
  const uint8_t ver[] = {0x0e, 18, 0x01, 0x00, 0xfc, 0x00, 0x19, 0x55, 0x13, 0x00, 0x00, 0x00, 0x01, 0x00,
                         0x00, 0x02, 0x00, 0x02, 0x21, 0x40};
  CommandComplete cc;
  QcaVersion v;
  CHECK(parseCommandComplete(ver, sizeof ver, cc) && parseVersion(cc, v));
  CHECK(v.product == 0x13 && v.patch == 1 && v.rom == 0x0200 && v.soc == 0x40210200 && v.romCode == 0x20);
  CHECK(v.controller == 0x02000200);
  cc.retLen = 14;
  CHECK(!parseVersion(cc, v));
  char name[24];
  CHECK(rampatchName(name, sizeof name, 0x20) && !strcmp(name, "gngbtfw20.mbn"));
  CHECK(nvmName(name, sizeof name, 0x20, 0x2e) && !strcmp(name, "gngbtnv20.b2e"));
  CHECK(nvmName(name, sizeof name, 0x20, 0x0b) && !strcmp(name, "gngbtnv20.b0b"));
  CHECK(nvmName(name, sizeof name, 0x20, 0x102) && !strcmp(name, "gngbtnv20.b102"));
  CHECK(nvmName(name, sizeof name, 0x20, 0) && !strcmp(name, "gngbtnv20.bin"));
  CHECK(nvmName(name, sizeof name, 0x20, 0xffff) && !strcmp(name, "gngbtnv20.bin"));
  CHECK(!nvmName(name, 8, 0x20, 0x2e));
  const uint8_t bid[] = {0x0e, 8, 0x01, 0x00, 0xfc, 0x00, 0x23, 0x02, 0x00, 0x2e};
  uint16_t board = 0;
  CHECK(parseCommandComplete(bid, sizeof bid, cc) && parseBoardId(cc, board) && board == 0x2e);
  const uint8_t bi[] = {0x0e, 10, 0x01, 0x00, 0xfc, 0x00, 0x20, 0x04, 'B', 'T', 0x01, 'X'};
  char build[8];
  CHECK(parseCommandComplete(bi, sizeof bi, cc) && parseBuildInfo(cc, build, sizeof build) && !strcmp(build, "BT?X"));
  const uint8_t ack[] = {0x0e, 5, 0x01, 0x00, 0xfc, 0x00, 0x1e};
  CHECK(parseCommandComplete(ack, sizeof ack, cc) && segmentAck(cc));
  const uint8_t lv[] = {0x0e, 12, 0x01, 0x01, 0x10, 0x00, 0x0d, 0x00, 0x00, 0x0d, 0x1d, 0x00, 0x07, 0x00};
  LocalVersion l;
  CHECK(parseCommandComplete(lv, sizeof lv, cc) && parseLocalVersion(cc, l) && l.hci == 0x0d && l.manufacturer == kManufacturerQualcomm);

  // Download plans.
  const uint8_t elf[16] = {0x7f, 'E', 'L', 'F', 1, 1, 1};
  DownloadPlan p = planDownload(elf, 16, kStockRampatchBytes, false);
  CHECK(p.kind == FwKind::elf && p.mode == 3 && p.segments == 957);
  CHECK(!segmentWaits(p, 0, 243) && !segmentWaits(p, 955, 243) && segmentWaits(p, 956, kStockRampatchBytes - 956 * 243));
  uint8_t tlv[16] = {1, 0, 0, 0};
  tlv[14] = 0;
  p = planDownload(tlv, 16, 1000, false);
  CHECK(p.kind == FwKind::tlvPatch && p.mode == 0 && segmentWaits(p, 0, 243));
  tlv[14] = 1;
  CHECK(planDownload(tlv, 16, 1000, false).mode == 1 && !segmentWaits(planDownload(tlv, 16, 1000, false), 0, 243));
  CHECK(planDownload(tlv, 16, 20, false).kind == FwKind::unknown);
  p = planDownload(elf, 16, kStockNvmBytes, true);   // an NVM is a tag file whatever its first bytes
  CHECK(p.kind == FwKind::tlvNvm && p.segments == 56 && segmentWaits(p, 0, 243));
  CHECK(planDownload(elf, 16, 0, false).kind == FwKind::unknown);

  // The NVM patcher.
  for (bool envelope : {false, true}) {
    std::vector<uint8_t> n = makeNvm(envelope, 0x83, 0x00);
    NvmInfo info = patchNvm(n.data(), n.size(), 0x11, 0, 1);
    CHECK(info.ok && info.tags == 4 && info.hci && info.sleep && info.address);
    CHECK(info.hciBefore == 0x83 && info.hciAfter == 0x03 && info.baudAfter == 0x11 && info.sleepAfter == 0x01);
    CHECK(n[info.addressAt] == 0x11 && n[info.addressAt + 5] == 0x66);
    info = patchNvm(n.data(), n.size(), 0x11, 1, -1);
    CHECK(info.ok && info.hciAfter == 0x83 && info.sleepAfter == 0x01);
    info = patchNvm(n.data(), n.size(), 0x00, -1, 0);
    CHECK(info.ok && info.hciAfter == 0x83 && info.baudAfter == 0x00 && info.sleepAfter == 0x00);
  }
  std::vector<uint8_t> n = makeNvm(false, 0, 0);
  CHECK(!patchNvm(n.data(), n.size() - 1, 0x11, 0, 0).ok);    // the list is longer than the file
  n[4 + 12 + 2 + 2] = 0x40;                                   // the address tag's length: 0x40 bytes, past the list
  CHECK(!patchNvm(n.data(), n.size(), 0x11, 0, 0).ok);
  n = makeNvm(false, 0, 0);
  n[0] = 3;                                                   // not a tag list: sent as it is
  NvmInfo other = patchNvm(n.data(), n.size(), 0x11, 0, 0);
  CHECK(other.ok && other.tags == 0);
  CHECK(!patchNvm(n.data(), 3, 0x11, 0, 0).ok);
}

// ----------------------------------------------------------------------------------------------- the simulated controller
// tests/QcaSim.h (shared with bt_bringup_host.cpp), driven here a frame at a time.
static SetupIo simIo(Sim &s)
{
  SetupIo io;
  io.ctx = &s;
  io.send = [](void *c, const uint8_t *b, size_t n) { return static_cast<Sim *>(c)->send(b, n); };
  io.drain = [](void *, unsigned) { return 0; };
  io.event = [](void *c, uint8_t *ev, size_t cap, unsigned) { return static_cast<Sim *>(c)->event(ev, cap); };
  io.hostBaud = [](void *c, uint32_t baud) {
    static_cast<Sim *>(c)->hostBaud = baud;
    static_cast<Sim *>(c)->log.push_back("host baud");
    return 0;
  };
  io.hostFlow = [](void *c, bool on) {
    static_cast<Sim *>(c)->flow = on;
    static_cast<Sim *>(c)->log.push_back(on ? "flow on" : "flow off");
    return 0;
  };
  io.sleepMs = [](void *c, unsigned) { ++static_cast<Sim *>(c)->sleeps; };
  io.fwSize = [](void *c, const char *name, uint32_t *bytes) {
    auto &f = static_cast<Sim *>(c)->files;
    auto it = f.find(name);
    if (it == f.end()) return -1;
    *bytes = uint32_t(it->second.size());
    return 0;
  };
  io.fwRead = [](void *c, const char *name, uint32_t off, uint8_t *to, uint32_t n) {
    auto &f = static_cast<Sim *>(c)->files;
    auto it = f.find(name);
    if (it == f.end() || size_t(off) + n > it->second.size()) return -1;
    std::memcpy(to, it->second.data() + off, n);
    return 0;
  };
  return io;
}

static void testSetup()
{
  static uint8_t nvm[16384];
  {
    Sim s;
    stock(s);
    const uint8_t mine[6] = {0x02, 0x00, 0x00, 0xab, 0xcd, 0xef};   // a made-up address, display order
    SetupOptions o;
    o.address = mine;
    SetupResult r;
    const int e = qcaSetup(simIo(s), o, r, nvm, sizeof nvm);
    CHECK(e == kSetupOk && r.error == kSetupOk && r.step == kStepLocalVersion);
    CHECK(r.version.romCode == 0x20 && r.versionAtSpeed.soc == 0x40210200 && r.baud == 3200000);
    CHECK(!strcmp(r.rampatch, "gngbtfw20.mbn") && !strcmp(r.nvm, "gngbtnv20.b2e") && r.boardId == 0x2e && !r.nvmFallback);
    CHECK(s.segments[Sim::kPatch] == 957 && s.received[Sim::kPatch] == s.files["gngbtfw20.mbn"]);
    CHECK(r.rampatchPlan.kind == FwKind::elf && r.nvmPlan.segments == s.segments[Sim::kNvm]);
    CHECK(r.acks == 1 + s.segments[Sim::kNvm] && r.unmatched >= 1);   // the vendor event after the last rampatch segment
    // The NVM the controller got: the HCI tag's in-band sleep bit cleared (ibs = 0) and its baud byte 0x11.
    std::vector<uint8_t> sent = s.received[Sim::kNvm];
    CHECK(sent.size() == s.files["gngbtnv20.b2e"].size());
    CHECK(r.nvmInfo.ok && r.nvmInfo.hciBefore == 0x83 && r.nvmInfo.hciAfter == 0x03 && r.nvmInfo.baudAfter == 0x11);
    CHECK(!strcmp(r.build, "BTFW1") && r.local.manufacturer == kManufacturerQualcomm);
    CHECK(r.addressRead && r.addressIsNvmDefault && r.addressSet && r.addressKept && !r.addressRewritten);
    CHECK(r.reset0 == kSetupOk && r.reset0Status == 0 && s.resets == 3);
    CHECK(s.address[0] == 0xef && s.address[5] == 0x02);
    CHECK(s.periFrames == 1 && s.wakeInds == 1);
    // The order around the speed change: peri frame, flow off, the baud command, the host's speed, flow on.
    std::vector<std::string> want = {"cmd 0c03", "cmd fc00", "peri", "flow off", "cmd fc48", "host baud", "flow on", "cmd fc00"};
    CHECK(s.log.size() > want.size() && std::vector<std::string>(s.log.begin(), s.log.begin() + long(want.size())) == want);
  }
  {
    Sim s;   // the controller does not come to the new speed
    stock(s);
    s.deafAfterBaud = true;
    SetupResult r;
    CHECK(qcaSetup(simIo(s), SetupOptions(), r, nvm, sizeof nvm) == kSetupBaud && r.step == -kStepBaud);
  }
  {
    Sim s;   // no board-specific NVM: the default one; no address given: the default stays and is reported as such
    stock(s);
    s.files.erase("gngbtnv20.b2e");
    s.expect[Sim::kNvm] = uint32_t(s.files["gngbtnv20.bin"].size());
    SetupOptions o;
    o.peri = false;
    o.ibs = 1;
    SetupResult r;
    CHECK(qcaSetup(simIo(s), o, r, nvm, sizeof nvm) == kSetupOk);
    CHECK(r.nvmFallback && !strcmp(r.nvm, "gngbtnv20.bin") && s.periFrames == 0);
    CHECK(r.nvmInfo.hciAfter == 0x83 && r.addressIsNvmDefault && !r.addressSet);
  }
  {
    Sim s;   // no NVM at all
    stock(s);
    s.files.erase("gngbtnv20.b2e");
    s.files.erase("gngbtnv20.bin");
    SetupResult r;
    CHECK(qcaSetup(simIo(s), SetupOptions(), r, nvm, sizeof nvm) == kSetupNoFile && r.step == -kStepNvm);
  }
  {
    Sim s;   // the board id cannot be read: the default NVM
    stock(s);
    s.noBoardId = true;
    s.expect[Sim::kNvm] = uint32_t(s.files["gngbtnv20.bin"].size());
    SetupResult r;
    CHECK(qcaSetup(simIo(s), SetupOptions(), r, nvm, sizeof nvm) == kSetupOk && !r.boardIdRead && !strcmp(r.nvm, "gngbtnv20.bin"));
  }
  {
    Sim s;   // a hardware error in the middle of the rampatch (an ELF: the error is the reply to the last segment's wait)
    stock(s);
    s.hwErrorInPatch = true;
    SetupResult r;
    CHECK(qcaSetup(simIo(s), SetupOptions(), r, nvm, sizeof nvm) == kSetupHardwareError && r.hardwareError == 0x0b);
    CHECK(r.step == -kStepRampatch);
  }
  {
    Sim s;   // the reset fails
    stock(s);
    s.resetFails = true;
    SetupResult r;
    CHECK(qcaSetup(simIo(s), SetupOptions(), r, nvm, sizeof nvm) == kSetupStatus && r.lastStatus == 0x03 && r.step == -kStepReset);
  }
  {
    Sim s;   // a malformed version reply
    stock(s);
    s.badVersion = true;
    SetupResult r;
    CHECK(qcaSetup(simIo(s), SetupOptions(), r, nvm, sizeof nvm) == kSetupBadReply && r.step == -kStepVersion);
  }
  {
    Sim s;   // stay at 115200 and stop after the rampatch
    stock(s);
    SetupOptions o;
    o.operBaud = 115200;
    o.stopAfter = kStepRampatch;
    SetupResult r;
    CHECK(qcaSetup(simIo(s), o, r, nvm, sizeof nvm) == kSetupStopped && r.baud == 115200 && s.periFrames == 0);
    CHECK(s.segments[Sim::kPatch] == 957 && s.segments[Sim::kNvm] == 0);
  }
  {
    Sim s;   // an NVM larger than the buffer
    stock(s);
    SetupResult r;
    CHECK(qcaSetup(simIo(s), SetupOptions(), r, nvm, 16) == kSetupBadFile && r.step == -kStepNvm);
  }
  {
    SetupIo none;
    SetupResult r;
    CHECK(qcaSetup(none, SetupOptions(), r, nvm, sizeof nvm) == kSetupArgument);
  }
  {
    Sim s;   // the ROM does not answer HCI_Reset before its patch: noted, the set-up goes on
    stock(s);
    s.romIgnoresReset = true;
    SetupResult r;
    CHECK(qcaSetup(simIo(s), SetupOptions(), r, nvm, sizeof nvm) == kSetupOk && r.reset0 == kSetupTimeout && r.reset0Status == 0xff);
    CHECK(s.resets == 3 && r.step == kStepLocalVersion);
  }
  {
    Sim s;   // without the first reset: the version is the first command
    stock(s);
    SetupOptions o;
    o.resetFirst = false;
    SetupResult r;
    CHECK(qcaSetup(simIo(s), o, r, nvm, sizeof nvm) == kSetupOk && s.log[0] == "cmd fc00" && s.resets == 2);
  }
  {
    Sim s;   // the second reset brings the NVM's default address back: written again once, then it holds
    stock(s);
    s.forgetsAddress = true;
    const uint8_t mine[6] = {0x02, 0x00, 0x00, 0x12, 0x34, 0x56};   // made up, display order
    SetupOptions o;
    o.address = mine;
    SetupResult r;
    CHECK(qcaSetup(simIo(s), o, r, nvm, sizeof nvm) == kSetupOk && r.addressSet && !r.addressKept && r.addressRewritten);
    CHECK(s.address[0] == 0x56 && s.address[5] == 0x02);
  }
  {
    Sim s;   // stop after the first reset, and after the address
    stock(s);
    SetupOptions o;
    o.stopAfter = kStepReset0;
    SetupResult r;
    CHECK(qcaSetup(simIo(s), o, r, nvm, sizeof nvm) == kSetupStopped && s.log.size() == 1);
    Sim t;
    stock(t);
    o.stopAfter = kStepAddress;
    CHECK(qcaSetup(simIo(t), o, r, nvm, sizeof nvm) == kSetupStopped && t.resets == 2);
  }
}

// The SE6 RCG's table: every entry gives its rate through rcgRate, and planRcg's registers say the same.
static void testRcgTable()
{
  for (unsigned i = 0; i < kS6RateCount; ++i) {
    const RcgEntry &e = kS6Table[i];
    CHECK(e.hz == kS6Rates[i]);
    const RcgPlan p = planRcg(e.hz, 0xfff00000u, 0xabcd0000u, 0x12340000u, 0);
    CHECK(p.ok && p.index == i && (p.cfg & 0xfff00000u) == 0xffe00000u);   // bit 20 (hardware control) cleared, the rest kept
    CHECK(rcgRate(p.cfg, p.m, p.n) == e.hz);
    if (p.mnd) CHECK((p.m >> 16) == 0xabcd && (p.n >> 16) == 0x1234);
  }
  const RcgPlan a = planRcg(7372800, 0, 0, 0, 0);
  CHECK(a.mnd && a.m == 384 && a.n == (~(15625u - 384u) & 0xffffu) && a.d == (~15625u & 0xffffu) && a.cfg == ((6u << 8) | 1u | (2u << 12)));
  const RcgPlan b = planRcg(51200000, 0, 0, 0, 0);
  CHECK(b.mnd && b.m == 64 && b.d == (~375u & 0xffffu));
  const RcgPlan c = planRcg(100000000, 0x3000, 0, 0, 0);
  CHECK(c.ok && !c.mnd && c.cfg == ((1u << 8) | 11u) && c.m == 0);
  CHECK(!planRcg(12345, 0, 0, 0, 0).ok);
}

// bt-radio1: RadioRssi buckets the RSSI of advertising and inquiry reports (layouts of the 11-22 trace, addresses zeroed).
static std::vector<uint8_t> extAdv(const std::vector<std::pair<int, uint8_t>> &reports)
{
  std::vector<uint8_t> e = {0x3e, 0, 0x0d, uint8_t(reports.size())};
  for (const auto &[rssi, dataLen] : reports) {
    const uint8_t fixed[24] = {0x10, 0x00, 0x01, 0, 0, 0, 0, 0, 0, 0x01, 0x00, 0xff, 0x7f, uint8_t(int8_t(rssi)), 0, 0, 0, 0, 0, 0,
                               0, 0, 0, dataLen};
    e.insert(e.end(), fixed, fixed + 24);
    for (uint8_t i = 0; i < dataLen; ++i) e.push_back(uint8_t(0xa0 + i));
  }
  e[1] = uint8_t(e.size() - 2);
  return e;
}

static void testRadioRssi()
{
  CHECK(RadioRssi::bucket(-41) == 0 && RadioRssi::bucket(-60) == 0 && RadioRssi::bucket(-61) == 1 && RadioRssi::bucket(-75) == 1);
  CHECK(RadioRssi::bucket(-76) == 2 && RadioRssi::bucket(-90) == 2 && RadioRssi::bucket(-91) == 3 && RadioRssi::bucket(-100) == 3);
  CHECK(RadioRssi::bucket(-101) == 4 && RadioRssi::bucket(-128) == 4);
  {
    RadioRssi r;
    const auto a = extAdv({{-114, 27}});   // the 11-22 trace's typical report: -114 dBm, 27 data bytes
    const auto b = extAdv({{-50, 31}});
    const auto c = extAdv({{-92, 18}, {-65, 17}});   // two reports in one event: the second's RSSI after the first's data
    r.onEvent(a.data(), a.size());
    r.onEvent(b.data(), b.size());
    r.onEvent(c.data(), c.size());
    const auto &s = r.stats();
    CHECK(s.leReports == 4 && s.le[0] == 1 && s.le[1] == 1 && s.le[3] == 1 && s.le[4] == 1 && s.le[2] == 0);
    CHECK(s.leBest == -50 && s.malformed == 0 && s.classicResults == 0);
    auto cut = c;   // a report that runs past the event: counted malformed, the first report still counted
    cut.resize(cut.size() - 20);
    cut[1] = uint8_t(cut.size() - 2);
    r.onEvent(cut.data(), cut.size());
    CHECK(r.stats().malformed == 1 && r.stats().leReports == 5);
    const auto bad = extAdv({{-50, 3}});
    std::vector<uint8_t> wrongLen = bad;
    wrongLen[1] = uint8_t(wrongLen[1] + 1);   // a length byte that does not match: ignored entirely
    r.onEvent(wrongLen.data(), wrongLen.size());
    CHECK(r.stats().leReports == 5);
    auto shortData = b;
    shortData.pop_back();
    shortData[1] = uint8_t(shortData.size() - 2);   // complete H4 frame, truncated final report
    r.onEvent(shortData.data(), shortData.size());
    CHECK(r.stats().malformed == 2 && r.stats().leReports == 5);
  }
  {
    RadioRssi r;
    // Legacy LE Advertising Report: [3e][len][02][1][type][addr type][addr 6][data len][data][rssi].
    std::vector<uint8_t> e = {0x3e, 0, 0x02, 1, 0x00, 0x01, 0, 0, 0, 0, 0, 0, 3, 0x02, 0x01, 0x06, uint8_t(int8_t(-70))};
    e[1] = uint8_t(e.size() - 2);
    r.onEvent(e.data(), e.size());
    std::vector<uint8_t> two = e;   // two legacy reports: field-wise layout, not guessed
    two[3] = 2;
    r.onEvent(two.data(), two.size());
    std::vector<uint8_t> na = e;   // RSSI 127: not available
    na.back() = 127;
    r.onEvent(na.data(), na.size());
    CHECK(r.stats().leReports == 2 && r.stats().le[1] == 1 && r.stats().unavailable == 1 && r.stats().malformed == 1);
    CHECK(r.stats().leBest == -70);
  }
  {
    RadioRssi r;
    const uint8_t complete[] = {0x01, 0x01, 0x00};   // Inquiry Complete, status 0 (121 of them and no result on 11-22)
    for (int i = 0; i < 3; ++i) r.onEvent(complete, sizeof complete);
    // Inquiry Result with RSSI, one response: addr 6, page scan mode, reserved, class 3, clock offset 2, rssi.
    const uint8_t withRssi[] = {0x22, 15, 1, 0, 0, 0, 0, 0, 0, 0x01, 0x00, 0x40, 0x05, 0x25, 0x00, 0x00, uint8_t(int8_t(-58))};
    r.onEvent(withRssi, sizeof withRssi);
    std::vector<uint8_t> eir(257, 0);   // Extended Inquiry Result: one response and 240 EIR bytes
    eir[0] = 0x2f;
    eir[1] = 255;
    eir[2] = 1;
    eir[16] = uint8_t(int8_t(-104));
    r.onEvent(eir.data(), eir.size());
    const uint8_t plain[] = {0x02, 15, 1, 0, 0, 0, 0, 0, 0, 0x01, 0x00, 0x00, 0x40, 0x05, 0x25, 0x00, 0x00};
    r.onEvent(plain, sizeof plain);
    const auto &s = r.stats();
    CHECK(s.inquiries == 3 && s.classicResults == 2 && s.classicNoRssi == 1 && s.classic[0] == 1 && s.classic[4] == 1);
    CHECK(s.classicBest == -58 && s.leReports == 0 && s.malformed == 0);
    const uint8_t shortRssi[] = {0x22, 3, 1, 0, 0};   // a response shorter than 14 bytes
    r.onEvent(shortRssi, sizeof shortRssi);
    CHECK(r.stats().malformed == 1);
  }
}

static void testPawrAndLeAclPbAndErhaiShim()
{
  // 1. Unconditional PAwR bit 40 protection unless 0x2003 supports PAwR (leFeatures[5] & 0x18).
  {
    H4LeMaskPatcher p;
    std::vector<uint8_t> cmd = {kH4Command, 0x01, 0x20, 8, 0x1f, 0x10, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00};
    std::vector<H4LeMaskPatcher::Seen> seen;
    p.patch(cmd.data(), cmd.size(), false, [&](const H4LeMaskPatcher::Seen &x) { seen.push_back(x); });
    CHECK(seen.size() == 1 && seen[0].from == 0x000001000000101full && seen[0].to == 0x101full);
    CHECK(cmd[9] == 0x00 && p.stats().pawrCleared == 1 && p.stats().patched == 1);

    // WCN7860 0x2003 features: leFeatures[5] = 0x65 (no 0x18 PAwR bits) -> bit 40 still cleared, DLE/PHY added when enabled=true.
    const uint8_t evGanges[] = {0x0e, 12, 1, 0x03, 0x20, 0x00, 0xff, 0x09, 0x00, 0x00, 0x00, 0x65, 0x00, 0x00};
    p.onEvent(evGanges, sizeof evGanges);
    cmd = {kH4Command, 0x01, 0x20, 8, 0x1f, 0x10, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00};
    seen.clear();
    for (size_t i = 0; i < cmd.size(); ++i)
      p.patch(cmd.data() + i, 1, true, [&](const H4LeMaskPatcher::Seen &x) { seen.push_back(x); });
    CHECK(seen.size() == 1 && seen[0].from == 0x000001000000101full && seen[0].to == 0x185full && p.stats().pawrCleared == 2);

    // Controller with PAwR support (leFeatures[5] & 0x18): preserve bit 40.
    const uint8_t evPawr[] = {0x0e, 12, 1, 0x03, 0x20, 0x00, 0xff, 0x09, 0x00, 0x00, 0x00, 0x18, 0x00, 0x00};
    p.onEvent(evPawr, sizeof evPawr);
    cmd = {kH4Command, 0x01, 0x20, 8, 0x1f, 0x10, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00};
    seen.clear();
    p.patch(cmd.data(), cmd.size(), true, [&](const H4LeMaskPatcher::Seen &x) { seen.push_back(x); });
    CHECK(seen.size() == 1 && seen[0].to == 0x000001000000185full && p.stats().pawrCleared == 2);

    // HCI_Reset resets learned 0x2003 features -> PAwR bit 40 cleared again.
    const uint8_t resetCmd[] = {kH4Command, 0x03, 0x0c, 0x00};
    std::vector<uint8_t> r = {resetCmd[0], resetCmd[1], resetCmd[2], resetCmd[3]};
    p.patch(r.data(), r.size(), true, [&](const H4LeMaskPatcher::Seen &) {});
    cmd = {kH4Command, 0x01, 0x20, 8, 0x1f, 0x10, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00};
    seen.clear();
    p.patch(cmd.data(), cmd.size(), true, [&](const H4LeMaskPatcher::Seen &x) { seen.push_back(x); });
    CHECK(seen.size() == 1 && seen[0].to == 0x185full && p.stats().pawrCleared == 3);
  }

  // 2. LE ACL TX PB=0b10 -> 0b00 normalization on active LE handles (byte-by-byte split).
  {
    H4LeAclPbPatcher pb;
    const uint8_t leConn[] = {0x3e, 0x05, 0x0a, 0x00, 0x40, 0x00, 0x01};   // LE Enhanced Conn Complete, status=0, handle=0x0040
    pb.onEvent(leConn, sizeof leConn);
    uint8_t stream[] = {
      kH4Acl, 0x40, 0x20, 0x02, 0x00, 0xaa, 0xbb,   // LE handle 0x0040 PB=0b10 -> rewritten to 0x00
      kH4Acl, 0x01, 0x20, 0x02, 0x00, 0xcc, 0xdd,   // BR/EDR handle 0x0001 PB=0b10 -> untouched
      kH4Acl, 0x40, 0x10, 0x01, 0x00, 0xee,         // LE handle 0x0040 PB=0b01 -> untouched
    };
    for (size_t i = 0; i < sizeof stream; ++i) pb.patch(stream + i, 1);
    CHECK(stream[2] == 0x00 && stream[9] == 0x20 && stream[16] == 0x10 && pb.stats().patched == 1);
    const uint8_t disc[] = {0x05, 0x04, 0x00, 0x40, 0x00, 0x13};
    pb.onEvent(disc, sizeof disc);
    uint8_t after[] = {kH4Acl, 0x40, 0x20, 0x01, 0x00, 0x55};
    pb.patch(after, sizeof after);
    CHECK(after[2] == 0x20 && pb.stats().patched == 1);
  }

  // 3. ErhaiBtHciShim smoke check (BCM4355 VSC, PAwR, LE ACL PB=0b10 -> 0b00, 0x3e/0x04 -> 0x07/0x0c).
  {
    ErhaiBtHciShim shim;
    shim.resetController();
    std::vector<uint8_t> vscTx = {0x01, 0x79, 0xfc, 0x00};
    size_t pos = 0;
    const int action = shim.pullFrame([&](uint8_t *dst, uint32_t max) -> uint32_t {
      const size_t n = (vscTx.size() - pos < max) ? (vscTx.size() - pos) : size_t(max);
      if (n) std::memcpy(dst, vscTx.data() + pos, n);
      pos += n;
      return uint32_t(n);
    });
    CHECK(action == 2 && shim.vscCount == 1);
    std::vector<uint8_t> rxOut;
    shim.drainRx([&](const uint8_t *b, size_t l) -> size_t {
      rxOut.insert(rxOut.end(), b, b + l);
      return l;
    });
    CHECK(rxOut.size() >= 8 && rxOut[0] == 0x04 && rxOut[1] == 0x0e && rxOut[4] == 0x79 && rxOut[5] == 0xfc &&
          rxOut[6] == 0x00 && rxOut[7] == ErhaiBtHciShim::kBcm4355ChipId);

    // Feed 0x3e/0x0a conn + 0x3e/0x04 remote features -> expects 0x07 + 0x0c injected.
    const uint8_t rxStream[] = {
      0x04, 0x3e, 0x13, 0x01, 0x00, 0x41, 0x00, 0x00, 0x01, 1, 2, 3, 4, 5, 6, 0x18, 0, 0, 0, 0x2a, 0, 0x00,
      0x04, 0x3e, 0x0c, 0x04, 0x00, 0x41, 0x00, 0x20, 0x00, 0, 0, 0, 0, 0, 0,
    };
    rxOut.clear();
    shim.forwardRealRx(rxStream, sizeof rxStream, [&](const uint8_t *b, size_t l) -> size_t {
      rxOut.insert(rxOut.end(), b, b + l);
      return l;
    });
    shim.drainRx([&](const uint8_t *b, size_t l) -> size_t {
      rxOut.insert(rxOut.end(), b, b + l);
      return l;
    });
    CHECK(shim.isLeHandle(0x0041) && rxOut.size() > sizeof rxStream);

    // Feed LE Set Event Mask with PAwR bit 40 set (byte 5 bit 0 = 0x01) -> stripped & pawrCleared incremented.
    const uint8_t leMaskTx[] = {0x01, 0x01, 0x20, 8, 0x1f, 0x10, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00};
    size_t mpos = 0;
    const int maskAct = shim.pullFrame([&](uint8_t *dst, uint32_t max) -> uint32_t {
      const size_t n = (sizeof(leMaskTx) - mpos < max) ? (sizeof(leMaskTx) - mpos) : size_t(max);
      if (n) std::memcpy(dst, leMaskTx + mpos, n);
      mpos += n;
      return uint32_t(n);
    });
    CHECK(maskAct == 1 && shim.pawrCleared == 1 && (shim.lastLeMaskTo & (1ULL << 40)) == 0 && (shim.txBuf[9] & 0x01u) == 0);

    // 3b. Oversized RX ACL/ISO frames (> kMaxRxFrameBytes) drain payload via rxFramer.skip without
    // misinterpreting embedded 0x04/0x05 look-alike bytes or injecting queued events mid-frame.
    {
      ErhaiBtHciShim s2;
      s2.resetController();
      const uint8_t conn41[] = {
        0x04, 0x3e, 0x13, 0x01, 0x00, 0x41, 0x00, 0x00, 0x01, 1, 2, 3, 4, 5, 6, 0x18, 0, 0, 0, 0x2a, 0, 0x00,
      };
      s2.forwardRealRx(conn41, sizeof conn41, [](const uint8_t *, size_t l) { return l; });
      CHECK(s2.isLeHandle(0x0041) && s2.rxAtBoundary());

      // Oversized ACL frame: payload = 2100 B (total 2105 > 2069), containing a fake Disconnection Complete for 0x0041.
      std::vector<uint8_t> bigAcl(5 + 2100, 0xaa);
      bigAcl[0] = 0x02; bigAcl[1] = 0x41; bigAcl[2] = 0x00;
      bigAcl[3] = uint8_t(2100 & 0xff); bigAcl[4] = uint8_t(2100 >> 8);
      const uint8_t fakeDisc[] = {0x04, 0x05, 0x04, 0x00, 0x41, 0x00, 0x13};
      std::memcpy(bigAcl.data() + 5, fakeDisc, sizeof fakeDisc);
      std::memcpy(bigAcl.data() + 1024, fakeDisc, sizeof fakeDisc);

      // Feed first 600 bytes -> mid-skip, NOT at boundary, handle 0x0041 MUST stay active!
      std::vector<uint8_t> forwarded;
      s2.forwardRealRx(bigAcl.data(), 600, [&](const uint8_t *b, size_t l) {
        forwarded.insert(forwarded.end(), b, b + l);
        return l;
      });
      CHECK(!s2.rxAtBoundary() && s2.rxFramer.skip == 2100 - 595 && s2.isLeHandle(0x0041));

      // Append a real Disconnection Complete right after the 2100-byte payload.
      std::vector<uint8_t> rest(bigAcl.begin() + 600, bigAcl.end());
      rest.insert(rest.end(), fakeDisc, fakeDisc + sizeof fakeDisc);
      s2.forwardRealRx(rest.data(), rest.size(), [&](const uint8_t *b, size_t l) {
        forwarded.insert(forwarded.end(), b, b + l);
        return l;
      });
      CHECK(s2.rxAtBoundary() && !s2.isLeHandle(0x0041) && forwarded.size() == bigAcl.size() + sizeof fakeDisc);

      // Oversized ISO frame (0x05, length 2200 in bits 0..13 with flags in bits 14..15) also drains cleanly.
      s2.addLeHandle(0x0042);
      std::vector<uint8_t> bigIso(5 + 2200, 0x55);
      bigIso[0] = 0x05; bigIso[1] = 0x42; bigIso[2] = 0x00;
      const uint16_t isoHdrLen = uint16_t(2200 | 0x8000u);
      bigIso[3] = uint8_t(isoHdrLen & 0xff); bigIso[4] = uint8_t(isoHdrLen >> 8);
      const uint8_t fakeDisc42[] = {0x04, 0x05, 0x04, 0x00, 0x42, 0x00, 0x13};
      std::memcpy(bigIso.data() + 12, fakeDisc42, sizeof fakeDisc42);
      s2.forwardRealRx(bigIso.data(), bigIso.size(), [](const uint8_t *, size_t l) { return l; });
      CHECK(s2.rxAtBoundary() && s2.isLeHandle(0x0042));
    }

    // 3c. Enhanced SCO path normalization (0x043d / 0x043e), random Own_Address_Type stripping, and enableLeMaskPatch vs enableLeReadyEvents.
    {
      ErhaiBtHciShim s3;
      s3.resetController();
      auto feedTx = [&](const std::vector<uint8_t> &pkt) {
        size_t p = 0;
        const int act = s3.pullFrame([&](uint8_t *dst, uint32_t max) -> uint32_t {
          const size_t n = (pkt.size() - p < max) ? (pkt.size() - p) : size_t(max);
          if (n) std::memcpy(dst, pkt.data() + p, n);
          p += n;
          return uint32_t(n);
        });
        CHECK(act == 1 && s3.txHave == pkt.size());
        std::vector<uint8_t> out(s3.txBuf, s3.txBuf + s3.txHave);
        s3.consumeForwarded();
        return out;
      };

      // 0x043d (59 B params): inPath=0x01 (PCM) -> forced to 0x00 + fmt/msb/unit cleared; outPath=0xff (test) preserved.
      std::vector<uint8_t> sco59(4 + 59, 0);
      sco59[0] = 0x01; sco59[1] = 0x3d; sco59[2] = 0x04; sco59[3] = 59;
      sco59[4 + 46] = 0xaa; sco59[4 + 48] = 0xbb; sco59[4 + 50] = 0x01; sco59[4 + 52] = 0x08;
      sco59[4 + 47] = 0xcc; sco59[4 + 49] = 0xdd; sco59[4 + 51] = 0xff; sco59[4 + 53] = 0x09;
      auto out59 = feedTx(sco59);
      CHECK(out59[4 + 50] == 0x00 && out59[4 + 52] == 0x00 && out59[4 + 46] == 0x00 && out59[4 + 48] == 0x00);
      CHECK(out59[4 + 51] == 0xff && out59[4 + 53] == 0x09 && out59[4 + 47] == 0xcc);

      // 0x043e (63 B params, base=4): both paths PCM -> normalized to HCI 0x00.
      std::vector<uint8_t> sco63(4 + 63, 0);
      sco63[0] = 0x01; sco63[1] = 0x3e; sco63[2] = 0x04; sco63[3] = 63;
      sco63[4 + 4 + 50] = 0x02; sco63[4 + 4 + 52] = 0x10;
      sco63[4 + 4 + 51] = 0x00; sco63[4 + 4 + 53] = 0x10;
      auto out63 = feedTx(sco63);
      CHECK(out63[4 + 4 + 50] == 0x00 && out63[4 + 4 + 52] == 0x00 && out63[4 + 4 + 51] == 0x00 && out63[4 + 4 + 53] == 0x00);

      // Random address stripping before 0x2005 / 0x2035, then preserved once programmed, and 0x200c boolean clamping.
      std::vector<uint8_t> scan7 = {0x01, 0x0b, 0x20, 7, 0x01, 0x10, 0x00, 0x10, 0x00, 0x01, 0x00};
      CHECK(feedTx(scan7)[4 + 5] == 0x00);
      std::vector<uint8_t> extAdv25(4 + 25, 0);
      extAdv25[0] = 0x01; extAdv25[1] = 0x36; extAdv25[2] = 0x20; extAdv25[3] = 25;
      extAdv25[4 + 0] = 2; extAdv25[4 + 10] = 0x03;  // handle 2, RPA-or-random 0x03 -> stripped to 0x02
      CHECK(feedTx(extAdv25)[4 + 10] == 0x02);
      // Program per-set random address for handle 2 (0x2035), verify preserved, then remove set (0x203c) -> stripped again.
      std::vector<uint8_t> setAdvRand = {0x01, 0x35, 0x20, 7, 2, 0x11, 0x22, 0x33, 0x44, 0x55, 0xc6};
      (void)feedTx(setAdvRand);
      CHECK(feedTx(extAdv25)[4 + 10] == 0x03);
      (void)feedTx({0x01, 0x3c, 0x20, 1, 2});
      CHECK(feedTx(extAdv25)[4 + 10] == 0x02);
      // Program global LE random address (0x2005) -> 0x200b/0x2041/0x2043 keep random bit; 0x200c clamps >1 to 1.
      (void)feedTx({0x01, 0x05, 0x20, 6, 1, 2, 3, 4, 5, 0xc0});
      CHECK(feedTx(scan7)[4 + 5] == 0x01);
      auto clamped = feedTx({0x01, 0x0c, 0x20, 2, 0x05, 0x09});
      CHECK(clamped[4] == 1 && clamped[5] == 1);

      // Decoupled enableLeMaskPatch vs enableLeReadyEvents:
      s3.resetController();
      s3.enableLeMaskPatch = false;
      s3.enableLeReadyEvents = true;
      auto maskNoPatch = feedTx({0x01, 0x01, 0x20, 8, 0x1f, 0x00, 0, 0, 0, 0x01, 0, 0});
      // PAwR bit 40 is still stripped, while DLE (0x40) and PHY (0x08 in byte 1) are NOT forced in when enableLeMaskPatch=false!
      CHECK(maskNoPatch[4] == 0x1f && maskNoPatch[5] == 0x00 && (maskNoPatch[9] & 0x01u) == 0);
    }

    // 3d. H4LeAclPbPatcher removes reused BR/EDR (0x03) & SCO (0x2c) handles and skips inter-packet IBS bytes without resyncs.
    {
      H4LeAclPbPatcher pb2;
      const uint8_t leConn[] = {0x3e, 0x05, 0x01, 0x00, 0x12, 0x00, 0x00};
      pb2.onEvent(leConn, sizeof leConn);
      const uint8_t brConn[] = {0x03, 11, 0x00, 0x12, 0x00, 1, 2, 3, 4, 5, 6, 0x01, 0x00};
      pb2.onEvent(brConn, sizeof brConn);  // Handle 0x0012 reused by BR/EDR!
      uint8_t txWithIbs[] = {kIbsWakeInd, kIbsWakeAck, kH4Acl, 0x12, 0x20, 0x01, 0x00, 0x99, kIbsSleepInd};
      pb2.patch(txWithIbs, sizeof txWithIbs);
      CHECK(txWithIbs[4] == 0x20 && pb2.stats().patched == 0 && pb2.stats().resyncs == 0);

      pb2.onEvent(leConn, sizeof leConn);
      const uint8_t scoConn[] = {0x2c, 17, 0x00, 0x12, 0x00, 1, 2, 3, 4, 5, 6, 0x02, 0, 0, 0, 0, 0, 0, 0};
      pb2.onEvent(scoConn, sizeof scoConn);
      pb2.patch(txWithIbs, sizeof txWithIbs);
      CHECK(txWithIbs[4] == 0x20 && pb2.stats().patched == 0 && pb2.stats().resyncs == 0);
    }
  }
  // 4. boardIdOverride selects board-specific NVM (.b2e) when hardware board id is absent/zero, with .bin fallback.
  {
    static uint8_t nvm[16384];
    {
      Sim s;
      stock(s);
      s.noBoardId = true;
      SetupOptions o;
      o.boardIdOverride = 0x2e;
      SetupResult r;
      CHECK(qcaSetup(simIo(s), o, r, nvm, sizeof nvm) == kSetupOk);
      CHECK(!r.boardIdRead && r.boardId == 0 && !strcmp(r.nvm, "gngbtnv20.b2e") && r.nvmByOverride && !r.nvmFallback);
    }
    {
      Sim s;
      stock(s);
      s.noBoardId = true;
      s.files.erase("gngbtnv20.b2e");
      s.expect[Sim::kNvm] = uint32_t(s.files["gngbtnv20.bin"].size());
      SetupOptions o;
      o.boardIdOverride = 0x2e;
      SetupResult r;
      CHECK(qcaSetup(simIo(s), o, r, nvm, sizeof nvm) == kSetupOk);
      CHECK(!strcmp(r.nvm, "gngbtnv20.bin") && !r.nvmByOverride && r.nvmFallback);
    }
  }
}

int main()
{
  testSurveyGates();
  testDecoders();
  testSmmu();
  testClockPlan();
  testUartPlan();
  testH4();
  testH4LengthLimits();
  testUartRing();
  testLeMask();
  testLeReady();
  testRadioRssi();
  testCodec();
  testSetup();
  testRcgTable();
  testPawrAndLeAclPbAndErhaiShim();
  if (failures) {
    std::printf("bt_host: %d failure(s)\n", failures);
    return 1;
  }
  std::printf("bt_host: all tests passed\n");
  return 0;
}
