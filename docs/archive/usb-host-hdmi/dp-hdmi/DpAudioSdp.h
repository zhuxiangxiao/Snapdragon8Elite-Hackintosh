// SPDX-License-Identifier: GPL-2.0-or-later
// SM8750 msm/dp DP/HDMI LPCM Audio SDP packetizer, RS(15,13) GF(2^4) header ECC,
// CTA-861-G Audio InfoFrame builder, Maud/Naud ACR math (RBR/HBR/HBR2 x 32..192 kHz),
// safe mute/teardown sequence, and PianoAudio CoreAudio HAL endpoint contract.
// Pure freestanding C++20 for both PianoDp.kext and Linux host unit tests.
#pragma once
#ifndef PIANO_DP_AUDIO_SDP_H
#define PIANO_DP_AUDIO_SDP_H

#include <stddef.h>
#include <stdint.h>

namespace pianodp {
namespace audio {

// Opt-in boot-arg name; default is 0 (video-only DP bring-up unchanged unless piano-dp-audio=1).
constexpr const char *kBootArgDpAudio = "piano-dp-audio";
constexpr uint32_t kDefaultBootArgDpAudio = 0u;

// SM8750 MMSS DP_LINK-relative register offsets (base kDpLink = 0x0af55000, window size 0x770).
// Derived from mainline Linux drivers/gpu/drm/msm/dp/dp_reg.h (LINK bank = +0x000..+0x76f).
constexpr uint32_t kRegAudioTimingGen = 0x080u;
constexpr uint32_t kRegAudioTimingRbr32 = 0x084u;
constexpr uint32_t kRegAudioTimingHbr32 = 0x088u;
constexpr uint32_t kRegAudioTimingRbr44 = 0x08cu;
constexpr uint32_t kRegAudioTimingHbr44 = 0x090u;
constexpr uint32_t kRegAudioTimingRbr48 = 0x094u;
constexpr uint32_t kRegAudioTimingHbr48 = 0x098u;

constexpr uint32_t kRegAudioCfg = 0x200u;         // BIT(0) enables DP audio engine
constexpr uint32_t kRegAudioStatus = 0x204u;
constexpr uint32_t kRegAudioPktCtrl = 0x208u;
constexpr uint32_t kRegAudioAcrCtrl = 0x210u;     // select<<4 | BIT(31) | BIT(14) | BIT(8)
constexpr uint32_t kRegSdpCfg = 0x228u;           // SDP enables (timestamp, stream, copymgmt, isrc, infoframe)
constexpr uint32_t kRegSdpCfg2 = 0x22cu;          // header register source overrides
constexpr uint32_t kRegAudioTimestamp0 = 0x230u;
constexpr uint32_t kRegAudioTimestamp1 = 0x234u;
constexpr uint32_t kRegAudioStream0 = 0x240u;
constexpr uint32_t kRegAudioStream1 = 0x244u;
constexpr uint32_t kRegSdpCfg3 = 0x24cu;          // BIT(0) UPDATE_SDP strobe
constexpr uint32_t kRegAudioCopyMgmt0 = 0x278u;
constexpr uint32_t kRegAudioCopyMgmt1 = 0x27cu;
constexpr uint32_t kRegAudioIsrc0 = 0x290u;
constexpr uint32_t kRegAudioIsrc1 = 0x294u;
constexpr uint32_t kRegAudioInfoframe0 = 0x2a8u;
constexpr uint32_t kRegAudioInfoframe1 = 0x2acu;
constexpr uint32_t kRegAudioInfoframe2 = 0x2b0u;

// Bit masks (verified against msm/dp/dp_catalog.c & dp_audio.c).
constexpr uint32_t kAudioCfgEnable = (1u << 0);

constexpr uint32_t kAcrCtrlForceRate = (1u << 8);
constexpr uint32_t kAcrCtrlOverrideEn = (1u << 14);
constexpr uint32_t kAcrCtrlEnable = (1u << 31);
constexpr uint32_t kAcrSelectShift = 4u;

constexpr uint32_t kSdpCfgTimestampEn = (1u << 1);
constexpr uint32_t kSdpCfgAudioStreamEn = (1u << 2);
constexpr uint32_t kSdpCfgCopyMgmtEn = (1u << 5);
constexpr uint32_t kSdpCfgIsrcEn = (1u << 6);
constexpr uint32_t kSdpCfgAudioInfoframeEn = (1u << 20);
constexpr uint32_t kSdpCfgAllAudioMask =
    kSdpCfgTimestampEn | kSdpCfgAudioStreamEn | kSdpCfgCopyMgmtEn |
    kSdpCfgIsrcEn | kSdpCfgAudioInfoframeEn;

constexpr uint32_t kSdpCfg2IfrmRegSrc = (1u << 0);
constexpr uint32_t kSdpCfg2AudioStreamHb3RegSrc = (1u << 1);
constexpr uint32_t kSdpCfg3UpdateSdp = (1u << 0);

// VESA DP 1.4 Secondary-Data Packet Types & CTA-861-G Audio InfoFrame Constants.
constexpr uint8_t kDpSdpTypeAudioTimestamp = 0x01u;
constexpr uint8_t kDpSdpTypeAudioStream = 0x02u;
constexpr uint8_t kDpSdpTypeCopyManagement = 0x05u;
constexpr uint8_t kDpSdpTypeIsrc = 0x06u;
constexpr uint8_t kCtaAudioInfoframeType = 0x84u;
constexpr uint8_t kCtaAudioInfoframeVersion = 0x01u;
constexpr uint8_t kCtaAudioInfoframeLength = 0x0Au;  // 10 payload bytes (PB1..PB10)
constexpr uint8_t kDpAudioInfoframeHb2 = 0x1Bu;      // 28 data bytes - 1 = 27 (0x1B) per DP 1.4 Table 2-121
constexpr uint8_t kDpAudioInfoframeHb3 = 0x48u;      // DP v1.2/1.4 Audio InfoFrame SDP HB3

constexpr uint32_t kDpDefaultNaud = 0x8000u;         // 32768

// Sample-rate bitmask (aligned with CTA-861 SAD byte 1).
constexpr uint8_t kRateBit32k = (1u << 0);
constexpr uint8_t kRateBit44k1 = (1u << 1);
constexpr uint8_t kRateBit48k = (1u << 2);
constexpr uint8_t kRateBit96k = (1u << 4);
constexpr uint8_t kRateBit192k = (1u << 6);

constexpr uint8_t kBitDepth16 = (1u << 0);
constexpr uint8_t kBitDepth20 = (1u << 1);
constexpr uint8_t kBitDepth24 = (1u << 2);

struct AudioFormatConfig {
  uint32_t sampleRateHz = 48000u;
  uint8_t channels = 2u;         // 2..8 LPCM channels
  uint8_t bitDepth = 16u;        // 16, 20, or 24
  uint8_t speakerAlloc = 0x00u;  // CTA-861-G CA: 0x00 = FL/FR stereo
  bool muted = false;
};

struct AcrParams {
  bool valid = false;
  uint32_t linkRateKhz = 0;
  uint32_t sampleRateHz = 0;
  uint32_t acrSelect = 0;       // 0=RBR(162000), 1=HBR(270000), 2=HBR2(540000)
  uint32_t acrCtrlReg = 0;
  uint32_t maud = 0;
  uint32_t naud = kDpDefaultNaud;
  int32_t driftPpm = 0;         // Signed quantization rounding error in ppm
};

// IEC-60958-3 consumer LPCM channel status (5-byte CS0..CS4).
struct Iec60958ChannelStatus {
  bool valid = false;
  uint8_t bytes[5]{};
  uint32_t packedWord0 = 0;     // CS[3:0] little-endian
};

// HDMI 1.4/2.0 Audio Clock Regeneration N/CTS table entry (for TMDS/LSPCON bridges).
struct HdmiAcrNcts {
  bool valid = false;
  uint32_t pixelKhz = 0;
  uint32_t sampleRateHz = 0;
  uint32_t n = 0;
  uint32_t cts = 0;
};

struct AudioInfoframePacket {
  // Exact VESA DP 1.4 InfoFrame SDP header (HB0..HB3) + RS(15,13) parity bytes (PB0..PB3).
  uint8_t dpHeader[4]{};
  uint8_t dpParity[4]{};
  // Exact CTA-861-G Audio InfoFrame bytes (type=0x84, ver=0x01, len=0x0A, checksum, PB1..PB10).
  uint8_t ctaHeader[3]{kCtaAudioInfoframeType, kCtaAudioInfoframeVersion, kCtaAudioInfoframeLength};
  uint8_t ctaChecksum = 0;
  uint8_t pb[10]{};  // CTA-861 PB1..PB10
};

struct RegWrite {
  uint32_t offset = 0;
  uint32_t value = 0;
};

struct AudioProgramSequence {
  static constexpr size_t kMaxWrites = 16u;
  RegWrite writes[kMaxWrites]{};
  size_t count = 0;
  AcrParams acr{};
  AudioInfoframePacket infoframe{};

  void push(uint32_t offset, uint32_t value) {
    if (count < kMaxWrites) {
      writes[count++] = RegWrite{offset, value};
    }
  }
};

// Kernel-to-CoreAudio HAL bridge contract published between PianoDp & PianoAudio.
// Pod-only so it fits cleanly in IORegistry property blobs or shared atomic memory.
struct PianoDpAudioEndpointContract {
  static constexpr uint32_t kContractVersion = 1u;
  uint32_t version = kContractVersion;
  uint32_t generation = 0;
  bool bootArgEnabled = false;
  bool sinkAudioCapable = false;
  bool branchIsHdmi = false;
  bool streamActive = false;
  bool audioActive = false;
  bool muted = true;
  uint8_t maxChannels = 2u;
  uint8_t supportedRatesMask = 0;      // CTA SAD rate bits
  uint8_t supportedBitDepthMask = 0;   // b0:16, b1:20, b2:24
  uint32_t linkRateKhz = 0;
  uint8_t linkLanes = 0;
  uint32_t activeSampleRateHz = 48000u;
  uint8_t activeBitDepth = 16u;
  uint8_t activeChannels = 2u;
  uint32_t maud = 0;
  uint32_t naud = kDpDefaultNaud;
};

// GF(2^4) primitive x^4 + x + 1 RS(15,13) feedback functions from VESA DP 1.4 / msm_dp_utils_calculate_parity.
namespace detail {

inline uint8_t parityG0(uint8_t c) {
  const uint8_t b0 = (c >> 3) & 1u;
  const uint8_t b1 = ((c >> 0) ^ (c >> 3)) & 1u;
  const uint8_t b2 = (c >> 1) & 1u;
  const uint8_t b3 = (c >> 2) & 1u;
  return static_cast<uint8_t>((b3 << 3) | (b2 << 2) | (b1 << 1) | b0);
}

inline uint8_t parityG1(uint8_t c) {
  const uint8_t b0 = ((c >> 0) ^ (c >> 3)) & 1u;
  const uint8_t b1 = ((c >> 0) ^ (c >> 1) ^ (c >> 3)) & 1u;
  const uint8_t b2 = ((c >> 1) ^ (c >> 2)) & 1u;
  const uint8_t b3 = ((c >> 2) ^ (c >> 3)) & 1u;
  return static_cast<uint8_t>((b3 << 3) | (b2 << 2) | (b1 << 1) | b0);
}

}  // namespace detail

// Exact bit-for-bit equivalent of Linux msm_dp_utils_calculate_parity(u32 data).
inline uint8_t calculateDpSdpParity(uint32_t data) {
  uint8_t x0 = 0;
  uint8_t x1 = 0;
  const unsigned numNibbles = (data & 0xFF00u) ? 8u : 2u;
  unsigned shift = (numNibbles - 1u) * 4u;
  for (unsigned i = 0; i < numNibbles; ++i) {
    const uint8_t nibble = static_cast<uint8_t>((data >> shift) & 0x0Fu);
    const uint8_t ci = static_cast<uint8_t>(nibble ^ x1);
    x1 = static_cast<uint8_t>(x0 ^ detail::parityG1(ci));
    x0 = detail::parityG0(ci);
    if (shift >= 4u) {
      shift -= 4u;
    }
  }
  return static_cast<uint8_t>(x1 | (x0 << 4));
}

inline uint32_t packTwoHeaderBytesWithParity(uint8_t loByte, uint8_t hiByte) {
  const uint8_t loParity = calculateDpSdpParity(loByte);
  const uint8_t hiParity = calculateDpSdpParity(hiByte);
  return static_cast<uint32_t>(loByte) |
         (static_cast<uint32_t>(loParity) << 8) |
         (static_cast<uint32_t>(hiByte) << 16) |
         (static_cast<uint32_t>(hiParity) << 24);
}

inline bool isSupportedSampleRate(uint32_t hz) {
  return hz == 32000u || hz == 44100u || hz == 48000u || hz == 96000u || hz == 192000u;
}

inline bool computeAudioAcr(uint32_t sampleRateHz, uint32_t linkRateKhz, AcrParams &out,
                            uint32_t naud = kDpDefaultNaud) {
  out = AcrParams{};
  if (!isSupportedSampleRate(sampleRateHz) || naud == 0u) {
    return false;
  }
  uint32_t select = 0u;
  if (linkRateKhz == 162000u) {
    select = 0u;
  } else if (linkRateKhz == 270000u) {
    select = 1u;
  } else if (linkRateKhz == 540000u) {
    select = 2u;
  } else {
    return false;
  }

  // DP 1.4: Maud / Naud = (512 * fs) / f_LS_Clk, where f_LS_Clk = linkRateKhz * 1000 Hz.
  const uint64_t fLsClk = static_cast<uint64_t>(linkRateKhz) * 1000ull;
  const uint64_t numer = 512ull * sampleRateHz * naud;
  const uint64_t maud = (numer + (fLsClk / 2ull)) / fLsClk;
  if (maud == 0ull || maud > 0xFFFFFFull) {
    return false;
  }

  // Exact ratio vs rounded ratio drift in ppm: ((maud * fLsClk - numer) * 1e6) / numer.
  const int64_t actual = static_cast<int64_t>(maud * fLsClk);
  const int64_t ideal = static_cast<int64_t>(numer);
  const int64_t ppm = ((actual - ideal) * 1000000ll) / ideal;

  out.valid = true;
  out.linkRateKhz = linkRateKhz;
  out.sampleRateHz = sampleRateHz;
  out.acrSelect = select;
  out.acrCtrlReg = (select << kAcrSelectShift) | kAcrCtrlEnable | kAcrCtrlOverrideEn | kAcrCtrlForceRate;
  out.maud = static_cast<uint32_t>(maud);
  out.naud = naud;
  out.driftPpm = static_cast<int32_t>(ppm);
  return true;
}

inline bool encodeIec60958ChannelStatus(uint32_t sampleRateHz, uint8_t bitDepth, bool copyProtected,
                                         Iec60958ChannelStatus &out) {
  out = Iec60958ChannelStatus{};
  uint8_t fsCode = 0;
  uint8_t origFsNibble = 0;
  switch (sampleRateHz) {
    case 32000u:  fsCode = 0x03u; origFsNibble = 0x0Cu; break;
    case 44100u:  fsCode = 0x00u; origFsNibble = 0x0Fu; break;
    case 48000u:  fsCode = 0x02u; origFsNibble = 0x0Du; break;
    case 96000u:  fsCode = 0x0Au; origFsNibble = 0x05u; break;
    case 192000u: fsCode = 0x0Eu; origFsNibble = 0x01u; break;
    default: return false;
  }
  uint8_t wlBits = 0;
  switch (bitDepth) {
    case 16u: wlBits = 0x02u; break;  // 16-bit in 20-bit max
    case 20u: wlBits = 0x0Au; break;  // 20-bit in 24-bit max
    case 24u: wlBits = 0x0Bu; break;  // 24-bit in 24-bit max
    default: return false;
  }
  out.valid = true;
  out.bytes[0] = copyProtected ? 0x00u : 0x04u;  // Consumer LPCM
  out.bytes[1] = 0x00u;                          // Category: general
  out.bytes[2] = 0x00u;                          // Source/channel
  out.bytes[3] = fsCode;
  out.bytes[4] = static_cast<uint8_t>((origFsNibble << 4) | wlBits);
  out.packedWord0 = static_cast<uint32_t>(out.bytes[0]) |
                    (static_cast<uint32_t>(out.bytes[1]) << 8) |
                    (static_cast<uint32_t>(out.bytes[2]) << 16) |
                    (static_cast<uint32_t>(out.bytes[3]) << 24);
  return true;
}

inline bool lookupHdmiNcts(uint32_t sampleRateHz, uint32_t tmdsPixelKhz, HdmiAcrNcts &out) {
  out = HdmiAcrNcts{};
  if (!isSupportedSampleRate(sampleRateHz) || tmdsPixelKhz == 0u) {
    return false;
  }
  uint32_t n = 0;
  if (sampleRateHz == 32000u) n = 4096u;
  else if (sampleRateHz == 44100u) n = 6272u;
  else if (sampleRateHz == 48000u) n = 6144u;
  else if (sampleRateHz == 96000u) n = 12288u;
  else if (sampleRateHz == 192000u) n = 24576u;
  if (n == 0u) {
    return false;
  }
  // Exact HDMI Spec Table 7-1..7-3 CTS = (tmdsPixelKhz * 1000 * N) / (128 * sampleRateHz).
  // For standard CTA clocks (148.5 / 297 / 594 MHz):
  //   48 kHz:   N=6144,  CTS=148500 / 297000 / 594000
  //   96 kHz:   N=12288, CTS=148500 / 297000 / 594000
  //   44.1 kHz: N=6272,  CTS=165000 / 330000 / 660000
  const uint64_t num = static_cast<uint64_t>(tmdsPixelKhz) * 1000ull * n;
  const uint64_t den = 128ull * sampleRateHz;
  const uint64_t cts = (num + (den / 2ull)) / den;
  if (cts == 0ull || cts > 0xFFFFFul) {
    return false;
  }
  out.valid = true;
  out.pixelKhz = tmdsPixelKhz;
  out.sampleRateHz = sampleRateHz;
  out.n = n;
  out.cts = static_cast<uint32_t>(cts);
  return true;
}

inline bool buildCtaAudioInfoframe(const AudioFormatConfig &cfg, AudioInfoframePacket &out) {
  out = AudioInfoframePacket{};
  if (!isSupportedSampleRate(cfg.sampleRateHz) || cfg.channels < 2u || cfg.channels > 8u) {
    return false;
  }
  if (cfg.bitDepth != 16u && cfg.bitDepth != 20u && cfg.bitDepth != 24u) {
    return false;
  }

  // DP InfoFrame SDP header HB0..HB3.
  out.dpHeader[0] = 0x00u;
  out.dpHeader[1] = kCtaAudioInfoframeType;
  out.dpHeader[2] = kDpAudioInfoframeHb2;
  out.dpHeader[3] = kDpAudioInfoframeHb3;
  for (size_t i = 0; i < 4u; ++i) {
    out.dpParity[i] = calculateDpSdpParity(out.dpHeader[i]);
  }

  // CTA-861-G Audio InfoFrame payload bytes PB1..PB10:
  //   PB1: CT[7:4] = 0 (refer to stream header) | RSVD[3] = 0 | CC[2:0] = channels - 1
  //   PB2: RSVD[7:5] = 0 | SF[4:2] = 0 (refer to stream) | SS[1:0] = 0 (refer to stream)
  //   PB3: format extension coding (0)
  //   PB4: Channel/Speaker Allocation CA (0x00 = stereo FL/FR)
  //   PB5..PB10: DM_INH/LSV/LFEPBL & reserved (0)
  out.ctaHeader[0] = kCtaAudioInfoframeType;
  out.ctaHeader[1] = kCtaAudioInfoframeVersion;
  out.ctaHeader[2] = kCtaAudioInfoframeLength;
  out.pb[0] = static_cast<uint8_t>((cfg.channels - 1u) & 0x07u);
  out.pb[1] = 0x00u;
  out.pb[2] = 0x00u;
  out.pb[3] = cfg.speakerAlloc;
  for (size_t i = 4u; i < 10u; ++i) {
    out.pb[i] = 0x00u;
  }

  uint32_t sum = static_cast<uint32_t>(out.ctaHeader[0]) + out.ctaHeader[1] + out.ctaHeader[2];
  for (size_t i = 0; i < 10u; ++i) {
    sum += out.pb[i];
  }
  out.ctaChecksum = static_cast<uint8_t>((256u - (sum & 0xFFu)) & 0xFFu);
  return true;
}

inline uint32_t packAudioStreamHb2Hb3(const AudioFormatConfig &cfg) {
  // VESA DP 1.4 Audio Stream SDP HB2/HB3:
  //   HB2: AudioTimestamp/Coding=0 (LPCM) bits [7:4]=0, bit3=0, bits[2:0]=channels-1
  //   HB3: Audio coding type/samples = 0 for LPCM (hardware updates SP flags when HB3_REGSRC=0)
  const uint8_t hb2 = static_cast<uint8_t>((cfg.channels - 1u) & 0x07u);
  const uint8_t hb3 = 0x00u;
  return packTwoHeaderBytesWithParity(hb2, hb3);
}

inline bool buildAudioEnableSequence(uint32_t linkRateKhz,
                                     const AudioFormatConfig &cfg,
                                     bool bootArgEnabled,
                                     bool sinkHasAudio,
                                     AudioProgramSequence &seq) {
  seq = AudioProgramSequence{};
  if (!bootArgEnabled || !sinkHasAudio || cfg.muted) {
    return false;
  }
  if (!computeAudioAcr(cfg.sampleRateHz, linkRateKhz, seq.acr)) {
    return false;
  }
  if (!buildCtaAudioInfoframe(cfg, seq.infoframe)) {
    return false;
  }

  // 1. Setup ACR clock recovery multiplier/select.
  seq.push(kRegAudioAcrCtrl, seq.acr.acrCtrlReg);

  // 2. Enable Audio SDPs (Timestamp, Audio Stream, CopyMgmt, ISRC, InfoFrame) in SDP_CFG,
  //    and let hardware maintain InfoFrame version/stream SP flags (SDP_CFG2 = 0).
  seq.push(kRegSdpCfg, kSdpCfgAllAudioMask);
  seq.push(kRegSdpCfg2, 0u);

  // 3. Program Audio Timestamp SDP header (HB1 = 0x01, HB2 = 0x17 [DP 1.4 timestamp bytes], HB3 = (ch-1)<<4? 0x40|ch).
  const uint8_t tsHb1 = kDpSdpTypeAudioTimestamp;
  const uint8_t tsHb2 = 0x17u;
  const uint8_t tsHb3 = static_cast<uint8_t>(0x40u | ((cfg.channels - 1u) & 0x07u));
  seq.push(kRegAudioTimestamp0, packTwoHeaderBytesWithParity(0x00u, tsHb1));
  seq.push(kRegAudioTimestamp1, packTwoHeaderBytesWithParity(tsHb2, tsHb3));

  // 4. Program Audio Stream SDP header (HB1 = 0x02, HB2 = ch - 1, HB3 = 0).
  seq.push(kRegAudioStream0, packTwoHeaderBytesWithParity(0x00u, kDpSdpTypeAudioStream));
  seq.push(kRegAudioStream1, packAudioStreamHb2Hb3(cfg));

  // 5. Program Audio CopyManagement & ISRC headers.
  seq.push(kRegAudioCopyMgmt0, packTwoHeaderBytesWithParity(0x00u, kDpSdpTypeCopyManagement));
  seq.push(kRegAudioCopyMgmt1, packTwoHeaderBytesWithParity(0x0Fu, 0x00u));
  seq.push(kRegAudioIsrc0, packTwoHeaderBytesWithParity(0x00u, kDpSdpTypeIsrc));
  seq.push(kRegAudioIsrc1, packTwoHeaderBytesWithParity(0x0Fu, 0x00u));

  // 6. Program Audio InfoFrame SDP header + packed CTA PB1..PB4 word (INFOFRAME_2).
  seq.push(kRegAudioInfoframe0,
           packTwoHeaderBytesWithParity(seq.infoframe.dpHeader[0], seq.infoframe.dpHeader[1]));
  seq.push(kRegAudioInfoframe1,
           packTwoHeaderBytesWithParity(seq.infoframe.dpHeader[2], seq.infoframe.dpHeader[3]));
  const uint32_t pbWord = static_cast<uint32_t>(seq.infoframe.pb[0]) |
                          (static_cast<uint32_t>(seq.infoframe.pb[1]) << 8) |
                          (static_cast<uint32_t>(seq.infoframe.pb[2]) << 16) |
                          (static_cast<uint32_t>(seq.infoframe.pb[3]) << 24);
  seq.push(kRegAudioInfoframe2, pbWord);

  // 7. Latch SDP updates (UPDATE_SDP strobe 1 -> 0) and enable DP audio engine (AUDIO_CFG BIT(0)).
  seq.push(kRegSdpCfg3, kSdpCfg3UpdateSdp);
  seq.push(kRegAudioCfg, kAudioCfgEnable);
  return true;
}

// Safe mute & teardown sequence MUST run before PHY power-down, link clock off, or sleep.
inline void buildAudioTeardownSequence(AudioProgramSequence &seq) {
  seq = AudioProgramSequence{};
  seq.push(kRegAudioCfg, 0u);              // Disable audio engine first
  seq.push(kRegSdpCfg, 0u);                // Disable all audio SDP packet injectors
  seq.push(kRegSdpCfg3, kSdpCfg3UpdateSdp);
  seq.push(kRegSdpCfg3, 0u);               // Complete UPDATE_SDP latch strobe
  seq.push(kRegAudioAcrCtrl, 0u);          // Release ACR override
}

}  // namespace audio
}  // namespace pianodp

#endif  // PIANO_DP_AUDIO_SDP_H
