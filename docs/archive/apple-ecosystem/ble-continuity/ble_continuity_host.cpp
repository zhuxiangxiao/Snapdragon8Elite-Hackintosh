// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests for Apple Continuity BLE (0x004C) TLV codec, BtLeContinuityCache sleep/wake replay,
// and FeatureUnlockGate Mac17,11 readiness evaluator.

#include "apple_continuity_tlv.h"
#include <cstdio>
#include <cstring>
#include <vector>

using namespace piano::continuity;

static int gFailures = 0;

#define CHECK(cond)                                                              \
  do {                                                                           \
    if (!(cond)) {                                                               \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                \
      ++gFailures;                                                               \
    }                                                                            \
  } while (0)

static std::vector<uint8_t> makeCmd(uint16_t op, const std::vector<uint8_t> &params)
{
  std::vector<uint8_t> out;
  out.push_back(static_cast<uint8_t>(op));
  out.push_back(static_cast<uint8_t>(op >> 8));
  out.push_back(static_cast<uint8_t>(params.size()));
  out.insert(out.end(), params.begin(), params.end());
  return out;
}

static void testAllContinuityTlvsRoundTrip()
{
  // 1. AirDrop (0x05) + NearbyInfo (0x10) multi-TLV packet in a full BLE Adv frame
  ContinuityPacketBuilder b1;
  AirDropData ad{};
  ad.version = 0x01;
  ad.shortHashes = {0x1122, 0x3344, 0x5566, 0x7788};
  CHECK(b1.appendAirDrop(ad));

  NearbyInfoData ni{};
  ni.actionCode = 0x0A;
  ni.statusFlags = 0x05;
  ni.dataFlags = 0x18;
  ni.hasAuthTag = true;
  ni.authTag = {0xAA, 0xBB, 0xCC};
  CHECK(b1.appendNearbyInfo(ni));

  std::vector<uint8_t> frame;
  CHECK(b1.buildAdvFrame(frame, true, 0x1A, true, 12, kMaxExtAdvDataBytes));
  // Legacy 31B must fail because Flags(3)+TxPower(3)+MSD(4+20+7=31) = 37B > 31B
  std::vector<uint8_t> legacyTooBig;
  CHECK(!b1.buildAdvFrame(legacyTooBig, true, 0x1A, true, 12, kMaxLegacyAdvBytes));

  std::vector<AppleContinuityPacket> pkts;
  int8_t txPower = 0;
  uint8_t flags = 0;
  CHECK(findAndParseAppleMsdInAdvData(frame.data(), frame.size(), pkts, &txPower, &flags) == ParseStatus::Ok);
  CHECK(flags == 0x1A && txPower == 12 && pkts.size() == 1 && pkts[0].tlvs.size() == 2);

  const ContinuityTlv *tlvAd = pkts[0].findFirst(ContinuityType::AirDrop);
  const ContinuityTlv *tlvNi = pkts[0].findFirst(ContinuityType::NearbyInfo);
  CHECK(tlvAd != nullptr && tlvNi != nullptr);

  AirDropData adOut{};
  CHECK(tlvAd->asAirDrop(adOut));
  CHECK(adOut.version == 0x01 && adOut.shortHashes == ad.shortHashes);

  NearbyInfoData niOut{};
  CHECK(tlvNi->asNearbyInfo(niOut));
  CHECK(niOut.actionCode == 0x0A && niOut.statusFlags == 0x05 && niOut.dataFlags == 0x18);
  CHECK(niOut.hasAuthTag && niOut.authTag == ni.authTag);

  // 2. HomeKit (0x06), ProximityPairing (0x07), AirPlayTarget (0x09), AirPlaySource (0x0A)
  ContinuityPacketBuilder b2;
  HomeKitData hk{};
  hk.statusFlag = 0x01;
  hk.deviceId = {0x10, 0x20, 0x30, 0x40, 0x50, 0x60};
  hk.hasFullMetadata = true;
  hk.category = 0x0005;
  hk.globalStateNumber = 0x0042;
  hk.configNumber = 0x03;
  hk.compatibleVersion = 0x02;
  CHECK(b2.appendHomeKit(hk));

  ProximityPairingData pp{};
  pp.subtype = 0x01;
  pp.deviceModel = 0x2014;
  pp.status = 0x55;
  pp.batteryLevels = 0x9988;
  pp.lidOpenCount = 0x07;
  pp.color = 0x01;
  pp.flags = 0x02;
  CHECK(b2.appendProximityPairing(pp));

  AirPlayTargetData apt{};
  apt.flags = 0x03;
  apt.configSeed = 0x7E;
  apt.ipv4 = {10, 0, 0, 118};
  CHECK(b2.appendAirPlayTarget(apt));

  AirPlaySourceData aps{};
  aps.len = 2;
  aps.bytes = {0x01, 0x42, 0, 0, 0, 0};
  CHECK(b2.appendAirPlaySource(aps));

  std::vector<uint8_t> msd2;
  CHECK(b2.buildMsdAdElement(msd2));
  AppleContinuityPacket pkt2;
  CHECK(parseAppleMsdAd(msd2.data(), msd2.size(), pkt2) == ParseStatus::Ok);
  CHECK(pkt2.tlvs.size() == 4);

  HomeKitData hkOut{};
  CHECK(pkt2.tlvs[0].asHomeKit(hkOut) && hkOut.hasFullMetadata && hkOut.category == 0x0005 &&
        hkOut.globalStateNumber == 0x0042 && hkOut.deviceId == hk.deviceId);
  ProximityPairingData ppOut{};
  CHECK(pkt2.tlvs[1].asProximityPairing(ppOut) && ppOut.deviceModel == 0x2014 && ppOut.batteryLevels == 0x9988);
  AirPlayTargetData aptOut{};
  CHECK(pkt2.tlvs[2].asAirPlayTarget(aptOut) && aptOut.ipv4 == apt.ipv4 && aptOut.configSeed == 0x7E);
  AirPlaySourceData apsOut{};
  CHECK(pkt2.tlvs[3].asAirPlaySource(apsOut) && apsOut.len == 2 && apsOut.bytes[1] == 0x42);

  // 3. MagicSwitch (0x0B), Handoff (0x0C), TetheringTarget (0x0D), TetheringSource (0x0E), NearbyAction (0x0F), FindMy (0x12)
  ContinuityPacketBuilder b3;
  MagicSwitchData ms{0x1234, 0x03};
  CHECK(b3.appendMagicSwitch(ms));

  HandoffData ho{};
  ho.clipboardVersion = 0x01;
  ho.iv = 0xBEEF;
  ho.authTagByte = 0x5A;
  ho.encryptedPayload = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10};
  CHECK(b3.appendHandoff(ho));

  TetheringTargetData tt{{0xDE, 0xAD, 0xBE, 0xEF}};
  CHECK(b3.appendTetheringTarget(tt));

  TetheringSourceData ts{0x01, 0x02, 85, 0x04, 0x05, 0x00};
  CHECK(b3.appendTetheringSource(ts));

  NearbyActionData na{};
  na.actionFlags = 0xC0;
  na.actionType = 0x08;   // Wi-Fi Join
  na.hasAuthTag = true;
  na.authTag = {0x11, 0x22, 0x33};
  na.extraLen = 3;
  na.extra[0] = 0x44;
  na.extra[1] = 0x55;
  na.extra[2] = 0x66;
  CHECK(b3.appendNearbyAction(na));

  FindMyData fm{};
  fm.status = 0x10;
  fm.hasFullPublicKey = true;
  for (size_t i = 0; i < fm.publicKeyBytes.size(); ++i) fm.publicKeyBytes[i] = static_cast<uint8_t>(i + 1);
  fm.publicKeyBits = 0x03;
  fm.hint = 0x00;
  CHECK(b3.appendFindMy(fm));

  std::vector<uint8_t> msd3;
  CHECK(b3.buildMsdAdElement(msd3));
  AppleContinuityPacket pkt3;
  CHECK(parseAppleMsdAd(msd3.data(), msd3.size(), pkt3) == ParseStatus::Ok);
  CHECK(pkt3.tlvs.size() == 6);

  MagicSwitchData msOut{};
  CHECK(pkt3.tlvs[0].asMagicSwitch(msOut) && msOut.data == 0x1234 && msOut.wristConfidence == 0x03);
  HandoffData hoOut{};
  CHECK(pkt3.tlvs[1].asHandoff(hoOut) && hoOut.iv == 0xBEEF && hoOut.encryptedPayload == ho.encryptedPayload);
  TetheringTargetData ttOut{};
  CHECK(pkt3.tlvs[2].asTetheringTarget(ttOut) && ttOut.vendorData == tt.vendorData);
  TetheringSourceData tsOut{};
  CHECK(pkt3.tlvs[3].asTetheringSource(tsOut) && tsOut.battery == 85 && tsOut.cellService == 0x04);
  NearbyActionData naOut{};
  CHECK(pkt3.tlvs[4].asNearbyAction(naOut) && naOut.actionType == 0x08 && naOut.extraLen == 3 && naOut.extra[2] == 0x66);
  FindMyData fmOut{};
  CHECK(pkt3.tlvs[5].asFindMy(fmOut) && fmOut.hasFullPublicKey && fmOut.publicKeyBytes == fm.publicKeyBytes &&
        fmOut.publicKeyBits == 0x03);

  // Legacy <= 31B Handoff single-TLV packet check
  ContinuityPacketBuilder bLegacy;
  CHECK(bLegacy.appendHandoff(ho));
  std::vector<uint8_t> legacyFrame;
  CHECK(bLegacy.buildAdvFrame(legacyFrame, true, 0x1A, false, 0, kMaxLegacyAdvBytes));
  CHECK(legacyFrame.size() <= kMaxLegacyAdvBytes);
}

static void testValidationAndRejectionCases()
{
  AppleContinuityPacket pkt;
  CHECK(parseAppleMsdAd(nullptr, 0, pkt) == ParseStatus::Empty);

  const uint8_t emptyVec[] = {0};
  CHECK(parseAppleMsdAd(emptyVec, 0, pkt) == ParseStatus::Empty);

  // Truncated AD length
  const uint8_t truncAd[] = {0x05, 0xFF, 0x4C, 0x00};
  CHECK(parseAppleMsdAd(truncAd, sizeof(truncAd), pkt) == ParseStatus::TruncatedAd);

  // Invalid AD type (0x09 Complete Local Name instead of 0xFF)
  const uint8_t badType[] = {0x05, 0x09, 0x4C, 0x00, 0x10, 0x02};
  CHECK(parseAppleMsdAd(badType, sizeof(badType), pkt) == ParseStatus::InvalidAdType);

  // Wrong Company ID (Samsung 0x0075 instead of Apple 0x004C)
  const uint8_t wrongCo[] = {0x07, 0xFF, 0x75, 0x00, 0x10, 0x02, 0x01, 0x18};
  CHECK(parseAppleMsdAd(wrongCo, sizeof(wrongCo), pkt) == ParseStatus::WrongCompanyId);

  // Zero-length TLV inside valid Apple MSD AD
  const uint8_t zeroTlv[] = {0x05, 0xFF, 0x4C, 0x00, 0x10, 0x00};
  CHECK(parseAppleMsdAd(zeroTlv, sizeof(zeroTlv), pkt) == ParseStatus::ZeroLengthTlv);

  // Truncated TLV value (claims len=5, only 2 bytes available)
  const uint8_t truncTlv[] = {0x07, 0xFF, 0x4C, 0x00, 0x10, 0x05, 0x01, 0x18};
  CHECK(parseAppleMsdAd(truncTlv, sizeof(truncTlv), pkt) == ParseStatus::TruncatedTlv);

  // Undersized AirDrop TLV (type 0x05 requires >= 18 bytes, given 4)
  const uint8_t underAd[] = {0x09, 0xFF, 0x4C, 0x00, 0x05, 0x04, 1, 2, 3, 4};
  CHECK(parseAppleMsdAd(underAd, sizeof(underAd), pkt, true) == ParseStatus::UndersizedPayload);
  // Same packet parses when strict min-len checking is disabled
  CHECK(parseAppleMsdAd(underAd, sizeof(underAd), pkt, false) == ParseStatus::Ok);
  AirDropData ad{};
  CHECK(!pkt.tlvs[0].asAirDrop(ad));   // Typed view still rejects undersized payload!

  // Non-Apple AD followed by Apple AD in scan report
  const uint8_t mixedAdv[] = {
      0x02, 0x01, 0x1A,                                // Flags
      0x05, 0xFF, 0x75, 0x00, 0x42, 0x99,              // Non-Apple MSD (ignored)
      0x0A, 0xFF, 0x4C, 0x00, 0x10, 0x05, 0x14, 0x18, 0xAA, 0xBB, 0xCC,   // Apple NearbyInfo
      0x00                                             // Padding
  };
  std::vector<AppleContinuityPacket> pkts;
  uint8_t flags = 0;
  CHECK(findAndParseAppleMsdInAdvData(mixedAdv, sizeof(mixedAdv), pkts, nullptr, &flags) == ParseStatus::Ok);
  CHECK(flags == 0x1A && pkts.size() == 1 && pkts[0].tlvs.size() == 1);

  // Too many TLVs (> kMaxTlvsPerPacket = 16)
  std::vector<uint8_t> many;
  for (size_t i = 0; i < kMaxTlvsPerPacket + 1; ++i) {
    many.push_back(0x10);
    many.push_back(0x02);
    many.push_back(0x01);
    many.push_back(0x18);
  }
  CHECK(parseContinuityTlvs(many.data(), many.size(), pkt) == ParseStatus::TooManyTlvs);
}

static void testBtLeContinuityCacheAndReplay()
{
  BtLeContinuityCache cache;

  // LE Set Event Mask + Random Address
  auto cMask = makeCmd(BtLeContinuityCache::kOpLeSetEventMask, {0x5F, 0x18, 0, 0, 0, 0, 0, 0});
  auto cRand = makeCmd(BtLeContinuityCache::kOpLeSetRandomAddress, {0x11, 0x22, 0x33, 0x44, 0x55, 0x6E});
  CHECK(cache.observeCommand(cMask.data(), cMask.size()));
  CHECK(cache.observeCommand(cRand.data(), cRand.size()));

  // Configure 6 ExtAdv handle slots (0, 1, 2, 3, 4, 5), testing max ADV_CAPACITY = 6
  for (uint8_t h = 0; h < 6; ++h) {
    std::vector<uint8_t> p2036(25, 0);
    p2036[0] = h;
    p2036[1] = 0x10;   // connectable/scannable props
    p2036[11] = 0x01;  // own_addr_type = Random
    auto c36 = makeCmd(BtLeContinuityCache::kOpLeSetExtAdvParams, p2036);
    CHECK(cache.observeCommand(c36.data(), c36.size()));

    auto c35 = makeCmd(BtLeContinuityCache::kOpLeSetAdvSetRandomAddr, {h, 0xA0, 0xB0, 0xC0, 0xD0, 0xE0, uint8_t(0x50 + h)});
    CHECK(cache.observeCommand(c35.data(), c35.size()));

    // Test multi-fragment 0x2037 on handle 0, single complete 0x2037 on others
    if (h == 0) {
      auto c37f = makeCmd(BtLeContinuityCache::kOpLeSetExtAdvData, {h, 0x01, 0x01, 4, 0x02, 0x01, 0x1A, 0x0A});
      auto c37l = makeCmd(BtLeContinuityCache::kOpLeSetExtAdvData, {h, 0x02, 0x01, 3, 0xFF, 0x4C, 0x00});
      CHECK(cache.observeCommand(c37f.data(), c37f.size()));
      CHECK(cache.observeCommand(c37l.data(), c37l.size()));
    } else {
      auto c37 = makeCmd(BtLeContinuityCache::kOpLeSetExtAdvData, {h, 0x03, 0x01, 5, 0x04, 0xFF, 0x4C, 0x00, h});
      CHECK(cache.observeCommand(c37.data(), c37.size()));
    }
    auto c38 = makeCmd(BtLeContinuityCache::kOpLeSetExtScanRspData, {h, 0x03, 0x01, 2, 0x01, h});
    CHECK(cache.observeCommand(c38.data(), c38.size()));
  }
  CHECK(cache.activeExtSlotCount() == 6);

  // 7th handle overflows ADV_CAPACITY=6 cleanly
  std::vector<uint8_t> overflow2036(25, 0);
  overflow2036[0] = 6;
  auto c36Over = makeCmd(BtLeContinuityCache::kOpLeSetExtAdvParams, overflow2036);
  CHECK(!cache.observeCommand(c36Over.data(), c36Over.size()));
  CHECK(cache.slotOverflows() == 1);

  // Enable sets 0, 1, 2; then disable 1 so only 0 and 2 remain enabled
  auto c39On = makeCmd(BtLeContinuityCache::kOpLeSetExtAdvEnable,
                       {0x01, 3, 0, 0, 0, 0, 1, 0x10, 0, 0, 2, 0, 0, 5});
  auto c39Off1 = makeCmd(BtLeContinuityCache::kOpLeSetExtAdvEnable, {0x00, 1, 1, 0, 0, 0});
  CHECK(cache.observeCommand(c39On.data(), c39On.size()));
  CHECK(cache.observeCommand(c39Off1.data(), c39Off1.size()));
  CHECK(cache.enabledExtSlotCount() == 2);

  // Remove handle 5 via 0x203c -> active drops to 5
  auto c3c = makeCmd(BtLeContinuityCache::kOpLeRemoveAdvSet, {5});
  CHECK(cache.observeCommand(c3c.data(), c3c.size()));
  CHECK(cache.activeExtSlotCount() == 5);
  CHECK(cache.findExtSlot(5) == nullptr);

  // ExtScan params + enable
  auto c41 = makeCmd(BtLeContinuityCache::kOpLeSetExtScanParams, {0x01, 0x00, 0x01, 0x00, 0x10, 0x00, 0x10, 0x00});
  auto c42 = makeCmd(BtLeContinuityCache::kOpLeSetExtScanEnable, {0x01, 0x01, 0x00, 0x00, 0x00, 0x00});
  CHECK(cache.observeCommand(c41.data(), c41.size()));
  CHECK(cache.observeCommand(c42.data(), c42.size()));
  CHECK(cache.isExtScanEnabled());

  // Verify deterministic wake replay order:
  //   1) Disable adv/scan first (0x2039 [0,0], 0x2042 [0,...])
  //   2) 0x2001 -> 0x2005 -> per-slot (0x2036 -> 0x2035 -> 0x2037 -> 0x2038) -> 0x2041
  //   3) Re-enable adv (0x2039 with handles 0 and 2 ONLY) -> re-enable scan (0x2042)
  const auto seq = cache.buildWakeReplay(true);
  CHECK(seq.size() == 2 + 2 + 5 * 4 + 1 + 2);   // 27 commands total

  CHECK(seq[0].opcode == BtLeContinuityCache::kOpLeSetExtAdvEnable && seq[0].params[0] == 0x00 && seq[0].params[1] == 0x00);
  CHECK(seq[1].opcode == BtLeContinuityCache::kOpLeSetExtScanEnable && seq[1].params[0] == 0x00);
  CHECK(seq[2].opcode == BtLeContinuityCache::kOpLeSetEventMask);
  CHECK(seq[3].opcode == BtLeContinuityCache::kOpLeSetRandomAddress);

  // Handle 0 config block at seq[4..7], verify assembled 7-byte payload in 0x2037
  CHECK(seq[4].opcode == BtLeContinuityCache::kOpLeSetExtAdvParams && seq[4].params[0] == 0);
  CHECK(seq[5].opcode == BtLeContinuityCache::kOpLeSetAdvSetRandomAddr && seq[5].params[0] == 0);
  CHECK(seq[6].opcode == BtLeContinuityCache::kOpLeSetExtAdvData && seq[6].params[0] == 0);
  CHECK(seq[6].params[1] == 0x03 && seq[6].params[3] == 7);   // reassembled complete data
  CHECK(seq[7].opcode == BtLeContinuityCache::kOpLeSetExtScanRspData && seq[7].params[0] == 0);

  // Scan params before enable phase
  CHECK(seq[24].opcode == BtLeContinuityCache::kOpLeSetExtScanParams);

  // Final re-enable phase
  CHECK(seq[25].opcode == BtLeContinuityCache::kOpLeSetExtAdvEnable);
  CHECK(seq[25].params[0] == 0x01 && seq[25].params[1] == 2);
  CHECK(seq[25].params[2] == 0 && seq[25].params[6] == 2);   // only handles 0 and 2!
  CHECK(seq[26].opcode == BtLeContinuityCache::kOpLeSetExtScanEnable && seq[26].params[0] == 0x01);

  // Global disable 0x2039 [0, 0] + scan disable [0, ...] -> Phase 3 must NOT re-enable either!
  auto c39GlobalOff = makeCmd(BtLeContinuityCache::kOpLeSetExtAdvEnable, {0x00, 0x00});
  auto c42Off = makeCmd(BtLeContinuityCache::kOpLeSetExtScanEnable, {0x00, 0x00, 0x00, 0x00, 0x00, 0x00});
  CHECK(cache.observeCommand(c39GlobalOff.data(), c39GlobalOff.size()));
  CHECK(cache.observeCommand(c42Off.data(), c42Off.size()));
  const auto seqDisabled = cache.buildWakeReplay(false);
  for (const auto &cmd : seqDisabled) {
    CHECK(cmd.opcode != BtLeContinuityCache::kOpLeSetExtAdvEnable);
    CHECK(cmd.opcode != BtLeContinuityCache::kOpLeSetExtScanEnable);
  }

  // Clear sets 0x203d & HCI_Reset 0x0c03
  auto c3d = makeCmd(BtLeContinuityCache::kOpLeClearAdvSets, {});
  CHECK(cache.observeCommand(c3d.data(), c3d.size()));
  CHECK(cache.activeExtSlotCount() == 0);

  auto cReset = makeCmd(BtLeContinuityCache::kOpReset, {});
  CHECK(cache.observeCommand(cReset.data(), cReset.size()));
  CHECK(cache.resets() == 1 && !cache.hasLeEventMask() && !cache.hasRandomAddress());
  CHECK(cache.buildWakeReplay(true).empty());
}

static void testFeatureUnlockGate()
{
  // Scenario A: Current piano Mac17,11 v13.19 state (BT Path A active, no AWDL/Keychain Continuity/HW Encode yet)
  PlatformState pianoNow;
  pianoNow.model = "Mac17,11";
  pianoNow.compatible = "K114cAP";
  pianoNow.hvVmmPresent = false;
  pianoNow.bluetoothInternal = true;
  pianoNow.bleExtAdvReady = true;
  pianoNow.builtInWifi = true;
  pianoNow.awdlReady = false;
  pianoNow.metalReady = true;
  pianoNow.hwEncodeReady = false;
  pianoNow.keychainContinuityReady = false;
  pianoNow.nightShiftCapable = false;

  const auto sidecarNow = FeatureUnlockGate::evaluate(ContinuityFeature::Sidecar, pianoNow);
  CHECK(sidecarNow.smbiosAllowed && !sidecarNow.runtimeReady);
  CHECK((sidecarNow.blockers & (kBlockerAwdl | kBlockerHwEncode | kBlockerKeychainIds)) ==
        (kBlockerAwdl | kBlockerHwEncode | kBlockerKeychainIds));
  CHECK((sidecarNow.blockers & (kBlockerModel | kBlockerVmm | kBlockerBluetoothInternal | kBlockerBleExtAdv)) == 0);

  const auto handoffNow = FeatureUnlockGate::evaluate(ContinuityFeature::Handoff, pianoNow);
  CHECK(handoffNow.smbiosAllowed && !handoffNow.runtimeReady && handoffNow.blockers == kBlockerKeychainIds);

  // Scenario B: Full ecosystem unlocked on Mac17,11
  PlatformState full = pianoNow;
  full.awdlReady = true;
  full.hwEncodeReady = true;
  full.keychainContinuityReady = true;
  full.nightShiftCapable = true;
  for (int f = 0; f <= 5; ++f) {
    const auto v = FeatureUnlockGate::evaluate(static_cast<ContinuityFeature>(f), full);
    CHECK(v.smbiosAllowed && v.runtimeReady && v.blockers == kBlockerNone);
  }

  // Scenario C: VirtualMac2,1 or hv_vmm_present=1 blocks SMBIOS gate
  PlatformState vmm = full;
  vmm.model = "VirtualMac2,1";
  vmm.compatible = "VMA2MACOSAP";
  vmm.hvVmmPresent = true;
  const auto vAirPlay = FeatureUnlockGate::evaluate(ContinuityFeature::AirPlayReceiver, vmm);
  CHECK(!vAirPlay.smbiosAllowed && !vAirPlay.runtimeReady);
  CHECK((vAirPlay.blockers & (kBlockerModel | kBlockerVmm)) == (kBlockerModel | kBlockerVmm));

  // Scenario D: Broken BT flags
  PlatformState badBt = full;
  badBt.bluetoothInternal = false;
  badBt.bleExtAdvReady = false;
  const auto vUc = FeatureUnlockGate::evaluate(ContinuityFeature::UniversalControl, badBt);
  CHECK(vUc.smbiosAllowed && !vUc.runtimeReady);
  CHECK((vUc.blockers & (kBlockerBluetoothInternal | kBlockerBleExtAdv)) ==
        (kBlockerBluetoothInternal | kBlockerBleExtAdv));
}

static std::vector<uint8_t> drainShimRxBytes(ErhaiBtHciShim &shim)
{
  std::vector<uint8_t> out;
  shim.drainRx([&](const uint8_t *buf, size_t len) -> size_t {
    out.insert(out.end(), buf, buf + len);
    return len;
  });
  return out;
}

static std::vector<uint8_t> pullShimTxFrame(ErhaiBtHciShim &shim, const std::vector<uint8_t> &h4Tx, int &actionOut)
{
  size_t pos = 0;
  actionOut = shim.pullFrame([&](uint8_t *dst, uint32_t max) -> uint32_t {
    const size_t rem = h4Tx.size() - pos;
    const size_t n = rem < max ? rem : size_t(max);
    if (n) std::memcpy(dst, h4Tx.data() + pos, n);
    pos += n;
    return uint32_t(n);
  });
  std::vector<uint8_t> out;
  if (actionOut == 1) {
    out.assign(shim.txBuf, shim.txBuf + shim.txHave);
    shim.consumeForwarded();
  }
  return out;
}

static void feedShimRx(ErhaiBtHciShim &shim, const std::vector<uint8_t> &raw, std::vector<uint8_t> &out)
{
  shim.forwardRealRx(raw.data(), raw.size(), [&](const uint8_t *buf, size_t len) -> size_t {
    out.insert(out.end(), buf, buf + len);
    return len;
  });
  auto injected = drainShimRxBytes(shim);
  out.insert(out.end(), injected.begin(), injected.end());
}

static void testErhaiBtHciShimAndContinuityBridge()
{
  ErhaiBtHciShim shim;
  shim.resetController();

  // 1. Broadcom/Apple VSC replies (0x85 chip ID, 0xfc79/0xfc5a/0xfc01/0xfc1c/0xfc1e/0xfc7e, 0x0c5a/0x0c5b, unknown)
  struct VscCase {
    std::vector<uint8_t> tx;
    uint8_t status;
    size_t rxLen;
    uint8_t extraByte7;
    bool checkExtra;
  };
  const std::vector<VscCase> vscs = {
      {{0x01, 0x79, 0xfc, 0x00}, 0x00, 13, ErhaiBtHciShim::kBcm4355ChipId, true},
      {{0x01, 0x5a, 0xfc, 0x00}, 0x00, 15, ErhaiBtHciShim::kBcm4355ChipId, true},
      {{0x01, 0x01, 0xfc, 0x06, 1, 2, 3, 4, 5, 6}, 0x00, 7, 0, false},
      {{0x01, 0x1c, 0xfc, 0x05, 1, 2, 3, 4, 5}, 0x00, 7, 0, false},
      {{0x01, 0x1e, 0xfc, 0x05, 1, 2, 3, 4, 5}, 0x00, 7, 0, false},
      {{0x01, 0x7e, 0xfc, 0x01, 0x01}, 0x00, 7, 0, false},
      {{0x01, 0x5a, 0x0c, 0x00}, 0x00, 8, 0x00, true},
      {{0x01, 0x5b, 0x0c, 0x01, 0x00}, 0x00, 7, 0, false},
      {{0x01, 0xff, 0xfc, 0x00}, 0x01, 7, 0, false},
  };
  for (const auto &vc : vscs) {
    int action = -1;
    auto fwd = pullShimTxFrame(shim, vc.tx, action);
    CHECK(action == 2 && fwd.empty());
    auto rx = drainShimRxBytes(shim);
    CHECK(rx.size() == vc.rxLen && rx[0] == 0x04 && rx[1] == 0x0e);
    CHECK(rx[4] == vc.tx[1] && rx[5] == vc.tx[2] && rx[6] == vc.status);
    if (vc.checkExtra) CHECK(rx[7] == vc.extraByte7);
  }
  CHECK(shim.vscCount == vscs.size());

  // 2. 0x1002 byte 18 |= 0x0c, 0x1005 SCO MTU learning, 0x2003 PAwR gating
  {
    std::vector<uint8_t> cmdMask(71, 0);
    cmdMask[0] = 0x04; cmdMask[1] = 0x0e; cmdMask[2] = 0x44;
    cmdMask[3] = 0x01; cmdMask[4] = 0x02; cmdMask[5] = 0x10; cmdMask[6] = 0x00;
    std::vector<uint8_t> out;
    feedShimRx(shim, cmdMask, out);
    CHECK(out.size() == cmdMask.size() && (out[25] & 0x0cu) == 0x0cu);

    const std::vector<uint8_t> bufSize = {0x04, 0x0e, 0x0b, 0x01, 0x05, 0x10, 0x00, 0x00, 0x04, 60, 10, 0, 10, 0};
    out.clear();
    feedShimRx(shim, bufSize, out);
    CHECK(shim.scoMtu == 60);

    // Oversized SCO TX (len = 61 > scoMtu = 60) must be dropped silently (action == 0)
    std::vector<uint8_t> bigSco(65, 0xaa);
    bigSco[0] = 0x03; bigSco[1] = 0x0c; bigSco[2] = 0x00; bigSco[3] = 61;
    int action = -1;
    (void)pullShimTxFrame(shim, bigSco, action);
    CHECK(action == 0);

    // 0x2003 WCN7860 BTFW.GANGES features (leFeatures[5] = 0x65 -> no PAwR bits 0x18)
    const std::vector<uint8_t> leFeatGanges = {
        0x04, 0x0e, 0x0c, 0x01, 0x03, 0x20, 0x00, 0xff, 0x09, 0x00, 0x00, 0x00, 0x65, 0x00, 0x00};
    out.clear();
    feedShimRx(shim, leFeatGanges, out);
    CHECK(shim.hasLeFeatures && shim.leFeatures[5] == 0x65);

    // Send 0x2001 with bit 40 set (params[5]=0x01): bit 40 stripped, bits 6 & 11 added -> 0x000000000000185f
    shim.enableLeReadyEvents = true;
    const std::vector<uint8_t> setMask = {0x01, 0x01, 0x20, 0x08, 0x1f, 0x10, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00};
    auto fwd = pullShimTxFrame(shim, setMask, action);
    CHECK(action == 1 && fwd.size() == 12 && fwd[4] == 0x5f && fwd[5] == 0x18 && fwd[9] == 0x00);
    CHECK(shim.lastLeMaskFrom == 0x000001000000101full && shim.lastLeMaskTo == 0x000000000000185full);

    // Also confirm bit 40 is still stripped even when enableLeReadyEvents == false
    shim.enableLeReadyEvents = false;
    fwd = pullShimTxFrame(shim, setMask, action);
    CHECK(action == 1 && fwd[4] == 0x1f && fwd[5] == 0x10 && fwd[9] == 0x00);

    // 0x2003 with PAwR support (leFeatures[5] = 0x18): preserve bit 40!
    const std::vector<uint8_t> leFeatPawr = {
        0x04, 0x0e, 0x0c, 0x01, 0x03, 0x20, 0x00, 0xff, 0x09, 0x00, 0x00, 0x00, 0x18, 0x00, 0x00};
    out.clear();
    feedShimRx(shim, leFeatPawr, out);
    shim.enableLeReadyEvents = true;
    fwd = pullShimTxFrame(shim, setMask, action);
    CHECK(action == 1 && fwd[4] == 0x5f && fwd[5] == 0x18 && fwd[9] == 0x01);

    // HCI_Reset resets learned features so PAwR bit 40 is stripped again
    const std::vector<uint8_t> resetCmd = {0x01, 0x03, 0x0c, 0x00};
    fwd = pullShimTxFrame(shim, resetCmd, action);
    CHECK(action == 1 && !shim.hasLeFeatures);
    fwd = pullShimTxFrame(shim, setMask, action);
    CHECK(action == 1 && fwd[9] == 0x00);
  }

  // 3. LE handle learning + PB=0b10 -> 0b00 + 0x3e/0x04 -> 0x07/0x0c injection + corrupt ACL RX recovery
  {
    shim.resetController();
    shim.enableLeReadyEvents = true;
    std::vector<uint8_t> out;

    // LE Connection Complete (0x3e/0x01, len=0x13 -> 22 B), handle 0x0041 + LE Read Remote Features Complete (0x3e/0x04, len=0x0c -> 15 B)
    const std::vector<uint8_t> leConnAndFeat = {
        0x04, 0x3e, 0x13, 0x01, 0x00, 0x41, 0x00, 0x00, 0x01, 1, 2, 3, 4, 5, 6, 0x18, 0, 0, 0, 0x2a, 0, 0,
        0x04, 0x3e, 0x0c, 0x04, 0x00, 0x41, 0x00, 0x20, 0x01, 0, 0, 0, 0, 0, 0};
    feedShimRx(shim, leConnAndFeat, out);
    CHECK(shim.isLeHandle(0x0041));
    // Expect real bytes (37 B) + 0x3e/0x07 (14 B) + 0x3e/0x0c (9 B)
    CHECK(out.size() == leConnAndFeat.size() + 14 + 9);
    const size_t base07 = leConnAndFeat.size();
    const size_t base0c = base07 + 14;
    if (out.size() >= base0c + 9) {
      CHECK(out[base07] == 0x04 && out[base07 + 1] == 0x3e && out[base07 + 3] == 0x07 && out[base07 + 4] == 0x41);
      CHECK(out[base0c] == 0x04 && out[base0c + 1] == 0x3e && out[base0c + 3] == 0x0c && out[base0c + 5] == 0x41);
    }

    // LE ACL TX PB=0b10 (0x20 in byte 2) -> rewritten to 0b00; BR/EDR handle 0x0002 untouched
    int action = -1;
    const std::vector<uint8_t> leAcl = {0x02, 0x41, 0x20, 0x02, 0x00, 0x12, 0x34};
    auto fwd = pullShimTxFrame(shim, leAcl, action);
    CHECK(action == 1 && fwd[2] == 0x00 && shim.leAclPbFixed == 1);

    const std::vector<uint8_t> classicAcl = {0x02, 0x02, 0x20, 0x02, 0x00, 0x56, 0x78};
    fwd = pullShimTxFrame(shim, classicAcl, action);
    CHECK(action == 1 && fwd[2] == 0x20 && shim.leAclPbFixed == 1);

    // Corrupt oversized ACL RX header (len=0xffff) resets rxFramer cleanly so next Disconnection Complete removes handle
    const std::vector<uint8_t> corruptThenDisc = {
        0x02, 0x41, 0x00, 0xff, 0xff,
        0x04, 0x05, 0x04, 0x00, 0x41, 0x00, 0x13};
    out.clear();
    feedShimRx(shim, corruptThenDisc, out);
    CHECK(!shim.isLeHandle(0x0041));
  }

  // 4. Continuity 0x004C ExtAdv TX + RX scan report bridge through ErhaiBtHciShim
  {
    shim.resetController();
    ContinuityPacketBuilder cb;
    NearbyInfoData ni{};
    ni.actionCode = 0x0A;
    ni.statusFlags = 0x05;
    ni.dataFlags = 0x18;
    CHECK(cb.appendNearbyInfo(ni));
    std::vector<uint8_t> advPayload;
    CHECK(cb.buildAdvFrame(advPayload, true, 0x1A, false, 0, kMaxExtAdvDataBytes));

    // Without 0x2035 on set 0, 0x2036 strips Own_Address_Type 0x01 -> 0x00; after 0x2035, keeps 0x01
    std::vector<uint8_t> p2036(25, 0);
    p2036[0] = 0; p2036[10] = 0x01;
    std::vector<uint8_t> tx36 = {0x01, 0x36, 0x20, 25};
    tx36.insert(tx36.end(), p2036.begin(), p2036.end());
    int action = -1;
    auto fwdNoRand = pullShimTxFrame(shim, tx36, action);
    CHECK(action == 1 && fwdNoRand[4 + 10] == 0x00);

    const std::vector<uint8_t> tx35 = {0x01, 0x35, 0x20, 7, 0, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0x52};
    (void)pullShimTxFrame(shim, tx35, action);
    auto fwdWithRand = pullShimTxFrame(shim, tx36, action);
    CHECK(action == 1 && fwdWithRand[4 + 10] == 0x01);

    // Feed LE Extended Advertising Report (0x3e/0x0d) carrying Apple 0x004C NearbyInfo through shim
    std::vector<uint8_t> rxRep = {0x04, 0x3e, 0, 0x0d, 1, 0x13, 0x00, 0x01, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0x52,
                                  0x01, 0x00, 0xff, static_cast<uint8_t>(int8_t(-62)), 0, 0, 0, 0, 0, 0, 0, 0,
                                  static_cast<uint8_t>(advPayload.size())};
    rxRep.insert(rxRep.end(), advPayload.begin(), advPayload.end());
    rxRep[2] = static_cast<uint8_t>(rxRep.size() - 3);
    std::vector<uint8_t> delivered;
    feedShimRx(shim, rxRep, delivered);
    CHECK(delivered == rxRep);

    const size_t dataOff = 27;
    std::vector<AppleContinuityPacket> pkts;
    uint8_t flags = 0;
    CHECK(findAndParseAppleMsdInAdvData(delivered.data() + dataOff, delivered.size() - dataOff, pkts, nullptr, &flags) ==
          ParseStatus::Ok);
    CHECK(flags == 0x1A && pkts.size() == 1);
    const ContinuityTlv *niTlv = pkts[0].findFirst(ContinuityType::NearbyInfo);
    NearbyInfoData niOut{};
    CHECK(niTlv != nullptr && niTlv->asNearbyInfo(niOut) && niOut.actionCode == 0x0A && niOut.dataFlags == 0x18);
  }
}

int main()
{
  testAllContinuityTlvsRoundTrip();
  testValidationAndRejectionCases();
  testBtLeContinuityCacheAndReplay();
  testFeatureUnlockGate();
  testErhaiBtHciShimAndContinuityBridge();
  if (gFailures) {
    std::printf("ble_continuity_host: %d failures\n", gFailures);
    return 1;
  }
  std::printf("ble_continuity_host: all passed\n");
  return 0;
}
