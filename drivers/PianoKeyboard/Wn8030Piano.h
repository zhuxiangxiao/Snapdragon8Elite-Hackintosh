// SPDX-License-Identifier: BSD-2-Clause-Patent
// The Nanosic WN8030 keyboard-cover controller as piano (Xiaomi Pad 8 Pro) wires it: the message codec only (no I/O, no waits), so
// tests/keyboard_host.cpp runs all of it on the host.
//
// The controller is an MCU on I2C (client 0x4c on i2c@a98000, QUP1 SE6) whose boot ROM takes a RAM image (MCU_Upgrade.bin) over I2C at
// every power-up; the firmware then raises GPIO97 for each 68-byte frame it has and the host reads it from register 0x4c. Facts and
// their sources (package/PianoKeyboard/UPSTREAM):
//   boot ROM: commands {0x5c, cmd} (0x04 id, 0x05 state, 0x08 verify, 0x09 boot), the id/state read back from register 0x5c; id 0xc8,
//     states 0 idle, 1 header taken, 3 image verified; the header {0x5c, 0x06, ...65 bytes} and 503-byte data blocks
//     {0x5c, 0x07, offset BE32, length BE32, data, zero padding to 512}            (UniXNU-sheng Wn8030.c, Project-SunUEFI PianoPogoMcu.c)
//   runtime commands: 66 bytes {0x32, 0, 0x4e, 0x31, 0x80, 0x38, cmd, 1, value, sum8 of bytes 2..8, zeros} written to register 0x4c on
//     piano (0x5c on sheng)                                                       (SunUEFI PianoPogoMcu.c; the v1.1.0 Linux module, spec)
//   piano frames: byte 0 & 0x7f = 0x57, byte 2 a frame type (0 = nothing; 0x39, 0x4a, 0x5b or 0x6c), then reports packed from byte 3,
//     each sized by its ID: 0x02 mouse 8, 0x05 keyboard 9, 0x06 consumer 5, 0x19 touchpad 27, 0x22 vendor 16, 0x23 vendor 32, 0x24 and
//     0x26 vendor to the end of the frame; ID 0 ends the frame. A frame with reports means "read again".  (the v1.1.0 Linux module, spec)
//   frame trailer: byte 67 = the byte sum of bytes 2..66, and a vendor message {id, ?, 0x38, 0x80, kind, length, payload} ends in the
//     byte sum of its bytes 0..5+length (both seen on every captured frame, 2026-11-11; Linux checks neither, nor does this driver:
//     a mismatch is only counted, frameSumOk)
//   reports: keyboard {5, modifiers, 0, six usages}; consumer {6, usage LE16, 2 more bytes}; mouse {2, buttons, X, Y, wheel: LE16
//     relative}; touchpad {0x19, buttons (bit 0 left, 1 right), three fingers of {flags (bit 0 tip, 1 in range, 2 confidence), contact
//     id, 2 unused bytes, X LE16 0..3199, Y LE16 0..2135}, contact count}   (the module's piano HID descriptors, decoded; spec)
//   vendor messages: {id, ?, 0x38, 0x80, kind, length, payload...}, at least 12 bytes: kind 0xa2 attach (byte 9 bit 0: the cover is
//     on, as the v1.1.0 module reads it; captured 0x23), 0x64 accelerometer, 0x24 / 0x31 / 0x32 authentication (0x24's byte 6: 0x00
//     or 0x01 a first request, 0x64 a repeated one; unanswered by default, as piano's Ubuntu and UniXNU-sheng run; authInit/authS3t1
//     below on request). Seen on piano 2026-11-11 (logs/usb-console/20261111-084701-port0.txt), meaning inferred: after each
//     command the cover sends kind 0xf0 {command, 0} (an acknowledgement) and then the command's own kind {value} (its state:
//     0x21 01, 0x25 01, 0x2e fc); 0x28 {01} with each keyboard-power command; 0xa4 and 0x01 (byte 1 0x30) before and after attach
//   the keyboard report goes to the host as the controller sends it, except: an ErrorRollOver report (a key slot 1..3) keeps the
//     previous keys (what Linux's HID core does with it), and piano-keyboard-fnrow=1 makes Right Ctrl + 1..0 - = into F1..F12 (the
//     newer Linux port's "missing Fn layer"; v1.1.0 passes the keys through, which is the default here)
#ifndef PIANO_KEYBOARD_WN8030_H
#define PIANO_KEYBOARD_WN8030_H
#include <stddef.h>
#include <stdint.h>

namespace pianokeyboard {

constexpr uint8_t kAddress = 0x4c, kRegBoot = 0x5c, kRegRuntime = 0x4c;
constexpr unsigned kFrameBytes = 68;
constexpr uint8_t kBootId = 0xc8;
enum : uint8_t { kRomId = 0x04, kRomState = 0x05, kRomHeader = 0x06, kRomData = 0x07, kRomVerify = 0x08, kRomBoot = 0x09 };
enum : uint8_t { kStateIdle = 0, kStateHeader = 1, kStateVerified = 3 };

// The RAM image: "NANO IC" header at 0x7fc0 (code size LE32 at +48, its byte sum LE32 at +52), the code from 0x8000.
constexpr uint32_t kImageHeader = 0x7fc0, kImageCode = 0x8000, kImageMaxCode = 0x10000;
constexpr unsigned kHeaderWire = 66, kDataWire = 513, kDataChunk = 503, kCommandWire = 67;   // the register byte included

enum : uint8_t { kCmdTouchpad = 0x21, kCmdBacklight = 0x23, kCmdKeyboardPower = 0x25, kCmdIndicator = 0x2e };
enum : uint8_t { kLedCapsOn = 0xfd, kLedCapsOff = 0xfc, kLedMicOn = 0xf7, kLedMicOff = 0xf3 };

enum : uint8_t { kIdMouse = 0x02, kIdKeyboard = 0x05, kIdConsumer = 0x06, kIdTouchpad = 0x19 };
constexpr unsigned kKeyboardBytes = 9, kConsumerBytes = 3, kMouseBytes = 8, kTouchpadBytes = 27, kFingers = 3;
constexpr unsigned kTouchXMax = 3199, kTouchYMax = 2135;

inline uint8_t sum8(const uint8_t *p, unsigned n)
{
  uint8_t s = 0;
  for (unsigned i = 0; i < n; ++i) s = uint8_t(s + p[i]);
  return s;
}
inline uint32_t le32(const uint8_t *p) { return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24; }
inline uint16_t le16(const uint8_t *p) { return uint16_t(p[0] | p[1] << 8); }
inline void putLe16(uint8_t *p, uint32_t v) { p[0] = uint8_t(v); p[1] = uint8_t(v >> 8); }
inline void putLe32(uint8_t *p, uint32_t v) { putLe16(p, v); putLe16(p + 2, v >> 16); }
inline void putBe32(uint8_t *p, uint32_t v) { p[0] = uint8_t(v >> 24); p[1] = uint8_t(v >> 16); p[2] = uint8_t(v >> 8); p[3] = uint8_t(v); }
inline void zero(uint8_t *p, unsigned n) { for (unsigned i = 0; i < n; ++i) p[i] = 0; }

// ---------------------------------------------------------------------------------------------------------------- the RAM image
// 0 and the code size, or the failed check: -1 size, -2 magic, -3 code size (zero, over 64 KiB, not a whole word, past the file),
// -4 the header's byte sum of the code.
inline int imageCheck(const uint8_t *image, uint32_t size, uint32_t *codeBytes)
{
  static const uint8_t magic[7] = {'N', 'A', 'N', 'O', ' ', 'I', 'C'};
  if (!image || size < kImageCode + 4) return -1;
  const uint8_t *h = image + kImageHeader;
  for (unsigned i = 0; i < 7; ++i)
    if (h[i] != magic[i]) return -2;
  const uint32_t code = le32(h + 48);
  if (!code || code > kImageMaxCode || (code & 3) || code > size - kImageCode) return -3;
  uint32_t sum = 0;
  for (uint32_t i = 0; i < code; ++i) sum += image[kImageCode + i];
  if (sum != le32(h + 52)) return -4;
  *codeBytes = code;
  return 0;
}

// {0x5c, 0x06, magic[7], chip 0x8140, source 0x2345, destination 0x40, code size, entry, pid/vid, version, ..., the code's word sum
// at +53, the byte sum of bytes 1..63 at +64}: 66 bytes.
inline void headerCommand(uint8_t out[kHeaderWire], const uint8_t *image, uint32_t codeBytes)
{
  const uint8_t *h = image + kImageHeader;
  zero(out, kHeaderWire);
  out[0] = kRegBoot;
  uint8_t *c = out + 1;
  c[0] = kRomHeader;
  for (unsigned i = 0; i < 7; ++i) c[1 + i] = h[i];
  putLe16(c + 8, 0x8140);
  putLe32(c + 10, 0x2345);
  putLe32(c + 14, 0x40);
  putLe32(c + 18, codeBytes);
  for (unsigned i = 0; i < 4; ++i) c[22 + i] = h[21 + i];   // entry point
  for (unsigned i = 0; i < 4; ++i) c[26 + i] = h[25 + i];   // product and vendor id
  c[30] = h[29];
  c[31] = h[30];                                            // version
  uint32_t words = 0;
  for (uint32_t i = 0; i < codeBytes; i += 4) words += le32(image + kImageCode + i);
  putLe32(c + 53, words);
  c[64] = sum8(c + 1, 63);
}

// The data block for the code at offset: 513 bytes to write; returns the code bytes it carries (0: offset past the end).
inline unsigned dataCommand(uint8_t out[kDataWire], const uint8_t *image, uint32_t codeBytes, uint32_t offset)
{
  if (offset >= codeBytes) return 0;
  const unsigned n = codeBytes - offset < kDataChunk ? codeBytes - offset : kDataChunk;
  zero(out, kDataWire);
  out[0] = kRegBoot;
  out[1] = kRomData;
  putBe32(out + 2, offset);
  putBe32(out + 6, n);
  for (unsigned i = 0; i < n; ++i) out[10 + i] = image[kImageCode + offset + i];
  return n;
}

// A runtime message with its register byte, 67 bytes to write: {0x32, 0, channel, 0x31, 0x80, 0x38, cmd, length, payload, the byte
// sum of bytes 2.. up to the payload's end}. Channel 0x4e carries the control commands, 0x4f the authentication messages. Returns
// false for a payload over 57 bytes.
constexpr uint8_t kChannelControl = 0x4e, kChannelAuth = 0x4f;
inline bool message(uint8_t out[kCommandWire], uint8_t channel, uint8_t cmd, const uint8_t *payload, unsigned length)
{
  if (length > kCommandWire - 10) return false;
  zero(out, kCommandWire);
  out[0] = kRegRuntime;
  uint8_t *f = out + 1;
  f[0] = 0x32; f[2] = channel; f[3] = 0x31; f[4] = 0x80; f[5] = 0x38;
  f[6] = cmd; f[7] = uint8_t(length);
  for (unsigned i = 0; i < length; ++i) f[8 + i] = payload[i];
  f[8 + length] = sum8(f + 2, 6 + length);
  return true;
}
// A control command of one value byte.
inline void command(uint8_t out[kCommandWire], uint8_t cmd, uint8_t value) { message(out, kChannelControl, cmd, &value, 1); }

// Authentication, as the Linux driver answers when its userspace helper has /dev/nanosic_auth open (without it, as on piano's Ubuntu
// v1.1.0, it answers nothing): the cover's request (vendor kind 0x24) gets the init {0x31, "MIAUTH"}; the cover's init reply (0x31,
// its 16-byte UID at +8) gets {0x32: key meta 00 00 00 02, a fixed 16-byte host challenge} ("offline auth"); the cover's challenge
// (0x32, 16 bytes at +22) needs a 16-byte token {0x33} that only the helper computes (a secret this driver does not have).
enum : uint8_t { kAuthInit = 0x31, kAuthS3t1 = 0x32, kAuthS5t1 = 0x33 };
inline void authInit(uint8_t out[kCommandWire])
{
  static const uint8_t miauth[6] = {'M', 'I', 'A', 'U', 'T', 'H'};
  message(out, kChannelAuth, kAuthInit, miauth, sizeof miauth);
}
inline constexpr uint8_t kKeyMetaOnlineV2[4] = {0x40, 0x00, 0x00, 0x02};
inline constexpr uint8_t kKeyMetaOfflineV2[4] = {0x00, 0x00, 0x00, 0x02};
inline void authS3t1With(uint8_t out[kCommandWire], const uint8_t keyMeta[4], const uint8_t hostChallenge[16])
{
  uint8_t payload[20];
  for (unsigned i = 0; i < 4; ++i) payload[i] = keyMeta[i];
  for (unsigned i = 0; i < 16; ++i) payload[4 + i] = hostChallenge[i];
  message(out, kChannelAuth, kAuthS3t1, payload, sizeof payload);
}
inline void authS3t1(uint8_t out[kCommandWire])
{
  static const uint8_t offlineChallenge[16] = {0x80, 0x3d, 0x84, 0x36, 0x29, 0x82, 0xde, 0x6a,
                                               0x0e, 0x68, 0x1d, 0x3d, 0x6b, 0x32, 0xa5, 0xa6};
  authS3t1With(out, kKeyMetaOfflineV2, offlineChallenge);
}
inline void authS5t1(uint8_t out[kCommandWire], const uint8_t token[16])
{
  message(out, kChannelAuth, kAuthS5t1, token, 16);
}

// The control commands sent when the cover attaches, in order: keyboard power (as every 12 s after), the Caps Lock LED as macOS
// has it, the touchpad on (value; 2: not sent), the mic LED off, the backlight 0..100 (over 100: not sent). The v1.1.0 module's
// attach and input-state work send the same set (touchpad, Caps, mic, backlight; keyboard power from its 12 s worker); keyboard
// power first is what piano ran on 2026-11-11 (each acknowledged, kind 0xf0).
struct Command {
  uint8_t cmd, value;
  const char *what;
};
inline unsigned attachCommands(bool caps, uint32_t touchpad, uint32_t backlight, Command out[5])
{
  unsigned n = 0;
  out[n++] = {kCmdKeyboardPower, 1, "keyboard power"};
  out[n++] = {kCmdIndicator, caps ? kLedCapsOn : kLedCapsOff, "caps lock LED"};
  if (touchpad != 2) out[n++] = {kCmdTouchpad, uint8_t(touchpad), "touchpad"};
  out[n++] = {kCmdIndicator, kLedMicOff, "mic LED"};
  if (backlight <= 100) out[n++] = {kCmdBacklight, uint8_t(backlight), "backlight"};
  return n;
}

// ---------------------------------------------------------------------------------------------------------------------- frames
struct Report {
  uint8_t id, length;   // length in the frame, ID included
  const uint8_t *bytes;
};
enum class Frame : uint8_t { empty, reports, badMagic, badType, unknownId, overrun };
inline const char *frameName(Frame f)
{
  switch (f) {
  case Frame::empty: return "empty";
  case Frame::reports: return "reports";
  case Frame::badMagic: return "bad magic";
  case Frame::badType: return "bad frame type";
  case Frame::unknownId: return "unknown report id";
  case Frame::overrun: return "report past the frame";
  }
  return "?";
}

// The size of a report in a piano frame by its ID (0: not a known ID); rest is what is left of the frame.
inline unsigned reportSize(uint8_t id, unsigned rest)
{
  switch (id) {
  case kIdMouse: return kMouseBytes;
  case kIdKeyboard: return kKeyboardBytes;
  case kIdConsumer: return 5;
  case kIdTouchpad: return kTouchpadBytes;
  case 0x22: return 16;
  case 0x23: return 32;
  case 0x24: case 0x26: return rest;
  default: return 0;
  }
}

// The frame's trailer checksum (byte 67 = sum8 of bytes 2..66), seen on the captured frames; not a condition for anything.
inline bool frameSumOk(const uint8_t frame[kFrameBytes]) { return sum8(frame + 2, kFrameBytes - 3) == frame[kFrameBytes - 1]; }

// Splits one frame into its reports (at most capacity). The last byte belongs to the transport checksum.
inline Frame unpackFrame(const uint8_t frame[kFrameBytes], Report *out, unsigned capacity, unsigned *count)
{
  *count = 0;
  if (frame[0] == 0x00 || frame[0] == 0xff) return Frame::empty;   // nothing pending (a read without an edge)
  if ((frame[0] & 0x7f) != 0x57) return Frame::badMagic;
  const uint8_t type = frame[2];
  if (!type) return Frame::empty;
  if (type != 0x39 && type != 0x4a && type != 0x5b && type != 0x6c) return Frame::badType;
  constexpr unsigned end = kFrameBytes - 1;
  for (unsigned at = 3; at < end && frame[at];) {
    const unsigned size = reportSize(frame[at], end - at);
    if (!size) return Frame::unknownId;
    if (size > end - at) return Frame::overrun;
    if (*count < capacity) out[(*count)++] = {frame[at], uint8_t(size), frame + at};
    at += size;
  }
  return *count ? Frame::reports : Frame::empty;
}

enum class Vendor : uint8_t { none, attach, accel, authRequest, authInit, authChallenge, authResult, ack, state, other };
inline const char *vendorName(Vendor v)
{
  switch (v) {
  case Vendor::none: return "-";
  case Vendor::attach: return "attach";
  case Vendor::accel: return "accelerometer";
  case Vendor::authRequest: return "auth request";
  case Vendor::authInit: return "auth init";
  case Vendor::authChallenge: return "auth challenge";
  case Vendor::authResult: return "auth result";
  case Vendor::ack: return "command ack";
  case Vendor::state: return "command state";
  case Vendor::other: return "other";
  }
  return "?";
}
// A vendor message (IDs 0x22, 0x23, 0x24, 0x26): its kind and, for an attach message, the state (1 on, 0 off). Under 12 bytes or
// without the 0x38 0x80 route it is "other" (Linux ignores those). Ubuntu's WN8030 driver calls byte 9 bit 0 the MCU connected
// bit; SW_TABLET_MODE is its inverse.
inline bool connectedBit(uint8_t state) { return (state & 1u) != 0; }
inline bool tabletMode(uint8_t state) { return !connectedBit(state); }
// The Ubuntu DT describes the folio switch as GPIO_ACTIVE_LOW: the idle/open level is high.
// Keep this conversion in the portable header so the host tests cover the polarity used by the
// MMIO driver as well as the WN8030 report decoder.
inline bool hallOpenFromRaw(uint32_t raw, bool activeLow) { return activeLow ? (raw & 1u) != 0 : (raw & 1u) == 0; }
inline Vendor vendorKind(const Report &r, int *attached)
{
  *attached = -1;
  if (r.id != 0x22 && r.id != 0x23 && r.id != 0x24 && r.id != 0x26) return Vendor::none;
  if (r.length < 12 || r.bytes[2] != 0x38 || r.bytes[3] != 0x80) return Vendor::other;
  switch (r.bytes[4]) {
  case 0xa2: *attached = connectedBit(r.bytes[9]) ? 1 : 0; return Vendor::attach;
  case 0x64: return Vendor::accel;
  case 0x24: return Vendor::authRequest;
  case 0x31: return Vendor::authInit;
  case 0x32: return Vendor::authChallenge;
  case 0x22: return Vendor::authResult;
  case 0xf0: return Vendor::ack;
  case kCmdTouchpad: case kCmdBacklight: case kCmdKeyboardPower: case kCmdIndicator: return Vendor::state;
  default: return Vendor::other;
  }
}
inline int authResultCode(const Report &r)
{
  int attached = -1;
  if (vendorKind(r, &attached) != Vendor::authResult || r.length < 8 || r.bytes[5] < 1) return -1;
  return int(r.bytes[6]);
}
inline int authRequestTag(const Report &r)
{
  int attached = -1;
  if (vendorKind(r, &attached) != Vendor::authRequest || r.length < 8 || r.bytes[5] < 1) return -1;
  return int(r.bytes[6]);
}
// Whether a vendor message carries authentication material (the cover's UID, a challenge): never logged in full.
inline bool authPayload(const Report &r)
{
  int attached;
  const Vendor v = vendorKind(r, &attached);
  return v == Vendor::authInit || v == Vendor::authChallenge;
}

// piano-keyboard-auth=1: the answer to an authentication message, as the Linux driver gives it with its helper open. A request
// (0x24, any value) gets the init; the cover's init reply (0x31, its UID at +8: at least 24 bytes) gets the offline s3t1; the
// cover's challenge (0x32, 16 bytes at +22: at least 38) would need the helper's token, which is not sent.
enum class AuthStep : uint8_t { none, init, s3t1, challenge, tooShort };
inline AuthStep authReply(const Report &r, uint8_t wire[kCommandWire])
{
  int attached;
  switch (vendorKind(r, &attached)) {
  case Vendor::authRequest: authInit(wire); return AuthStep::init;
  case Vendor::authInit:
    if (r.length < 24) return AuthStep::tooShort;
    authS3t1(wire);
    return AuthStep::s3t1;
  case Vendor::authChallenge: return r.length < 38 ? AuthStep::tooShort : AuthStep::challenge;
  default: return AuthStep::none;
  }
}

enum class MiAuthStage : uint8_t { idle, sentInit, waitingChallenge, sentS3t1, waitingToken, done };
enum class MiAuthAction : uint8_t { nothing, sendInit, askChallenge, sendS3t1, askToken, sendToken };

struct MiAuth {
  static constexpr uint32_t kTimeoutMs = 5000u;
  static constexpr uint32_t kStrikeCooldownMs = 5000u;
  uint32_t gen = 0;
  MiAuthStage stage = MiAuthStage::idle;
  uint64_t sinceMs = 0;
  uint8_t uid[16]{};
  uint8_t keyMeta1[4]{};
  uint8_t keyMeta2[4]{};
  uint8_t hostChallenge[16]{};
  uint8_t kbdToken[16]{};
  uint8_t challenge[16]{};
  uint8_t token[16]{};
  uint32_t requests = 0, unanswered = 0, rounds = 0, completed = 0, timeouts = 0, stale = 0, failed = 0, coalesced = 0;
  bool verified = false, haveReqMs = false, onlineMode = false;
  uint32_t accepted = 0, rejected = 0, unverifiedRequests = 0, consecutiveEmpty = 0;
  uint64_t lastCountedReqMs = 0;
  int lastReqTag = -1;

  static bool isKeyMetaOnlineV2(const uint8_t km[4])
  {
    return km[0] == kKeyMetaOnlineV2[0] && km[1] == kKeyMetaOnlineV2[1] && km[2] == kKeyMetaOnlineV2[2] &&
           km[3] == kKeyMetaOnlineV2[3];
  }

  bool supportsOnlineV2() const { return isKeyMetaOnlineV2(keyMeta1) || isKeyMetaOnlineV2(keyMeta2); }

  void wipeMaterial()
  {
    for (unsigned i = 0; i < 16; ++i) uid[i] = hostChallenge[i] = kbdToken[i] = challenge[i] = token[i] = 0;
    for (unsigned i = 0; i < 4; ++i) keyMeta1[i] = keyMeta2[i] = 0;
  }

  bool inFlight() const
  {
    return stage == MiAuthStage::sentInit || stage == MiAuthStage::waitingChallenge || stage == MiAuthStage::sentS3t1 ||
           stage == MiAuthStage::waitingToken;
  }

  void noteAuthRequest(const Report &r, uint64_t nowMs)
  {
    lastReqTag = authRequestTag(r);
    if (!verified && (!haveReqMs || nowMs - lastCountedReqMs >= kStrikeCooldownMs)) {
      haveReqMs = true;
      lastCountedReqMs = nowMs;
      ++unverifiedRequests;
    }
  }

  bool onAuthResult(int code, uint64_t nowMs)
  {
    if (code == 1) {
      verified = true;
      unverifiedRequests = 0;
      haveReqMs = false;
      lastCountedReqMs = 0;
      consecutiveEmpty = 0;
      ++accepted;
      stage = MiAuthStage::done;
      sinceMs = nowMs;
      return true;
    }
    if (code == 0) {
      verified = false;
      consecutiveEmpty = 2u;
      if (unverifiedRequests < 6u) unverifiedRequests = 6u;
      ++rejected;
      stage = MiAuthStage::idle;
      sinceMs = nowMs;
    }
    return false;
  }

  MiAuthAction onReport(const Report &r, uint8_t wire[kCommandWire], uint64_t nowMs, bool ready,
                        bool onlineReady = false, bool offlineReady = true)
  {
    switch (authReply(r, wire)) {
    case AuthStep::init:
      ++requests;
      noteAuthRequest(r, nowMs);
      if (verified || consecutiveEmpty >= 2u || !ready || (!onlineReady && !offlineReady)) {
        if (!verified && consecutiveEmpty < 2u && (!ready || (!onlineReady && !offlineReady))) ++unanswered;
        return MiAuthAction::nothing;
      }
      if (inFlight() && nowMs - sinceMs < kTimeoutMs) {
        ++coalesced;
        return MiAuthAction::nothing;
      }
      ++gen;
      onlineMode = false;
      stage = MiAuthStage::sentInit;
      sinceMs = nowMs;
      ++rounds;
      return MiAuthAction::sendInit;
    case AuthStep::s3t1:
      if (stage != MiAuthStage::sentInit || r.length < 24) return MiAuthAction::nothing;
      for (unsigned i = 0; i < 16; ++i) uid[i] = r.bytes[8 + i];
      if (r.length >= 32) {
        for (unsigned i = 0; i < 4; ++i) {
          keyMeta1[i] = r.bytes[24 + i];
          keyMeta2[i] = r.bytes[28 + i];
        }
      } else {
        for (unsigned i = 0; i < 4; ++i) keyMeta1[i] = keyMeta2[i] = 0;
      }
      if (supportsOnlineV2() && onlineReady) {
        onlineMode = true;
        stage = MiAuthStage::waitingChallenge;
        sinceMs = nowMs;
        return MiAuthAction::askChallenge;
      }
      if (offlineReady) {
        onlineMode = false;
        authS3t1(wire);
        stage = MiAuthStage::sentS3t1;
        sinceMs = nowMs;
        return MiAuthAction::sendS3t1;
      }
      ++failed;
      ++consecutiveEmpty;
      onlineMode = false;
      stage = MiAuthStage::idle;
      sinceMs = nowMs;
      wipeMaterial();
      return MiAuthAction::nothing;
    case AuthStep::challenge:
      if (stage != MiAuthStage::sentS3t1 || r.length < 38) return MiAuthAction::nothing;
      for (unsigned i = 0; i < 16; ++i) {
        kbdToken[i] = r.bytes[6 + i];
        challenge[i] = r.bytes[22 + i];
      }
      stage = MiAuthStage::waitingToken;
      sinceMs = nowMs;
      return MiAuthAction::askToken;
    default:
      return MiAuthAction::nothing;
    }
  }

  MiAuthAction onChallenge(uint32_t chalGen, int status, const uint8_t hostChal[16], uint8_t wire[kCommandWire],
                           uint64_t nowMs, bool offlineFallback = false)
  {
    if (chalGen != gen || stage != MiAuthStage::waitingChallenge) { ++stale; return MiAuthAction::nothing; }
    if (status == 0 && hostChal) {
      for (unsigned i = 0; i < 16; ++i) hostChallenge[i] = hostChal[i];
      authS3t1With(wire, kKeyMetaOnlineV2, hostChallenge);
      onlineMode = true;
      stage = MiAuthStage::sentS3t1;
      sinceMs = nowMs;
      return MiAuthAction::sendS3t1;
    }
    if (offlineFallback) {
      authS3t1(wire);
      onlineMode = false;
      stage = MiAuthStage::sentS3t1;
      sinceMs = nowMs;
      return MiAuthAction::sendS3t1;
    }
    ++failed;
    ++consecutiveEmpty;
    onlineMode = false;
    stage = MiAuthStage::idle;
    sinceMs = nowMs;
    wipeMaterial();
    return MiAuthAction::nothing;
  }

  MiAuthAction onToken(uint32_t tokGen, int status, const uint8_t tok[16], uint64_t nowMs)
  {
    if (tokGen != gen || stage != MiAuthStage::waitingToken) { ++stale; return MiAuthAction::nothing; }
    if (status != 0 || !tok) {
      ++failed;
      ++consecutiveEmpty;
      onlineMode = false;
      stage = MiAuthStage::idle;
      sinceMs = nowMs;
      wipeMaterial();
      return MiAuthAction::nothing;
    }
    consecutiveEmpty = 0;
    for (unsigned i = 0; i < 16; ++i) token[i] = tok[i];
    return MiAuthAction::sendToken;
  }

  void sentToken(uint8_t wire[kCommandWire], uint64_t nowMs)
  {
    authS5t1(wire, token);
    wipeMaterial();
    onlineMode = false;
    stage = MiAuthStage::done;
    sinceMs = nowMs;
    ++completed;
  }

  void reset()
  {
    ++gen;
    stage = MiAuthStage::idle;
    onlineMode = false;
    wipeMaterial();
  }

  void resetAfterCycle()
  {
    reset();
    unverifiedRequests = 0;
    haveReqMs = false;
    lastCountedReqMs = 0;
  }

  void resetForDetach()
  {
    resetAfterCycle();
    verified = false;
    consecutiveEmpty = 0;
    lastReqTag = -1;
  }

  void tick(uint64_t nowMs)
  {
    if (stage == MiAuthStage::idle || stage == MiAuthStage::done || nowMs - sinceMs < kTimeoutMs) return;
    stage = MiAuthStage::idle;
    onlineMode = false;
    ++gen;
    ++timeouts;
    wipeMaterial();
  }
};

// Non-disruptive WN8030 cover power-refresh safeguard: when the cover firmware repeatedly requests MiAuth without receiving an
// accepted token (e.g. an unprovisioned RPMB unit), cycling 0x25=0 -> 0x25=1 with gpio3 kept HIGH and the macOS HID devices
// kept attached resets the cover's ~7-minute strike counter before hardware lock.
struct AuthRefresh {
  uint32_t softStrikes = 4u, hardStrikes = 6u, idleQuietMs = 1500u;
  uint32_t baseOffMs = 500u, escalatedOffMs = 900u, settleMs = 450u;
  uint8_t phase = 0;   // 0 = idle, 1 = power-off wait, 2 = power-on settle
  uint64_t dueMs = 0;
  uint32_t cycles = 0;
  bool awaitingFirstReqAfterCycle = false;
  bool escalated = false;

  uint32_t currentOffMs() const { return escalated && escalatedOffMs > baseOffMs ? escalatedOffMs : baseOffMs; }

  void noteAuthRequestTag(int tag)
  {
    if (!awaitingFirstReqAfterCycle || tag < 0) return;
    awaitingFirstReqAfterCycle = false;
    if (tag == 0x64) escalated = true;
  }

  bool shouldStart(bool enabled, bool attached, bool coverRunning, const MiAuth &auth, uint64_t nowMs, uint64_t lastInputMs) const
  {
    if (!enabled || !attached || !coverRunning || phase != 0 || auth.verified) return false;
    if (auth.inFlight())
      return false;
    if (auth.unverifiedRequests < softStrikes) return false;
    const bool quiet = (lastInputMs == 0 || nowMs - lastInputMs >= idleQuietMs);
    return quiet || auth.unverifiedRequests >= hardStrikes;
  }

  void start(uint64_t nowMs)
  {
    phase = 1;
    dueMs = nowMs + currentOffMs();
    ++cycles;
  }

  bool shouldPowerOn(uint64_t nowMs) const { return phase == 1 && nowMs >= dueMs; }

  void markPoweredOn(uint64_t nowMs)
  {
    phase = 2;
    dueMs = nowMs + settleMs;
    awaitingFirstReqAfterCycle = true;
  }

  bool onAttachReport(bool connected)
  {
    if (phase == 0) return false;
    if (phase == 2 && connected) {
      phase = 0;
      dueMs = 0;
    }
    return true;
  }

  bool shouldFinishSettle(uint64_t nowMs) const { return phase == 2 && nowMs >= dueMs; }
  void finishSettle() { phase = 0; dueMs = 0; }
  void abort() { phase = 0; dueMs = 0; awaitingFirstReqAfterCycle = false; }

  uint32_t clampWaitMs(uint64_t nowMs, uint32_t waitMs) const
  {
    if (phase == 0) return waitMs;
    if (nowMs >= dueMs) return 1u;
    const uint64_t rem = dueMs - nowMs;
    uint32_t cap = rem < 20u ? uint32_t(rem) : 20u;
    return cap < waitMs ? cap : waitMs;
  }
};

// ---------------------------------------------------------------------------------------------------------- the keyboard report
// What goes to macOS for each controller keyboard report {5, modifiers, 0, six usages}: the same 9 bytes, except
//   - a report with ErrorRollOver (or POST Fail / Undefined: usages 1..3) in a key slot keeps the keys last sent, with the new
//     modifiers: the controller has more keys down than it can list, and the previous set is the best known state (Linux's HID core
//     ignores such an array the same way; macOS would see every held key released and pressed again);
//   - with fnRow: Right Ctrl (modifier bit 4) held makes 1..0, -, = (usages 0x1e..0x27, 0x2d, 0x2e) into F1..F12 (0x3a..0x45). A key
//     so made stays an F key until it is released, whatever Ctrl does meanwhile, and Right Ctrl is not reported while any is held
//     (no stray digit, no stuck F key, no Ctrl+F chord).
constexpr uint8_t kModLeftCtrl = 1u << 0, kModRightCtrl = 1u << 4;
class Keys {
 public:
  bool fnRow = false;
  // Returns true on rollover, when the input key slots cannot be used to detect new presses.
  bool filter(const uint8_t *in, uint8_t out[kKeyboardBytes])
  {
    for (unsigned i = 0; i < kKeyboardBytes; ++i) out[i] = in[i];
    bool rollover = false;
    for (unsigned i = 3; i < kKeyboardBytes; ++i) rollover = rollover || (in[i] >= 1 && in[i] <= 3);
    if (rollover) {
      ++rollovers_;
      for (unsigned i = 0; i < 6; ++i) out[3 + i] = sent_[i];
    } else if (fnRow) {
      uint16_t down = 0;
      for (unsigned i = 3; i < kKeyboardBytes; ++i) {
        const int slot = rowSlot(in[i]);
        if (slot < 0) continue;
        const uint16_t bit = uint16_t(1u << slot);
        down |= bit;
        if ((in[1] & kModRightCtrl) || (fn_ & bit)) {
          fn_ |= bit;
          out[i] = uint8_t(0x3a + slot);
        }
      }
      fn_ &= down;
    }
    if (fn_) out[1] &= uint8_t(~kModRightCtrl);
    for (unsigned i = 0; i < 6; ++i) sent_[i] = out[3 + i];
    mods_ = out[1];
    return rollover;
  }
  // A shortcut, Left Control + usage, on top of what is held: Control down, the key down, the key up, Control up (four reports,
  // so the system sees the modifier before the key). Returns 4.
  unsigned shortcut(uint8_t usage, uint8_t out[4][kKeyboardBytes]) const
  {
    for (unsigned r = 0; r < 4; ++r) {
      out[r][0] = kIdKeyboard;
      out[r][1] = r < 3 ? uint8_t(mods_ | kModLeftCtrl) : mods_;
      out[r][2] = 0;
      for (unsigned i = 0; i < 6; ++i) out[r][3 + i] = sent_[i];
    }
    unsigned slot = 5;
    for (unsigned i = 0; i < 6; ++i)
      if (!sent_[i]) { slot = i; break; }
    out[1][3 + slot] = usage;
    return 4;
  }
  // Whether a report puts a key down that was not down before (a modifier alone does not count), for the typing guard.
  static bool newKey(const uint8_t *before, const uint8_t *now)
  {
    for (unsigned i = 3; i < kKeyboardBytes; ++i) {
      if (now[i] <= 3) continue;
      bool held = false;
      for (unsigned j = 3; j < kKeyboardBytes && !held; ++j) held = before[j] == now[i];
      if (!held) return true;
    }
    return false;
  }
  void reset() { for (uint8_t &k : sent_) k = 0; fn_ = 0; mods_ = 0; }
  const uint8_t *sent() const { return sent_; }
  uint32_t rollovers() const { return rollovers_; }
  uint16_t fnHeld() const { return fn_; }

 private:
  static int rowSlot(uint8_t usage)
  {
    if (usage >= 0x1e && usage <= 0x27) return usage - 0x1e;   // 1..9, 0
    if (usage == 0x2d) return 10;                              // -
    if (usage == 0x2e) return 11;                              // =
    return -1;
  }
  uint8_t sent_[6] = {}, mods_ = 0;
  uint16_t fn_ = 0;
  uint32_t rollovers_ = 0;
};

// ------------------------------------------------------------------------------------------------------- the pointer for macOS
// macOS's HID event driver makes no pointer events of a touchpad's finger collections (UniXNU-sheng KeyboardCover.cpp: only Apple's
// own trackpads have a driver), so the touchpad becomes a relative mouse (HidDescriptors.h makeTouchpadDescriptor, 7 bytes, no
// report ID): {buttons (bit 0 left, 1 right, 2 middle), X LE16, Y LE16, wheel, AC pan}. macOS then accelerates it as a mouse of the
// declared resolution (HIDPointerResolution) and scrolls by the declared scroll resolution. Design from UniXNU-sheng Wn8030.c
// wn8030_pointer_report (one finger moves, two scroll, no jump when fingers change, palms lifted), for piano's 8-byte fingers, with:
//   - contacts: the first `contact count` (byte 26) of the three slots, as Linux's hid-multitouch reads this Windows-8 digitizer (a
//     contact not reported is lifted); a count of 0 right after one over three is that frame's continuation and changes nothing;
//     until the touchpad has sent a non-zero count the tip flags alone decide. A touching contact without confidence is a palm.
//   - scale: Y counts are scaled by 2/3 into X counts (the touchpad's HID descriptor: X 0..3199 over 94 mm, Y 0..2135 over 42 mm),
//     so a millimetre is the same on both axes; X counts per pointer count `divide` (1: 865 counts per inch of finger travel).
//   - scrolling: two fingers (three without gestures), one wheel / AC Pan count per `scrollCounts` X counts (5: ~0.15 mm, ten per
//     former line step), the direction of macOS's "natural" setting like a Mac trackpad (with natural on, the default, content
//     follows the fingers: fingers up = wheel up), `scrollInvert` flips both axes. The axis locks once 1.2 mm of travel shows one
//     dominant (twice the other), as Mac trackpads scroll straight; a diagonal start stays free. No inertia.
//   - the press (button 1): the left button, or the right one when it starts with two fingers down (kept until the press ends);
//     the second button is the right one; for `pressSettleMs` after the press changes the fingers move nothing (a clickpad's press
//     moves the contact). Two fingers more than `secondaryMm` apart press the left button (a finger resting elsewhere, not a
//     two-finger click).
//   - a resting thumb (`restingThumb`, 2026-11-12): a contact in the pad's bottom fifth (Y past `kRestY`, the edge nearest the
//     user) while another contact is above it is not counted at all: it neither makes a press a right click, nor turns one
//     finger's motion into scrolling, nor moves the fingers' mean. In attend4 9 of 31 presses had two fingers down, all without
//     motion and several with one at Y 1800-1914: right clicks where left clicks were meant.
//   - taps (`tap`): a touch of at most `tapMs` (220; 180 before 2026-11-12), `tapTravel` X counts of travel (150, ~4.4 mm; 85
//     before) and no press is a click: one finger left, two right, three middle. A tap the `tapVeto` hook refuses (the kext's:
//     a finger on the touch screen meanwhile, PianoTouchClient.h) sends nothing: attend1's three cover taps (33-56 ms) each came
//     inside a screen tap, 11-16 ms before the screen's own click (two clicks for one).
//   - typing (`typingMs`): a touch that starts within that time after a key went down is ignored (no motion, scroll, tap or
//     gesture; the press still works), as libinput's disable-while-typing.
//   - gestures (`gestures`): three fingers moving 9 mm, mostly along one axis, once per three-finger touch: up = Mission Control,
//     down = App Exposé, left = the Space to the right, right = the Space to the left (a Mac trackpad's three-finger swipes; the
//     kext sends Control + arrow through the keyboard device). Off: three fingers scroll; the swipe is still recognised for the log.
constexpr unsigned kPointerBytes = 7;
constexpr int32_t kYNum = 2, kYDen = 3;
constexpr int32_t kRestY = int32_t(kTouchYMax) * 4 / 5;   // the bottom fifth (after invertY): where a resting thumb lies
struct PointerConfig {
  int32_t divide = 1;          // touchpad X counts per pointer count
  int32_t scrollCounts = 5;    // X counts of finger travel per wheel / AC Pan count
  bool tap = true;
  bool invertX = false, invertY = false, scrollInvert = false, axisLock = true, gestures = false;
  bool restingThumb = true;    // a contact in the bottom fifth with another above it is not counted
  uint32_t typingMs = 250, pressSettleMs = 50;
  uint32_t tapMs = 220;        // a tap: at most this long ...
  uint32_t tapTravel = 150;    // ... and this much travel (X counts)
  uint32_t secondaryMm = 45;   // two fingers pressing farther apart than this: the left button
  // Asked before a tap is sent (the tap's duration in ms); true drops it. The kext's: a finger on the touch screen meanwhile.
  bool (*tapVeto)(void *context, uint32_t tapMs) = nullptr;
  void *tapVetoContext = nullptr;
  uint32_t pauseGapMs = 60;
};
enum class Swipe : uint8_t { none, up, down, left, right };
inline const char *swipeName(Swipe s)
{
  switch (s) {
  case Swipe::none: return "none";
  case Swipe::up: return "up (Mission Control, Control+Up)";
  case Swipe::down: return "down (App Expose, Control+Down)";
  case Swipe::left: return "left (the Space to the right, Control+Right)";
  case Swipe::right: return "right (the Space to the left, Control+Left)";
  }
  return "?";
}
// The keyboard usage (with Left Control) a swipe sends.
inline uint8_t swipeUsage(Swipe s)
{
  switch (s) {
  case Swipe::up: return 0x52;      // Up Arrow
  case Swipe::down: return 0x51;    // Down Arrow
  case Swipe::left: return 0x4f;    // Right Arrow: the next Space
  case Swipe::right: return 0x50;   // Left Arrow
  default: return 0;
  }
}
// One touch from the first finger down to the last one up, for the log.
struct Gesture {
  uint32_t ms, travel, moves, scrolls;   // duration; finger travel in X counts; pointer reports that moved, that scrolled
  int32_t x0, y0, x1, y1;                // where it started and ended (touchpad counts; the fingers' mean)
  uint8_t most, tap;                     // most fingers at once; the tap's button (1 left, 2 right, 4 middle; 0 none)
  bool pressed, typing;                  // the pad was pressed; ignored as typing
  uint8_t pressButton;                   // the press's button (1 left, 2 right; 0 no press)
  bool vetoed, rested;                   // a tap dropped by tapVeto; a resting thumb was left out

  Swipe swipe;                           // a three-finger swipe recognised (sent only with gestures on)
};
class Pointer {
 public:
  explicit Pointer(const PointerConfig &c = PointerConfig()) : cfg_(c) {}
  void configure(const PointerConfig &c) { cfg_ = c; }
  // A key went down (not a modifier alone): touches starting within typingMs are ignored.
  void keyTyped(uint64_t ms) { lastKeyMs_ = ms; typed_ = true; }
  // A touchpad report: up to two pointer reports (a tap: press, then release) into out; returns how many. A recognised
  // three-finger swipe (gestures on) is left for takeSwipe().
  unsigned touch(const uint8_t *tp, uint64_t ms, uint8_t out[2][kPointerBytes])
  {
    const bool paused = cfg_.pauseGapMs && fingers_ && (ms - atMs_ > cfg_.pauseGapMs);
    atMs_ = ms;
    const uint8_t count = tp[26];
    if (!count && continuation_) {
      continuation_ = false;
      ++continuations_;
      return 0;
    }
    continuation_ = count > kFingers;
    if (count) countSeen_ = true;
    const unsigned slots = count ? (count < kFingers ? count : kFingers) : (countSeen_ ? 0 : kFingers);
    // The touching contacts (lifted ones and palms out), in desktop orientation (invertX / invertY first).
    unsigned seen = 0;
    uint8_t ids[kFingers] = {};
    int32_t xs[kFingers] = {}, ys[kFingers] = {};
    bool palmFollowed = false;
    for (unsigned f = 0; f < slots; ++f) {
      const uint8_t *p = tp + 2 + 8 * f;
      if ((p[0] & 1) == 0) continue;   // lifted
      if ((p[0] & 4) == 0) {   // a palm: if it was a finger, its disappearance cannot finish a tap
        for (unsigned i = 0; i < fingers_; ++i) palmFollowed = palmFollowed || contacts_[i] == p[1];
        continue;
      }
      unsigned at = seen;
      for (; at && ids[at - 1] > p[1]; --at) {
        ids[at] = ids[at - 1];
        xs[at] = xs[at - 1];
        ys[at] = ys[at - 1];
      }
      ids[at] = p[1];
      xs[at] = cfg_.invertX ? int32_t(kTouchXMax) - int32_t(le16(p + 4)) : int32_t(le16(p + 4));
      ys[at] = cfg_.invertY ? int32_t(kTouchYMax) - int32_t(le16(p + 6)) : int32_t(le16(p + 6));
      ++seen;
    }
    // A resting thumb: in the bottom fifth while another contact is above it; left out of everything below.
    bool keep[kFingers] = {true, true, true};
    bool above = false;
    for (unsigned f = 0; f < seen; ++f) above = above || ys[f] < kRestY;
    bool rested = false;
    if (cfg_.restingThumb && above)
      for (unsigned f = 0; f < seen; ++f)
        if (ys[f] >= kRestY) { keep[f] = false; rested = true; }
    unsigned fingers = 0;
    int32_t x = 0, y = 0, fx[2] = {}, fy[2] = {};
    for (unsigned f = 0; f < seen; ++f) {
      if (!keep[f]) continue;
      ids[fingers] = ids[f];
      if (fingers < 2) { fx[fingers] = xs[f]; fy[fingers] = ys[f]; }
      x += xs[f];
      y += ys[f];
      ++fingers;
    }
    if (fingers) { x /= int32_t(fingers); y /= int32_t(fingers); }
    // A touch begins: a fresh gesture; one that starts right after typing is ignored to its end.
    if (fingers && !fingers_ && !touching_) {
      touching_ = true;
      downMs_ = ms;
      travel_ = 0;
      most_ = 0;
      pressed_ = false;
      palm_ = false;
      ignored_ = cfg_.typingMs && typed_ && ms - lastKeyMs_ < cfg_.typingMs;
      g_ = Gesture();
      g_.x0 = x;
      g_.y0 = y;
      g_.typing = ignored_;
    }
    if (palmFollowed) palm_ = true;
    if (fingers) { g_.x1 = x; g_.y1 = y; }
    if (fingers > most_) most_ = uint8_t(fingers);
    if (rested && touching_) g_.rested = true;
    if (tp[1] & 3) pressed_ = true;
    // The press (button 1): which button it is is decided when it starts; motion settles after each change. Two fingers far
    // apart (millimetres: 34 X counts, 51 Y counts each) are one finger pressing and one resting.
    const bool press = tp[1] & 1;
    if (press && !pressing_) {
      const int32_t dx = fx[1] - fx[0], dy = (fy[1] - fy[0]) * kYNum / kYDen;
      const int64_t far = int64_t(cfg_.secondaryMm) * 34;
      const bool apart = fingers == 2 && int64_t(dx) * dx + int64_t(dy) * dy > far * far;
      pressButton_ = fingers >= 2 && !apart ? 2 : 1;
      if (touching_) g_.pressButton = pressButton_;
    }
    if (press != pressing_ || bool(tp[1] & 2) != second_) settleUntil_ = ms + cfg_.pressSettleMs;
    pressing_ = press;
    second_ = tp[1] & 2;
    uint8_t buttons = press ? pressButton_ : 0;
    if (tp[1] & 2) buttons |= 2;
    const bool threeSwipe = fingers >= 3;
    bool same = fingers == fingers_;
    for (unsigned f = 0; same && f < fingers; ++f) same = ids[f] == contacts_[f];
    // A finger that came, went, swapped IDs, or paused starts from where it is: no jump.
    if (fingers != fingers_ || !same || paused) {
      moveX_ = moveY_ = scrollX_ = scrollY_ = 0;
      lockX_ = lockY_ = 0;
      lock_ = 0;
      swipeX0_ = x;
      swipeY0_ = y;
    } else if (fingers && (fingers > 1 || ids[0] == contacts_[0])) {
      const int32_t dx = x - x_, dy = y - y_;
      travel_ += uint32_t((dx < 0 ? -dx : dx) + ((dy < 0 ? -dy : dy) * kYNum + kYDen / 2) / kYDen);
      if (!ignored_ && ms >= settleUntil_) {
        if (threeSwipe) swipe(x, y);   // recognised either way; with gestures on three fingers do nothing else
        if (threeSwipe && cfg_.gestures) {
        } else if (fingers == 1) {
          moveX_ += dx;
          moveY_ += kYNum * dy;
        } else {
          const int32_t sign = cfg_.scrollInvert ? -1 : 1;
          scrollX_ += sign * dx;
          scrollY_ -= sign * kYNum * dy;
          lock(dx, dy);
        }
      }
    }
    bool tapped = !fingers && touching_ && cfg_.tap && !pressed_ && !ignored_ && !palm_ && ms - downMs_ <= cfg_.tapMs &&
                  travel_ <= cfg_.tapTravel;
    if (tapped && cfg_.tapVeto && cfg_.tapVeto(cfg_.tapVetoContext, uint32_t(ms - downMs_))) {
      tapped = false;
      g_.vetoed = true;
      ++vetoes_;
    }
    const uint8_t tapButton = most_ >= 3 ? 4 : most_ == 2 ? 2 : 1;
    if (!fingers && touching_) {
      touching_ = false;
      swipeDone_ = false;
      g_.ms = uint32_t(ms - downMs_);
      g_.travel = travel_;
      g_.most = most_;
      g_.pressed = pressed_;
      g_.tap = tapped && !buttons ? tapButton : 0;
      ++gestures_;
      gestureDone_ = true;
    }
    fingers_ = uint8_t(fingers);
    for (unsigned f = 0; f < fingers; ++f) contacts_[f] = ids[f];
    x_ = x;
    y_ = y;
    // Until the scroll axis is decided nothing scrolls; then only the locked axis (a free one: both).
    if (lock_ == 1) scrollX_ = 0;
    if (lock_ == 2) scrollY_ = 0;
    unsigned n = 0;
    const int32_t mx = take(&moveX_, cfg_.divide, 32767), my = take(&moveY_, kYDen * cfg_.divide, 32767);
    const bool scrolling = !cfg_.axisLock || lock_;
    const int32_t sy = scrolling ? take(&scrollY_, kYDen * cfg_.scrollCounts, 127) : 0;
    const int32_t sx = scrolling ? take(&scrollX_, cfg_.scrollCounts, 127) : 0;
    if (mx || my || sy || sx || buttons != buttons_) {
      buttons_ = buttons;
      put(out[n++], buttons, mx, my, sy, sx);
      if (mx || my) ++g_.moves;
      if (sx || sy) ++g_.scrolls;
    }
    if (tapped && !buttons) {
      n = 0;   // nothing moves at a lift: the tap's two reports are all
      put(out[n++], tapButton, 0, 0, 0, 0);
      put(out[n++], 0, 0, 0, 0, 0);
      ++taps_;
    }
    return n;
  }
  // The touch that just ended (once per touch), for the log.
  bool takeGesture(Gesture *g)
  {
    if (!gestureDone_) return false;
    gestureDone_ = false;
    *g = g_;
    return true;
  }
  // A three-finger swipe to send (gestures on), once.
  Swipe takeSwipe()
  {
    const Swipe s = pendingSwipe_;
    pendingSwipe_ = Swipe::none;
    return s;
  }
  // The MCU's own relative mouse report (ID 2): buttons, X, Y, wheel.
  static void mouse(const uint8_t *m, uint8_t out[kPointerBytes])
  {
    const int32_t wheel = int16_t(le16(m + 6));
    put(out, m[1] & 7, int16_t(le16(m + 2)), int16_t(le16(m + 4)), wheel > 127 ? 127 : wheel < -127 ? -127 : wheel, 0);
  }
  static void release(uint8_t out[kPointerBytes]) { put(out, 0, 0, 0, 0, 0); }
  // A detach: nothing held, nothing pending; the counters stay.
  void reset()
  {
    const uint32_t taps = taps_, gestures = gestures_, continuations = continuations_, swipes = swipes_, vetoes = vetoes_;
    const bool countSeen = countSeen_;
    *this = Pointer(cfg_);
    vetoes_ = vetoes;
    taps_ = taps;
    gestures_ = gestures;
    continuations_ = continuations;
    swipes_ = swipes;
    countSeen_ = countSeen;
  }
  uint32_t taps() const { return taps_; }
  uint32_t vetoes() const { return vetoes_; }
  uint32_t gestures() const { return gestures_; }
  uint32_t continuations() const { return continuations_; }
  uint32_t swipes() const { return swipes_; }

 private:
  // Three fingers: 300 X counts (~9 mm) from where three were first down, along an axis at least twice the other.
  void swipe(int32_t x, int32_t y)
  {
    if (swipeDone_) return;
    const int32_t dx = x - swipeX0_, dy = (y - swipeY0_) * kYNum / kYDen;
    const int32_t ax = dx < 0 ? -dx : dx, ay = dy < 0 ? -dy : dy;
    Swipe s = Swipe::none;
    if (ay >= 300 && ay >= 2 * ax) s = dy < 0 ? Swipe::up : Swipe::down;
    else if (ax >= 300 && ax >= 2 * ay) s = dx < 0 ? Swipe::left : Swipe::right;
    if (s == Swipe::none) return;
    swipeDone_ = true;
    g_.swipe = s;
    ++swipes_;
    if (cfg_.gestures) pendingSwipe_ = s;
  }
  // The scroll axis: decided after 40 X counts (~1.2 mm) of travel; 1 vertical, 2 horizontal, 3 free.
  void lock(int32_t dx, int32_t dy)
  {
    if (!cfg_.axisLock || lock_) return;
    lockX_ += uint32_t(dx < 0 ? -dx : dx);
    lockY_ += uint32_t(((dy < 0 ? -dy : dy) * kYNum) / kYDen);
    if (lockX_ + lockY_ < 40) return;
    lock_ = lockY_ >= 2 * lockX_ ? 1 : lockX_ >= 2 * lockY_ ? 2 : 3;
  }
  static int32_t take(int32_t *pending, int32_t unit, int32_t limit)
  {
    int32_t steps = *pending / unit;
    if (steps > limit) steps = limit;
    if (steps < -limit) steps = -limit;
    *pending -= steps * unit;
    return steps;
  }
  static void put(uint8_t *o, uint8_t buttons, int32_t x, int32_t y, int32_t wheel, int32_t pan)
  {
    o[0] = buttons;
    putLe16(o + 1, uint16_t(int16_t(x)));
    putLe16(o + 3, uint16_t(int16_t(y)));
    o[5] = uint8_t(int8_t(wheel));
    o[6] = uint8_t(int8_t(pan));
  }
  PointerConfig cfg_;
  uint8_t contacts_[kFingers] = {};
  uint8_t fingers_ = 0, buttons_ = 0, most_ = 0, pressButton_ = 1, lock_ = 0;
  bool touching_ = false, pressed_ = false, pressing_ = false, second_ = false, continuation_ = false, countSeen_ = false;
  bool gestureDone_ = false, ignored_ = false, typed_ = false, swipeDone_ = false, palm_ = false;
  int32_t x_ = 0, y_ = 0, moveX_ = 0, moveY_ = 0, scrollX_ = 0, scrollY_ = 0, swipeX0_ = 0, swipeY0_ = 0;
  uint32_t travel_ = 0, lockX_ = 0, lockY_ = 0;
  uint64_t downMs_ = 0, lastKeyMs_ = 0, settleUntil_ = 0, atMs_ = 0;
  uint32_t taps_ = 0, gestures_ = 0, continuations_ = 0, swipes_ = 0, vetoes_ = 0;
  Swipe pendingSwipe_ = Swipe::none;
  Gesture g_ = {};
};

// ------------------------------------------------------------------------------------------------- the cover's backlight
// The keyboard backlight (command 0x23, 0..100; Linux's nanosic::kbd_backlight): the level set at boot (piano-keyboard-backlight,
// default 0: off, as the cover is left without the boot argument), the keyboard-brightness keys if the cover sends them (consumer
// 0x79 up, 0x7a down, 0x7c toggle: 10 per step; they still go to macOS), and an optional idle timeout (off after idleMs without a
// key or a touch, back at the next one). Each call returns the value to send, or -1 for nothing. A level over 100 is never sent.
class Backlight {
 public:
  void configure(uint32_t level, uint32_t idleMs)
  {
    level_ = level;
    idleMs_ = idleMs;
    shown_ = -1;
  }
  int attach(uint64_t ms)
  {
    lastInputMs_ = ms;
    if (level_ > 100) return -1;
    return show(int(level_));
  }
  int input(uint64_t ms)
  {
    lastInputMs_ = ms;
    if (level_ > 100 || shown_ != 0 || !level_) return -1;
    return show(int(level_));   // back from the idle off
  }
  int tick(uint64_t ms)
  {
    if (!idleMs_ || level_ > 100 || !level_ || shown_ <= 0 || ms <= lastInputMs_ || ms - lastInputMs_ < idleMs_) return -1;
    return show(0);
  }
  int consumer(uint16_t usage, uint64_t ms)
  {
    lastInputMs_ = ms;
    uint32_t level = level_ > 100 ? 0 : level_;
    if (usage == 0x79) level = level + 10 > 100 ? 100 : level + 10;
    else if (usage == 0x7a) level = level < 10 ? 0 : level - 10;
    else if (usage == 0x7c) { if (level) { toggled_ = level; level = 0; } else level = toggled_ ? toggled_ : 50; }
    else return -1;
    level_ = level;
    return show(int(level));
  }
  void detach() { shown_ = -1; }
  uint32_t level() const { return level_; }

 private:
  int show(int v)
  {
    if (v == shown_) return -1;
    shown_ = v;
    return v;
  }
  uint32_t level_ = 0, idleMs_ = 0, toggled_ = 0;
  int shown_ = -1;
  uint64_t lastInputMs_ = 0;
};

// ------------------------------------------------------------------------------------------------------------ the poll plan
// The serving loop has no interrupt: it sleeps, then looks at gpio97's latched rising edge (TLMM keeps it while the loop sleeps,
// so a sleep only delays a frame, never loses it). How long it sleeps (battery): `activeMs` (piano-keyboard-poll, 4) while reports
// flow, i.e. for `holdMs` (2 s) after the last frame with reports or edge; `idleMs` (piano-keyboard-idle-poll, 30: the first
// keystroke after a pause waits at most that) while the cover is attached and open; `slowMs` (piano-keyboard-slow-poll, 200) while
// it is detached or the hall sensor says closed. The read the loop makes without an edge (insurance against a lost one) follows the
// mode too: every 1, 5 or 10 s. The hall sensor is sampled every `hallMs` (500). Wakeups are counted per minute for the log.
// With piano-keyboard-irq=1 and the TLMM summary interrupt live (package/common/PianoIrq.h) the loop waits for the edge itself:
// waitMs() below.
// How an interrupt wait ended: woken with the edge latched (the interrupt), woken by an LED request (a kick), timed out with the
// edge latched (a miss: the interrupt did not come), or none of these (a plain timeout, or the line went away).
enum class WaitEnd : uint8_t { timeout, irq, kick, miss };
inline WaitEnd waitEnd(bool woke, bool edge, bool kicked)
{
  if (woke && edge) return WaitEnd::irq;
  if (woke && kicked) return WaitEnd::kick;
  if (!woke && edge) return WaitEnd::miss;
  return WaitEnd::timeout;
}

enum class PollMode : uint8_t { active, idle, slow };
inline const char *pollModeName(PollMode m) { return m == PollMode::active ? "active" : m == PollMode::idle ? "idle" : "slow"; }
struct PollConfig {
  uint32_t activeMs = 4, idleMs = 30, slowMs = 200, holdMs = 2000, hallMs = 500;
};
class PollPlan {
 public:
  struct Minute {
    uint32_t wakes, inMode[3], ms;
  };
  void configure(const PollConfig &c) { cfg_ = c; }
  const PollConfig &config() const { return cfg_; }
  // A frame with reports, or a latched edge.
  void activity(uint64_t now)
  {
    last_ = now;
    seen_ = true;
  }
  PollMode mode(uint64_t now, bool attached, bool closed) const
  {
    if (seen_ && now - last_ < cfg_.holdMs) return PollMode::active;
    return !attached || closed ? PollMode::slow : PollMode::idle;
  }
  uint32_t sleepMs(PollMode m) const { return m == PollMode::active ? cfg_.activeMs : m == PollMode::idle ? cfg_.idleMs : cfg_.slowMs; }
  uint32_t readEveryMs(PollMode m) const { return m == PollMode::active ? 1000 : m == PollMode::idle ? 5000 : 10000; }
  // How long the loop waits for gpio97 (docs/power-irq.md §6). Polled: the mode's sleep. With the interrupt live the wait ends
  // early on the edge, so its timeout only bounds the bookkeeping: the read-every interval, at most the hall sensor's period
  // (500 ms), in every mode; a burst (a frame with reports just read) never waits; after 50 read errors in a row 1 s.
  uint32_t waitMs(PollMode m, bool irqLive, bool burst, bool erroring) const
  {
    if (burst) return 0;
    if (erroring) return 1000;
    if (!irqLive) return sleepMs(m);
    const uint32_t every = readEveryMs(m);
    return every < cfg_.hallMs ? every : cfg_.hallMs;
  }
  // One wakeup of the loop in mode m. Every 60 s (from the first wakeup) a minute's summary is ready for takeMinute().
  void wake(uint64_t now, PollMode m)
  {
    if (!started_) {
      started_ = true;
      windowStart_ = now;
    }
    ++wakes_;
    ++inMode_[unsigned(m)];
    if (now - windowStart_ >= 60000) {
      minute_ = {wakes_, {inMode_[0], inMode_[1], inMode_[2]}, uint32_t(now - windowStart_)};
      ready_ = true;
      windowStart_ = now;
      wakes_ = 0;
      inMode_[0] = inMode_[1] = inMode_[2] = 0;
    }
  }
  bool takeMinute(Minute *m)
  {
    if (!ready_) return false;
    ready_ = false;
    *m = minute_;
    return true;
  }

 private:
  PollConfig cfg_;
  uint64_t last_ = 0, windowStart_ = 0;
  bool seen_ = false, ready_ = false, started_ = false;
  uint32_t wakes_ = 0, inMode_[3] = {};
  Minute minute_ = {};
};

}  // namespace pianokeyboard
#endif
