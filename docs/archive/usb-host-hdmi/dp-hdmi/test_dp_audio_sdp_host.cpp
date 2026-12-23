// Host unit tests for DpAudioSdp.h (SM8750 LPCM Audio SDP packetizer, RS(15,13) ECC, ACR & HAL contract)
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

#include "DpAudioSdp.h"
#ifdef TEST_PATCHED_DP
#include "DpHw.h"
#endif

namespace {

using namespace pianodp::audio;

// Independent GF(2^4) arithmetic (primitive x^4 + x + 1 -> 0x13) to exhaustively prove RS(15,13) zero syndrome.
uint8_t gf16Mul(uint8_t a, uint8_t b) {
  uint8_t res = 0;
  for (int i = 0; i < 4; ++i) {
    if (b & 1u) res ^= a;
    const bool carry = (a & 0x8u) != 0;
    a = static_cast<uint8_t>((a << 1) & 0xFu);
    if (carry) a ^= 0x3u;  // alpha^4 = alpha + 1
    b >>= 1;
  }
  return res;
}

void testRs1513ParityAll256Bytes() {
  assert(calculateDpSdpParity(0x00u) == 0x00u);
  assert(calculateDpSdpParity(0x01u) == 0x23u);
  assert(calculateDpSdpParity(0x84u) == 0xD1u);

  // Verify exact RS(15,13) codeword roots at x = 1 and x = alpha (0x2) for EVERY 8-bit byte.
  for (uint32_t hb = 0; hb <= 0xFFu; ++hb) {
    const uint8_t pb = calculateDpSdpParity(hb);
    const uint8_t m1 = static_cast<uint8_t>((hb >> 4) & 0xFu);
    const uint8_t m0 = static_cast<uint8_t>(hb & 0xFu);
    const uint8_t x1 = static_cast<uint8_t>(pb & 0xFu);
    const uint8_t x0 = static_cast<uint8_t>((pb >> 4) & 0xFu);

    // Syndrome S0 = P(1) = m1 ^ m0 ^ x1 ^ x0 == 0
    const uint8_t s0 = static_cast<uint8_t>(m1 ^ m0 ^ x1 ^ x0);
    assert(s0 == 0u);

    // Syndrome S1 = P(alpha) = m1*a^3 ^ m0*a^2 ^ x1*a ^ x0 == 0 (a = 2, a^2 = 4, a^3 = 8)
    const uint8_t s1 = static_cast<uint8_t>(
        gf16Mul(m1, 8u) ^ gf16Mul(m0, 4u) ^ gf16Mul(x1, 2u) ^ x0);
    assert(s1 == 0u);
  }
}

void testAudioInfoframePacket() {
  AudioFormatConfig cfg{};
  cfg.sampleRateHz = 48000u;
  cfg.channels = 2u;
  cfg.bitDepth = 24u;
  cfg.speakerAlloc = 0x00u;

  AudioInfoframePacket pkt{};
  assert(buildCtaAudioInfoframe(cfg, pkt));
  assert(pkt.dpHeader[0] == 0x00u);
  assert(pkt.dpHeader[1] == 0x84u);
  assert(pkt.dpHeader[2] == 0x1Bu);
  assert(pkt.dpHeader[3] == 0x48u);
  assert(pkt.dpParity[0] == 0x00u);
  assert(pkt.dpParity[1] == 0xD1u);
  assert(pkt.ctaHeader[0] == 0x84u);
  assert(pkt.ctaHeader[1] == 0x01u);
  assert(pkt.ctaHeader[2] == 0x0Au);
  assert(pkt.pb[0] == 0x01u);  // CC = 2 - 1 = 1
  assert(pkt.pb[3] == 0x00u);  // FL/FR

  uint32_t sum = pkt.ctaHeader[0] + pkt.ctaHeader[1] + pkt.ctaHeader[2] + pkt.ctaChecksum;
  for (size_t i = 0; i < 10u; ++i) sum += pkt.pb[i];
  assert((sum & 0xFFu) == 0u);

  // 8-channel surround with CA = 0x13 (7.1 FL/FR/LFE/FC/RL/RR/RLC/RRC).
  cfg.channels = 8u;
  cfg.speakerAlloc = 0x13u;
  assert(buildCtaAudioInfoframe(cfg, pkt));
  assert(pkt.pb[0] == 0x07u);
  assert(pkt.pb[3] == 0x13u);
  sum = pkt.ctaHeader[0] + pkt.ctaHeader[1] + pkt.ctaHeader[2] + pkt.ctaChecksum;
  for (size_t i = 0; i < 10u; ++i) sum += pkt.pb[i];
  assert((sum & 0xFFu) == 0u);

  // Reject invalid parameters.
  cfg.channels = 1u;
  assert(!buildCtaAudioInfoframe(cfg, pkt));
  cfg.channels = 2u;
  cfg.sampleRateHz = 12345u;
  assert(!buildCtaAudioInfoframe(cfg, pkt));
}

void testAcrMaudNaudMatrix() {
  const uint32_t rates[] = {32000u, 44100u, 48000u, 96000u, 192000u};
  const uint32_t links[] = {162000u, 270000u, 540000u};
  const uint32_t expectedSelect[] = {0u, 1u, 2u};

  for (size_t li = 0; li < 3u; ++li) {
    for (size_t ri = 0; ri < 5u; ++ri) {
      AcrParams acr{};
      assert(computeAudioAcr(rates[ri], links[li], acr));
      assert(acr.valid);
      assert(acr.naud == 0x8000u);
      assert(acr.acrSelect == expectedSelect[li]);
      assert(acr.maud > 0u && acr.maud <= 0xFFFFFFu);
      assert(abs(acr.driftPpm) < 550);  // 994 at 32k/HBR2 = ~412 ppm (< 550 ppm)
      assert((acr.acrCtrlReg & kAcrCtrlEnable) != 0);
      assert((acr.acrCtrlReg & kAcrCtrlOverrideEn) != 0);
      assert((acr.acrCtrlReg & kAcrCtrlForceRate) != 0);
    }
  }

  // Known concrete values: 48 kHz HBR2 => round(512 * 48000 * 32768 / 540e6) = 1491
  AcrParams check48{};
  assert(computeAudioAcr(48000u, 540000u, check48));
  assert(check48.maud == 1491u);

  // Reject HBR3 (810000 kHz) on SM8750 (HBR2 540 MHz hardware ceiling).
  AcrParams bad{};
  assert(!computeAudioAcr(48000u, 810000u, bad));
}

void testBootArgGatingAndRegisterSequence() {
  assert(kDefaultBootArgDpAudio == 0u);  // Opt-in disabled by default!

  AudioFormatConfig cfg{};
  cfg.sampleRateHz = 48000u;
  cfg.channels = 2u;
  cfg.bitDepth = 16u;

  AudioProgramSequence seq{};
  // Gate 1: boot-arg off -> zero register writes.
  assert(!buildAudioEnableSequence(540000u, cfg, false, true, seq));
  assert(seq.count == 0u);

  // Gate 2: EDID sink has no audio -> zero register writes.
  assert(!buildAudioEnableSequence(540000u, cfg, true, false, seq));
  assert(seq.count == 0u);

  // Gate 3: muted -> zero register writes.
  cfg.muted = true;
  assert(!buildAudioEnableSequence(540000u, cfg, true, true, seq));
  assert(seq.count == 0u);

  // Enabled + audio-capable sink + unmuted -> valid register programming sequence.
  cfg.muted = false;
  assert(buildAudioEnableSequence(540000u, cfg, true, true, seq));
  assert(seq.count > 10u);

  int idxAcr = -1, idxSdp = -1, idxUpdate = -1, idxAudioEn = -1;
  for (size_t i = 0; i < seq.count; ++i) {
    // Must stay strictly inside SM8750 DpHw::kDpLinkBytes = 0x770.
    assert(seq.writes[i].offset < 0x770u);
    if (seq.writes[i].offset == kRegAudioAcrCtrl) idxAcr = static_cast<int>(i);
    if (seq.writes[i].offset == kRegSdpCfg) idxSdp = static_cast<int>(i);
    if (seq.writes[i].offset == kRegSdpCfg3 && seq.writes[i].value == kSdpCfg3UpdateSdp) {
      idxUpdate = static_cast<int>(i);
    }
    if (seq.writes[i].offset == kRegAudioCfg && seq.writes[i].value == kAudioCfgEnable) {
      idxAudioEn = static_cast<int>(i);
    }
  }
  assert(idxAcr >= 0 && idxSdp > idxAcr && idxUpdate > idxSdp && idxAudioEn > idxUpdate);
  assert(idxAudioEn == static_cast<int>(seq.count) - 1);

  // Safe mute / teardown before PHY power-down or sleep.
  AudioProgramSequence td{};
  buildAudioTeardownSequence(td);
  assert(td.count == 5u);
  assert(td.writes[0].offset == kRegAudioCfg && td.writes[0].value == 0u);
  assert(td.writes[1].offset == kRegSdpCfg && td.writes[1].value == 0u);
  assert(td.writes[2].offset == kRegSdpCfg3 && td.writes[2].value == kSdpCfg3UpdateSdp);
  assert(td.writes[3].offset == kRegSdpCfg3 && td.writes[3].value == 0u);
  assert(td.writes[4].offset == kRegAudioAcrCtrl && td.writes[4].value == 0u);

  // CoreAudio HAL endpoint contract sanity check.
  PianoDpAudioEndpointContract hal{};
  assert(hal.version == PianoDpAudioEndpointContract::kContractVersion);
  assert(!hal.bootArgEnabled && !hal.audioActive && hal.muted);
}

void testIec60958AndHdmiNctsTable() {
  Iec60958ChannelStatus cs48{};
  assert(encodeIec60958ChannelStatus(48000u, 16u, false, cs48));
  assert(cs48.valid && cs48.bytes[0] == 0x04u && cs48.bytes[3] == 0x02u && cs48.bytes[4] == 0xD2u);

  Iec60958ChannelStatus cs44{};
  assert(encodeIec60958ChannelStatus(44100u, 24u, false, cs44));
  assert(cs44.valid && cs44.bytes[3] == 0x00u && cs44.bytes[4] == 0xFBu);

  Iec60958ChannelStatus cs96{};
  assert(encodeIec60958ChannelStatus(96000u, 24u, true, cs96));
  assert(cs96.valid && cs96.bytes[0] == 0x00u && cs96.bytes[3] == 0x0Au && cs96.bytes[4] == 0x5Bu);

  Iec60958ChannelStatus csBad{};
  assert(!encodeIec60958ChannelStatus(22050u, 16u, false, csBad));
  assert(!encodeIec60958ChannelStatus(48000u, 32u, false, csBad));

  HdmiAcrNcts ncts{};
  assert(lookupHdmiNcts(48000u, 148500u, ncts) && ncts.n == 6144u && ncts.cts == 148500u);
  assert(lookupHdmiNcts(48000u, 297000u, ncts) && ncts.n == 6144u && ncts.cts == 297000u);
  assert(lookupHdmiNcts(48000u, 594000u, ncts) && ncts.n == 6144u && ncts.cts == 594000u);
  assert(lookupHdmiNcts(44100u, 148500u, ncts) && ncts.n == 6272u && ncts.cts == 165000u);
  assert(lookupHdmiNcts(44100u, 297000u, ncts) && ncts.n == 6272u && ncts.cts == 330000u);
  assert(lookupHdmiNcts(96000u, 297000u, ncts) && ncts.n == 12288u && ncts.cts == 297000u);
  assert(lookupHdmiNcts(96000u, 594000u, ncts) && ncts.n == 12288u && ncts.cts == 594000u);
  assert(!lookupHdmiNcts(48000u, 0u, ncts));
}

}  // namespace

int main() {
  testRs1513ParityAll256Bytes();
  testAudioInfoframePacket();
  testAcrMaudNaudMatrix();
  testBootArgGatingAndRegisterSequence();
  testIec60958AndHdmiNctsTable();
#ifdef TEST_PATCHED_DP
  static_assert(kRegAudioInfoframe2 < pianodp::kDpLinkBytes, "Audio SDP register offsets exceed kDpLinkBytes");
  AudioProgramSequence seq{};
  assert(buildAudioEnableSequence(pianodp::kRateHbr2 * 100u, {48000u, 2u, 24u, 0x00u, false}, true, true, seq));
  for (size_t i = 0; i < seq.count; ++i) {
    assert(seq.writes[i].offset + 4u <= pianodp::kDpLinkBytes);
  }
  printf("test_dp_audio_sdp_host [PATCHED_DP]: OK\n");
#else
  printf("test_dp_audio_sdp_host [STANDALONE]: OK\n");
#endif
  return 0;
}
