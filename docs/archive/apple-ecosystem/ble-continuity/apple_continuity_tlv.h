// SPDX-License-Identifier: BSD-2-Clause-Patent
// Clean-room Apple Continuity BLE (0x004C) TLV parser/builder, LE Continuity sleep/wake HCI cache,
// and FeatureUnlock readiness gate for Mac17,11 (K114cAP) on piano (SM8750, WCN7860, macOS 27.3).
#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace piano::continuity {

// ------------------------------------------------------------------------------------------------
// 1. Apple Continuity BLE Manufacturer Specific Data (AD Type 0xFF, Company ID 0x004C) TLV Codec
// ------------------------------------------------------------------------------------------------

constexpr uint8_t kBleAdTypeFlags = 0x01;
constexpr uint8_t kBleAdTypeTxPower = 0x0A;
constexpr uint8_t kBleAdTypeManufacturerSpecific = 0xFF;
constexpr uint16_t kAppleCompanyId = 0x004C;
constexpr size_t kMaxLegacyAdvBytes = 31;
constexpr size_t kMaxExtAdvDataBytes = 251;   // single HCI 0x2037/0x2038 payload limit
constexpr size_t kMaxTlvsPerPacket = 16;

enum class ContinuityType : uint8_t {
  AirDrop = 0x05,
  HomeKit = 0x06,
  ProximityPairing = 0x07,
  AirPlayTarget = 0x09,
  AirPlaySource = 0x0A,
  MagicSwitch = 0x0B,
  Handoff = 0x0C,
  TetheringTarget = 0x0D,
  TetheringSource = 0x0E,
  NearbyAction = 0x0F,
  NearbyInfo = 0x10,
  FindMy = 0x12,
};

inline const char *continuityTypeName(uint8_t type)
{
  switch (static_cast<ContinuityType>(type)) {
  case ContinuityType::AirDrop: return "AirDrop";
  case ContinuityType::HomeKit: return "HomeKit";
  case ContinuityType::ProximityPairing: return "ProximityPairing";
  case ContinuityType::AirPlayTarget: return "AirPlayTarget";
  case ContinuityType::AirPlaySource: return "AirPlaySource";
  case ContinuityType::MagicSwitch: return "MagicSwitch";
  case ContinuityType::Handoff: return "Handoff";
  case ContinuityType::TetheringTarget: return "TetheringTarget";
  case ContinuityType::TetheringSource: return "TetheringSource";
  case ContinuityType::NearbyAction: return "NearbyAction";
  case ContinuityType::NearbyInfo: return "NearbyInfo";
  case ContinuityType::FindMy: return "FindMy";
  default: return "Unknown";
  }
}

inline size_t minPayloadLength(uint8_t type)
{
  switch (static_cast<ContinuityType>(type)) {
  case ContinuityType::AirDrop: return 18;
  case ContinuityType::HomeKit: return 7;
  case ContinuityType::ProximityPairing: return 14;
  case ContinuityType::AirPlayTarget: return 6;
  case ContinuityType::AirPlaySource: return 1;
  case ContinuityType::MagicSwitch: return 3;
  case ContinuityType::Handoff: return 14;
  case ContinuityType::TetheringTarget: return 4;
  case ContinuityType::TetheringSource: return 6;
  case ContinuityType::NearbyAction: return 2;
  case ContinuityType::NearbyInfo: return 2;
  case ContinuityType::FindMy: return 2;
  default: return 1;
  }
}

enum class ParseStatus : uint8_t {
  Ok = 0,
  Empty,
  TruncatedAd,
  InvalidAdType,
  WrongCompanyId,
  TruncatedTlv,
  ZeroLengthTlv,
  UndersizedPayload,
  TooManyTlvs,
};

inline const char *parseStatusName(ParseStatus st)
{
  switch (st) {
  case ParseStatus::Ok: return "Ok";
  case ParseStatus::Empty: return "Empty";
  case ParseStatus::TruncatedAd: return "TruncatedAd";
  case ParseStatus::InvalidAdType: return "InvalidAdType";
  case ParseStatus::WrongCompanyId: return "WrongCompanyId";
  case ParseStatus::TruncatedTlv: return "TruncatedTlv";
  case ParseStatus::ZeroLengthTlv: return "ZeroLengthTlv";
  case ParseStatus::UndersizedPayload: return "UndersizedPayload";
  case ParseStatus::TooManyTlvs: return "TooManyTlvs";
  default: return "Unknown";
  }
}

struct AirDropData {
  std::array<uint8_t, 8> zeros{};
  uint8_t version = 0;
  std::array<uint16_t, 4> shortHashes{};   // AppleID, Phone, Email1, Email2 (2-byte truncated SHA-256)
  uint8_t trailingZero = 0;
};

struct HomeKitData {
  uint8_t statusFlag = 0;
  std::array<uint8_t, 6> deviceId{};
  uint16_t category = 0;
  uint16_t globalStateNumber = 0;
  uint8_t configNumber = 0;
  uint8_t compatibleVersion = 0;
  bool hasFullMetadata = false;
};

struct ProximityPairingData {
  uint8_t subtype = 0;
  uint16_t deviceModel = 0;
  uint8_t status = 0;
  uint16_t batteryLevels = 0;
  uint8_t lidOpenCount = 0;
  uint8_t color = 0;
  uint8_t flags = 0;
};

struct AirPlayTargetData {
  uint8_t flags = 0;
  uint8_t configSeed = 0;
  std::array<uint8_t, 4> ipv4{};
};

struct AirPlaySourceData {
  uint8_t len = 0;
  std::array<uint8_t, 6> bytes{};
};

struct MagicSwitchData {
  uint16_t data = 0;
  uint8_t wristConfidence = 0;
};

struct HandoffData {
  uint8_t clipboardVersion = 0;
  uint16_t iv = 0;
  uint8_t authTagByte = 0;
  std::array<uint8_t, 10> encryptedPayload{};
};

struct TetheringTargetData {
  std::array<uint8_t, 4> vendorData{};
};

struct TetheringSourceData {
  uint8_t version = 0;
  uint8_t flags = 0;
  uint8_t battery = 0;
  uint8_t cellService = 0;
  uint8_t cellType = 0;
  uint8_t status = 0;
};

struct NearbyActionData {
  uint8_t actionFlags = 0;
  uint8_t actionType = 0;
  bool hasAuthTag = false;
  std::array<uint8_t, 3> authTag{};
  uint8_t extraLen = 0;
  std::array<uint8_t, 32> extra{};
};

struct NearbyInfoData {
  uint8_t actionCode = 0;
  uint8_t statusFlags = 0;
  uint8_t dataFlags = 0;
  bool hasAuthTag = false;
  std::array<uint8_t, 3> authTag{};
};

struct FindMyData {
  uint8_t status = 0;
  bool hasFullPublicKey = false;
  std::array<uint8_t, 22> publicKeyBytes{};   // bytes 6..27 of 28-byte P-224 key
  uint8_t publicKeyBits = 0;
  uint8_t hint = 0;
  uint8_t shortByte = 0;
};

struct ContinuityTlv {
  uint8_t type = 0;
  uint8_t length = 0;
  std::array<uint8_t, 255> value{};

  bool asAirDrop(AirDropData &out) const
  {
    if (type != static_cast<uint8_t>(ContinuityType::AirDrop) || length < 18) return false;
    std::memcpy(out.zeros.data(), value.data(), 8);
    out.version = value[8];
    for (size_t i = 0; i < 4; ++i) {
      out.shortHashes[i] = static_cast<uint16_t>(value[9 + i * 2] | (uint16_t(value[10 + i * 2]) << 8));
    }
    out.trailingZero = value[17];
    return true;
  }

  bool asHomeKit(HomeKitData &out) const
  {
    if (type != static_cast<uint8_t>(ContinuityType::HomeKit) || length < 7) return false;
    out.statusFlag = value[0];
    std::memcpy(out.deviceId.data(), value.data() + 1, 6);
    out.hasFullMetadata = (length >= 13);
    if (out.hasFullMetadata) {
      out.category = static_cast<uint16_t>(value[7] | (uint16_t(value[8]) << 8));
      out.globalStateNumber = static_cast<uint16_t>(value[9] | (uint16_t(value[10]) << 8));
      out.configNumber = value[11];
      out.compatibleVersion = value[12];
    }
    return true;
  }

  bool asProximityPairing(ProximityPairingData &out) const
  {
    if (type != static_cast<uint8_t>(ContinuityType::ProximityPairing) || length < 14) return false;
    out.subtype = value[0];
    out.deviceModel = static_cast<uint16_t>(value[1] | (uint16_t(value[2]) << 8));
    out.status = value[3];
    out.batteryLevels = static_cast<uint16_t>(value[4] | (uint16_t(value[5]) << 8));
    out.lidOpenCount = value[6];
    out.color = value[7];
    out.flags = value[8];
    return true;
  }

  bool asAirPlayTarget(AirPlayTargetData &out) const
  {
    if (type != static_cast<uint8_t>(ContinuityType::AirPlayTarget) || length < 6) return false;
    out.flags = value[0];
    out.configSeed = value[1];
    std::memcpy(out.ipv4.data(), value.data() + 2, 4);
    return true;
  }

  bool asAirPlaySource(AirPlaySourceData &out) const
  {
    if (type != static_cast<uint8_t>(ContinuityType::AirPlaySource) || length < 1) return false;
    out.len = std::min<uint8_t>(length, static_cast<uint8_t>(out.bytes.size()));
    std::memcpy(out.bytes.data(), value.data(), out.len);
    return true;
  }

  bool asMagicSwitch(MagicSwitchData &out) const
  {
    if (type != static_cast<uint8_t>(ContinuityType::MagicSwitch) || length < 3) return false;
    out.data = static_cast<uint16_t>(value[0] | (uint16_t(value[1]) << 8));
    out.wristConfidence = value[2];
    return true;
  }

  bool asHandoff(HandoffData &out) const
  {
    if (type != static_cast<uint8_t>(ContinuityType::Handoff) || length < 14) return false;
    out.clipboardVersion = value[0];
    out.iv = static_cast<uint16_t>(value[1] | (uint16_t(value[2]) << 8));
    out.authTagByte = value[3];
    std::memcpy(out.encryptedPayload.data(), value.data() + 4, 10);
    return true;
  }

  bool asTetheringTarget(TetheringTargetData &out) const
  {
    if (type != static_cast<uint8_t>(ContinuityType::TetheringTarget) || length < 4) return false;
    std::memcpy(out.vendorData.data(), value.data(), 4);
    return true;
  }

  bool asTetheringSource(TetheringSourceData &out) const
  {
    if (type != static_cast<uint8_t>(ContinuityType::TetheringSource) || length < 6) return false;
    out.version = value[0];
    out.flags = value[1];
    out.battery = value[2];
    out.cellService = value[3];
    out.cellType = value[4];
    out.status = value[5];
    return true;
  }

  bool asNearbyAction(NearbyActionData &out) const
  {
    if (type != static_cast<uint8_t>(ContinuityType::NearbyAction) || length < 2) return false;
    out.actionFlags = value[0];
    out.actionType = value[1];
    out.hasAuthTag = (length >= 5);
    out.extraLen = 0;
    if (out.hasAuthTag) {
      std::memcpy(out.authTag.data(), value.data() + 2, 3);
      if (length > 5) {
        out.extraLen = static_cast<uint8_t>(std::min<size_t>(length - 5, out.extra.size()));
        std::memcpy(out.extra.data(), value.data() + 5, out.extraLen);
      }
    }
    return true;
  }

  bool asNearbyInfo(NearbyInfoData &out) const
  {
    if (type != static_cast<uint8_t>(ContinuityType::NearbyInfo) || length < 2) return false;
    out.actionCode = static_cast<uint8_t>((value[0] >> 4) & 0x0Fu);
    out.statusFlags = static_cast<uint8_t>(value[0] & 0x0Fu);
    out.dataFlags = value[1];
    out.hasAuthTag = (length >= 5);
    if (out.hasAuthTag) {
      std::memcpy(out.authTag.data(), value.data() + 2, 3);
    }
    return true;
  }

  bool asFindMy(FindMyData &out) const
  {
    if (type != static_cast<uint8_t>(ContinuityType::FindMy) || length < 2) return false;
    out.status = value[0];
    out.hasFullPublicKey = (length >= 25);
    if (out.hasFullPublicKey) {
      std::memcpy(out.publicKeyBytes.data(), value.data() + 1, 22);
      out.publicKeyBits = value[23];
      out.hint = value[24];
    } else {
      out.shortByte = value[1];
    }
    return true;
  }
};

struct AppleContinuityPacket {
  std::vector<ContinuityTlv> tlvs;

  const ContinuityTlv *findFirst(ContinuityType t) const
  {
    const uint8_t raw = static_cast<uint8_t>(t);
    for (const auto &tlv : tlvs) {
      if (tlv.type == raw) return &tlv;
    }
    return nullptr;
  }
};

inline ParseStatus parseContinuityTlvs(const uint8_t *payload, size_t len, AppleContinuityPacket &out,
                                         bool validateKnownMinLens = true)
{
  out.tlvs.clear();
  if (!payload || len == 0) return ParseStatus::Empty;

  size_t off = 0;
  while (off < len) {
    if (off + 2 > len) return ParseStatus::TruncatedTlv;
    if (out.tlvs.size() >= kMaxTlvsPerPacket) return ParseStatus::TooManyTlvs;

    const uint8_t tlvType = payload[off];
    const uint8_t tlvLen = payload[off + 1];
    if (tlvLen == 0) return ParseStatus::ZeroLengthTlv;
    if (off + 2 + tlvLen > len) return ParseStatus::TruncatedTlv;
    if (validateKnownMinLens && tlvLen < minPayloadLength(tlvType)) return ParseStatus::UndersizedPayload;

    ContinuityTlv tlv;
    tlv.type = tlvType;
    tlv.length = tlvLen;
    std::memcpy(tlv.value.data(), payload + off + 2, tlvLen);
    out.tlvs.push_back(tlv);
    off += 2 + tlvLen;
  }
  return ParseStatus::Ok;
}

inline ParseStatus parseAppleMsdAd(const uint8_t *adElement, size_t len, AppleContinuityPacket &out,
                                   bool validateKnownMinLens = true)
{
  out.tlvs.clear();
  if (!adElement || len == 0) return ParseStatus::Empty;
  if (len < 4) return ParseStatus::TruncatedAd;

  const uint8_t adLen = adElement[0];
  if (adLen < 3 || static_cast<size_t>(adLen) + 1 != len) return ParseStatus::TruncatedAd;
  if (adElement[1] != kBleAdTypeManufacturerSpecific) return ParseStatus::InvalidAdType;

  const uint16_t companyId = static_cast<uint16_t>(adElement[2] | (uint16_t(adElement[3]) << 8));
  if (companyId != kAppleCompanyId) return ParseStatus::WrongCompanyId;

  return parseContinuityTlvs(adElement + 4, len - 4, out, validateKnownMinLens);
}

inline ParseStatus findAndParseAppleMsdInAdvData(const uint8_t *advData, size_t len,
                                                 std::vector<AppleContinuityPacket> &outPackets,
                                                 int8_t *outTxPower = nullptr, uint8_t *outFlags = nullptr,
                                                 bool validateKnownMinLens = true)
{
  outPackets.clear();
  if (!advData || len == 0) return ParseStatus::Empty;

  size_t off = 0;
  while (off < len) {
    const uint8_t adLen = advData[off];
    if (adLen == 0) break;   // BLE AD zero-padding termination
    if (off + 1 + adLen > len) return ParseStatus::TruncatedAd;

    const uint8_t adType = advData[off + 1];
    const uint8_t *body = advData + off + 2;
    const size_t bodyLen = adLen - 1;

    if (adType == kBleAdTypeFlags && bodyLen >= 1 && outFlags) {
      *outFlags = body[0];
    } else if (adType == kBleAdTypeTxPower && bodyLen >= 1 && outTxPower) {
      *outTxPower = static_cast<int8_t>(body[0]);
    } else if (adType == kBleAdTypeManufacturerSpecific) {
      if (bodyLen < 2) return ParseStatus::TruncatedAd;
      const uint16_t companyId = static_cast<uint16_t>(body[0] | (uint16_t(body[1]) << 8));
      if (companyId == kAppleCompanyId) {
        AppleContinuityPacket pkt;
        const ParseStatus st = parseContinuityTlvs(body + 2, bodyLen - 2, pkt, validateKnownMinLens);
        if (st != ParseStatus::Ok) return st;
        outPackets.push_back(pkt);
      }
    }
    off += 1 + adLen;
  }
  return outPackets.empty() ? ParseStatus::WrongCompanyId : ParseStatus::Ok;
}

class ContinuityPacketBuilder {
 public:
  bool appendTlv(uint8_t type, const uint8_t *value, size_t len)
  {
    if (!value || len == 0 || len > 251) return false;
    // AD_Len = 1 (AD Type) + 2 (Company ID) + body_.size() + 2 + len <= 255
    if (3 + body_.size() + 2 + len > 255) return false;
    body_.push_back(type);
    body_.push_back(static_cast<uint8_t>(len));
    body_.insert(body_.end(), value, value + len);
    return true;
  }

  bool appendAirDrop(const AirDropData &d)
  {
    uint8_t buf[18]{};
    std::memcpy(buf, d.zeros.data(), 8);
    buf[8] = d.version;
    for (size_t i = 0; i < 4; ++i) {
      buf[9 + i * 2] = static_cast<uint8_t>(d.shortHashes[i]);
      buf[10 + i * 2] = static_cast<uint8_t>(d.shortHashes[i] >> 8);
    }
    buf[17] = d.trailingZero;
    return appendTlv(static_cast<uint8_t>(ContinuityType::AirDrop), buf, sizeof(buf));
  }

  bool appendHomeKit(const HomeKitData &d)
  {
    uint8_t buf[13]{};
    buf[0] = d.statusFlag;
    std::memcpy(buf + 1, d.deviceId.data(), 6);
    if (!d.hasFullMetadata) {
      return appendTlv(static_cast<uint8_t>(ContinuityType::HomeKit), buf, 7);
    }
    buf[7] = static_cast<uint8_t>(d.category);
    buf[8] = static_cast<uint8_t>(d.category >> 8);
    buf[9] = static_cast<uint8_t>(d.globalStateNumber);
    buf[10] = static_cast<uint8_t>(d.globalStateNumber >> 8);
    buf[11] = d.configNumber;
    buf[12] = d.compatibleVersion;
    return appendTlv(static_cast<uint8_t>(ContinuityType::HomeKit), buf, sizeof(buf));
  }

  bool appendProximityPairing(const ProximityPairingData &d)
  {
    uint8_t buf[15]{};
    buf[0] = d.subtype;
    buf[1] = static_cast<uint8_t>(d.deviceModel);
    buf[2] = static_cast<uint8_t>(d.deviceModel >> 8);
    buf[3] = d.status;
    buf[4] = static_cast<uint8_t>(d.batteryLevels);
    buf[5] = static_cast<uint8_t>(d.batteryLevels >> 8);
    buf[6] = d.lidOpenCount;
    buf[7] = d.color;
    buf[8] = d.flags;
    return appendTlv(static_cast<uint8_t>(ContinuityType::ProximityPairing), buf, sizeof(buf));
  }

  bool appendAirPlayTarget(const AirPlayTargetData &d)
  {
    uint8_t buf[6]{};
    buf[0] = d.flags;
    buf[1] = d.configSeed;
    std::memcpy(buf + 2, d.ipv4.data(), 4);
    return appendTlv(static_cast<uint8_t>(ContinuityType::AirPlayTarget), buf, sizeof(buf));
  }

  bool appendAirPlaySource(const AirPlaySourceData &d)
  {
    if (d.len == 0 || d.len > d.bytes.size()) return false;
    return appendTlv(static_cast<uint8_t>(ContinuityType::AirPlaySource), d.bytes.data(), d.len);
  }

  bool appendMagicSwitch(const MagicSwitchData &d)
  {
    uint8_t buf[3]{static_cast<uint8_t>(d.data), static_cast<uint8_t>(d.data >> 8), d.wristConfidence};
    return appendTlv(static_cast<uint8_t>(ContinuityType::MagicSwitch), buf, sizeof(buf));
  }

  bool appendHandoff(const HandoffData &d)
  {
    uint8_t buf[14]{};
    buf[0] = d.clipboardVersion;
    buf[1] = static_cast<uint8_t>(d.iv);
    buf[2] = static_cast<uint8_t>(d.iv >> 8);
    buf[3] = d.authTagByte;
    std::memcpy(buf + 4, d.encryptedPayload.data(), 10);
    return appendTlv(static_cast<uint8_t>(ContinuityType::Handoff), buf, sizeof(buf));
  }

  bool appendTetheringTarget(const TetheringTargetData &d)
  {
    return appendTlv(static_cast<uint8_t>(ContinuityType::TetheringTarget), d.vendorData.data(), 4);
  }

  bool appendTetheringSource(const TetheringSourceData &d)
  {
    uint8_t buf[6]{d.version, d.flags, d.battery, d.cellService, d.cellType, d.status};
    return appendTlv(static_cast<uint8_t>(ContinuityType::TetheringSource), buf, sizeof(buf));
  }

  bool appendNearbyAction(const NearbyActionData &d)
  {
    uint8_t buf[37]{};
    buf[0] = d.actionFlags;
    buf[1] = d.actionType;
    size_t len = 2;
    if (d.hasAuthTag) {
      std::memcpy(buf + 2, d.authTag.data(), 3);
      len = 5;
      if (d.extraLen > 0) {
        const size_t copyLen = std::min<size_t>(d.extraLen, d.extra.size());
        std::memcpy(buf + 5, d.extra.data(), copyLen);
        len += copyLen;
      }
    }
    return appendTlv(static_cast<uint8_t>(ContinuityType::NearbyAction), buf, len);
  }

  bool appendNearbyInfo(const NearbyInfoData &d)
  {
    uint8_t buf[5]{};
    buf[0] = static_cast<uint8_t>(((d.actionCode & 0x0Fu) << 4) | (d.statusFlags & 0x0Fu));
    buf[1] = d.dataFlags;
    size_t len = 2;
    if (d.hasAuthTag) {
      std::memcpy(buf + 2, d.authTag.data(), 3);
      len = 5;
    }
    return appendTlv(static_cast<uint8_t>(ContinuityType::NearbyInfo), buf, len);
  }

  bool appendFindMy(const FindMyData &d)
  {
    if (!d.hasFullPublicKey) {
      uint8_t buf[2]{d.status, d.shortByte};
      return appendTlv(static_cast<uint8_t>(ContinuityType::FindMy), buf, sizeof(buf));
    }
    uint8_t buf[25]{};
    buf[0] = d.status;
    std::memcpy(buf + 1, d.publicKeyBytes.data(), 22);
    buf[23] = d.publicKeyBits;
    buf[24] = d.hint;
    return appendTlv(static_cast<uint8_t>(ContinuityType::FindMy), buf, sizeof(buf));
  }

  bool buildMsdAdElement(std::vector<uint8_t> &out, size_t maxBytes = kMaxExtAdvDataBytes) const
  {
    out.clear();
    if (body_.empty()) return false;
    const size_t adLen = 3 + body_.size();   // type (1) + company (2) + tlvs
    if (adLen > 255 || 1 + adLen > maxBytes) return false;
    out.reserve(1 + adLen);
    out.push_back(static_cast<uint8_t>(adLen));
    out.push_back(kBleAdTypeManufacturerSpecific);
    out.push_back(static_cast<uint8_t>(kAppleCompanyId));
    out.push_back(static_cast<uint8_t>(kAppleCompanyId >> 8));
    out.insert(out.end(), body_.begin(), body_.end());
    return true;
  }

  bool buildAdvFrame(std::vector<uint8_t> &out, bool includeFlags = true, uint8_t flags = 0x1A,
                     bool includeTxPower = false, int8_t txPower = 12,
                     size_t maxBytes = kMaxExtAdvDataBytes) const
  {
    std::vector<uint8_t> msd;
    if (!buildMsdAdElement(msd, maxBytes)) return false;
    out.clear();
    if (includeFlags) {
      out.push_back(2);
      out.push_back(kBleAdTypeFlags);
      out.push_back(flags);
    }
    if (includeTxPower) {
      out.push_back(2);
      out.push_back(kBleAdTypeTxPower);
      out.push_back(static_cast<uint8_t>(txPower));
    }
    if (out.size() + msd.size() > maxBytes) {
      out.clear();
      return false;
    }
    out.insert(out.end(), msd.begin(), msd.end());
    return true;
  }

  const std::vector<uint8_t> &tlvBytes() const { return body_; }
  void clear() { body_.clear(); }

 private:
  std::vector<uint8_t> body_;
};

// ------------------------------------------------------------------------------------------------
// 2. BtLeContinuityCache: 6-Slot LE ExtAdv + RPA + Scan State & Deterministic Wake Replay Model
// ------------------------------------------------------------------------------------------------

struct HciCommand {
  uint16_t opcode = 0;
  std::vector<uint8_t> params;
};

class BtLeContinuityCache {
 public:
  static constexpr size_t kMaxAdvSets = 6;   // native_macos27.py ADV_CAPACITY = 6
  static constexpr uint16_t kOpReset = 0x0c03;
  static constexpr uint16_t kOpLeSetEventMask = 0x2001;
  static constexpr uint16_t kOpLeSetRandomAddress = 0x2005;
  static constexpr uint16_t kOpLeSetAdvParams = 0x2006;
  static constexpr uint16_t kOpLeSetAdvData = 0x2008;
  static constexpr uint16_t kOpLeSetScanRspData = 0x2009;
  static constexpr uint16_t kOpLeSetAdvEnable = 0x200a;
  static constexpr uint16_t kOpLeSetScanParams = 0x200b;
  static constexpr uint16_t kOpLeSetScanEnable = 0x200c;
  static constexpr uint16_t kOpLeSetAdvSetRandomAddr = 0x2035;
  static constexpr uint16_t kOpLeSetExtAdvParams = 0x2036;
  static constexpr uint16_t kOpLeSetExtAdvData = 0x2037;
  static constexpr uint16_t kOpLeSetExtScanRspData = 0x2038;
  static constexpr uint16_t kOpLeSetExtAdvEnable = 0x2039;
  static constexpr uint16_t kOpLeRemoveAdvSet = 0x203c;
  static constexpr uint16_t kOpLeClearAdvSets = 0x203d;
  static constexpr uint16_t kOpLeSetExtScanParams = 0x2041;
  static constexpr uint16_t kOpLeSetExtScanEnable = 0x2042;

  struct ExtAdvSlot {
    bool allocated = false;
    uint8_t handle = 0;
    uint32_t order = 0;
    bool hasParams = false;
    std::array<uint8_t, 24> params{};   // 0x2036 params excluding handle
    bool hasRandomAddress = false;
    std::array<uint8_t, 6> randomAddress{};
    bool hasAdvData = false;
    uint8_t advFragmentPref = 0x01;
    std::array<uint8_t, kMaxExtAdvDataBytes> advData{};
    uint8_t advDataLen = 0;
    bool hasScanRspData = false;
    uint8_t scanRspFragmentPref = 0x01;
    std::array<uint8_t, kMaxExtAdvDataBytes> scanRspData{};
    uint8_t scanRspDataLen = 0;
    bool enabled = false;
    uint16_t duration = 0;
    uint8_t maxExtAdvEvents = 0;
  };

  // Observe one HCI command packet without H4 indicator: [opcode_lo, opcode_hi, len, params...]
  bool observeCommand(const uint8_t *packet, size_t bytes)
  {
    if (!packet || bytes < 3 || size_t(packet[2]) + 3 != bytes) return false;
    const uint16_t opcode = static_cast<uint16_t>(packet[0] | (uint16_t(packet[1]) << 8));
    const uint8_t len = packet[2];
    const uint8_t *p = packet + 3;

    if (opcode == kOpReset) {
      clear();
      ++resets_;
      return true;
    }

    switch (opcode) {
    case kOpLeSetEventMask:
      if (len != 8) return false;
      std::memcpy(leEventMask_.data(), p, 8);
      hasLeEventMask_ = true;
      return true;
    case kOpLeSetRandomAddress:
      if (len != 6) return false;
      std::memcpy(randomAddress_.data(), p, 6);
      hasRandomAddress_ = true;
      return true;
    case kOpLeSetAdvParams:
      if (len != 15) return false;
      std::memcpy(legacyAdvParams_.data(), p, 15);
      hasLegacyAdvParams_ = true;
      return true;
    case kOpLeSetAdvData:
      if (len != 32) return false;
      std::memcpy(legacyAdvData_.data(), p, 32);
      hasLegacyAdvData_ = true;
      return true;
    case kOpLeSetScanRspData:
      if (len != 32) return false;
      std::memcpy(legacyScanRspData_.data(), p, 32);
      hasLegacyScanRspData_ = true;
      return true;
    case kOpLeSetAdvEnable:
      if (len != 1) return false;
      legacyAdvEnabled_ = (p[0] == 0x01);
      hasLegacyAdvEnable_ = true;
      return true;
    case kOpLeSetScanParams:
      if (len != 7) return false;
      std::memcpy(legacyScanParams_.data(), p, 7);
      hasLegacyScanParams_ = true;
      return true;
    case kOpLeSetScanEnable:
      if (len != 2) return false;
      legacyScanEnabled_ = (p[0] == 0x01);
      legacyScanFilterDup_ = p[1];
      hasLegacyScanEnable_ = true;
      return true;
    case kOpLeSetAdvSetRandomAddr: {
      if (len != 7) return false;
      ExtAdvSlot *s = findOrAllocSlot(p[0]);
      if (!s) return false;
      std::memcpy(s->randomAddress.data(), p + 1, 6);
      s->hasRandomAddress = true;
      return true;
    }
    case kOpLeSetExtAdvParams: {
      if (len != 25) return false;
      ExtAdvSlot *s = findOrAllocSlot(p[0]);
      if (!s) return false;
      std::memcpy(s->params.data(), p + 1, 24);
      s->hasParams = true;
      return true;
    }
    case kOpLeSetExtAdvData:
      return observeExtPayload(p, len, false);
    case kOpLeSetExtScanRspData:
      return observeExtPayload(p, len, true);
    case kOpLeSetExtAdvEnable: {
      if (len < 2) return false;
      const bool enable = (p[0] == 0x01);
      const uint8_t numSets = p[1];
      if (len != size_t(2) + 4u * numSets) return false;
      if (!enable && numSets == 0) {
        for (auto &s : extSlots_) {
          if (s.allocated) s.enabled = false;
        }
        return true;
      }
      for (uint8_t i = 0; i < numSets; ++i) {
        const uint8_t *item = p + 2 + 4u * i;
        ExtAdvSlot *s = findSlot(item[0]);
        if (!s) s = findOrAllocSlot(item[0]);
        if (!s) continue;
        s->enabled = enable;
        s->duration = static_cast<uint16_t>(item[1] | (uint16_t(item[2]) << 8));
        s->maxExtAdvEvents = item[3];
      }
      return true;
    }
    case kOpLeRemoveAdvSet:
      if (len != 1) return false;
      if (ExtAdvSlot *s = findSlot(p[0])) *s = ExtAdvSlot{};
      return true;
    case kOpLeClearAdvSets:
      for (auto &s : extSlots_) s = ExtAdvSlot{};
      return true;
    case kOpLeSetExtScanParams:
      if (len < 3 || len > extScanParams_.size()) return false;
      extScanParamsLen_ = len;
      std::memcpy(extScanParams_.data(), p, len);
      hasExtScanParams_ = true;
      return true;
    case kOpLeSetExtScanEnable:
      if (len != 6) return false;
      extScanEnabled_ = (p[0] == 0x01);
      std::memcpy(extScanEnableParams_.data(), p, 6);
      hasExtScanEnable_ = true;
      return true;
    default:
      return false;
    }
  }

  void clear()
  {
    hasLeEventMask_ = false;
    hasRandomAddress_ = false;
    hasLegacyAdvParams_ = hasLegacyAdvData_ = hasLegacyScanRspData_ = hasLegacyAdvEnable_ = false;
    legacyAdvEnabled_ = false;
    hasLegacyScanParams_ = hasLegacyScanEnable_ = false;
    legacyScanEnabled_ = false;
    legacyScanFilterDup_ = 0;
    for (auto &s : extSlots_) s = ExtAdvSlot{};
    hasExtScanParams_ = hasExtScanEnable_ = false;
    extScanParamsLen_ = 0;
    extScanEnabled_ = false;
    nextOrder_ = 0;
    slotOverflowCount_ = 0;
  }

  // Deterministic sleep/wake replay order:
  //   Phase 1 (optional pre-quiesce): disable adv/scan
  //   Phase 2: LE Event Mask -> Random Address -> Legacy params/data -> ExtAdv (0x2036 -> 0x2035 -> 0x2037 -> 0x2038) -> ExtScan params
  //   Phase 3: re-enable active adv/scan last
  std::vector<HciCommand> buildWakeReplay(bool includeDisablePhase = true) const
  {
    std::vector<HciCommand> seq;
    std::vector<const ExtAdvSlot *> orderedExt = orderedExtSlots();

    if (includeDisablePhase) {
      if (!orderedExt.empty()) {
        seq.push_back({kOpLeSetExtAdvEnable, {0x00, 0x00}});
      }
      if (hasLegacyAdvParams_ || hasLegacyAdvEnable_) {
        seq.push_back({kOpLeSetAdvEnable, {0x00}});
      }
      if (hasExtScanParams_ || hasExtScanEnable_) {
        seq.push_back({kOpLeSetExtScanEnable, {0x00, 0x00, 0x00, 0x00, 0x00, 0x00}});
      }
      if (hasLegacyScanParams_ || hasLegacyScanEnable_) {
        seq.push_back({kOpLeSetScanEnable, {0x00, 0x00}});
      }
    }

    if (hasLeEventMask_) {
      seq.push_back({kOpLeSetEventMask, std::vector<uint8_t>(leEventMask_.begin(), leEventMask_.end())});
    }
    if (hasRandomAddress_) {
      seq.push_back({kOpLeSetRandomAddress, std::vector<uint8_t>(randomAddress_.begin(), randomAddress_.end())});
    }

    if (hasLegacyAdvParams_) {
      seq.push_back({kOpLeSetAdvParams, std::vector<uint8_t>(legacyAdvParams_.begin(), legacyAdvParams_.end())});
    }
    if (hasLegacyAdvData_) {
      seq.push_back({kOpLeSetAdvData, std::vector<uint8_t>(legacyAdvData_.begin(), legacyAdvData_.end())});
    }
    if (hasLegacyScanRspData_) {
      seq.push_back({kOpLeSetScanRspData, std::vector<uint8_t>(legacyScanRspData_.begin(), legacyScanRspData_.end())});
    }
    if (hasLegacyScanParams_) {
      seq.push_back({kOpLeSetScanParams, std::vector<uint8_t>(legacyScanParams_.begin(), legacyScanParams_.end())});
    }

    for (const ExtAdvSlot *s : orderedExt) {
      if (s->hasParams) {
        std::vector<uint8_t> p(25);
        p[0] = s->handle;
        std::memcpy(p.data() + 1, s->params.data(), 24);
        seq.push_back({kOpLeSetExtAdvParams, std::move(p)});
      }
      if (s->hasRandomAddress) {
        std::vector<uint8_t> p(7);
        p[0] = s->handle;
        std::memcpy(p.data() + 1, s->randomAddress.data(), 6);
        seq.push_back({kOpLeSetAdvSetRandomAddr, std::move(p)});
      }
      if (s->hasAdvData) {
        std::vector<uint8_t> p(4 + s->advDataLen);
        p[0] = s->handle;
        p[1] = 0x03;   // Complete extended advertising data
        p[2] = s->advFragmentPref;
        p[3] = s->advDataLen;
        if (s->advDataLen > 0) std::memcpy(p.data() + 4, s->advData.data(), s->advDataLen);
        seq.push_back({kOpLeSetExtAdvData, std::move(p)});
      }
      if (s->hasScanRspData) {
        std::vector<uint8_t> p(4 + s->scanRspDataLen);
        p[0] = s->handle;
        p[1] = 0x03;   // Complete scan response data
        p[2] = s->scanRspFragmentPref;
        p[3] = s->scanRspDataLen;
        if (s->scanRspDataLen > 0) std::memcpy(p.data() + 4, s->scanRspData.data(), s->scanRspDataLen);
        seq.push_back({kOpLeSetExtScanRspData, std::move(p)});
      }
    }

    if (hasExtScanParams_) {
      seq.push_back(
          {kOpLeSetExtScanParams, std::vector<uint8_t>(extScanParams_.begin(), extScanParams_.begin() + extScanParamsLen_)});
    }

    // Phase 3: Re-enable active advertising and scanning last.
    if (hasLegacyAdvEnable_ && legacyAdvEnabled_) {
      seq.push_back({kOpLeSetAdvEnable, {0x01}});
    }
    if (hasLegacyScanEnable_ && legacyScanEnabled_) {
      seq.push_back({kOpLeSetScanEnable, {0x01, legacyScanFilterDup_}});
    }

    std::vector<const ExtAdvSlot *> activeExt;
    for (const ExtAdvSlot *s : orderedExt) {
      if (s->enabled) activeExt.push_back(s);
    }
    if (!activeExt.empty()) {
      std::vector<uint8_t> p(2 + 4 * activeExt.size());
      p[0] = 0x01;
      p[1] = static_cast<uint8_t>(activeExt.size());
      for (size_t i = 0; i < activeExt.size(); ++i) {
        p[2 + 4 * i] = activeExt[i]->handle;
        p[3 + 4 * i] = static_cast<uint8_t>(activeExt[i]->duration);
        p[4 + 4 * i] = static_cast<uint8_t>(activeExt[i]->duration >> 8);
        p[5 + 4 * i] = activeExt[i]->maxExtAdvEvents;
      }
      seq.push_back({kOpLeSetExtAdvEnable, std::move(p)});
    }

    if (hasExtScanEnable_ && extScanEnabled_) {
      seq.push_back({kOpLeSetExtScanEnable, std::vector<uint8_t>(extScanEnableParams_.begin(), extScanEnableParams_.end())});
    }
    return seq;
  }

  size_t activeExtSlotCount() const
  {
    size_t n = 0;
    for (const auto &s : extSlots_) n += s.allocated ? 1u : 0u;
    return n;
  }

  size_t enabledExtSlotCount() const
  {
    size_t n = 0;
    for (const auto &s : extSlots_) n += (s.allocated && s.enabled) ? 1u : 0u;
    return n;
  }

  const ExtAdvSlot *findExtSlot(uint8_t handle) const { return findSlot(handle); }
  bool hasLeEventMask() const { return hasLeEventMask_; }
  bool hasRandomAddress() const { return hasRandomAddress_; }
  bool isExtScanEnabled() const { return hasExtScanEnable_ && extScanEnabled_; }
  uint64_t resets() const { return resets_; }
  uint64_t slotOverflows() const { return slotOverflowCount_; }

 private:
  ExtAdvSlot *findSlot(uint8_t handle)
  {
    for (auto &s : extSlots_) {
      if (s.allocated && s.handle == handle) return &s;
    }
    return nullptr;
  }
  const ExtAdvSlot *findSlot(uint8_t handle) const
  {
    for (const auto &s : extSlots_) {
      if (s.allocated && s.handle == handle) return &s;
    }
    return nullptr;
  }
  ExtAdvSlot *findOrAllocSlot(uint8_t handle)
  {
    if (ExtAdvSlot *existing = findSlot(handle)) return existing;
    for (auto &s : extSlots_) {
      if (!s.allocated) {
        s = ExtAdvSlot{};
        s.allocated = true;
        s.handle = handle;
        s.order = nextOrder_++;
        return &s;
      }
    }
    ++slotOverflowCount_;
    return nullptr;
  }

  bool observeExtPayload(const uint8_t *p, uint8_t len, bool isScanRsp)
  {
    if (len < 4) return false;
    const uint8_t handle = p[0];
    const uint8_t op = p[1];
    const uint8_t fragPref = p[2];
    const uint8_t dataLen = p[3];
    if (size_t(4) + dataLen != len) return false;

    ExtAdvSlot *s = findOrAllocSlot(handle);
    if (!s) return false;

    auto &hasFlag = isScanRsp ? s->hasScanRspData : s->hasAdvData;
    auto &pref = isScanRsp ? s->scanRspFragmentPref : s->advFragmentPref;
    auto &buf = isScanRsp ? s->scanRspData : s->advData;
    auto &curLen = isScanRsp ? s->scanRspDataLen : s->advDataLen;

    if (op == 0x03 || op == 0x01) {   // Complete (0x03) or First fragment (0x01)
      if (dataLen > buf.size()) return false;
      curLen = dataLen;
      if (dataLen > 0) std::memcpy(buf.data(), p + 4, dataLen);
      pref = fragPref;
      hasFlag = true;
      return true;
    }
    if (op == 0x00 || op == 0x02) {   // Intermediate (0x00) or Last fragment (0x02)
      if (!hasFlag || size_t(curLen) + dataLen > buf.size()) return false;
      if (dataLen > 0) std::memcpy(buf.data() + curLen, p + 4, dataLen);
      curLen = static_cast<uint8_t>(curLen + dataLen);
      pref = fragPref;
      return true;
    }
    if (op == 0x04) {   // Unchanged data (update length/presence)
      return hasFlag;
    }
    return false;
  }

  std::vector<const ExtAdvSlot *> orderedExtSlots() const
  {
    std::vector<const ExtAdvSlot *> list;
    for (const auto &s : extSlots_) {
      if (s.allocated) list.push_back(&s);
    }
    std::sort(list.begin(), list.end(), [](const ExtAdvSlot *a, const ExtAdvSlot *b) { return a->order < b->order; });
    return list;
  }

  bool hasLeEventMask_ = false;
  std::array<uint8_t, 8> leEventMask_{};
  bool hasRandomAddress_ = false;
  std::array<uint8_t, 6> randomAddress_{};

  bool hasLegacyAdvParams_ = false;
  std::array<uint8_t, 15> legacyAdvParams_{};
  bool hasLegacyAdvData_ = false;
  std::array<uint8_t, 32> legacyAdvData_{};
  bool hasLegacyScanRspData_ = false;
  std::array<uint8_t, 32> legacyScanRspData_{};
  bool hasLegacyAdvEnable_ = false;
  bool legacyAdvEnabled_ = false;

  bool hasLegacyScanParams_ = false;
  std::array<uint8_t, 7> legacyScanParams_{};
  bool hasLegacyScanEnable_ = false;
  bool legacyScanEnabled_ = false;
  uint8_t legacyScanFilterDup_ = 0;

  std::array<ExtAdvSlot, kMaxAdvSets> extSlots_{};

  bool hasExtScanParams_ = false;
  std::array<uint8_t, 16> extScanParams_{};
  uint8_t extScanParamsLen_ = 0;
  bool hasExtScanEnable_ = false;
  std::array<uint8_t, 6> extScanEnableParams_{};
  bool extScanEnabled_ = false;

  uint32_t nextOrder_ = 0;
  uint64_t resets_ = 0;
  uint64_t slotOverflowCount_ = 0;
};

// ------------------------------------------------------------------------------------------------
// 3. FeatureUnlockGate: Mac17,11 (K114cAP) Continuity & Display Feature Readiness Evaluator
// ------------------------------------------------------------------------------------------------

enum class ContinuityFeature : uint8_t {
  Sidecar = 0,
  AirPlayReceiver = 1,
  UniversalControl = 2,
  ContinuityCamera = 3,
  Handoff = 4,
  NightShift = 5,
};

enum GateBlocker : uint32_t {
  kBlockerNone = 0,
  kBlockerModel = 1u << 0,
  kBlockerVmm = 1u << 1,
  kBlockerBluetoothInternal = 1u << 2,
  kBlockerBleExtAdv = 1u << 3,
  kBlockerBuiltInWifi = 1u << 4,
  kBlockerAwdl = 1u << 5,
  kBlockerMetal = 1u << 6,
  kBlockerHwEncode = 1u << 7,
  kBlockerKeychainIds = 1u << 8,
  kBlockerDisplayColor = 1u << 9,
};

struct PlatformState {
  std::string model = "Mac17,11";
  std::string compatible = "K114cAP";
  bool hvVmmPresent = false;
  bool bluetoothInternal = true;
  bool bleExtAdvReady = true;
  bool builtInWifi = true;
  bool awdlReady = false;
  bool metalReady = true;
  bool hwEncodeReady = false;
  bool keychainContinuityReady = false;
  bool nightShiftCapable = false;
};

struct FeatureVerdict {
  ContinuityFeature feature;
  bool smbiosAllowed = false;
  bool runtimeReady = false;
  uint32_t blockers = kBlockerNone;
};

class FeatureUnlockGate {
 public:
  static bool isModernNativeMacModel(const std::string &model, const std::string &compatible)
  {
    if (model.find("VirtualMac") != std::string::npos || model.find("iPad") != std::string::npos) return false;
    if (model == "Mac17,11" && compatible == "K114cAP") return true;
    // Allowlist for Apple Silicon Macs (Mac13..Mac18, MacBookPro18.. etc.)
    if (model.rfind("Mac14,", 0) == 0 || model.rfind("Mac15,", 0) == 0 || model.rfind("Mac16,", 0) == 0 ||
        model.rfind("Mac17,", 0) == 0 || model.rfind("Mac18,", 0) == 0) {
      return true;
    }
    return false;
  }

  static FeatureVerdict evaluate(ContinuityFeature feat, const PlatformState &p)
  {
    FeatureVerdict v{feat, false, false, kBlockerNone};
    const bool modelOk = isModernNativeMacModel(p.model, p.compatible);
    if (!modelOk) v.blockers |= kBlockerModel;
    if (p.hvVmmPresent) v.blockers |= kBlockerVmm;
    v.smbiosAllowed = modelOk && !p.hvVmmPresent;

    switch (feat) {
    case ContinuityFeature::Sidecar:
      if (!p.bluetoothInternal) v.blockers |= kBlockerBluetoothInternal;
      if (!p.bleExtAdvReady) v.blockers |= kBlockerBleExtAdv;
      if (!p.builtInWifi) v.blockers |= kBlockerBuiltInWifi;
      if (!p.awdlReady) v.blockers |= kBlockerAwdl;
      if (!p.metalReady) v.blockers |= kBlockerMetal;
      if (!p.hwEncodeReady) v.blockers |= kBlockerHwEncode;
      if (!p.keychainContinuityReady) v.blockers |= kBlockerKeychainIds;
      break;
    case ContinuityFeature::AirPlayReceiver:
      if (!p.bluetoothInternal) v.blockers |= kBlockerBluetoothInternal;
      if (!p.bleExtAdvReady) v.blockers |= kBlockerBleExtAdv;
      if (!p.builtInWifi) v.blockers |= kBlockerBuiltInWifi;
      if (!p.awdlReady) v.blockers |= kBlockerAwdl;
      if (!p.metalReady) v.blockers |= kBlockerMetal;
      break;
    case ContinuityFeature::UniversalControl:
      if (!p.bluetoothInternal) v.blockers |= kBlockerBluetoothInternal;
      if (!p.bleExtAdvReady) v.blockers |= kBlockerBleExtAdv;
      if (!p.builtInWifi) v.blockers |= kBlockerBuiltInWifi;
      if (!p.awdlReady) v.blockers |= kBlockerAwdl;
      if (!p.keychainContinuityReady) v.blockers |= kBlockerKeychainIds;
      break;
    case ContinuityFeature::ContinuityCamera:
      if (!p.bluetoothInternal) v.blockers |= kBlockerBluetoothInternal;
      if (!p.bleExtAdvReady) v.blockers |= kBlockerBleExtAdv;
      if (!p.builtInWifi) v.blockers |= kBlockerBuiltInWifi;
      if (!p.awdlReady) v.blockers |= kBlockerAwdl;
      if (!p.metalReady) v.blockers |= kBlockerMetal;
      if (!p.keychainContinuityReady) v.blockers |= kBlockerKeychainIds;
      break;
    case ContinuityFeature::Handoff:
      if (!p.bluetoothInternal) v.blockers |= kBlockerBluetoothInternal;
      if (!p.bleExtAdvReady) v.blockers |= kBlockerBleExtAdv;
      if (!p.keychainContinuityReady) v.blockers |= kBlockerKeychainIds;
      break;
    case ContinuityFeature::NightShift:
      if (!p.metalReady) v.blockers |= kBlockerMetal;
      if (!p.nightShiftCapable) v.blockers |= kBlockerDisplayColor;
      break;
    }

    v.runtimeReady = (v.blockers == kBlockerNone);
    return v;
  }
};

// ------------------------------------------------------------------------------------------------
// 4. ErhaiBtHciShim: Kernel H4 Compatibility Shim Reference Model (onepluspad-2pro-macos erhai v0.7.1)
// ------------------------------------------------------------------------------------------------
// Origin: https://github.com/yzddmr6/onepluspad-2pro-macos (drivers/soc/bluetooth/ErhaiBtHciShim.h).
// Bridges stock unmodified macOS 27.3 BlueTool / bluetoothd (transport-encoding = 3) and WCN7860:
//   - Reassembles complete H4 TX frames up to 2064 B; drops unknown indicators / oversized frames.
//   - Local BCM4355 (0x85) VSC replies (0xfc79/0xfc5a/0xfc01/0xfc1c/0xfc1e/0xfc7e, 0xfc* -> 0x01) + 0x0c5a/0x0c5b.
//   - Strips invalid Own_Address_Type bit 0 before 0x2005/0x2035; clamps 0x200c; forces HCI SCO on 0x043d/0x043e.
//   - Patches 0x1002 byte 18 |= 0x0c, learns 0x1005 SCO MTU & 0x2003 LE features, strips BT 5.4 PAwR bit 40
//     from 0x2001 unless 0x2003 supports leFeatures[5] & 0x18, normalizes LE ACL TX PB=0b10 -> 0b00,
//     recovers on corrupt ACL/ISO RX > kMaxRxFrameBytes, and injects 0x3e/0x07 & 0x3e/0x0c after 0x3e/0x04.
struct ErhaiBtHciShim {
  static constexpr size_t kTxBufBytes = 2064;
  static constexpr size_t kRxBufBytes = 1024;
  static constexpr size_t kMaxRxFrameBytes = 5u + kTxBufBytes;
  static constexpr size_t kMaxLeHandles = 32;
  static constexpr uint8_t kBcm4355ChipId = 0x85;

  uint8_t txBuf[kTxBufBytes] = {};
  size_t txHave = 0;
  size_t txNeed = 0;
  size_t txDiscard = 0;
  bool txReady = false;

  uint8_t rxBuf[kRxBufBytes] = {};
  size_t rxHead = 0;
  size_t rxLen = 0;

  struct RxFramer {
    uint8_t hdr[7] = {};
    uint8_t leMeta[16] = {};
    size_t pos = 0;
    size_t total = 0;
    bool patchCmdMask = false;
    bool watchBufSize = false;
    bool watchLeFeat = false;
    bool watchLeMeta = false;
    bool stopAfterFrame = false;
  } rxFramer;

  bool enableLeReadyEvents = true;
  bool sawLeMaskThisFrame = false;
  bool hasRandomAddress = false;
  bool hasLeFeatures = false;
  uint8_t leFeatures[8] = {};
  uint8_t scoMtu = 0;
  uint64_t advSetRandomMask = 0;
  uint16_t leHandles[kMaxLeHandles] = {};
  uint8_t leHandleReadySeen[kMaxLeHandles] = {};
  uint8_t leHandleCount = 0;
  uint64_t leMaskCount = 0;
  uint64_t leMaskPatched = 0;
  uint64_t lastLeMaskFrom = 0;
  uint64_t lastLeMaskTo = 0;
  uint64_t vscCount = 0;
  uint64_t leAclPbFixed = 0;

  void resetSession()
  {
    txHave = 0;
    txNeed = 0;
    txDiscard = 0;
    txReady = false;
    rxHead = 0;
    rxLen = 0;
  }

  void resetControllerState()
  {
    hasRandomAddress = false;
    hasLeFeatures = false;
    for (size_t i = 0; i < sizeof(leFeatures); ++i) leFeatures[i] = 0;
    scoMtu = 0;
    advSetRandomMask = 0;
    leHandleCount = 0;
  }

  void resetController()
  {
    resetSession();
    rxFramer = RxFramer{};
    resetControllerState();
  }

  int findLeHandle(uint16_t handle) const
  {
    handle &= 0x0fffu;
    for (uint8_t i = 0; i < leHandleCount; ++i)
      if (leHandles[i] == handle) return int(i);
    return -1;
  }

  void addLeHandle(uint16_t handle)
  {
    handle &= 0x0fffu;
    const int idx = findLeHandle(handle);
    if (idx >= 0) {
      leHandleReadySeen[idx] = 0;
      return;
    }
    if (leHandleCount < kMaxLeHandles) {
      leHandles[leHandleCount] = handle;
      leHandleReadySeen[leHandleCount] = 0;
      ++leHandleCount;
    }
  }

  void markLeReadySeen(uint16_t handle, uint8_t bit)
  {
    const int idx = findLeHandle(handle);
    if (idx >= 0) leHandleReadySeen[idx] |= bit;
  }

  void removeLeHandle(uint16_t handle)
  {
    const int idx = findLeHandle(handle);
    if (idx >= 0) {
      --leHandleCount;
      leHandles[idx] = leHandles[leHandleCount];
      leHandleReadySeen[idx] = leHandleReadySeen[leHandleCount];
    }
  }

  bool isLeHandle(uint16_t handle) const { return findLeHandle(handle) >= 0; }
  bool txPending() const { return txReady || txHave != 0 || txDiscard != 0; }
  size_t rxAvailable() const { return rxLen; }

  static void stripRandomOwnAddr(uint8_t &oat, bool haveRand)
  {
    if (!haveRand && (oat == 0x01u || oat == 0x03u)) oat = uint8_t(oat & ~0x01u);
  }

  static void forceHciScoPath(uint8_t *p, size_t base)
  {
    const size_t inPath = base + 50u, outPath = base + 51u;
    const size_t inUnit = base + 52u, outUnit = base + 53u;
    const size_t inFmt = base + 46u, outFmt = base + 47u;
    const size_t inMsb = base + 48u, outMsb = base + 49u;
    if (p[inPath] != 0x00u && p[inPath] != 0xffu) {
      p[inPath] = 0x00u;
      p[inUnit] = 0x00u;
      p[inFmt] = 0x00u;
      p[inMsb] = 0x00u;
    } else if (p[inPath] == 0x00u && p[inUnit] != 0x00u) {
      p[inUnit] = 0x00u;
    }
    if (p[outPath] != 0x00u && p[outPath] != 0xffu) {
      p[outPath] = 0x00u;
      p[outUnit] = 0x00u;
      p[outFmt] = 0x00u;
      p[outMsb] = 0x00u;
    } else if (p[outPath] == 0x00u && p[outUnit] != 0x00u) {
      p[outUnit] = 0x00u;
    }
  }

  void sanitizeStandardCmd(uint16_t opcode, uint8_t *params, uint8_t plen)
  {
    if (opcode == 0x0c03u) {
      resetControllerState();
    } else if (opcode == 0x043du && plen == 59u) {
      forceHciScoPath(params, 0u);
    } else if (opcode == 0x043eu && plen == 63u) {
      forceHciScoPath(params, 4u);
    } else if (opcode == 0x2005u && plen == 6u) {
      hasRandomAddress = true;
    } else if (opcode == 0x2035u && plen == 7u) {
      if (params[0] < 64u) advSetRandomMask |= (uint64_t(1) << params[0]);
    } else if (opcode == 0x203cu && plen == 1u) {
      if (params[0] < 64u) advSetRandomMask &= ~(uint64_t(1) << params[0]);
    } else if (opcode == 0x203du && plen == 0u) {
      advSetRandomMask = 0;
    } else if (opcode == 0x2001u && plen == 8u) {
      uint64_t from = 0;
      for (size_t i = 0; i < 8u; ++i) from |= uint64_t(params[i]) << (8u * i);
      if (!hasLeFeatures || (leFeatures[5] & 0x18u) == 0u) {
        params[5] = uint8_t(params[5] & ~0x01u);
      }
      if (enableLeReadyEvents && (params[0] & 0x01u)) {
        if (!hasLeFeatures || (leFeatures[0] & 0x20u) != 0u) params[0] = uint8_t(params[0] | 0x40u);
        if (!hasLeFeatures || (leFeatures[1] & 0x09u) != 0u) params[1] = uint8_t(params[1] | 0x08u);
      }
      uint64_t to = 0;
      for (size_t i = 0; i < 8u; ++i) to |= uint64_t(params[i]) << (8u * i);
      ++leMaskCount;
      if (to != from) ++leMaskPatched;
      lastLeMaskFrom = from;
      lastLeMaskTo = to;
      sawLeMaskThisFrame = true;
    } else if (opcode == 0x2006u && plen == 15u) {
      stripRandomOwnAddr(params[5], hasRandomAddress);
    } else if (opcode == 0x200bu && plen == 7u) {
      stripRandomOwnAddr(params[5], hasRandomAddress);
    } else if (opcode == 0x200cu && plen == 2u) {
      if (params[0] > 1u) params[0] = 1u;
      if (params[1] > 1u) params[1] = 1u;
    } else if (opcode == 0x200du && plen == 25u) {
      stripRandomOwnAddr(params[12], hasRandomAddress);
    } else if (opcode == 0x2036u && plen == 25u) {
      const bool setHasRand = params[0] < 64u && ((advSetRandomMask & (uint64_t(1) << params[0])) != 0);
      stripRandomOwnAddr(params[10], hasRandomAddress || setHasRand);
    } else if (opcode == 0x2041u && plen >= 3u) {
      stripRandomOwnAddr(params[0], hasRandomAddress);
    } else if (opcode == 0x2043u && plen >= 10u) {
      stripRandomOwnAddr(params[1], hasRandomAddress);
    }
  }

  void onLeRemoteFeatures(const uint8_t *m)
  {
    if (!enableLeReadyEvents || m[1] != 0x00u) return;
    const uint16_t handle = uint16_t(m[2]) | (uint16_t(m[3] & 0x0fu) << 8);
    const int idx = findLeHandle(handle);
    if (idx < 0) return;
    const uint8_t lo = uint8_t(handle & 0xffu);
    const uint8_t hi = uint8_t((handle >> 8) & 0x0fu);
    if ((m[4] & 0x20u) != 0u && (!hasLeFeatures || (leFeatures[0] & 0x20u) != 0u) &&
        (leHandleReadySeen[idx] & 0x01u) == 0u) {
      const uint8_t lenEv[14] = {
          0x04u, 0x3eu, 0x0bu, 0x07u, lo, hi,
          0x1bu, 0x00u, 0x48u, 0x01u,
          0x1bu, 0x00u, 0x48u, 0x01u,
      };
      if (enqueueRx(lenEv, sizeof(lenEv))) leHandleReadySeen[idx] |= 0x01u;
    }
    if ((m[5] & 0x01u) != 0u && (!hasLeFeatures || (leFeatures[1] & 0x09u) != 0u) &&
        (leHandleReadySeen[idx] & 0x02u) == 0u) {
      const uint8_t phyEv[9] = {
          0x04u, 0x3eu, 0x06u, 0x0cu, 0x00u, lo, hi,
          0x01u, 0x01u,
      };
      if (enqueueRx(phyEv, sizeof(phyEv))) leHandleReadySeen[idx] |= 0x02u;
    }
  }

  static uint8_t filterRxByte(RxFramer &f, uint8_t b, ErhaiBtHciShim *self = nullptr)
  {
    if (f.pos == 0) {
      f.hdr[0] = b;
      f.patchCmdMask = false;
      f.watchBufSize = false;
      f.watchLeFeat = false;
      f.watchLeMeta = false;
      f.stopAfterFrame = false;
      switch (b) {
      case 0x04u: f.pos = 1; f.total = 3; break;
      case 0x03u: f.pos = 1; f.total = 4; break;
      case 0x02u:
      case 0x05u: f.pos = 1; f.total = 5; break;
      default:    f.pos = 0; f.total = 0; break;
      }
      return b;
    }
    if (f.pos < sizeof(f.hdr)) f.hdr[f.pos] = b;
    if (f.hdr[0] == 0x04u && f.pos == 2) {
      f.total = 3u + size_t(b);
    } else if (f.hdr[0] == 0x03u && f.pos == 3) {
      f.total = 4u + size_t(b);
    } else if (f.hdr[0] == 0x02u && f.pos == 4) {
      f.total = 5u + (size_t(f.hdr[3]) | (size_t(b) << 8));
      if (f.total > kMaxRxFrameBytes) {
        f.pos = 0;
        f.total = 0;
        return b;
      }
    } else if (f.hdr[0] == 0x05u && f.pos == 4) {
      f.total = 5u + ((size_t(f.hdr[3]) | (size_t(b) << 8)) & 0x3fffu);
      if (f.total > kMaxRxFrameBytes) {
        f.pos = 0;
        f.total = 0;
        return b;
      }
    } else if (f.hdr[0] == 0x04u && f.pos == 5 && self && f.total >= 6u && f.hdr[3] == 0x00u) {
      if (f.hdr[1] == 0x05u || f.hdr[1] == 0x03u || f.hdr[1] == 0x2cu) {
        const uint16_t handle = uint16_t(f.hdr[4]) | (uint16_t(b & 0x0fu) << 8);
        self->removeLeHandle(handle);
      }
    } else if (f.hdr[0] == 0x04u && f.pos == 6) {
      if (f.hdr[1] == 0x0eu && f.hdr[2] == 0x44u && f.hdr[4] == 0x02u && f.hdr[5] == 0x10u && b == 0x00u)
        f.patchCmdMask = true;
      else if (f.hdr[1] == 0x0eu && f.hdr[2] == 0x0bu && f.hdr[4] == 0x05u && f.hdr[5] == 0x10u && b == 0x00u)
        f.watchBufSize = true;
      else if (f.hdr[1] == 0x0eu && f.hdr[2] == 0x0cu && f.hdr[4] == 0x03u && f.hdr[5] == 0x20u && b == 0x00u)
        f.watchLeFeat = true;
      else if (self && f.hdr[1] == 0x3eu && f.total >= 7u && f.hdr[4] == 0x00u &&
               (f.hdr[3] == 0x01u || f.hdr[3] == 0x0au || f.hdr[3] == 0x29u)) {
        const uint16_t handle = uint16_t(f.hdr[5]) | (uint16_t(b & 0x0fu) << 8);
        self->addLeHandle(handle);
      }
    } else if (f.patchCmdMask && f.pos == 25) {
      b = uint8_t(b | 0x0cu);
    } else if (f.watchBufSize && f.pos == 9 && self) {
      self->scoMtu = b;
    }

    if (f.hdr[0] == 0x04u && f.hdr[1] == 0x3eu && f.pos >= 3u) {
      if (f.pos == 3u && (b == 0x04u || b == 0x07u || b == 0x0cu)) {
        f.watchLeMeta = true;
        f.leMeta[0] = b;
      } else if (f.watchLeMeta && (f.pos - 3u) < sizeof(f.leMeta)) {
        f.leMeta[f.pos - 3u] = b;
      }
    } else if (f.watchLeFeat && f.pos >= 7u && f.pos < 15u) {
      f.leMeta[f.pos - 7u] = b;
    }

    ++f.pos;
    if (f.pos >= f.total) {
      if (f.watchLeFeat && self && f.total == 15u) {
        for (size_t i = 0; i < 8u; ++i) self->leFeatures[i] = f.leMeta[i];
        self->hasLeFeatures = true;
      } else if (f.watchLeMeta) {
        if (f.leMeta[0] == 0x04u && f.total == 15u) {
          f.stopAfterFrame = true;
          if (self) self->onLeRemoteFeatures(f.leMeta);
        } else if (f.leMeta[0] == 0x07u && f.total == 14u) {
          if (self) {
            const uint16_t handle = uint16_t(f.leMeta[1]) | (uint16_t(f.leMeta[2] & 0x0fu) << 8);
            self->markLeReadySeen(handle, 0x01u);
          }
        } else if (f.leMeta[0] == 0x0cu && f.total == 9u && f.leMeta[1] == 0x00u) {
          if (self) {
            const uint16_t handle = uint16_t(f.leMeta[2]) | (uint16_t(f.leMeta[3] & 0x0fu) << 8);
            self->markLeReadySeen(handle, 0x02u);
          }
        }
      }
      f.pos = 0;
      f.total = 0;
      f.patchCmdMask = false;
      f.watchBufSize = false;
      f.watchLeFeat = false;
      f.watchLeMeta = false;
    }
    return b;
  }

  template <class Deliver>
  size_t forwardRealRx(const uint8_t *p, size_t n, Deliver &&deliver)
  {
    size_t totalAccepted = 0;
    while (totalAccepted < n) {
      if (rxLen != 0 && rxFramer.pos == 0) break;
      uint8_t tmp[256];
      const size_t rem = n - totalAccepted;
      const size_t limit = rem < sizeof(tmp) ? rem : sizeof(tmp);
      size_t chunk = limit;
      RxFramer trial = rxFramer;
      trial.stopAfterFrame = false;
      for (size_t i = 0; i < limit; ++i) {
        tmp[i] = filterRxByte(trial, p[totalAccepted + i]);
        if (trial.stopAfterFrame || (rxLen != 0 && trial.pos == 0)) {
          chunk = i + 1u;
          break;
        }
      }
      const size_t took = deliver(tmp, chunk);
      for (size_t i = 0; i < took; ++i)
        (void)filterRxByte(rxFramer, p[totalAccepted + i], this);
      totalAccepted += took;
      if (took < chunk) break;
    }
    return totalAccepted;
  }

  bool enqueueRx(const uint8_t *data, size_t len)
  {
    if (len > kRxBufBytes - rxLen) return false;
    for (size_t i = 0; i < len; ++i)
      rxBuf[(rxHead + rxLen + i) % kRxBufBytes] = data[i];
    rxLen += len;
    return true;
  }

  template <class Deliver>
  size_t drainRx(Deliver &&deliver)
  {
    size_t drained = 0;
    while (rxLen) {
      const size_t contig = kRxBufBytes - rxHead;
      const size_t chunk = rxLen < contig ? rxLen : contig;
      const size_t took = deliver(rxBuf + rxHead, chunk);
      if (!took) break;
      rxHead = (rxHead + took) % kRxBufBytes;
      rxLen -= took;
      drained += took;
    }
    return drained;
  }

  bool handleVsc(uint16_t opcode, uint8_t plen)
  {
    uint8_t ev[16] = {};
    size_t evLen = 0;
    ev[0] = 0x04u;
    ev[1] = 0x0eu;
    ev[3] = 0x01u;
    ev[4] = uint8_t(opcode & 0xffu);
    ev[5] = uint8_t((opcode >> 8) & 0xffu);
    ev[6] = 0x00u;

    switch (opcode) {
    case 0x0c5au:
      ev[2] = 5u;
      ev[7] = 0x00u;
      evLen = 8u;
      break;
    case 0x0c5bu:
    case 0xfc01u:
      ev[2] = 4u;
      evLen = 7u;
      break;
    case 0xfc1cu:
    case 0xfc1eu:
      ev[2] = 4u;
      if (plen != 5u) ev[6] = 0x12u;
      evLen = 7u;
      break;
    case 0xfc7eu:
      ev[2] = 4u;
      if (plen < 1u || plen > 3u) ev[6] = 0x12u;
      evLen = 7u;
      break;
    case 0xfc79u:
      ev[2] = 10u;
      ev[7] = kBcm4355ChipId;
      ev[8] = 0x01u;
      ev[9] = 0x00u;
      ev[10] = 0x01u;
      ev[11] = 0x01u;
      ev[12] = 0x00u;
      evLen = 13u;
      break;
    case 0xfc5au:
      ev[2] = 12u;
      ev[7] = kBcm4355ChipId;
      ev[8] = 0x01u;
      evLen = 15u;
      break;
    default:
      ev[6] = 0x01u;
      ev[2] = 4u;
      evLen = 7u;
      break;
    }
    if (!enqueueRx(ev, evLen)) return false;
    ++vscCount;
    return true;
  }

  static size_t headerSize(uint8_t type)
  {
    switch (type) {
    case 0x01u:
    case 0x03u: return 4u;
    case 0x02u:
    case 0x05u: return 5u;
    default:    return 0u;
    }
  }

  static size_t frameTotal(const uint8_t *hdr)
  {
    switch (hdr[0]) {
    case 0x01u:
    case 0x03u: return 4u + size_t(hdr[3]);
    case 0x02u: return 5u + (size_t(hdr[3]) | (size_t(hdr[4]) << 8));
    case 0x05u: return 5u + ((size_t(hdr[3]) | (size_t(hdr[4]) << 8)) & 0x3fffu);
    default:    return 0u;
    }
  }

  template <class Take>
  int pullFrame(Take &&take)
  {
    if (txReady) return 1;
    for (;;) {
      while (txDiscard > 0) {
        const uint32_t want = txDiscard < kTxBufBytes ? uint32_t(txDiscard) : uint32_t(kTxBufBytes);
        const size_t got = take(txBuf, want);
        txDiscard -= got;
        if (got < want) return 0;
      }
      if (txHave == 0) {
        uint8_t type = 0;
        if (!take(&type, 1u)) return 0;
        const size_t hdr = headerSize(type);
        if (!hdr) continue;
        txBuf[0] = type;
        txHave = 1;
        txNeed = hdr;
      }
      const size_t hdr = headerSize(txBuf[0]);
      if (txHave < hdr) {
        const size_t got = take(txBuf + txHave, uint32_t(hdr - txHave));
        txHave += got;
        if (txHave < hdr) return 0;
        txNeed = frameTotal(txBuf);
        if (!txNeed || txNeed > kTxBufBytes) {
          txDiscard = txNeed > txHave ? (txNeed - txHave) : 0;
          txHave = 0;
          txNeed = 0;
          continue;
        }
      }
      if (txHave < txNeed) {
        const size_t got = take(txBuf + txHave, uint32_t(txNeed - txHave));
        txHave += got;
        if (txHave < txNeed) return 0;
      }
      sawLeMaskThisFrame = false;
      if (txBuf[0] == 0x01u && txNeed >= 4u) {
        const uint16_t opcode = uint16_t(txBuf[1]) | (uint16_t(txBuf[2]) << 8);
        if ((opcode >> 10) == 0x3fu || opcode == 0x0c5au || opcode == 0x0c5bu) {
          if (handleVsc(opcode, txBuf[3])) {
            txHave = 0;
            txNeed = 0;
            return 2;
          }
          return 0;
        }
        sanitizeStandardCmd(opcode, txBuf + 4, txBuf[3]);
      } else if (txBuf[0] == 0x02u && txNeed >= 5u) {
        const uint16_t handle = uint16_t(txBuf[1]) | (uint16_t(txBuf[2] & 0x0fu) << 8);
        if (isLeHandle(handle) && (txBuf[2] & 0x30u) == 0x20u) {
          txBuf[2] = uint8_t(txBuf[2] & ~0x30u);
          ++leAclPbFixed;
        }
      } else if (txBuf[0] == 0x03u && (txBuf[3] == 0u || (scoMtu != 0u && txBuf[3] > scoMtu))) {
        txHave = 0;
        txNeed = 0;
        continue;
      }
      txReady = true;
      return 1;
    }
  }

  void consumeForwarded()
  {
    txHave = 0;
    txNeed = 0;
    txReady = false;
  }
};

}  // namespace piano::continuity
