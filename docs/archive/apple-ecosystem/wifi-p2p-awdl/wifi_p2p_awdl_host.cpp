// SPDX-License-Identifier: BSD-2-Clause-Patent
// Clean-room IEEE 802.11 / AWDL Phase 2a & 2b host tests: AWDL Action frame codec,
// TLV roundtrips, bounds safety on malformed/truncated buffers, deterministic master
// election, channel-slot progression, WCN7860 WMI VDEV_CREATE/DELETE + START/STOP_SCAN
// ROC + MGMT_TX_SEND encoders, vdev 1 lifecycle, STA preemption, < 50 ms sleep quiesce,
// PSF TX/RX loopback, and NativeSandboxGrantProcess / VIRTUAL_IF_ROLE (req 96) invariants.
#include "awdl_owl_proto.h"

#ifdef WITH_PIANOWIFI_HEADERS
#include "WifiAwdlP2b.h"
#endif

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <utility>
#include <vector>

using namespace pianowifi::awdl;

static int gChecks = 0;
static int gFailures = 0;

#define CHECK(cond)                                                       \
  do {                                                                    \
    ++gChecks;                                                            \
    if (!(cond)) {                                                        \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);         \
      ++gFailures;                                                        \
    }                                                                     \
  } while (0)

static uint32_t readLe32(const uint8_t *p)
{
  return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) |
         (uint32_t(p[3]) << 24);
}

static void testActionFrameAndAllTlvsRoundtrip()
{
  uint8_t frame[512] = {};
  AwdlActionHeader hdr;
  const uint8_t sa[6] = {0x02, 0x50, 0x49, 0x41, 0x4e, 0x04};
  const uint8_t master[6] = {0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0x01};
  std::memcpy(hdr.sa, sa, 6);
  hdr.seqNumber = 0x2a5;
  hdr.version = kAwdlVersion10;
  hdr.subtype = kAwdlSubtypeMif;
  hdr.phyTxTimeUs = 0x12345678u;
  hdr.targetTxTimeUs = 0x12345790u;

  const uint32_t hdrBytes = encodeActionHeader(frame, sizeof(frame), hdr);
  CHECK(hdrBytes == kAwdlActionFrameHeaderBytes);
  CHECK(frame[0] == 0xd0 && frame[24] == 0x7f);
  CHECK(frame[25] == 0x00 && frame[26] == 0x17 && frame[27] == 0xf2);
  CHECK(frame[28] == 0x08 && frame[29] == 0x10 && frame[30] == 0x03);

  TlvWriter w{frame, sizeof(frame), hdrBytes, false};

  SyncParams sp;
  sp.nextAwChannel = 44;
  sp.txCounter = 77;
  sp.masterChannel = 6;
  sp.guardTime = 2;
  sp.awPeriod = 16;
  sp.afPeriod = 110;
  sp.awExtLength = 16;
  sp.awComLength = 16;
  sp.remainingAwLength = -4;
  std::memcpy(sp.masterAddr, master, 6);
  sp.awSeqNumber = 1234;
  CHECK(encodeSyncParams(w, sp));

  ElectionParams ep;
  ep.flags = 0x03;
  ep.id = 0x1234;
  ep.distanceToMaster = 1;
  std::memcpy(ep.masterAddr, master, 6);
  ep.masterMetric = 5000;
  ep.selfMetric = 3500;
  ep.masterCounter = 99;
  CHECK(encodeElectionParams(w, ep));
  CHECK(encodeElectionParamsV2(w, ep));

  ChannelSeq cs = makeDefaultSocialChannelSeq();
  CHECK(encodeChannelSeq(w, cs));

  Arpa arpa;
  arpa.flags = 1;
  arpa.hostLen = 11;
  std::memcpy(arpa.host, "piano.local", 12);
  CHECK(encodeArpa(w, arpa));

  DataPathState dp;
  dp.flags = 0x0015;
  dp.countryCode[0] = 'C';
  dp.countryCode[1] = 'N';
  dp.socialChannels = 0x0007;
  std::memcpy(dp.awdlAddr, sa, 6);
  dp.extFlags = 0x0003;
  dp.hasInfra = true;
  std::memcpy(dp.infraBssid, master, 6);
  dp.infraChannel = 149;
  CHECK(encodeDataPathState(w, dp));

  SyncTree st;
  st.count = 2;
  std::memcpy(st.addrs[0], master, 6);
  std::memcpy(st.addrs[1], sa, 6);
  CHECK(encodeSyncTree(w, st));

  Version ver{10, 2, kDevClassMacOs};
  CHECK(encodeVersion(w, ver));
  CHECK(!w.overflow);

  AwdlActionHeader decHdr;
  uint32_t payloadOff = 0;
  CHECK(decodeActionHeader(frame, w.offset, decHdr, payloadOff));
  CHECK(payloadOff == kAwdlActionFrameHeaderBytes);
  CHECK(decHdr.seqNumber == hdr.seqNumber);
  CHECK(decHdr.subtype == kAwdlSubtypeMif);
  CHECK(decHdr.phyTxTimeUs == hdr.phyTxTimeUs);
  CHECK(decHdr.targetTxTimeUs == hdr.targetTxTimeUs);
  CHECK(std::memcmp(decHdr.sa, sa, 6) == 0);

  TlvCursor cur{frame + payloadOff, w.offset - payloadOff, 0, false};
  TlvRef ref;
  int seenMask = 0;
  while (cur.next(ref)) {
    if (ref.type == kTlvSyncParams) {
      SyncParams d;
      CHECK(decodeSyncParams(ref, d));
      CHECK(d.nextAwChannel == 44 && d.txCounter == 77 && d.masterChannel == 6);
      CHECK(d.remainingAwLength == -4 && d.awSeqNumber == 1234);
      CHECK(std::memcmp(d.masterAddr, master, 6) == 0);
      seenMask |= 1 << 0;
    } else if (ref.type == kTlvElectionParams) {
      ElectionParams d;
      CHECK(decodeElectionParams(ref, d));
      CHECK(d.id == 0x1234 && d.distanceToMaster == 1);
      CHECK(d.masterMetric == 5000 && d.selfMetric == 3500);
      seenMask |= 1 << 1;
    } else if (ref.type == kTlvElectionParamsV2) {
      ElectionParams d;
      CHECK(decodeElectionParamsV2(ref, d));
      CHECK(d.masterCounter == 99 && d.masterMetric == 5000);
      seenMask |= 1 << 2;
    } else if (ref.type == kTlvChannelSeq) {
      ChannelSeq d;
      CHECK(decodeChannelSeq(ref, d));
      CHECK(d.count == 16 && d.encoding == kChanSeqOpClass && d.stepCount == 3);
      CHECK(d.slots[0].channel == 6 && d.slots[2].channel == 44 && d.slots[4].channel == 149);
      seenMask |= 1 << 3;
    } else if (ref.type == kTlvArpa) {
      Arpa d;
      CHECK(decodeArpa(ref, d));
      CHECK(d.flags == 1 && d.hostLen == 11 && std::strcmp(d.host, "piano.local") == 0);
      seenMask |= 1 << 4;
    } else if (ref.type == kTlvDataPathState) {
      DataPathState d;
      CHECK(decodeDataPathState(ref, d));
      CHECK(d.flags == 0x0015 && d.countryCode[0] == 'C' && d.countryCode[1] == 'N');
      CHECK(d.hasInfra && d.infraChannel == 149);
      seenMask |= 1 << 5;
    } else if (ref.type == kTlvSyncTree) {
      SyncTree d;
      CHECK(decodeSyncTree(ref, d));
      CHECK(d.count == 2 && std::memcmp(d.addrs[0], master, 6) == 0);
      CHECK(std::memcmp(d.addrs[1], sa, 6) == 0);
      seenMask |= 1 << 6;
    } else if (ref.type == kTlvVersion) {
      Version d;
      CHECK(decodeVersion(ref, d));
      CHECK(d.majorVersion == 10 && d.minorVersion == 2 && d.deviceClass == kDevClassMacOs);
      seenMask |= 1 << 7;
    }
  }
  CHECK(!cur.error);
  CHECK(seenMask == 0xff);
}

static void testMalformedAndBoundsSafety()
{
  uint8_t buf[64] = {};
  AwdlActionHeader hdr;
  uint32_t off = 0;

  CHECK(encodeActionHeader(nullptr, sizeof(buf), hdr) == 0);
  CHECK(encodeActionHeader(buf, kAwdlActionFrameHeaderBytes - 1, hdr) == 0);
  CHECK(!decodeActionHeader(buf, kAwdlActionFrameHeaderBytes - 1, hdr, off));

  CHECK(encodeActionHeader(buf, sizeof(buf), hdr) == kAwdlActionFrameHeaderBytes);
  // Corrupt OUI
  buf[26] = 0x18;
  CHECK(!decodeActionHeader(buf, sizeof(buf), hdr, off));
  buf[26] = 0x17;
  // Corrupt AWDL type
  buf[28] = 0x09;
  CHECK(!decodeActionHeader(buf, sizeof(buf), hdr, off));

  // Truncated TLV header (only 2 bytes left)
  uint8_t badTlv[8] = {kTlvVersion, 0x02};
  TlvCursor c1{badTlv, 2, 0, false};
  TlvRef r;
  CHECK(!c1.next(r) && c1.error);

  // TLV length larger than remaining buffer
  uint8_t badLen[6] = {kTlvSyncParams, 0x20, 0x00, 0x01, 0x02, 0x03};
  TlvCursor c2{badLen, sizeof(badLen), 0, false};
  CHECK(!c2.next(r) && c2.error);

  // SyncTree non-multiple of 6 and >16 nodes rejected
  uint8_t badTree[7] = {};
  TlvRef treeRef1{kTlvSyncTree, 7, badTree};
  SyncTree st;
  CHECK(!decodeSyncTree(treeRef1, st));

  uint8_t hugeTree[17 * 6] = {};
  TlvRef treeRef2{kTlvSyncTree, sizeof(hugeTree), hugeTree};
  CHECK(!decodeSyncTree(treeRef2, st));

  // ARPA oversized hostname rejected
  uint8_t badArpa[70] = {0x00, 64};
  TlvRef arpaRef{kTlvArpa, sizeof(badArpa), badArpa};
  Arpa a;
  CHECK(!decodeArpa(arpaRef, a));

  // Writer overflow guard
  uint8_t tiny[10] = {};
  TlvWriter w{tiny, sizeof(tiny), 0, false};
  SyncParams sp;
  CHECK(!encodeSyncParams(w, sp) && w.overflow);
}

static void testMasterElectionDeterminism()
{
  ElectionCandidate a, b, c;
  a.masterMetric = 4000;
  a.selfMetric = 4000;
  a.masterCounter = 10;
  a.distanceToMaster = 0;
  std::memcpy(a.masterAddr, "\x02\x00\x00\x00\x00\x01", 6);
  std::memcpy(a.selfAddr, a.masterAddr, 6);

  b = a;
  b.masterMetric = 4500;
  CHECK(compareElectionCandidates(b, a) > 0);
  CHECK(compareElectionCandidates(a, b) < 0);

  // Equal metrics & counters -> lower hop distance wins
  c = a;
  c.distanceToMaster = 2;
  CHECK(compareElectionCandidates(a, c) > 0);
  CHECK(compareElectionCandidates(c, a) < 0);

  // All metrics equal -> MAC tie-breaker guarantees total strict order
  ElectionCandidate d = a;
  d.masterAddr[5] = 0x02;
  CHECK(compareElectionCandidates(d, a) > 0);
  CHECK(compareElectionCandidates(a, d) < 0);
  CHECK(compareElectionCandidates(a, a) == 0);
}

static void testChannelScheduleProgression()
{
  ChannelSeq cs = makeDefaultSocialChannelSeq();
  // stepCount = 3 => 4 consecutive AW slots per entry
  CHECK(channelAtAwSlot(cs, 0) == 6);
  CHECK(channelAtAwSlot(cs, 3) == 6);
  CHECK(channelAtAwSlot(cs, 4) == 6);   // slot 1 = 6
  CHECK(channelAtAwSlot(cs, 8) == 44);  // slot 2 = 44
  CHECK(channelAtAwSlot(cs, 16) == 149);  // slot 4 = 149
  CHECK(channelAtAwSlot(cs, 64) == 6);    // wraps cleanly

  // Fill channel fallback when slot channel == 0
  cs.slots[1].channel = 0;
  cs.fillChannel = 149;
  CHECK(channelAtAwSlot(cs, 4) == 149);
}

static void testWmiBuildersLayout()
{
  // Test P2P_DEVICE VDEV_CREATE
  uint8_t cmdBuf[256] = {};
  const uint8_t mac[6] = {0x02, 0x50, 0x49, 0x41, 0x4e, 0x08};
  const uint32_t vdevLen = wmi::buildVdevCreateTyped(
      cmdBuf, sizeof(cmdBuf), 1, wmi::kVdevTypeStation,
      wmi::kVdevSubtypeP2pDevice, mac, 0, 2);
  // 4 (hdr) + 4 (tlv) + 44 (11 words) + 4 (array tlv) + 32 (2 * 16) = 88 bytes
  CHECK(vdevLen == 88);
  CHECK(readLe32(cmdBuf) == wmi::kCmdVdevCreate);
  CHECK(readLe32(cmdBuf + 4) == ((wmi::kTagVdevCreateCmd << 16) | 44u));
  CHECK(readLe32(cmdBuf + 8) == 1u);
  CHECK(readLe32(cmdBuf + 12) == wmi::kVdevTypeStation);
  CHECK(readLe32(cmdBuf + 16) == wmi::kVdevSubtypeP2pDevice);
  CHECK(std::memcmp(cmdBuf + 20, mac, 6) == 0);
  CHECK(readLe32(cmdBuf + 52) == ((wmi::kTagArrayStruct << 16) | 32u));
  CHECK(readLe32(cmdBuf + 56) == ((wmi::kTagVdevTxrxStreams << 16) | 12u));
  CHECK(readLe32(cmdBuf + 64) == 2u);

  // Test MONITOR VDEV_CREATE
  const uint32_t monLen = wmi::buildVdevCreateTyped(
      cmdBuf, sizeof(cmdBuf), 2, wmi::kVdevTypeMonitor, wmi::kVdevSubtypeNone,
      mac, 0, 2);
  CHECK(monLen == 88);
  CHECK(readLe32(cmdBuf + 12) == wmi::kVdevTypeMonitor);
  CHECK(readLe32(cmdBuf + 16) == wmi::kVdevSubtypeNone);

  // Test MGMT_TX_SEND for a 71-byte AWDL Action Frame (inline clipped to 64, 4B aligned)
  uint8_t actionFrame[71] = {};
  AwdlActionHeader hdr;
  std::memcpy(hdr.sa, mac, 6);
  CHECK(encodeActionHeader(actionFrame, sizeof(actionFrame), hdr) ==
        kAwdlActionFrameHeaderBytes);

  const uint32_t txLen = wmi::buildMgmtTxAction(
      cmdBuf, sizeof(cmdBuf), 1, 0xbeef0001u, 5745u, 0x0000000123456000ull,
      actionFrame, sizeof(actionFrame));
  // 4 (hdr) + 4 (tlv) + 32 (8 words) + 4 (array byte tlv) + 64 (inline capped) = 108
  CHECK(txLen == 108);
  CHECK(readLe32(cmdBuf) == wmi::kCmdMgmtTxSend);
  CHECK(readLe32(cmdBuf + 4) == ((wmi::kTagMgmtTxSendCmd << 16) | 32u));
  CHECK(readLe32(cmdBuf + 8) == 1u);
  CHECK(readLe32(cmdBuf + 12) == 0xbeef0001u);
  CHECK(readLe32(cmdBuf + 16) == 5745u);
  CHECK(readLe32(cmdBuf + 20) == 0x23456000u);
  CHECK(readLe32(cmdBuf + 24) == 0x00000001u);
  CHECK(readLe32(cmdBuf + 28) == 71u);
  CHECK(readLe32(cmdBuf + 32) == 64u);
  CHECK(readLe32(cmdBuf + 40) == ((wmi::kTagArrayByte << 16) | 64u));
  CHECK(std::memcmp(cmdBuf + 44, actionFrame, 64) == 0);

  // Short frame (45 bytes -> 48 padded in TLV)
  const uint32_t shortTx = wmi::buildMgmtTxAction(
      cmdBuf, sizeof(cmdBuf), 1, 2, 2437u, 0x80000000ull, actionFrame, 45);
  CHECK(shortTx == 4u + 4u + 32u + 4u + 48u);
  CHECK(readLe32(cmdBuf + 40) == ((wmi::kTagArrayByte << 16) | 48u));

  // Overflow guard on tiny buffer
  CHECK(wmi::buildMgmtTxAction(cmdBuf, 32, 1, 2, 2437u, 0x80000000ull,
                               actionFrame, 45) == 0);
}

static void testGrantListAndVirtualIfRoleContract()
{
  static constexpr const char kPrePrepGrants[] =
      "airportd,sharingd,wifip2pd,wifivelocityd,ControlCenter,SystemUIServer,"
      "WiFiAgent,System Settings,configd,symptomsd,nesessionmanager,UserEventAgent";
  static constexpr const char kGrants[] =
      "airportd,sharingd,wifip2pd,wifivelocityd,ControlCenter,SystemUIServer,"
      "WiFiAgent,System Settings,configd,symptomsd,nesessionmanager,UserEventAgent,"
      "AirPlayXPCHelper";
  CHECK(!sandboxGrantListMatches(kPrePrepGrants, "AirPlayXPCHelper"));
  CHECK(sandboxGrantListMatches(kGrants, "airportd"));
  CHECK(sandboxGrantListMatches(kGrants, "wifip2pd"));
  CHECK(sandboxGrantListMatches(kGrants, "sharingd"));
  CHECK(sandboxGrantListMatches(kGrants, "AirPlayXPCHelper"));
  // Exact match only (no prefix/substring matches)
  CHECK(!sandboxGrantListMatches(kGrants, "airport"));
  CHECK(!sandboxGrantListMatches(kGrants, "airportd2"));
  CHECK(!sandboxGrantListMatches(kGrants, "sharing"));
  CHECK(!sandboxGrantListMatches(kGrants, "AirPlay"));
  CHECK(!sandboxGrantListMatches(kGrants, "AirPlayXPCHelper2"));
  CHECK(!sandboxGrantListMatches(kGrants, ""));
  CHECK(!sandboxGrantListMatches("", "airportd"));
}

static void testPassiveMgmtRxClassifier()
{
  // 1. Valid PSF Action frame -> kAwdlPsf
  const uint8_t srcMac[6] = {0x8e, 0xc7, 0xdf, 0xb9, 0x38, 0x51};
  AwdlActionHeader hdr;
  std::memcpy(hdr.sa, srcMac, 6);
  hdr.subtype = kAwdlSubtypePsf;
  hdr.phyTxTimeUs = 0x11223344u;
  hdr.targetTxTimeUs = 0x55667788u;

  uint8_t frame[256] = {};
  const uint32_t hlen = encodeActionHeader(frame, sizeof(frame), hdr);
  CHECK(hlen == kAwdlActionFrameHeaderBytes);
  TlvWriter w{frame + hlen, uint32_t(sizeof(frame) - hlen), 0, false};
  SyncParams sp;
  std::memcpy(sp.masterAddr, srcMac, 6);
  CHECK(encodeSyncParams(w, sp));
  const uint32_t totalLen = hlen + w.offset;

  RxAwdlSummary sum;
  CHECK(classifyMgmtRxAwdlFrame(frame, totalLen, sum) == RxAwdlClass::kAwdlPsf);
  CHECK(sum.tlvCount == 1 && sum.subtype == kAwdlSubtypePsf);
  CHECK(std::memcmp(sum.sa, srcMac, 6) == 0);
  CHECK(sum.phyTxTimeUs == 0x11223344u && sum.targetTxTimeUs == 0x55667788u);

  // 1b. Valid MIF (0x03) with 0 TLVs (exact 40-byte frame) and with TLV -> kAwdlMif
  AwdlActionHeader mifHdr = hdr;
  mifHdr.subtype = kAwdlSubtypeMif;
  uint8_t mifFrame[128] = {};
  const uint32_t mifHlen = encodeActionHeader(mifFrame, sizeof(mifFrame), mifHdr);
  CHECK(mifHlen == kAwdlActionFrameHeaderBytes);
  CHECK(classifyMgmtRxAwdlFrame(mifFrame, mifHlen, sum) == RxAwdlClass::kAwdlMif);
  CHECK(sum.tlvCount == 0 && sum.subtype == kAwdlSubtypeMif);
  TlvWriter mw{mifFrame + mifHlen, uint32_t(sizeof(mifFrame) - mifHlen), 0, false};
  Version ver{10, 2, kDevClassIos};
  CHECK(encodeVersion(mw, ver));
  CHECK(classifyMgmtRxAwdlFrame(mifFrame, mifHlen + mw.offset, sum) ==
        RxAwdlClass::kAwdlMif);
  CHECK(sum.tlvCount == 1 && sum.subtype == kAwdlSubtypeMif);

  // 2. Non-AWDL frames -> kOther
  uint8_t beacon[48] = {};
  beacon[0] = 0x80;  // Beacon
  CHECK(classifyMgmtRxAwdlFrame(beacon, sizeof(beacon), sum) == RxAwdlClass::kOther);

  uint8_t probeResp[48] = {};
  probeResp[0] = 0x50;  // Probe Response
  CHECK(classifyMgmtRxAwdlFrame(probeResp, sizeof(probeResp), sum) ==
        RxAwdlClass::kOther);

  uint8_t auth[48] = {};
  auth[0] = 0xb0;  // Authentication
  CHECK(classifyMgmtRxAwdlFrame(auth, sizeof(auth), sum) == RxAwdlClass::kOther);

  uint8_t baAction[48] = {};
  baAction[0] = kDot11FcTypeMgmtAction;
  baAction[24] = 0x03;  // Block Ack Action
  CHECK(classifyMgmtRxAwdlFrame(baAction, sizeof(baAction), sum) ==
        RxAwdlClass::kOther);

  uint8_t saQuery[48] = {};
  saQuery[0] = kDot11FcTypeMgmtAction;
  saQuery[24] = 0x08;
  CHECK(classifyMgmtRxAwdlFrame(saQuery, sizeof(saQuery), sum) == RxAwdlClass::kOther);

  uint8_t wfaP2p[48] = {};
  wfaP2p[0] = kDot11FcTypeMgmtAction;
  wfaP2p[24] = kDot11CategoryVendorSpecific;
  wfaP2p[25] = 0x50;
  wfaP2p[26] = 0x6f;
  wfaP2p[27] = 0x9a;
  wfaP2p[28] = 0x09;
  CHECK(classifyMgmtRxAwdlFrame(wfaP2p, sizeof(wfaP2p), sum) == RxAwdlClass::kOther);

  uint8_t appleOther[48] = {};
  std::memcpy(appleOther, mifFrame, sizeof(appleOther));
  appleOther[28] = 0x09;  // Apple Vendor Action, type != 0x08
  CHECK(classifyMgmtRxAwdlFrame(appleOther, sizeof(appleOther), sum) ==
        RxAwdlClass::kOther);

  // 3. Malformed inputs -> kMalformed
  CHECK(classifyMgmtRxAwdlFrame(nullptr, 64, sum) == RxAwdlClass::kMalformed);
  CHECK(classifyMgmtRxAwdlFrame(frame, kDot11HeaderBytes - 1u, sum) ==
        RxAwdlClass::kMalformed);
  CHECK(classifyMgmtRxAwdlFrame(frame, kDot11HeaderBytes + 2u, sum) ==
        RxAwdlClass::kMalformed);
  CHECK(classifyMgmtRxAwdlFrame(frame, kAwdlActionFrameHeaderBytes - 5u, sum) ==
        RxAwdlClass::kMalformed);

  frame[1] = 0x40;
  CHECK(classifyMgmtRxAwdlFrame(frame, totalLen, sum) == RxAwdlClass::kMalformed);
  frame[1] = 0x00;

  frame[10] |= 0x01;  // multicast SA
  CHECK(classifyMgmtRxAwdlFrame(frame, totalLen, sum) == RxAwdlClass::kMalformed);
  std::memcpy(frame + 10, srcMac, 6);

  std::memset(frame + 10, 0, 6);  // zero SA
  CHECK(classifyMgmtRxAwdlFrame(frame, totalLen, sum) == RxAwdlClass::kMalformed);
  std::memcpy(frame + 10, srcMac, 6);

  frame[29] = 0x20;  // bad AWDL version
  CHECK(classifyMgmtRxAwdlFrame(frame, totalLen, sum) == RxAwdlClass::kMalformed);
  frame[29] = kAwdlVersion10;

  frame[30] = 0x01;  // unknown AWDL subtype
  CHECK(classifyMgmtRxAwdlFrame(frame, totalLen, sum) == RxAwdlClass::kMalformed);
  frame[30] = kAwdlSubtypePsf;

  CHECK(classifyMgmtRxAwdlFrame(frame, totalLen - 2u, sum) == RxAwdlClass::kMalformed);
  uint8_t trailingByte[41] = {};
  std::memcpy(trailingByte, mifFrame, 40);
  trailingByte[40] = 0x15;  // 1-byte truncated TLV header
  CHECK(classifyMgmtRxAwdlFrame(trailingByte, sizeof(trailingByte), sum) ==
        RxAwdlClass::kMalformed);

  uint8_t oversized[1501] = {};
  CHECK(classifyMgmtRxAwdlFrame(oversized, sizeof(oversized), sum) ==
        RxAwdlClass::kMalformed);
}

static void testSecondaryMacDerivationAndPlacement()
{
  // Already locally-administered primary MAC from r5 (02:00:00:00:00:01).
  const uint8_t primary[6] = {0x8e, 0xc7, 0xdf, 0xb9, 0x38, 0x51};
  uint8_t s1[6] = {}, s2[6] = {}, s3[6] = {}, bad[6] = {};
  CHECK(!deriveSecondaryP2pMac(primary, 0, bad));
  CHECK(!deriveSecondaryP2pMac(primary, 4, bad));
  CHECK(deriveSecondaryP2pMac(primary, 1, s1));
  CHECK(deriveSecondaryP2pMac(primary, 2, s2));
  CHECK(deriveSecondaryP2pMac(primary, 3, s3));

  CHECK((s1[0] & 0x03u) == 0x02u && std::memcmp(s1, primary, 6) != 0);
  CHECK((s2[0] & 0x03u) == 0x02u && std::memcmp(s2, primary, 6) != 0);
  CHECK((s3[0] & 0x03u) == 0x02u && std::memcmp(s3, primary, 6) != 0);
  CHECK(std::memcmp(s1, s2, 6) != 0 && std::memcmp(s2, s3, 6) != 0 &&
        std::memcmp(s1, s3, 6) != 0);

  // Owly Shared/Exclusive/OffChannel/None placement rules.
  CHECK(selectAwdlPlacement(true, 6, false, false) == AwdlPlacement::kSharedSocial);
  CHECK(selectAwdlPlacement(true, 44, false, false) == AwdlPlacement::kSharedSocial);
  CHECK(selectAwdlPlacement(true, 149, false, false) == AwdlPlacement::kSharedSocial);
  CHECK(selectAwdlPlacement(false, 0, false, false) == AwdlPlacement::kExclusiveSocial);
  CHECK(selectAwdlPlacement(true, 52, false, false) == AwdlPlacement::kNone);
  CHECK(selectAwdlPlacement(true, 52, false, true) == AwdlPlacement::kOffChannelRoc);
  CHECK(selectAwdlPlacement(true, 44, true, true) == AwdlPlacement::kNone);
}

static void testRocStateMachineAndWmiServiceCaps()
{
  RocController roc;
  CHECK(!roc.request(5260u, 64u, 1000ull));  // ch 52 DFS not allowed social freq
  CHECK(!roc.request(5220u, 10u, 1000ull));  // < 16 ms
  CHECK(!roc.request(5220u, 5001u, 1000ull)); // > 5000 ms
  CHECK(roc.request(5220u, 64u, 1000ull));
  CHECK(roc.state == RocState::kStarting && roc.onForeignChan(1005ull));
  CHECK(roc.state == RocState::kOnChannel && !roc.onTick(1050ull));
  CHECK(roc.onTick(1069ull) && roc.state == RocState::kIdle);

  CHECK(roc.request(2437u, 128u, 2000ull) && roc.onForeignChan(2005ull));
  CHECK(roc.preempt(RocPreemptReason::kStaScan));
  CHECK(roc.state == RocState::kIdle &&
        roc.lastPreempt == RocPreemptReason::kStaScan);

  // Encode upstream ath12k enum wmi_tlv_service bits (52, 70, 76, 106, 123, 144, 145, 155, 159).
  uint32_t words[6] = {};
  const uint32_t setBits[] = {wmi::kSvcNan,
                              wmi::kSvcDualBandSimultaneous,
                              wmi::kSvcMgmtTxWmi,
                              wmi::kSvcP2pListenOffload,
                              wmi::kSvcOffchanTxWmi,
                              wmi::kSvcOffchanDataTid,
                              wmi::kSvcRxPromiscEnable,
                              wmi::kSvcSpoofMac,
                              wmi::kSvcDualBeaconMcc};
  for (uint32_t b : setBits) {
    words[b >> 5u] |= (1u << (b & 31u));
  }
  const wmi::WmiP2pCapabilities caps = wmi::parseWmiServiceBitmapP2pCaps(words, 6);
  CHECK(caps.nanSupported && caps.dbsSupported && caps.mgmtTxWmi &&
        caps.p2pListenOffload && !caps.multipleVdevRestart &&
        caps.offchanTxWmi && !caps.vdevLimitOffchan &&
        caps.offchanDataTid && caps.rxPromiscEnable &&
        caps.spoofMac && caps.dualBeaconMcc);
}

static void appendWmiTlv(std::vector<uint8_t> &buf, uint32_t tag,
                         const void *data, uint32_t len)
{
  const uint32_t padded = (len + 3u) & ~3u;
  const size_t base = buf.size();
  buf.resize(base + 4u + padded, 0);
  const uint32_t hdr = (len & wmi::kTlvLenMask) | ((tag & 0xffffu) << wmi::kTlvTagShift);
  detail::putLe32(buf.data() + base, hdr);
  if (len > 0 && data) {
    std::memcpy(buf.data() + base + 4u, data, len);
  }
}

static void testRealWmiServiceReadyAndAvailableTlvs()
{
  // Build real WMI_SERVICE_AVAILABLE (0x00003) payload: 0x22f + optional ext2 0x010.
  uint32_t availBody[5] = {};
  availBody[0] = 128u;  // wmi_service_segment_offset
  const uint32_t availBits[] = {
      wmi::kSvcOffchanDataTid,
      wmi::kSvcRxPromiscEnable,
      wmi::kSvcSpoofMac,
      wmi::kSvcDualBeaconMcc,
  };
  for (uint32_t b : availBits) {
    const uint32_t rel = b - 128u;
    availBody[1u + (rel >> 5u)] |= (1u << (rel & 31u));
  }
  uint8_t availLe[sizeof(availBody)] = {};
  for (uint32_t i = 0; i < 5u; ++i) detail::putLe32(availLe + i * 4u, availBody[i]);

  uint32_t ext2Words[2] = {};
  ext2Words[0] |= (1u << (260u - 256u));  // service 260
  ext2Words[1] |= (1u << (300u - 288u));  // service 300
  uint8_t ext2Le[sizeof(ext2Words)] = {};
  for (uint32_t i = 0; i < 2u; ++i) detail::putLe32(ext2Le + i * 4u, ext2Words[i]);

  std::vector<uint8_t> availPayload;
  appendWmiTlv(availPayload, wmi::kTagServiceAvailableEvent, availLe, sizeof(availLe));
  appendWmiTlv(availPayload, wmi::kTagArrayUint32, ext2Le, sizeof(ext2Le));

  // Build real WMI_SERVICE_READY (0x00001) payload: 0x020 + 0x010 (32 words, 4 bits/word).
  uint32_t readyFixed[32] = {};
  readyFixed[9] = 2u;
  uint8_t readyFixedLe[sizeof(readyFixed)] = {};
  for (uint32_t i = 0; i < 32u; ++i) detail::putLe32(readyFixedLe + i * 4u, readyFixed[i]);

  uint32_t readyBm[32] = {};
  const uint32_t readyBits[] = {
      wmi::kSvcNan,
      wmi::kSvcDualBandSimultaneous,
      wmi::kSvcMgmtTxWmi,
      98u,  // WMI_TLV_SERVICE_11AX
      wmi::kSvcP2pListenOffload,
      wmi::kSvcOffchanTxWmi,
  };
  for (uint32_t b : readyBits) {
    readyBm[b / 4u] |= (1u << (b % 4u));
  }
  // Upper 28 bits of word[120/4] set deliberately to prove bits 4..31 are ignored.
  readyBm[wmi::kSvcMultipleVdevRestart / 4u] |= 0xfffffff0u;
  uint8_t readyBmLe[sizeof(readyBm)] = {};
  for (uint32_t i = 0; i < 32u; ++i) detail::putLe32(readyBmLe + i * 4u, readyBm[i]);

  std::vector<uint8_t> readyPayload;
  appendWmiTlv(readyPayload, wmi::kTagServiceReadyEvent, readyFixedLe, sizeof(readyFixedLe));
  appendWmiTlv(readyPayload, wmi::kTagArrayUint32, readyBmLe, sizeof(readyBmLe));

  // Order 1: 0x00003 arrives BEFORE 0x00001 (matches live r8.2 telemetry dbg1.log:2425).
  wmi::WmiServiceBitmapAccumulator acc1;
  CHECK(wmi::parseWmiServiceAvailableTlv(acc1, availPayload.data(),
                                         uint32_t(availPayload.size())));
  CHECK(wmi::parseWmiServiceReadyTlv(acc1, readyPayload.data(),
                                     uint32_t(readyPayload.size())));
  CHECK(acc1.readySeen && acc1.availSeen);
  CHECK(acc1.readyBitmapWords == 32u && acc1.availEvents == 1u);
  CHECK(acc1.availSegOffset == 128u && acc1.availExt2Words == 2u);

  const wmi::WmiP2pCapabilities c1 = wmi::parseWmiServiceBitmapP2pCaps(acc1);
  CHECK(c1.nanSupported && c1.dbsSupported && c1.mgmtTxWmi &&
        c1.p2pListenOffload && !c1.multipleVdevRestart &&
        c1.offchanTxWmi && !c1.vdevLimitOffchan &&
        c1.offchanDataTid && c1.rxPromiscEnable &&
        c1.spoofMac && c1.dualBeaconMcc);
  CHECK(wmi::testWmiServiceBit(acc1.bits, wmi::kWmiSvcPackedWords, 98u));
  CHECK(wmi::testWmiServiceBit(acc1.bits, wmi::kWmiSvcPackedWords, 260u));
  CHECK(wmi::testWmiServiceBit(acc1.bits, wmi::kWmiSvcPackedWords, 300u));
  CHECK(!wmi::testWmiServiceBit(acc1.bits, wmi::kWmiSvcPackedWords, 261u));

  // Order 2: 0x00001 arrives BEFORE 0x00003 -> identical accumulated bitmap.
  wmi::WmiServiceBitmapAccumulator acc2;
  CHECK(wmi::parseWmiServiceReadyTlv(acc2, readyPayload.data(),
                                     uint32_t(readyPayload.size())));
  CHECK(wmi::parseWmiServiceAvailableTlv(acc2, availPayload.data(),
                                         uint32_t(availPayload.size())));
  CHECK(std::memcmp(acc1.bits, acc2.bits, sizeof(acc1.bits)) == 0);

  // Non-32-aligned segment offset (129) + out-of-range offset (0xffffffff) safety.
  wmi::WmiServiceBitmapAccumulator unalignedAcc;
  uint32_t oddBody[5] = {129u, 0x80000001u, 0u, 0u, 0x80000000u};
  uint8_t oddLe[sizeof(oddBody)] = {};
  for (uint32_t i = 0; i < 5u; ++i) detail::putLe32(oddLe + i * 4u, oddBody[i]);
  std::vector<uint8_t> oddPayload;
  appendWmiTlv(oddPayload, wmi::kTagServiceAvailableEvent, oddLe, sizeof(oddLe));
  CHECK(wmi::parseWmiServiceAvailableTlv(unalignedAcc, oddPayload.data(),
                                         uint32_t(oddPayload.size())));
  CHECK(wmi::testWmiServiceBit(unalignedAcc.bits, wmi::kWmiSvcPackedWords, 129u));
  CHECK(wmi::testWmiServiceBit(unalignedAcc.bits, wmi::kWmiSvcPackedWords, 160u));
  CHECK(wmi::testWmiServiceBit(unalignedAcc.bits, wmi::kWmiSvcPackedWords, 256u));

  detail::putLe32(oddLe, 0xffffffffu);
  oddPayload.clear();
  appendWmiTlv(oddPayload, wmi::kTagServiceAvailableEvent, oddLe, sizeof(oddLe));
  CHECK(wmi::parseWmiServiceAvailableTlv(unalignedAcc, oddPayload.data(),
                                         uint32_t(oddPayload.size())));

  // Short 4-word WMI_SERVICE_READY bitmap safely decodes only bits 0..15.
  std::vector<uint8_t> shortReadyPayload;
  appendWmiTlv(shortReadyPayload, wmi::kTagServiceReadyEvent, readyFixedLe, 4u * 20u);
  uint8_t shortBm[16] = {};
  detail::putLe32(shortBm, 0x1u);  // bit 0
  appendWmiTlv(shortReadyPayload, wmi::kTagArrayUint32, shortBm, sizeof(shortBm));
  wmi::WmiServiceBitmapAccumulator shortAcc;
  CHECK(wmi::parseWmiServiceReadyTlv(shortAcc, shortReadyPayload.data(),
                                     uint32_t(shortReadyPayload.size())));
  CHECK(shortAcc.readyBitmapWords == 4u);
  CHECK(wmi::testWmiServiceBit(shortAcc.bits, wmi::kWmiSvcPackedWords, 0u));
  CHECK(!wmi::testWmiServiceBit(shortAcc.bits, wmi::kWmiSvcPackedWords, wmi::kSvcNan));

  // Malformed / truncated / overlong TLV payloads rejected cleanly.
  wmi::WmiServiceBitmapAccumulator badAcc;
  std::vector<uint8_t> truncReady;
  appendWmiTlv(truncReady, wmi::kTagServiceReadyEvent, readyFixedLe, 4u * 19u);
  CHECK(!wmi::parseWmiServiceReadyTlv(badAcc, truncReady.data(),
                                      uint32_t(truncReady.size())));
  std::vector<uint8_t> truncAvail;
  appendWmiTlv(truncAvail, wmi::kTagServiceAvailableEvent, availLe, 4u * 4u);
  CHECK(!wmi::parseWmiServiceAvailableTlv(badAcc, truncAvail.data(),
                                          uint32_t(truncAvail.size())));
  uint8_t oobTlv[8] = {};
  detail::putLe32(oobTlv, 0x0040u | (wmi::kTagServiceReadyEvent << wmi::kTlvTagShift));
  CHECK(!wmi::parseWmiServiceReadyTlv(badAcc, oobTlv, sizeof(oobTlv)));
  CHECK(!wmi::parseWmiServiceReadyTlv(badAcc, nullptr, 16u));
  CHECK(!wmi::parseWmiServiceAvailableTlv(badAcc, nullptr, 16u));
}

static void testP2bMode0InertAndNonCollidingMac()
{
  // Real r5..r9.1 en0 MAC (02:00:00:00:00:01 already has local bit 0x02 set).
  const uint8_t en0[6] = {0x8e, 0xc7, 0xdf, 0xb9, 0x38, 0x51};
  P2pRocStateMachine sm;
  CHECK(sm.configure(en0, 128u));
  CHECK((sm.p2pMac[0] & 0x03u) == 0x02u);
  CHECK(sm.p2pMac[0] == 0x8au && std::memcmp(sm.p2pMac, en0, 6) != 0);

  P2pRocStateMachine uninit;
  uint8_t badMcast[6] = {0x01, 0x11, 0x22, 0x33, 0x44, 0x55};
  uint8_t badZero[6] = {};
  CHECK(!uninit.configure(badMcast, 128u));
  CHECK(!uninit.configure(badZero, 128u));
  uint8_t globalMac[6] = {0x00, 0x11, 0x22, 0x33, 0x44, 0x55};
  uint8_t derivedGlobal[6] = {};
  CHECK(deriveSecondaryP2pMac(globalMac, 1u, derivedGlobal));
  CHECK((derivedGlobal[0] & 0x03u) == 0x02u && derivedGlobal[0] == 0x06u);

  // mode=0 must remain completely inert (no VDEV, no ROC, no TX, no consumed scan/mgmt events).
  P2pRocStateMachine::TickContext ctx;
  ctx.wantedMode = P2bMode::kOff;
  ctx.staAssociated = true;
  ctx.hasTxBuf = true;
  ctx.rxSocialMask = 0x07u;
  ctx.txSocialMask = 0x07u;
  ctx.nowMs = 100u;
  for (uint64_t t = 100u; t <= 1000u; t += 20u) {
    ctx.nowMs = t;
    const auto act = sm.step(ctx);
    CHECK(act.kind == P2pRocStateMachine::Action::Kind::kNone);
    CHECK(!sm.isActive() && !sm.isRocActive());
  }
  CHECK(sm.vdevCreates == 0 && sm.rocStarts == 0 && sm.txSent == 0);
  CHECK(!sm.onScanEvent(kP2bRocScanIdBase, wmi::kScanEvCompleted, 0, 1100u));
  CHECK(!sm.onVdevDeleteResp(kP2bVdevId));
  CHECK(!sm.onMgmtTxComplete(kP2bTxDescBase | 1u, 0u));
}

static void testP2bVdevAndRocLifecycle()
{
  const uint8_t en0[6] = {0x8e, 0xc7, 0xdf, 0xb9, 0x38, 0x51};
  P2pRocStateMachine sm;
  CHECK(sm.configure(en0, 128u));

  P2pRocStateMachine::TickContext ctx;
  ctx.wantedMode = P2bMode::kPassiveRx;
  ctx.staAssociated = true;
  ctx.rxSocialMask = 0x07u;
  ctx.staSocialIdx = 1u;  // start on STA social Ch 44 (5220)
  ctx.nowMs = 1000u;

  auto act = sm.step(ctx);
  CHECK(act.kind == P2pRocStateMachine::Action::Kind::kSendVdevCreate);
  sm.onCommandSent(act, 1000u);
  CHECK(sm.state == P2bVdevState::kVdevSettle && sm.vdevCreates == 1u);

  ctx.nowMs = 1020u;
  CHECK(sm.step(ctx).kind == P2pRocStateMachine::Action::Kind::kNone);

  // First ROC -> Ch 44 (5220), credit retry must NOT advance socialCursor
  ctx.nowMs = 1040u;
  act = sm.step(ctx);
  CHECK(act.kind == P2pRocStateMachine::Action::Kind::kSendRocStart && act.freqMhz == 5220u &&
        act.scanId == kP2bRocScanIdBase);
  ctx.nowMs = 1042u;
  auto retry = sm.step(ctx);
  CHECK(retry.kind == P2pRocStateMachine::Action::Kind::kSendRocStart && retry.freqMhz == 5220u);
  sm.onCommandSent(retry, 1042u);
  CHECK(sm.state == P2bVdevState::kRocStarting);
  CHECK(sm.onScanEvent(retry.scanId, wmi::kScanEvForeignChannel, 0, 1046u));
  CHECK(sm.state == P2bVdevState::kRocOnChannel && sm.rocOnChan == 1u);
  // Ignore foreign scan IDs owned by STA/Link/BgScan
  CHECK(!sm.onScanEvent(0xa020u, wmi::kScanEvCompleted, 0, 1050u));
  CHECK(sm.onScanEvent(retry.scanId, wmi::kScanEvCompleted, wmi::kScanReasonCompleted, 1175u));
  CHECK(sm.state == P2bVdevState::kReadyIdle && sm.rocCompleted == 1u);

  // Wait assoc gap (200 ms) -> next ROC rotates to Ch 149 (5745), scanId flips to +1
  ctx.nowMs = 1350u;
  CHECK(sm.step(ctx).kind == P2pRocStateMachine::Action::Kind::kNone);
  ctx.nowMs = 1380u;
  act = sm.step(ctx);
  CHECK(act.kind == P2pRocStateMachine::Action::Kind::kSendRocStart && act.freqMhz == 5745u &&
        act.scanId == kP2bRocScanIdBase + 1u);
  sm.onCommandSent(act, 1380u);
  CHECK(sm.onScanEvent(act.scanId, wmi::kScanEvForeignChannel | wmi::kScanEvCompleted, 0, 1510u));

  // Next ROC rotates to Ch 6 (2437)
  ctx.nowMs = 1720u;
  act = sm.step(ctx);
  CHECK(act.kind == P2pRocStateMachine::Action::Kind::kSendRocStart && act.freqMhz == 2437u &&
        act.scanId == kP2bRocScanIdBase);
  sm.onCommandSent(act, 1720u);

  // Disable via mode=0 -> STOP_SCAN -> Completed -> VDEV_DELETE -> VdevDeleteResp -> kDisabled
  ctx.wantedMode = P2bMode::kOff;
  ctx.nowMs = 1730u;
  auto stopAct = sm.step(ctx);
  CHECK(stopAct.kind == P2pRocStateMachine::Action::Kind::kSendRocStop && stopAct.scanId == act.scanId);
  sm.onCommandSent(stopAct, 1730u);
  CHECK(sm.onScanEvent(act.scanId, wmi::kScanEvCompleted, wmi::kScanReasonCancelled, 1732u));
  CHECK(sm.state == P2bVdevState::kDeletePending);
  ctx.nowMs = 1733u;
  auto delAct = sm.step(ctx);
  CHECK(delAct.kind == P2pRocStateMachine::Action::Kind::kSendVdevDelete);
  sm.onCommandSent(delAct, 1733u);
  CHECK(!sm.onVdevDeleteResp(0u));  // vdev 0 delete resp untouched
  CHECK(sm.onVdevDeleteResp(kP2bVdevId));
  CHECK(!sm.isActive() && sm.vdevDeletes == 1u && sm.vdevDeleteResp == 1u);
}

static void testP2bStaPreemptionYield()
{
  const uint8_t en0[6] = {0x8e, 0xc7, 0xdf, 0xb9, 0x38, 0x51};
  P2pRocStateMachine sm;
  CHECK(sm.configure(en0, 128u));

  P2pRocStateMachine::TickContext ctx;
  ctx.wantedMode = P2bMode::kPassiveRx;
  ctx.staAssociated = true;
  ctx.rxSocialMask = 0x07u;
  ctx.nowMs = 100u;
  auto a = sm.step(ctx);
  sm.onCommandSent(a, 100u);
  ctx.nowMs = 140u;
  a = sm.step(ctx);
  sm.onCommandSent(a, 140u);
  CHECK(sm.onScanEvent(a.scanId, wmi::kScanEvForeignChannel, 0, 144u));
  CHECK(sm.state == P2bVdevState::kRocOnChannel);

  // Preempt mid-ROC by STA data -> STOP_SCAN while preserving vdev 1 in kReadyIdle
  ctx.preempt = P2bPreempt::kStaData;
  ctx.nowMs = 160u;
  auto st = sm.step(ctx);
  CHECK(st.kind == P2pRocStateMachine::Action::Kind::kSendRocStop && st.scanId == a.scanId);
  sm.onCommandSent(st, 160u);
  CHECK(sm.rocPreempted == 1u && sm.lastPreempt == P2bPreempt::kStaData);
  CHECK(sm.onScanEvent(a.scanId, wmi::kScanEvCompleted, wmi::kScanReasonCancelled, 162u));
  CHECK(sm.state == P2bVdevState::kReadyIdle && sm.vdevDeletes == 0);

  // While STA scan/join holds preemption, no new ROC starts
  ctx.preempt = P2bPreempt::kStaScan;
  ctx.nowMs = 600u;
  CHECK(sm.step(ctx).kind == P2pRocStateMachine::Action::Kind::kNone);
  ctx.preempt = P2bPreempt::kStaJoin;
  ctx.nowMs = 800u;
  CHECK(sm.step(ctx).kind == P2pRocStateMachine::Action::Kind::kNone);

  // Cooldown clears -> resumes ROC cleanly; standalone firmware preemption closes it
  ctx.preempt = P2bPreempt::kNone;
  ctx.nowMs = 950u;
  a = sm.step(ctx);
  CHECK(a.kind == P2pRocStateMachine::Action::Kind::kSendRocStart);
  sm.onCommandSent(a, 950u);
  CHECK(sm.onScanEvent(a.scanId, wmi::kScanEvPreempted, wmi::kScanReasonPreempted, 960u));
  CHECK(sm.state == P2bVdevState::kReadyIdle && sm.rocFwPreempted == 1u);
}

static void testP2bSleepSynchronousAbortUnder50Ms()
{
  const uint8_t en0[6] = {0x8e, 0xc7, 0xdf, 0xb9, 0x38, 0x51};

  // Case A: Responsive firmware completes ROC_STOP + VDEV_DELETE in 4 ms (< 50 ms)
  {
    P2pRocStateMachine sm;
    CHECK(sm.configure(en0, 128u));
    P2pRocStateMachine::TickContext ctx;
    ctx.wantedMode = P2bMode::kActivePsf;
    ctx.nowMs = 100u;
    sm.onCommandSent(sm.step(ctx), 100u);
    ctx.nowMs = 140u;
    auto roc = sm.step(ctx);
    sm.onCommandSent(roc, 140u);
    CHECK(sm.onScanEvent(roc.scanId, wmi::kScanEvForeignChannel, 0, 144u));

    const uint64_t t0 = 150u;
    uint64_t t = t0;
    ctx.wantedMode = P2bMode::kOff;
    ctx.preempt = P2bPreempt::kSleepOrStop;
    ctx.nowMs = t;
    auto stopAct = sm.step(ctx);
    CHECK(stopAct.kind == P2pRocStateMachine::Action::Kind::kSendRocStop);
    sm.onCommandSent(stopAct, t);
    t += 2u;
    CHECK(sm.onScanEvent(roc.scanId, wmi::kScanEvCompleted, wmi::kScanReasonCancelled, t));
    ctx.nowMs = t;
    auto delAct = sm.step(ctx);
    CHECK(delAct.kind == P2pRocStateMachine::Action::Kind::kSendVdevDelete);
    sm.onCommandSent(delAct, t);
    t += 2u;
    CHECK(sm.onVdevDeleteResp(kP2bVdevId));
    CHECK(!sm.isActive() && (t - t0) < 50u && sm.quiesceTimeouts == 0u);
  }

  // Case B: Unresponsive firmware forced disabled within kP2bQuiesceBudgetMs (45 ms < 50 ms)
  {
    P2pRocStateMachine sm;
    CHECK(sm.configure(en0, 128u));
    P2pRocStateMachine::TickContext ctx;
    ctx.wantedMode = P2bMode::kPassiveRx;
    ctx.nowMs = 500u;
    sm.onCommandSent(sm.step(ctx), 500u);
    ctx.nowMs = 540u;
    sm.onCommandSent(sm.step(ctx), 540u);  // kRocStarting

    const uint64_t t0 = 550u;
    uint64_t t = t0;
    ctx.wantedMode = P2bMode::kOff;
    ctx.preempt = P2bPreempt::kSleepOrStop;
    while (sm.isActive() && t < t0 + kP2bQuiesceBudgetMs) {
      ctx.nowMs = t;
      auto act = sm.step(ctx);
      if (act.kind != P2pRocStateMachine::Action::Kind::kNone) sm.onCommandSent(act, t);
      t += 1u;
    }
    CHECK(!sm.isActive() && (t - t0) <= kP2bQuiesceBudgetMs && (t - t0) < 50u &&
          sm.rocStopsSent == 1u && sm.vdevDeletes == 1u && sm.quiesceTimeouts == 1u);
  }
}

static void testP2bWmiEncodersAndPsfLoopback()
{
  const uint8_t en0[6] = {0x8e, 0xc7, 0xdf, 0xb9, 0x38, 0x51};
  P2pRocStateMachine sm;
  CHECK(sm.configure(en0, 128u));

  // Verify VDEV_CREATE (vdev 1 P2P_DEVICE), START_SCAN (200 B Full 0x6111 / 192 B Offchan|Legacy), STOP_SCAN (28 B), VDEV_DELETE (12 B)
  uint8_t cmd[256] = {};
  uint32_t sz = 0;
  const uint32_t vcLen = wmi::buildVdevCreateTyped(cmd, sizeof cmd, kP2bVdevId, wmi::kVdevTypeStation,
                                                   wmi::kVdevSubtypeP2pDevice, sm.p2pMac, 0u, 2u);
  CHECK(vcLen == 88u && readLe32(cmd) == wmi::kCmdVdevCreate);
  CHECK(readLe32(cmd + 8) == kP2bVdevId && readLe32(cmd + 12) == wmi::kVdevTypeStation &&
        readLe32(cmd + 16) == wmi::kVdevSubtypeP2pDevice);

  const uint32_t rsLen = wmi::buildRocStartScan(cmd, sizeof cmd, kP2bRocScanIdBase, 1u, kP2bVdevId, 5745u, 150u);
  CHECK(rsLen == 200u && readLe32(cmd) == wmi::kCmdStartScan);
  const uint8_t *rsFixed = wmi::findWmiTlvHost(cmd + 4, rsLen - 4, wmi::kTagStartScanCmd, &sz);
  CHECK(rsFixed && sz == wmi::kStartScanWords * 4u);
  CHECK(detail::getLe32(rsFixed) == kP2bRocScanIdBase && detail::getLe32(rsFixed + 8) == kP2bVdevId &&
        detail::getLe32(rsFixed + 24) == 150u && detail::getLe32(rsFixed + 56) == 0x6111u &&
        detail::getLe32(rsFixed + 68) == 2u && detail::getLe32(rsFixed + 136) == 0u);
  CHECK(wmi::buildRocStartScan(cmd, sizeof cmd, kP2bRocScanIdBase, 1u, kP2bVdevId, 2437u, 150u,
                               wmi::kRocProfileOffchan) == 192u &&
        readLe32(cmd + 8u + 56u) == 0x2011u);
  CHECK(wmi::buildRocStartScan(cmd, sizeof cmd, kP2bRocScanIdBase, 1u, kP2bVdevId, 5220u, 150u,
                               wmi::kRocProfileLegacy) == 192u &&
        readLe32(cmd + 8u + 56u) == 0x0011u);
  const uint8_t *rsCh = wmi::findWmiTlvHost(cmd + 4, rsLen - 4, wmi::kTagArrayUint32, &sz);
  CHECK(rsCh && sz == 4u && detail::getLe32(rsCh) == 5220u);
  CHECK(wmi::buildRocStartScan(cmd, sizeof cmd, kP2bRocScanIdBase, 1u, kP2bVdevId, 5260u, 128u) == 0u);
  CHECK(wmi::buildRocStartScan(cmd, sizeof cmd, kP2bRocScanIdBase, 1u, kP2bVdevId, 5745u, 15u) == 0u);

  const uint32_t ssLen = wmi::buildRocStopScan(cmd, sizeof cmd, kP2bRocScanIdBase);
  CHECK(ssLen == 28u && readLe32(cmd) == wmi::kCmdStopScan &&
        readLe32(cmd + 12) == kP2bRocScanIdBase && readLe32(cmd + 16) == wmi::kStopScanOne);

  const uint32_t vdLen = wmi::buildVdevDelete(cmd, sizeof cmd, kP2bVdevId);
  CHECK(vdLen == 12u && readLe32(cmd) == wmi::kCmdVdevDelete && readLe32(cmd + 8) == kP2bVdevId);
  uint32_t delRespVdev = 0;
  uint8_t vdrBuf[16] = {};
  detail::putLe32(vdrBuf, (4u & 0xffffu) | (wmi::kTagVdevDeleteRespEvent << 16));
  detail::putLe32(vdrBuf + 4, kP2bVdevId);
  CHECK(wmi::parseVdevDeleteResp(delRespVdev, vdrBuf, 8u) && delRespVdev == kP2bVdevId);

  // Drive mode=2 PSF TX -> MGMT_TX_SEND -> classifyMgmtRxAwdlFrame self-echo vs peer RX loopback
  P2pRocStateMachine::TickContext ctx;
  ctx.wantedMode = P2bMode::kActivePsf;
  ctx.hasTxBuf = true;
  ctx.rxSocialMask = 0x07u;
  ctx.txSocialMask = (1u << 2);  // active TX allowed on Ch 149 only
  ctx.staSocialIdx = 2u;
  ctx.nowMs = 2000u;
  sm.onCommandSent(sm.step(ctx), 2000u);
  ctx.nowMs = 2040u;
  auto roc = sm.step(ctx);
  CHECK(roc.kind == P2pRocStateMachine::Action::Kind::kSendRocStart && roc.freqMhz == 5745u);
  sm.onCommandSent(roc, 2040u);
  CHECK(sm.onScanEvent(roc.scanId, wmi::kScanEvForeignChannel, 0, 2044u));

  ctx.nowMs = 2045u;
  auto txAct = sm.step(ctx);
  CHECK(txAct.kind == P2pRocStateMachine::Action::Kind::kSendPsfTx && txAct.freqMhz == 5745u);
  uint8_t psfFrame[256] = {};
  const uint32_t psfLen = buildCleanRoomPsfFrame(psfFrame, sizeof psfFrame, sm.p2pMac, txAct.dot11Seq,
                                                 txAct.channel, txAct.txCounter, txAct.awSeq, 0x22334455u);
  CHECK(psfLen == 120u);
  const uint32_t txCmdLen = wmi::buildMgmtTxAction(cmd, sizeof cmd, kP2bVdevId, txAct.descId, txAct.freqMhz,
                                                   0x20002000ull, psfFrame, psfLen);
  CHECK(txCmdLen == 108u && readLe32(cmd) == wmi::kCmdMgmtTxSend &&
        readLe32(cmd + 8) == kP2bVdevId && readLe32(cmd + 12) == txAct.descId &&
        readLe32(cmd + 16) == 5745u && readLe32(cmd + 28) == 120u && readLe32(cmd + 32) == 64u);
  sm.onCommandSent(txAct, 2045u);
  CHECK(sm.txInFlight && sm.txSent == 1u);
  CHECK(sm.onMgmtTxComplete(txAct.descId, 0u) && !sm.txInFlight && sm.txAcked == 1u);

  // Self-echo vs Peer PSF & MIF RX loopback
  RxAwdlSummary sum;
  CHECK(classifyMgmtRxAwdlFrame(psfFrame, psfLen, sum) == RxAwdlClass::kAwdlPsf);
  CHECK(sum.tlvCount == 3u && std::memcmp(sum.sa, sm.p2pMac, 6) == 0);
  CHECK(sm.onMgmtRx(psfFrame, psfLen, 149u) && sm.rxSelfEcho == 1u && sm.rxVdev1Total == 0u);

  const uint8_t peerMac[6] = {0x92, 0x11, 0x22, 0x33, 0x44, 0x55};
  uint8_t peerPsf[256] = {};
  const uint32_t peerPsfLen = buildCleanRoomPsfFrame(peerPsf, sizeof peerPsf, peerMac, 7u, 149u, 9u, 11u, 0x7788u);
  CHECK(sm.onMgmtRx(peerPsf, peerPsfLen, 149u) && sm.rxVdev1Total == 1u && sm.rxVdev1Psf == 1u && sm.ch149Count == 1u);
  peerPsf[30] = kAwdlSubtypeMif;
  CHECK(sm.onMgmtRx(peerPsf, peerPsfLen, 44u) && sm.rxVdev1Total == 2u && sm.rxVdev1Mif == 1u && sm.ch44Count == 1u);

  uint8_t beacon[48] = {0x80};
  CHECK(!sm.onMgmtRx(beacon, sizeof beacon, 149u));
}

static void testP3aDescIdNonTruncationAndTimeout()
{
  // Root-cause regression: WCN7860 amss20.bin truncates desc_id to low 16 bits in MGMT_TX_COMPLETION.
  // Phase 3A uses compact 9-bit IDs 0x180..0x1ff (384..511), disjoint from small WifiSta IDs and baTurn.
  CHECK(kP2bTxDescBase == 0x180u && kP2bTxDescMask == 0x380u && kP2bTxDescSeqMask == 0x7fu);
  const uint8_t en0[6] = {0x8e, 0xc7, 0xdf, 0xb9, 0x38, 0x51};
  P2pRocStateMachine sm;
  CHECK(sm.configure(en0));

  P2pRocStateMachine::TickContext ctx;
  ctx.wantedMode = P2bMode::kUserBridge;
  ctx.hasTxBuf = true;
  ctx.hasUserTx = true;
  ctx.rxSocialMask = 0x07u;
  ctx.txSocialMask = 0x07u;
  ctx.userTxFreq = 5745u;
  ctx.userTxSeq = 11u;
  ctx.nowMs = 100u;
  sm.onCommandSent(sm.step(ctx), 100u);
  ctx.nowMs = 140u;
  auto roc = sm.step(ctx);
  sm.onCommandSent(roc, 140u);
  CHECK(sm.onScanEvent(roc.scanId, wmi::kScanEvForeignChannel, 0u, 144u));

  // Verify 9-bit descId wraparound across 0x7f -> 0x00 and foreign ID rejection
  sm.txSeq = 0x7eu;
  ctx.nowMs = 145u;
  auto a1 = sm.step(ctx);
  CHECK(a1.kind == P2pRocStateMachine::Action::Kind::kSendUserTx && a1.descId == 0x1ffu &&
        (a1.descId & 0xffffu) == a1.descId && a1.descId < 512u);
  sm.onCommandSent(a1, 145u);
  CHECK(!sm.onMgmtTxComplete(1u, 0u));     // truncated 0x0ba00001 -> must NOT match awdlp2b
  CHECK(!sm.onMgmtTxComplete(12u, 0u));    // small WifiSta descId -> must NOT match awdlp2b
  bool isUser = false;
  uint32_t uSeq = 0u;
  CHECK(sm.onMgmtTxComplete(0x1ffu, 0u, &isUser, &uSeq, -34) && isUser && uSeq == 11u &&
        sm.txAcked == 1u && sm.lastTxAckRssi == -34);

  // Next TX wraps cleanly to 0x180 and tests TX timeout clearing activeUserTxDescId
  ctx.userTxSeq = 12u;
  ctx.nowMs = 150u;
  auto a2 = sm.step(ctx);
  CHECK(a2.kind == P2pRocStateMachine::Action::Kind::kSendUserTx && a2.descId == 0x180u);
  sm.onCommandSent(a2, 150u);
  CHECK(sm.txInFlight && sm.activeUserTxDescId == 0x180u);
  ctx.nowMs = 150u + P2pRocStateMachine::kTxTimeoutMs;
  (void)sm.step(ctx);
  CHECK(!sm.txInFlight && sm.activeUserTxDescId == 0u && sm.activeUserTxSeq == 0u &&
        sm.txTimeouts == 1u);
}

static void testP3aRocProfileFallbackAndPerRocDiag()
{
  const uint8_t en0[6] = {0x8e, 0xc7, 0xdf, 0xb9, 0x38, 0x51};
  P2pRocStateMachine sm;
  CHECK(sm.configure(en0));

  P2pRocStateMachine::TickContext ctx;
  ctx.wantedMode = P2bMode::kPassiveRx;
  ctx.rxSocialMask = 0x07u;
  ctx.nowMs = 100u;
  sm.onCommandSent(sm.step(ctx), 100u);

  // 2 StartFailed -> Full -> Offchan; 2 more -> Offchan -> Legacy
  ctx.nowMs = 140u;
  for (int i = 0; i < 4; ++i) {
    auto roc = sm.step(ctx);
    CHECK(roc.kind == P2pRocStateMachine::Action::Kind::kSendRocStart);
    sm.onCommandSent(roc, ctx.nowMs);
    CHECK(sm.onScanEvent(roc.scanId, wmi::kScanEvStartFailed, 0xfeu, ctx.nowMs + 4u));
    ctx.nowMs += 250u;
  }
  CHECK(sm.rocFlagProfile == wmi::kRocProfileLegacy && sm.rocProfileFallbacks == 2u &&
        sm.rocStartFailed == 4u);

  // Active ROC records per-ROC diagnostics without swallowing Beacon/Probe/non-AWDL Action
  auto roc = sm.step(ctx);
  sm.onCommandSent(roc, ctx.nowMs);
  CHECK(sm.onScanEvent(roc.scanId, wmi::kScanEvForeignChannel, 0u, ctx.nowMs + 4u));
  uint8_t beacon[40] = {0x80u};
  uint8_t probeRsp[40] = {0x50u};
  uint8_t nonAwdlAct[36] = {0xd0u};
  nonAwdlAct[24] = 0x7fu;
  nonAwdlAct[25] = 0x50u;  // WFA OUI
  nonAwdlAct[26] = 0x6fu;
  nonAwdlAct[27] = 0x9au;
  CHECK(!sm.onMgmtRx(beacon, sizeof(beacon), 6u));
  CHECK(!sm.onMgmtRx(probeRsp, sizeof(probeRsp), 44u));
  CHECK(!sm.onMgmtRx(nonAwdlAct, sizeof(nonAwdlAct), 149u));
  CHECK(sm.rocMgmtAll == 3u && sm.rocMgmtBeacon == 1u && sm.rocMgmtProbe == 1u &&
        sm.rocMgmtAction == 1u && sm.rocMgmtVendorAction == 1u &&
        sm.rocMgmtCh[0] == 1u && sm.rocMgmtCh[1] == 1u && sm.rocMgmtCh[2] == 1u);

  // In kReadyIdle, non-AWDL frames are untouched and do not inflate rocMgmtAll, while AWDL captures still work
  CHECK(sm.onScanEvent(roc.scanId, wmi::kScanEvCompleted, 0u, ctx.nowMs + 50u));
  CHECK(sm.state == P2bVdevState::kReadyIdle);
  CHECK(!sm.onMgmtRx(beacon, sizeof(beacon), 6u));
  CHECK(sm.rocMgmtAll == 3u);
  const uint8_t peerMac[6] = {0x9e, 0xa0, 0x0b, 0x3f, 0x85, 0x08};
  uint8_t peerPsf[120] = {};
  CHECK(buildCleanRoomPsfFrame(peerPsf, sizeof(peerPsf), peerMac, 9u, 149u, 1u, 1u, 555u) == 120u);
  uint8_t fwdKind = 0u;
  CHECK(sm.onMgmtRx(peerPsf, sizeof(peerPsf), 149u, 0u, 5745u, &fwdKind) &&
        fwdKind == ctl::kFramePsf && sm.rxVdev1Total == 1u && sm.rocMgmtAll == 3u);
}

static void testP3aCtlWireAndUserBridgeTx()
{
  CHECK(sizeof(ctl::Hdr) == 8u && sizeof(ctl::Status) == 100u && sizeof(ctl::RxMeta) == 24u &&
        sizeof(ctl::TxComp) == 16u && sizeof(ctl::RocCfg) == 8u && sizeof(ctl::TxMeta) == 8u);
  const uint8_t en0[6] = {0x8e, 0xc7, 0xdf, 0xb9, 0x38, 0x51};
  P2pRocStateMachine sm;
  CHECK(sm.configure(en0));

  uint8_t psf[120] = {};
  CHECK(buildCleanRoomPsfFrame(psf, sizeof(psf), sm.p2pMac, 1u, 44u, 1u, 1u, 123u) == 120u);
  CHECK(validateUserTxFrame(psf, 120u, sm.p2pMac));
  psf[10] ^= 0x04u;  // SA mismatch
  CHECK(!validateUserTxFrame(psf, 120u, sm.p2pMac));
  psf[10] ^= 0x04u;
  psf[16] = 0x11u;   // BSSID mismatch
  CHECK(!validateUserTxFrame(psf, 120u, sm.p2pMac));
  psf[16] = 0x00u;

  uint8_t ctlMsg[ctl::kMsgMax] = {};
  CHECK(ctl::encodeTxFrameMsg(ctlMsg, sizeof(ctlMsg), 99u, 5220u, psf, 120u) == 136u);

  // Channel steer via applyRocConfig -> jumps to Ch 44 (5220)
  sm.applyRocConfig(44u, 200u, 2000u, true, 1000u);
  CHECK(sm.preferredSocialIdx == 1u && sm.dwellMs == 200u && sm.forwardAllVendorAct);
  P2pRocStateMachine::TickContext ctx;
  ctx.wantedMode = P2bMode::kUserBridge;
  ctx.rxSocialMask = 0x07u;
  ctx.txSocialMask = 0x07u;
  ctx.staSocialIdx = 0u;  // would normally pick Ch 6 first, unless steered/txNeed overrides
  ctx.nowMs = 1000u;
  sm.onCommandSent(sm.step(ctx), 1000u);
  ctx.nowMs = 1040u;
  auto roc = sm.step(ctx);
  CHECK(roc.kind == P2pRocStateMachine::Action::Kind::kSendRocStart && roc.freqMhz == 5220u);
}

static void testP3aDataLlcSnapEui64AndMif()
{
  const uint8_t mac[6] = {0x8au, 0xc7u, 0xdfu, 0xb9u, 0x38u, 0x51u};
  const uint8_t da[6] = {0x9eu, 0xa0u, 0x0bu, 0x3fu, 0x85u, 0x08u};
  uint8_t ip6[16] = {}, rtMac[6] = {};
  macToEui64LinkLocal(mac, ip6);
  CHECK(ip6[0] == 0xfeu && ip6[1] == 0x80u && ip6[8] == 0x88u && ip6[11] == 0xffu && ip6[12] == 0xfeu);
  CHECK(eui64LinkLocalToMac(ip6, rtMac) && std::memcmp(rtMac, mac, 6) == 0);
  ip6[11] = 0x00u;
  CHECK(!eui64LinkLocalToMac(ip6, rtMac));

  uint8_t payload[64];
  for (uint32_t i = 0; i < sizeof(payload); ++i) payload[i] = uint8_t(i + 0x20u);
  uint8_t frame[256] = {};
  const uint32_t flen = encodeAwdlDataFrame(frame, sizeof(frame), da, mac, 42u, 777u,
                                            kAwdlEtherTypeIpv6, payload, sizeof(payload));
  CHECK(flen == 40u + sizeof(payload) && validateUserTxFrame(frame, flen, mac));

  uint8_t gotDa[6] = {}, gotSa[6] = {};
  uint16_t dseq = 0u, et = 0u;
  uint32_t pOff = 0u, pLen = 0u;
  CHECK(decodeAwdlDataFrame(frame, flen, gotDa, gotSa, dseq, et, pOff, pLen));
  CHECK(std::memcmp(gotDa, da, 6) == 0 && std::memcmp(gotSa, mac, 6) == 0 &&
        dseq == 777u && et == kAwdlEtherTypeIpv6 && pLen == sizeof(payload) &&
        std::memcmp(frame + pOff, payload, sizeof(payload)) == 0);

  // QoS Data variant (26 B 802.11 header) must also decode cleanly
  uint8_t qos[128] = {};
  std::memcpy(qos, frame, 24);
  qos[0] = 0x88u;  // QoS Data
  std::memcpy(qos + 26, frame + 24, 16 + sizeof(payload));
  CHECK(decodeAwdlDataFrame(qos, 42u + sizeof(payload), gotDa, gotSa, dseq, et, pOff, pLen));
  CHECK(pOff == 42u && pLen == sizeof(payload) && et == kAwdlEtherTypeIpv6);

  // Clean-room MIF builder with ElectionParamsV2 + Arpa
  ElectionParams ep{};
  ep.flags = 0x03u;
  ep.id = 0x42u;
  std::memcpy(ep.masterAddr, mac, 6);
  ep.masterMetric = 5000u;
  ep.selfMetric = 5000u;
  uint8_t mif[256] = {};
  const uint32_t mlen = buildCleanRoomMifFrame(mif, sizeof(mif), mac, 10u, 149u, 3u, 5u, 9000u,
                                               ep, "piano.local");
  RxAwdlSummary sum{};
  CHECK(mlen > kAwdlActionFrameHeaderBytes && classifyMgmtRxAwdlFrame(mif, mlen, sum) == RxAwdlClass::kAwdlMif);
  CHECK(sum.tlvCount == 6u);  // SyncParams + ElecV1 + ElecV2 + ChannelSeq + Arpa + Version
}

static void testP3aMdnsOpenDropBplistCpioAndBleWake()
{
  // 1. mDNS _airdrop._tcp.local query & announce + pointer-loop rejection
  uint8_t q[128] = {};
  const uint32_t qlen = buildAirDropMdnsQuery(q, sizeof(q));
  AirDropMdnsRecord rec{};
  bool isQ = false;
  CHECK(qlen > 12u && parseAirDropMdnsPacket(q, qlen, rec, isQ) && isQ);

  uint8_t ip6[16] = {};
  const uint8_t mac[6] = {0x8au, 0xc7u, 0xdfu, 0xb9u, 0x38u, 0x51u};
  macToEui64LinkLocal(mac, ip6);
  uint8_t ann[512] = {};
  const uint32_t alen = buildAirDropMdnsAnnounce(ann, sizeof(ann), "a1b2c3d4", "piano.local",
                                                 kOpenDropDefaultPort, 0x03fbfu, ip6, 120u);
  CHECK(alen > 80u && parseAirDropMdnsPacket(ann, alen, rec, isQ) && !isQ && rec.hasPtr &&
        rec.hasSrv && rec.hasTxt && rec.hasAaaa && rec.port == kOpenDropDefaultPort &&
        std::memcmp(rec.peerIpv6, ip6, 16) == 0 && std::strcmp(rec.txtFlags, "16319") == 0);

  uint8_t loopDns[20] = {};
  detail::putBe16(loopDns + 4u, 1u);
  loopDns[12] = 0xc0u;
  loopDns[13] = 0x0cu;  // self-referential compression pointer loop at offset 12
  CHECK(!parseAirDropMdnsPacket(loopDns, sizeof(loopDns), rec, isQ));

  // 2. bplist00 & XML OpenDrop plist
  uint8_t bp[512] = {};
  const BplistDictItem items[] = {
      {BplistDictItem::kString, "ReceiverComputerName", "XiaomiPad8Pro", 0, false, nullptr, 0},
      {BplistDictItem::kInt, "Version", nullptr, 2u, false, nullptr, 0},
      {BplistDictItem::kBool, "Accept", nullptr, 0, true, nullptr, 0},
  };
  const uint32_t bplen = encodeBplistDict(items, 3u, bp, sizeof(bp));
  PlistSimpleDict pd{};
  CHECK(bplen > 40u && parseOpenDropPlist(bp, bplen, pd) && pd.count == 3u &&
        pd.find("ReceiverComputerName") &&
        std::strcmp(pd.find("ReceiverComputerName")->strVal, "XiaomiPad8Pro") == 0 &&
        pd.find("Version")->intVal == 2u && pd.find("Accept")->boolVal);

  static constexpr const char kXml[] =
      "<?xml version=\"1.0\"?><plist version=\"1.0\"><dict>"
      "<key>SenderComputerName</key><string>MacBook</string>"
      "<key>Accept</key><true/></dict></plist>";
  CHECK(parseOpenDropPlist(reinterpret_cast<const uint8_t *>(kXml), uint32_t(sizeof(kXml) - 1u), pd) &&
        pd.find("SenderComputerName") && std::strcmp(pd.find("SenderComputerName")->strVal, "MacBook") == 0);

  // 3. Portable 070707 cpio roundtrip + traversal rejection
  uint8_t cpio[512] = {};
  uint32_t off = 0u;
  static constexpr const uint8_t kFile[] = "hello-awdl";
  CHECK(cpioAppendEntry(cpio, sizeof(cpio), off, 1u, "photo.jpg", kCpioModeReg, kFile, 10u));
  CHECK(cpioAppendTrailer(cpio, sizeof(cpio), off));
  CpioParsedEntry ent[4] = {};
  uint32_t entN = 0u;
  CHECK(cpioParseArchive(cpio, off, ent, 4u, entN) && entN == 1u &&
        std::strcmp(ent[0].path, "photo.jpg") == 0 && ent[0].dataSize == 10u &&
        std::memcmp(cpio + ent[0].dataOffset, kFile, 10) == 0);
  CHECK(!cpioValidateRelativePath("../evil") && !cpioValidateRelativePath("/abs") &&
        !cpioValidateRelativePath("sub/../evil") && !cpioValidateRelativePath("a\\b"));
  CHECK(sizeof(BleWakePacket) == 16u);
}

static void testR11_1WireFixesSlot0SanitizerAndOpClass()
{
  // Upstream seemoo-lab/owl src/version.h:35-38 & Ath12kWifi include/nw_awdl_proto.h:58,63
  CHECK(kDevClassMacOs == 1u);
  CHECK(kDevClassIos == 2u);
  CHECK(kDevClassTvOs == 8u);
  CHECK(opClassForChannel(6u) == 81u);
  CHECK(opClassForChannel(44u) == 115u);
  CHECK(opClassForChannel(149u) == 125u);

  const uint8_t mac[6] = {0x8au, 0xc7u, 0xdfu, 0xb9u, 0x38u, 0x51u};
  uint8_t psf[256] = {};
  const uint32_t plen = buildCleanRoomPsfFrame(psf, sizeof(psf), mac, 12u, 149u, 33u, 44u, 5566u);
  CHECK(plen == 120u);
  TlvCursor cur{psf + kAwdlActionFrameHeaderBytes, plen - kAwdlActionFrameHeaderBytes, 0u, false};
  TlvRef ref{};
  bool gotCs = false, gotVer = false;
  while (cur.next(ref)) {
    if (ref.type == kTlvChannelSeq) {
      // {chan, opclass} wire byte order (seemoo-lab/owl src/channel.h:44-47)
      CHECK(ref.length == 38u);
      CHECK(ref.value[6] == 6u && ref.value[7] == 81u);
      CHECK(ref.value[10] == 44u && ref.value[11] == 115u);
      CHECK(ref.value[14] == 149u && ref.value[15] == 125u);
      gotCs = true;
    } else if (ref.type == kTlvVersion) {
      CHECK(ref.length == 2u && ref.value[0] == 0xa2u && ref.value[1] == 0x01u);
      gotVer = true;
    }
  }
  CHECK(!cur.error && gotCs && gotVer);

  // unixnu-huanmeng 2026-12-05-awdl-af-parse-error-reason1.md: slot 0 == 0 must be sanitized
  ChannelSeq bad = makeDefaultSocialChannelSeq();
  bad.slots[0].channel = 0u;
  bad.slots[0].opClassOrFlags = 0u;
  sanitizeChannelSeqSlot0(bad, 149u);
  CHECK(bad.slots[0].channel == 149u && bad.slots[0].opClassOrFlags == 125u);
}

#ifdef WITH_PIANOWIFI_HEADERS
namespace {
struct KChipModel {
  std::map<uint32_t, uint32_t> regs;
  std::vector<std::pair<uint32_t, uint32_t>> writes;
};
uint32_t kChipRead(void *ctx, uint32_t addr)
{
  auto &c = *static_cast<KChipModel *>(ctx);
  auto it = c.regs.find(addr);
  return (it == c.regs.end()) ? 0u : it->second;
}
void kChipWrite(void *ctx, uint32_t addr, uint32_t val)
{
  auto &c = *static_cast<KChipModel *>(ctx);
  c.regs[addr] = val;
  c.writes.push_back({addr, val});
}
}  // namespace

static void testR11_1KernelMonitorVdevAndRxPath()
{
  using namespace pianowifi;
  using namespace pianowifi::awdlp2b;

  // 1. MonitorVdevEngine full lifecycle, DFS fallback, double-fail, and urgent quiesce
  const uint8_t primary[6] = {0x8eu, 0xc7u, 0xdfu, 0xb9u, 0x38u, 0x51u};
  MonitorVdevEngine mon;
  CHECK(mon.configure(primary));
  CHECK(mon.monMac[0] == (0x8eu ^ 0x08u));
  CHECK(mon.monMac[0] != 0x8eu && mon.monMac[0] != 0x8au);

  uint64_t t = 1000u;
  auto act = mon.step(true, false, 5260u, t);
  CHECK(act.kind == MonitorVdevEngine::Action::Kind::kSendVdevCreate && mon.activeFreqMhz == 5260u);
  mon.onCommandSent(act, t);
  CHECK(mon.vdevCreated && mon.state == MonState::kVdevSettle);
  CHECK(mon.step(true, false, 5260u, t + 10u).kind == MonitorVdevEngine::Action::Kind::kNone);

  t += kMonSettleMs;
  act = mon.step(true, false, 5260u, t);
  CHECK(act.kind == MonitorVdevEngine::Action::Kind::kSendVdevStart && act.freqMhz == 5260u);
  mon.onCommandSent(act, t);
  CHECK(mon.starts == 1u && mon.cmdInFlight);

  // VDEV_START_RESP fails on DFS Ch 52 -> fallback to 5745 MHz
  CHECK(!mon.onVdevStartResp(0u, 0u, t + 5u));   // vdev 0 ignored!
  CHECK(mon.onVdevStartResp(kMonVdevId, 1u, t + 5u));
  CHECK(mon.startFails == 1u && mon.fallbacks == 1u && mon.activeFreqMhz == kMonFallbackFreqMhz);
  act = mon.step(true, false, 5260u, t + 6u);
  CHECK(act.kind == MonitorVdevEngine::Action::Kind::kSendVdevStart && act.freqMhz == kMonFallbackFreqMhz);
  mon.onCommandSent(act, t + 6u);
  CHECK(mon.onVdevStartResp(kMonVdevId, kWmiVdevStartOk, t + 10u));
  CHECK(mon.vdevStarted && mon.state == MonState::kUpPending);

  act = mon.step(true, false, 5260u, t + 11u);
  CHECK(act.kind == MonitorVdevEngine::Action::Kind::kSendVdevUp);
  mon.onCommandSent(act, t + 11u);
  CHECK(mon.vdevUp && mon.ownsErrDst());

  // 4 HTT RX selection steps: HostBuf 0, HostBuf 1, MonStatus 0, MonStatus 1
  for (uint8_t stepIdx = 0u; stepIdx < 4u; ++stepIdx) {
    act = mon.step(true, false, 5260u, t + 12u + stepIdx);
    CHECK(act.kind == MonitorVdevEngine::Action::Kind::kSendHttCfg && act.enableAwdl);
    CHECK(act.radio == (stepIdx % 2u) && act.isMonStatus == (stepIdx >= 2u));
    mon.onCommandSent(act, t + 12u + stepIdx);
  }
  CHECK(mon.state == MonState::kActive && mon.httCfgSent == 4u && mon.httEnabled);

  // Urgent quiesce tears down HTT (4x), VDEV_STOP, VDEV_DOWN, VDEV_DELETE within < 45 ms
  uint64_t qt = t + 100u;
  for (int pass = 0; pass < 4; ++pass) {
    act = mon.step(false, true, 0u, qt);
    CHECK(act.kind == MonitorVdevEngine::Action::Kind::kSendHttCfg && !act.enableAwdl);
    mon.onCommandSent(act, qt);
  }
  CHECK(mon.httRestoreSent == 4u && !mon.httEnabled);
  act = mon.step(false, true, 0u, qt + 1u);
  CHECK(act.kind == MonitorVdevEngine::Action::Kind::kSendVdevStop);
  mon.onCommandSent(act, qt + 1u);
  CHECK(mon.onVdevStopped(kMonVdevId));
  act = mon.step(false, true, 0u, qt + 2u);
  CHECK(act.kind == MonitorVdevEngine::Action::Kind::kSendVdevDown);
  mon.onCommandSent(act, qt + 2u);
  act = mon.step(false, true, 0u, qt + 3u);
  CHECK(act.kind == MonitorVdevEngine::Action::Kind::kSendVdevDelete);
  mon.onCommandSent(act, qt + 3u);
  CHECK(mon.onVdevDeleteResp(kMonVdevId));
  CHECK(mon.state == MonState::kOff && !mon.isActive() && !mon.ownsErrDst());

  // 2. HTT 0x0c Rx Selection encoding verification
  uint8_t stockMsg[72] = {}, rstMsg[72] = {}, awdlHostMsg[72] = {}, awdlMonMsg[72] = {};
  CHECK(httBuildRxSelection(stockMsg, sizeof(stockMsg), 1u) == 72u);
  CHECK(buildAwdlRxSelectionHostBuf(rstMsg, sizeof(rstMsg), 1u, false) == 72u);
  CHECK(std::memcmp(stockMsg, rstMsg, 72u) == 0);
  CHECK(buildAwdlRxSelectionHostBuf(awdlHostMsg, sizeof(awdlHostMsg), 0u, true) == 72u);
  CHECK(dpdetail::get32(awdlHostMsg + 4u * 3u) == kHttRxSelFlags1ActionAll);
  CHECK((dpdetail::get32(awdlHostMsg + 4u * 5u) & kHttRxSelFlags3MoData) == kHttRxSelFlags3MoData);
  // Strictly confirm MD data bits (19, 22, 25) are NOT enabled
  CHECK((dpdetail::get32(awdlHostMsg + 4u * 5u) & ((1u << 19) | (1u << 22) | (1u << 25))) == 0u);
  CHECK(dpdetail::get32(awdlHostMsg + 4u * kHttSelWordInfo2) == kHttRxSelInfo2LogMgmtData);

  CHECK(buildAwdlRxSelectionMonStatus(awdlMonMsg, sizeof(awdlMonMsg), 1u, true) == 72u);
  CHECK(((dpdetail::get32(awdlMonMsg) >> 16u) & 0xffu) == kHttRingRxdmaMonitorStatus);
  CHECK(dpdetail::get32(awdlMonMsg + 4u * 6u) == kHttRxSelMonStatusTlvs);
  CHECK(dpdetail::get32(awdlMonMsg + 4u * kHttSelWordInfo3) == kHttRxSelInfo3PktTlvOff1);

  // 3. Full kHttErrDst + SW2WBM + Ethernet reinject/dedup + Raw AWDL PSF + errored drop simulation
  const uint32_t arenaBytes = 8u << 20;
  uint8_t *window = static_cast<uint8_t *>(std::aligned_alloc(1u << 20, arenaBytes));
  CHECK(window != nullptr);
  Arena arena{};
  arenaInit(arena, window, 0x20000000ull, arenaBytes);
  HttRx rx{};
  CHECK(httPlan(rx, arena, true));
  httFill(rx);
  Dp dp{};
  CHECK(dpPlan(dp, arena, &rx));
  KChipModel chip;
  ChipIo io{&chip, kChipRead, kChipWrite};
  chip.regs[kDpReoMiscCtrl] = 0xffffffffu;
  chip.regs[kDpReoGenEnable] = 0x1u;
  dpProgram(dp, io);

  CeRing sw2wbm{};
  CHECK(sw2wbmPlan(sw2wbm, arena));
  sw2wbmProgram(dp, io, sw2wbm);
  CHECK(chip.regs[kSw2WbmR0] == uint32_t(sw2wbm.bus));
  CHECK(chip.regs[kSw2WbmR2] == 0u);

  // errDstOwned prevents httTurn() from discarding kHttErrDst entries
  HttRing &err = rx.ring[kHttErrDst];
  err.announced = 1u;
  rx.errDstOwned = true;
  volatile uint32_t *errHeadPtr = err.head;
  *errHeadPtr = 4u * err.entryWords;
  httTurn(rx);
  CHECK(err.ours == 0u && rx.errorsSeen == 0u);

  // Build 4 kHttErrDst entries:
  // Slot 0: Chained 2-link descriptor -> raw 120B PSF + 4B FCS (cookie 10)
  // Slot 1: decap=2 Ethernet frame (cookie 11, peerId=5, tid=0, seq=42) -> reinjected
  // Slot 2: Duplicate of Slot 1 (cookie 12, peerId=5, tid=0, seq=42) -> dropped by ReinjectDedup
  // Slot 3: Errored MPDU pushReason=0, rxdmaErr=13 (cookie 13) -> errDrops++ & recycled
  const uint8_t peerSa[6] = {0x9eu, 0xa0u, 0x0bu, 0x3fu, 0x85u, 0x08u};
  P2pRocEngine roc;
  CHECK(roc.configure(primary, 150u));
  roc.state = State::kRocOnChannel;
  roc.activeFreqMhz = 5745u;

  // Test ProbeReq / ProbeResp split diagnostic counters
  uint8_t prq[40] = {}, prs[40] = {};
  prq[0] = 0x40u;
  prs[0] = kDot11SubtypeProbeResponse;
  WmiMgmtRx wprq{}, wprs{};
  wprq.frame = prq;
  wprq.bytes = sizeof(prq);
  wprq.freq = 5745u;
  wprq.channel = 149u;
  wprq.signalDbm = -50;
  wprs.frame = prs;
  wprs.bytes = sizeof(prs);
  wprs.freq = 5745u;
  wprs.channel = 149u;
  wprs.signalDbm = -50;
  bool dummyLog = false;
  CHECK(!roc.onMgmtRx(wprq, 100u, dummyLog));
  CHECK(!roc.onMgmtRx(wprs, 101u, dummyLog));
  CHECK(roc.rocMgmtProbe == 2u && roc.rocMgmtProbeReq == 1u && roc.rocMgmtProbeResp == 1u);

  // Prepare raw PSF buffer in cookie 10 with 4 B FCS tail and L3 pad = 2
  uint8_t psfWire[kPsfFrameBytes + 4u] = {};
  CHECK(buildAwdlPsfFrame(psfWire, sizeof(psfWire), peerSa, 9u, 149u, 3u, 7u, 999u) == kPsfFrameBytes);
  CHECK(psfWire[118] == 0xa2u && psfWire[119] == 0x01u);
  psfWire[120] = 0xdeu;
  psfWire[121] = 0xadu;
  psfWire[122] = 0xbeu;
  psfWire[123] = 0xefu;
  {
    uint8_t *va = rx.refillVa[10];
    std::memset(va, 0, kRxBufferBytes);
    dpdetail::put32(va + kRxDescInfo14, kRxDescMsduDone);
    dpdetail::put32(va + kRxDescInfo10, sizeof(psfWire));
    dpdetail::put32(va + kRxDescInfo11, kRxDecapRaw << kRxDescDecapShift);
    const uint32_t pad = 2u;
    va[kRxDescInfo5] = uint8_t((pad << kRxDescL3PadShift) & 0xffffu);
    va[kRxDescInfo5 + 1] = uint8_t(((pad << kRxDescL3PadShift) | kRxDescFirstMsdu | kRxDescLastMsdu) >> 8u);
    std::memcpy(va + kRxDescBytes + pad, psfWire, sizeof(psfWire));
  }

  // Chain link 0 -> link 1 (msdu[0] = cookie 10 in link 1)
  auto writeBufAddrInfo = [](uint8_t *dst, uint64_t bus, uint32_t rbm, uint32_t cookie) {
    dpdetail::put32(dst, uint32_t(bus & 0xffffffffu));
    dpdetail::put32(dst + 4u, uint32_t((bus >> 32u) & 0xffu) | (rbm << 8u) | (cookie << 12u));
  };
  {
    uint8_t *l0 = dp.linkVa + 0u * kDpLinkDescBytes;
    std::memset(l0, 0, kDpLinkDescBytes);
    writeBufAddrInfo(l0 + 4u, dp.linkBus + 1u * kDpLinkDescBytes, kDpRbmIdleDescDev0, 1u);
    uint8_t *l1 = dp.linkVa + 1u * kDpLinkDescBytes;
    std::memset(l1, 0, kDpLinkDescBytes);
    writeBufAddrInfo(l1 + kDpLinkMsduAt, rx.refillBus[10], kRxBufRbmSw1, 10u);
  }
  {
    uint8_t *e0 = err.va + 0u * err.entryWords * 4u;
    std::memset(e0, 0, err.entryWords * 4u);
    writeBufAddrInfo(e0, dp.linkBus + 0u * kDpLinkDescBytes, kDpRbmIdleDescDev0, 0u);
    dpdetail::put32(e0 + 24u, (1u << 0u) | (100u << 19u));   // pushReason=1 (non-err)
  }

  // Cookies 11 & 12: decap=2 Ethernet frames
  uint8_t ethFrame[64] = {};
  std::memset(ethFrame, 0xff, 6u);
  std::memcpy(ethFrame + 6u, peerSa, 6u);
  ethFrame[12] = 0x08u;
  ethFrame[13] = 0x00u;
  for (uint32_t idx = 0u; idx < 2u; ++idx) {
    const uint32_t cookie = 11u + idx;
    uint8_t *va = rx.refillVa[cookie];
    std::memset(va, 0, kRxBufferBytes);
    dpdetail::put32(va + kRxDescInfo14, kRxDescMsduDone);
    dpdetail::put32(va + kRxDescInfo10, sizeof(ethFrame));
    dpdetail::put32(va + kRxDescInfo11, kRxDecapEthernet << kRxDescDecapShift);
    const uint32_t info5 = kRxDescFirstMsdu | kRxDescLastMsdu;
    va[kRxDescInfo5] = uint8_t(info5 & 0xffu);
    va[kRxDescInfo5 + 1] = uint8_t((info5 >> 8u) & 0xffu);
    va[kRxDescPeerId] = 5u;
    va[kRxDescPeerId + 1] = 0u;
    std::memcpy(va + kRxDescBytes, ethFrame, sizeof(ethFrame));

    const uint32_t linkIdx = 2u + idx;
    uint8_t *lk = dp.linkVa + linkIdx * kDpLinkDescBytes;
    std::memset(lk, 0, kDpLinkDescBytes);
    writeBufAddrInfo(lk + kDpLinkMsduAt, rx.refillBus[cookie], kRxBufRbmSw1, cookie);

    uint8_t *ent = err.va + (1u + idx) * err.entryWords * 4u;
    std::memset(ent, 0, err.entryWords * 4u);
    writeBufAddrInfo(ent, dp.linkBus + linkIdx * kDpLinkDescBytes, kDpRbmIdleDescDev0, linkIdx);
    dpdetail::put32(ent + 24u, (1u << 0u) | (42u << 19u));
  }

  // Cookie 13: Errored MPDU (pushReason=0, rxdmaErr=13 FlushReq)
  {
    uint8_t *lk = dp.linkVa + 4u * kDpLinkDescBytes;
    std::memset(lk, 0, kDpLinkDescBytes);
    writeBufAddrInfo(lk + kDpLinkMsduAt, rx.refillBus[13], kRxBufRbmSw1, 13u);
    uint8_t *ent = err.va + 3u * err.entryWords * 4u;
    std::memset(ent, 0, err.entryWords * 4u);
    writeBufAddrInfo(ent, dp.linkBus + 4u * kDpLinkDescBytes, kDpRbmIdleDescDev0, 4u);
    dpdetail::put32(ent + 24u, (0u << 0u) | (kRxdmaEcodeFlushReq << 2u) | (99u << 19u));
  }

  uint32_t ethDelivered = 0u, rawDelivered = 0u;
  ReinjectDedup dedup;
  const uint32_t drained = drainMonitorErrDst(
      dp, rx, io, sw2wbm, mon, dedup, 5000u,
      [&](uint32_t kind, const uint8_t *f, uint32_t len) {
        if (kind == kDpRxEthernet && len == sizeof(ethFrame) && std::memcmp(f, ethFrame, len) == 0) ++ethDelivered;
      },
      [&](const uint8_t *f, uint32_t len) {
        WmiMgmtRx r{};
        r.frame = f;
        r.bytes = len;
        r.freq = 5745u;
        r.channel = 149u;
        r.signalDbm = -45;
        r.flags = kMonRxFlag;
        bool sLog = false;
        uint8_t fKind = 0u;
        if (roc.onMgmtRx(r, 5000u, sLog, &fKind) && fKind == PIANO_WIFI_AWDL_FRAME_PSF) ++rawDelivered;
      });

  CHECK(drained == 4u && err.ours == 4u && *err.tail == 4u * err.entryWords);
  CHECK(mon.errEntries == 4u && mon.errLinks == 5u && mon.errBufs == 4u && mon.errDrops == 1u);
  CHECK(rawDelivered == 1u && roc.rocMgmtMonRaw == 1u && roc.rocMgmtMonAction == 1u &&
        roc.rocMgmtMonAwdl == 1u && roc.rxVdev1Psf == 1u);
  CHECK(ethDelivered == 1u && mon.reinjectOk == 1u && mon.reinjectDup == 1u);
  CHECK(mon.sw2wbmReturned == 5u && mon.sw2wbmFull == 0u && sw2wbm.ours == 5u && chip.regs[kSw2WbmR2] == 5u * 8u);
  CHECK(dpdetail::get32(sw2wbm.va + 2u * 4u) == kWbmRelInfo0SwIdleMsduLink);

  std::free(window);
}
#endif

int main()
{
  testActionFrameAndAllTlvsRoundtrip();
  testMalformedAndBoundsSafety();
  testMasterElectionDeterminism();
  testChannelScheduleProgression();
  testWmiBuildersLayout();
  testGrantListAndVirtualIfRoleContract();
  testPassiveMgmtRxClassifier();
  testSecondaryMacDerivationAndPlacement();
  testRocStateMachineAndWmiServiceCaps();
  testRealWmiServiceReadyAndAvailableTlvs();
  testP2bMode0InertAndNonCollidingMac();
  testP2bVdevAndRocLifecycle();
  testP2bStaPreemptionYield();
  testP2bSleepSynchronousAbortUnder50Ms();
  testP2bWmiEncodersAndPsfLoopback();
  testP3aDescIdNonTruncationAndTimeout();
  testP3aRocProfileFallbackAndPerRocDiag();
  testP3aCtlWireAndUserBridgeTx();
  testP3aDataLlcSnapEui64AndMif();
  testP3aMdnsOpenDropBplistCpioAndBleWake();
  testR11_1WireFixesSlot0SanitizerAndOpClass();
#ifdef WITH_PIANOWIFI_HEADERS
  testR11_1KernelMonitorVdevAndRxPath();
#endif

  if (gFailures != 0) {
    std::printf("wifi_p2p_awdl_host: %d failure(s) of %d assertion(s)\n",
                gFailures, gChecks);
    return 1;
  }
  std::printf("wifi_p2p_awdl_host: ALL TESTS PASSED (%d assertions, 0 failures)\n",
              gChecks);
  return 0;
}
