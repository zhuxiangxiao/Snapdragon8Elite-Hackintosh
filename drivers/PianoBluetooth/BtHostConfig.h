// SPDX-License-Identifier: BSD-2-Clause-Patent
// Bounded LE Continuity host configuration cache (allocation-free, safe as a kext member; <= 4 KiB).
// Tracks LE Event Mask (0x2001), Random Address (0x2005), legacy LE Adv/Scan (0x2006..0x200c),
// up to 6 Extended Advertising handle sets (0x2035..0x2039, 0x203c, 0x203d), and Extended Scan (0x2041..0x2042).
// Replays cached LE Continuity controller state after sleep/wake hardware re-initialization.
#pragma once
#include "HciH4.h"
#include "QcaCodec.h"

namespace pianobt {

struct HostReplay {
  unsigned cached = 0, sent = 0, ok = 0, failed = 0;
  uint16_t lastFailedOpcode = 0;
  int lastError = 0;
  uint8_t lastStatus = 0;
  bool stopped = false;
};

class LeConfigCache {
 public:
  static constexpr size_t kMaxAdvSets = 6;   // matches native_macos27.py ADV_CAPACITY = 6
  static constexpr size_t kMaxExtData = 251;
  static constexpr size_t kMaxExtScanParams = 24;
  static constexpr size_t kMaxHciParams = 255;

  static constexpr uint16_t kOpLeSetEventMask = 0x2001;
  static constexpr uint16_t kOpLeSetRandomAddr = 0x2005;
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
    bool hasRandomAddr = false;
    bool hasAdvData = false;
    bool hasScanRspData = false;
    bool enabled = false;
    uint8_t params[24] = {};
    uint8_t randomAddr[6] = {};
    uint8_t advData[kMaxExtData] = {};
    uint8_t advLen = 0;
    uint8_t advFragPref = 0x01;
    uint8_t scanRspData[kMaxExtData] = {};
    uint8_t scanRspLen = 0;
    uint8_t scanRspFragPref = 0x01;
    uint16_t duration = 0;
    uint8_t maxEvents = 0;
  };

  static bool handlesOpcode(uint16_t opcode)
  {
    switch (opcode) {
    case kOpReset:
    case kOpLeSetEventMask:
    case kOpLeSetRandomAddr:
    case kOpLeSetAdvParams:
    case kOpLeSetAdvData:
    case kOpLeSetScanRspData:
    case kOpLeSetAdvEnable:
    case kOpLeSetScanParams:
    case kOpLeSetScanEnable:
    case kOpLeSetAdvSetRandomAddr:
    case kOpLeSetExtAdvParams:
    case kOpLeSetExtAdvData:
    case kOpLeSetExtScanRspData:
    case kOpLeSetExtAdvEnable:
    case kOpLeRemoveAdvSet:
    case kOpLeClearAdvSets:
    case kOpLeSetExtScanParams:
    case kOpLeSetExtScanEnable: return true;
    default: return false;
    }
  }

  bool observe(const uint8_t *packet, size_t bytes)
  {
    if (!packet || bytes < 3 || size_t(packet[2]) + 3 != bytes) return false;
    const uint16_t opcode = le16(packet);
    const uint8_t len = packet[2];
    const uint8_t *q = packet + 3;
    if (opcode == kOpReset) {
      const bool had = anyCached();
      clear();
      ++resets_;
      return had;
    }
    switch (opcode) {
    case kOpLeSetEventMask:
      if (len != 8) return false;
      copyBytes(leEventMask_, q, 8);
      hasEventMask_ = true;
      ++recorded_;
      return true;
    case kOpLeSetRandomAddr:
      if (len != 6) return false;
      copyBytes(randomAddr_, q, 6);
      hasRandomAddr_ = true;
      ++recorded_;
      return true;
    case kOpLeSetAdvParams:
      if (len != 15) return false;
      copyBytes(legacyAdvParams_, q, 15);
      hasLegacyAdvParams_ = true;
      ++recorded_;
      return true;
    case kOpLeSetAdvData:
      if (len != 32) return false;
      copyBytes(legacyAdvData_, q, 32);
      hasLegacyAdvData_ = true;
      ++recorded_;
      return true;
    case kOpLeSetScanRspData:
      if (len != 32) return false;
      copyBytes(legacyScanRspData_, q, 32);
      hasLegacyScanRspData_ = true;
      ++recorded_;
      return true;
    case kOpLeSetAdvEnable:
      if (len != 1) return false;
      legacyAdvEnabled_ = (q[0] == 0x01);
      hasLegacyAdvEnable_ = true;
      ++recorded_;
      return true;
    case kOpLeSetScanParams:
      if (len != 7) return false;
      copyBytes(legacyScanParams_, q, 7);
      hasLegacyScanParams_ = true;
      ++recorded_;
      return true;
    case kOpLeSetScanEnable:
      if (len != 2) return false;
      legacyScanEnabled_ = (q[0] == 0x01);
      legacyScanFilterDup_ = q[1];
      hasLegacyScanEnable_ = true;
      ++recorded_;
      return true;
    case kOpLeSetAdvSetRandomAddr: {
      if (len != 7) return false;
      ExtAdvSlot *s = findOrAllocSlot(q[0]);
      if (!s) return false;
      copyBytes(s->randomAddr, q + 1, 6);
      s->hasRandomAddr = true;
      ++recorded_;
      return true;
    }
    case kOpLeSetExtAdvParams: {
      if (len != 25) return false;
      ExtAdvSlot *s = findOrAllocSlot(q[0]);
      if (!s) return false;
      copyBytes(s->params, q + 1, 24);
      s->hasParams = true;
      ++recorded_;
      return true;
    }
    case kOpLeSetExtAdvData: return observeExtPayload(q, len, false);
    case kOpLeSetExtScanRspData: return observeExtPayload(q, len, true);
    case kOpLeSetExtAdvEnable: {
      if (len < 2) return false;
      const bool en = (q[0] == 0x01);
      const uint8_t numSets = q[1];
      if (len != size_t(2) + 4u * numSets) return false;
      if (!en && numSets == 0) {
        for (ExtAdvSlot &s : extSlots_)
          if (s.allocated) s.enabled = false;
        ++recorded_;
        return true;
      }
      for (uint8_t i = 0; i < numSets; ++i) {
        const uint8_t *item = q + 2 + 4u * i;
        ExtAdvSlot *s = findOrAllocSlot(item[0]);
        if (!s) continue;
        s->enabled = en;
        s->duration = le16(item + 1);
        s->maxEvents = item[3];
      }
      ++recorded_;
      return true;
    }
    case kOpLeRemoveAdvSet:
      if (len != 1) return false;
      if (ExtAdvSlot *s = findSlot(q[0])) *s = ExtAdvSlot{};
      ++recorded_;
      return true;
    case kOpLeClearAdvSets:
      if (len != 0) return false;
      for (ExtAdvSlot &s : extSlots_) s = ExtAdvSlot{};
      ++recorded_;
      return true;
    case kOpLeSetExtScanParams:
      if (len < 3 || len > kMaxExtScanParams) return false;
      extScanParamsLen_ = len;
      copyBytes(extScanParams_, q, len);
      hasExtScanParams_ = true;
      ++recorded_;
      return true;
    case kOpLeSetExtScanEnable:
      if (len != 6) return false;
      extScanEnabled_ = (q[0] == 0x01);
      copyBytes(extScanEnableParams_, q, 6);
      hasExtScanEnable_ = true;
      ++recorded_;
      return true;
    default: return false;
    }
  }

  void clear()
  {
    hasEventMask_ = hasRandomAddr_ = false;
    hasLegacyAdvParams_ = hasLegacyAdvData_ = hasLegacyScanRspData_ = hasLegacyAdvEnable_ = false;
    legacyAdvEnabled_ = false;
    hasLegacyScanParams_ = hasLegacyScanEnable_ = false;
    legacyScanEnabled_ = false;
    legacyScanFilterDup_ = 0;
    for (ExtAdvSlot &s : extSlots_) s = ExtAdvSlot{};
    hasExtScanParams_ = hasExtScanEnable_ = false;
    extScanParamsLen_ = 0;
    extScanEnabled_ = false;
    nextOrder_ = 0;
    slotOverflows_ = 0;
  }

  bool anyCached() const
  {
    return hasEventMask_ || hasRandomAddr_ || hasLegacyAdvParams_ || hasLegacyAdvData_ || hasLegacyScanRspData_ ||
           hasLegacyAdvEnable_ || hasLegacyScanParams_ || hasLegacyScanEnable_ || activeExtSets() > 0 ||
           hasExtScanParams_ || hasExtScanEnable_;
  }
  size_t activeExtSets() const
  {
    size_t n = 0;
    for (const ExtAdvSlot &s : extSlots_) n += s.allocated ? 1u : 0u;
    return n;
  }
  size_t enabledExtSets() const
  {
    size_t n = 0;
    for (const ExtAdvSlot &s : extSlots_) n += (s.allocated && s.enabled) ? 1u : 0u;
    return n;
  }
  const ExtAdvSlot *findExtSlot(uint8_t handle) const { return findSlot(handle); }
  bool hasEventMask() const { return hasEventMask_; }
  bool hasRandomAddr() const { return hasRandomAddr_; }
  bool extScanEnabled() const { return hasExtScanEnable_ && extScanEnabled_; }
  uint64_t recorded() const { return recorded_; }
  uint64_t resets() const { return resets_; }
  uint64_t slotOverflows() const { return slotOverflows_; }

  // Deterministic sleep/wake replay order without large kernel stack arrays:
  //   Phase 1 (when includeDisableFirst): disable adv/scan
  //   Phase 2: optional 0x2001 -> 0x2005 -> legacy adv/scan config -> per-handle (0x2036 -> 0x2035 -> 0x2037 -> 0x2038) -> 0x2041
  //   Phase 3: re-enable active adv/scan last (0x200a, 0x200c, 0x2039, 0x2042)
  template <class Emit>
  size_t visitReplayOrder(bool includeEventMask, bool includeDisableFirst, Emit &&emit) const
  {
    const ExtAdvSlot *ordered[kMaxAdvSets] = {};
    const size_t extCount = collectOrderedExt(ordered);
    uint8_t scratch[kMaxHciParams] = {};
    size_t total = 0;
    auto push = [&](uint16_t op, const uint8_t *params, uint8_t len) {
      ++total;
      emit(op, params, len);
    };

    if (includeDisableFirst) {
      if (extCount > 0) {
        const uint8_t disExt[2] = {0x00, 0x00};
        push(kOpLeSetExtAdvEnable, disExt, 2);
      }
      if (hasLegacyAdvParams_ || hasLegacyAdvEnable_) {
        const uint8_t disAdv[1] = {0x00};
        push(kOpLeSetAdvEnable, disAdv, 1);
      }
      if (hasExtScanParams_ || hasExtScanEnable_) {
        const uint8_t disScan[6] = {0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
        push(kOpLeSetExtScanEnable, disScan, 6);
      }
      if (hasLegacyScanParams_ || hasLegacyScanEnable_) {
        const uint8_t disLegScan[2] = {0x00, 0x00};
        push(kOpLeSetScanEnable, disLegScan, 2);
      }
    }

    if (includeEventMask && hasEventMask_) push(kOpLeSetEventMask, leEventMask_, 8);
    if (hasRandomAddr_) push(kOpLeSetRandomAddr, randomAddr_, 6);

    if (hasLegacyAdvParams_) push(kOpLeSetAdvParams, legacyAdvParams_, 15);
    if (hasLegacyAdvData_) push(kOpLeSetAdvData, legacyAdvData_, 32);
    if (hasLegacyScanRspData_) push(kOpLeSetScanRspData, legacyScanRspData_, 32);
    if (hasLegacyScanParams_) push(kOpLeSetScanParams, legacyScanParams_, 7);

    for (size_t i = 0; i < extCount; ++i) {
      const ExtAdvSlot &s = *ordered[i];
      if (s.hasParams) {
        scratch[0] = s.handle;
        copyBytes(scratch + 1, s.params, 24);
        push(kOpLeSetExtAdvParams, scratch, 25);
      }
      if (s.hasRandomAddr) {
        scratch[0] = s.handle;
        copyBytes(scratch + 1, s.randomAddr, 6);
        push(kOpLeSetAdvSetRandomAddr, scratch, 7);
      }
      if (s.hasAdvData) {
        scratch[0] = s.handle;
        scratch[1] = 0x03;   // Complete data
        scratch[2] = s.advFragPref;
        scratch[3] = s.advLen;
        copyBytes(scratch + 4, s.advData, s.advLen);
        push(kOpLeSetExtAdvData, scratch, uint8_t(4 + s.advLen));
      }
      if (s.hasScanRspData) {
        scratch[0] = s.handle;
        scratch[1] = 0x03;   // Complete data
        scratch[2] = s.scanRspFragPref;
        scratch[3] = s.scanRspLen;
        copyBytes(scratch + 4, s.scanRspData, s.scanRspLen);
        push(kOpLeSetExtScanRspData, scratch, uint8_t(4 + s.scanRspLen));
      }
    }

    if (hasExtScanParams_) push(kOpLeSetExtScanParams, extScanParams_, extScanParamsLen_);

    if (hasLegacyAdvEnable_ && legacyAdvEnabled_) {
      const uint8_t enAdv[1] = {0x01};
      push(kOpLeSetAdvEnable, enAdv, 1);
    }
    if (hasLegacyScanEnable_ && legacyScanEnabled_) {
      const uint8_t enLegScan[2] = {0x01, legacyScanFilterDup_};
      push(kOpLeSetScanEnable, enLegScan, 2);
    }
    uint8_t activeCount = 0;
    scratch[0] = 0x01;
    for (size_t i = 0; i < extCount; ++i) {
      const ExtAdvSlot &s = *ordered[i];
      if (!s.enabled) continue;
      const size_t off = 2 + size_t(activeCount) * 4u;
      scratch[off] = s.handle;
      scratch[off + 1] = uint8_t(s.duration);
      scratch[off + 2] = uint8_t(s.duration >> 8);
      scratch[off + 3] = s.maxEvents;
      ++activeCount;
    }
    if (activeCount > 0) {
      scratch[1] = activeCount;
      push(kOpLeSetExtAdvEnable, scratch, uint8_t(2 + size_t(activeCount) * 4u));
    }
    if (hasExtScanEnable_ && extScanEnabled_) {
      push(kOpLeSetExtScanEnable, extScanEnableParams_, 6);
    }
    return total;
  }

 private:
  static void copyBytes(uint8_t *dst, const uint8_t *src, size_t n)
  {
    for (size_t i = 0; i < n; ++i) dst[i] = src[i];
  }
  ExtAdvSlot *findSlot(uint8_t handle)
  {
    for (ExtAdvSlot &s : extSlots_)
      if (s.allocated && s.handle == handle) return &s;
    return nullptr;
  }
  const ExtAdvSlot *findSlot(uint8_t handle) const
  {
    for (const ExtAdvSlot &s : extSlots_)
      if (s.allocated && s.handle == handle) return &s;
    return nullptr;
  }
  ExtAdvSlot *findOrAllocSlot(uint8_t handle)
  {
    if (ExtAdvSlot *existing = findSlot(handle)) return existing;
    for (ExtAdvSlot &s : extSlots_) {
      if (!s.allocated) {
        s = ExtAdvSlot{};
        s.allocated = true;
        s.handle = handle;
        s.order = nextOrder_++;
        return &s;
      }
    }
    ++slotOverflows_;
    return nullptr;
  }
  bool observeExtPayload(const uint8_t *q, uint8_t len, bool isScanRsp)
  {
    if (len < 4) return false;
    const uint8_t handle = q[0];
    const uint8_t op = q[1];
    const uint8_t fragPref = q[2];
    const uint8_t dataLen = q[3];
    if (size_t(4) + dataLen != len) return false;
    ExtAdvSlot *s = findOrAllocSlot(handle);
    if (!s) return false;
    bool &hasFlag = isScanRsp ? s->hasScanRspData : s->hasAdvData;
    uint8_t &pref = isScanRsp ? s->scanRspFragPref : s->advFragPref;
    uint8_t (&buf)[kMaxExtData] = isScanRsp ? s->scanRspData : s->advData;
    uint8_t &curLen = isScanRsp ? s->scanRspLen : s->advLen;
    if (op == 0x03 || op == 0x01) {
      if (dataLen > kMaxExtData) return false;
      curLen = dataLen;
      copyBytes(buf, q + 4, dataLen);
      pref = fragPref;
      hasFlag = true;
      ++recorded_;
      return true;
    }
    if (op == 0x00 || op == 0x02) {
      if (!hasFlag || size_t(curLen) + dataLen > kMaxExtData) return false;
      copyBytes(buf + curLen, q + 4, dataLen);
      curLen = uint8_t(curLen + dataLen);
      pref = fragPref;
      ++recorded_;
      return true;
    }
    if (op == 0x04) {
      if (!hasFlag) return false;
      ++recorded_;
      return true;
    }
    return false;
  }
  size_t collectOrderedExt(const ExtAdvSlot *out[kMaxAdvSets]) const
  {
    size_t n = 0;
    for (const ExtAdvSlot &s : extSlots_) {
      if (!s.allocated) continue;
      size_t at = n++;
      while (at && out[at - 1]->order > s.order) {
        out[at] = out[at - 1];
        --at;
      }
      out[at] = &s;
    }
    return n;
  }

  bool hasEventMask_ = false;
  uint8_t leEventMask_[8] = {};
  bool hasRandomAddr_ = false;
  uint8_t randomAddr_[6] = {};
  bool hasLegacyAdvParams_ = false;
  uint8_t legacyAdvParams_[15] = {};
  bool hasLegacyAdvData_ = false;
  uint8_t legacyAdvData_[32] = {};
  bool hasLegacyScanRspData_ = false;
  uint8_t legacyScanRspData_[32] = {};
  bool hasLegacyAdvEnable_ = false;
  bool legacyAdvEnabled_ = false;
  bool hasLegacyScanParams_ = false;
  uint8_t legacyScanParams_[7] = {};
  bool hasLegacyScanEnable_ = false;
  bool legacyScanEnabled_ = false;
  uint8_t legacyScanFilterDup_ = 0;
  ExtAdvSlot extSlots_[kMaxAdvSets];
  bool hasExtScanParams_ = false;
  uint8_t extScanParams_[kMaxExtScanParams] = {};
  uint8_t extScanParamsLen_ = 0;
  bool hasExtScanEnable_ = false;
  uint8_t extScanEnableParams_[6] = {};
  bool extScanEnabled_ = false;
  uint32_t nextOrder_ = 0;
  uint64_t recorded_ = 0, resets_ = 0, slotOverflows_ = 0;
};

template <class OnFail>
HostReplay replayLeConfig(unsigned runs, const LeConfigCache &cache, const SetupIo &io, unsigned commandMs, OnFail &&onFail,
                          bool includeEventMask = true, bool includeDisableFirst = true)
{
  HostReplay h;
  if (runs <= 1 || !io.send || !io.event) return h;
  SetupOptions o;
  o.commandMs = commandMs;
  SetupResult r;
  detail::Setup s{io, o, r, {}, {}};
  cache.visitReplayOrder(includeEventMask, includeDisableFirst, [&](uint16_t opcode, const uint8_t *params, uint8_t len) {
    ++h.cached;
    if (h.stopped) return;
    CommandComplete cc;
    r.lastStatus = 0;
    ++h.sent;
    int err = s.command(h4Command(s.frame, sizeof s.frame, opcode, params, len), opcode, cc, commandMs);
    uint8_t status = r.lastStatus;
    if (!err && cc.retLen && cc.ret[0]) {
      err = kSetupStatus;
      status = cc.ret[0];
    }
    if (!err) {
      ++h.ok;
      return;
    }
    ++h.failed;
    h.lastFailedOpcode = opcode;
    h.lastError = err;
    h.lastStatus = status;
    onFail(opcode, err, status);
    if (err != kSetupStatus) h.stopped = true;
  });
  return h;
}

}  // namespace pianobt
