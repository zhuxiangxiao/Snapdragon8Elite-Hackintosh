// SPDX-License-Identifier: BSD-2-Clause-Patent
// Origin: https://github.com/breezeczz/UniXNU-caihong commit 53670d214535f8a69907c4aef3f140197b7024f6
// (package/PadBluetoothHciShim.inc).
// Copyright (c) 2026 breezeczz and yzddmr6.
//
// Kernel H4 compatibility shim between stock unmodified macOS 27.3 BlueTool / bluetoothd
// (transport-encoding = 3, POSIX UART /dev/cu.BLTH) and the Qualcomm WCN7860 controller:
//   - Complete H4 TX frame reassembly up to 2064 bytes so partial client writes on close
//     never reach WCN7860, full-MTU A2DP L2CAP/ACL frames stay intact, and unknown H4
//     indicators or oversized frames are drained and dropped without losing frame sync.
//   - Local Command Complete replies for Broadcom/Apple vendor commands (OGF 0x3f:
//     0xfc79/0xfc5a identify BCM4355 0x85, 0xfc01 acknowledges BD_ADDR, 0xfc1c/0xfc1e/0xfc7e
//     acknowledge Broadcom SCO/PCM/WBS setup so HFP proceeds to standard HCI SCO, remaining
//     0xfc00..0xffff return Unknown HCI Command 0x01) and Default Erroneous Data Reporting
//     (0x0c5a -> 0x00 disabled, 0x0c5b -> 0x00 success).
//   - Standard HCI sanitization: strips random Own_Address_Type bit 0 when no random address
//     has been programmed yet (Bluetooth Core Spec Vol 4 Part E 7.8.10/7.8.53/7.8.64; Linux
//     include/net/bluetooth/hci.h), clamps LE_Set_Scan_Enable booleans, and normalizes
//     Enhanced_Setup/Accept_Synchronous_Connection (0x043d/0x043e) Input/Output_Data_Path to
//     0x00 (HCI-over-UART) while preserving CVSD/mSBC coding formats.
//   - Continuous H4 RX stream framer across client sessions: sets Read_Local_Supported_Commands
//     (0x1002) byte 18 bits 2..3 (Linux net/bluetooth/hci_sync.c commands[18] & 0x0c) for
//     0x0c5a/0x0c5b, learns Read_Buffer_Size (0x1005) SCO MTU and LE_Read_Local_Supported_Features
//     (0x2003) capability bits, filters unsupported LE_Set_Event_Mask (0x2001) bits such as BT 5.4
//     PAwR bit 40, tracks active LE handles to normalize LE ACL TX PB=0b10 -> 0b00, and completes
//     passive BLE 5.0 0x3e/0x07 & 0x3e/0x0c link-ready events after 0x3e/0x04.
#pragma once
#include <stddef.h>
#include <stdint.h>

namespace pianobt {

struct PianoBtHciShim {
  static constexpr size_t kTxBufBytes = 2064;
  static constexpr size_t kRxBufBytes = 1024;
  // H4 wire frame bound: 1-byte H4 indicator + 4-byte ACL/ISO header + 2064-byte payload (1 + H4Decoder::kMax).
  static constexpr size_t kMaxRxFrameBytes = 5u + kTxBufBytes;
  static constexpr size_t kMaxLeHandles = 32;
  static constexpr uint8_t kBcm4355ChipId = 0x85;
  // BCM_20702B0 (0x49 -> bluetoothd chipset_enum 3, matching Snapdragon-Hackintosh X1EBtH4.c):
  // skips BCM_4377 Olympic VSCs (0xFCE2 VSCommandStall watchdog restarts). On real macOS 27.3
  // (26C5035r) bluetoothd, LeBroadcaster::stackDidStart() still initializes Broadcom MultiAdv
  // (0xFD48..0xFD4E), which this shim bridges cleanly onto standard BT HCI Legacy Advertising
  // (0x200A/0x2005/0x2006/0x2008/0x2009) alongside X1 0x2005 auto-injection for scan/connect.
  static constexpr uint8_t kBcm20702B0ChipId = 0x49;
  static constexpr size_t kMaxDeferredCmdBytes = 64;
  static constexpr uint8_t kMaxMultiAdvSlots = 8;

  struct MultiAdvSlot {
    bool allocated = false;
    bool enabled = false;
    uint8_t addrType = 0;
    uint8_t addr[6] = {};
    bool hasParams = false;
    uint16_t intMin = 0x00a0u;
    uint16_t intMax = 0x00f0u;
    uint8_t advType = 0x03u;  // ADV_NONCONN_IND default
    uint8_t chanMap = 0x07u;
    uint8_t filterPolicy = 0x00u;
    bool hasData = false;
    uint8_t advLen = 0;
    uint8_t advData[31] = {};
    bool hasScanRsp = false;
    uint8_t scanRspLen = 0;
    uint8_t scanRsp[31] = {};
    uint64_t enableSeq = 0;
  };

  enum MultiAdvStep : uint8_t {
    kMultiAdvIdle = 0,
    kMultiAdvDisable = 1,
    kMultiAdvSetRandAddr = 2,
    kMultiAdvSetParams = 3,
    kMultiAdvSetAdvData = 4,
    kMultiAdvSetScanRsp = 5,
    kMultiAdvEnable = 6,
  };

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
  uint64_t extAdvParamsCount = 0;
  uint64_t extAdvEnableCount = 0;
  uint64_t randAddrInjected = 0;
  uint64_t multiAdvCreated = 0;
  uint64_t multiAdvEnabled = 0;
  uint64_t multiAdvAirDropTx = 0;
  uint64_t legacyAdvCommits = 0;
  uint64_t legacyAdvErrors = 0;

  // X1EBtH4.c 0x2005 LE_Set_Random_Address auto-injection state (preserves Own_Address_Type=0x01
  // so AirDrop BLE Type 5 and Continuity RPAs transmit over air without 0x0C Command Disallowed).
  // Default Static Random Address (LSB-first; MSB top two bits = 11), preserved across resets.
  uint8_t fallbackRandAddr[6] = {0x03u, 0x00u, 0x45u, 0x31u, 0x58u, 0xc2u};
  bool suppressNext2005Cc = false;
  uint8_t deferredTxCmd[kMaxDeferredCmdBytes] = {};
  size_t deferredTxLen = 0;
  bool deferredTxReady = false;

  // Broadcom MultiAdv (0xFD48..0xFD4E) -> Legacy Advertising (0x2005..0x200A) bridge state.
  MultiAdvSlot multiAdvSlots[kMaxMultiAdvSlots] = {};
  MultiAdvSlot commitSlot = {};
  uint64_t multiAdvSeq = 0;
  bool multiAdvDirty = false;
  int8_t activeMultiAdvSlot = -1;
  int8_t pendingMultiAdvSlot = -1;
  bool commitUseRandAddr = false;
  bool commitIsAirDrop = false;
  bool legacyAdvOn = false;
  bool legacyScanRspSet = false;
  MultiAdvStep multiAdvStep = kMultiAdvIdle;
  uint16_t multiAdvWaitOp = 0;
  uint8_t hostCmdInFlight = 0;
  bool txIsInternal = false;

  // Small 7-byte header hold buffer used while awaiting an internal HCI Command Complete
  // (either X1 0x2005 auto-inject or MultiAdv legacy bridge step) so internal CCs are suppressed
  // across 1-byte UART splits and glued events without leaking to host or dropping host CCs.
  uint8_t rxHold[8] = {};
  uint8_t rxHoldLen = 0;
  uint8_t rxHoldPos = 0;
  bool rxHoldFlushing = false;
  bool rxHoldDropping = false;
  size_t rxHoldDropRem = 0;
  uint16_t rxHoldDropOp = 0;
  uint8_t rxHoldStatus = 0;

  void resetRandInjectState()
  {
    suppressNext2005Cc = false;
    deferredTxLen = 0;
    deferredTxReady = false;
    rxHoldLen = 0;
    rxHoldPos = 0;
    rxHoldFlushing = false;
    rxHoldDropping = false;
    rxHoldDropRem = 0;
    rxHoldDropOp = 0;
    rxHoldStatus = 0;
  }

  void resetMultiAdvState(bool clearControllerAdv)
  {
    for (uint8_t i = 0; i < kMaxMultiAdvSlots; ++i) multiAdvSlots[i] = MultiAdvSlot{};
    commitSlot = MultiAdvSlot{};
    multiAdvSeq = 0;
    multiAdvDirty = false;
    activeMultiAdvSlot = -1;
    pendingMultiAdvSlot = -1;
    commitUseRandAddr = false;
    commitIsAirDrop = false;
    multiAdvStep = kMultiAdvIdle;
    multiAdvWaitOp = 0;
    hostCmdInFlight = 0;
    txIsInternal = false;
    if (clearControllerAdv) {
      legacyAdvOn = false;
      legacyScanRspSet = false;
    }
  }

  // Discards client-scoped TX partial state and queued synthetic replies on /dev/cu.BLTH close
  // while keeping rxFramer synchronized with the controller's continuous UART byte stream.
  void resetSession()
  {
    txHave = 0;
    txNeed = 0;
    txDiscard = 0;
    txReady = false;
    rxHead = 0;
    rxLen = 0;
    resetRandInjectState();
    resetMultiAdvState(false);
  }

  void resetControllerState()
  {
    hasRandomAddress = false;
    hasLeFeatures = false;
    for (size_t i = 0; i < sizeof(leFeatures); ++i) leFeatures[i] = 0;
    scoMtu = 0;
    advSetRandomMask = 0;
    leHandleCount = 0;
    resetRandInjectState();
    resetMultiAdvState(true);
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

  // Linux include/net/bluetooth/hci.h struct hci_cp_enhanced_setup_sync_conn (0x043d, 59 B, base=0)
  // and hci_cp_enhanced_accept_sync_conn (0x043e, 63 B, base=4): force non-HCI/non-test data paths
  // to 0x00 (HCI Transport) and clear PCM/transport-unit fields per BT Core Spec Vol 4 Part E 7.1.45-7.1.46.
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

  // Offsets from Linux erhai-v0.12.2 include/net/bluetooth/hci.h:
  //   0x2006 hci_cp_le_set_adv_param.own_address_type (5, len 15)
  //   0x200b hci_cp_le_set_scan_param.own_address_type (5, len 7)
  //   0x200c hci_cp_le_set_scan_enable.{enable,filter_dup} (0..1, len 2)
  //   0x200d hci_cp_le_create_conn.own_address_type (12, len 25)
  //   0x2035 hci_cp_le_set_adv_set_rand_addr.handle (0, len 7)
  //   0x2036 hci_cp_le_set_ext_adv_params.own_addr_type (10, len 25)
  //   0x203c hci_cp_le_remove_adv_set.handle (0, len 1)
  //   0x2041 hci_cp_le_set_ext_scan_params.own_addr_type (0, len >= 3)
  //   0x2043 hci_cp_le_ext_create_conn.own_addr_type (1, len >= 10)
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
      // Clear bit 40 (LE Enhanced Connection Complete [v2], BT 5.4 PAwR) unless 0x2003
      // reported PAwR advertiser/scanner support (leFeatures[5] bits 3..4 = 0x18).
      // On WCN7860 BTFW.GANGES.2.0.0-00343 (leFeatures[5] = 0x65), setting bit 40 makes the
      // controller silently emit zero Controller->Host LE ACL RX frames over UART.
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
      // Bluetooth Core Spec v5.4 Vol 4 Part E 7.8.52-7.8.53: 0x2036 creates/configures the
      // advertising set BEFORE 0x2035 assigns its per-set RPA; preserve Own_Address_Type=0x01/0x03.
      ++extAdvParamsCount;
    } else if (opcode == 0x2039u && plen >= 2u) {
      if (params[0] == 0x01u) ++extAdvEnableCount;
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
    // bluetoothd ReadRemoteUsedFeaturesCB parks LE links indefinitely in
    // LE_READY_WAIT_FOR_LENGTH / LE_READY_WAIT_FOR_PHY when remote features set DLE (feat0 & 0x20)
    // or 2M PHY (feat1 & 0x01) without 0x3e/0x07 or 0x3e/0x0c (#123 passive peers).
    if ((m[4] & 0x20u) != 0u && (!hasLeFeatures || (leFeatures[0] & 0x20u) != 0u) &&
        (leHandleReadySeen[idx] & 0x01u) == 0u) {
      const uint8_t lenEv[14] = {
          0x04u, 0x3eu, 0x0bu, 0x07u, lo, hi,
          0x1bu, 0x00u, 0x48u, 0x01u,  // MaxTxOctets = 27, MaxTxTime = 0x0148 (328 us)
          0x1bu, 0x00u, 0x48u, 0x01u,  // MaxRxOctets = 27, MaxRxTime = 0x0148 (328 us)
      };
      if (enqueueRx(lenEv, sizeof(lenEv))) leHandleReadySeen[idx] |= 0x01u;
    }
    if ((m[5] & 0x01u) != 0u && (!hasLeFeatures || (leFeatures[1] & 0x09u) != 0u) &&
        (leHandleReadySeen[idx] & 0x02u) == 0u) {
      const uint8_t phyEv[9] = {
          0x04u, 0x3eu, 0x06u, 0x0cu, 0x00u, lo, hi,
          0x01u, 0x01u,  // TX_PHY = 1M, RX_PHY = 1M
      };
      if (enqueueRx(phyEv, sizeof(phyEv))) leHandleReadySeen[idx] |= 0x02u;
    }
  }

  // Tracks active LE handles, local LE features (0x2003), SCO MTU (0x1005), and LE link-ready events
  // across trial/commit passes (state mutates only when self != nullptr; trial sets stopAfterFrame at 0x3e/0x04).
  // When a corrupt ACL/ISO RX header exceeds kMaxRxFrameBytes, immediately reset RxFramer rather than
  // swallowing up to 65 KiB so subsequent connection/disconnection events stay framed.
  static uint8_t filterRxByte(RxFramer &f, uint8_t b, PianoBtHciShim *self = nullptr)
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
      if (self && f.hdr[1] == 0x0eu && f.hdr[2] >= 4u) {
        const uint16_t ccOp = uint16_t(f.hdr[4]) | (uint16_t(f.hdr[5]) << 8);
        if (ccOp != 0x0000u && self->hostCmdInFlight > 0u) --self->hostCmdInFlight;
      } else if (self && f.hdr[1] == 0x0fu && f.hdr[2] >= 4u) {
        const uint16_t csOp = uint16_t(f.hdr[5]) | (uint16_t(b) << 8);
        if (csOp != 0x0000u && self->hostCmdInFlight > 0u) --self->hostCmdInFlight;
      }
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

  bool awaitingInternalCc() const { return suppressNext2005Cc || multiAdvWaitOp != 0u; }
  uint16_t expectedInternalCcOp() const { return suppressNext2005Cc ? 0x2005u : multiAdvWaitOp; }

  static bool isValidLeRandomAddr(const uint8_t a[6])
  {
    const uint8_t top2 = uint8_t(a[5] >> 6);
    if (top2 == 0x02u) return false;  // RFU per BT Core Spec v5.4 Vol 6 Part B 1.3.2
    if (top2 == 0x01u) {
      // Resolvable Private Address: prand (bits 45..24) must not be all 0s or all 1s.
      const uint8_t hi = uint8_t(a[5] & 0x3fu);
      const bool allZero = (a[3] == 0x00u && a[4] == 0x00u && hi == 0x00u);
      const bool allOne = (a[3] == 0xffu && a[4] == 0xffu && hi == 0x3fu);
      return !allZero && !allOne;
    }
    // Static Random (11) or Non-Resolvable Private (00): random 46 bits not all 0s or all 1s.
    const uint8_t hi = uint8_t(a[5] & 0x3fu);
    const bool allZero = (a[0] == 0x00u && a[1] == 0x00u && a[2] == 0x00u &&
                          a[3] == 0x00u && a[4] == 0x00u && hi == 0x00u);
    const bool allOne = (a[0] == 0xffu && a[1] == 0xffu && a[2] == 0xffu &&
                         a[3] == 0xffu && a[4] == 0xffu && hi == 0x3fu);
    return !allZero && !allOne;
  }

  // Returns priority tier for legacy single-advertiser arbitration:
  //   3 (Tier 1, highest): Apple Continuity AirDrop (0xFF 4C 00 sub-type 0x05)
  //   2 (Tier 2): Apple Continuity NearbyInfo (0x10), AirPlay (0x09/0x0A), Handoff (0x0C), NearbyAction (0x0F)
  //   1 (Tier 3): Any other enabled BLE advertisement
  static uint8_t continuityPriorityTier(const uint8_t *data, uint8_t len)
  {
    uint8_t best = 1u;
    size_t off = 0;
    while (off < len) {
      const uint8_t adLen = data[off];
      if (adLen == 0u || off + 1u + size_t(adLen) > len) break;
      const uint8_t adType = data[off + 1u];
      if (adType == 0xffu && adLen >= 5u && data[off + 2u] == 0x4cu && data[off + 3u] == 0x00u) {
        size_t p = off + 4u;
        const size_t end = off + 1u + size_t(adLen);
        while (p + 2u <= end) {
          const uint8_t subType = data[p];
          const uint8_t subLen = data[p + 1u];
          if (subType == 0x05u) return 3u;
          if (subType == 0x10u || subType == 0x09u || subType == 0x0au ||
              subType == 0x0cu || subType == 0x0fu) {
            if (best < 2u) best = 2u;
          }
          if (size_t(subLen) + 2u > end - p) break;
          p += size_t(subLen) + 2u;
        }
      }
      off += 1u + size_t(adLen);
    }
    return best;
  }

  int8_t selectBestMultiAdvSlot(bool &isAirDropOut) const
  {
    int8_t bestIdx = -1;
    uint8_t bestTier = 0;
    uint64_t bestSeq = 0;
    for (uint8_t i = 0; i < kMaxMultiAdvSlots; ++i) {
      const MultiAdvSlot &s = multiAdvSlots[i];
      if (!s.allocated || !s.enabled) continue;
      const uint8_t tier = continuityPriorityTier(s.advData, s.advLen);
      if (bestIdx < 0 || tier > bestTier || (tier == bestTier && s.enableSeq > bestSeq)) {
        bestIdx = int8_t(i);
        bestTier = tier;
        bestSeq = s.enableSeq;
      }
    }
    isAirDropOut = (bestTier == 3u);
    return bestIdx;
  }

  void beginMultiAdvCommit()
  {
    multiAdvDirty = false;
    bool isAirDrop = false;
    const int8_t best = selectBestMultiAdvSlot(isAirDrop);
    if (best < 0) {
      if (!legacyAdvOn) {
        activeMultiAdvSlot = -1;
        multiAdvStep = kMultiAdvIdle;
        return;
      }
      pendingMultiAdvSlot = -1;
      commitIsAirDrop = false;
      commitUseRandAddr = false;
      multiAdvStep = kMultiAdvDisable;
      return;
    }
    pendingMultiAdvSlot = best;
    commitSlot = multiAdvSlots[best];
    commitIsAirDrop = isAirDrop;
    if (commitSlot.addrType == 0x01u) {
      if (isValidLeRandomAddr(commitSlot.addr)) {
        commitUseRandAddr = true;
      } else if (isValidLeRandomAddr(fallbackRandAddr)) {
        for (size_t i = 0; i < 6u; ++i) commitSlot.addr[i] = fallbackRandAddr[i];
        commitUseRandAddr = true;
      } else {
        commitUseRandAddr = false;
      }
    } else {
      commitUseRandAddr = false;
    }
    multiAdvStep = kMultiAdvDisable;
  }

  bool emitNextMultiAdvCmd()
  {
    if (multiAdvStep == kMultiAdvIdle) {
      if (!multiAdvDirty) return false;
      beginMultiAdvCommit();
      if (multiAdvStep == kMultiAdvIdle) return false;
    }
    txBuf[0] = 0x01u;
    switch (multiAdvStep) {
    case kMultiAdvDisable:
      txBuf[1] = 0x0au;
      txBuf[2] = 0x20u;
      txBuf[3] = 0x01u;
      txBuf[4] = 0x00u;
      txHave = 5u;
      multiAdvWaitOp = 0x200au;
      break;
    case kMultiAdvSetRandAddr:
      txBuf[1] = 0x05u;
      txBuf[2] = 0x20u;
      txBuf[3] = 0x06u;
      for (size_t i = 0; i < 6u; ++i) txBuf[4u + i] = commitSlot.addr[i];
      txHave = 10u;
      multiAdvWaitOp = 0x2005u;
      break;
    case kMultiAdvSetParams: {
      txBuf[1] = 0x06u;
      txBuf[2] = 0x20u;
      txBuf[3] = 0x0fu;
      uint16_t imin = commitSlot.intMin;
      uint16_t imax = commitSlot.intMax;
      if (imin < 0x0020u) imin = 0x0020u;
      if (imin > 0x4000u) imin = 0x4000u;
      if (imax < imin) imax = imin;
      if (imax > 0x4000u) imax = 0x4000u;
      uint8_t atype = commitSlot.advType;
      if (atype == 0x01u) atype = 0x00u;  // No peer address in 0xFD4A -> ADV_IND
      else if (atype > 0x03u) atype = 0x03u;
      const uint8_t cmap = (commitSlot.chanMap & 0x07u) ? uint8_t(commitSlot.chanMap & 0x07u) : 0x07u;
      const uint8_t fpol = (commitSlot.filterPolicy <= 0x03u) ? commitSlot.filterPolicy : 0x00u;
      txBuf[4] = uint8_t(imin & 0xffu);
      txBuf[5] = uint8_t((imin >> 8) & 0xffu);
      txBuf[6] = uint8_t(imax & 0xffu);
      txBuf[7] = uint8_t((imax >> 8) & 0xffu);
      txBuf[8] = atype;
      txBuf[9] = commitUseRandAddr ? 0x01u : 0x00u;
      txBuf[10] = 0x00u;  // Peer_Address_Type
      for (size_t i = 0; i < 6u; ++i) txBuf[11u + i] = 0x00u;
      txBuf[17] = cmap;
      txBuf[18] = fpol;
      txHave = 19u;
      multiAdvWaitOp = 0x2006u;
      break;
    }
    case kMultiAdvSetAdvData: {
      txBuf[1] = 0x08u;
      txBuf[2] = 0x20u;
      txBuf[3] = 0x20u;
      const uint8_t dlen = commitSlot.advLen <= 31u ? commitSlot.advLen : 31u;
      txBuf[4] = dlen;
      for (size_t i = 0; i < 31u; ++i) txBuf[5u + i] = (i < dlen) ? commitSlot.advData[i] : 0x00u;
      txHave = 36u;
      multiAdvWaitOp = 0x2008u;
      break;
    }
    case kMultiAdvSetScanRsp: {
      txBuf[1] = 0x09u;
      txBuf[2] = 0x20u;
      txBuf[3] = 0x20u;
      const uint8_t slen = commitSlot.scanRspLen <= 31u ? commitSlot.scanRspLen : 31u;
      txBuf[4] = slen;
      for (size_t i = 0; i < 31u; ++i) txBuf[5u + i] = (i < slen) ? commitSlot.scanRsp[i] : 0x00u;
      txHave = 36u;
      multiAdvWaitOp = 0x2009u;
      break;
    }
    case kMultiAdvEnable:
      txBuf[1] = 0x0au;
      txBuf[2] = 0x20u;
      txBuf[3] = 0x01u;
      txBuf[4] = 0x01u;
      txHave = 5u;
      multiAdvWaitOp = 0x200au;
      break;
    default:
      multiAdvStep = kMultiAdvIdle;
      return false;
    }
    txNeed = txHave;
    txIsInternal = true;
    sawLeMaskThisFrame = false;
    txReady = true;
    return true;
  }

  void onMultiAdvCcComplete(uint16_t op, uint8_t status)
  {
    if (multiAdvWaitOp != op) return;
    multiAdvWaitOp = 0;
    switch (multiAdvStep) {
    case kMultiAdvDisable:
      legacyAdvOn = false;
      // 0x0C (Command Disallowed) means advertising was already disabled on controller — benign!
      if (status != 0x00u && status != 0x0cu) ++legacyAdvErrors;
      if (pendingMultiAdvSlot < 0) {
        activeMultiAdvSlot = -1;
        multiAdvStep = kMultiAdvIdle;
        ++legacyAdvCommits;
      } else {
        multiAdvStep = commitUseRandAddr ? kMultiAdvSetRandAddr : kMultiAdvSetParams;
      }
      break;
    case kMultiAdvSetRandAddr:
      if (status == 0x00u) {
        hasRandomAddress = true;
      } else {
        // Fallback to Public Own_Address_Type=0x00 so 0x200A(1) still transmits cleanly.
        ++legacyAdvErrors;
        commitUseRandAddr = false;
      }
      multiAdvStep = kMultiAdvSetParams;
      break;
    case kMultiAdvSetParams:
      if (status != 0x00u) ++legacyAdvErrors;
      multiAdvStep = kMultiAdvSetAdvData;
      break;
    case kMultiAdvSetAdvData:
      if (status != 0x00u) ++legacyAdvErrors;
      multiAdvStep = (commitSlot.hasScanRsp || legacyScanRspSet) ? kMultiAdvSetScanRsp : kMultiAdvEnable;
      break;
    case kMultiAdvSetScanRsp:
      if (status == 0x00u) legacyScanRspSet = (commitSlot.scanRspLen > 0u);
      else ++legacyAdvErrors;
      multiAdvStep = kMultiAdvEnable;
      break;
    case kMultiAdvEnable:
      if (status == 0x00u) {
        legacyAdvOn = true;
        activeMultiAdvSlot = pendingMultiAdvSlot;
        ++legacyAdvCommits;
        if (commitIsAirDrop) ++multiAdvAirDropTx;
      } else {
        legacyAdvOn = false;
        ++legacyAdvErrors;
      }
      multiAdvStep = kMultiAdvIdle;
      break;
    default:
      multiAdvStep = kMultiAdvIdle;
      break;
    }
  }

  void onInternalCcComplete(uint16_t op, uint8_t status)
  {
    if (suppressNext2005Cc && op == 0x2005u) {
      onInjected2005Complete(status);
    } else if (multiAdvWaitOp == op) {
      onMultiAdvCcComplete(op, status);
    }
  }

  static bool cmdRequiresRandomAddr(uint16_t opcode, uint8_t plen, const uint8_t *params)
  {
    if (opcode == 0x200bu && plen == 7u && (params[5] == 0x01u || params[5] == 0x03u)) return true;
    if (opcode == 0x2006u && plen == 15u && (params[5] == 0x01u || params[5] == 0x03u)) return true;
    if (opcode == 0x200du && plen == 25u && (params[12] == 0x01u || params[12] == 0x03u)) return true;
    if (opcode == 0x2041u && plen >= 3u && (params[0] == 0x01u || params[0] == 0x03u)) return true;
    if (opcode == 0x2043u && plen >= 10u && (params[1] == 0x01u || params[1] == 0x03u)) return true;
    return false;
  }

  void onInjected2005Complete(uint8_t status)
  {
    suppressNext2005Cc = false;
    hasRandomAddress = (status == 0x00u);
    if (deferredTxLen >= 4u && deferredTxCmd[0] == 0x01u) {
      // Defensive fallback: if controller unexpectedly rejected 0x2005, strip random own_addr bit
      // on the deferred command so it still succeeds with Public address instead of 0x0C.
      if (!hasRandomAddress) {
        const uint16_t op = uint16_t(deferredTxCmd[1]) | (uint16_t(deferredTxCmd[2]) << 8);
        sanitizeStandardCmd(op, deferredTxCmd + 4, deferredTxCmd[3]);
      }
      deferredTxReady = true;
    } else {
      deferredTxLen = 0;
      deferredTxReady = false;
    }
  }

  template <class Deliver>
  size_t forwardRealRx(const uint8_t *p, size_t n, Deliver &&deliver)
  {
    size_t totalAccepted = 0;
    for (;;) {
      if (rxHoldFlushing) {
        uint8_t tmp[8];
        const size_t avail = size_t(rxHoldLen - rxHoldPos);
        RxFramer trial = rxFramer;
        trial.stopAfterFrame = false;
        for (size_t i = 0; i < avail; ++i)
          tmp[i] = filterRxByte(trial, rxHold[rxHoldPos + i]);
        const size_t took = deliver(tmp, avail);
        for (size_t i = 0; i < took; ++i)
          (void)filterRxByte(rxFramer, rxHold[rxHoldPos + i], this);
        rxHoldPos = uint8_t(rxHoldPos + took);
        if (rxHoldPos < rxHoldLen) break;
        rxHoldLen = 0;
        rxHoldPos = 0;
        rxHoldFlushing = false;
        continue;
      }
      if (totalAccepted >= n) break;
      if (rxHoldDropping) {
        const size_t avail = n - totalAccepted;
        const size_t take = avail < rxHoldDropRem ? avail : rxHoldDropRem;
        totalAccepted += take;
        rxHoldDropRem -= take;
        if (rxHoldDropRem == 0u) {
          rxHoldDropping = false;
          const uint16_t doneOp = rxHoldDropOp;
          const uint8_t doneSt = rxHoldStatus;
          rxHoldDropOp = 0;
          onInternalCcComplete(doneOp, doneSt);
        }
        continue;
      }
      if (rxLen != 0 && rxFramer.pos == 0) break;

      if (rxFramer.pos == 0 && (awaitingInternalCc() || rxHoldLen != 0u)) {
        if (rxHoldLen == 0u && p[totalAccepted] != 0x04u) {
          // Non-event packet (ACL/SCO/ISO): forward normally without holding.
        } else {
          while (totalAccepted < n && rxHoldLen < 7u) {
            rxHold[rxHoldLen++] = p[totalAccepted++];
            if (rxHoldLen == 2u && rxHold[1] != 0x0eu) {
              rxHoldFlushing = true;
              rxHoldPos = 0;
              break;
            }
            if (rxHoldLen == 3u && rxHold[2] < 4u) {
              rxHoldFlushing = true;
              rxHoldPos = 0;
              break;
            }
          }
          if (rxHoldFlushing) continue;
          if (rxHoldLen < 7u) break;
          const uint16_t op = uint16_t(rxHold[4]) | (uint16_t(rxHold[5]) << 8);
          const uint8_t st = rxHold[6];
          if (awaitingInternalCc() && op == expectedInternalCcOp()) {
            const size_t rem = (3u + size_t(rxHold[2])) - 7u;
            rxHoldLen = 0;
            if (rem == 0u) {
              onInternalCcComplete(op, st);
            } else {
              rxHoldDropping = true;
              rxHoldDropRem = rem;
              rxHoldDropOp = op;
              rxHoldStatus = st;
            }
            continue;
          }
          rxHoldFlushing = true;
          rxHoldPos = 0;
          continue;
        }
      }

      uint8_t tmp[256];
      const size_t rem = n - totalAccepted;
      const size_t limit = rem < sizeof(tmp) ? rem : sizeof(tmp);
      size_t chunk = limit;
      RxFramer trial = rxFramer;
      trial.stopAfterFrame = false;
      for (size_t i = 0; i < limit; ++i) {
        tmp[i] = filterRxByte(trial, p[totalAccepted + i]);
        if (trial.stopAfterFrame || (rxLen != 0 && trial.pos == 0) ||
            (awaitingInternalCc() && trial.pos == 0)) {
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
      ev[7] = 0x00u;  // Erroneous Data Reporting disabled on WCN7860
      evLen = 8u;
      break;
    case 0x0c5bu:
    case 0xfc01u:
      ev[2] = 4u;
      evLen = 7u;
      break;
    case 0xfc1cu:  // Broadcom Write_SCO_PCM_INT_Param (Linux drivers/bluetooth/btbcm.c, 5 B)
    case 0xfc1eu:  // Broadcom Write_PCM_Data_Format_Param (CYW43xx / Android libbt-vendor, 5 B)
      ev[2] = 4u;
      if (plen != 5u) ev[6] = 0x12u;  // Invalid HCI Command Parameters
      evLen = 7u;
      break;
    case 0xfc7eu:  // Broadcom Enable_WBS (CYW43xx / Android libbt-vendor, 1..3 B)
      ev[2] = 4u;
      if (plen < 1u || plen > 3u) ev[6] = 0x12u;
      evLen = 7u;
      break;
    case 0xfc79u:
      // Exact Snapdragon-Hackintosh X1EBtH4.c kFc79Payload: chip_id=0x49 (BCM_20702B0, chipset=3),
      // target_id=0x00, build_base=0x0001 (LE), build_num=0x0001 (LE).
      ev[2] = 10u;
      ev[7] = kBcm20702B0ChipId;
      ev[8] = 0x00u;
      ev[9] = 0x01u;
      ev[10] = 0x00u;
      ev[11] = 0x01u;
      ev[12] = 0x00u;
      evLen = 13u;
      break;
    case 0xfd48u: {
      // macOS 27.3 bluetoothd _BCM_CreateMultipleAdvInstance (0x1001bfbb4):
      // plen=7: [0]=addrType (0=public, 1=random), [1..6]=addr[6] (HCI LE order via 0x100287d10).
      // _BCM_CreateMultiAdvInstParser (0x1001b51ac) reads 1-byte 1-based inst_id after status=0.
      if (kRxBufBytes - rxLen < 8u) return false;
      ev[2] = 5u;
      evLen = 8u;
      if (plen < 7u) {
        ev[6] = 0x12u;
        ev[7] = 0x00u;
        break;
      }
      int8_t freeIdx = -1;
      for (uint8_t i = 0; i < kMaxMultiAdvSlots; ++i) {
        if (!multiAdvSlots[i].allocated) {
          freeIdx = int8_t(i);
          break;
        }
      }
      if (freeIdx < 0) {
        ev[6] = 0x07u;  // Memory Capacity Exceeded
        ev[7] = 0x00u;
        break;
      }
      MultiAdvSlot &slot = multiAdvSlots[freeIdx];
      slot = MultiAdvSlot{};
      slot.allocated = true;
      slot.addrType = uint8_t(txBuf[4] & 0x01u);
      for (size_t i = 0; i < 6u; ++i) slot.addr[i] = txBuf[5u + i];
      if (slot.addrType == 0x01u && isValidLeRandomAddr(slot.addr)) {
        for (size_t i = 0; i < 6u; ++i) fallbackRandAddr[i] = slot.addr[i];
      }
      ev[6] = 0x00u;
      ev[7] = uint8_t(freeIdx + 1);
      ++multiAdvCreated;
      break;
    }
    case 0xfd49u: {
      // _BCM_RemoveMultipleAdvInstance (0x1001bfd1c): plen=1: [0]=handle (1..8).
      if (kRxBufBytes - rxLen < 7u) return false;
      ev[2] = 4u;
      evLen = 7u;
      if (plen < 1u || txBuf[4] < 1u || txBuf[4] > kMaxMultiAdvSlots ||
          !multiAdvSlots[txBuf[4] - 1u].allocated) {
        ev[6] = 0x12u;
        break;
      }
      const uint8_t idx = uint8_t(txBuf[4] - 1u);
      const bool wasEnabled = multiAdvSlots[idx].enabled;
      multiAdvSlots[idx] = MultiAdvSlot{};
      if (wasEnabled || activeMultiAdvSlot == int8_t(idx)) multiAdvDirty = true;
      break;
    }
    case 0xfd4au: {
      // _BCM_SetMultipleAdvInstanceParams (0x1001bfdf4, caller 0x10022739c):
      // plen=8: [0]=handle, [1..2]=intMin(LE16), [3..4]=intMax(LE16), [5]=advType, [6]=chanMap, [7]=filterPolicy.
      if (kRxBufBytes - rxLen < 7u) return false;
      ev[2] = 4u;
      evLen = 7u;
      if (plen < 8u || txBuf[4] < 1u || txBuf[4] > kMaxMultiAdvSlots ||
          !multiAdvSlots[txBuf[4] - 1u].allocated) {
        ev[6] = 0x12u;
        break;
      }
      MultiAdvSlot &slot = multiAdvSlots[txBuf[4] - 1u];
      slot.intMin = uint16_t(txBuf[5]) | (uint16_t(txBuf[6]) << 8);
      slot.intMax = uint16_t(txBuf[7]) | (uint16_t(txBuf[8]) << 8);
      slot.advType = txBuf[9];
      slot.chanMap = txBuf[10];
      slot.filterPolicy = txBuf[11];
      slot.hasParams = true;
      if (slot.enabled) multiAdvDirty = true;
      break;
    }
    case 0xfd4bu: {
      // _BCM_SetMultipleAdvInstanceData (0x1001c0188):
      // plen=33 (min 2): [0]=handle, [1]=len (<=31), [2..32]=data[31].
      if (kRxBufBytes - rxLen < 7u) return false;
      ev[2] = 4u;
      evLen = 7u;
      if (plen < 2u || txBuf[4] < 1u || txBuf[4] > kMaxMultiAdvSlots ||
          !multiAdvSlots[txBuf[4] - 1u].allocated) {
        ev[6] = 0x12u;
        break;
      }
      MultiAdvSlot &slot = multiAdvSlots[txBuf[4] - 1u];
      const uint8_t avail = uint8_t(plen - 2u);
      uint8_t dlen = txBuf[5];
      if (dlen > 31u) dlen = 31u;
      if (dlen > avail) dlen = avail;
      slot.advLen = dlen;
      for (size_t i = 0; i < 31u; ++i) slot.advData[i] = (i < dlen) ? txBuf[6u + i] : 0x00u;
      slot.hasData = true;
      if (slot.enabled) multiAdvDirty = true;
      break;
    }
    case 0xfd4cu: {
      // _BCM_SetMultipleScanRspInstanceData (0x1001c039c):
      // plen=33 (min 2): [0]=handle, [1]=len (<=31), [2..32]=data[31].
      if (kRxBufBytes - rxLen < 7u) return false;
      ev[2] = 4u;
      evLen = 7u;
      if (plen < 2u || txBuf[4] < 1u || txBuf[4] > kMaxMultiAdvSlots ||
          !multiAdvSlots[txBuf[4] - 1u].allocated) {
        ev[6] = 0x12u;
        break;
      }
      MultiAdvSlot &slot = multiAdvSlots[txBuf[4] - 1u];
      const uint8_t avail = uint8_t(plen - 2u);
      uint8_t slen = txBuf[5];
      if (slen > 31u) slen = 31u;
      if (slen > avail) slen = avail;
      slot.scanRspLen = slen;
      for (size_t i = 0; i < 31u; ++i) slot.scanRsp[i] = (i < slen) ? txBuf[6u + i] : 0x00u;
      slot.hasScanRsp = (slen > 0u);
      if (slot.enabled) multiAdvDirty = true;
      break;
    }
    case 0xfd4du: {
      // _BCM_SetMultipleAdvInstanceEnable (0x1001c05b0):
      // plen=7 (min 2): [0]=handle, [1]=enable (0/1), [2..5]=timeout(LE32), [6]=flag.
      if (kRxBufBytes - rxLen < 7u) return false;
      ev[2] = 4u;
      evLen = 7u;
      if (plen < 2u || txBuf[4] < 1u || txBuf[4] > kMaxMultiAdvSlots ||
          !multiAdvSlots[txBuf[4] - 1u].allocated) {
        ev[6] = 0x12u;
        break;
      }
      MultiAdvSlot &slot = multiAdvSlots[txBuf[4] - 1u];
      const bool en = (txBuf[5] != 0u);
      slot.enabled = en;
      if (en) {
        slot.enableSeq = ++multiAdvSeq;
        ++multiAdvEnabled;
      }
      multiAdvDirty = true;
      break;
    }
    case 0xfd4eu: {
      // _BCM_UpdateMultipleAdvInstanceAddress (0x1001c0850):
      // plen=8: [0]=handle, [1]=addrType (0/1), [2..7]=addr[6] (HCI LE order via 0x100287d10).
      if (kRxBufBytes - rxLen < 7u) return false;
      ev[2] = 4u;
      evLen = 7u;
      if (plen < 8u || txBuf[4] < 1u || txBuf[4] > kMaxMultiAdvSlots ||
          !multiAdvSlots[txBuf[4] - 1u].allocated) {
        ev[6] = 0x12u;
        break;
      }
      MultiAdvSlot &slot = multiAdvSlots[txBuf[4] - 1u];
      slot.addrType = uint8_t(txBuf[5] & 0x01u);
      for (size_t i = 0; i < 6u; ++i) slot.addr[i] = txBuf[6u + i];
      if (slot.addrType == 0x01u && isValidLeRandomAddr(slot.addr)) {
        for (size_t i = 0; i < 6u; ++i) fallbackRandAddr[i] = slot.addr[i];
      }
      if (slot.enabled) multiAdvDirty = true;
      break;
    }
    default:
      ev[6] = 0x01u;  // Unknown HCI Command (covers 0xFC5A and all remaining OGF 0x3F VSCs)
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

  // Pulls bytes from the host TX FIFO into one complete H4 frame:
  //   0 = FIFO empty or incomplete frame (or oversized payload still draining),
  //   1 = forward txBuf[0..txHave) to WCN7860,
  //   2 = intercepted VSC / Erroneous Data Reporting command (reply queued in rxBuf).
  template <class Take>
  int pullFrame(Take &&take)
  {
    if (txReady) return 1;
    if (awaitingInternalCc()) return 0;
    if (deferredTxReady && deferredTxLen > 0u && deferredTxLen <= kMaxDeferredCmdBytes) {
      for (size_t i = 0; i < deferredTxLen; ++i) txBuf[i] = deferredTxCmd[i];
      txHave = deferredTxLen;
      txNeed = deferredTxLen;
      deferredTxLen = 0;
      deferredTxReady = false;
      txIsInternal = false;
      sawLeMaskThisFrame = false;
      txReady = true;
      return 1;
    }
    // If a MultiAdv legacy commit is already in progress (advertising was disabled for reprogram),
    // finish its remaining steps before pulling new host frames once no host command is in flight.
    if (hostCmdInFlight == 0u && multiAdvStep != kMultiAdvIdle && txHave == 0u && txDiscard == 0u) {
      if (emitNextMultiAdvCmd()) return 1;
    }
    for (;;) {
      while (txDiscard > 0) {
        const uint32_t want = txDiscard < kTxBufBytes ? uint32_t(txDiscard) : uint32_t(kTxBufBytes);
        const size_t got = take(txBuf, want);
        txDiscard -= got;
        if (got < want) return 0;
      }
      if (txHave == 0) {
        uint8_t type = 0;
        if (!take(&type, 1u)) {
          // Host TX FIFO is quiescent: coalesce any pending MultiAdv state into legacy HCI commit
          // once no host HCI command is in flight.
          if (hostCmdInFlight == 0u && multiAdvDirty && emitNextMultiAdvCmd()) return 1;
          return 0;
        }
        const size_t hdr = headerSize(type);
        if (!hdr) continue;  // Drop unknown H4 indicator instead of forwarding to WCN7860.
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
          continue;  // Drain and drop oversized frame completely so payload never desyncs framing.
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
        // X1EBtH4.c:528-545 — auto-inject 0x2005 LE_Set_Random_Address before the first random-addr
        // LE adv/scan/connect command when !hasRandomAddress, preserving Own_Address_Type=0x01 intact!
        if (!hasRandomAddress && !suppressNext2005Cc && txNeed <= kMaxDeferredCmdBytes &&
            cmdRequiresRandomAddr(opcode, txBuf[3], txBuf + 4)) {
          for (size_t i = 0; i < txNeed; ++i) deferredTxCmd[i] = txBuf[i];
          deferredTxLen = txNeed;
          deferredTxReady = false;
          txBuf[0] = 0x01u;
          txBuf[1] = 0x05u;
          txBuf[2] = 0x20u;
          txBuf[3] = 0x06u;
          for (size_t i = 0; i < 6u; ++i) txBuf[4u + i] = fallbackRandAddr[i];
          txHave = 10u;
          txNeed = 10u;
          suppressNext2005Cc = true;
          ++randAddrInjected;
          txIsInternal = true;
          txReady = true;
          return 1;
        }
        sanitizeStandardCmd(opcode, txBuf + 4, txBuf[3]);
      } else if (txBuf[0] == 0x02u && txNeed >= 5u) {
        // Bluetooth Core Spec Vol 4 Part E 5.4.2: Host-to-Controller ACL on an LE-U logical link
        // allows only PB = 0b00 (start non-auto-flushable) and 0b01 (continuation), never PB = 0b10.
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
      txIsInternal = false;
      txReady = true;
      return 1;
    }
  }

  void consumeForwarded()
  {
    if (!txIsInternal && txHave >= 4u && txBuf[0] == 0x01u && hostCmdInFlight < 255u) {
      ++hostCmdInFlight;
    }
    txIsInternal = false;
    txHave = 0;
    txNeed = 0;
    txReady = false;
  }
};

}  // namespace pianobt
