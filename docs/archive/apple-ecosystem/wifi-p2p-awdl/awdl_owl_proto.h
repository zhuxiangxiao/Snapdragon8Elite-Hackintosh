// SPDX-License-Identifier: BSD-2-Clause-Patent
// Clean-room IEEE 802.11 / AWDL wire protocol codec, deterministic master election,
// channel-slot scheduler, and WCN7860 WMI P2P/Monitor command builders.
// Implemented strictly from public IEEE 802.11 specifications, public Wireshark
// packet-awdl wire-format documentation, and PianoWifi's own WifiWmi.h/WifiHw.h ABI.
// Zero GPL code is referenced or included.
#pragma once

#include <stddef.h>
#include <stdint.h>

namespace pianowifi {
namespace awdl {

// ---------------------------------------------------------------------------
// Wire Constants (IEEE 802.11 Vendor-Specific Action + AWDL)
// ---------------------------------------------------------------------------

constexpr uint8_t kDot11FcTypeMgmtAction = 0xd0;
constexpr uint8_t kDot11CategoryVendorSpecific = 0x7f;  // 127
constexpr uint8_t kAppleOui[3] = {0x00, 0x17, 0xf2};
constexpr uint8_t kAwdlBssid[6] = {0x00, 0x25, 0x00, 0xff, 0x94, 0x73};

constexpr uint8_t kAwdlHdrType = 0x08;
constexpr uint8_t kAwdlVersion10 = 0x10;
constexpr uint8_t kAwdlSubtypePsf = 0x00;  // Periodic Synchronization Frame
constexpr uint8_t kAwdlSubtypeMif = 0x03;  // Master Indication Frame

constexpr uint32_t kDot11HeaderBytes = 24;
constexpr uint32_t kVendorActionPrefixBytes = 4;  // category (1) + OUI (3)
constexpr uint32_t kAwdlFixedHeaderBytes = 12;    // type(1)+ver(1)+sub(1)+res(1)+phyTx(4)+targetTx(4)
constexpr uint32_t kAwdlActionFrameHeaderBytes =
    kDot11HeaderBytes + kVendorActionPrefixBytes + kAwdlFixedHeaderBytes;  // 40 bytes

constexpr uint8_t kAwdlLlcSnap[8] = {0xaa, 0xaa, 0x03, 0x00, 0x17, 0xf2, 0x08, 0x00};

enum AwdlTlvType : uint8_t {
  kTlvSsthRequest = 0x00,
  kTlvServiceRequest = 0x01,
  kTlvServiceResponse = 0x02,
  kTlvSyncParams = 0x04,
  kTlvElectionParams = 0x05,
  kTlvServiceParams = 0x06,
  kTlvHtCaps = 0x07,
  kTlvDataPathState = 0x0c,
  kTlvArpa = 0x10,
  kTlvChannelSeq = 0x12,
  kTlvSyncTree = 0x14,
  kTlvVersion = 0x15,
  kTlvElectionParamsV2 = 0x18,
};

enum AwdlChanSeqEncoding : uint8_t {
  kChanSeqSimple = 0,
  kChanSeqLegacy = 1,
  kChanSeqOpClass = 3,
};

enum AwdlDeviceClass : uint8_t {
  kDevClassUnknown = 0,
  kDevClassMacOs = 1,    // seemoo-lab/owl src/version.h:35 & Ath12kWifi nw_awdl_proto.h:58
  kDevClassIos = 2,      // seemoo-lab/owl src/version.h:36
  kDevClassWatchOs = 4,
  kDevClassTvOs = 8,     // seemoo-lab/owl src/version.h:37
};

// ---------------------------------------------------------------------------
// Safe Unaligned Little-Endian Helpers (No UB)
// ---------------------------------------------------------------------------

namespace detail {

inline uint16_t getLe16(const uint8_t *p)
{
  return uint16_t(uint16_t(p[0]) | (uint16_t(p[1]) << 8));
}

inline uint32_t getLe32(const uint8_t *p)
{
  return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) |
         (uint32_t(p[3]) << 24);
}

inline void putLe16(uint8_t *p, uint16_t v)
{
  p[0] = uint8_t(v & 0xffu);
  p[1] = uint8_t((v >> 8) & 0xffu);
}

inline void putLe32(uint8_t *p, uint32_t v)
{
  p[0] = uint8_t(v & 0xffu);
  p[1] = uint8_t((v >> 8) & 0xffu);
  p[2] = uint8_t((v >> 16) & 0xffu);
  p[3] = uint8_t((v >> 24) & 0xffu);
}

inline void copyBytes(uint8_t *dst, const uint8_t *src, size_t n)
{
  for (size_t i = 0; i < n; ++i) dst[i] = src[i];
}

inline void zeroBytes(uint8_t *dst, size_t n)
{
  for (size_t i = 0; i < n; ++i) dst[i] = 0;
}

inline uint16_t getBe16(const uint8_t *p)
{
  return uint16_t((uint16_t(p[0]) << 8) | uint16_t(p[1]));
}

inline uint32_t getBe32(const uint8_t *p)
{
  return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) |
         (uint32_t(p[2]) << 8) | uint32_t(p[3]);
}

inline uint64_t getBe64(const uint8_t *p)
{
  return (uint64_t(getBe32(p)) << 32) | uint64_t(getBe32(p + 4));
}

inline void putBe16(uint8_t *p, uint16_t v)
{
  p[0] = uint8_t((v >> 8) & 0xffu);
  p[1] = uint8_t(v & 0xffu);
}

inline void putBe32(uint8_t *p, uint32_t v)
{
  p[0] = uint8_t((v >> 24) & 0xffu);
  p[1] = uint8_t((v >> 16) & 0xffu);
  p[2] = uint8_t((v >> 8) & 0xffu);
  p[3] = uint8_t(v & 0xffu);
}

inline void putBe64(uint8_t *p, uint64_t v)
{
  putBe32(p, uint32_t((v >> 32) & 0xffffffffu));
  putBe32(p + 4, uint32_t(v & 0xffffffffu));
}

inline bool equalBytes(const uint8_t *a, const uint8_t *b, size_t n)
{
  if (!a || !b) return false;
  for (size_t i = 0; i < n; ++i) {
    if (a[i] != b[i]) return false;
  }
  return true;
}

inline int compareMac(const uint8_t a[6], const uint8_t b[6])
{
  for (unsigned i = 0; i < 6; ++i) {
    if (a[i] < b[i]) return -1;
    if (a[i] > b[i]) return 1;
  }
  return 0;
}

}  // namespace detail

// ---------------------------------------------------------------------------
// Action Frame Header
// ---------------------------------------------------------------------------

struct AwdlActionHeader {
  uint8_t da[6] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
  uint8_t sa[6] = {};
  uint8_t bssid[6] = {0x00, 0x25, 0x00, 0xff, 0x94, 0x73};
  uint16_t seqNumber = 0;  // 12-bit 802.11 sequence number
  uint8_t version = kAwdlVersion10;
  uint8_t subtype = kAwdlSubtypePsf;
  uint8_t reserved = 0;
  uint32_t phyTxTimeUs = 0;
  uint32_t targetTxTimeUs = 0;
};

inline uint32_t encodeActionHeader(uint8_t *out, uint32_t capacity,
                                     const AwdlActionHeader &hdr)
{
  if (!out || capacity < kAwdlActionFrameHeaderBytes) return 0;
  detail::zeroBytes(out, kAwdlActionFrameHeaderBytes);

  // 802.11 MAC Header (24 bytes)
  out[0] = kDot11FcTypeMgmtAction;
  out[1] = 0x00;
  detail::putLe16(out + 2, 0);  // duration
  detail::copyBytes(out + 4, hdr.da, 6);
  detail::copyBytes(out + 10, hdr.sa, 6);
  detail::copyBytes(out + 16, hdr.bssid, 6);
  detail::putLe16(out + 22, uint16_t((hdr.seqNumber & 0x0fffu) << 4));

  // Vendor-Specific Action Prefix (4 bytes)
  out[24] = kDot11CategoryVendorSpecific;
  out[25] = kAppleOui[0];
  out[26] = kAppleOui[1];
  out[27] = kAppleOui[2];

  // AWDL Fixed Header (12 bytes)
  out[28] = kAwdlHdrType;
  out[29] = hdr.version;
  out[30] = hdr.subtype;
  out[31] = hdr.reserved;
  detail::putLe32(out + 32, hdr.phyTxTimeUs);
  detail::putLe32(out + 36, hdr.targetTxTimeUs);
  return kAwdlActionFrameHeaderBytes;
}

inline bool decodeActionHeader(const uint8_t *frame, uint32_t length,
                               AwdlActionHeader &out,
                               uint32_t &payloadOffset)
{
  if (!frame || length < kAwdlActionFrameHeaderBytes) return false;
  if ((frame[0] & 0xfcu) != kDot11FcTypeMgmtAction) return false;
  if (frame[24] != kDot11CategoryVendorSpecific) return false;
  if (frame[25] != kAppleOui[0] || frame[26] != kAppleOui[1] ||
      frame[27] != kAppleOui[2]) {
    return false;
  }
  if (frame[28] != kAwdlHdrType) return false;

  detail::copyBytes(out.da, frame + 4, 6);
  detail::copyBytes(out.sa, frame + 10, 6);
  detail::copyBytes(out.bssid, frame + 16, 6);
  out.seqNumber = uint16_t(detail::getLe16(frame + 22) >> 4);
  out.version = frame[29];
  out.subtype = frame[30];
  out.reserved = frame[31];
  out.phyTxTimeUs = detail::getLe32(frame + 32);
  out.targetTxTimeUs = detail::getLe32(frame + 36);
  payloadOffset = kAwdlActionFrameHeaderBytes;
  return true;
}

// ---------------------------------------------------------------------------
// Generic AWDL TLV Codec (1B Type + 2B LE Length + Value)
// ---------------------------------------------------------------------------

struct TlvRef {
  uint8_t type = 0;
  uint16_t length = 0;
  const uint8_t *value = nullptr;
};

struct TlvWriter {
  uint8_t *buf = nullptr;
  uint32_t capacity = 0;
  uint32_t offset = 0;
  bool overflow = false;

  bool append(uint8_t type, const uint8_t *val, uint16_t len)
  {
    if (overflow || !buf) {
      overflow = true;
      return false;
    }
    const uint32_t need = 3u + uint32_t(len);
    if (offset > capacity || need > capacity - offset) {
      overflow = true;
      return false;
    }
    buf[offset] = type;
    detail::putLe16(buf + offset + 1, len);
    if (len > 0) {
      if (!val) {
        overflow = true;
        return false;
      }
      detail::copyBytes(buf + offset + 3, val, len);
    }
    offset += need;
    return true;
  }
};

struct TlvCursor {
  const uint8_t *data = nullptr;
  uint32_t length = 0;
  uint32_t offset = 0;
  bool error = false;

  bool next(TlvRef &out)
  {
    if (error || !data || offset >= length) return false;
    if (length - offset < 3u) {
      error = true;
      return false;
    }
    const uint8_t type = data[offset];
    const uint16_t len = detail::getLe16(data + offset + 1);
    if (uint32_t(len) > length - (offset + 3u)) {
      error = true;
      return false;
    }
    out.type = type;
    out.length = len;
    out.value = data + offset + 3u;
    offset += 3u + uint32_t(len);
    return true;
  }
};

// ---------------------------------------------------------------------------
// Core AWDL TLV Payloads
// ---------------------------------------------------------------------------

struct SyncParams {
  uint8_t nextAwChannel = 6;
  uint16_t txCounter = 0;
  uint8_t masterChannel = 6;
  uint8_t guardTime = 0;
  uint16_t awPeriod = 16;
  uint16_t afPeriod = 110;
  uint16_t flags = 0x1800;
  uint16_t awExtLength = 16;
  uint16_t awComLength = 16;
  int16_t remainingAwLength = 0;
  uint8_t minExtCount = 3;
  uint8_t maxExtMulticast = 3;
  uint8_t maxExtUnicast = 3;
  uint8_t maxExtAf = 3;
  uint8_t masterAddr[6] = {};
  uint8_t presenceMode = 4;
  uint8_t reserved = 0;
  uint16_t awSeqNumber = 0;
};
constexpr uint16_t kSyncParamsWireBytes = 31;

inline bool encodeSyncParams(TlvWriter &w, const SyncParams &sp)
{
  uint8_t b[kSyncParamsWireBytes] = {};
  b[0] = sp.nextAwChannel;
  detail::putLe16(b + 1, sp.txCounter);
  b[3] = sp.masterChannel;
  b[4] = sp.guardTime;
  detail::putLe16(b + 5, sp.awPeriod);
  detail::putLe16(b + 7, sp.afPeriod);
  detail::putLe16(b + 9, sp.flags);
  detail::putLe16(b + 11, sp.awExtLength);
  detail::putLe16(b + 13, sp.awComLength);
  detail::putLe16(b + 15, uint16_t(sp.remainingAwLength));
  b[17] = sp.minExtCount;
  b[18] = sp.maxExtMulticast;
  b[19] = sp.maxExtUnicast;
  b[20] = sp.maxExtAf;
  detail::copyBytes(b + 21, sp.masterAddr, 6);
  b[27] = sp.presenceMode;
  b[28] = sp.reserved;
  detail::putLe16(b + 29, sp.awSeqNumber);
  return w.append(kTlvSyncParams, b, kSyncParamsWireBytes);
}

inline bool decodeSyncParams(const TlvRef &tlv, SyncParams &out)
{
  if (tlv.type != kTlvSyncParams || !tlv.value ||
      tlv.length < kSyncParamsWireBytes) {
    return false;
  }
  const uint8_t *b = tlv.value;
  out.nextAwChannel = b[0];
  out.txCounter = detail::getLe16(b + 1);
  out.masterChannel = b[3];
  out.guardTime = b[4];
  out.awPeriod = detail::getLe16(b + 5);
  out.afPeriod = detail::getLe16(b + 7);
  out.flags = detail::getLe16(b + 9);
  out.awExtLength = detail::getLe16(b + 11);
  out.awComLength = detail::getLe16(b + 13);
  out.remainingAwLength = int16_t(detail::getLe16(b + 15));
  out.minExtCount = b[17];
  out.maxExtMulticast = b[18];
  out.maxExtUnicast = b[19];
  out.maxExtAf = b[20];
  detail::copyBytes(out.masterAddr, b + 21, 6);
  out.presenceMode = b[27];
  out.reserved = b[28];
  out.awSeqNumber = detail::getLe16(b + 29);
  return true;
}

struct ElectionParams {
  uint8_t flags = 0;
  uint16_t id = 0;
  uint8_t distanceToMaster = 0;
  uint8_t reserved = 0;
  uint8_t masterAddr[6] = {};
  uint32_t masterMetric = 0;
  uint32_t selfMetric = 0;
  uint32_t reserved2 = 0;
  // Extended V2 fields (used when encoding/decoding kTlvElectionParamsV2)
  uint32_t masterCounter = 0;
  uint32_t selfCounter = 0;
};
constexpr uint16_t kElectionParamsWireBytes = 25;
constexpr uint16_t kElectionParamsV2WireBytes = 21;

inline bool encodeElectionParams(TlvWriter &w, const ElectionParams &ep)
{
  uint8_t b[kElectionParamsWireBytes] = {};
  b[0] = ep.flags;
  detail::putLe16(b + 1, ep.id);
  b[3] = ep.distanceToMaster;
  b[4] = ep.reserved;
  detail::copyBytes(b + 5, ep.masterAddr, 6);
  detail::putLe32(b + 11, ep.masterMetric);
  detail::putLe32(b + 15, ep.selfMetric);
  detail::putLe32(b + 19, ep.reserved2);
  // 2 trailing pad bytes to match 25-byte V1 layout
  return w.append(kTlvElectionParams, b, kElectionParamsWireBytes);
}

inline bool decodeElectionParams(const TlvRef &tlv, ElectionParams &out)
{
  if (tlv.type != kTlvElectionParams || !tlv.value ||
      tlv.length < kElectionParamsWireBytes) {
    return false;
  }
  const uint8_t *b = tlv.value;
  out.flags = b[0];
  out.id = detail::getLe16(b + 1);
  out.distanceToMaster = b[3];
  out.reserved = b[4];
  detail::copyBytes(out.masterAddr, b + 5, 6);
  out.masterMetric = detail::getLe32(b + 11);
  out.selfMetric = detail::getLe32(b + 15);
  out.reserved2 = detail::getLe32(b + 19);
  return true;
}

inline bool encodeElectionParamsV2(TlvWriter &w, const ElectionParams &ep)
{
  uint8_t b[kElectionParamsV2WireBytes] = {};
  detail::putLe16(b + 0, uint16_t(ep.flags));
  detail::putLe32(b + 2, ep.masterCounter);
  b[6] = ep.distanceToMaster;
  detail::copyBytes(b + 7, ep.masterAddr, 6);
  detail::putLe32(b + 13, ep.masterMetric);
  detail::putLe32(b + 17, ep.selfMetric);
  return w.append(kTlvElectionParamsV2, b, kElectionParamsV2WireBytes);
}

inline bool decodeElectionParamsV2(const TlvRef &tlv, ElectionParams &out)
{
  if (tlv.type != kTlvElectionParamsV2 || !tlv.value ||
      tlv.length < kElectionParamsV2WireBytes) {
    return false;
  }
  const uint8_t *b = tlv.value;
  out.flags = uint8_t(detail::getLe16(b + 0) & 0xffu);
  out.masterCounter = detail::getLe32(b + 2);
  out.distanceToMaster = b[6];
  detail::copyBytes(out.masterAddr, b + 7, 6);
  out.masterMetric = detail::getLe32(b + 13);
  out.selfMetric = detail::getLe32(b + 17);
  return true;
}

constexpr uint32_t kMaxChannelSlots = 16;

struct ChannelSlot {
  uint8_t opClassOrFlags = 0;
  uint8_t channel = 0;
};

struct ChannelSeq {
  uint8_t count = 16;          // actual entry count <= kMaxChannelSlots
  uint8_t encoding = kChanSeqOpClass;
  uint8_t duplicateCount = 0;
  uint8_t stepCount = 3;
  uint16_t fillChannel = 0xffffu;
  ChannelSlot slots[kMaxChannelSlots] = {};
};

inline uint8_t opClassForChannel(uint8_t ch)
{
  if (ch >= 1 && ch <= 13) return 81;
  if (ch >= 36 && ch <= 48) return 115;
  if (ch >= 149 && ch <= 165) return 125;  // IEEE 802.11 UNII-3 20 MHz (Ath12kWifi nw_awdl_proto.c:66)
  return 0;
}

inline ChannelSeq makeDefaultSocialChannelSeq()
{
  // Standard AWDL 16-slot social schedule cycling across Ch 6, Ch 44, and Ch 149
  static constexpr uint8_t kSocial[kMaxChannelSlots] = {
      6, 6, 44, 44, 149, 149, 44, 44, 6, 6, 149, 149, 44, 44, 149, 6};
  ChannelSeq cs;
  cs.count = kMaxChannelSlots;
  cs.encoding = kChanSeqOpClass;
  cs.duplicateCount = 0;
  cs.stepCount = 3;
  cs.fillChannel = 0xffffu;
  for (uint32_t i = 0; i < kMaxChannelSlots; ++i) {
    cs.slots[i].channel = kSocial[i];
    cs.slots[i].opClassOrFlags = opClassForChannel(kSocial[i]);
  }
  return cs;
}

inline bool encodeChannelSeq(TlvWriter &w, const ChannelSeq &cs)
{
  if (cs.count == 0 || cs.count > kMaxChannelSlots) return false;
  const uint32_t entryBytes = (cs.encoding == kChanSeqSimple) ? 1u : 2u;
  const uint16_t totalBytes = uint16_t(6u + uint32_t(cs.count) * entryBytes);
  uint8_t b[6u + kMaxChannelSlots * 2u] = {};
  b[0] = uint8_t(cs.count - 1u);  // count minus 1 per AWDL wire encoding
  b[1] = cs.encoding;
  b[2] = cs.duplicateCount;
  b[3] = cs.stepCount;
  detail::putLe16(b + 4, cs.fillChannel);
  uint32_t pos = 6;
  for (uint32_t i = 0; i < cs.count; ++i) {
    if (entryBytes == 1u) {
      b[pos++] = cs.slots[i].channel;
    } else if (cs.encoding == kChanSeqOpClass) {
      // seemoo-lab/owl src/channel.h:44-47 & Ath12kWifi nw_awdl_proto.c:1293-1295: {chan_num, opclass}
      b[pos++] = cs.slots[i].channel;
      b[pos++] = cs.slots[i].opClassOrFlags;
    } else {
      b[pos++] = cs.slots[i].opClassOrFlags;
      b[pos++] = cs.slots[i].channel;
    }
  }
  return w.append(kTlvChannelSeq, b, totalBytes);
}

inline bool decodeChannelSeq(const TlvRef &tlv, ChannelSeq &out)
{
  if (tlv.type != kTlvChannelSeq || !tlv.value || tlv.length < 6u) return false;
  const uint8_t *b = tlv.value;
  const uint32_t count = uint32_t(b[0]) + 1u;
  if (count == 0 || count > kMaxChannelSlots) return false;
  const uint8_t enc = b[1];
  const uint32_t entryBytes = (enc == kChanSeqSimple) ? 1u : 2u;
  if (tlv.length < 6u + count * entryBytes) return false;

  out.count = uint8_t(count);
  out.encoding = enc;
  out.duplicateCount = b[2];
  out.stepCount = b[3];
  out.fillChannel = detail::getLe16(b + 4);
  uint32_t pos = 6;
  for (uint32_t i = 0; i < count; ++i) {
    if (entryBytes == 1u) {
      out.slots[i].channel = b[pos++];
      out.slots[i].opClassOrFlags = opClassForChannel(out.slots[i].channel);
    } else if (enc == kChanSeqOpClass) {
      out.slots[i].channel = b[pos++];
      out.slots[i].opClassOrFlags = b[pos++];
    } else {
      out.slots[i].opClassOrFlags = b[pos++];
      out.slots[i].channel = b[pos++];
    }
  }
  return true;
}

// Prevents IO80211AWDLPeer::updateAwdlChanSeq returning -3 / reason=1 when slot 0 is 0
// (unixnu-huanmeng docs/issues/2026-12-05-awdl-af-parse-error-reason1.md).
inline void sanitizeChannelSeqSlot0(ChannelSeq &cs, uint8_t fallbackChan = 6u)
{
  const uint8_t safeCh = (opClassForChannel(fallbackChan) != 0u) ? fallbackChan : 6u;
  if (cs.count == 0u) {
    cs = makeDefaultSocialChannelSeq();
    return;
  }
  if (cs.slots[0].channel == 0u || opClassForChannel(cs.slots[0].channel) == 0u) {
    cs.slots[0].channel = safeCh;
    cs.slots[0].opClassOrFlags = opClassForChannel(safeCh);
  }
}

constexpr uint32_t kArpaHostMax = 63;

struct Arpa {
  uint8_t flags = 0;
  uint8_t hostLen = 0;
  char host[kArpaHostMax + 1] = {};
};

inline bool encodeArpa(TlvWriter &w, const Arpa &arpa)
{
  if (arpa.hostLen > kArpaHostMax) return false;
  uint8_t b[2u + kArpaHostMax] = {};
  b[0] = arpa.flags;
  b[1] = arpa.hostLen;
  for (uint8_t i = 0; i < arpa.hostLen; ++i) b[2u + i] = uint8_t(arpa.host[i]);
  return w.append(kTlvArpa, b, uint16_t(2u + arpa.hostLen));
}

inline bool decodeArpa(const TlvRef &tlv, Arpa &out)
{
  if (tlv.type != kTlvArpa || !tlv.value || tlv.length < 2u) return false;
  const uint8_t len = tlv.value[1];
  if (len > kArpaHostMax || uint32_t(2u + len) > tlv.length) return false;
  out.flags = tlv.value[0];
  out.hostLen = len;
  for (uint8_t i = 0; i < len; ++i) out.host[i] = char(tlv.value[2u + i]);
  out.host[len] = '\0';
  return true;
}

struct DataPathState {
  uint16_t flags = 0;
  char countryCode[3] = {'U', 'S', '\0'};
  uint16_t socialChannels = 0;
  uint8_t awdlAddr[6] = {};
  uint16_t extFlags = 0;
  bool hasInfra = false;
  uint8_t infraBssid[6] = {};
  uint16_t infraChannel = 0;
};
constexpr uint16_t kDataPathBaseWireBytes = 15;
constexpr uint16_t kDataPathInfraWireBytes = 23;

inline bool encodeDataPathState(TlvWriter &w, const DataPathState &dp)
{
  uint8_t b[kDataPathInfraWireBytes] = {};
  detail::putLe16(b + 0, dp.flags);
  b[2] = uint8_t(dp.countryCode[0]);
  b[3] = uint8_t(dp.countryCode[1]);
  b[4] = uint8_t(dp.countryCode[2]);
  detail::putLe16(b + 5, dp.socialChannels);
  detail::copyBytes(b + 7, dp.awdlAddr, 6);
  detail::putLe16(b + 13, dp.extFlags);
  if (dp.hasInfra) {
    detail::copyBytes(b + 15, dp.infraBssid, 6);
    detail::putLe16(b + 21, dp.infraChannel);
    return w.append(kTlvDataPathState, b, kDataPathInfraWireBytes);
  }
  return w.append(kTlvDataPathState, b, kDataPathBaseWireBytes);
}

inline bool decodeDataPathState(const TlvRef &tlv, DataPathState &out)
{
  if (tlv.type != kTlvDataPathState || !tlv.value ||
      tlv.length < kDataPathBaseWireBytes) {
    return false;
  }
  const uint8_t *b = tlv.value;
  out.flags = detail::getLe16(b + 0);
  out.countryCode[0] = char(b[2]);
  out.countryCode[1] = char(b[3]);
  out.countryCode[2] = '\0';
  out.socialChannels = detail::getLe16(b + 5);
  detail::copyBytes(out.awdlAddr, b + 7, 6);
  out.extFlags = detail::getLe16(b + 13);
  if (tlv.length >= kDataPathInfraWireBytes) {
    out.hasInfra = true;
    detail::copyBytes(out.infraBssid, b + 15, 6);
    out.infraChannel = detail::getLe16(b + 21);
  } else {
    out.hasInfra = false;
    detail::zeroBytes(out.infraBssid, 6);
    out.infraChannel = 0;
  }
  return true;
}

constexpr uint32_t kSyncTreeMaxNodes = 16;

struct SyncTree {
  uint8_t count = 0;
  uint8_t addrs[kSyncTreeMaxNodes][6] = {};
};

inline bool encodeSyncTree(TlvWriter &w, const SyncTree &st)
{
  if (st.count > kSyncTreeMaxNodes) return false;
  uint8_t b[kSyncTreeMaxNodes * 6u] = {};
  for (uint8_t i = 0; i < st.count; ++i) {
    detail::copyBytes(b + uint32_t(i) * 6u, st.addrs[i], 6);
  }
  return w.append(kTlvSyncTree, b, uint16_t(uint32_t(st.count) * 6u));
}

inline bool decodeSyncTree(const TlvRef &tlv, SyncTree &out)
{
  if (tlv.type != kTlvSyncTree || (tlv.length % 6u) != 0) return false;
  const uint32_t n = tlv.length / 6u;
  if (n > kSyncTreeMaxNodes) return false;
  if (n > 0 && !tlv.value) return false;
  out.count = uint8_t(n);
  for (uint32_t i = 0; i < n; ++i) {
    detail::copyBytes(out.addrs[i], tlv.value + i * 6u, 6);
  }
  return true;
}

struct Version {
  uint8_t majorVersion = 10;  // 0xa2 avoids macOS 26C5035r isLegacyPeerNotRoutable (<= 0x1f)
  uint8_t minorVersion = 2;
  uint8_t deviceClass = kDevClassMacOs;
};
constexpr uint16_t kVersionWireBytes = 2;

inline bool encodeVersion(TlvWriter &w, const Version &ver)
{
  if (ver.majorVersion > 15 || ver.minorVersion > 15) return false;
  const uint8_t b[kVersionWireBytes] = {
      uint8_t((ver.majorVersion << 4) | (ver.minorVersion & 0x0fu)),
      ver.deviceClass};
  return w.append(kTlvVersion, b, kVersionWireBytes);
}

inline bool decodeVersion(const TlvRef &tlv, Version &out)
{
  if (tlv.type != kTlvVersion || !tlv.value || tlv.length < kVersionWireBytes) {
    return false;
  }
  out.majorVersion = uint8_t((tlv.value[0] >> 4) & 0x0fu);
  out.minorVersion = uint8_t(tlv.value[0] & 0x0fu);
  out.deviceClass = tlv.value[1];
  return true;
}

// ---------------------------------------------------------------------------
// Deterministic AWDL Master Election & Channel-Slot Schedule Calculator
// ---------------------------------------------------------------------------

struct ElectionCandidate {
  uint32_t masterMetric = 0;
  uint32_t selfMetric = 0;
  uint32_t masterCounter = 0;
  uint32_t selfCounter = 0;
  uint8_t distanceToMaster = 0;
  uint8_t masterAddr[6] = {};
  uint8_t selfAddr[6] = {};
};

// Returns >0 if `a` outranks `b` as cluster master, <0 if `b` outranks `a`, 0 if identical.
inline int compareElectionCandidates(const ElectionCandidate &a,
                                     const ElectionCandidate &b)
{
  if (a.masterMetric != b.masterMetric) return (a.masterMetric > b.masterMetric) ? 1 : -1;
  if (a.masterCounter != b.masterCounter) return (a.masterCounter > b.masterCounter) ? 1 : -1;
  if (a.selfMetric != b.selfMetric) return (a.selfMetric > b.selfMetric) ? 1 : -1;
  if (a.distanceToMaster != b.distanceToMaster) {
    return (a.distanceToMaster < b.distanceToMaster) ? 1 : -1;
  }
  if (a.selfCounter != b.selfCounter) return (a.selfCounter > b.selfCounter) ? 1 : -1;
  const int mcmp = detail::compareMac(a.masterAddr, b.masterAddr);
  if (mcmp != 0) return mcmp;
  return detail::compareMac(a.selfAddr, b.selfAddr);
}

inline uint8_t channelAtAwSlot(const ChannelSeq &cs, uint32_t awSeqNumber)
{
  if (cs.count == 0 || cs.count > kMaxChannelSlots) return 0;
  const uint32_t stepDiv = uint32_t(cs.stepCount) + 1u;
  const uint32_t repDiv = uint32_t(cs.duplicateCount) + 1u;
  const uint32_t idx = ((awSeqNumber / stepDiv) / repDiv) % uint32_t(cs.count);
  const uint8_t ch = cs.slots[idx].channel;
  if (ch == 0 && cs.fillChannel != 0xffffu) {
    return uint8_t(cs.fillChannel & 0xffu);
  }
  return ch;
}

// ---------------------------------------------------------------------------
// WCN7860 WMI P2P / Monitor VDEV_CREATE + MGMT_TX_SEND Command Builders
// Aligned byte-for-byte with package/PianoWifi/WifiHw.h and WifiWmi.h TLV ABI.
// ---------------------------------------------------------------------------

namespace wmi {

constexpr uint32_t kCmdHeaderBytes = 4;
constexpr uint32_t kTlvHeaderBytes = 4;
constexpr uint32_t kCmdIdMask = 0xffffffu;
constexpr uint32_t kTlvLenMask = 0xffffu;
constexpr uint32_t kTlvTagShift = 16;

constexpr uint32_t kCmdStartScan = 0x03001u;
constexpr uint32_t kCmdStopScan = 0x03002u;
constexpr uint32_t kCmdVdevCreate = 0x05001;
constexpr uint32_t kCmdVdevDelete = 0x05002u;
constexpr uint32_t kCmdMgmtTxSend = 0x07008;
constexpr uint32_t kCmdOffchanDataTxSend = 0x07009;

constexpr uint32_t kEvtScan = 0x03001u;
constexpr uint32_t kEvtVdevDeleteResp = 0x05006u;
constexpr uint32_t kEvtMgmtTxCompletion = 0x07006u;

constexpr uint32_t kTagArrayByte = 0x011;
constexpr uint32_t kTagArrayStruct = 0x012;
constexpr uint32_t kTagArrayFixedStruct = 0x013u;
constexpr uint32_t kTagScanEvent = 0x024u;
constexpr uint32_t kTagStartScanCmd = 0x04du;
constexpr uint32_t kTagStopScanCmd = 0x04eu;
constexpr uint32_t kTagVdevCreateCmd = 0x056;
constexpr uint32_t kTagVdevDeleteCmd = 0x057u;
constexpr uint32_t kTagVdevTxrxStreams = 0x19b;
constexpr uint32_t kTagMgmtTxSendCmd = 0x1a6;
constexpr uint32_t kTagMgmtTxComplEvent = 0x1a7u;
constexpr uint32_t kTagVdevDeleteRespEvent = 0x1c2u;

constexpr uint32_t kStartScanWords = 39u;
constexpr uint32_t kScanFlagPassive = 0x1u;
constexpr uint32_t kScanFlagChanStatEvent = 0x10u;
constexpr uint32_t kScanFlagPromisc = 0x0100u;
constexpr uint32_t kScanFlagOffchanMgmtTx = 0x2000u;
constexpr uint32_t kScanFlagOffchanDataTx = 0x4000u;
constexpr uint8_t kRocProfileFull = 0u;
constexpr uint8_t kRocProfileOffchan = 1u;
constexpr uint8_t kRocProfileLegacy = 2u;
constexpr uint32_t kStopScanOne = 0u;
constexpr uint32_t kScanEvStarted = 1u << 0;
constexpr uint32_t kScanEvCompleted = 1u << 1;
constexpr uint32_t kScanEvBssChannel = 1u << 2;
constexpr uint32_t kScanEvForeignChannel = 1u << 3;
constexpr uint32_t kScanEvDequeued = 1u << 4;
constexpr uint32_t kScanEvPreempted = 1u << 5;
constexpr uint32_t kScanEvStartFailed = 1u << 6;
constexpr uint32_t kScanEvForeignChannelExit = 1u << 8;
constexpr uint32_t kScanReasonCompleted = 0u;
constexpr uint32_t kScanReasonCancelled = 1u;
constexpr uint32_t kScanReasonPreempted = 2u;

constexpr uint32_t kVdevTypeAp = 1;
constexpr uint32_t kVdevTypeStation = 2;
constexpr uint32_t kVdevTypeIbss = 3;
constexpr uint32_t kVdevTypeMonitor = 4;

constexpr uint32_t kVdevSubtypeNone = 0;
constexpr uint32_t kVdevSubtypeP2pDevice = 1;
constexpr uint32_t kVdevSubtypeP2pClient = 2;
constexpr uint32_t kVdevSubtypeP2pGo = 3;

constexpr uint32_t kBandCount = 2;
constexpr uint32_t kVdevStatsIdInvalid = 0xff;
constexpr uint32_t kMgmtTxWords = 8;
constexpr uint32_t kMgmtTxInlineMax = 64;

struct Writer {
  uint8_t *buf = nullptr;
  uint32_t cap = 0;
  uint32_t len = 0;
  bool overflow = false;
};

inline void begin(Writer &w, uint8_t *buf, uint32_t cap, uint32_t cmdId)
{
  w = Writer{buf, cap, 0, false};
  if (!buf || cap < kCmdHeaderBytes) {
    w.overflow = true;
    return;
  }
  detail::putLe32(buf, cmdId & kCmdIdMask);
  w.len = kCmdHeaderBytes;
}

inline uint8_t *allocTlv(Writer &w, uint32_t tag, uint32_t bytes)
{
  if (w.overflow) return nullptr;
  const uint32_t padded = (bytes + 3u) & ~3u;
  if (padded > kTlvLenMask || padded + kTlvHeaderBytes > w.cap - w.len) {
    w.overflow = true;
    return nullptr;
  }
  uint8_t *at = w.buf + w.len;
  const uint32_t hdr = (padded & kTlvLenMask) | ((tag & 0xffffu) << kTlvTagShift);
  detail::putLe32(at, hdr);
  detail::zeroBytes(at + kTlvHeaderBytes, padded);
  w.len += kTlvHeaderBytes + padded;
  return at + kTlvHeaderBytes;
}

inline void putWord(uint8_t *base, uint32_t wordIdx, uint32_t val)
{
  if (base) detail::putLe32(base + wordIdx * 4u, val);
}

inline uint32_t buildVdevCreateTyped(uint8_t *buf, uint32_t cap,
                                     uint32_t vdevId, uint32_t vdevType,
                                     uint32_t vdevSubtype, const uint8_t mac[6],
                                     uint32_t pdevId, uint32_t chains)
{
  Writer w;
  begin(w, buf, cap, kCmdVdevCreate);
  uint8_t *cmd = allocTlv(w, kTagVdevCreateCmd, 11u * 4u);
  if (cmd) {
    putWord(cmd, 0, vdevId);
    putWord(cmd, 1, vdevType);
    putWord(cmd, 2, vdevSubtype);
    if (mac) detail::copyBytes(cmd + 3u * 4u, mac, 6);
    putWord(cmd, 5, kBandCount);
    putWord(cmd, 6, pdevId);
    putWord(cmd, 9, 0);
    putWord(cmd, 10, kVdevStatsIdInvalid);
  }
  uint8_t *arr = allocTlv(w, kTagArrayStruct, kBandCount * 16u);
  if (arr) {
    const uint32_t streamChains = chains ? chains : 1u;
    for (uint32_t band = 0; band < kBandCount; ++band) {
      uint8_t *entry = arr + band * 16u;
      const uint32_t hdr =
          (3u * 4u) | ((kTagVdevTxrxStreams & 0xffffu) << kTlvTagShift);
      detail::putLe32(entry, hdr);
      putWord(entry + 4, 0, band);
      putWord(entry + 4, 1, streamChains);
      putWord(entry + 4, 2, streamChains);
    }
  }
  return w.overflow ? 0 : w.len;
}

inline uint32_t buildMgmtTxAction(uint8_t *buf, uint32_t cap,
                                  uint32_t vdevId, uint32_t descId,
                                  uint32_t freqMhz, uint64_t busAddr,
                                  const uint8_t *frame, uint32_t frameBytes)
{
  if (!frame || frameBytes == 0) return 0;
  Writer w;
  begin(w, buf, cap, kCmdMgmtTxSend);
  const uint32_t inlineBytes =
      frameBytes < kMgmtTxInlineMax ? frameBytes : kMgmtTxInlineMax;
  uint8_t *cmd = allocTlv(w, kTagMgmtTxSendCmd, kMgmtTxWords * 4u);
  if (cmd) {
    putWord(cmd, 0, vdevId);
    putWord(cmd, 1, descId);
    putWord(cmd, 2, freqMhz);
    putWord(cmd, 3, uint32_t(busAddr & 0xffffffffu));
    putWord(cmd, 4, uint32_t(busAddr >> 32));
    putWord(cmd, 5, frameBytes);
    putWord(cmd, 6, inlineBytes);
    putWord(cmd, 7, 0);  // tx_params_valid = 0
  }
  uint8_t *inlineArr = allocTlv(w, kTagArrayByte, inlineBytes);
  if (inlineArr) detail::copyBytes(inlineArr, frame, inlineBytes);
  return w.overflow ? 0 : w.len;
}

inline uint32_t buildVdevDelete(uint8_t *buf, uint32_t cap, uint32_t vdevId)
{
  Writer w;
  begin(w, buf, cap, kCmdVdevDelete);
  uint8_t *cmd = allocTlv(w, kTagVdevDeleteCmd, 4u);
  if (cmd) putWord(cmd, 0u, vdevId);
  return w.overflow ? 0u : w.len;
}

inline uint32_t buildRocStartScan(uint8_t *buf, uint32_t cap, uint32_t scanId,
                                  uint32_t requestorId, uint32_t vdevId,
                                  uint32_t freqMhz, uint32_t dwellMs,
                                  uint8_t flagProfile = kRocProfileFull)
{
  if ((freqMhz != 2437u && freqMhz != 5220u && freqMhz != 5745u) ||
      dwellMs < 16u || dwellMs > 5000u) {
    return 0u;
  }
  const bool useFull = (flagProfile == kRocProfileFull);
  const bool useOffchan = (flagProfile <= kRocProfileOffchan);
  const uint32_t numBssids = useFull ? 2u : 1u;
  Writer w;
  begin(w, buf, cap, kCmdStartScan);
  uint8_t *cmd = allocTlv(w, kTagStartScanCmd, kStartScanWords * 4u);
  if (cmd) {
    constexpr uint32_t kEvents = kScanEvStarted | kScanEvCompleted | kScanEvBssChannel |
                                 kScanEvForeignChannel | kScanEvDequeued | kScanEvPreempted |
                                 kScanEvStartFailed | kScanEvForeignChannelExit;
    uint32_t flags = kScanFlagPassive | kScanFlagChanStatEvent;
    if (useOffchan) flags |= kScanFlagOffchanMgmtTx;
    if (useFull) flags |= kScanFlagPromisc | kScanFlagOffchanDataTx;
    putWord(cmd, 0u, scanId);
    putWord(cmd, 1u, requestorId);
    putWord(cmd, 2u, vdevId);
    putWord(cmd, 3u, 0u);
    putWord(cmd, 4u, kEvents);
    putWord(cmd, 5u, dwellMs);
    putWord(cmd, 6u, dwellMs);
    putWord(cmd, 12u, dwellMs + 250u);
    putWord(cmd, 14u, flags);
    putWord(cmd, 16u, 1u);
    putWord(cmd, 17u, numBssids);
    putWord(cmd, 34u, 0u);
    putWord(cmd, 35u, 40u);
    putWord(cmd, 36u, 70u);
    putWord(cmd, 37u, 70u);
  }
  uint8_t *chans = allocTlv(w, 0x010u, 4u);  // kTagArrayUint32
  if (chans) putWord(chans, 0u, freqMhz);
  (void)allocTlv(w, kTagArrayFixedStruct, 0u);
  uint8_t *bssid = allocTlv(w, kTagArrayFixedStruct, numBssids * 8u);
  if (bssid) {
    for (uint32_t i = 0; i < 6u; ++i) bssid[i] = 0xffu;
    if (useFull) {
      for (uint32_t i = 0; i < 6u; ++i) bssid[8u + i] = kAwdlBssid[i];
    }
  }
  (void)allocTlv(w, kTagArrayByte, 0u);
  return w.overflow ? 0u : w.len;
}

inline uint32_t buildRocStopScan(uint8_t *buf, uint32_t cap, uint32_t scanId)
{
  if (!scanId) return 0u;
  Writer w;
  begin(w, buf, cap, kCmdStopScan);
  uint8_t *cmd = allocTlv(w, kTagStopScanCmd, 5u * 4u);
  if (cmd) {
    putWord(cmd, 0u, 0u);
    putWord(cmd, 1u, scanId);
    putWord(cmd, 2u, kStopScanOne);
    putWord(cmd, 3u, 0u);
    putWord(cmd, 4u, 0u);
  }
  return w.overflow ? 0u : w.len;
}

inline const uint8_t *findWmiTlvHost(const uint8_t *payload, uint32_t length,
                                      uint32_t targetTag, uint32_t *outLen = nullptr)
{
  if (!payload) return nullptr;
  uint32_t off = 0;
  while (length - off >= kTlvHeaderBytes) {
    const uint32_t hdr = detail::getLe32(payload + off);
    const uint32_t tlvLen = hdr & kTlvLenMask;
    const uint32_t tlvTag = hdr >> kTlvTagShift;
    const uint32_t padded = (tlvLen + 3u) & ~3u;
    if (padded > length - (off + kTlvHeaderBytes)) return nullptr;
    if (tlvTag == targetTag) {
      if (outLen) *outLen = tlvLen;
      return payload + off + kTlvHeaderBytes;
    }
    off += kTlvHeaderBytes + padded;
  }
  return nullptr;
}

inline bool parseVdevDeleteResp(uint32_t &vdevIdOut, const uint8_t *payload, uint32_t length)
{
  uint32_t size = 0u;
  const uint8_t *ev = findWmiTlvHost(payload, length, kTagVdevDeleteRespEvent, &size);
  if (!ev || size < 4u) return false;
  vdevIdOut = detail::getLe32(ev);
  return true;
}

}  // namespace wmi

// ---------------------------------------------------------------------------
// Kernel NativeSandboxGrantProcess & VIRTUAL_IF_ROLE (req 96) Contract Helpers
// Matches XNU 0090-k27-native-sandbox-grant-list.patch semantics cleanly.
// ---------------------------------------------------------------------------

namespace detail {

inline size_t cStrLen(const char *s)
{
  size_t n = 0;
  while (s && s[n] != '\0') ++n;
  return n;
}

inline const char *cStrChr(const char *s, char ch)
{
  if (!s) return nullptr;
  while (*s != '\0') {
    if (*s == ch) return s;
    ++s;
  }
  return nullptr;
}

inline int cStrNCmp(const char *a, const char *b, size_t n)
{
  for (size_t i = 0; i < n; ++i) {
    const unsigned char ca = static_cast<unsigned char>(a[i]);
    const unsigned char cb = static_cast<unsigned char>(b[i]);
    if (ca != cb) return ca < cb ? -1 : 1;
    if (ca == '\0') return 0;
  }
  return 0;
}

}  // namespace detail

inline bool sandboxGrantListMatches(const char *grantCsv, const char *procName)
{
  if (!grantCsv || !procName || !procName[0]) return false;
  const size_t nameLen = detail::cStrLen(procName);
  const char *rest = grantCsv;
  while (*rest != '\0') {
    const char *comma = detail::cStrChr(rest, ',');
    const size_t memberLen = comma ? size_t(comma - rest) : detail::cStrLen(rest);
    if (memberLen == nameLen && detail::cStrNCmp(procName, rest, nameLen) == 0) {
      return true;
    }
    if (!comma) break;
    rest = comma + 1;
  }
  return false;
}

// ---------------------------------------------------------------------------
// Phase 2a Clean-Room Helpers (Zero Heap, <= 256 B Stack for 16 KiB Kext Thread):
// 1. Passive WMI MGMT_RX (0x07001) AWDL Action Frame Classifier
// 2. Upstream ath12k enum wmi_tlv_service P2P/DBS/Offchan Capability Parser
// 3. Collision-Free Secondary P2P/AWDL MAC Derivation
// 4. Owly-Style Shared/Exclusive/Off-Channel Placement & ROC State Machine
// ---------------------------------------------------------------------------

enum class RxAwdlClass : uint8_t {
  kOther = 0,
  kAwdlPsf = 1,
  kAwdlMif = 2,
  kMalformed = 3,
};

struct RxAwdlSummary {
  RxAwdlClass kind = RxAwdlClass::kOther;
  uint8_t sa[6] = {};
  uint8_t subtype = 0;
  uint8_t tlvCount = 0;
  uint32_t phyTxTimeUs = 0;
  uint32_t targetTxTimeUs = 0;
};

constexpr uint32_t kMaxAwdlFrameBytes = 1500;

inline bool isZeroMac(const uint8_t mac[6])
{
  return (mac[0] | mac[1] | mac[2] | mac[3] | mac[4] | mac[5]) == 0;
}

inline RxAwdlClass classifyMgmtRxAwdlFrame(const uint8_t *frame, uint32_t length,
                                           RxAwdlSummary &out)
{
  out = RxAwdlSummary{};
  if (!frame || length > kMaxAwdlFrameBytes || length < kDot11HeaderBytes) {
    out.kind = RxAwdlClass::kMalformed;
    return out.kind;
  }

  // Only inspect unencrypted IEEE 802.11 Management Action frames (FC type/subtype 0xd0).
  const uint8_t fc0 = frame[0];
  const uint8_t fc1 = frame[1];
  if ((fc0 & 0xfcu) != kDot11FcTypeMgmtAction) {
    out.kind = RxAwdlClass::kOther;
    return out.kind;
  }
  if ((fc1 & 0x40u) != 0) {
    // Protected bit must never be set on AWDL public management Action frames.
    out.kind = RxAwdlClass::kMalformed;
    return out.kind;
  }
  if (length < kDot11HeaderBytes + kVendorActionPrefixBytes) {
    out.kind = RxAwdlClass::kMalformed;
    return out.kind;
  }
  if (frame[24] != kDot11CategoryVendorSpecific ||
      frame[25] != kAppleOui[0] || frame[26] != kAppleOui[1] ||
      frame[27] != kAppleOui[2]) {
    out.kind = RxAwdlClass::kOther;
    return out.kind;
  }
  if (length < kAwdlActionFrameHeaderBytes || frame[28] != kAwdlHdrType) {
    if (length >= kDot11HeaderBytes + kVendorActionPrefixBytes + 1u &&
        frame[28] != kAwdlHdrType) {
      out.kind = RxAwdlClass::kOther;
      return out.kind;
    }
    out.kind = RxAwdlClass::kMalformed;
    return out.kind;
  }

  AwdlActionHeader hdr;
  uint32_t payloadOffset = 0;
  if (!decodeActionHeader(frame, length, hdr, payloadOffset)) {
    out.kind = RxAwdlClass::kMalformed;
    return out.kind;
  }
  if ((hdr.sa[0] & 0x01u) != 0 || isZeroMac(hdr.sa)) {
    out.kind = RxAwdlClass::kMalformed;
    return out.kind;
  }
  if (hdr.version != kAwdlVersion10 ||
      (hdr.subtype != kAwdlSubtypePsf && hdr.subtype != kAwdlSubtypeMif)) {
    out.kind = RxAwdlClass::kMalformed;
    return out.kind;
  }

  TlvCursor cur{frame + payloadOffset, length - payloadOffset, 0, false};
  TlvRef tlv;
  uint8_t count = 0;
  while (cur.next(tlv)) {
    if (count < 0xffu) ++count;
  }
  if (cur.error) {
    out.kind = RxAwdlClass::kMalformed;
    return out.kind;
  }

  detail::copyBytes(out.sa, hdr.sa, 6);
  out.subtype = hdr.subtype;
  out.tlvCount = count;
  out.phyTxTimeUs = hdr.phyTxTimeUs;
  out.targetTxTimeUs = hdr.targetTxTimeUs;
  out.kind = (hdr.subtype == kAwdlSubtypePsf) ? RxAwdlClass::kAwdlPsf
                                              : RxAwdlClass::kAwdlMif;
  return out.kind;
}

// Upstream Linux drivers/net/wireless/ath/ath12k/wmi.h enum wmi_tlv_service bit indices
// and WMI_SERVICE_READY / WMI_SERVICE_AVAILABLE TLV decoders.
namespace wmi {

constexpr uint32_t kEvtServiceReady = 0x00001u;
constexpr uint32_t kEvtServiceAvailable = 0x00003u;
constexpr uint32_t kEvtServiceReadyExt2 = 0x04022u;
constexpr uint32_t kEvtMgmtRx = 0x07001u;

constexpr uint32_t kTagArrayUint32 = 0x010u;
constexpr uint32_t kTagServiceReadyEvent = 0x020u;
constexpr uint32_t kTagMgmtRxHeader = 0x02cu;
constexpr uint32_t kTagServiceAvailableEvent = 0x22fu;

// WMI_SERVICE_READY encodes 4 service bits per 32-bit word (WMI_SERVICE_BITS_IN_SIZE32 = 4).
// WMI_SERVICE_AVAILABLE packs 32 service bits per 32-bit word (WMI_AVAIL_SERVICE_BITS_IN_SIZE32 = 32).
constexpr uint32_t kWmiSvcReadyBitsPerWord = 4u;
constexpr uint32_t kWmiSvcMaxBase = 128u;
constexpr uint32_t kWmiSvcMaxExt = 256u;
constexpr uint32_t kWmiSvcSegWords = 4u;
constexpr uint32_t kWmiSvcPackedWords = 12u;  // 384 bits packed 32 bits/word

constexpr uint32_t kSvcNan = 52;
constexpr uint32_t kSvcDualBandSimultaneous = 70;
constexpr uint32_t kSvcMgmtTxWmi = 76;
constexpr uint32_t kSvcP2pListenOffload = 106;
constexpr uint32_t kSvcMultipleVdevRestart = 120;
constexpr uint32_t kSvcOffchanTxWmi = 123;
constexpr uint32_t kSvcVdevLimitOffchan = 130;
constexpr uint32_t kSvcOffchanDataTid = 144;
constexpr uint32_t kSvcRxPromiscEnable = 145;
constexpr uint32_t kSvcSpoofMac = 155;
constexpr uint32_t kSvcDualBeaconMcc = 159;

struct WmiP2pCapabilities {
  bool nanSupported = false;
  bool dbsSupported = false;
  bool mgmtTxWmi = false;
  bool p2pListenOffload = false;
  bool multipleVdevRestart = false;
  bool offchanTxWmi = false;
  bool vdevLimitOffchan = false;
  bool offchanDataTid = false;
  bool rxPromiscEnable = false;
  bool spoofMac = false;
  bool dualBeaconMcc = false;
};

struct WmiServiceBitmapAccumulator {
  bool readySeen = false;
  bool availSeen = false;
  uint32_t readyBitmapWords = 0;
  uint32_t availEvents = 0;
  uint32_t availSegOffset = 0;
  uint32_t availExt2Words = 0;
  uint32_t bits[kWmiSvcPackedWords] = {};
};

inline const uint8_t *findWmiTlv(const uint8_t *payload, uint32_t length,
                                 uint32_t targetTag, uint32_t *outLen = nullptr)
{
  if (!payload) return nullptr;
  uint32_t off = 0;
  while (length - off >= kTlvHeaderBytes) {
    const uint32_t hdr = detail::getLe32(payload + off);
    const uint32_t tlvLen = hdr & kTlvLenMask;
    const uint32_t tlvTag = hdr >> kTlvTagShift;
    const uint32_t padded = (tlvLen + 3u) & ~3u;
    if (padded > length - (off + kTlvHeaderBytes)) return nullptr;
    if (tlvTag == targetTag) {
      if (outLen) *outLen = tlvLen;
      return payload + off + kTlvHeaderBytes;
    }
    off += kTlvHeaderBytes + padded;
  }
  return nullptr;
}

inline void mergePackedServiceBits(uint32_t *dst, uint32_t dstWords,
                                   uint32_t bitOffset, const uint32_t *src,
                                   uint32_t srcWords)
{
  if (!dst || !src || !dstWords || !srcWords) return;
  if (bitOffset >= dstWords * 32u) return;
  const uint32_t wordIdx = bitOffset >> 5u;
  const uint32_t bitShift = bitOffset & 31u;
  for (uint32_t i = 0; i < srcWords; ++i) {
    const uint32_t w = src[i];
    if (wordIdx + i < dstWords) {
      dst[wordIdx + i] |= (w << bitShift);
    }
    if (bitShift != 0u && wordIdx + i + 1u < dstWords) {
      dst[wordIdx + i + 1u] |= (w >> (32u - bitShift));
    }
  }
}

inline bool parseWmiServiceReadyTlv(WmiServiceBitmapAccumulator &acc,
                                   const uint8_t *payload, uint32_t length)
{
  uint32_t evLen = 0;
  const uint8_t *ev = findWmiTlv(payload, length, kTagServiceReadyEvent, &evLen);
  if (!ev || evLen < 4u * 20u) return false;
  acc.readySeen = true;
  uint32_t bmLen = 0;
  const uint8_t *bm = findWmiTlv(payload, length, kTagArrayUint32, &bmLen);
  if (bm && bmLen >= 4u) {
    const uint32_t words = bmLen / 4u;
    acc.readyBitmapWords = words;
    for (uint32_t j = 0;
         j < kWmiSvcMaxBase && (j / kWmiSvcReadyBitsPerWord) < words; ++j) {
      const uint32_t w = detail::getLe32(bm + (j / kWmiSvcReadyBitsPerWord) * 4u);
      if ((w & (1u << (j & (kWmiSvcReadyBitsPerWord - 1u)))) != 0u) {
        acc.bits[j >> 5u] |= (1u << (j & 31u));
      }
    }
  }
  return true;
}

inline bool parseWmiServiceAvailableTlv(WmiServiceBitmapAccumulator &acc,
                                       const uint8_t *payload, uint32_t length)
{
  uint32_t evLen = 0;
  const uint8_t *ev =
      findWmiTlv(payload, length, kTagServiceAvailableEvent, &evLen);
  if (!ev || evLen < 4u * 5u) return false;
  const uint32_t segOff = detail::getLe32(ev);
  uint32_t seg[kWmiSvcSegWords] = {};
  for (uint32_t i = 0; i < kWmiSvcSegWords; ++i) {
    seg[i] = detail::getLe32(ev + 4u * (1u + i));
  }
  acc.availSeen = true;
  ++acc.availEvents;
  acc.availSegOffset = segOff;
  mergePackedServiceBits(acc.bits, kWmiSvcPackedWords, segOff, seg, kWmiSvcSegWords);

  uint32_t extLen = 0;
  const uint8_t *ext = findWmiTlv(payload, length, kTagArrayUint32, &extLen);
  if (ext && extLen >= 4u) {
    const uint32_t extWordsCount = extLen / 4u;
    acc.availExt2Words = extWordsCount;
    const uint32_t keep =
        extWordsCount < kWmiSvcSegWords ? extWordsCount : kWmiSvcSegWords;
    uint32_t extWords[kWmiSvcSegWords] = {};
    for (uint32_t i = 0; i < keep; ++i) {
      extWords[i] = detail::getLe32(ext + 4u * i);
    }
    mergePackedServiceBits(acc.bits, kWmiSvcPackedWords, kWmiSvcMaxExt,
                           extWords, keep);
  }
  return true;
}

inline bool testWmiServiceBit(const uint32_t *words, uint32_t wordCount, uint32_t bit)
{
  const uint32_t widx = bit >> 5u;
  if (!words || widx >= wordCount) return false;
  return ((words[widx] >> (bit & 31u)) & 1u) != 0;
}

inline WmiP2pCapabilities parseWmiServiceBitmapP2pCaps(const uint32_t *words,
                                                       uint32_t wordCount)
{
  WmiP2pCapabilities c;
  c.nanSupported = testWmiServiceBit(words, wordCount, kSvcNan);
  c.dbsSupported = testWmiServiceBit(words, wordCount, kSvcDualBandSimultaneous);
  c.mgmtTxWmi = testWmiServiceBit(words, wordCount, kSvcMgmtTxWmi);
  c.p2pListenOffload = testWmiServiceBit(words, wordCount, kSvcP2pListenOffload);
  c.multipleVdevRestart = testWmiServiceBit(words, wordCount, kSvcMultipleVdevRestart);
  c.offchanTxWmi = testWmiServiceBit(words, wordCount, kSvcOffchanTxWmi);
  c.vdevLimitOffchan = testWmiServiceBit(words, wordCount, kSvcVdevLimitOffchan);
  c.offchanDataTid = testWmiServiceBit(words, wordCount, kSvcOffchanDataTid);
  c.rxPromiscEnable = testWmiServiceBit(words, wordCount, kSvcRxPromiscEnable);
  c.spoofMac = testWmiServiceBit(words, wordCount, kSvcSpoofMac);
  c.dualBeaconMcc = testWmiServiceBit(words, wordCount, kSvcDualBeaconMcc);
  return c;
}

inline WmiP2pCapabilities parseWmiServiceBitmapP2pCaps(
    const WmiServiceBitmapAccumulator &acc)
{
  return parseWmiServiceBitmapP2pCaps(acc.bits, kWmiSvcPackedWords);
}

}  // namespace wmi

// Derive non-colliding locally administered unicast MAC for secondary WCN7860 VDEV slots 1..3.
inline bool deriveSecondaryP2pMac(const uint8_t primaryMac[6], uint8_t slotId,
                                  uint8_t outMac[6])
{
  if (!primaryMac || !outMac || slotId < 1 || slotId > 3) return false;
  detail::copyBytes(outMac, primaryMac, 6);
  outMac[0] = uint8_t(((outMac[0] | 0x02u) & ~0x01u) ^ uint8_t(slotId << 2u));
  return true;
}

enum class AwdlPlacement : uint8_t {
  kNone = 0,
  kSharedSocial = 1,
  kExclusiveSocial = 2,
  kOffChannelRoc = 3,
};

inline bool isAwdlSocialChannel(uint8_t ch)
{
  return ch == 6 || ch == 44 || ch == 149;
}

inline AwdlPlacement selectAwdlPlacement(bool staAssociated, uint8_t staChannel,
                                         bool staBusyOrSleeping,
                                         bool allowOffChannelRoc)
{
  if (staBusyOrSleeping) return AwdlPlacement::kNone;
  if (!staAssociated) return AwdlPlacement::kExclusiveSocial;
  if (isAwdlSocialChannel(staChannel)) return AwdlPlacement::kSharedSocial;
  return allowOffChannelRoc ? AwdlPlacement::kOffChannelRoc : AwdlPlacement::kNone;
}

enum class RocState : uint8_t {
  kIdle = 0,
  kStarting = 1,
  kOnChannel = 2,
  kCancelling = 3,
};

enum class RocPreemptReason : uint8_t {
  kNone = 0,
  kStaScan = 1,
  kStaRoamOrAuth = 2,
  kRadioSleep = 3,
};

struct RocController {
  static constexpr uint32_t kMinDwellMs = 16;
  static constexpr uint32_t kMaxDwellMs = 5000;

  RocState state = RocState::kIdle;
  uint32_t freqMhz = 0;
  uint32_t dwellMs = 0;
  uint64_t deadlineMs = 0;
  RocPreemptReason lastPreempt = RocPreemptReason::kNone;

  static bool isAllowedSocialFreqMhz(uint32_t freq)
  {
    return freq == 2437u || freq == 5220u || freq == 5745u;
  }

  bool request(uint32_t targetFreqMhz, uint32_t reqDwellMs, uint64_t nowMs)
  {
    if (state != RocState::kIdle) return false;
    if (!isAllowedSocialFreqMhz(targetFreqMhz)) return false;
    if (reqDwellMs < kMinDwellMs || reqDwellMs > kMaxDwellMs) return false;
    state = RocState::kStarting;
    freqMhz = targetFreqMhz;
    dwellMs = reqDwellMs;
    deadlineMs = nowMs + reqDwellMs;
    lastPreempt = RocPreemptReason::kNone;
    return true;
  }

  bool onForeignChan(uint64_t nowMs)
  {
    if (state != RocState::kStarting) return false;
    state = RocState::kOnChannel;
    deadlineMs = nowMs + dwellMs;
    return true;
  }

  bool onTick(uint64_t nowMs)
  {
    if (state != RocState::kOnChannel) return false;
    if (nowMs >= deadlineMs) {
      state = RocState::kIdle;
      freqMhz = 0;
      dwellMs = 0;
      return true;
    }
    return false;
  }

  bool preempt(RocPreemptReason reason)
  {
    if (state == RocState::kIdle || reason == RocPreemptReason::kNone) return false;
    lastPreempt = reason;
    state = RocState::kIdle;
    freqMhz = 0;
    dwellMs = 0;
    return true;
  }
};

// ---------------------------------------------------------------------------
// Phase 3A Kernel Control Wire Contract (com.unixnu.driver.PianoWifi.awdl)
// Mirrors PianoWifiAwdlCtl.h byte-for-byte with pure fixed-width PODs.
// ---------------------------------------------------------------------------

namespace ctl {

constexpr char kControlName[] = "com.unixnu.driver.PianoWifi.awdl";
constexpr uint32_t kVersion = 1u;
constexpr uint32_t kFrameMax = 1536u;
constexpr uint32_t kMsgMax = 1664u;
constexpr uint8_t kRocFlagFwdVendorAction = 1u << 0;

enum FrameKind : uint8_t {
  kFramePsf = 1u,
  kFrameMif = 2u,
  kFrameVendorAction = 3u,
  kFrameData = 4u,
  kFrameOtherAction = 5u,
};

enum MsgType : uint16_t {
  kMsgStatus = 1u,
  kMsgRxFrame = 2u,
  kMsgTxComp = 3u,
  kMsgStatusQuery = 16u,
  kMsgSetRocCfg = 17u,
  kMsgTxFrame = 18u,
};

struct Hdr {
  uint16_t type = 0;
  uint16_t length = 0;
  uint32_t seq = 0;
} __attribute__((packed));

struct Status {
  uint32_t version = 0;
  uint32_t mode = 0;
  uint32_t state = 0;
  uint32_t vdev_id = 0;
  uint8_t p2p_mac[6] = {};
  uint8_t primary_mac[6] = {};
  uint8_t roc_profile = 0;
  uint8_t sta_assoc = 0;
  uint8_t sta_channel = 0;
  uint8_t active_channel = 0;
  uint16_t dwell_ms = 0;
  uint16_t reserved = 0;
  uint32_t active_freq_mhz = 0;
  uint32_t roc_starts = 0;
  uint32_t roc_completed = 0;
  uint32_t roc_preempted = 0;
  uint32_t roc_fw_preempted = 0;
  uint64_t rx_vdev1_total = 0;
  uint64_t roc_mgmt_all = 0;
  uint32_t roc_mgmt_beacon = 0;
  uint32_t roc_mgmt_probe = 0;
  uint32_t roc_mgmt_action = 0;
  uint32_t roc_mgmt_vendor_action = 0;
  uint32_t tx_sent = 0;
  uint32_t tx_acked = 0;
  uint32_t tx_failed = 0;
} __attribute__((packed));

struct RxMeta {
  uint64_t ts_ms = 0;
  uint32_t freq_mhz = 0;
  uint16_t channel = 0;
  int16_t signal_dbm = 0;
  uint16_t frame_len = 0;
  uint8_t frame_kind = 0;
  uint8_t subtype = 0;
  uint32_t flags = 0;
} __attribute__((packed));

struct TxComp {
  uint32_t tx_seq = 0;
  uint32_t status = 0;
  int32_t ack_rssi = 0;
  uint32_t desc_id = 0;
} __attribute__((packed));

struct RocCfg {
  uint8_t preferred_channel = 0;
  uint8_t flags = 0;
  uint16_t dwell_ms = 0;
  uint32_t ttl_ms = 0;
} __attribute__((packed));

struct TxMeta {
  uint32_t freq_mhz = 0;
  uint16_t frame_len = 0;
  uint16_t flags = 0;
} __attribute__((packed));

static_assert(sizeof(Hdr) == 8u, "Hdr wire size mismatch");
static_assert(sizeof(Status) == 100u, "Status wire size mismatch");
static_assert(sizeof(RxMeta) == 24u, "RxMeta wire size mismatch");
static_assert(sizeof(TxComp) == 16u, "TxComp wire size mismatch");
static_assert(sizeof(RocCfg) == 8u, "RocCfg wire size mismatch");
static_assert(sizeof(TxMeta) == 8u, "TxMeta wire size mismatch");

inline uint32_t encodeStatusQueryMsg(uint8_t *out, uint32_t cap, uint32_t seq)
{
  if (!out || cap < sizeof(Hdr)) return 0u;
  Hdr h{kMsgStatusQuery, uint16_t(sizeof(Hdr)), seq};
  detail::copyBytes(out, reinterpret_cast<const uint8_t *>(&h), sizeof(h));
  return uint32_t(sizeof(h));
}

inline uint32_t encodeSetRocCfgMsg(uint8_t *out, uint32_t cap, uint32_t seq, const RocCfg &cfg)
{
  constexpr uint32_t total = uint32_t(sizeof(Hdr) + sizeof(RocCfg));
  if (!out || cap < total) return 0u;
  Hdr h{kMsgSetRocCfg, uint16_t(total), seq};
  detail::copyBytes(out, reinterpret_cast<const uint8_t *>(&h), sizeof(h));
  detail::copyBytes(out + sizeof(h), reinterpret_cast<const uint8_t *>(&cfg), sizeof(cfg));
  return total;
}

inline uint32_t encodeTxFrameMsg(uint8_t *out, uint32_t cap, uint32_t seq, uint32_t freqMhz,
                                 const uint8_t *frame, uint16_t frameLen, uint16_t flags = 0u)
{
  if (!out || !frame || frameLen < 32u || frameLen > kFrameMax) return 0u;
  const uint32_t total = uint32_t(sizeof(Hdr) + sizeof(TxMeta)) + uint32_t(frameLen);
  if (total > cap || total > kMsgMax) return 0u;
  Hdr h{kMsgTxFrame, uint16_t(total), seq};
  TxMeta tm{freqMhz, frameLen, flags};
  detail::copyBytes(out, reinterpret_cast<const uint8_t *>(&h), sizeof(h));
  detail::copyBytes(out + sizeof(h), reinterpret_cast<const uint8_t *>(&tm), sizeof(tm));
  detail::copyBytes(out + sizeof(h) + sizeof(tm), frame, frameLen);
  return total;
}

}  // namespace ctl

// ---------------------------------------------------------------------------
// Phase 2b / 3A State Machine & Validated Data/Mgmt Helpers
// ---------------------------------------------------------------------------

constexpr uint32_t kP2bVdevId = 1u;
constexpr uint32_t kP2bRocScanIdBase = 0xa030u;
constexpr uint32_t kP2bTxDescBase = 0x180u;
constexpr uint32_t kP2bTxDescMask = 0x380u;
constexpr uint32_t kP2bTxDescSeqMask = 0x7fu;
constexpr uint32_t kP2bQuiesceBudgetMs = 45u;
constexpr uint32_t kP2bMaxPrefTtlMs = 10000u;
constexpr uint32_t kP2bSocialFreqs[3] = {2437u, 5220u, 5745u};
constexpr uint8_t kP2bSocialChans[3] = {6u, 44u, 149u};

constexpr uint32_t kAwdlDataHdrBytes = 8u;
constexpr uint16_t kAwdlEtherTypeIpv6 = 0x86ddu;

inline uint8_t channelToSocialIndex(uint8_t ch)
{
  for (uint8_t i = 0; i < 3u; ++i) {
    if (kP2bSocialChans[i] == ch) return i;
  }
  return 0xffu;
}

inline uint8_t freqToSocialIndex(uint32_t freqMhz)
{
  for (uint8_t i = 0; i < 3u; ++i) {
    if (kP2bSocialFreqs[i] == freqMhz) return i;
  }
  return 0xffu;
}

inline uint8_t freqToSocialChannel(uint32_t freqMhz)
{
  const uint8_t idx = freqToSocialIndex(freqMhz);
  return (idx < 3u) ? kP2bSocialChans[idx] : 0u;
}

inline uint32_t socialChannelToFreq(uint8_t ch)
{
  const uint8_t idx = channelToSocialIndex(ch);
  return (idx < 3u) ? kP2bSocialFreqs[idx] : 0u;
}

inline bool isAwdlDataFrame(const uint8_t *frame, uint32_t length)
{
  if (!frame || length < 32u || length > ctl::kFrameMax) return false;
  if ((frame[0] & 0x0cu) != 0x08u) return false;
  const uint8_t sub = frame[0] & 0xf0u;
  if (sub != 0x00u && sub != 0x80u) return false;
  if ((frame[1] & 0x43u) != 0u) return false;
  const uint32_t hdrBytes = (sub == 0x80u) ? 26u : 24u;
  if (length < hdrBytes + 16u) return false;
  return detail::equalBytes(frame + hdrBytes, kAwdlLlcSnap, 8u);
}

inline bool validateUserTxFrame(const uint8_t *frame, uint32_t bytes, const uint8_t p2pMac[6])
{
  if (!frame || !p2pMac || isZeroMac(p2pMac) || (p2pMac[0] & 0x01u) != 0u) return false;
  if (bytes < 32u || bytes > ctl::kFrameMax) return false;
  if ((frame[1] & 0x43u) != 0u) return false;
  if (!detail::equalBytes(frame + 10u, p2pMac, 6u)) return false;
  if (!detail::equalBytes(frame + 16u, kAwdlBssid, 6u)) return false;
  if ((frame[0] & 0xfcu) == kDot11FcTypeMgmtAction) {
    if (bytes < kAwdlActionFrameHeaderBytes) return false;
    return frame[24] == kDot11CategoryVendorSpecific &&
           detail::equalBytes(frame + 25u, kAppleOui, 3u) && frame[28] == kAwdlHdrType;
  }
  return isAwdlDataFrame(frame, bytes);
}

inline uint32_t buildCleanRoomPsfFrame(uint8_t *buf, uint32_t cap, const uint8_t sa[6],
                                       uint16_t dot11Seq, uint8_t channel, uint16_t txCounter,
                                       uint16_t awSeq, uint32_t phyTxTimeUs)
{
  if (!buf || !sa || (sa[0] & 0x01u) != 0u || isZeroMac(sa)) return 0u;
  AwdlActionHeader hdr;
  detail::copyBytes(hdr.sa, sa, 6u);
  hdr.seqNumber = dot11Seq;
  hdr.version = kAwdlVersion10;
  hdr.subtype = kAwdlSubtypePsf;
  hdr.phyTxTimeUs = phyTxTimeUs;
  hdr.targetTxTimeUs = phyTxTimeUs;
  const uint32_t hlen = encodeActionHeader(buf, cap, hdr);
  if (hlen == 0u) return 0u;

  TlvWriter w{buf, cap, hlen, false};
  SyncParams sp;
  sp.nextAwChannel = channel;
  sp.txCounter = txCounter;
  sp.masterChannel = channel;
  detail::copyBytes(sp.masterAddr, sa, 6u);
  sp.awSeqNumber = awSeq;
  (void)encodeSyncParams(w, sp);
  (void)encodeChannelSeq(w, makeDefaultSocialChannelSeq());
  Version ver{10u, 2u, kDevClassMacOs};
  (void)encodeVersion(w, ver);
  return w.overflow ? 0u : w.offset;
}

enum class P2bMode : uint32_t { kOff = 0u, kPassiveRx = 1u, kActivePsf = 2u, kUserBridge = 3u };

enum class P2bVdevState : uint8_t {
  kDisabled = 0,
  kCreatePending = 1,
  kVdevSettle = 2,
  kReadyIdle = 3,
  kRocStarting = 4,
  kRocOnChannel = 5,
  kRocStopping = 6,
  kDeletePending = 7,
  kDeletingVdev = 8,
};

enum class P2bPreempt : uint8_t {
  kNone = 0,
  kStaData = 1,
  kStaScan = 2,
  kStaJoin = 3,
  kSleepOrStop = 4,
  kModeOff = 5,
};

struct P2pRocStateMachine {
  static constexpr uint32_t kMinDwellMs = 16u;
  static constexpr uint32_t kMaxDwellMs = 5000u;
  static constexpr uint32_t kDefaultDwellMs = 150u;
  static constexpr uint32_t kRocFwGraceMs = 100u;
  static constexpr uint32_t kVdevSettleMs = 40u;
  static constexpr uint32_t kRocGapAssocMs = 200u;
  static constexpr uint32_t kRocGapIdleMs = 150u;
  static constexpr uint32_t kPreemptCooldownMs = 80u;
  static constexpr uint32_t kRocStartTimeoutMs = 500u;
  static constexpr uint32_t kRocStopTimeoutMs = 200u;
  static constexpr uint32_t kVdevDeleteTimeoutMs = 300u;
  static constexpr uint32_t kUrgentStopTimeoutMs = 20u;
  static constexpr uint32_t kUrgentDeleteTimeoutMs = 20u;
  static constexpr uint32_t kPsfMinIntervalMs = 110u;
  static constexpr uint32_t kTxTimeoutMs = 500u;

  struct Action {
    enum class Kind : uint8_t {
      kNone = 0,
      kSendVdevCreate = 1,
      kSendRocStart = 2,
      kSendRocStop = 3,
      kSendPsfTx = 4,
      kSendVdevDelete = 5,
      kSendUserTx = 6,
    };
    Kind kind = Kind::kNone;
    uint32_t freqMhz = 0;
    uint32_t dwellMs = 0;
    uint32_t scanId = 0;
    uint32_t descId = 0;
    uint32_t userSeq = 0;
    uint16_t dot11Seq = 0;
    uint16_t txCounter = 0;
    uint16_t awSeq = 0;
    uint8_t channel = 0;
    uint8_t socialIdx = 0;
    uint8_t flagProfile = wmi::kRocProfileFull;
    P2bPreempt stopReason = P2bPreempt::kNone;
    bool stopIsTimeout = false;
  };

  struct TickContext {
    P2bMode wantedMode = P2bMode::kOff;
    bool staAssociated = false;
    bool hasTxBuf = false;
    bool hasUserTx = false;
    uint8_t rxSocialMask = 0x07u;
    uint8_t txSocialMask = 0u;
    uint8_t staSocialIdx = 0xffu;
    P2bPreempt preempt = P2bPreempt::kNone;
    uint32_t userTxFreq = 0;
    uint32_t userTxSeq = 0;
    uint64_t nowMs = 0;
  };

  P2bVdevState state = P2bVdevState::kDisabled;
  bool macReady = false;
  bool teardownWanted = false;
  bool urgentTeardown = false;
  bool psfSentThisRoc = false;
  bool txInFlight = false;
  bool lastStaAssoc = false;
  bool forwardAllVendorAct = false;

  uint8_t p2pMac[6] = {};
  uint8_t socialCursor = 0;
  uint8_t activeSocialIdx = 0;
  uint8_t preferredSocialIdx = 0xffu;
  uint8_t rocFlagProfile = wmi::kRocProfileFull;
  uint8_t consecStartFails = 0;
  uint8_t lastSubtype = 0;
  uint8_t lastTlvCount = 0;
  uint8_t lastSa[6] = {};
  uint8_t lastActCat = 0;
  uint8_t lastActOui[3] = {};

  uint16_t dot11Seq = 1u;
  uint16_t txCounter = 1u;
  uint16_t awSeq = 0u;

  uint32_t dwellMs = kDefaultDwellMs;
  uint32_t activeFreqMhz = 0;
  uint32_t currentScanId = 0;
  uint32_t scanSeq = 0;
  uint32_t txSeq = 0;
  uint32_t lastTxDescId = 0;
  uint32_t activeUserTxDescId = 0;
  uint32_t activeUserTxSeq = 0;

  uint64_t vdevSettleUntilMs = 0;
  uint64_t nextRocAtMs = 0;
  uint64_t rocDeadlineMs = 0;
  uint64_t stopSentAtMs = 0;
  uint64_t deleteSentAtMs = 0;
  uint64_t lastPsfTxMs = 0;
  uint64_t txSentAtMs = 0;
  uint64_t preferredUntilMs = 0;

  uint32_t vdevCreates = 0;
  uint32_t vdevDeletes = 0;
  uint32_t vdevDeleteResp = 0;
  uint32_t vdevDeleteTimeouts = 0;
  uint32_t rocStarts = 0;
  uint32_t rocOnChan = 0;
  uint32_t rocCompleted = 0;
  uint32_t rocStopsSent = 0;
  uint32_t rocPreempted = 0;
  uint32_t rocFwPreempted = 0;
  uint32_t rocStartFailed = 0;
  uint32_t rocProfileFallbacks = 0;
  uint32_t rocTimeouts = 0;
  uint32_t staleScanEvents = 0;
  uint32_t cmdFailures = 0;
  uint32_t quiesceTimeouts = 0;

  uint64_t rocMgmtAll = 0;
  uint32_t rocMgmtBeacon = 0;
  uint32_t rocMgmtProbe = 0;
  uint32_t rocMgmtAction = 0;
  uint32_t rocMgmtVendorAction = 0;
  uint32_t rocMgmtOther = 0;
  uint32_t rocMgmtCh[4] = {};
  uint32_t lastActFreq = 0;
  uint32_t lastActBytes = 0;

  uint64_t rxVdev1Total = 0;
  uint64_t rxVdev1Psf = 0;
  uint64_t rxVdev1Mif = 0;
  uint64_t rxVdev1Data = 0;
  uint64_t rxVdev1Mal = 0;
  uint64_t rxVdev1Bad = 0;
  uint64_t rxSelfEcho = 0;
  uint32_t ch6Count = 0;
  uint32_t ch44Count = 0;
  uint32_t ch149Count = 0;
  uint32_t chOtherCount = 0;

  uint32_t txSent = 0;
  uint32_t txAcked = 0;
  uint32_t txCompOk = 0;
  uint32_t txCompNoAck = 0;
  uint32_t txCompOther = 0;
  uint32_t txFailed = 0;
  uint32_t txTimeouts = 0;
  uint32_t lastTxStatus = 0;
  int32_t lastTxAckRssi = 0;
  P2bPreempt lastPreempt = P2bPreempt::kNone;

  bool configure(const uint8_t primaryMac[6], uint32_t reqDwellMs = kDefaultDwellMs)
  {
    if (!deriveSecondaryP2pMac(primaryMac, 1u, p2pMac) || isZeroMac(primaryMac) ||
        (primaryMac[0] & 0x01u) != 0u) {
      macReady = false;
      return false;
    }
    dwellMs = (reqDwellMs < kMinDwellMs) ? kMinDwellMs
            : (reqDwellMs > kMaxDwellMs) ? kMaxDwellMs
                                         : reqDwellMs;
    macReady = true;
    return true;
  }

  void applyRocConfig(uint8_t prefChan, uint16_t newDwellMs, uint32_t ttlMs, bool fwdVendor, uint64_t nowMs)
  {
    forwardAllVendorAct = fwdVendor;
    if (newDwellMs >= kMinDwellMs && newDwellMs <= kMaxDwellMs) dwellMs = newDwellMs;
    if (prefChan == 0u) {
      preferredSocialIdx = 0xffu;
      preferredUntilMs = 0u;
    } else {
      const uint8_t idx = channelToSocialIndex(prefChan);
      if (idx < 3u) {
        preferredSocialIdx = idx;
        const uint32_t boundedTtl = (ttlMs == 0u) ? 2000u : (ttlMs > kP2bMaxPrefTtlMs ? kP2bMaxPrefTtlMs : ttlMs);
        preferredUntilMs = nowMs + boundedTtl;
      }
    }
  }

  bool isActive() const { return state != P2bVdevState::kDisabled; }

  bool isRocActive() const
  {
    return state == P2bVdevState::kRocStarting || state == P2bVdevState::kRocOnChannel ||
           state == P2bVdevState::kRocStopping;
  }

  void clearRocState()
  {
    currentScanId = 0u;
    activeFreqMhz = 0u;
    psfSentThisRoc = false;
  }

  void forceDisabled()
  {
    state = P2bVdevState::kDisabled;
    teardownWanted = false;
    urgentTeardown = false;
    txInFlight = false;
    lastTxDescId = 0u;
    activeUserTxDescId = 0u;
    activeUserTxSeq = 0u;
    clearRocState();
  }

  uint8_t peekSocialIndex(uint8_t mask, uint8_t preferIdx, uint8_t txNeedIdx = 0xffu, uint64_t nowMs = 0u) const
  {
    if ((mask & 0x07u) == 0u) return 0xffu;
    if (txNeedIdx < 3u && (mask & uint8_t(1u << txNeedIdx)) != 0u) return txNeedIdx;
    if (preferredSocialIdx < 3u && nowMs < preferredUntilMs && (mask & uint8_t(1u << preferredSocialIdx)) != 0u) {
      return preferredSocialIdx;
    }
    if (scanSeq == 0u && preferIdx < 3u && (mask & uint8_t(1u << preferIdx)) != 0u) return preferIdx;
    for (uint8_t s = 0; s < 3u; ++s) {
      const uint8_t idx = uint8_t((socialCursor + s) % 3u);
      if ((mask & uint8_t(1u << idx)) != 0u) return idx;
    }
    return 0xffu;
  }

  Action makeStopAction(P2bPreempt why, bool timedOut) const
  {
    Action a;
    a.kind = Action::Kind::kSendRocStop;
    a.scanId = currentScanId;
    a.stopReason = why;
    a.stopIsTimeout = timedOut;
    return a;
  }

  Action step(const TickContext &ctx)
  {
    lastStaAssoc = ctx.staAssociated;
    if (!macReady) return Action{};
    if (txInFlight && ctx.nowMs >= txSentAtMs + kTxTimeoutMs) {
      txInFlight = false;
      activeUserTxDescId = 0u;
      activeUserTxSeq = 0u;
      ++txTimeouts;
    }

    const bool wantStop = (ctx.wantedMode == P2bMode::kOff) || (ctx.preempt == P2bPreempt::kSleepOrStop);
    if (wantStop) {
      if (state == P2bVdevState::kDisabled) return Action{};
      teardownWanted = true;
      if (ctx.preempt == P2bPreempt::kSleepOrStop) urgentTeardown = true;
      if (state == P2bVdevState::kCreatePending) {
        forceDisabled();
        return Action{};
      }
      if (state == P2bVdevState::kVdevSettle || state == P2bVdevState::kReadyIdle) {
        state = P2bVdevState::kDeletePending;
      } else if (state == P2bVdevState::kRocStarting || state == P2bVdevState::kRocOnChannel) {
        return makeStopAction(urgentTeardown ? P2bPreempt::kSleepOrStop : P2bPreempt::kModeOff, false);
      } else if (state == P2bVdevState::kRocStopping) {
        const uint32_t lim = urgentTeardown ? kUrgentStopTimeoutMs : kRocStopTimeoutMs;
        if (ctx.nowMs < stopSentAtMs + lim) return Action{};
        ++rocTimeouts;
        clearRocState();
        state = P2bVdevState::kDeletePending;
      }
      if (state == P2bVdevState::kDeletePending) {
        Action a;
        a.kind = Action::Kind::kSendVdevDelete;
        return a;
      }
      if (state == P2bVdevState::kDeletingVdev) {
        const uint32_t dlim = urgentTeardown ? kUrgentDeleteTimeoutMs : kVdevDeleteTimeoutMs;
        if (ctx.nowMs >= deleteSentAtMs + dlim) {
          ++vdevDeleteTimeouts;
          if (urgentTeardown) ++quiesceTimeouts;
          forceDisabled();
        }
      }
      return Action{};
    }

    if (state == P2bVdevState::kDeletePending) {
      Action a;
      a.kind = Action::Kind::kSendVdevDelete;
      return a;
    }
    if (state == P2bVdevState::kDeletingVdev) {
      if (ctx.nowMs >= deleteSentAtMs + kVdevDeleteTimeoutMs) {
        ++vdevDeleteTimeouts;
        forceDisabled();
      }
      return Action{};
    }
    if (state == P2bVdevState::kRocStopping) {
      if (ctx.nowMs >= stopSentAtMs + kRocStopTimeoutMs) {
        ++rocTimeouts;
        clearRocState();
        if (teardownWanted) {
          Action a;
          a.kind = Action::Kind::kSendVdevDelete;
          state = P2bVdevState::kDeletePending;
          return a;
        }
        state = P2bVdevState::kReadyIdle;
        nextRocAtMs = ctx.nowMs + (ctx.staAssociated ? kRocGapAssocMs : kRocGapIdleMs);
      }
      return Action{};
    }
    if (state == P2bVdevState::kDisabled) state = P2bVdevState::kCreatePending;
    if (state == P2bVdevState::kCreatePending) {
      Action a;
      a.kind = Action::Kind::kSendVdevCreate;
      return a;
    }
    if (state == P2bVdevState::kVdevSettle) {
      if (ctx.nowMs < vdevSettleUntilMs) return Action{};
      state = P2bVdevState::kReadyIdle;
    }
    if (state == P2bVdevState::kReadyIdle) {
      if (ctx.preempt != P2bPreempt::kNone) {
        if (ctx.nowMs + kPreemptCooldownMs > nextRocAtMs) nextRocAtMs = ctx.nowMs + kPreemptCooldownMs;
        return Action{};
      }
      if (ctx.nowMs < nextRocAtMs) return Action{};
      const uint8_t txNeedIdx = (ctx.wantedMode == P2bMode::kUserBridge && ctx.hasUserTx)
                                    ? freqToSocialIndex(ctx.userTxFreq)
                                    : 0xffu;
      const uint8_t idx = peekSocialIndex(ctx.rxSocialMask, ctx.staSocialIdx, txNeedIdx, ctx.nowMs);
      if (idx >= 3u) return Action{};
      Action a;
      a.kind = Action::Kind::kSendRocStart;
      a.freqMhz = kP2bSocialFreqs[idx];
      a.channel = kP2bSocialChans[idx];
      a.socialIdx = idx;
      a.dwellMs = dwellMs;
      a.scanId = kP2bRocScanIdBase + (scanSeq & 1u);
      a.flagProfile = rocFlagProfile;
      return a;
    }
    if (state == P2bVdevState::kRocStarting || state == P2bVdevState::kRocOnChannel) {
      if (ctx.preempt != P2bPreempt::kNone) return makeStopAction(ctx.preempt, false);
      if (ctx.nowMs >= rocDeadlineMs) return makeStopAction(P2bPreempt::kNone, true);
      if (state == P2bVdevState::kRocOnChannel && ctx.hasTxBuf && !txInFlight && activeSocialIdx < 3u &&
          (ctx.txSocialMask & uint8_t(1u << activeSocialIdx)) != 0u) {
        if (ctx.wantedMode == P2bMode::kUserBridge && ctx.hasUserTx && ctx.userTxFreq == activeFreqMhz) {
          Action a;
          a.kind = Action::Kind::kSendUserTx;
          a.freqMhz = activeFreqMhz;
          a.channel = kP2bSocialChans[activeSocialIdx];
          a.descId = kP2bTxDescBase | ((txSeq + 1u) & kP2bTxDescSeqMask);
          a.userSeq = ctx.userTxSeq;
          return a;
        }
        if (ctx.wantedMode == P2bMode::kActivePsf && !psfSentThisRoc &&
            (lastPsfTxMs == 0u || ctx.nowMs >= lastPsfTxMs + kPsfMinIntervalMs)) {
          Action a;
          a.kind = Action::Kind::kSendPsfTx;
          a.freqMhz = activeFreqMhz;
          a.channel = kP2bSocialChans[activeSocialIdx];
          a.descId = kP2bTxDescBase | ((txSeq + 1u) & kP2bTxDescSeqMask);
          a.dot11Seq = dot11Seq;
          a.txCounter = txCounter;
          a.awSeq = awSeq;
          return a;
        }
      }
    }
    return Action{};
  }

  void onCommandSent(const Action &act, uint64_t nowMs)
  {
    if (act.kind == Action::Kind::kSendVdevCreate) {
      state = P2bVdevState::kVdevSettle;
      vdevSettleUntilMs = nowMs + kVdevSettleMs;
      nextRocAtMs = vdevSettleUntilMs;
      teardownWanted = urgentTeardown = false;
      ++vdevCreates;
    } else if (act.kind == Action::Kind::kSendRocStart) {
      state = P2bVdevState::kRocStarting;
      currentScanId = act.scanId;
      activeSocialIdx = act.socialIdx;
      socialCursor = uint8_t((act.socialIdx + 1u) % 3u);
      activeFreqMhz = act.freqMhz;
      rocDeadlineMs = nowMs + kRocStartTimeoutMs;
      psfSentThisRoc = false;
      ++scanSeq;
      ++rocStarts;
    } else if (act.kind == Action::Kind::kSendRocStop) {
      state = P2bVdevState::kRocStopping;
      stopSentAtMs = nowMs;
      ++rocStopsSent;
      if (act.stopIsTimeout) ++rocTimeouts;
      if (act.stopReason != P2bPreempt::kNone) {
        lastPreempt = act.stopReason;
        ++rocPreempted;
      }
    } else if (act.kind == Action::Kind::kSendPsfTx) {
      txInFlight = true;
      lastTxDescId = act.descId;
      txSentAtMs = nowMs;
      lastPsfTxMs = nowMs;
      psfSentThisRoc = true;
      ++txSeq;
      ++txSent;
      ++dot11Seq;
      ++txCounter;
      ++awSeq;
    } else if (act.kind == Action::Kind::kSendUserTx) {
      txInFlight = true;
      lastTxDescId = act.descId;
      activeUserTxDescId = act.descId;
      activeUserTxSeq = act.userSeq;
      txSentAtMs = nowMs;
      ++txSeq;
      ++txSent;
    } else if (act.kind == Action::Kind::kSendVdevDelete) {
      state = P2bVdevState::kDeletingVdev;
      deleteSentAtMs = nowMs;
      ++vdevDeletes;
    }
  }

  void onCommandFailed(const Action &act, uint64_t nowMs)
  {
    ++cmdFailures;
    switch (act.kind) {
    case Action::Kind::kSendVdevCreate:
      state = P2bVdevState::kDisabled;
      return;
    case Action::Kind::kSendRocStart:
      clearRocState();
      state = P2bVdevState::kReadyIdle;
      nextRocAtMs = nowMs + (lastStaAssoc ? kRocGapAssocMs : kRocGapIdleMs);
      return;
    case Action::Kind::kSendRocStop:
      clearRocState();
      state = teardownWanted ? P2bVdevState::kDeletePending : P2bVdevState::kReadyIdle;
      nextRocAtMs = nowMs + kRocGapIdleMs;
      return;
    case Action::Kind::kSendPsfTx:
      ++txFailed;
      psfSentThisRoc = true;
      return;
    case Action::Kind::kSendUserTx:
      ++txFailed;
      return;
    case Action::Kind::kSendVdevDelete:
      if (urgentTeardown) ++quiesceTimeouts;
      forceDisabled();
      return;
    case Action::Kind::kNone:
    default:
      return;
    }
  }

  bool onScanEvent(uint32_t scanId, uint32_t evType, uint32_t reason, uint64_t nowMs)
  {
    if (!isActive() || (scanId != kP2bRocScanIdBase && scanId != kP2bRocScanIdBase + 1u)) return false;
    if (!isRocActive() || scanId != currentScanId) {
      ++staleScanEvents;
      return true;
    }
    if ((evType & wmi::kScanEvForeignChannel) != 0u && state == P2bVdevState::kRocStarting) {
      state = P2bVdevState::kRocOnChannel;
      rocDeadlineMs = nowMs + dwellMs + kRocFwGraceMs;
      consecStartFails = 0u;
      ++rocOnChan;
    }
    if ((evType & (wmi::kScanEvCompleted | wmi::kScanEvDequeued |
                   wmi::kScanEvStartFailed | wmi::kScanEvPreempted)) != 0u) {
      if ((evType & wmi::kScanEvPreempted) != 0u || reason == wmi::kScanReasonPreempted) {
        ++rocFwPreempted;
        consecStartFails = 0u;
      } else if ((evType & wmi::kScanEvStartFailed) != 0u) {
        ++rocStartFailed;
        if (++consecStartFails >= 2u && rocFlagProfile < wmi::kRocProfileLegacy) {
          ++rocFlagProfile;
          ++rocProfileFallbacks;
          consecStartFails = 0u;
        }
      } else {
        ++rocCompleted;
        consecStartFails = 0u;
      }
      clearRocState();
      state = teardownWanted ? P2bVdevState::kDeletePending : P2bVdevState::kReadyIdle;
      if (!teardownWanted) nextRocAtMs = nowMs + (lastStaAssoc ? kRocGapAssocMs : kRocGapIdleMs);
    }
    return true;
  }

  bool onVdevDeleteResp(uint32_t vdevId)
  {
    if (!isActive() || vdevId != kP2bVdevId) return false;
    ++vdevDeleteResp;
    if (state == P2bVdevState::kDeletingVdev || state == P2bVdevState::kDeletePending) forceDisabled();
    return true;
  }

  bool onMgmtTxComplete(uint32_t descId, uint32_t status, bool *isUserTxOut = nullptr,
                        uint32_t *userSeqOut = nullptr, int32_t ackRssi = 0)
  {
    if (isUserTxOut) *isUserTxOut = false;
    if (userSeqOut) *userSeqOut = 0u;
    if (!isActive() || (descId & kP2bTxDescMask) != kP2bTxDescBase) return false;
    lastTxStatus = status;
    lastTxAckRssi = ackRssi;
    if (status == 0u) {
      ++txAcked;
      ++txCompOk;
    } else {
      ++txFailed;
      if (status == 1u) ++txCompNoAck;
      else ++txCompOther;
    }
    if (descId == activeUserTxDescId) {
      if (isUserTxOut) *isUserTxOut = true;
      if (userSeqOut) *userSeqOut = activeUserTxSeq;
      activeUserTxDescId = 0u;
      activeUserTxSeq = 0u;
    }
    if (descId == lastTxDescId) txInFlight = false;
    return true;
  }

  bool onMgmtRx(const uint8_t *frame, uint32_t len, uint32_t channel, uint32_t rxStatus = 0u,
                uint32_t freqMhz = 0u, uint8_t *fwdKindOut = nullptr)
  {
    if (fwdKindOut) *fwdKindOut = 0u;
    if (!isActive()) return false;
    const bool inRoc = isRocActive();
    if ((rxStatus & 0x1u) != 0u) {
      if (inRoc) ++rxVdev1Bad;
      return false;
    }
    if (!frame || len < kDot11HeaderBytes) return false;

    const uint32_t effFreq = freqMhz ? freqMhz : activeFreqMhz;
    const uint32_t ch = channel ? channel : freqToSocialChannel(effFreq);
    if (inRoc) {
      ++rocMgmtAll;
      if (ch == 6u) ++rocMgmtCh[0];
      else if (ch == 44u) ++rocMgmtCh[1];
      else if (ch == 149u) ++rocMgmtCh[2];
      else ++rocMgmtCh[3];
    }

    const uint8_t fc0 = frame[0];
    const uint8_t fcTypeSub = fc0 & 0xfcu;
    if ((fc0 & 0x0cu) == 0x08u) {
      if (inRoc) ++rocMgmtOther;
      if (!isAwdlDataFrame(frame, len)) return false;
      if (macReady && detail::equalBytes(frame + 10u, p2pMac, 6u)) {
        ++rxSelfEcho;
        return true;
      }
      ++rxVdev1Total;
      ++rxVdev1Data;
      if (ch == 6u) ++ch6Count;
      else if (ch == 44u) ++ch44Count;
      else if (ch == 149u) ++ch149Count;
      else ++chOtherCount;
      lastSubtype = fc0;
      lastTlvCount = 0u;
      detail::copyBytes(lastSa, frame + 10u, 6u);
      if (fwdKindOut) *fwdKindOut = ctl::kFrameData;
      return true;
    }

    if (fcTypeSub == 0x80u) {
      if (inRoc) ++rocMgmtBeacon;
      return false;
    }
    if (fcTypeSub == 0x40u || fcTypeSub == 0x50u) {
      if (inRoc) ++rocMgmtProbe;
      return false;
    }
    const bool isAction = (fcTypeSub == kDot11FcTypeMgmtAction) || (fcTypeSub == 0xe0u);
    if (!isAction) {
      if (inRoc) ++rocMgmtOther;
      return false;
    }
    if (inRoc) {
      ++rocMgmtAction;
      lastActFreq = effFreq;
      lastActBytes = len;
      if (len > kDot11HeaderBytes) {
        lastActCat = frame[24];
        if (frame[24] == kDot11CategoryVendorSpecific && len >= 28u) {
          ++rocMgmtVendorAction;
          lastActOui[0] = frame[25];
          lastActOui[1] = frame[26];
          lastActOui[2] = frame[27];
        } else {
          lastActOui[0] = lastActOui[1] = lastActOui[2] = 0u;
        }
      } else {
        lastActCat = 0u;
        lastActOui[0] = lastActOui[1] = lastActOui[2] = 0u;
      }
    }

    if (fcTypeSub != kDot11FcTypeMgmtAction) return false;

    RxAwdlSummary sum;
    const RxAwdlClass cls = classifyMgmtRxAwdlFrame(frame, len, sum);
    if (cls == RxAwdlClass::kOther || cls == RxAwdlClass::kMalformed) {
      if (inRoc && cls == RxAwdlClass::kMalformed &&
          len >= kDot11HeaderBytes + kVendorActionPrefixBytes + 1u &&
          frame[24] == kDot11CategoryVendorSpecific &&
          detail::equalBytes(frame + 25u, kAppleOui, 3u) && frame[28] == kAwdlHdrType) {
        ++rxVdev1Mal;
      }
      if (fwdKindOut && forwardAllVendorAct && len > kDot11HeaderBytes &&
          frame[24] == kDot11CategoryVendorSpecific) {
        *fwdKindOut = ctl::kFrameVendorAction;
      }
      return false;
    }

    if (macReady && detail::equalBytes(sum.sa, p2pMac, 6u)) {
      ++rxSelfEcho;
      return true;
    }
    ++rxVdev1Total;
    if (cls == RxAwdlClass::kAwdlPsf) ++rxVdev1Psf;
    else ++rxVdev1Mif;
    if (ch == 6u) ++ch6Count;
    else if (ch == 44u) ++ch44Count;
    else if (ch == 149u) ++ch149Count;
    else ++chOtherCount;
    lastSubtype = sum.subtype;
    lastTlvCount = sum.tlvCount;
    detail::copyBytes(lastSa, sum.sa, 6u);
    if (fwdKindOut) *fwdKindOut = (cls == RxAwdlClass::kAwdlPsf) ? ctl::kFramePsf : ctl::kFrameMif;
    return true;
  }
};

// ---------------------------------------------------------------------------
// Phase 3A Clean-Room Userland Wire Codecs:
//   1. AWDL 802.11 LLC/SNAP Data Frame Encap/Decap & RFC 4291 EUI-64 fe80::
//   2. Clean-Room MIF Frame Builder (Election + ChannelSeq + ARPA)
//   3. mDNS (_airdrop._tcp.local) Query / Announce / Response Parser
//   4. OpenDrop Binary Plist (bplist00) + XML Plist + POSIX 070707 CPIO
//   5. Local BLE Continuity 0x05 Wake Datagram
// ---------------------------------------------------------------------------

inline void macToEui64LinkLocal(const uint8_t mac[6], uint8_t outIpv6[16])
{
  detail::zeroBytes(outIpv6, 16u);
  outIpv6[0] = 0xfeu;
  outIpv6[1] = 0x80u;
  outIpv6[8] = uint8_t(mac[0] ^ 0x02u);
  outIpv6[9] = mac[1];
  outIpv6[10] = mac[2];
  outIpv6[11] = 0xffu;
  outIpv6[12] = 0xfeu;
  outIpv6[13] = mac[3];
  outIpv6[14] = mac[4];
  outIpv6[15] = mac[5];
}

inline bool eui64LinkLocalToMac(const uint8_t ipv6[16], uint8_t outMac[6])
{
  if (!ipv6 || !outMac) return false;
  if (ipv6[0] != 0xfeu || ipv6[1] != 0x80u) return false;
  for (uint32_t i = 2u; i < 8u; ++i) {
    if (ipv6[i] != 0u) return false;
  }
  if (ipv6[11] != 0xffu || ipv6[12] != 0xfeu) return false;
  outMac[0] = uint8_t(ipv6[8] ^ 0x02u);
  outMac[1] = ipv6[9];
  outMac[2] = ipv6[10];
  outMac[3] = ipv6[13];
  outMac[4] = ipv6[14];
  outMac[5] = ipv6[15];
  return true;
}

inline uint32_t encodeAwdlDataFrame(uint8_t *out, uint32_t cap, const uint8_t da[6],
                                    const uint8_t sa[6], uint16_t dot11Seq,
                                    uint16_t awdlDataSeq, uint16_t etherType,
                                    const uint8_t *payload, uint32_t payloadLen)
{
  if (!out || !da || !sa || !payload || payloadLen == 0u) return 0u;
  if (isZeroMac(sa) || (sa[0] & 0x01u) != 0u) return 0u;
  constexpr uint32_t kHdrTotal = kDot11HeaderBytes + 8u + kAwdlDataHdrBytes;  // 40 B
  if (payloadLen > ctl::kFrameMax - kHdrTotal || cap < kHdrTotal + payloadLen) return 0u;

  detail::zeroBytes(out, kDot11HeaderBytes);
  out[0] = 0x08u;  // IEEE 802.11 Data, non-QoS, IBSS/P2P (ToDS=0, FromDS=0)
  out[1] = 0x00u;
  detail::copyBytes(out + 4u, da, 6u);
  detail::copyBytes(out + 10u, sa, 6u);
  detail::copyBytes(out + 16u, kAwdlBssid, 6u);
  detail::putLe16(out + 22u, uint16_t((dot11Seq & 0x0fffu) << 4u));

  detail::copyBytes(out + kDot11HeaderBytes, kAwdlLlcSnap, 8u);
  uint8_t *dh = out + kDot11HeaderBytes + 8u;
  dh[0] = 0x03u;
  dh[1] = 0x04u;
  detail::putLe16(dh + 2u, awdlDataSeq);
  detail::putLe16(dh + 4u, 0u);
  detail::putBe16(dh + 6u, etherType);

  detail::copyBytes(out + kHdrTotal, payload, payloadLen);
  return kHdrTotal + payloadLen;
}

inline bool decodeAwdlDataFrame(const uint8_t *frame, uint32_t len, uint8_t daOut[6],
                                uint8_t saOut[6], uint16_t &dataSeqOut, uint16_t &etherTypeOut,
                                uint32_t &payloadOffOut, uint32_t &payloadLenOut)
{
  if (!isAwdlDataFrame(frame, len)) return false;
  const uint32_t hdrBytes = ((frame[0] & 0xf0u) == 0x80u) ? 26u : 24u;
  const uint32_t totalHdr = hdrBytes + 8u + kAwdlDataHdrBytes;
  if (len <= totalHdr) return false;
  if (daOut) detail::copyBytes(daOut, frame + 4u, 6u);
  if (saOut) detail::copyBytes(saOut, frame + 10u, 6u);
  const uint8_t *dh = frame + hdrBytes + 8u;
  dataSeqOut = detail::getLe16(dh + 2u);
  etherTypeOut = detail::getBe16(dh + 6u);
  payloadOffOut = totalHdr;
  payloadLenOut = len - totalHdr;
  return true;
}

inline uint32_t buildCleanRoomMifFrame(uint8_t *buf, uint32_t cap, const uint8_t sa[6],
                                       uint16_t dot11Seq, uint8_t channel, uint16_t txCounter,
                                       uint16_t awSeq, uint32_t phyTxTimeUs,
                                       const ElectionParams &ep, const char *arpaHost = nullptr)
{
  if (!buf || !sa || (sa[0] & 0x01u) != 0u || isZeroMac(sa)) return 0u;
  AwdlActionHeader hdr;
  detail::copyBytes(hdr.sa, sa, 6u);
  hdr.seqNumber = dot11Seq;
  hdr.version = kAwdlVersion10;
  hdr.subtype = kAwdlSubtypeMif;
  hdr.phyTxTimeUs = phyTxTimeUs;
  hdr.targetTxTimeUs = phyTxTimeUs;
  const uint32_t hlen = encodeActionHeader(buf, cap, hdr);
  if (hlen == 0u) return 0u;

  TlvWriter w{buf, cap, hlen, false};
  SyncParams sp;
  sp.nextAwChannel = channel;
  sp.txCounter = txCounter;
  sp.masterChannel = channel;
  detail::copyBytes(sp.masterAddr, ep.masterAddr, 6u);
  sp.awSeqNumber = awSeq;
  (void)encodeSyncParams(w, sp);
  (void)encodeElectionParams(w, ep);
  (void)encodeElectionParamsV2(w, ep);
  (void)encodeChannelSeq(w, makeDefaultSocialChannelSeq());
  if (arpaHost && arpaHost[0] != '\0') {
    Arpa arpa;
    arpa.flags = 1u;
    const size_t n = detail::cStrLen(arpaHost);
    if (n > 0u && n < sizeof(arpa.host)) {
      arpa.hostLen = uint8_t(n);
      detail::copyBytes(reinterpret_cast<uint8_t *>(arpa.host),
                        reinterpret_cast<const uint8_t *>(arpaHost), n);
      arpa.host[n] = '\0';
      (void)encodeArpa(w, arpa);
    }
  }
  Version ver{10u, 2u, kDevClassMacOs};
  (void)encodeVersion(w, ver);
  return w.overflow ? 0u : w.offset;
}

// ---------------------------------------------------------------------------
// Clean-Room mDNS (_airdrop._tcp.local) Codec
// ---------------------------------------------------------------------------

constexpr uint16_t kMdnsPort = 5353u;
constexpr uint16_t kOpenDropDefaultPort = 8770u;
constexpr uint8_t kMdnsMcastMac[6] = {0x33u, 0x33u, 0x00u, 0x00u, 0x00u, 0xfbu};
constexpr uint8_t kMdnsMcastIpv6[16] = {
    0xffu, 0x02u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0x00u, 0xfbu};
constexpr char kAirDropServiceFqdn[] = "_airdrop._tcp.local";

struct AirDropMdnsRecord {
  bool hasPtr = false;
  bool hasSrv = false;
  bool hasTxt = false;
  bool hasAaaa = false;
  uint16_t port = 0;
  uint32_t ttlSec = 0;
  uint32_t parsedRecords = 0;
  char instanceName[128] = {};
  char targetHost[128] = {};
  char txtFlags[32] = {};
  uint8_t peerIpv6[16] = {};
};

inline bool encodeDnsName(uint8_t *buf, uint32_t cap, uint32_t &off, const char *fqdn)
{
  if (!buf || !fqdn || fqdn[0] == '\0') return false;
  const char *p = fqdn;
  while (*p != '\0') {
    while (*p == '.') ++p;
    if (*p == '\0') break;
    const char *dot = detail::cStrChr(p, '.');
    const uint32_t labLen = dot ? uint32_t(dot - p) : uint32_t(detail::cStrLen(p));
    if (labLen == 0u || labLen > 63u || off + 1u + labLen >= cap) return false;
    buf[off++] = uint8_t(labLen);
    for (uint32_t i = 0; i < labLen; ++i) buf[off++] = uint8_t(p[i]);
    if (!dot) break;
    p = dot + 1;
  }
  if (off >= cap) return false;
  buf[off++] = 0u;
  return true;
}

inline bool decodeDnsName(const uint8_t *pkt, uint32_t pktLen, uint32_t &ioOff,
                          char *out, uint32_t outCap)
{
  if (!pkt || !out || outCap == 0u || ioOff >= pktLen) return false;
  uint32_t pos = ioOff;
  uint32_t outPos = 0u;
  bool jumped = false;
  uint32_t nextOffAfterFirst = 0u;
  uint32_t jumps = 0u;
  while (pos < pktLen) {
    const uint8_t len = pkt[pos];
    if (len == 0u) {
      if (!jumped) ioOff = pos + 1u;
      else ioOff = nextOffAfterFirst;
      out[(outPos < outCap) ? outPos : (outCap - 1u)] = '\0';
      return true;
    }
    if ((len & 0xc0u) == 0xc0u) {
      if (pos + 1u >= pktLen || ++jumps > 16u) return false;
      const uint32_t ptr = (uint32_t(len & 0x3fu) << 8u) | uint32_t(pkt[pos + 1u]);
      if (ptr >= pktLen) return false;
      if (!jumped) nextOffAfterFirst = pos + 2u;
      jumped = true;
      pos = ptr;
      continue;
    }
    if (len > 63u || pos + 1u + uint32_t(len) > pktLen) return false;
    if (outPos != 0u) {
      if (outPos + 1u >= outCap) return false;
      out[outPos++] = '.';
    }
    if (outPos + uint32_t(len) >= outCap) return false;
    for (uint32_t i = 0; i < len; ++i) out[outPos++] = char(pkt[pos + 1u + i]);
    pos += 1u + uint32_t(len);
  }
  return false;
}

inline bool skipDnsName(const uint8_t *pkt, uint32_t pktLen, uint32_t &ioOff)
{
  char scratch[256] = {};
  return decodeDnsName(pkt, pktLen, ioOff, scratch, sizeof(scratch));
}

inline uint32_t buildAirDropMdnsQuery(uint8_t *out, uint32_t cap)
{
  if (!out || cap < 64u) return 0u;
  detail::zeroBytes(out, 12u);
  detail::putBe16(out + 4u, 1u);  // QDCOUNT = 1
  uint32_t off = 12u;
  if (!encodeDnsName(out, cap, off, kAirDropServiceFqdn)) return 0u;
  if (off + 4u > cap) return 0u;
  detail::putBe16(out + off, 12u);       // TYPE PTR
  detail::putBe16(out + off + 2u, 1u);   // CLASS IN (QU=0)
  return off + 4u;
}

inline bool appendDnsRrHeader(uint8_t *out, uint32_t cap, uint32_t &off, const char *name,
                              uint16_t type, uint16_t cls, uint32_t ttl, uint16_t rdlen)
{
  if (!encodeDnsName(out, cap, off, name)) return false;
  if (off + 10u + uint32_t(rdlen) > cap) return false;
  detail::putBe16(out + off, type);
  detail::putBe16(out + off + 2u, cls);
  detail::putBe32(out + off + 4u, ttl);
  detail::putBe16(out + off + 8u, rdlen);
  off += 10u;
  return true;
}

inline uint32_t buildAirDropMdnsAnnounce(uint8_t *out, uint32_t cap, const char *instanceLabel,
                                         const char *hostLocal, uint16_t port, uint32_t flags,
                                         const uint8_t ipv6[16], uint32_t ttlSec = 120u)
{
  if (!out || !instanceLabel || !instanceLabel[0] || !hostLocal || !hostLocal[0] || !ipv6) return 0u;
  if (cap < 256u) return 0u;
  char fullInstance[192] = {};
  const size_t ilen = detail::cStrLen(instanceLabel);
  const size_t slen = detail::cStrLen(kAirDropServiceFqdn);
  if (ilen + 1u + slen >= sizeof(fullInstance)) return 0u;
  detail::copyBytes(reinterpret_cast<uint8_t *>(fullInstance),
                    reinterpret_cast<const uint8_t *>(instanceLabel), ilen);
  fullInstance[ilen] = '.';
  detail::copyBytes(reinterpret_cast<uint8_t *>(fullInstance + ilen + 1u),
                    reinterpret_cast<const uint8_t *>(kAirDropServiceFqdn), slen + 1u);

  detail::zeroBytes(out, 12u);
  detail::putBe16(out + 2u, 0x8400u);  // Response + AA
  detail::putBe16(out + 6u, 4u);       // ANCOUNT = 4 (PTR, SRV, TXT, AAAA)
  detail::putBe16(out + 10u, 1u);      // r11.4: ARCOUNT = 1 (host NSEC: AAAA only, answers `A? piano.local`)
  uint32_t off = 12u;

  // 1. PTR
  uint8_t tmpName[192] = {};
  uint32_t tmpNameLen = 0u;
  if (!encodeDnsName(tmpName, sizeof(tmpName), tmpNameLen, fullInstance)) return 0u;
  if (!appendDnsRrHeader(out, cap, off, kAirDropServiceFqdn, 12u, 1u, ttlSec, uint16_t(tmpNameLen))) return 0u;
  detail::copyBytes(out + off, tmpName, tmpNameLen);
  off += tmpNameLen;

  // 2. SRV
  uint8_t tmpTarget[192] = {};
  uint32_t tmpTargetLen = 0u;
  if (!encodeDnsName(tmpTarget, sizeof(tmpTarget), tmpTargetLen, hostLocal)) return 0u;
  if (!appendDnsRrHeader(out, cap, off, fullInstance, 33u, 0x8001u, ttlSec, uint16_t(6u + tmpTargetLen))) return 0u;
  detail::putBe16(out + off, 0u);
  detail::putBe16(out + off + 2u, 0u);
  detail::putBe16(out + off + 4u, port);
  off += 6u;
  detail::copyBytes(out + off, tmpTarget, tmpTargetLen);
  off += tmpTargetLen;

  // 3. TXT ("flags=<dec>")
  char txtKV[32] = {'f', 'l', 'a', 'g', 's', '='};
  char rev[16] = {};
  uint32_t rlen = 0u;
  uint32_t fv = flags;
  do {
    rev[rlen++] = char('0' + (fv % 10u));
    fv /= 10u;
  } while (fv != 0u && rlen < sizeof(rev));
  uint32_t kvLen = 6u;
  for (uint32_t i = 0; i < rlen; ++i) txtKV[kvLen++] = rev[rlen - 1u - i];
  if (!appendDnsRrHeader(out, cap, off, fullInstance, 16u, 0x8001u, ttlSec, uint16_t(1u + kvLen))) return 0u;
  out[off++] = uint8_t(kvLen);
  detail::copyBytes(out + off, reinterpret_cast<const uint8_t *>(txtKV), kvLen);
  off += kvLen;

  // 4. AAAA
  if (!appendDnsRrHeader(out, cap, off, hostLocal, 28u, 0x8001u, ttlSec, 16u)) return 0u;
  detail::copyBytes(out + off, ipv6, 16u);
  off += 16u;

  // 5. r11.4 NSEC (additional): <host> has only AAAA -> peers' `A (QM)? <host>` gets a negative
  // answer immediately instead of timing out (RFC 6762 6.1).
  uint8_t tmpHost[192] = {};
  uint32_t tmpHostLen = 0u;
  if (!encodeDnsName(tmpHost, sizeof(tmpHost), tmpHostLen, hostLocal)) return 0u;
  if (!appendDnsRrHeader(out, cap, off, hostLocal, 47u, 0x8001u, ttlSec, uint16_t(tmpHostLen + 6u))) return 0u;
  detail::copyBytes(out + off, tmpHost, tmpHostLen);
  off += tmpHostLen;
  out[off++] = 0u;     // window 0
  out[off++] = 4u;     // bitmap length
  out[off++] = 0u;
  out[off++] = 0u;
  out[off++] = 0u;
  out[off++] = 0x08u;  // type 28 (AAAA)
  return off;
}

// r11.4: question classification for our responder (case-insensitive, RFC 6762 16).
struct MdnsQueryInfo {
  bool isQuery = false;
  bool wantsService = false;   // PTR/ANY _airdrop._tcp.local
  bool wantsHost = false;      // A/AAAA/ANY <hostLocal>
  bool wantsInstance = false;  // SRV/TXT/ANY <x>._airdrop._tcp.local
  bool unicastResponse = false;
  uint16_t questions = 0;
};

inline char dnsLowerAscii(char c) { return (c >= 'A' && c <= 'Z') ? char(c - 'A' + 'a') : c; }

inline bool dnsNameEqualsCi(const char *a, const char *b)
{
  if (!a || !b) return false;
  size_t i = 0;
  for (; a[i] && b[i]; ++i) {
    if (dnsLowerAscii(a[i]) != dnsLowerAscii(b[i])) return false;
  }
  return a[i] == b[i];
}

inline bool dnsNameEndsWithCi(const char *name, const char *suffix)
{
  const size_t ln = detail::cStrLen(name), ls = detail::cStrLen(suffix);
  return ln > ls && dnsNameEqualsCi(name + (ln - ls), suffix);
}

inline bool classifyMdnsQuery(const uint8_t *pkt, uint32_t len, const char *hostLocal, MdnsQueryInfo &out)
{
  out = MdnsQueryInfo{};
  if (!pkt || len < 12u) return false;
  if (detail::getBe16(pkt + 2u) & 0x8000u) return false;  // response
  const uint16_t qd = detail::getBe16(pkt + 4u);
  uint32_t off = 12u;
  for (uint16_t q = 0; q < qd && q < 32u; ++q) {
    char qname[192] = {};
    if (!decodeDnsName(pkt, len, off, qname, sizeof(qname))) return false;
    if (off + 4u > len) return false;
    const uint16_t qtype = detail::getBe16(pkt + off);
    const uint16_t qclass = detail::getBe16(pkt + off + 2u);
    off += 4u;
    ++out.questions;
    if (qclass & 0x8000u) out.unicastResponse = true;
    const bool any = (qtype == 255u);
    if (dnsNameEqualsCi(qname, kAirDropServiceFqdn) && (qtype == 12u || any)) out.wantsService = true;
    if (hostLocal && dnsNameEqualsCi(qname, hostLocal) && (qtype == 1u || qtype == 28u || any)) out.wantsHost = true;
    if (dnsNameEndsWithCi(qname, "._airdrop._tcp.local") && (qtype == 33u || qtype == 16u || any))
      out.wantsInstance = true;
  }
  out.isQuery = out.questions > 0u;
  return out.isQuery;
}

inline bool parseAirDropMdnsPacket(const uint8_t *pkt, uint32_t len, AirDropMdnsRecord &out, bool &isQueryOut)
{
  out = AirDropMdnsRecord{};
  isQueryOut = false;
  if (!pkt || len < 12u) return false;
  const uint16_t dnsFlags = detail::getBe16(pkt + 2u);
  const uint16_t qd = detail::getBe16(pkt + 4u);
  const uint16_t an = detail::getBe16(pkt + 6u);
  const uint16_t ns = detail::getBe16(pkt + 8u);
  const uint16_t ar = detail::getBe16(pkt + 10u);
  uint32_t off = 12u;

  for (uint16_t q = 0; q < qd; ++q) {
    char qname[192] = {};
    if (!decodeDnsName(pkt, len, off, qname, sizeof(qname))) return false;
    if (off + 4u > len) return false;
    const uint16_t qtype = detail::getBe16(pkt + off);
    off += 4u;
    if ((dnsFlags & 0x8000u) == 0u && detail::cStrLen(qname) == detail::cStrLen(kAirDropServiceFqdn) &&
        detail::cStrNCmp(qname, kAirDropServiceFqdn, detail::cStrLen(kAirDropServiceFqdn)) == 0 &&
        (qtype == 12u || qtype == 255u)) {
      isQueryOut = true;
    }
  }

  const uint32_t totalRr = uint32_t(an) + uint32_t(ns) + uint32_t(ar);
  for (uint32_t r = 0; r < totalRr && r < 64u; ++r) {
    char rrName[192] = {};
    if (!decodeDnsName(pkt, len, off, rrName, sizeof(rrName))) return false;
    if (off + 10u > len) return false;
    const uint16_t rtype = detail::getBe16(pkt + off);
    const uint32_t rttl = detail::getBe32(pkt + off + 4u);
    const uint16_t rdlen = detail::getBe16(pkt + off + 8u);
    off += 10u;
    if (off + uint32_t(rdlen) > len) return false;
    const uint32_t rdataStart = off;
    if (rtype == 12u) {  // PTR
      uint32_t noff = rdataStart;
      if (!decodeDnsName(pkt, len, noff, out.instanceName, sizeof(out.instanceName))) return false;
      out.hasPtr = true;
      out.ttlSec = rttl;
      ++out.parsedRecords;
    } else if (rtype == 33u && rdlen >= 7u) {  // SRV
      out.port = detail::getBe16(pkt + rdataStart + 4u);
      uint32_t noff = rdataStart + 6u;
      if (!decodeDnsName(pkt, len, noff, out.targetHost, sizeof(out.targetHost))) return false;
      out.hasSrv = true;
      out.ttlSec = rttl;
      ++out.parsedRecords;
    } else if (rtype == 16u && rdlen >= 1u) {  // TXT
      uint32_t p = rdataStart;
      const uint32_t end = rdataStart + uint32_t(rdlen);
      while (p < end) {
        const uint8_t slen = pkt[p++];
        if (p + slen > end) return false;
        if (slen > 6u && detail::cStrNCmp(reinterpret_cast<const char *>(pkt + p), "flags=", 6u) == 0) {
          const uint32_t flen = slen - 6u;
          const uint32_t keep = flen < sizeof(out.txtFlags) - 1u ? flen : uint32_t(sizeof(out.txtFlags) - 1u);
          detail::copyBytes(reinterpret_cast<uint8_t *>(out.txtFlags), pkt + p + 6u, keep);
          out.txtFlags[keep] = '\0';
        }
        p += slen;
      }
      out.hasTxt = true;
      ++out.parsedRecords;
    } else if (rtype == 28u && rdlen == 16u) {  // AAAA
      detail::copyBytes(out.peerIpv6, pkt + rdataStart, 16u);
      out.hasAaaa = true;
      ++out.parsedRecords;
    }
    off = rdataStart + uint32_t(rdlen);
  }
  return isQueryOut || out.parsedRecords > 0u;
}

// ---------------------------------------------------------------------------
// Clean-Room OpenDrop Binary Plist (bplist00), XML Plist & POSIX 070707 CPIO
// ---------------------------------------------------------------------------

struct BplistDictItem {
  enum Kind : uint8_t { kString = 0, kInt = 1, kBool = 2, kData = 3 };
  Kind kind = kString;
  const char *key = nullptr;
  const char *strVal = nullptr;
  uint64_t intVal = 0;
  bool boolVal = false;
  const uint8_t *dataVal = nullptr;
  uint32_t dataLen = 0;
};

struct PlistKvEntry {
  char key[64] = {};
  char strVal[192] = {};
  uint64_t intVal = 0;
  bool boolVal = false;
  uint8_t dataVal[128] = {};
  uint32_t dataLen = 0;
  uint8_t kind = 0;  // 0=string, 1=int, 2=bool, 3=data
};

struct PlistSimpleDict {
  static constexpr uint32_t kMaxEntries = 16u;
  uint32_t count = 0;
  PlistKvEntry entries[kMaxEntries] = {};

  const PlistKvEntry *find(const char *k) const
  {
    if (!k) return nullptr;
    const size_t kl = detail::cStrLen(k);
    for (uint32_t i = 0; i < count; ++i) {
      if (detail::cStrLen(entries[i].key) == kl && detail::cStrNCmp(entries[i].key, k, kl) == 0) {
        return &entries[i];
      }
    }
    return nullptr;
  }
};

namespace detail {

inline bool appendBplistLenHeader(uint8_t *out, uint32_t cap, uint32_t &off, uint8_t markerHigh, uint32_t len)
{
  if (len < 15u) {
    if (off >= cap) return false;
    out[off++] = uint8_t(markerHigh | len);
    return true;
  }
  if (len <= 0xffu) {
    if (off + 3u > cap) return false;
    out[off++] = uint8_t(markerHigh | 0x0fu);
    out[off++] = 0x10u;
    out[off++] = uint8_t(len);
    return true;
  }
  if (len <= 0xffffu) {
    if (off + 4u > cap) return false;
    out[off++] = uint8_t(markerHigh | 0x0fu);
    out[off++] = 0x11u;
    putBe16(out + off, uint16_t(len));
    off += 2u;
    return true;
  }
  return false;
}

inline bool readBplistIntObject(const uint8_t *buf, uint32_t limit, uint32_t &off, uint64_t &valOut)
{
  if (off >= limit) return false;
  const uint8_t m = buf[off++];
  if ((m & 0xf0u) != 0x10u) return false;
  const uint32_t nbytes = 1u << (m & 0x0fu);
  if (nbytes > 8u || off + nbytes > limit) return false;
  uint64_t v = 0;
  for (uint32_t i = 0; i < nbytes; ++i) v = (v << 8u) | uint64_t(buf[off++]);
  valOut = v;
  return true;
}

inline bool readBplistCount(const uint8_t *buf, uint32_t limit, uint32_t &off, uint8_t lowNib, uint32_t &countOut)
{
  if (lowNib < 0x0fu) {
    countOut = lowNib;
    return true;
  }
  uint64_t v = 0;
  if (!readBplistIntObject(buf, limit, off, v) || v > 0xffffu) return false;
  countOut = uint32_t(v);
  return true;
}

}  // namespace detail

inline uint32_t encodeBplistDict(const BplistDictItem *items, uint32_t count, uint8_t *out, uint32_t cap)
{
  if (!out || (count > 0u && !items) || count > 64u || cap < 64u) return 0u;
  const uint32_t numObjs = 1u + 2u * count;
  uint32_t offsets[129] = {};
  static constexpr uint8_t kMagic[8] = {'b', 'p', 'l', 'i', 's', 't', '0', '0'};
  detail::copyBytes(out, kMagic, 8u);
  uint32_t off = 8u;

  offsets[0] = off;
  if (!detail::appendBplistLenHeader(out, cap, off, 0xd0u, count)) return 0u;
  if (off + 2u * count > cap) return 0u;
  for (uint32_t i = 0; i < count; ++i) out[off++] = uint8_t(1u + i);
  for (uint32_t i = 0; i < count; ++i) out[off++] = uint8_t(1u + count + i);

  for (uint32_t i = 0; i < count; ++i) {
    if (!items[i].key) return 0u;
    const uint32_t klen = uint32_t(detail::cStrLen(items[i].key));
    offsets[1u + i] = off;
    if (!detail::appendBplistLenHeader(out, cap, off, 0x50u, klen)) return 0u;
    if (off + klen > cap) return 0u;
    detail::copyBytes(out + off, reinterpret_cast<const uint8_t *>(items[i].key), klen);
    off += klen;
  }

  for (uint32_t i = 0; i < count; ++i) {
    offsets[1u + count + i] = off;
    const BplistDictItem &it = items[i];
    if (it.kind == BplistDictItem::kString) {
      const char *s = it.strVal ? it.strVal : "";
      const uint32_t slen = uint32_t(detail::cStrLen(s));
      if (!detail::appendBplistLenHeader(out, cap, off, 0x50u, slen)) return 0u;
      if (off + slen > cap) return 0u;
      detail::copyBytes(out + off, reinterpret_cast<const uint8_t *>(s), slen);
      off += slen;
    } else if (it.kind == BplistDictItem::kInt) {
      if (off + 9u > cap) return 0u;
      out[off++] = 0x13u;
      detail::putBe64(out + off, it.intVal);
      off += 8u;
    } else if (it.kind == BplistDictItem::kBool) {
      if (off >= cap) return 0u;
      out[off++] = it.boolVal ? 0x09u : 0x08u;
    } else {
      if (it.dataLen > 0u && !it.dataVal) return 0u;
      if (!detail::appendBplistLenHeader(out, cap, off, 0x40u, it.dataLen)) return 0u;
      if (off + it.dataLen > cap) return 0u;
      if (it.dataLen > 0u) detail::copyBytes(out + off, it.dataVal, it.dataLen);
      off += it.dataLen;
    }
  }

  const uint32_t offsetTableOff = off;
  const uint8_t offSize = (offsetTableOff <= 0xffffu) ? 2u : 4u;
  if (off + numObjs * uint32_t(offSize) + 32u > cap) return 0u;
  for (uint32_t i = 0; i < numObjs; ++i) {
    if (offSize == 2u) detail::putBe16(out + off, uint16_t(offsets[i]));
    else detail::putBe32(out + off, offsets[i]);
    off += offSize;
  }

  detail::zeroBytes(out + off, 32u);
  out[off + 6u] = offSize;
  out[off + 7u] = 1u;
  detail::putBe64(out + off + 8u, numObjs);
  detail::putBe64(out + off + 16u, 0u);
  detail::putBe64(out + off + 24u, offsetTableOff);
  return off + 32u;
}

inline bool parseBplistDict(const uint8_t *buf, uint32_t len, PlistSimpleDict &out)
{
  out = PlistSimpleDict{};
  if (!buf || len < 40u) return false;
  static constexpr uint8_t kMagic[8] = {'b', 'p', 'l', 'i', 's', 't', '0', '0'};
  if (!detail::equalBytes(buf, kMagic, 8u)) return false;

  const uint8_t *tr = buf + len - 32u;
  const uint8_t offSize = tr[6];
  const uint8_t refSize = tr[7];
  const uint64_t numObjs64 = detail::getBe64(tr + 8u);
  const uint64_t topObj64 = detail::getBe64(tr + 16u);
  const uint64_t offTbl64 = detail::getBe64(tr + 24u);
  if ((offSize != 1u && offSize != 2u && offSize != 4u) || (refSize != 1u && refSize != 2u)) return false;
  if (numObjs64 == 0u || numObjs64 > 256u || topObj64 >= numObjs64) return false;
  if (offTbl64 < 8u || offTbl64 >= len - 32u) return false;
  if (numObjs64 * uint64_t(offSize) > uint64_t(len - 32u) - offTbl64) return false;
  const uint32_t offTbl = uint32_t(offTbl64);

  auto objOffset = [&](uint32_t idx, uint32_t &res) -> bool {
    if (idx >= numObjs64) return false;
    const uint8_t *p = buf + offTbl + idx * offSize;
    uint32_t v = 0u;
    for (uint8_t i = 0; i < offSize; ++i) v = (v << 8u) | uint32_t(p[i]);
    if (v < 8u || v >= offTbl) return false;
    res = v;
    return true;
  };
  auto readRef = [&](uint32_t &p, uint32_t &refOut) -> bool {
    if (p + refSize > offTbl) return false;
    uint32_t v = 0u;
    for (uint8_t i = 0; i < refSize; ++i) v = (v << 8u) | uint32_t(buf[p++]);
    if (v >= numObjs64) return false;
    refOut = v;
    return true;
  };

  uint32_t topOff = 0u;
  if (!objOffset(uint32_t(topObj64), topOff)) return false;
  if ((buf[topOff] & 0xf0u) != 0xd0u) return false;
  uint32_t dictPos = topOff + 1u;
  uint32_t pairCount = 0u;
  if (!detail::readBplistCount(buf, offTbl, dictPos, uint8_t(buf[topOff] & 0x0fu), pairCount)) return false;
  if (pairCount > PlistSimpleDict::kMaxEntries) return false;

  uint32_t keyRefs[PlistSimpleDict::kMaxEntries] = {};
  uint32_t valRefs[PlistSimpleDict::kMaxEntries] = {};
  for (uint32_t i = 0; i < pairCount; ++i) {
    if (!readRef(dictPos, keyRefs[i])) return false;
  }
  for (uint32_t i = 0; i < pairCount; ++i) {
    if (!readRef(dictPos, valRefs[i])) return false;
  }

  for (uint32_t i = 0; i < pairCount; ++i) {
    uint32_t koff = 0u, voff = 0u;
    if (!objOffset(keyRefs[i], koff) || !objOffset(valRefs[i], voff)) return false;
    const uint8_t km = buf[koff];
    if ((km & 0xf0u) != 0x50u) return false;
    uint32_t kpos = koff + 1u, klen = 0u;
    if (!detail::readBplistCount(buf, offTbl, kpos, uint8_t(km & 0x0fu), klen) || kpos + klen > offTbl) return false;
    PlistKvEntry &ent = out.entries[out.count];
    const uint32_t kkeep = klen < sizeof(ent.key) - 1u ? klen : uint32_t(sizeof(ent.key) - 1u);
    detail::copyBytes(reinterpret_cast<uint8_t *>(ent.key), buf + kpos, kkeep);
    ent.key[kkeep] = '\0';

    const uint8_t vm = buf[voff];
    const uint8_t vt = vm & 0xf0u;
    if (vt == 0x50u) {
      uint32_t vpos = voff + 1u, vlen = 0u;
      if (!detail::readBplistCount(buf, offTbl, vpos, uint8_t(vm & 0x0fu), vlen) || vpos + vlen > offTbl) return false;
      ent.kind = 0u;
      const uint32_t vkeep = vlen < sizeof(ent.strVal) - 1u ? vlen : uint32_t(sizeof(ent.strVal) - 1u);
      detail::copyBytes(reinterpret_cast<uint8_t *>(ent.strVal), buf + vpos, vkeep);
      ent.strVal[vkeep] = '\0';
    } else if (vt == 0x10u) {
      uint32_t vpos = voff;
      uint64_t iv = 0u;
      if (!detail::readBplistIntObject(buf, offTbl, vpos, iv)) return false;
      ent.kind = 1u;
      ent.intVal = iv;
    } else if (vm == 0x08u || vm == 0x09u) {
      ent.kind = 2u;
      ent.boolVal = (vm == 0x09u);
    } else if (vt == 0x40u) {
      uint32_t vpos = voff + 1u, vlen = 0u;
      if (!detail::readBplistCount(buf, offTbl, vpos, uint8_t(vm & 0x0fu), vlen) || vpos + vlen > offTbl) return false;
      ent.kind = 3u;
      ent.dataLen = vlen < sizeof(ent.dataVal) ? vlen : uint32_t(sizeof(ent.dataVal));
      if (ent.dataLen > 0u) detail::copyBytes(ent.dataVal, buf + vpos, ent.dataLen);
    } else {
      ent.kind = 0u;
    }
    ++out.count;
  }
  return true;
}

inline bool parseOpenDropPlist(const uint8_t *buf, uint32_t len, PlistSimpleDict &out)
{
  if (len >= 8u && buf && buf[0] == 'b' && buf[1] == 'p' && buf[2] == 'l') {
    return parseBplistDict(buf, len, out);
  }
  out = PlistSimpleDict{};
  if (!buf || len < 16u) return false;
  const char *s = reinterpret_cast<const char *>(buf);
  uint32_t pos = 0u;
  auto findTag = [&](const char *tag, uint32_t from) -> int32_t {
    const uint32_t tlen = uint32_t(detail::cStrLen(tag));
    if (tlen == 0u || len < tlen) return -1;
    for (uint32_t i = from; i + tlen <= len; ++i) {
      if (detail::cStrNCmp(s + i, tag, tlen) == 0) return int32_t(i);
    }
    return -1;
  };
  while (pos < len && out.count < PlistSimpleDict::kMaxEntries) {
    const int32_t ks = findTag("<key>", pos);
    if (ks < 0) break;
    const int32_t ke = findTag("</key>", uint32_t(ks) + 5u);
    if (ke < 0) return false;
    PlistKvEntry &ent = out.entries[out.count];
    const uint32_t klen = uint32_t(ke - (ks + 5));
    const uint32_t kkeep = klen < sizeof(ent.key) - 1u ? klen : uint32_t(sizeof(ent.key) - 1u);
    detail::copyBytes(reinterpret_cast<uint8_t *>(ent.key), buf + ks + 5u, kkeep);
    ent.key[kkeep] = '\0';
    pos = uint32_t(ke) + 6u;
    while (pos < len && (s[pos] == ' ' || s[pos] == '\t' || s[pos] == '\r' || s[pos] == '\n')) ++pos;
    if (pos + 7u <= len && detail::cStrNCmp(s + pos, "<true/>", 7u) == 0) {
      ent.kind = 2u;
      ent.boolVal = true;
      pos += 7u;
    } else if (pos + 8u <= len && detail::cStrNCmp(s + pos, "<false/>", 8u) == 0) {
      ent.kind = 2u;
      ent.boolVal = false;
      pos += 8u;
    } else if (pos + 9u <= len && detail::cStrNCmp(s + pos, "<integer>", 9u) == 0) {
      const int32_t ie = findTag("</integer>", pos + 9u);
      if (ie < 0) return false;
      uint64_t iv = 0u;
      for (uint32_t i = pos + 9u; i < uint32_t(ie); ++i) {
        if (s[i] >= '0' && s[i] <= '9') iv = iv * 10u + uint64_t(s[i] - '0');
      }
      ent.kind = 1u;
      ent.intVal = iv;
      pos = uint32_t(ie) + 10u;
    } else if (pos + 8u <= len && detail::cStrNCmp(s + pos, "<string>", 8u) == 0) {
      const int32_t se = findTag("</string>", pos + 8u);
      if (se < 0) return false;
      const uint32_t vlen = uint32_t(se - int32_t(pos + 8u));
      const uint32_t vkeep = vlen < sizeof(ent.strVal) - 1u ? vlen : uint32_t(sizeof(ent.strVal) - 1u);
      detail::copyBytes(reinterpret_cast<uint8_t *>(ent.strVal), buf + pos + 8u, vkeep);
      ent.strVal[vkeep] = '\0';
      ent.kind = 0u;
      pos = uint32_t(se) + 9u;
    } else {
      break;
    }
    ++out.count;
  }
  return out.count > 0u;
}

// POSIX portable ASCII cpio (odc, magic "070707")
constexpr uint32_t kCpioHdrBytes = 76u;
constexpr uint32_t kCpioModeReg = 0100644u;

struct CpioParsedEntry {
  char path[256] = {};
  uint32_t mode = 0;
  uint32_t dataOffset = 0;
  uint32_t dataSize = 0;
};

inline bool cpioValidateRelativePath(const char *path)
{
  if (!path || path[0] == '\0' || path[0] == '/') return false;
  const size_t n = detail::cStrLen(path);
  if (n >= 256u) return false;
  for (size_t i = 0; i < n; ++i) {
    const unsigned char c = static_cast<unsigned char>(path[i]);
    if (c == '\\' || c < 0x20u || c == 0x7fu) return false;
  }
  size_t segStart = 0u;
  for (size_t i = 0; i <= n; ++i) {
    if (i == n || path[i] == '/') {
      const size_t slen = i - segStart;
      if (slen == 0u) return false;
      if (slen == 2u && path[segStart] == '.' && path[segStart + 1u] == '.') return false;
      segStart = i + 1u;
    }
  }
  return true;
}

inline void cpioWriteOctal(uint8_t *dst, uint32_t width, uint64_t val)
{
  for (uint32_t i = width; i > 0u; --i) {
    dst[i - 1u] = uint8_t('0' + (val & 7u));
    val >>= 3u;
  }
}

inline bool cpioReadOctal(const uint8_t *src, uint32_t width, uint64_t &valOut)
{
  uint64_t v = 0u;
  for (uint32_t i = 0; i < width; ++i) {
    if (src[i] < '0' || src[i] > '7') return false;
    v = (v << 3u) | uint64_t(src[i] - '0');
  }
  valOut = v;
  return true;
}

inline bool cpioAppendEntry(uint8_t *out, uint32_t cap, uint32_t &off, uint32_t ino,
                            const char *relPath, uint32_t mode, const uint8_t *data,
                            uint32_t dataLen, bool allowTrailer = false)
{
  if (!out || !relPath) return false;
  if (!allowTrailer && !cpioValidateRelativePath(relPath)) return false;
  const uint32_t nameSize = uint32_t(detail::cStrLen(relPath)) + 1u;
  if (nameSize > 4096u || dataLen > 0x0fffffffu) return false;
  const uint32_t need = kCpioHdrBytes + nameSize + dataLen;
  if (off > cap || need > cap - off) return false;

  uint8_t *h = out + off;
  static constexpr uint8_t kMagic[6] = {'0', '7', '0', '7', '0', '7'};
  detail::copyBytes(h + 0u, kMagic, 6u);
  cpioWriteOctal(h + 6u, 6u, 0u);
  cpioWriteOctal(h + 12u, 6u, ino);
  cpioWriteOctal(h + 18u, 6u, mode);
  cpioWriteOctal(h + 24u, 6u, 0u);
  cpioWriteOctal(h + 30u, 6u, 0u);
  cpioWriteOctal(h + 36u, 6u, 1u);
  cpioWriteOctal(h + 42u, 6u, 0u);
  cpioWriteOctal(h + 48u, 11u, 0u);
  cpioWriteOctal(h + 59u, 6u, nameSize);
  cpioWriteOctal(h + 65u, 11u, dataLen);
  off += kCpioHdrBytes;
  detail::copyBytes(out + off, reinterpret_cast<const uint8_t *>(relPath), nameSize);
  off += nameSize;
  if (dataLen > 0u) {
    if (!data) return false;
    detail::copyBytes(out + off, data, dataLen);
    off += dataLen;
  }
  return true;
}

inline bool cpioAppendTrailer(uint8_t *out, uint32_t cap, uint32_t &off)
{
  return cpioAppendEntry(out, cap, off, 0u, "TRAILER!!!", 0u, nullptr, 0u, true);
}

inline bool cpioParseArchive(const uint8_t *buf, uint32_t len, CpioParsedEntry *entries,
                             uint32_t maxEntries, uint32_t &outCount)
{
  outCount = 0u;
  if (!buf || len < kCpioHdrBytes) return false;
  static constexpr uint8_t kMagic[6] = {'0', '7', '0', '7', '0', '7'};
  uint32_t off = 0u;
  bool sawTrailer = false;
  while (off + kCpioHdrBytes <= len) {
    const uint8_t *h = buf + off;
    if (!detail::equalBytes(h, kMagic, 6u)) return false;
    uint64_t mode = 0u, nameSize = 0u, fileSize = 0u;
    if (!cpioReadOctal(h + 18u, 6u, mode) || !cpioReadOctal(h + 59u, 6u, nameSize) ||
        !cpioReadOctal(h + 65u, 11u, fileSize)) {
      return false;
    }
    off += kCpioHdrBytes;
    if (nameSize == 0u || nameSize > 256u || nameSize > len - off) return false;
    const char *name = reinterpret_cast<const char *>(buf + off);
    if (name[nameSize - 1u] != '\0') return false;
    off += uint32_t(nameSize);
    if (fileSize > len - off) return false;
    if (detail::cStrLen(name) == 10u && detail::cStrNCmp(name, "TRAILER!!!", 10u) == 0) {
      sawTrailer = true;
      break;
    }
    if (!cpioValidateRelativePath(name)) return false;
    if ((mode & 0170000u) != 0100000u) return false;
    if (entries && outCount < maxEntries) {
      CpioParsedEntry &e = entries[outCount];
      detail::copyBytes(reinterpret_cast<uint8_t *>(e.path), reinterpret_cast<const uint8_t *>(name), nameSize);
      e.mode = uint32_t(mode);
      e.dataOffset = off;
      e.dataSize = uint32_t(fileSize);
    }
    ++outCount;
    off += uint32_t(fileSize);
  }
  return sawTrailer;
}

// Local BLE Continuity (0x004C) wake datagram between piano_ble_airdrop_wake & piano_awdl_bridge
constexpr uint8_t kBleWakeMagic[8] = {'P', 'A', 'W', 'D', 'L', 'W', 'K', '1'};
constexpr uint16_t kBleWakeDefaultUdpPort = 48770u;

struct BleWakePacket {
  uint8_t magic[8] = {'P', 'A', 'W', 'D', 'L', 'W', 'K', '1'};
  uint8_t preferredChannel = 0;  // 0=auto, 6, 44, or 149
  uint8_t continuityType = 0;    // 0x05=AirDrop, 0x0f=NearbyAction, 0x10=NearbyInfo
  uint16_t ttlMs = 0;
  int16_t rssiDbm = 0;
  uint16_t flags = 0;
} __attribute__((packed));

static_assert(sizeof(BleWakePacket) == 16u, "BleWakePacket size mismatch");

}  // namespace awdl
}  // namespace pianowifi
