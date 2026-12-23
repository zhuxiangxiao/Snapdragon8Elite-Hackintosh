// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of PianoKeyboard's portable parts: the WN8030 codec (Wn8030Piano.h: commands, the RAM image's header and data blocks,
// piano's packed frames, vendor messages; the frames captured on piano 2026-11-11 and key, consumer, touchpad, attach and
// authentication frames of the same shape), the keyboard filter (rollover, the opt-in Fn row), the pointer made of touchpad reports
// (swipes, scrolling, taps, the contact count, the press button, the axes' scale; with the defaults: fine natural scrolling and its
// axis lock, three-finger swipes, the typing guard, press settling), the touchpad descriptor's declared resolutions, the backlight,
// the poll plan and the interrupt wait's timeouts and outcomes, the panel's brightness keys as PianoBacklightClient.h's KeyWatch
// sees the cover's reports, CoverPower.h (the closed-cover input gate, gpio95's sleep latch and its decision, the MCU's power
// following the display and the system sleep, the unblank's wait for gpio97),
// BitI2c.h against a bit-level I2C target model
// (START/STOP, ACK/NACK, repeated START reads, clock stretching), CmdDb.h on a small database, and HidDescriptors.h (parsed item by
// item: each report is as long as the driver sends it).
// Build: c++ -std=c++20 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer -I.. keyboard_host.cpp -o /tmp/keyboard_host && /tmp/keyboard_host [--no-firmware] [MCU_Upgrade.bin]
#include "Wn8030Piano.h"
#include "BitI2c.h"
#include "CmdDb.h"
#include "HidDescriptors.h"
#include "PianoMt2.h"
#include "PianoClickpad.h"
#include "CoverPower.h"
#include "HallSim.h"
#include "../PianoBacklight/PianoBacklightClient.h"
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <vector>

using namespace pianokeyboard;
static int failures;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

// ------------------------------------------------------------------------------------------------------------- the I2C target
struct Target {
  uint8_t address = kAddress;
  bool sdaLow = false, sclLow = false;      // what the target drives
  bool mSda = true, mScl = true;            // what the master leaves (true: released)
  bool lastSda = true, lastScl = true;
  enum { idle, addr, ackAddr, wr, ackWr, rd, rdAck, ignore } st = idle;
  int bits = 0;
  uint8_t shift = 0, byte = 0;
  bool reading = false, masterAck = false;
  std::vector<uint8_t> cur;
  std::vector<std::vector<uint8_t>> writes;
  std::vector<uint8_t> readData;
  size_t readPos = 0;
  int stretch = 0, holding = 0, starts = 0, stops = 0;
  bool sda() const { return mSda && !sdaLow; }
  bool scl() const { return mScl && !sclLow; }
  void finish() { if (!cur.empty()) writes.push_back(cur); cur.clear(); }
  void load() { byte = readPos < readData.size() ? readData[readPos++] : 0xff; sdaLow = !(byte & 0x80); }
  void rising()
  {
    if (st == addr || st == wr) { shift = uint8_t(shift << 1 | (sda() ? 1 : 0)); ++bits; }
    else if (st == rdAck) masterAck = !sda();
  }
  void falling()
  {
    switch (st) {
    case addr:
      if (bits == 8) {
        if ((shift >> 1) == address) { st = ackAddr; reading = shift & 1; sdaLow = true; }
        else st = ignore;
      }
      break;
    case ackAddr:
      sdaLow = false;
      if (stretch) { sclLow = true; holding = stretch; }
      if (reading) { st = rd; bits = 0; load(); }
      else { st = wr; bits = 0; shift = 0; }
      break;
    case wr:
      if (bits == 8) { cur.push_back(shift); st = ackWr; sdaLow = true; }
      break;
    case ackWr: sdaLow = false; st = wr; bits = 0; shift = 0; break;
    case rd:
      if (++bits < 8) sdaLow = !((byte >> (7 - bits)) & 1);
      else { sdaLow = false; st = rdAck; }
      break;
    case rdAck:
      if (masterAck) { st = rd; bits = 0; load(); }
      else { st = ignore; sdaLow = false; }
      break;
    default: break;
    }
  }
  void update()
  {
    const bool s = sda(), c = scl();
    if (c && lastScl && lastSda && !s) { finish(); st = addr; bits = 0; shift = 0; ++starts; }   // START
    else if (c && lastScl && !lastSda && s) { finish(); st = idle; ++stops; }               // STOP
    else if (c && !lastScl) rising();
    else if (!c && lastScl) falling();
    lastSda = sda();
    lastScl = scl();
  }
};
static Target gT;
static void tSda(void *, bool release) { gT.mSda = release; gT.update(); }
static void tScl(void *, bool release) { gT.mScl = release; gT.update(); }
static bool tReadSda(void *) { return gT.sda(); }
static bool tReadScl(void *) { return gT.scl(); }
static unsigned gDelays;
static void tDelay(void *, unsigned)
{
  ++gDelays;
  if (gT.holding && !--gT.holding) { gT.sclLow = false; gT.update(); }
}

static void testI2c()
{
  const LineIo io = {nullptr, tSda, tScl, tReadSda, tReadScl, tDelay};
  BitI2c bus;
  bus.configure(io, 2, 20000);
  // Boot ROM id: {0x5c, 0x04}, then register 0x5c read back.
  const uint8_t cmd[2] = {kRegBoot, kRomId};
  CHECK(bus.write(kAddress, cmd, 2) == I2c::ok);
  CHECK(gT.writes.size() == 1 && gT.writes[0] == std::vector<uint8_t>(cmd, cmd + 2));
  gT.readData = {kBootId};
  gT.readPos = 0;
  uint8_t v = 0;
  const uint8_t reg = kRegBoot;
  CHECK(bus.writeRead(kAddress, &reg, 1, &v, 1) == I2c::ok);
  CHECK(v == kBootId);
  CHECK(gT.writes.size() == 2 && gT.writes[1] == std::vector<uint8_t>{kRegBoot});
  // A 68-byte frame, with the target stretching the clock after the address.
  gT.stretch = 40;
  std::vector<uint8_t> frame(kFrameBytes);
  for (unsigned i = 0; i < kFrameBytes; ++i) frame[i] = uint8_t(i * 37 + 0x57);
  gT.readData = frame;
  gT.readPos = 0;
  uint8_t got[kFrameBytes] = {};
  const uint8_t runtime = kRegRuntime;
  CHECK(bus.writeRead(kAddress, &runtime, 1, got, kFrameBytes) == I2c::ok);
  CHECK(std::memcmp(got, frame.data(), kFrameBytes) == 0);
  gT.stretch = 0;
  // A data block (513 bytes), and a command.
  std::vector<uint8_t> block(kDataWire);
  for (unsigned i = 0; i < kDataWire; ++i) block[i] = uint8_t(i ^ 0xa5);
  CHECK(bus.write(kAddress, block.data(), kDataWire) == I2c::ok);
  CHECK(gT.writes.back() == block);
  uint8_t wire[kCommandWire];
  command(wire, kCmdTouchpad, 1);
  CHECK(bus.write(kAddress, wire, kCommandWire) == I2c::ok);
  CHECK(gT.writes.back() == std::vector<uint8_t>(wire, wire + kCommandWire));
  // Nobody at 0x4d; a target that never releases SCL.
  CHECK(bus.write(0x4d, cmd, 2) == I2c::nackAddress);
  gT.stretch = 1000000;
  CHECK(bus.write(kAddress, cmd, 2) == I2c::stretchTimeout);
  gT.holding = 0;
  gT.sclLow = false;
  gT.stretch = 0;
  gT.update();
  CHECK(bus.recover());
  CHECK(bus.write(kAddress, cmd, 2) == I2c::ok);
  CHECK(gT.starts >= 7 && gT.stops >= 7);
}

// --------------------------------------------------------------------------------------------------------------------- the codec
static void testCommands()
{
  uint8_t w[kCommandWire];
  command(w, kCmdIndicator, kLedCapsOn);
  const uint8_t head[11] = {0x4c, 0x32, 0x00, 0x4e, 0x31, 0x80, 0x38, 0x2e, 0x01, 0xfd,
                            uint8_t(0x4e + 0x31 + 0x80 + 0x38 + 0x2e + 0x01 + 0xfd)};
  CHECK(std::memcmp(w, head, sizeof head) == 0);
  bool rest = true;
  for (unsigned i = sizeof head; i < kCommandWire; ++i) rest = rest && !w[i];
  CHECK(rest);
  // The Linux driver's authentication answers (channel 0x4f).
  authInit(w);
  const uint8_t init[15] = {0x4c, 0x32, 0x00, 0x4f, 0x31, 0x80, 0x38, 0x31, 0x06, 'M', 'I', 'A', 'U', 'T', 'H'};
  CHECK(std::memcmp(w, init, sizeof init) == 0 && w[15] == sum8(w + 3, 12) && !w[16]);
  authS3t1(w);
  const uint8_t s3t1[29] = {0x4c, 0x32, 0x00, 0x4f, 0x31, 0x80, 0x38, 0x32, 0x14, 0x00, 0x00, 0x00, 0x02, 0x80, 0x3d,
                            0x84, 0x36, 0x29, 0x82, 0xde, 0x6a, 0x0e, 0x68, 0x1d, 0x3d, 0x6b, 0x32, 0xa5, 0xa6};
  CHECK(std::memcmp(w, s3t1, sizeof s3t1) == 0 && w[29] == sum8(w + 3, 26) && !w[30]);
  CHECK(!message(w, kChannelControl, 0x99, init, 58));
}

static void testImage(const char *path, bool noFirmware)
{
  std::vector<uint8_t> image;
  if (FILE *f = noFirmware ? nullptr : std::fopen(path, "rb")) {
    uint8_t buf[4096];
    size_t n;
    while ((n = std::fread(buf, 1, sizeof buf, f))) image.insert(image.end(), buf, buf + n);
    std::fclose(f);
  }
  bool real = !image.empty();
  if (!real) {   // a synthetic image: header, 1210 bytes of code
    image.assign(kImageCode + 1210 + 2, 0);
    std::memcpy(&image[kImageHeader], "NANO IC", 7);
    uint32_t sum = 0;
    for (unsigned i = 0; i < 1210 + 2; ++i) sum += image[kImageCode + i] = uint8_t(i * 7);
    putLe32(&image[kImageHeader + 48], 1212);
    putLe32(&image[kImageHeader + 52], sum);
  }
  uint32_t code = 0;
  CHECK(imageCheck(image.data(), uint32_t(image.size()), &code) == 0);
  if (real) CHECK(code == 50668);
  uint8_t h[kHeaderWire];
  headerCommand(h, image.data(), code);
  CHECK(h[0] == kRegBoot && h[1] == kRomHeader && std::memcmp(h + 2, "NANO IC", 7) == 0);
  CHECK(h[1 + 64] == sum8(h + 2, 63) && le32(h + 1 + 18) == code);
  uint32_t words = 0;
  for (uint32_t i = 0; i < code; i += 4) words += le32(&image[kImageCode + i]);
  CHECK(le32(h + 1 + 53) == words);
  unsigned blocks = 0, total = 0;
  uint8_t d[kDataWire];
  for (uint32_t offset = 0;; ++blocks) {
    const unsigned n = dataCommand(d, image.data(), code, offset);
    if (!n) break;
    CHECK(d[0] == kRegBoot && d[1] == kRomData && (uint32_t(d[2]) << 24 | d[3] << 16 | d[4] << 8 | d[5]) == offset);
    CHECK(std::memcmp(d + 10, &image[kImageCode + offset], n) == 0);
    offset += n;
    total += n;
  }
  CHECK(total == code && blocks == (code + kDataChunk - 1) / kDataChunk);
  if (real) CHECK(blocks == 101);
  image[kImageCode + 5] ^= 1;
  CHECK(imageCheck(image.data(), uint32_t(image.size()), &code) == -4);
  image[kImageHeader] = 'X';
  CHECK(imageCheck(image.data(), uint32_t(image.size()), &code) == -2);
  std::printf("keyboard_host: image %s (%u code bytes, %u blocks)\n", real ? path : "synthetic", total, blocks);
}

static void testFrames()
{
  uint8_t f[kFrameBytes] = {0x57, 0x00, 0x39};
  const uint8_t key[9] = {kIdKeyboard, 0x02, 0, 0x04, 0, 0, 0, 0, 0}, consumer[5] = {kIdConsumer, 0xe9, 0, 0, 0};
  std::memcpy(f + 3, key, 9);
  std::memcpy(f + 12, consumer, 5);
  Report r[24];
  unsigned n = 0;
  CHECK(unpackFrame(f, r, 24, &n) == Frame::reports && n == 2);
  CHECK(r[0].id == kIdKeyboard && r[0].length == 9 && r[0].bytes == f + 3);
  CHECK(r[1].id == kIdConsumer && r[1].length == 5 && le16(r[1].bytes + 1) == 0xe9);
  f[0] = 0xd7;   // the top bit is ignored
  CHECK(unpackFrame(f, r, 24, &n) == Frame::reports && n == 2);
  f[2] = 0;
  CHECK(unpackFrame(f, r, 24, &n) == Frame::empty);
  f[2] = 0x40;
  CHECK(unpackFrame(f, r, 24, &n) == Frame::badType);
  f[2] = 0x4a;
  f[0] = 0x56;
  CHECK(unpackFrame(f, r, 24, &n) == Frame::badMagic);
  f[0] = 0x00;
  CHECK(unpackFrame(f, r, 24, &n) == Frame::empty);
  f[0] = 0x57;
  f[17] = 0x77;
  CHECK(unpackFrame(f, r, 24, &n) == Frame::unknownId && n == 2);
  // Two touchpad reports fill 3 + 54 bytes; a third would run past the end.
  uint8_t t[kFrameBytes] = {0x57, 0, 0x6c};
  t[3] = kIdTouchpad;
  t[30] = kIdTouchpad;
  CHECK(unpackFrame(t, r, 24, &n) == Frame::reports && n == 2 && r[1].bytes == t + 30);
  t[57] = kIdTouchpad;
  CHECK(unpackFrame(t, r, 24, &n) == Frame::overrun && n == 2);
  // Vendor: an attach message; a long one to the end of the frame.
  uint8_t v[kFrameBytes] = {0x57, 0, 0x5b, 0x22, 0x10, 0x38, 0x80, 0xa2, 0, 0, 0, 0, 0x01};
  CHECK(unpackFrame(v, r, 24, &n) == Frame::reports && n == 1 && r[0].length == 16);
  int attached = -1;
  CHECK(vendorKind(r[0], &attached) == Vendor::attach && attached == 1);
  v[12] = 0x02;
  CHECK(unpackFrame(v, r, 24, &n) == Frame::reports && vendorKind(r[0], &attached) == Vendor::attach && attached == 0);
  v[19] = 0x24;
  v[21] = 0x38;
  v[22] = 0x80;
  v[23] = 0x24;
  CHECK(unpackFrame(v, r, 24, &n) == Frame::reports && n == 2 && r[1].length == kFrameBytes - 1 - 19);
  CHECK(vendorKind(r[1], &attached) == Vendor::authRequest);
  CHECK(vendorKind(r[0], &attached) == Vendor::attach);
  Report key5 = {kIdKeyboard, 9, key};
  CHECK(vendorKind(key5, &attached) == Vendor::none);

  // Eight mouse reports fill the body exactly. A nonzero checksum belongs to none of them.
  uint8_t full[kFrameBytes] = {0x57, 0, 0x6c};
  for (unsigned i = 0; i < 8; ++i) full[3 + i * kMouseBytes] = kIdMouse;
  full[kFrameBytes - 1] = sum8(full + 2, kFrameBytes - 3);
  CHECK(frameSumOk(full) && full[kFrameBytes - 1] != 0);
  CHECK(unpackFrame(full, r, 24, &n) == Frame::reports && n == 8);
  CHECK(unpackFrame(full, r, 1, &n) == Frame::reports && n == 1 && r[0].bytes == full + 3);
  // A fixed report may fit the transport buffer but overrun the body by one byte.
  full[3 + 7 * kMouseBytes] = kIdKeyboard;
  CHECK(unpackFrame(full, r, 24, &n) == Frame::overrun && n == 7);
}

// A touchpad report: buttons and up to three {flags, id, x, y}.
struct Finger { uint8_t flags, id; uint16_t x, y; };
static void touchpad(uint8_t out[kTouchpadBytes], uint8_t buttons, std::initializer_list<Finger> fingers)
{
  std::memset(out, 0, kTouchpadBytes);
  out[0] = kIdTouchpad;
  out[1] = buttons;
  unsigned i = 0;
  for (const Finger &f : fingers) {
    uint8_t *p = out + 2 + 8 * i++;
    p[0] = f.flags;
    p[1] = f.id;
    putLe16(p + 4, f.x);
    putLe16(p + 6, f.y);
  }
  out[26] = uint8_t(i);
}
// The pointer settings the first tests were written for (before 2026-11-12): 2 counts per pointer count, 50 per wheel step, no axis
// lock, no typing guard, no press settling, taps of 180 ms and 85 counts, no resting thumb.
static PointerConfig legacy()
{
  PointerConfig c;
  c.divide = 2;
  c.scrollCounts = 50;
  c.axisLock = false;
  c.typingMs = 0;
  c.pressSettleMs = 0;
  c.tapMs = 180;
  c.tapTravel = 85;
  c.restingThumb = false;
  return c;
}
static int16_t px(const uint8_t *o) { return int16_t(le16(o + 1)); }
static int16_t py(const uint8_t *o) { return int16_t(le16(o + 3)); }

static void testPointer()
{
  Pointer p(legacy());
  uint8_t tp[kTouchpadBytes], out[2][kPointerBytes];
  constexpr uint8_t kTouch = 1 | 2 | 4;
  touchpad(tp, 0, {{kTouch, 3, 1000, 1000}});
  CHECK(p.touch(tp, 0, out) == 0);                     // a finger lands: no movement
  touchpad(tp, 0, {{kTouch, 3, 1101, 980}});           // X 101 counts: 50; Y -20 counts = -13.3 X counts: -6
  CHECK(p.touch(tp, 10, out) == 1 && px(out[0]) == 50 && py(out[0]) == -6 && out[0][0] == 0);
  touchpad(tp, 0, {{kTouch, 3, 1102, 980}});           // the half count left over moves now
  CHECK(p.touch(tp, 20, out) == 1 && px(out[0]) == 1 && py(out[0]) == 0);
  touchpad(tp, 0, {{kTouch, 3, 1102, 980}, {kTouch, 4, 2000, 1000}});   // a second finger: no jump
  CHECK(p.touch(tp, 30, out) == 0);
  touchpad(tp, 0, {{kTouch, 3, 1102, 880}, {kTouch, 4, 2000, 900}});    // both up 100 Y counts (~2 mm): one wheel step up
  CHECK(p.touch(tp, 40, out) == 1 && out[0][5] == 1 && px(out[0]) == 0);
  touchpad(tp, 1, {{kTouch, 3, 1102, 880}, {kTouch, 4, 2000, 900}});    // a press with two fingers: the right button
  CHECK(p.touch(tp, 50, out) == 1 && out[0][0] == 2);
  touchpad(tp, 0, {});
  CHECK(p.touch(tp, 600, out) == 1 && out[0][0] == 0);                  // released; a long touch is no tap
  // A tap: down and up within 180 ms, hardly moving.
  touchpad(tp, 0, {{kTouch, 5, 500, 500}});
  CHECK(p.touch(tp, 1000, out) == 0);
  touchpad(tp, 0, {{kTouch, 5, 510, 505}});
  p.touch(tp, 1040, out);
  touchpad(tp, 0, {});
  CHECK(p.touch(tp, 1090, out) == 2 && out[0][0] == 1 && out[1][0] == 0 && p.taps() == 1);
  // A palm (touching, no confidence) is ignored.
  touchpad(tp, 0, {{1 | 2, 6, 500, 500}});
  CHECK(p.touch(tp, 2000, out) == 0);
  touchpad(tp, 0, {{1 | 2, 6, 900, 500}});
  CHECK(p.touch(tp, 2010, out) == 0);
  // The MCU's own mouse report.
  const uint8_t m[kMouseBytes] = {kIdMouse, 0x01, 0xfe, 0xff, 0x03, 0x00, 0x00, 0x01};
  uint8_t mo[kPointerBytes];
  Pointer::mouse(m, mo);
  CHECK(mo[0] == 1 && px(mo) == -2 && py(mo) == 3 && mo[5] == 127);
}

// ------------------------------------------------------------------------------------------------ frames as piano sends them
// Hex of the 2026-11-11 capture (logs/usb-console/20261111-084701-port0.txt): whole frames, or one report of a frame.
static std::vector<uint8_t> unhex(const char *s)
{
  std::vector<uint8_t> v;
  for (unsigned hi = 0, half = 0; *s; ++s) {
    const char c = *s;
    const int d = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
    if (d < 0) continue;
    if (half) { v.push_back(uint8_t(hi << 4 | unsigned(d))); half = 0; }
    else { hi = unsigned(d); half = 1; }
  }
  return v;
}
// A frame as the cover packs it: {0x57, sequence, type 0x39, reports..., zeros, the trailer sum}.
static void pack(uint8_t f[kFrameBytes], uint8_t seq, std::initializer_list<std::vector<uint8_t>> reports)
{
  std::memset(f, 0, kFrameBytes);
  f[0] = 0x57;
  f[1] = seq;
  f[2] = 0x39;
  unsigned at = 3;
  for (const std::vector<uint8_t> &r : reports) {
    std::memcpy(f + at, r.data(), r.size() < kFrameBytes - at ? r.size() : kFrameBytes - at);
    at += unsigned(r.size());
  }
  f[kFrameBytes - 1] = sum8(f + 2, kFrameBytes - 3);
}
// A vendor message {id, 0x31, 0x38, 0x80, kind, length, payload, its byte sum}, padded to the ID's size.
static std::vector<uint8_t> vendor(uint8_t id, uint8_t kind, std::initializer_list<uint8_t> payload, unsigned size)
{
  std::vector<uint8_t> v = {id, 0x31, 0x38, 0x80, kind, uint8_t(payload.size())};
  v.insert(v.end(), payload);
  v.push_back(sum8(v.data(), unsigned(v.size())));
  v.resize(size, 0);
  return v;
}

static void testCaptured()
{
  // The first three frames, whole: vendor 0x23 kind 0xa4 (meaning unknown), each frame's trailer the sum of bytes 2..66.
  const char *frames[3] = {"57 01 39 23 31 38 80 a4 05 01 00 00 ff ff b4", "57 02 39 23 31 38 80 a4 05 01 00 ff 01 ff b5",
                           "57 03 39 23 31 38 80 a4 05 01 00 ff 01 01 b7"};
  const uint8_t trailers[3] = {0xa1, 0xa3, 0xa7};
  Report r[24];
  unsigned n = 0;
  int attached = -1;
  for (unsigned i = 0; i < 3; ++i) {
    uint8_t f[kFrameBytes] = {};
    const std::vector<uint8_t> head = unhex(frames[i]);
    std::memcpy(f, head.data(), head.size());
    f[67] = trailers[i];
    CHECK(frameSumOk(f));
    CHECK(unpackFrame(f, r, 24, &n) == Frame::reports && n == 1 && r[0].id == 0x23 && r[0].length == 32);
    CHECK(vendorKind(r[0], &attached) == Vendor::other && attached == -1 && !authPayload(r[0]));
    CHECK(sum8(r[0].bytes, 11) == r[0].bytes[11]);   // the message's own sum: bytes 0..5+length
    f[20] ^= 0x10;
    CHECK(!frameSumOk(f) && unpackFrame(f, r, 24, &n) == Frame::reports);   // a bad sum is only a diagnostic
  }
  // The vendor messages after them, each in a frame of its own as the cover sent them.
  struct Seen { const char *hex; Vendor kind; int attached; };
  const Seen seen[] = {
    {"22 31 38 80 28 01 01 35 00 00 00 00 00 00 00 00", Vendor::other, -1},
    {"23 31 38 80 a2 0d 01 00 ff 23 f9 01 02 10 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00", Vendor::attach, 1},
    {"22 31 38 80 24 01 01 31 00 00 00 00 00 00 00 00", Vendor::authRequest, -1},
    {"23 30 38 80 01 0e 19 01 01 0b 46 94 12 10 06 00 00 00 00 01 43 00 00 00 00 00 00 00 00 00 00 00", Vendor::other, -1},
    {"22 31 38 80 f0 02 25 00 22 00 00 00 00 00 00 00", Vendor::ack, -1},
    {"22 31 38 80 f0 02 2e 00 2b 00 00 00 00 00 00 00", Vendor::ack, -1},
    {"22 31 38 80 25 01 01 32 00 00 00 00 00 00 00 00", Vendor::state, -1},
    {"22 31 38 80 2e 01 fc 36 00 00 00 00 00 00 00 00", Vendor::state, -1},
    {"22 31 38 80 21 01 01 2e 00 00 00 00 00 00 00 00", Vendor::state, -1},
    {"22 31 38 80 64 06 04 00 c4 ff 04 f5 35 00 00 00", Vendor::accel, -1},
    {"22 31 38 80 24 01 64 94 00 00 00 00 00 00 00 00", Vendor::authRequest, -1},
  };
  uint8_t seq = 4;
  for (const Seen &s : seen) {
    uint8_t f[kFrameBytes];
    pack(f, seq++, {unhex(s.hex)});
    CHECK(frameSumOk(f));
    CHECK(unpackFrame(f, r, 24, &n) == Frame::reports && n == 1);
    CHECK(vendorKind(r[0], &attached) == s.kind && attached == s.attached);
    const unsigned length = r[0].bytes[5];
    if (r[0].bytes[1] == 0x31 && 6 + length < 16) CHECK(sum8(r[0].bytes, 6 + length) == r[0].bytes[6 + length]);   // 16 logged
  }
  // The ack names the command and its status; the state message the command's value.
  uint8_t f[kFrameBytes];
  pack(f, 20, {unhex(seen[4].hex), unhex(seen[8].hex)});
  CHECK(unpackFrame(f, r, 24, &n) == Frame::reports && n == 2 && r[0].bytes[6] == kCmdKeyboardPower && r[0].bytes[7] == 0);
  CHECK(r[1].bytes[4] == kCmdTouchpad && r[1].bytes[6] == 1);
  // Under 12 bytes or off the 0x38 0x80 route: "other", as Linux ignores it.
  Report shortOne = {0x22, 11, r[0].bytes};
  CHECK(vendorKind(shortOne, &attached) == Vendor::other);
}

// Attach and detach: the attach bit (byte 9 bit 0, as v1.1.0 reads it), and the commands that follow.
static void testAttach()
{
  CHECK(hallOpenFromRaw(1, true) && !hallOpenFromRaw(0, true));
  CHECK(!hallOpenFromRaw(1, false) && hallOpenFromRaw(0, false));
  // Ubuntu's input device exposes SW_TABLET_MODE as the inverse of this bit.
  CHECK(connectedBit(0x23) && !tabletMode(0x23));
  CHECK(!connectedBit(0x22) && tabletMode(0x22));
  Report r[24];
  unsigned n = 0;
  int attached = -1;
  const uint8_t states[] = {0x23, 0x01, 0x21, 0x22, 0x02, 0x00};
  const int want[] = {1, 1, 1, 0, 0, 0};
  for (unsigned i = 0; i < sizeof states; ++i) {
    uint8_t f[kFrameBytes];
    pack(f, uint8_t(i), {vendor(0x23, 0xa2, {0x01, 0x00, 0xff, states[i], 0xf9, 0x01, 0x02, 0x10}, 32)});
    CHECK(unpackFrame(f, r, 24, &n) == Frame::reports && vendorKind(r[0], &attached) == Vendor::attach && attached == want[i]);
  }
  Command c[5];
  CHECK(attachCommands(false, 1, 50, c) == 5);
  CHECK(c[0].cmd == kCmdKeyboardPower && c[0].value == 1 && c[1].cmd == kCmdIndicator && c[1].value == kLedCapsOff);
  CHECK(c[2].cmd == kCmdTouchpad && c[2].value == 1 && c[3].cmd == kCmdIndicator && c[3].value == kLedMicOff);
  CHECK(c[4].cmd == kCmdBacklight && c[4].value == 50);
  CHECK(attachCommands(true, 2, 101, c) == 3 && c[1].value == kLedCapsOn && c[2].value == kLedMicOff);   // no touchpad, no backlight
  CHECK(attachCommands(false, 0, 0, c) == 5 && c[2].value == 0 && c[4].value == 0);
  // The touchpad-on command on the wire, as the cover acknowledged it on 2026-11-11.
  uint8_t w[kCommandWire];
  command(w, kCmdTouchpad, 1);
  const std::vector<uint8_t> touchpadOn = unhex("4c 32 00 4e 31 80 38 21 01 01");
  CHECK(std::memcmp(w, touchpadOn.data(), touchpadOn.size()) == 0 && w[10] == sum8(w + 3, 7));
}

// The authentication messages: what is answered, what is too short, what carries material that is never logged.
static void testAuth()
{
  Report r[24];
  unsigned n = 0;
  uint8_t wire[kCommandWire];
  // A request (0x24): the init {0x31, "MIAUTH"} on channel 0x4f.
  uint8_t f[kFrameBytes];
  pack(f, 1, {unhex("22 31 38 80 24 01 64 94 00 00 00 00 00 00 00 00")});
  CHECK(unpackFrame(f, r, 24, &n) == Frame::reports && authReply(r[0], wire) == AuthStep::init);
  CHECK(wire[3] == kChannelAuth && wire[7] == kAuthInit && std::memcmp(wire + 9, "MIAUTH", 6) == 0 && !authPayload(r[0]));
  // The cover's init reply (0x31, UID at +8) in a 32-byte report: the offline s3t1. In a 16-byte one: too short.
  std::vector<uint8_t> uid = vendor(0x23, 0x31, {0, 0, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88, 0x99, 0xaa, 0xbb, 0xcc, 0xdd,
                                                 0xee, 0xf0, 0x01}, 32);
  pack(f, 2, {uid});
  CHECK(unpackFrame(f, r, 24, &n) == Frame::reports && authPayload(r[0]) && authReply(r[0], wire) == AuthStep::s3t1);
  CHECK(wire[7] == kAuthS3t1 && wire[8] == 20 && wire[12] == 0x02 && wire[13] == 0x80);
  pack(f, 3, {vendor(0x22, 0x31, {0, 0, 0x11, 0x22}, 16)});
  CHECK(unpackFrame(f, r, 24, &n) == Frame::reports && authReply(r[0], wire) == AuthStep::tooShort);
  // The challenge (0x32, 16 bytes at +22): only a 0x24/0x26 report (to the end of the frame) is long enough; never answered.
  std::vector<uint8_t> challenge = vendor(0x24, 0x32, {}, 7);
  challenge.resize(40, 0x5a);
  pack(f, 4, {challenge});
  CHECK(unpackFrame(f, r, 24, &n) == Frame::reports && n == 1 && r[0].length == kFrameBytes - 4);
  CHECK(authPayload(r[0]) && authReply(r[0], wire) == AuthStep::challenge);
  pack(f, 5, {vendor(0x23, 0x32, {}, 32)});
  CHECK(unpackFrame(f, r, 24, &n) == Frame::reports && authReply(r[0], wire) == AuthStep::tooShort);
  // Nothing else is answered.
  pack(f, 6, {unhex("22 31 38 80 25 01 01 32 00 00 00 00 00 00 00 00")});
  CHECK(unpackFrame(f, r, 24, &n) == Frame::reports && authReply(r[0], wire) == AuthStep::none);

  // authS5t1 framing and MiAuth lifecycle (0x24 -> 0x31 -> 0x32 -> token -> 0x33 s5t1), plus stale-gen, timeout, reset.
  {
    MiAuth m;
    Report rr[24];
    unsigned rn = 0;
    uint8_t kw[kCommandWire]{};
    // Not ready yet: unanswered
    pack(f, 10, {unhex("22 31 38 80 24 01 01 31 00 00 00 00 00 00 00 00")});
    CHECK(unpackFrame(f, rr, 24, &rn) == Frame::reports && m.onReport(rr[0], kw, 100, false) == MiAuthAction::nothing && m.unanswered == 1);
    // Ready: full MiAuth round
    CHECK(m.onReport(rr[0], kw, 200, true) == MiAuthAction::sendInit && m.stage == MiAuthStage::sentInit && m.gen == 1);
    pack(f, 11, {uid});
    CHECK(unpackFrame(f, rr, 24, &rn) == Frame::reports && m.onReport(rr[0], kw, 250, true) == MiAuthAction::sendS3t1 &&
          m.stage == MiAuthStage::sentS3t1 && m.uid[0] == 0x11 && m.uid[14] == 0xf0 && m.uid[15] == 0x01);
    pack(f, 12, {challenge});
    CHECK(unpackFrame(f, rr, 24, &rn) == Frame::reports && m.onReport(rr[0], kw, 300, true) == MiAuthAction::askToken &&
          m.stage == MiAuthStage::waitingToken && m.challenge[0] == 0x5a && m.challenge[15] == 0x5a);
    uint8_t tok[16]{};
    for (int i = 0; i < 16; ++i) tok[i] = uint8_t(0xc0 + i);
    // Wrong gen is rejected as stale
    CHECK(m.onToken(m.gen + 1, 0, tok, 310) == MiAuthAction::nothing && m.stale == 1);
    // Right gen completes with 0x33 s5t1 frame and wipes secrets
    CHECK(m.onToken(m.gen, 0, tok, 320) == MiAuthAction::sendToken);
    m.sentToken(kw, 325);
    CHECK(kw[3] == kChannelAuth && kw[7] == kAuthS5t1 && kw[8] == 16 && std::memcmp(kw + 9, tok, 16) == 0);
    CHECK(kw[25] == sum8(kw + 3, 22));
    CHECK(m.stage == MiAuthStage::done && m.completed == 1 && m.uid[0] == 0 && m.challenge[0] == 0 && m.token[0] == 0);
    // Timeout clears waiting round and bumps gen
    pack(f, 13, {unhex("22 31 38 80 24 01 01 31 00 00 00 00 00 00 00 00")});
    CHECK(unpackFrame(f, rr, 24, &rn) == Frame::reports && m.onReport(rr[0], kw, 400, true) == MiAuthAction::sendInit);
    const uint32_t oldGen = m.gen;
    m.tick(400 + MiAuth::kTimeoutMs + 1);
    CHECK(m.stage == MiAuthStage::idle && m.timeouts == 1 && m.gen != oldGen);

    // Vendor 0x22 authResult: 0 = rejected (latches consecutiveEmpty>=2, suppresses further 0x24 sendInit, arms immediate AuthRefresh)
    int att = -1;
    pack(f, 14, {unhex("22 31 38 80 22 01 00 2e 00 00 00 00 00 00 00 00")});
    CHECK(unpackFrame(f, rr, 24, &rn) == Frame::reports && vendorKind(rr[0], &att) == Vendor::authResult);
    CHECK(authResultCode(rr[0]) == 0 && !m.onAuthResult(0, 6000) && !m.verified && m.rejected == 1 &&
          m.consecutiveEmpty >= 2u && m.unverifiedRequests >= 6u);
    {
      AuthRefresh arRej;
      CHECK(arRej.shouldStart(true, true, true, m, 6010, 6005));
    }
    pack(f, 14, {unhex("22 31 38 80 24 01 64 94 00 00 00 00 00 00 00 00")});
    CHECK(unpackFrame(f, rr, 24, &rn) == Frame::reports && m.onReport(rr[0], kw, 6100, true) == MiAuthAction::nothing);

    pack(f, 15, {unhex("22 31 38 80 22 01 01 2f 00 00 00 00 00 00 00 00")});
    CHECK(unpackFrame(f, rr, 24, &rn) == Frame::reports && authResultCode(rr[0]) == 1);
    CHECK(m.onAuthResult(1, 6100) && m.verified && m.unverifiedRequests == 0 && m.accepted == 1);
    // Subsequent 0x24 while verified triggers neither QTEE nor AuthRefresh
    pack(f, 16, {unhex("22 31 38 80 24 01 64 94 00 00 00 00 00 00 00 00")});
    CHECK(unpackFrame(f, rr, 24, &rn) == Frame::reports && m.onReport(rr[0], kw, 60000, true) == MiAuthAction::nothing);
    AuthRefresh ar;
    CHECK(!ar.shouldStart(true, true, true, m, 65000, 0));
  }

  // Online V2 MiAuth lifecycle (KeyMeta 40000002: 0x24 -> 0x31 -> askChallenge -> onChallenge -> 0x32 -> askToken -> 0x33 s5t1)
  {
    MiAuth m;
    Report rr[24];
    unsigned rn = 0;
    uint8_t kw[kCommandWire]{};
    uint8_t f01[kFrameBytes], f31[kFrameBytes], f32[kFrameBytes], f22[kFrameBytes];
    pack(f01, 1, {unhex("22 31 38 80 24 01 01 31 00 00 00 00 00 00 00 00")});
    CHECK(unpackFrame(f01, rr, 24, &rn) == Frame::reports);
    CHECK(m.onReport(rr[0], kw, 1000, true, false, false) == MiAuthAction::nothing && m.unanswered == 1);
    CHECK(m.onReport(rr[0], kw, 1100, true, true, false) == MiAuthAction::sendInit && m.stage == MiAuthStage::sentInit);

    // 0x31 carrying 16B UID + KeyMeta1 = 40 00 00 02 + KeyMeta2 = 00 00 00 00
    std::vector<uint8_t> uidOnline = vendor(0x23, 0x31, {0, 0,
      0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x18, 0x19, 0x1a, 0x1b, 0x1c, 0x1d, 0x1e, 0x1f,
      0x40, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x00}, 32);
    pack(f31, 2, {uidOnline});
    CHECK(unpackFrame(f31, rr, 24, &rn) == Frame::reports);
    CHECK(m.onReport(rr[0], kw, 1120, true, true, false) == MiAuthAction::askChallenge &&
          m.stage == MiAuthStage::waitingChallenge && m.onlineMode && m.supportsOnlineV2());

    uint8_t hostChal[16];
    for (int i = 0; i < 16; ++i) hostChal[i] = uint8_t(0x70 + i);
    // Stale challenge gen ignored
    CHECK(m.onChallenge(m.gen + 1, 0, hostChal, kw, 1125, false) == MiAuthAction::nothing && m.stale == 1);
    // Valid challenge emits 0x32 s3t1 with KeyMeta 40000002 + hostChal
    CHECK(m.onChallenge(m.gen, 0, hostChal, kw, 1130, false) == MiAuthAction::sendS3t1 && m.stage == MiAuthStage::sentS3t1);
    CHECK(kw[3] == kChannelAuth && kw[7] == kAuthS3t1 && kw[8] == 20 &&
          std::memcmp(kw + 9, kKeyMetaOnlineV2, 4) == 0 && std::memcmp(kw + 13, hostChal, 16) == 0);

    // Cover 0x32 carries kbdToken at +6 (16B) and kbdChallenge at +22 (16B)
    std::vector<uint8_t> chalPkt = vendor(0x24, 0x32, {}, 7);
    chalPkt.resize(40, 0);
    for (int i = 0; i < 16; ++i) {
      chalPkt[6 + i] = uint8_t(0x30 + i);
      chalPkt[22 + i] = uint8_t(0x50 + i);
    }
    pack(f32, 3, {chalPkt});
    CHECK(unpackFrame(f32, rr, 24, &rn) == Frame::reports);
    CHECK(m.onReport(rr[0], kw, 1140, true, true, false) == MiAuthAction::askToken && m.stage == MiAuthStage::waitingToken);
    for (int i = 0; i < 16; ++i) CHECK(m.kbdToken[i] == uint8_t(0x30 + i) && m.challenge[i] == uint8_t(0x50 + i));

    uint8_t tok[16];
    for (int i = 0; i < 16; ++i) tok[i] = uint8_t(0xd0 + i);
    CHECK(m.onToken(m.gen, 0, tok, 1150) == MiAuthAction::sendToken);
    m.sentToken(kw, 1155);
    CHECK(kw[3] == kChannelAuth && kw[7] == kAuthS5t1 && kw[8] == 16 && std::memcmp(kw + 9, tok, 16) == 0);
    CHECK(m.stage == MiAuthStage::done && !m.onlineMode && m.hostChallenge[0] == 0 && m.kbdToken[0] == 0 && m.challenge[0] == 0);
    pack(f22, 4, {unhex("22 31 38 80 22 01 01 2f 00 00 00 00 00 00 00 00")});
    CHECK(unpackFrame(f22, rr, 24, &rn) == Frame::reports && m.onAuthResult(authResultCode(rr[0]), 1160) && m.verified);
    m.resetForDetach();
    CHECK(!m.verified);

    // Online challenge failure with offlineReady=true falls back cleanly to offline 00000002
    MiAuth mf;
    CHECK(unpackFrame(f01, rr, 24, &rn) == Frame::reports && mf.onReport(rr[0], kw, 2000, true, true, true) == MiAuthAction::sendInit);
    CHECK(unpackFrame(f31, rr, 24, &rn) == Frame::reports && mf.onReport(rr[0], kw, 2010, true, true, true) == MiAuthAction::askChallenge);
    CHECK(mf.stage == MiAuthStage::waitingChallenge);
    {
      AuthRefresh arMid;
      mf.unverifiedRequests = arMid.hardStrikes;
      CHECK(!arMid.shouldStart(true, true, true, mf, 5000, 0));
    }
    CHECK(mf.onChallenge(mf.gen, -5, nullptr, kw, 2020, true) == MiAuthAction::sendS3t1 && !mf.onlineMode &&
          std::memcmp(kw + 9, kKeyMetaOfflineV2, 4) == 0);
  }

  // AuthRefresh state machine: dual-0x24 dedup, typing defer, hard deadline, 0xa2 filtering, and 0x64 escalation
  {
    MiAuth m;
    AuthRefresh ar;
    Report rr[24];
    unsigned rn = 0;
    uint8_t kw[kCommandWire]{};
    uint8_t f01[kFrameBytes], f64[kFrameBytes];
    pack(f01, 1, {unhex("22 31 38 80 24 01 01 31 00 00 00 00 00 00 00 00")});
    pack(f64, 2, {unhex("22 31 38 80 24 01 64 94 00 00 00 00 00 00 00 00")});

    // Two consecutive empty-token failures from QTEE stop further QTEE invocations
    for (int k = 0; k < 2; ++k) {
      CHECK(unpackFrame(k == 0 ? f01 : f64, rr, 24, &rn) == Frame::reports);
      const uint64_t t = 15000ull + uint64_t(k) * 60000ull;
      CHECK(m.onReport(rr[0], kw, t, true) == MiAuthAction::sendInit);
      m.stage = MiAuthStage::waitingToken;
      CHECK(m.onToken(m.gen, -5, nullptr, t + 20) == MiAuthAction::nothing);
    }
    CHECK(m.consecutiveEmpty == 2u && m.unverifiedRequests == 2u);
    // Back-to-back 0x24 within <5000 ms is deduped (still strike 2)
    CHECK(unpackFrame(f64, rr, 24, &rn) == Frame::reports);
    CHECK(m.onReport(rr[0], kw, 76000ull, true) == MiAuthAction::nothing && m.unverifiedRequests == 2u);
    // Strike 3 & strike 4 at 60 s cadence
    CHECK(m.onReport(rr[0], kw, 135000ull, true) == MiAuthAction::nothing && m.unverifiedRequests == 3u);
    CHECK(m.onReport(rr[0], kw, 195000ull, true) == MiAuthAction::nothing && m.unverifiedRequests == 4u);
    // Recent input defers soft strike 4; quiet (>1500 ms) allows start
    CHECK(!ar.shouldStart(true, true, true, m, 195500ull, 195000ull));
    CHECK(ar.shouldStart(true, true, true, m, 197000ull, 195000ull));
    ar.start(197000ull);
    CHECK(ar.phase == 1 && ar.cycles == 1 && ar.currentOffMs() == 500u);
    CHECK(!ar.shouldPowerOn(197499ull) && ar.shouldPowerOn(197500ull));
    // During phase 1/2, a2 connected=0 is consumed without tearing down cover
    CHECK(ar.onAttachReport(false) && ar.phase == 1);
    ar.markPoweredOn(197500ull);
    m.resetAfterCycle();
    CHECK(ar.phase == 2 && m.unverifiedRequests == 0u && m.consecutiveEmpty == 2u);
    CHECK(ar.onAttachReport(false) && ar.phase == 2);
    CHECK(ar.onAttachReport(true) && ar.phase == 0);
    // Fresh 0x24 with tag 0x01 keeps baseOffMs (not escalated)
    CHECK(unpackFrame(f01, rr, 24, &rn) == Frame::reports);
    ar.noteAuthRequestTag(authRequestTag(rr[0]));
    CHECK(!ar.escalated && ar.currentOffMs() == 500u);

    // Next cycle where cover still responds 0x64 after power cycle escalates off duration to 900 ms
    m.unverifiedRequests = 0;
    for (int s = 0; s < 6; ++s) {
      CHECK(unpackFrame(f64, rr, 24, &rn) == Frame::reports);
      m.onReport(rr[0], kw, 300000ull + uint64_t(s) * 60000ull, true);
    }
    CHECK(m.unverifiedRequests == 6u);
    // Hard strike 6 fires even during active typing
    CHECK(ar.shouldStart(true, true, true, m, 600100ull, 600050ull));
    ar.start(600100ull);
    ar.markPoweredOn(600600ull);
    CHECK(ar.onAttachReport(true) && ar.phase == 0);
    CHECK(unpackFrame(f64, rr, 24, &rn) == Frame::reports);
    ar.noteAuthRequestTag(authRequestTag(rr[0]));
    CHECK(ar.escalated && ar.currentOffMs() == 900u);
  }
}

// Keyboard reports in frames shaped like the captured ones, through the filter that makes what macOS gets.
static std::vector<uint8_t> keys(uint8_t mods, std::initializer_list<uint8_t> usages)
{
  std::vector<uint8_t> k = {kIdKeyboard, mods, 0};
  k.insert(k.end(), usages);
  k.resize(kKeyboardBytes, 0);
  return k;
}
static bool sentIs(const uint8_t *out, uint8_t mods, std::initializer_list<uint8_t> usages)
{
  const std::vector<uint8_t> want = keys(mods, usages);
  return std::memcmp(out, want.data(), kKeyboardBytes) == 0;
}
static void testKeys()
{
  Report r[24];
  unsigned n = 0;
  uint8_t f[kFrameBytes], out[kKeyboardBytes];
  Keys k;
  // 'a' down, Shift+'a', both up, packed with a consumer key (volume up) and its release in one frame.
  pack(f, 1, {keys(0, {0x04}), keys(0x02, {0x04}), keys(0, {}), {kIdConsumer, 0xe9, 0x00, 0x00, 0x00}, {kIdConsumer, 0, 0, 0, 0}});
  CHECK(frameSumOk(f) && unpackFrame(f, r, 24, &n) == Frame::reports && n == 5);
  k.filter(r[0].bytes, out);
  CHECK(sentIs(out, 0, {0x04}));
  k.filter(r[1].bytes, out);
  CHECK(sentIs(out, 0x02, {0x04}));
  k.filter(r[2].bytes, out);
  CHECK(sentIs(out, 0, {}));
  CHECK(r[3].length == 5 && le16(r[3].bytes + 1) == 0xe9 && r[4].length == 5 && le16(r[4].bytes + 1) == 0);
  // Every modifier bit passes; the mic key (0x6f, F20) and the keys up to 0xa4 pass as they are.
  for (unsigned m = 0; m < 8; ++m) {
    const std::vector<uint8_t> in = keys(uint8_t(1u << m), {0x6f, 0xa4});
    k.filter(in.data(), out);
    CHECK(std::memcmp(out, in.data(), kKeyboardBytes) == 0);
  }
  // Six keys, then ErrorRollOver: the six stay down, the new modifiers count; then a real report again.
  const std::vector<uint8_t> six = keys(0, {0x04, 0x05, 0x06, 0x07, 0x08, 0x09});
  k.filter(six.data(), out);
  const std::vector<uint8_t> roll = keys(0x01, {0x01, 0x01, 0x01, 0x01, 0x01, 0x01});
  k.filter(roll.data(), out);
  CHECK(sentIs(out, 0x01, {0x04, 0x05, 0x06, 0x07, 0x08, 0x09}) && k.rollovers() == 1);
  const std::vector<uint8_t> five = keys(0, {0x04, 0x05, 0x06, 0x07, 0x08});
  k.filter(five.data(), out);
  CHECK(sentIs(out, 0, {0x04, 0x05, 0x06, 0x07, 0x08}));
  // Without fnRow (the default), Right Ctrl + 1 is Ctrl+1.
  const std::vector<uint8_t> ctrl1 = keys(kModRightCtrl, {0x1e});
  k.filter(ctrl1.data(), out);
  CHECK(sentIs(out, kModRightCtrl, {0x1e}));
  // With it: Right Ctrl + 1 is F1 without Ctrl; Ctrl let go first, F1 stays until 1 is up; = and 0 are F12 and F10.
  Keys fn;
  fn.fnRow = true;
  fn.filter(ctrl1.data(), out);
  CHECK(sentIs(out, 0, {0x3a}) && fn.fnHeld() == 1);
  const std::vector<uint8_t> one = keys(0, {0x1e});
  fn.filter(one.data(), out);
  CHECK(sentIs(out, 0, {0x3a}));
  const std::vector<uint8_t> none = keys(0, {});
  fn.filter(none.data(), out);
  CHECK(sentIs(out, 0, {}) && !fn.fnHeld());
  fn.filter(one.data(), out);   // 1 alone is 1
  CHECK(sentIs(out, 0, {0x1e}));
  const std::vector<uint8_t> ctrlEq0 = keys(kModRightCtrl | 0x02, {0x2e, 0x27, 0x04});
  fn.filter(ctrlEq0.data(), out);
  CHECK(sentIs(out, 0x02, {0x45, 0x43, 0x04}));
  const std::vector<uint8_t> leftCtrl1 = keys(0x01, {0x1e});   // Left Ctrl is no Fn
  fn.filter(none.data(), out);
  fn.filter(leftCtrl1.data(), out);
  CHECK(sentIs(out, 0x01, {0x1e}));
  // A detach forgets the keys: a rollover right after one sends nothing down.
  fn.reset();
  fn.filter(roll.data(), out);
  CHECK(sentIs(out, 0x01, {}));
}

// Swipes and taps as report sequences: X and Y in the touchpad's own counts, the contact count as the touchpad sends it.
static void report(uint8_t out[kTouchpadBytes], uint8_t buttons, std::initializer_list<Finger> fingers, int count = -1);
static void testSwipes()
{
  constexpr uint8_t kTouch = 1 | 2 | 4;
  uint8_t tp[kTouchpadBytes], out[2][kPointerBytes];
  // A one-finger swipe right: 300 X counts in 20 reports, 8 ms apart, two reports per frame as the cover may pack them.
  Pointer p(legacy());
  int32_t sumX = 0, sumY = 0;
  unsigned sent = 0;
  Report r[24];
  unsigned n = 0;
  for (unsigned i = 0; i <= 20; i += 2) {
    uint8_t a[kTouchpadBytes], b[kTouchpadBytes], f[kFrameBytes];
    report(a, 0, {{kTouch, 7, uint16_t(1000 + 15 * i), 1000}});
    report(b, 0, {{kTouch, 7, uint16_t(1000 + 15 * (i + 1)), 1000}});
    pack(f, uint8_t(i), {std::vector<uint8_t>(a, a + kTouchpadBytes), std::vector<uint8_t>(b, b + kTouchpadBytes)});
    CHECK(unpackFrame(f, r, 24, &n) == Frame::reports && n == 2 && r[0].length == kTouchpadBytes);
    for (unsigned k = 0; k < n; ++k) {
      const unsigned m = p.touch(r[k].bytes, 8 * (i + k), out);
      for (unsigned j = 0; j < m; ++j, ++sent) { sumX += px(out[j]); sumY += py(out[j]); CHECK(out[j][0] == 0); }
    }
  }
  report(tp, 0, {}, 0);
  CHECK(p.touch(tp, 200, out) == 0);
  CHECK(sumX == 315 / 2 && sumY == 0 && sent > 0);
  Gesture g;
  CHECK(p.takeGesture(&g) && g.most == 1 && g.x0 == 1000 && g.x1 == 1315 && g.travel == 315 && !g.tap && g.moves == sent);
  CHECK(!p.takeGesture(&g));
  // The same distance down in Y counts moves 2/3 as far (51 counts per mm against 34).
  Pointer q(legacy());
  sumY = 0;
  for (unsigned i = 0; i <= 30; ++i) {
    report(tp, 0, {{kTouch, 8, 1500, uint16_t(500 + 10 * i)}});
    const unsigned m = q.touch(tp, 8 * i, out);
    for (unsigned j = 0; j < m; ++j) sumY += py(out[j]);
  }
  CHECK(sumY == 300 * 2 / 3 / 2);
  // A two-finger swipe up: wheel steps (scroll up), no pointer motion; sideways: AC Pan.
  Pointer s(legacy());
  int wheel = 0, pan = 0, moved = 0;
  for (unsigned i = 0; i <= 10; ++i) {
    report(tp, 0, {{kTouch, 1, 1000, uint16_t(1500 - 30 * i)}, {kTouch, 2, 1400, uint16_t(1500 - 30 * i)}});
    const unsigned m = s.touch(tp, 8 * i, out);
    for (unsigned j = 0; j < m; ++j) { wheel += int8_t(out[j][5]); pan += int8_t(out[j][6]); moved += px(out[j]) != 0 || py(out[j]) != 0; }
  }
  CHECK(wheel == 4 && pan == 0 && moved == 0);   // 300 Y counts = 200 X counts: 4 steps of 50
  for (unsigned i = 0; i <= 10; ++i) {
    report(tp, 0, {{kTouch, 1, uint16_t(1000 + 20 * i), 1200}, {kTouch, 2, uint16_t(1400 + 20 * i), 1200}});
    const unsigned m = s.touch(tp, 100 + 8 * i, out);
    for (unsigned j = 0; j < m; ++j) pan += int8_t(out[j][6]);
  }
  CHECK(pan == 4);
  report(tp, 0, {}, 0);
  s.touch(tp, 300, out);
  CHECK(s.takeGesture(&g) && g.most == 2 && g.scrolls >= 6 && g.moves == 0);
  // The contact count rules: a slot past it is not a finger, even with its tip flag left set.
  Pointer c(legacy());
  report(tp, 0, {{kTouch, 3, 1000, 1000}, {kTouch, 4, 2000, 1000}}, 1);
  CHECK(c.touch(tp, 0, out) == 0);
  report(tp, 0, {{kTouch, 3, 1100, 1000}, {kTouch, 4, 2500, 1000}}, 1);   // one finger moving, a stale second slot
  CHECK(c.touch(tp, 8, out) == 1 && px(out[0]) == 50 && out[0][5] == 0);
  report(tp, 0, {{kTouch, 3, 1100, 1000}}, 0);                            // count 0: lifted, whatever the flags
  CHECK(c.touch(tp, 16, out) == 0 && c.takeGesture(&g) && g.most == 1);
  // Over three contacts: the next count-0 report is the same frame's continuation and changes nothing.
  report(tp, 0, {{kTouch, 1, 800, 900}, {kTouch, 2, 1200, 900}, {kTouch, 3, 1600, 900}}, 4);
  c.touch(tp, 100, out);
  report(tp, 0, {{kTouch, 4, 2000, 900}}, 0);
  CHECK(c.touch(tp, 101, out) == 0 && c.continuations() == 1 && !c.takeGesture(&g));
  report(tp, 0, {}, 0);
  c.touch(tp, 400, out);
  CHECK(c.takeGesture(&g) && g.most == 3);
  // A touchpad that never sends a count: the tip flags decide.
  Pointer z(legacy());
  report(tp, 0, {{kTouch, 5, 1000, 1000}}, 0);
  z.touch(tp, 0, out);
  report(tp, 0, {{kTouch, 5, 1040, 1000}}, 0);
  CHECK(z.touch(tp, 8, out) == 1 && px(out[0]) == 20);
  // A press started with two fingers stays the right button when one lifts; one started with one stays left.
  Pointer b(legacy());
  report(tp, 0, {{kTouch, 1, 1000, 1000}, {kTouch, 2, 1400, 1000}});
  b.touch(tp, 0, out);
  report(tp, 1, {{kTouch, 1, 1000, 1000}, {kTouch, 2, 1400, 1000}});
  CHECK(b.touch(tp, 10, out) == 1 && out[0][0] == 2);
  report(tp, 1, {{kTouch, 1, 1000, 1000}});
  CHECK(b.touch(tp, 20, out) == 0);                     // still the right button: nothing changes
  report(tp, 0, {{kTouch, 1, 1000, 1000}});
  CHECK(b.touch(tp, 30, out) == 1 && out[0][0] == 0);
  report(tp, 1, {{kTouch, 1, 1000, 1000}});
  CHECK(b.touch(tp, 40, out) == 1 && out[0][0] == 1);
  report(tp, 1, {{kTouch, 1, 1000, 1000}, {kTouch, 2, 1400, 1000}});
  CHECK(b.touch(tp, 50, out) == 0);                     // a second finger during a left press: still left
  report(tp, 2, {{kTouch, 1, 1000, 1000}});             // the second button: right
  CHECK(b.touch(tp, 60, out) == 1 && out[0][0] == 2);
  report(tp, 0, {}, 0);
  CHECK(b.touch(tp, 70, out) == 1 && out[0][0] == 0 && b.takeGesture(&g) && g.pressed && !g.tap);
  // A two-finger tap: the right button clicked; a reset (detach) keeps the counters.
  Pointer t(legacy());
  report(tp, 0, {{kTouch, 1, 1000, 1000}, {kTouch, 2, 1400, 1000}});
  t.touch(tp, 0, out);
  report(tp, 0, {}, 0);
  CHECK(t.touch(tp, 90, out) == 2 && out[0][0] == 2 && out[1][0] == 0 && t.takeGesture(&g) && g.tap && g.most == 2);
  report(tp, 0, {{kTouch, 1, 1000, 1000}});
  t.touch(tp, 200, out);
  t.reset();
  CHECK(t.taps() == 1 && t.gestures() == 1 && !t.takeGesture(&g));
  report(tp, 0, {{kTouch, 1, 1300, 1000}});              // after the reset the finger starts again: no jump
  CHECK(t.touch(tp, 210, out) == 0);
}
static void report(uint8_t out[kTouchpadBytes], uint8_t buttons, std::initializer_list<Finger> fingers, int count)
{
  touchpad(out, buttons, fingers);
  if (count >= 0) out[26] = uint8_t(count);
}

// ------------------------------------------------------------------------------------------------------------------- cmd-db
static void testCmdDb()
{
  std::vector<uint8_t> db(1024, 0);
  putLe32(&db[4], kCmdDbMagic);
  // Slave 0 (id 3, ARC) one entry; slave 1 (id 4, VRM) two entries.
  auto slave = [&](unsigned s, uint16_t id, uint16_t heads, uint16_t count) {
    putLe16(&db[8 + 16 * s], id); putLe16(&db[8 + 16 * s + 2], heads); putLe16(&db[8 + 16 * s + 6], count);
  };
  auto entry = [&](size_t at, const char *name, uint32_t address) {
    std::memcpy(&db[at], name, std::strlen(name)); putLe32(&db[at + 16], address);
  };
  slave(0, 3, 0, 1);
  slave(1, 4, 24, 2);
  entry(144, "lcx.lvl", 0x30000);
  entry(144 + 24, "ldob11", 0x40100);
  entry(144 + 48, "ldob14", 0x40400);
  uint32_t a = 0;
  CHECK(cmdDbFind(db.data(), db.size(), "ldob11", &a) == 0 && a == 0x40100);
  CHECK(cmdDbFind(db.data(), db.size(), "ldob14", &a) == 0 && a == 0x40400);
  CHECK(cmdDbFind(db.data(), db.size(), "ldob1", &a) == -2);
  db[4] = 0;
  CHECK(cmdDbFind(db.data(), db.size(), "ldob11", &a) == -1);
  CHECK(rscLayout(0x30000).cmdStride == 24 && rscLayout(0x20000).cmdStride == 20);
}

// ----------------------------------------------------------------------------------------------------------- the descriptors
// Input/output bits per report ID (0: no ID), from the global Report Size/Count/ID items.
static void parse(const uint8_t *d, unsigned n, std::map<int, unsigned> &in, std::map<int, unsigned> &out, int *depth)
{
  unsigned size = 0, count = 0;
  int id = 0;
  *depth = 0;
  for (unsigned i = 0; i < n;) {
    const uint8_t item = d[i];
    const unsigned len = (item & 3) == 3 ? 4 : item & 3;
    uint32_t v = 0;
    for (unsigned k = 0; k < len; ++k) v |= uint32_t(d[i + 1 + k]) << (8 * k);
    switch (item & 0xfc) {
    case 0x74: size = v; break;
    case 0x94: count = v; break;
    case 0x84: id = int(v); break;
    case 0x80: in[id] += size * count; break;
    case 0x90: out[id] += size * count; break;
    case 0xa0: ++*depth; break;
    case 0xc0: --*depth; break;
    default: break;
    }
    i += 1 + len;
  }
}
static void testDescriptors()
{
  std::map<int, unsigned> in, out;
  int depth = 0;
  parse(kKeyboardDescriptor, sizeof kKeyboardDescriptor, in, out, &depth);
  CHECK(depth == 0 && in.size() == 2 && out.size() == 1);
  CHECK(1 + in[kIdKeyboard] / 8 == kKeyboardBytes && 1 + in[kIdConsumer] / 8 == kConsumerBytes && out[kIdKeyboard] == 8);
  in.clear();
  out.clear();
  parse(kPointerDescriptor, sizeof kPointerDescriptor, in, out, &depth);
  CHECK(depth == 0 && in.size() == 1 && out.empty() && in[0] / 8 == kPointerBytes);
}

// ------------------------------------------------------------------------------------ the touchpad as macOS sees it (2026-11-12)
// The touchpad descriptor read item by item as IOHIDFamily would: the resolution of the relative X element and of the Wheel, as
// IOHIDEventService::determineResolution computes it (logical range over physical range, the unit exponent's power of ten on the
// logical side for a negative exponent, an integer quotient; none when a physical bound equals the logical one).
struct Axis { int32_t lmin = 0, lmax = 0, pmin = 0, pmax = 0, exponent = 0; bool relative = false, seen = false; };
static int32_t sx(uint32_t v, unsigned len) { return len == 1 ? int8_t(v) : len == 2 ? int16_t(v) : int32_t(v); }
static void readTouchpad(const uint8_t *d, unsigned n, Axis *x, Axis *wheel, unsigned *inBits, int *depth)
{
  int32_t lmin = 0, lmax = 0, pmin = 0, pmax = 0, exponent = 0;
  unsigned size = 0, count = 0, page = 0;
  unsigned usages[8], nUsages = 0;
  *inBits = 0;
  *depth = 0;
  for (unsigned i = 0; i < n;) {
    const uint8_t item = d[i];
    const unsigned len = (item & 3) == 3 ? 4 : item & 3;
    uint32_t v = 0;
    for (unsigned k = 0; k < len; ++k) v |= uint32_t(d[i + 1 + k]) << (8 * k);
    switch (item & 0xfc) {
    case 0x04: page = v; break;
    case 0x08: if (nUsages < 8) usages[nUsages++] = len == 4 ? v : (page << 16 | v); break;
    case 0x14: lmin = sx(v, len); break;
    case 0x24: lmax = sx(v, len); break;
    case 0x34: pmin = sx(v, len); break;
    case 0x44: pmax = sx(v, len); break;
    case 0x54: exponent = int32_t(v & 0x0f); break;
    case 0x74: size = v; break;
    case 0x94: count = v; break;
    case 0xa0: ++*depth; nUsages = 0; break;
    case 0xc0: --*depth; break;
    case 0x80:
      *inBits += size * count;
      for (unsigned u = 0; u < nUsages; ++u) {
        Axis a;
        a.lmin = lmin; a.lmax = lmax; a.pmin = pmin; a.pmax = pmax; a.exponent = exponent; a.relative = v & 4; a.seen = true;
        if (usages[u] == 0x10030) *x = a;
        if (usages[u] == 0x10038) *wheel = a;
      }
      nUsages = 0;
      break;
    default: break;
    }
    i += 1 + len;
  }
}
static int32_t resolution(const Axis &a)
{
  if (!a.relative || a.pmin == a.lmin || a.pmax == a.lmax) return 0;
  int64_t logical = a.lmax - a.lmin, physical = a.pmax - a.pmin;
  if (a.exponent < 8) for (int i = a.exponent; i > 0; --i) physical *= 10;
  else for (int i = 0x10 - a.exponent; i > 0; --i) logical *= 10;
  return int32_t(logical / physical);
}
static void testTouchpadDescriptor()
{
  struct Case { uint32_t dpi, scroll, wantDpi, wantScroll; };
  const Case cases[] = {{400, 90, 400, 90}, {865, 90, 865, 90}, {120, 10, 120, 10}, {4000, 900, 4000, 900}, {50, 5, 120, 10},
                        {9000, 2000, 4000, 900}, {200, 0, 200, 0}, {433, 37, 433, 37}};
  for (const Case &c : cases) {
    const TouchpadDescriptor d = makeTouchpadDescriptor(c.dpi, c.scroll);
    Axis x, wheel;
    unsigned bits = 0;
    int depth = 0;
    readTouchpad(d.bytes, d.length, &x, &wheel, &bits, &depth);
    CHECK(d.length <= sizeof d.bytes && depth == 0 && bits == 8 * kPointerBytes && x.seen && wheel.seen);
    CHECK(x.lmin == -32767 && x.lmax == 32767 && wheel.lmin == -127 && wheel.lmax == 127);
    CHECK(resolution(x) == int32_t(c.wantDpi) && resolution(wheel) == int32_t(c.wantScroll));
  }
  // The default is the device's descriptor; the same report as PianoDwc3's pointer (whose descriptor is untouched).
  CHECK(deviceInfo(Kind::touchpad).descriptor == kTouchpadDefault.bytes && deviceInfo(Kind::touchpad).descriptorBytes == kTouchpadDefault.length);
  CHECK(deviceInfo(Kind::pointer).descriptor == kPointerDescriptor && deviceInfo(Kind::touchpad).usage == 0x02);
  std::map<int, unsigned> in, out;
  int depth = 0;
  parse(kTouchpadDefault.bytes, kTouchpadDefault.length, in, out, &depth);
  CHECK(depth == 0 && in.size() == 1 && in[0] / 8 == kPointerBytes && out.empty());
}

// Two-finger scrolling with the defaults: fine counts, natural direction, the axis lock.
static void scroll(Pointer &p, uint64_t t0, int dx, int dy, unsigned reports, int *wheel, int *pan, unsigned *withWheel)
{
  constexpr uint8_t kTouch = 1 | 2 | 4;
  uint8_t tp[kTouchpadBytes], out[2][kPointerBytes];
  *wheel = *pan = 0;
  *withWheel = 0;
  for (unsigned i = 0; i <= reports; ++i) {
    const uint16_t x = uint16_t(1200 + dx * int(i)), y = uint16_t(1200 + dy * int(i));
    touchpad(tp, 0, {{kTouch, 1, x, y}, {kTouch, 2, uint16_t(x + 400), y}});
    const unsigned m = p.touch(tp, t0 + 8 * i, out);
    for (unsigned j = 0; j < m; ++j) {
      *wheel += int8_t(out[j][5]);
      *pan += int8_t(out[j][6]);
      *withWheel += out[j][5] != 0;
      CHECK(px(out[j]) == 0 && py(out[j]) == 0 && out[j][0] == 0);
    }
  }
  touchpad(tp, 0, {});
  p.touch(tp, t0 + 8 * reports + 500, out);
}
static void testScrolling()
{
  int wheel = 0, pan = 0;
  unsigned withWheel = 0;
  // Fingers up 300 Y counts (= 200 X counts) with a little sideways drift: 40 wheel counts up, spread over the reports, no pan.
  Pointer p;
  scroll(p, 0, 2, -30, 10, &wheel, &pan, &withWheel);
  CHECK(wheel == 40 && pan == 0 && withWheel >= 8);
  // Down: content follows the fingers the other way.
  scroll(p, 1000, -2, 30, 10, &wheel, &pan, &withWheel);
  CHECK(wheel == -40 && pan == 0);
  // Sideways with a little vertical drift: AC Pan only (fingers right = pan right).
  scroll(p, 2000, 20, 3, 10, &wheel, &pan, &withWheel);
  CHECK(pan == 40 && wheel == 0);
  // A diagonal start leaves both axes free.
  scroll(p, 3000, 20, 30, 10, &wheel, &pan, &withWheel);
  CHECK(pan == 40 && wheel == -40);
  // scrollInvert flips both.
  PointerConfig c;
  c.scrollInvert = true;
  Pointer q(c);
  scroll(q, 0, 0, -30, 10, &wheel, &pan, &withWheel);
  CHECK(wheel == -40);
  scroll(q, 1000, 20, 0, 10, &wheel, &pan, &withWheel);
  CHECK(pan == -40);
  // Under 1.2 mm nothing scrolls yet (the axis is not decided); the pending travel comes out once it is.
  Pointer r;
  constexpr uint8_t kTouch = 1 | 2 | 4;
  uint8_t tp[kTouchpadBytes], out[2][kPointerBytes];
  touchpad(tp, 0, {{kTouch, 1, 1000, 1000}, {kTouch, 2, 1400, 1000}});
  r.touch(tp, 0, out);
  touchpad(tp, 0, {{kTouch, 1, 1000, 970}, {kTouch, 2, 1400, 970}});      // 20 X counts: undecided
  CHECK(r.touch(tp, 8, out) == 0);
  touchpad(tp, 0, {{kTouch, 1, 1000, 940}, {kTouch, 2, 1400, 940}});      // 40: vertical, 8 counts out at once
  CHECK(r.touch(tp, 16, out) == 1 && out[0][5] == 8);
  // One finger with the defaults: one pointer count per touchpad count.
  Pointer m;
  int sum = 0;
  for (unsigned i = 0; i <= 20; ++i) {
    touchpad(tp, 0, {{kTouch, 9, uint16_t(1000 + 15 * i), 1000}});
    const unsigned k = m.touch(tp, 1000 + 8 * i, out);
    for (unsigned j = 0; j < k; ++j) sum += px(out[j]);
  }
  CHECK(sum == 300);
}

static void testPalmDuringTouchpadGesture()
{
  constexpr uint8_t touch = 7, palm = 3;
  uint8_t tp[kTouchpadBytes], out[2][kPointerBytes];
  Pointer p;
  touchpad(tp, 0, {{touch, 1, 1000, 1000}, {touch, 2, 1400, 1000}, {palm, 3, 2000, 1000}});
  CHECK(p.touch(tp, 0, out) == 0);
  touchpad(tp, 0, {{touch, 1, 1000, 940}, {touch, 2, 1400, 940}, {palm, 3, 2000, 1300}});
  CHECK(p.touch(tp, 8, out) == 1 && out[0][5] == 8 && out[0][0] == 0);
  touchpad(tp, 0, {{touch, 1, 1000, 940}, {palm, 2, 1400, 940}});
  CHECK(p.touch(tp, 16, out) == 0);
  touchpad(tp, 0, {});
  CHECK(p.touch(tp, 24, out) == 0 && p.taps() == 0);

  touchpad(tp, 0, {{touch, 1, 1000, 1000}});
  CHECK(p.touch(tp, 1000, out) == 0);
  touchpad(tp, 0, {{palm, 1, 1000, 1000}});
  CHECK(p.touch(tp, 1020, out) == 0 && p.taps() == 0);
  touchpad(tp, 0, {{touch, 2, 1400, 1000}, {palm, 1, 1000, 1000}});
  CHECK(p.touch(tp, 1040, out) == 0);
  touchpad(tp, 0, {{palm, 1, 1000, 1000}});
  CHECK(p.touch(tp, 1080, out) == 2 && out[0][0] == 1 && out[1][0] == 0 && p.taps() == 1);
}

// Three-finger swipes: recognised once per touch, sent as Control + arrow only with gestures on.
static Swipe swipeTouch(Pointer &p, uint64_t t0, int dx, int dy, unsigned *wheelReports, Swipe *logged)
{
  constexpr uint8_t kTouch = 1 | 2 | 4;
  uint8_t tp[kTouchpadBytes], out[2][kPointerBytes];
  Swipe sent = Swipe::none;
  *wheelReports = 0;
  for (unsigned i = 0; i <= 12; ++i) {
    const uint16_t x = uint16_t(1500 + dx * int(i)), y = uint16_t(1000 + dy * int(i));
    touchpad(tp, 0, {{kTouch, 1, x, y}, {kTouch, 2, uint16_t(x + 300), y}, {kTouch, 3, uint16_t(x + 600), y}});
    const unsigned m = p.touch(tp, t0 + 8 * i, out);
    for (unsigned j = 0; j < m; ++j) *wheelReports += out[j][5] || out[j][6] || px(out[j]) || py(out[j]);
    const Swipe s = p.takeSwipe();
    if (s != Swipe::none) {
      CHECK(sent == Swipe::none);   // once
      sent = s;
    }
  }
  touchpad(tp, 0, {});
  p.touch(tp, t0 + 600, out);
  Gesture g;
  CHECK(p.takeGesture(&g) && g.most == 3);
  *logged = g.swipe;
  return sent;
}
static void testGestures()
{
  PointerConfig on;
  on.gestures = true;
  Pointer p(on);
  unsigned moved = 0;
  Swipe logged = Swipe::none;
  CHECK(swipeTouch(p, 0, 0, -50, &moved, &logged) == Swipe::up && logged == Swipe::up && moved == 0);   // 600 Y = 400 X up
  CHECK(swipeTouch(p, 1000, 0, 50, &moved, &logged) == Swipe::down && moved == 0);
  CHECK(swipeTouch(p, 2000, -40, 0, &moved, &logged) == Swipe::left && moved == 0);
  CHECK(swipeTouch(p, 3000, 40, 0, &moved, &logged) == Swipe::right && p.swipes() == 4);
  CHECK(swipeTouch(p, 4000, 30, 45, &moved, &logged) == Swipe::none && logged == Swipe::none);   // diagonal: nothing
  CHECK(swipeTouch(p, 5000, 0, -10, &moved, &logged) == Swipe::none);                            // 4 mm: too short
  CHECK(swipeUsage(Swipe::up) == 0x52 && swipeUsage(Swipe::down) == 0x51 && swipeUsage(Swipe::left) == 0x4f &&
        swipeUsage(Swipe::right) == 0x50 && !swipeUsage(Swipe::none));
  // Off (the default): nothing is sent, three fingers scroll, the swipe is still in the gesture's log line.
  Pointer q;
  CHECK(swipeTouch(q, 0, 0, -50, &moved, &logged) == Swipe::none && logged == Swipe::up && moved > 0);
  // A three-finger tap is the middle button.
  Pointer t;
  constexpr uint8_t kTouch = 1 | 2 | 4;
  uint8_t tp[kTouchpadBytes], out[2][kPointerBytes];
  touchpad(tp, 0, {{kTouch, 1, 1000, 1000}, {kTouch, 2, 1300, 1000}, {kTouch, 3, 1600, 1000}});
  t.touch(tp, 0, out);
  touchpad(tp, 0, {});
  CHECK(t.touch(tp, 100, out) == 2 && out[0][0] == 4 && out[1][0] == 0);
  // The shortcut through the keyboard: Control, Control + the arrow, Control, nothing, over whatever is held (Shift + a here).
  Keys k;
  uint8_t in[kKeyboardBytes] = {kIdKeyboard, 0x02, 0, 0x04}, sent[kKeyboardBytes], r[4][kKeyboardBytes];
  k.filter(in, sent);
  CHECK(k.shortcut(swipeUsage(Swipe::up), r) == 4);
  CHECK(sentIs(r[0], 0x03, {0x04}) && sentIs(r[1], 0x03, {0x04, 0x52}) && sentIs(r[2], 0x03, {0x04}) && sentIs(r[3], 0x02, {0x04}));
  Keys empty;
  empty.shortcut(swipeUsage(Swipe::left), r);
  CHECK(sentIs(r[0], 0x01, {}) && sentIs(r[1], 0x01, {0x4f}) && sentIs(r[3], 0x00, {}));
}

// Taps on by default; a touch that starts right after typing is ignored; the press settles the motion.
static void testTapsAndTyping()
{
  constexpr uint8_t kTouch = 1 | 2 | 4;
  uint8_t tp[kTouchpadBytes], out[2][kPointerBytes];
  // Tap: one finger left, two right (defaults).
  Pointer p;
  touchpad(tp, 0, {{kTouch, 1, 1000, 1000}});
  p.touch(tp, 0, out);
  touchpad(tp, 0, {});
  CHECK(p.touch(tp, 90, out) == 2 && out[0][0] == 1 && out[1][0] == 0);
  // tap=0: no click.
  PointerConfig noTap;
  noTap.tap = false;
  Pointer n(noTap);
  touchpad(tp, 0, {{kTouch, 1, 1000, 1000}});
  n.touch(tp, 0, out);
  touchpad(tp, 0, {});
  CHECK(n.touch(tp, 90, out) == 0 && n.taps() == 0);
  // A key at 1000 ms: a touch at 1100 moves nothing and taps nothing; its press still clicks; one at 1400 moves.
  p.keyTyped(1000);
  touchpad(tp, 0, {{kTouch, 2, 1000, 1000}});
  p.touch(tp, 1100, out);
  touchpad(tp, 0, {{kTouch, 2, 1200, 1000}});
  CHECK(p.touch(tp, 1110, out) == 0);
  touchpad(tp, 1, {{kTouch, 2, 1200, 1000}});
  CHECK(p.touch(tp, 1120, out) == 1 && out[0][0] == 1);
  touchpad(tp, 0, {});
  CHECK(p.touch(tp, 1150, out) == 1 && out[0][0] == 0);
  Gesture g;
  CHECK(p.takeGesture(&g) && g.typing && !g.tap);
  touchpad(tp, 0, {{kTouch, 3, 1000, 1000}});
  p.touch(tp, 1400, out);
  touchpad(tp, 0, {{kTouch, 3, 1100, 1000}});
  CHECK(p.touch(tp, 1410, out) == 1 && px(out[0]) == 100);
  touchpad(tp, 0, {});
  p.touch(tp, 1500, out);
  // Keys::newKey: a modifier alone or a held key is no typing; a new key is.
  const std::vector<uint8_t> a = keys(0, {0x04}), shiftA = keys(0x02, {0x04}), ab = keys(0, {0x04, 0x05}), none = keys(0, {});
  CHECK(Keys::newKey(none.data(), a.data()) && !Keys::newKey(a.data(), shiftA.data()) && Keys::newKey(a.data(), ab.data()) &&
        !Keys::newKey(ab.data(), a.data()));
  // The press: for 50 ms after it changes the finger moves nothing (no jump afterwards either).
  Pointer s;
  touchpad(tp, 0, {{kTouch, 4, 1000, 1000}});
  s.touch(tp, 2000, out);
  touchpad(tp, 1, {{kTouch, 4, 1030, 1000}});
  CHECK(s.touch(tp, 2010, out) == 1 && out[0][0] == 1 && px(out[0]) == 0);
  touchpad(tp, 1, {{kTouch, 4, 1060, 1000}});
  CHECK(s.touch(tp, 2040, out) == 0);
  touchpad(tp, 1, {{kTouch, 4, 1100, 1000}});
  CHECK(s.touch(tp, 2070, out) == 1 && px(out[0]) == 40 && out[0][0] == 1);   // a drag goes on
}

// 2026-11-12 (attend4: 9 of 31 presses with two fingers down, a thumb at Y 1800-1914; attend1: three 33-56 ms taps inside screen
// taps): a resting thumb is not counted, two fingers far apart press the left button, the tap's limits, the tap veto.
static bool gVetoAnswer = false;
static uint32_t gVetoAsked = 0, gVetoMs = 0;
static bool vetoHook(void *, uint32_t ms)
{
  ++gVetoAsked;
  gVetoMs = ms;
  return gVetoAnswer;
}
static void testRestingThumb()
{
  constexpr uint8_t kTouch = 1 | 2 | 4;
  uint8_t tp[kTouchpadBytes], out[2][kPointerBytes];
  Gesture g;
  {   // a thumb resting at the bottom edge, a finger above pressing: the left button
    Pointer p;
    touchpad(tp, 0, {{kTouch, 1, 1600, 1900}, {kTouch, 2, 1500, 900}});
    p.touch(tp, 0, out);
    touchpad(tp, 1, {{kTouch, 1, 1600, 1900}, {kTouch, 2, 1500, 900}});
    CHECK(p.touch(tp, 100, out) == 1 && out[0][0] == 1);
    touchpad(tp, 0, {});
    CHECK(p.touch(tp, 300, out) == 1 && out[0][0] == 0);
    CHECK(p.takeGesture(&g) && g.pressed && g.pressButton == 1 && g.rested && g.most == 1);
  }
  {   // the same with restingThumb off: two fingers, the right button (the behaviour before)
    PointerConfig c;
    c.restingThumb = false;
    Pointer p(c);
    touchpad(tp, 0, {{kTouch, 1, 1600, 1900}, {kTouch, 2, 1500, 900}});
    p.touch(tp, 0, out);
    touchpad(tp, 1, {{kTouch, 1, 1600, 1900}, {kTouch, 2, 1500, 900}});
    CHECK(p.touch(tp, 100, out) == 1 && out[0][0] == 2);
  }
  {   // a thumb resting, a finger moving above it: the pointer moves (one finger), nothing scrolls
    Pointer p;
    touchpad(tp, 0, {{kTouch, 1, 1600, 1950}, {kTouch, 2, 1500, 900}});
    p.touch(tp, 0, out);
    touchpad(tp, 0, {{kTouch, 1, 1600, 1950}, {kTouch, 2, 1600, 900}});
    CHECK(p.touch(tp, 10, out) == 1 && px(out[0]) == 100 && out[0][5] == 0 && out[0][6] == 0);
  }
  {   // two fingers close together above the edge: a two-finger click, the right button
    Pointer p;
    touchpad(tp, 0, {{kTouch, 1, 1500, 900}, {kTouch, 2, 2100, 950}});
    p.touch(tp, 0, out);
    touchpad(tp, 1, {{kTouch, 1, 1500, 900}, {kTouch, 2, 2100, 950}});
    CHECK(p.touch(tp, 100, out) == 1 && out[0][0] == 2);
  }
  {   // two fingers 50 mm apart (1700 X counts): one pressing, one resting: the left button
    Pointer p;
    touchpad(tp, 0, {{kTouch, 1, 800, 900}, {kTouch, 2, 2500, 900}});
    p.touch(tp, 0, out);
    touchpad(tp, 1, {{kTouch, 1, 800, 900}, {kTouch, 2, 2500, 900}});
    CHECK(p.touch(tp, 100, out) == 1 && out[0][0] == 1);
  }
  {   // both fingers in the bottom fifth: nothing above, so both count (a two-finger click low on the pad)
    Pointer p;
    touchpad(tp, 0, {{kTouch, 1, 1500, 1900}, {kTouch, 2, 2000, 1950}});
    p.touch(tp, 0, out);
    touchpad(tp, 1, {{kTouch, 1, 1500, 1900}, {kTouch, 2, 2000, 1950}});
    CHECK(p.touch(tp, 100, out) == 1 && out[0][0] == 2);
  }
  {   // the tap's limits: 200 ms is a tap (220), 240 ms is not; 120 counts of travel is a tap (150)
    Pointer p;
    touchpad(tp, 0, {{kTouch, 1, 1000, 1000}});
    p.touch(tp, 0, out);
    touchpad(tp, 0, {});
    CHECK(p.touch(tp, 200, out) == 2 && out[0][0] == 1);
    touchpad(tp, 0, {{kTouch, 2, 1000, 1000}});
    p.touch(tp, 1000, out);
    touchpad(tp, 0, {});
    CHECK(p.touch(tp, 1240, out) == 0);
    touchpad(tp, 0, {{kTouch, 3, 1000, 1000}});
    p.touch(tp, 2000, out);
    touchpad(tp, 0, {{kTouch, 3, 1120, 1000}});
    p.touch(tp, 2050, out);
    touchpad(tp, 0, {});
    CHECK(p.touch(tp, 2110, out) == 2 && out[0][0] == 1 && p.taps() == 2);
  }
  {   // the veto: asked with the tap's duration; true drops the tap (nothing sent, the gesture says so), false lets it through
    PointerConfig c;
    c.tapVeto = vetoHook;
    Pointer p(c);
    gVetoAnswer = true;
    touchpad(tp, 0, {{kTouch, 1, 1000, 1000}});
    p.touch(tp, 0, out);
    touchpad(tp, 0, {});
    CHECK(p.touch(tp, 45, out) == 0 && gVetoAsked == 1 && gVetoMs == 45 && p.vetoes() == 1 && p.taps() == 0);
    CHECK(p.takeGesture(&g) && g.vetoed && !g.tap);
    gVetoAnswer = false;
    touchpad(tp, 0, {{kTouch, 1, 1000, 1000}});
    p.touch(tp, 1000, out);
    touchpad(tp, 0, {});
    CHECK(p.touch(tp, 1100, out) == 2 && out[0][0] == 1 && gVetoAsked == 2 && p.taps() == 1);
    CHECK(p.takeGesture(&g) && !g.vetoed && g.tap == 1);
    // a press is never asked about: it is not a tap
    touchpad(tp, 1, {{kTouch, 1, 1000, 1000}});
    p.touch(tp, 2000, out);
    touchpad(tp, 0, {});
    p.touch(tp, 2050, out);
    CHECK(gVetoAsked == 2);
  }
}

// The cover's backlight.
static void testBacklight()
{
  Backlight b;
  b.configure(0, 0);                       // the default: off, sent on attach
  CHECK(b.attach(0) == 0 && b.input(10) == -1 && b.tick(100000) == -1);
  CHECK(b.consumer(0x79, 20) == 10 && b.consumer(0x79, 30) == 20);
  for (unsigned i = 0; i < 12; ++i) b.consumer(0x79, 40);
  CHECK(b.level() == 100 && b.consumer(0x79, 50) == -1 && b.consumer(0x7a, 60) == 90);
  CHECK(b.consumer(0x7c, 70) == 0 && b.consumer(0x7c, 80) == 90 && b.consumer(0xe9, 90) == -1);
  Backlight idle;
  idle.configure(50, 5000);
  CHECK(idle.attach(1000) == 50 && idle.tick(3000) == -1 && idle.tick(6000) == 0 && idle.tick(7000) == -1);
  CHECK(idle.input(8000) == 50 && idle.input(8100) == -1 && idle.tick(12000) == -1 && idle.tick(13100) == 0);
  idle.detach();
  CHECK(idle.attach(20000) == 50);
  Backlight never;
  never.configure(101, 1000);
  CHECK(never.attach(0) == -1 && never.tick(5000) == -1 && never.input(6000) == -1);
  Command c[5];
  CHECK(attachCommands(false, 1, 0, c) == 5 && c[4].cmd == kCmdBacklight && c[4].value == 0);
}

// The poll plan: fast while frames flow, then idle, slow when detached or closed; a minute's wakeups.
static void testPollPlan()
{
  PollPlan p;
  const PollConfig &c = p.config();
  CHECK(c.activeMs == 4 && c.idleMs == 30 && c.slowMs == 200 && c.holdMs == 2000 && c.hallMs == 500);
  // Before any frame: idle when attached and open, slow when detached or closed.
  CHECK(p.mode(0, true, false) == PollMode::idle && p.mode(0, false, false) == PollMode::slow && p.mode(0, true, true) == PollMode::slow);
  // A frame: 4 ms for 2 s whatever the cover's state (an attach message arrives detached), then back.
  p.activity(10000);
  CHECK(p.mode(10000, true, false) == PollMode::active && p.mode(11999, false, true) == PollMode::active);
  CHECK(p.mode(12000, true, false) == PollMode::idle && p.mode(12000, false, false) == PollMode::slow);
  CHECK(p.sleepMs(PollMode::active) == 4 && p.sleepMs(PollMode::idle) == 30 && p.sleepMs(PollMode::slow) == 200);
  CHECK(p.readEveryMs(PollMode::active) == 1000 && p.readEveryMs(PollMode::idle) == 5000 && p.readEveryMs(PollMode::slow) == 10000);
  // Typing: each key keeps it active; the first key after a pause waits at most one idle period.
  p.activity(20000);
  p.activity(21500);
  CHECK(p.mode(23400, true, false) == PollMode::active && p.mode(23500, true, false) == PollMode::idle);
  // A minute of the loop as it sleeps: 10 s of typing (active), the rest idle: about 2,500 + 1,666 wakeups, not 15,000.
  PollPlan q;
  uint64_t t = 0;
  unsigned wakes = 0;
  PollPlan::Minute m = {};
  bool got = false;
  while (!got) {
    if (t < 10000 && t % 100 == 0) q.activity(t);   // a frame every 100 ms for 10 s
    const PollMode mode = q.mode(t, true, false);
    q.wake(t, mode);
    ++wakes;
    got = q.takeMinute(&m);
    t += q.sleepMs(mode);
  }
  CHECK(m.ms >= 60000 && m.wakes == wakes && m.inMode[0] + m.inMode[1] + m.inMode[2] == m.wakes && !q.takeMinute(&m));
  CHECK(m.inMode[0] > 2900 && m.inMode[0] < 3100 && m.inMode[1] > 1550 && m.inMode[1] < 1700 && m.inMode[2] == 0);
  // Detached for a minute: 300 wakeups.
  PollPlan r;
  for (t = 0, got = false; !got; t += r.sleepMs(r.mode(t, false, false))) {
    r.wake(t, r.mode(t, false, false));
    got = r.takeMinute(&m);
  }
  CHECK(m.wakes == 301 && m.inMode[2] == 301);
  // Tuned.
  PollConfig tuned;
  tuned.idleMs = 50;
  tuned.slowMs = 500;
  r.configure(tuned);
  CHECK(r.sleepMs(PollMode::idle) == 50 && r.sleepMs(PollMode::slow) == 500 && r.sleepMs(PollMode::active) == 4);
}

// The interrupt wait (piano-keyboard-irq=1): its timeout and how it ended.
static void testIrqWait()
{
  PollPlan p;
  // Polled: the mode's sleep. With the interrupt: 500 ms (the hall sensor's period) in every mode; a burst never waits; errors 1 s.
  CHECK(p.waitMs(PollMode::active, false, false, false) == 4 && p.waitMs(PollMode::idle, false, false, false) == 30 &&
        p.waitMs(PollMode::slow, false, false, false) == 200);
  CHECK(p.waitMs(PollMode::active, true, false, false) == 500 && p.waitMs(PollMode::idle, true, false, false) == 500 &&
        p.waitMs(PollMode::slow, true, false, false) == 500);
  CHECK(p.waitMs(PollMode::idle, true, true, false) == 0 && p.waitMs(PollMode::idle, false, true, false) == 0);
  CHECK(p.waitMs(PollMode::idle, true, false, true) == 1000 && p.waitMs(PollMode::idle, false, false, true) == 1000);
  PollConfig slowHall;
  slowHall.hallMs = 2000;
  p.configure(slowHall);
  CHECK(p.waitMs(PollMode::active, true, false, false) == 1000 && p.waitMs(PollMode::idle, true, false, false) == 2000);
  // At rest with the interrupt: two wakeups a second instead of 33.
  PollPlan q;
  uint64_t t = 0;
  unsigned wakes = 0;
  while (t < 60000) {
    t += q.waitMs(q.mode(t, true, false), true, false, false);
    ++wakes;
  }
  CHECK(wakes == 120);
  // The outcomes.
  CHECK(waitEnd(true, true, false) == WaitEnd::irq && waitEnd(true, true, true) == WaitEnd::irq);
  CHECK(waitEnd(true, false, true) == WaitEnd::kick && waitEnd(false, true, false) == WaitEnd::miss);
  CHECK(waitEnd(false, false, false) == WaitEnd::timeout && waitEnd(true, false, false) == WaitEnd::timeout);
  CHECK(waitEnd(false, true, true) == WaitEnd::miss);   // a kick that came too late does not hide a miss
}

// The panel's brightness keys through PianoBacklightClient.h's KeyWatch, fed as the kext feeds it: the consumer usage, and the
// keyboard report as the cover sent it (before the Fn row turns Right Ctrl + 2 into F2).
static void testBrightnessKeys()
{
  pianobacklight::KeyWatch w;
  Report r[24];
  unsigned n = 0;
  uint8_t f[kFrameBytes];
  pack(f, 1, {{kIdConsumer, 0x6f, 0x00, 0, 0}, {kIdConsumer, 0, 0, 0, 0}, {kIdConsumer, 0x70, 0x00, 0, 0}, {kIdConsumer, 0x70, 0, 0, 0}});
  CHECK(unpackFrame(f, r, 24, &n) == Frame::reports && n == 4);
  CHECK(w.consumer(le16(r[0].bytes + 1)) == 1 && w.consumer(le16(r[1].bytes + 1)) == 0 && w.consumer(le16(r[2].bytes + 1)) == -1 &&
        w.consumer(le16(r[3].bytes + 1)) == 0);   // held: one step
  CHECK(w.consumer(0xe9) == 0);                   // volume up is not brightness
  Keys k;
  k.fnRow = true;
  const std::vector<uint8_t> ctrl2 = keys(kModRightCtrl, {0x1f}), none = keys(0, {});
  uint8_t out[kKeyboardBytes];
  k.filter(ctrl2.data(), out);
  CHECK(sentIs(out, 0, {0x3b}));                  // macOS gets F2
  CHECK(w.keyboard(ctrl2.data()) == 1);           // the panel gets a step up from the raw report
  CHECK(w.keyboard(ctrl2.data()) == 0 && w.keyboard(none.data()) == 0);
  const std::vector<uint8_t> ctrl1 = keys(kModRightCtrl, {0x1e});
  CHECK(w.keyboard(ctrl1.data()) == -1);
}

// The power policy parts (CoverPower.h): the gate, the latch, the MCU's power.
static void testCoverPower()
{
  {   // the gate: off by default; on, a closed cover drops reports (released once at the closing), an open one passes them
    InputGate g;
    CHECK(!g.hall(0) && g.pass() && !g.closed());
    g.configure(true);
    CHECK(g.hall(1) == false && g.pass());
    CHECK(g.hall(0) == true && g.closed());          // closing: the caller releases every key and button
    CHECK(g.hall(0) == false);                       // still closed: not again
    CHECK(!g.pass() && !g.pass() && g.dropped() == 2 && g.droppedNow() == 2);
    CHECK(!g.hall(1) && g.pass() && !g.closed());
    CHECK(g.hall(0) && g.droppedNow() == 0 && !g.pass() && g.dropped() == 3);
    CHECK(!g.hall(-1) && g.pass());                  // not read (piano-keyboard-hall=0): open
    CHECK(g.changes() == 4);
  }
  {   // gpio95's latch word: armed = raw status, rising edge, polarity high, enable off; the other bits (target, bit 7) as found
    const uint32_t found = 0x000002e1;   // target 2, wakeup bits 7/6 set, detection level, enable on
    const uint32_t armed = latchCfg(found, true);
    CHECK((armed & kIntrRaw) && (armed & kIntrEdge) && (armed & kIntrPolarityHigh) && !(armed & kIntrEnable));
    CHECK((armed & kIntrDetectMask) == kIntrEdge && (armed & ~0x1fu) == (found & ~0x1fu));
    const uint32_t off = latchCfg(armed, false);
    CHECK(!(off & kIntrRaw) && !(off & kIntrEnable) && (off & ~(kIntrRaw | kIntrEnable)) == (armed & ~(kIntrRaw | kIntrEnable)));
    CHECK(latchCfg(0, true) == 0x16 && latchCfg(0x1f, false) == 0x0e);
  }
  {   // the decision: PianoPolicy's when it acts, else the own rule; never without the MCU running
    CHECK(!latchDecision(false, true, true, 1, true).arm);
    CHECK(latchDecision(true, true, true, 0, false).arm);    // PianoPolicy decides (its own inputs), whatever ours say
    CHECK(!latchDecision(true, true, false, 1, true).arm);
    CHECK(latchDecision(true, false, false, 1, true).arm && latchDecision(true, false, false, -1, true).arm);
    CHECK(!latchDecision(true, false, false, 0, true).arm && !latchDecision(true, false, false, 1, false).arm);
    CHECK(wakeNow(true, true, 0, false) && !wakeNow(true, false, 1, true));
    CHECK(wakeNow(false, false, 1, true) && wakeNow(false, false, -1, true) && !wakeNow(false, false, 0, true) &&
          !wakeNow(false, false, 1, false));
  }
  using Step = CoverPower::Step;
  {   // off (the default): the MCU always runs, whatever the display or a sleep does
    CoverPower c;
    CHECK(c.display(0, 0) == Step::none && c.sleep(true, 0) == Step::release && c.running());
    CHECK(c.sleep(true, 0) == Step::none && c.asleep());
    CHECK(c.wakeRequest(true, 0) == Step::none && c.sleep(false, 0) == Step::none && c.running());
  }
  {   // on: the display's blank and unblank
    CoverPower c;
    c.configure(true);
    CHECK(c.display(1, 0) == Step::none && c.running());
    CHECK(c.display(0, 100) == Step::blank && !c.running());
    CHECK(c.display(0, 200) == Step::none);
    CHECK(c.display(1, 300) == Step::unblank && c.running());
    CHECK(c.display(-1, 400) == Step::none && c.running());   // the display not known: running
    CHECK(c.blanks() == 1 && c.unblanks() == 1);
  }
  {   // a system sleep with the display on: blank at off; the wake unblanks (display on), as the panel's enable would
    CoverPower c;
    c.configure(true);
    c.display(1, 0);
    CHECK(c.sleep(true, 10) == Step::blank && c.asleep());
    CHECK(c.display(0, 20) == Step::none);   // IOMFB's system power state off during the sleep: still blanked, nothing new
    CHECK(c.sleep(false, 30) == Step::none && !c.running());   // display off recorded: a resume without a display-on sends nothing
    CHECK(c.display(1, 40) == Step::unblank && c.running());
    // the display already off before the sleep: blanked already, nothing at off or on
    c.display(0, 50);
    CHECK(!c.running() && c.sleep(true, 60) == Step::none && c.sleep(false, 70) == Step::none && !c.running());
    // no NativeGopDisplay (-1): the wake unblanks at once
    CoverPower u;
    u.configure(true);
    CHECK(u.sleep(true, 0) == Step::blank && u.sleep(false, 10) == Step::unblank && u.running());
  }
  {   // gpio95's wake request while blanked: the MCU wakes early only when the display may wake; back to blank after 10 s
      // without the display coming on; no early wake while suspended (the kernel's) or when not allowed
    CoverPower c;
    c.configure(true);
    c.display(0, 0);
    CHECK(!c.running());
    CHECK(c.wakeRequest(false, 100) == Step::none && !c.running());
    CHECK(c.wakeRequest(true, 200) == Step::unblank && c.running() && c.earlyWakes() == 1);
    CHECK(c.tick(200 + CoverPower::kEarlyWakeMs - 1) == Step::none && c.running());
    CHECK(c.display(1, 5000) == Step::none && c.running());   // the display came on: no blank later
    CHECK(c.tick(50000) == Step::none && c.running());
    CHECK(c.display(0, 60000) == Step::blank);
    CHECK(c.wakeRequest(true, 61000) == Step::unblank);
    CHECK(c.tick(61000 + CoverPower::kEarlyWakeMs) == Step::blank && !c.running() && c.earlyTimeouts() == 1);
    CHECK(c.sleep(true, 80000) == Step::none && c.wakeRequest(true, 80001) == Step::none && !c.running());
    CHECK(c.sleep(false, 90000) == Step::none && !c.running());
    CHECK(c.wakeRequest(true, 90001) == Step::unblank && c.sleep(true, 90002) == Step::blank);   // a sleep ends the early wake
    CHECK(c.sleep(false, 90003) == Step::none && !c.running());
  }
  {   // the unblank's wait: high at once (no settle), after 3 ms (3 + 5), never (101: given up after 100 ms)
    unsigned slept = 0, polls = 0;
    auto sleep = [&](unsigned ms) { slept += ms; };
    CHECK(ReadyWait::run([&] { return true; }, sleep) == 0 && slept == 0);
    polls = 0;
    CHECK(ReadyWait::run([&] { return ++polls > 3; }, sleep) == 3 && slept == 3 + ReadyWait::kSettleMs);
    slept = 0;
    CHECK(ReadyWait::run([&] { return false; }, sleep) == ReadyWait::kMaxMs + 1 && slept == ReadyWait::kMaxMs);
  }
}

static void testCoverInputRelease()
{
  InputGate gate;
  Pointer p;
  Keys filter;
  const auto pressed = keys(2, {0x04});
  const auto rollover = keys(0, {1});
  uint8_t tp[kTouchpadBytes], pointer[2][kPointerBytes], keyboard[kKeyboardBytes];
  unsigned releases = 0;
  const auto release = [&] {
    Pointer::release(pointer[0]);
    for (uint8_t b : pointer[0]) CHECK(b == 0);
    p.reset();
    filter.reset();
    ++releases;
  };
  const auto holdInput = [&](uint64_t now) {
    CHECK(gate.pass());
    filter.filter(pressed.data(), keyboard);
    CHECK(sentIs(keyboard, 2, {0x04}));
    touchpad(tp, 1, {{7, 1, 1000, 1000}});
    CHECK(p.touch(tp, now, pointer) == 1 && pointer[0][0] == 1);
  };
  const auto checkReleased = [&](uint64_t now) {
    filter.filter(rollover.data(), keyboard);
    CHECK(sentIs(keyboard, 0, {}));
    touchpad(tp, 0, {});
    CHECK(p.touch(tp, now, pointer) == 0 && p.takeSwipe() == Swipe::none);
  };

  CHECK(gate.pass() && !gate.attach(true));
  for (unsigned i = 0; i < 4; ++i) {
    const uint64_t now = 100 * i;
    holdInput(now);
    if (gate.attach(false)) release();
    CHECK(!gate.pass() && !gate.attach(false));   // including later reports in the same frame
    CHECK(!gate.attach(true) && gate.pass());
    checkReleased(now + 10);
  }
  CHECK(releases == 4);

  for (bool blank : {false, true}) {
    CoverPower power;
    power.configure(blank);
    holdInput(1000);
    if (CoverPower::releasesInput(power.display(0, 1010))) release();
    CHECK(releases == (blank ? 6u : 4u));
    if (CoverPower::releasesInput(power.sleep(true, 1020))) release();
    CHECK(power.running() != blank);
    CHECK(!CoverPower::releasesInput(power.sleep(false, 1050)));
    CHECK(!CoverPower::releasesInput(power.display(1, 1060)));
    checkReleased(1070);
  }
  CHECK(releases == 6);
}

static void testHallDebounce()
{
  HallDebounce h;
  InputGate gate;
  gate.configure(true);
  int accepted = 1;
  h.reset(accepted);
  unsigned releases = 0;
  const auto sample = [&](int level, bool edge, uint64_t now) {
    if (!h.sample(accepted, level, edge, now)) return;
    accepted = level;
    if (gate.hall(level)) ++releases;
  };
  sample(0, true, 100);
  CHECK(h.pending() && h.waitMs(100, 500) == HallDebounce::kConfirmMs && gate.pass());
  sample(1, true, 103);
  sample(0, true, 107);
  sample(1, true, 110);
  CHECK(!h.pending() && accepted == 1 && releases == 0);
  sample(0, true, 112);
  sample(0, true, 116);   // a new latched edge pushes back confirmation even if the sampled level is the same
  const uint64_t confirm = 116 + HallDebounce::kConfirmMs;
  sample(0, false, confirm - 1);
  CHECK(accepted == 1 && releases == 0 && h.waitMs(confirm - 1, 500) == 1);
  sample(0, false, confirm);
  CHECK(accepted == 0 && releases == 1 && !gate.pass());
  sample(0, true, 140);
  CHECK(releases == 1);
  sample(1, true, 150);
  sample(1, false, 150 + HallDebounce::kConfirmMs);
  CHECK(accepted == 1 && gate.pass());
  sample(0, false, 650);   // no latch: two agreeing scheduled polls
  sample(1, false, 1150);
  sample(0, false, 1650);
  CHECK(accepted == 1 && !h.pending() && releases == 1);
  sample(0, false, 2150);
  CHECK(accepted == 0 && releases == 2);
}

// HallSim.h (machdep.piano_keyboard_hall_sim) with a model of pollHall: the accepted level, what PianoPolicy would be told (the
// published changes), the real samples ignored while simulated, the sensor read again when it ends, and the wake's clear.
// Also the polarity helper the wake's re-read now uses.
static void testHallSim()
{
  CHECK(hallOpenFromRaw(1, true) && !hallOpenFromRaw(0, true) && !hallOpenFromRaw(1, false) && hallOpenFromRaw(0, false));
  {
    HallSim h;
    CHECK(h.set(false, true, 0) == HallSimSet::off && h.refused == 1 && h.requested == -1);
    CHECK(h.set(true, false, 0) == HallSimSet::noSensor && h.refused == 2);
    CHECK(h.set(true, true, 2) == HallSimSet::invalid && h.set(true, true, -2) == HallSimSet::invalid && h.refused == 4);
    CHECK(h.set(true, true, 0) == HallSimSet::ok && h.requested == 0 && h.sets == 1);
  }
  struct Model {
    HallSim sim;
    int hall = 1, real = 1;            // accepted level, gpio80 through the polarity
    std::vector<int> published;        // acceptHall calls (each a property change PianoPolicy reads)
    void pass()
    {
      const HallSimStep st = sim.step(hall);
      if (st.accept >= 0) accept(st.accept);
      else if (st.readReal && real != hall) accept(real);
      if (st.skipReal) return;
      if (real != hall) accept(real);    // (the debounced sensor path, collapsed: two agreeing samples)
    }
    void accept(int level) { hall = level; published.push_back(level); }
    void wake()
    {
      sim.clearAtWake();
      if (real != hall) accept(real);
    }
  };
  {   // close, then open, by simulation with the cover physically open: two changes, as a real close/open
    Model m;
    m.pass();
    CHECK(m.published.empty());
    CHECK(m.sim.set(true, true, 0) == HallSimSet::ok);
    m.pass();
    CHECK(m.hall == 0 && m.published.size() == 1 && m.published[0] == 0);
    m.pass();   // the real sample (open) is ignored while simulated
    CHECK(m.hall == 0 && m.published.size() == 1);
    CHECK(m.sim.set(true, true, 1) == HallSimSet::ok);
    m.pass();
    CHECK(m.hall == 1 && m.published.size() == 2 && m.published[1] == 1);
    CHECK(m.sim.set(true, true, -1) == HallSimSet::ok);
    m.pass();   // the sensor again: open = the accepted level, nothing published
    CHECK(m.hall == 1 && m.published.size() == 2 && m.sim.applied == -1);
  }
  {   // a simulated close ended by -1: the real (open) level is accepted at once
    Model m;
    m.sim.set(true, true, 0);
    m.pass();
    m.sim.set(true, true, -1);
    m.pass();
    CHECK(m.hall == 1 && m.published.size() == 2 && m.published[1] == 1);
  }
  {   // a simulated close left set across a system sleep: the wake gives the cover back to the sensor (open), once
    Model m;
    m.sim.set(true, true, 0);
    m.pass();
    m.wake();
    CHECK(m.hall == 1 && m.published.size() == 2 && m.sim.requested == -1 && m.sim.applied == -1 && m.sim.wakeClears == 1);
    m.pass();
    CHECK(m.published.size() == 2);
    m.wake();   // nothing simulated: no clear counted
    CHECK(m.sim.wakeClears == 1);
  }
  {   // a simulated open while the accepted level is already open: nothing sent, the real samples held off until -1
    Model m;
    m.sim.set(true, true, 1);
    m.pass();
    CHECK(m.published.empty());
    m.real = 0;   // a physical close while simulated open: ignored
    m.pass();
    CHECK(m.published.empty() && m.hall == 1);
    m.sim.set(true, true, -1);
    m.pass();
    CHECK(m.hall == 0 && m.published.size() == 1 && m.published[0] == 0);
  }
}


static void testMt2Trackpad()
{
  using namespace pianokeyboard::mt2;

  struct DecodedContact {
    int16_t x13, y13;
    uint8_t finger, stage, major, minor, size, pressure, mtId, angle;
  };
  struct DecodedReport {
    uint8_t reportId, tracking, frameId, button;
    uint32_t ts21;
    std::vector<DecodedContact> contacts;
  };
  auto signExt13 = [](uint32_t v) -> int16_t { return int16_t(int32_t(v << 19) >> 19); };
  auto decodeMt2 = [&](const uint8_t *rep, uint32_t len) -> DecodedReport {
    DecodedReport d{};
    CHECK(len >= kHeaderBytes + kFrameHeaderBytes);
    CHECK((len - kHeaderBytes - kFrameHeaderBytes) % kContactBytes == 0);
    d.reportId = rep[0];
    d.tracking = rep[7];
    d.frameId = rep[8];
    d.button = rep[9] & 1u;
    d.ts21 = (uint32_t(rep[9]) >> 3) | (uint32_t(rep[10]) << 5) | (uint32_t(rep[11]) << 13);
    const unsigned n = (len - kHeaderBytes - kFrameHeaderBytes) / kContactBytes;
    for (unsigned idx = 0; idx < n; ++idx) {
      const uint8_t *cp = rep + kHeaderBytes + kFrameHeaderBytes + idx * kContactBytes;
      const uint32_t w = le32(cp);
      DecodedContact dc{};
      dc.x13 = signExt13(w & 0x1fffu);
      dc.y13 = signExt13((w >> 13) & 0x1fffu);
      dc.finger = uint8_t((w >> 26) & 7u);
      dc.stage = uint8_t((w >> 29) & 7u);
      dc.major = cp[4];
      dc.minor = cp[5];
      dc.size = cp[6];
      dc.pressure = cp[7];
      dc.mtId = cp[8] & 0x0fu;
      dc.angle = uint8_t(cp[8] >> 5);
      d.contacts.push_back(dc);
    }
    return d;
  };

  // 1. 84-byte MIT descriptor parses cleanly.
  {
    std::map<int, unsigned> in, out;
    int depth = 0;
    parse(kDescriptor, sizeof kDescriptor, in, out, &depth);
    CHECK(sizeof kDescriptor == 84u);
    CHECK(depth == 0 && in[kReportId] == 56u && in[kVendorReportId] == 2040u);
    CHECK(kDescriptor[10] == 0x85u && kDescriptor[11] == kReportId);
    CHECK(kDescriptor[64] == 0x85u && kDescriptor[65] == kVendorReportId);
  }

  // 2. All 11 features + 0xD9 94x42 mm + 74-byte 0xDB + set/get toggles + actuator/force writes.
  {
    Mt2Features feat;
    uint8_t buf[kMaxFeatureBytes] = {};
    uint32_t n = 0;
    CHECK(feat.get(0x00u, buf, sizeof buf, n) == Mt2Features::GetStatus::ok && n == 2u && buf[1] == 1u);
    CHECK(feat.get(0x02u, buf, sizeof buf, n) == Mt2Features::GetStatus::ok && n == 2u && buf[1] == 1u);
    CHECK(feat.get(0xc8u, buf, sizeof buf, n) == Mt2Features::GetStatus::ok && n == 2u && buf[1] == 8u);
    CHECK(feat.get(0xd1u, buf, sizeof buf, n) == Mt2Features::GetStatus::ok && n == 2u && buf[1] == kFamilyId);
    CHECK(feat.get(0xd3u, buf, sizeof buf, n) == Mt2Features::GetStatus::ok && n == 13u && buf[1] == 1u && buf[2] == kRows && buf[3] == kColumns);
    CHECK(feat.get(0xd0u, buf, sizeof buf, n) == Mt2Features::GetStatus::ok && n == 16u && buf[0] == 0xd0u);
    CHECK(feat.get(0xa1u, buf, sizeof buf, n) == Mt2Features::GetStatus::ok && n == 7u && buf[0] == 0xa1u);
    CHECK(feat.get(0x7fu, buf, sizeof buf, n) == Mt2Features::GetStatus::ok && n == 5u && buf[1] == 0u && buf[4] == 0u);
    CHECK(feat.get(0xd9u, buf, sizeof buf, n) == Mt2Features::GetStatus::ok && n == 17u);
    CHECK(le32(buf + 1) == 9400u && le32(buf + 5) == 4200u);
    CHECK(int16_t(le16(buf + 9)) == -4700 && int16_t(le16(buf + 11)) == 2900);
    CHECK(int16_t(le16(buf + 13)) == 4700 && int16_t(le16(buf + 15)) == 7100);
    CHECK(feat.get(0xdbu, buf, 74u, n) == Mt2Features::GetStatus::ok && n == 74u && buf[0] == 0xdbu && buf[1] == 0x01u);
    CHECK(feat.get(0xdbu, buf, 73u, n) == Mt2Features::GetStatus::shortBuffer);
    CHECK(feat.get(0xd9u, buf, 4u, n) == Mt2Features::GetStatus::shortBuffer);
    CHECK(feat.get(0xfeu, buf, sizeof buf, n) == Mt2Features::GetStatus::unknown);

    bool changed = false;
    const uint8_t selD9[2] = {0x01u, 0xd9u};
    CHECK(feat.set(0x01u, selD9, sizeof selD9, changed) && !changed);
    CHECK(feat.get(0x01u, buf, sizeof buf, n) == Mt2Features::GetStatus::ok && n == 5u && buf[1] == 0xd9u && le16(buf + 3) == 16u);
    const uint8_t selDb1[1] = {0xdbu};
    CHECK(feat.set(0x01u, selDb1, sizeof selDb1, changed) && !changed && feat.query == 0xdbu);
    CHECK(feat.get(0x01u, buf, sizeof buf, n) == Mt2Features::GetStatus::ok && n == 5u && le16(buf + 3) == 73u);

    const uint8_t off2[2] = {0x02u, 0x00u};
    CHECK(feat.set(0x02u, off2, sizeof off2, changed) && changed && !feat.enabled);
    CHECK(feat.get(0x02u, buf, sizeof buf, n) == Mt2Features::GetStatus::ok && buf[1] == 0u);
    const uint8_t on1[1] = {0x01u};
    CHECK(feat.set(0x00u, on1, sizeof on1, changed) && changed && feat.enabled);
    const uint8_t on2[2] = {0x00u, 0x02u};
    CHECK(feat.set(0x00u, on2, sizeof on2, changed) && !changed && feat.enabled);
    const uint8_t off1[1] = {0x00u};
    CHECK(feat.set(0x02u, off1, sizeof off1, changed) && changed && !feat.enabled);
    CHECK(feat.set(0x00u, on1, sizeof on1, changed) && changed && feat.enabled);
    const uint8_t hapticWrite[4] = {0xf1u, 0x01u, 0x02u, 0x03u};
    CHECK(feat.set(0xf1u, hapticWrite, sizeof hapticWrite, changed) && !changed && feat.enabled);
  }

  // 3. Exact 94 x 42 mm isotropy (10 mm along X and Y both yield 500 LSB at 0.02 mm/LSB).
  {
    CHECK(Mt2Encoder::toX13(0) == -2350 && Mt2Encoder::toX13(int32_t(kTouchXMax)) == 2350);
    CHECK(Mt2Encoder::toY13(0) == 1050 && Mt2Encoder::toY13(int32_t(kTouchYMax)) == -1050);
    const int32_t dx = Mt2Encoder::toX13(340) - Mt2Encoder::toX13(0);
    const int32_t dy = Mt2Encoder::toY13(0) - Mt2Encoder::toY13(508);
    CHECK(dx >= 499 && dx <= 501 && dy >= 499 && dy <= 501);
  }

  // 4. TpAssembler: 1..3 packets, 4..5 finger continuations, tail timeout & dropped tail recovery.
  {
    TpAssembler asmbl;
    uint8_t pkt1[kTouchpadBytes], pkt2[kTouchpadBytes];
    TpFrame f{};
    constexpr uint8_t kT = 1u | 2u | 4u;

    report(pkt1, 1u, {{kT, 10u, 100u, 200u}, {kT, 11u, 500u, 600u}, {kT, 12u, 900u, 1000u}}, 5u);
    CHECK(!asmbl.feed(pkt1, 10000ull, f) && asmbl.expectingTail());
    report(pkt2, 0u, {{kT, 13u, 1500u, 1200u}, {kT, 14u, 2500u, 1800u}}, 0u);
    CHECK(asmbl.feed(pkt2, 12000ull, f) && !asmbl.expectingTail());
    CHECK(f.count == 5u && f.buttons == 1u && asmbl.assembledMulti() == 1u);
    for (unsigned idx = 0; idx < 5u; ++idx) CHECK(f.c[idx].id == 10u + idx && f.c[idx].tip);

    report(pkt1, 0u, {{kT, 1u, 100u, 100u}, {kT, 2u, 200u, 200u}, {kT, 3u, 300u, 300u}}, 4u);
    CHECK(!asmbl.feed(pkt1, 20000ull, f));
    report(pkt2, 0u, {{kT, 8u, 400u, 400u}, {kT, 9u, 800u, 800u}}, 2u);
    CHECK(asmbl.feed(pkt2, 22000ull, f) && !asmbl.expectingTail());
    CHECK(asmbl.droppedTails() == 1u && f.count == 2u && f.c[0].id == 8u && f.c[1].id == 9u);

    report(pkt1, 0u, {{kT, 1u, 100u, 100u}, {kT, 2u, 200u, 200u}, {kT, 3u, 300u, 300u}}, 4u);
    CHECK(!asmbl.feed(pkt1, 30000ull, f));
    report(pkt2, 0u, {{0u, 0u, 0u, 0u}}, 0u);
    CHECK(asmbl.feed(pkt2, 50000ull, f) && !asmbl.expectingTail());
    CHECK(asmbl.expiredTails() == 1u && f.count == 0u);
  }

  // 5. TpPacer: zero drops, backward-anchored tpCount>=2 spacing, clamping, tight burst monotonicity.
  {
    TpPacer pacer;
    pacer.configure(kDefaultIntervalUs);
    uint64_t ts[8] = {};
    pacer.pace(1u, 100000ull, ts);
    CHECK(ts[0] == 100000ull);

    pacer.pace(2u, 118000ull, ts);
    CHECK(ts[0] == 118000ull - kDefaultIntervalUs && ts[1] == 118000ull);

    pacer.pace(2u, 618000ull, ts);
    CHECK(ts[0] == 618000ull - kDefaultIntervalUs && ts[1] == 618000ull);

    pacer.pace(2u, 619500ull, ts);
    CHECK(ts[0] >= 619000ull && ts[1] >= ts[0] + 1000ull);

    pacer.advanceTo(630000ull);
    pacer.pace(1u, 630200ull, ts);
    CHECK(ts[0] == 631000ull);
  }

  // 6. Mt2Encoder: MAKE->TOUCH->BREAK->OUT->EMPTY, tickWaitMs, RR IDs, 20mm jump, sticky palm, OOR guard, resetRelease, ts21 wrap.
  {
    Mt2Encoder enc;
    uint8_t rep[kMaxReportBytes] = {};
    TpFrame f{};
    f.count = 1u;
    f.c[0] = {5u, true, true, true, 1600, 1068};

    uint32_t len = enc.encodeFrame(f, 1000000ull, rep);
    DecodedReport d = decodeMt2(rep, len);
    CHECK(d.reportId == kReportId && d.frameId == kFrameId && d.tracking == 0x03u);
    CHECK(d.contacts.size() == 1u && d.contacts[0].stage == kStageMake && d.contacts[0].mtId == 1u);
    CHECK(!enc.needsTick() && enc.tickWaitMs(1001000ull) == 0u);

    f.c[0].x = 1620;
    len = enc.encodeFrame(f, 1009000ull, rep);
    d = decodeMt2(rep, len);
    CHECK(d.contacts.size() == 1u && d.contacts[0].stage == kStageTouch && d.contacts[0].mtId == 1u);

    // >20 mm jump in one frame (~23.5 mm for 800 X counts) breaks ID 1 and makes ID 2.
    f.c[0].x = 2420;
    len = enc.encodeFrame(f, 1018000ull, rep);
    d = decodeMt2(rep, len);
    CHECK(enc.stats().jumps == 1u && d.contacts.size() == 2u);
    CHECK(d.contacts[0].stage == kStageBreak && d.contacts[0].mtId == 1u);
    CHECK(d.contacts[1].stage == kStageMake && d.contacts[1].mtId == 2u);
    CHECK(enc.needsTick() && enc.tickWaitMs(1019000ull) == 7u);

    // Next tick sends OUT for ID 1 and maintains TOUCH for ID 2.
    len = enc.tick(1026000ull, rep);
    d = decodeMt2(rep, len);
    CHECK(d.contacts.size() == 2u && d.contacts[0].stage == kStageOut && d.contacts[1].stage == kStageTouch);
    CHECK(!enc.needsTick());

    // OOR tip=true must be dropped without moving/creating a track; OOR tip=false cleanly breaks live track at last valid coords.
    f.c[0] = {9u, true, true, true, int32_t(kTouchXMax) + 10, 500};
    len = enc.encodeFrame(f, 1035000ull, rep);
    d = decodeMt2(rep, len);
    CHECK(enc.stats().oorDropped == 1u && d.contacts.size() == 1u && d.contacts[0].mtId == 2u && d.contacts[0].stage == kStageBreak);
    len = enc.tick(1043000ull, rep);
    d = decodeMt2(rep, len);
    CHECK(d.contacts.size() == 1u && d.contacts[0].stage == kStageOut && enc.needsTick());
    len = enc.tick(1051000ull, rep);
    d = decodeMt2(rep, len);
    CHECK(d.contacts.empty() && d.tracking == 0x02u && !enc.needsTick() && enc.tickWaitMs(1052000ull) == 0u && !enc.busy());

    // OOR tip=false cleanly lifts an active finger at its prior position.
    f.c[0] = {7u, true, true, true, 1600, 1068};
    enc.encodeFrame(f, 1060000ull, rep);
    f.c[0] = {7u, false, true, true, 5000, 500};
    len = enc.encodeFrame(f, 1069000ull, rep);
    d = decodeMt2(rep, len);
    CHECK(d.contacts.size() == 1u && d.contacts[0].stage == kStageBreak && d.contacts[0].x13 == Mt2Encoder::toX13(1600));
    enc.tick(1077000ull, rep);
    enc.tick(1085000ull, rep);

    // Round-robin IDs 1..15 (already used 1, 2, 3 above; next 15 touches cycle 4..15 then 1..3).
    for (uint8_t step = 0; step < 15u; ++step) {
      f.count = 1u;
      f.c[0] = {uint8_t(20u + step), true, true, true, 1000, 1000};
      len = enc.encodeFrame(f, 1100000ull + uint64_t(step) * 30000ull, rep);
      d = decodeMt2(rep, len);
      const uint8_t wantId = uint8_t((3u + step) % kLiveIds + 1u);
      CHECK(d.contacts.size() == 1u && d.contacts[0].mtId == wantId);
      f.count = 0u;
      enc.encodeFrame(f, 1109000ull + uint64_t(step) * 30000ull, rep);
      enc.tick(1117000ull + uint64_t(step) * 30000ull, rep);
      enc.tick(1125000ull + uint64_t(step) * 30000ull, rep);
    }

    // Sticky palm + button + resetRelease + backward clock bump & ts21 wrap.
    f.count = 1u;
    f.buttons = 1u;
    f.c[0] = {40u, true, true, false, 1600, 1068};
    len = enc.encodeFrame(f, 2000000ull, rep);
    d = decodeMt2(rep, len);
    CHECK(d.button == 1u && d.contacts[0].finger == kFingerPalm);
    f.c[0].confident = true;
    len = enc.encodeFrame(f, 1995000ull, rep);  // bogus backward host time -> bumped
    d = decodeMt2(rep, len);
    CHECK(d.contacts[0].finger == kFingerPalm && enc.stats().timestampBumps >= 1u);

    len = enc.resetRelease(2005000ull, rep);
    d = decodeMt2(rep, len);
    CHECK(d.button == 0u && d.contacts.size() == 1u && d.contacts[0].stage == kStageBreak);
    len = enc.tick(2013000ull, rep);
    d = decodeMt2(rep, len);
    CHECK(d.contacts.size() == 1u && d.contacts[0].stage == kStageOut);
    len = enc.tick(2021000ull, rep);
    d = decodeMt2(rep, len);
    CHECK(d.contacts.empty() && !enc.busy());
  }

  // Legacy fallback Pointer remains intact when mt2=0.
  {
    Pointer legacyPtr(legacy());
    uint8_t legacyOut[2][kPointerBytes];
    uint8_t tp1[kTouchpadBytes];
    touchpad(tp1, 0, {{1 | 2 | 4, 1, 1000, 1000}});
    CHECK(legacyPtr.touch(tp1, 0, legacyOut) == 0);
  }

  // AdaptiveHalfBit recovery after 500 healthy frames + Mt2Encoder 6 ms minimum report step on 2 ms burst.
  {
    AdaptiveHalfBit hb;
    hb.configure(1u, 2u);
    CHECK(hb.currentUs() == 1u && !hb.onHealthy());
    CHECK(hb.onRetry() && hb.currentUs() == 2u && hb.healthyStreak() == 0u);
    for (unsigned i = 0; i + 1u < AdaptiveHalfBit::kRecoverFrames; ++i) CHECK(!hb.onHealthy());
    CHECK(hb.onHealthy() && hb.currentUs() == 1u && hb.healthyStreak() == 0u);

    Mt2Encoder enc;
    uint8_t rep[kMaxReportBytes] = {};
    TpFrame f{};
    f.count = 1u;
    f.c[0] = {1u, true, true, true, 1600, 1068};
    uint32_t len0 = enc.encodeFrame(f, 3000000ull, rep);
    DecodedReport d0 = decodeMt2(rep, len0);
    f.c[0].x = 1620;
    uint32_t len1 = enc.encodeFrame(f, 3002000ull, rep);
    DecodedReport d1 = decodeMt2(rep, len1);
    CHECK((d1.ts21 - d0.ts21) >= 6u);
    // Subsequent normal frame at +14 ms (t=3016000 us) recovers exact 16 ms wall-clock delta from d0:
    f.c[0].x = 1640;
    DecodedReport d2 = decodeMt2(rep, enc.encodeFrame(f, 3016000ull, rep));
    CHECK((d2.ts21 - d0.ts21) == 16u);
    // Sustained 250 Hz burst (200 frames * 4 ms = 800 ms real elapsed time) stays strictly bounded (<= 820 ms, never 1200 ms):
    Mt2Encoder floodEnc;
    const uint32_t floodTs0 = decodeMt2(rep, floodEnc.encodeFrame(f, 4000000ull, rep)).ts21;
    uint32_t floodPrev = floodTs0;
    for (unsigned step = 1; step <= 200u; ++step) {
      f.c[0].x = int32_t(1000 + (step % 400u));
      const uint32_t ts = decodeMt2(rep, floodEnc.encodeFrame(f, 4000000ull + uint64_t(step) * 4000ull, rep)).ts21;
      CHECK(((ts - floodPrev) & 0x1fffffu) >= 1u);
      floodPrev = ts;
    }
    const uint32_t floodSpanMs = (floodPrev - floodTs0) & 0x1fffffu;
    CHECK(floodSpanMs >= 800u && floodSpanMs <= 820u);
  }

  // 7. Cursor snap-back regressions on forward swipe (WN8030 94x42 mm pad):
  // (a) Mid-stroke confidence drop (0x07 -> 0x03 as finger flattens pushing forward) MUST keep kFingerIndex
  //     (never reclassify to kFingerPalm, which triggers MultitouchHID palm-rejection cursor rollback);
  // (b) In-range tip=false lift packet carrying stale/collapsed start coordinates MUST freeze kStageBreak at
  //     the last valid tip=true forward coordinate;
  // (c) Resting thumb in bottom fifth (y >= kRestY) while index slides forward (y = 1600 -> 950, 12.8 mm < 20 mm)
  //     and lifts with WN8030 shifting the resting thumb into id=0 MUST NOT hijack the index track or snap back;
  // (d) Two active fingers above kRestY (11.8 mm apart < 20 mm) where one lifts and WN8030 compacts the remaining
  //     finger into id=0 MUST detach the lifted mtId instead of snapping backward;
  // (e) Fast horizontal swipe across a 20 ms poll/keepalive gap (29.4 mm in 20 ms) MUST NOT trigger a false jump.
  {
    Mt2Encoder enc;
    enc.configure(false, false, kScaleDefaultPct, true);
    const int32_t wq = enc.geometry().wq, hq = enc.geometry().hq;
    uint8_t rep[kMaxReportBytes] = {};
    TpFrame f{};

    // (a) + (b): Forward swipe y = 1650 -> 550 with confidence dropping to false near top edge, then stale tip=0 at y=1650.
    f.count = 1u;
    f.c[0] = {0u, true, true, true, 1600, 1650};
    DecodedReport d = decodeMt2(rep, enc.encodeFrame(f, 4000000ull, rep));
    CHECK(d.contacts.size() == 1u && d.contacts[0].stage == kStageMake && d.contacts[0].finger == kFingerIndex);
    const uint8_t swipeId = d.contacts[0].mtId;

    f.c[0] = {0u, true, true, true, 1600, 1100};
    d = decodeMt2(rep, enc.encodeFrame(f, 4008000ull, rep));
    CHECK(d.contacts.size() == 1u && d.contacts[0].mtId == swipeId && d.contacts[0].finger == kFingerIndex);

    // Finger flattens pushing forward: WN8030 clears confident (flags=0x03). Must stay kFingerIndex (NOT kFingerPalm)!
    f.c[0] = {0u, true, true, false, 1600, 550};
    d = decodeMt2(rep, enc.encodeFrame(f, 4016000ull, rep));
    CHECK(d.contacts.size() == 1u && d.contacts[0].mtId == swipeId &&
          d.contacts[0].stage == kStageTouch && d.contacts[0].finger == kFingerIndex &&
          d.contacts[0].y13 == Mt2Encoder::toY13(550, hq));
    CHECK(enc.stats().palms == 0u);

    // WN8030 lift packet (flags=0x04: tip=false) carrying stale/collapsed y=1650: BREAK must stay at y=550!
    f.c[0] = {0u, false, false, true, 1600, 1650};
    d = decodeMt2(rep, enc.encodeFrame(f, 4024000ull, rep));
    CHECK(d.contacts.size() == 1u && d.contacts[0].mtId == swipeId &&
          d.contacts[0].stage == kStageBreak && d.contacts[0].y13 == Mt2Encoder::toY13(550, hq));
    enc.tick(4032000ull, rep);
    enc.tick(4040000ull, rep);
    CHECK(!enc.busy());

    // (c): Resting thumb at y=1900 + index forward swipe y=1600 -> 950 (delta to 1900 is 18.7 mm < 20 mm),
    //      then index lifts and WN8030 shifts stationary resting thumb into id=0!
    f.count = 2u;
    f.c[0] = {0u, true, true, true, 1500, 1600};  // index finger above kRestY (1708)
    f.c[1] = {1u, true, true, true, 1650, 1900};  // resting thumb in bottom fifth
    d = decodeMt2(rep, enc.encodeFrame(f, 5000000ull, rep));
    CHECK(d.contacts.size() == 1u && d.contacts[0].y13 == Mt2Encoder::toY13(1600, hq));
    const uint8_t idxMtId = d.contacts[0].mtId;

    f.c[0].y = 950;
    d = decodeMt2(rep, enc.encodeFrame(f, 5008000ull, rep));
    CHECK(d.contacts.size() == 1u && d.contacts[0].mtId == idxMtId && d.contacts[0].y13 == Mt2Encoder::toY13(950, hq));

    // Index lifts; WN8030 reports cnt=1 with resting thumb shifted into id=0 at (1650, 1900)!
    f.count = 1u;
    f.c[0] = {0u, true, true, true, 1650, 1900};
    d = decodeMt2(rep, enc.encodeFrame(f, 5016000ull, rep));
    CHECK(d.contacts.size() == 1u && d.contacts[0].mtId == idxMtId &&
          d.contacts[0].stage == kStageBreak && d.contacts[0].y13 == Mt2Encoder::toY13(950, hq));
    CHECK(enc.stats().restingSuppressed >= 3u);
    enc.tick(5024000ull, rep);
    enc.tick(5032000ull, rep);

    // Clear resting state with empty frame, then verify (d): 2 active fingers above kRestY (y=600 and y=1200, 11.8 mm apart),
    // upper finger lifts and WN8030 compacts lower finger into id=0 -> detaches old mtId instead of snapping backward.
    f.count = 0u;
    enc.encodeFrame(f, 5050000ull, rep);
    f.count = 2u;
    f.c[0] = {0u, true, true, true, 1500, 600};
    f.c[1] = {1u, true, true, true, 1500, 1200};
    d = decodeMt2(rep, enc.encodeFrame(f, 5060000ull, rep));
    CHECK(d.contacts.size() == 2u);
    const uint8_t upperMtId = d.contacts[0].mtId;

    f.count = 1u;
    f.c[0] = {0u, true, true, true, 1500, 1200};  // slot compaction onto id=0 (11.8 mm < 20 mm, > 8 mm slot-swap guard)
    d = decodeMt2(rep, enc.encodeFrame(f, 5068000ull, rep));
    bool upperBrokeAt600 = false, newMadeAt1200 = false;
    for (const auto &c : d.contacts) {
      if (c.mtId == upperMtId)
        upperBrokeAt600 = (c.stage == kStageBreak && c.y13 == Mt2Encoder::toY13(600, hq));
      if (c.stage == kStageMake)
        newMadeAt1200 = (c.mtId != upperMtId && c.y13 == Mt2Encoder::toY13(1200, hq));
    }
    CHECK(upperBrokeAt600 && newMadeAt1200);
    f.count = 0u;
    enc.encodeFrame(f, 5076000ull, rep);
    enc.tick(5084000ull, rep);
    enc.tick(5092000ull, rep);

    // (e): Fast horizontal flick across a 20 ms poll/keepalive gap (1000 X counts = 29.4 mm in 20 ms) keeps same mtId with 0 jumps.
    const uint32_t jumpsBefore = enc.stats().jumps;
    f.count = 1u;
    f.c[0] = {2u, true, true, true, 800, 1000};
    d = decodeMt2(rep, enc.encodeFrame(f, 6000000ull, rep));
    const uint8_t flickId = d.contacts[0].mtId;
    f.c[0].x = 1800;  // +1000 counts = 29.38 mm across 20 ms gap (maxJump = 36.67 mm)
    d = decodeMt2(rep, enc.encodeFrame(f, 6020000ull, rep));
    CHECK(d.contacts.size() == 1u && d.contacts[0].mtId == flickId &&
          d.contacts[0].stage == kStageTouch && d.contacts[0].x13 == Mt2Encoder::toX13(1800, wq));
    CHECK(enc.stats().jumps == jumpsBefore);
  }
}

int main(int argc, char **argv)
{
  bool noFirmware = false;
  const char *firmware = nullptr;
  for (int i = 1; i < argc; ++i) {
    if (!std::strcmp(argv[i], "--no-firmware")) noFirmware = true;
    else firmware = argv[i];
  }
  testCommands();
  testImage(firmware ? firmware : "", noFirmware || !firmware);
  testFrames();
  testCaptured();
  testAttach();
  testAuth();
  testKeys();
  testPointer();
  testSwipes();
  testI2c();
  testCmdDb();
  testDescriptors();
  testTouchpadDescriptor();
  testScrolling();
  testPalmDuringTouchpadGesture();
  testGestures();
  testTapsAndTyping();
  testRestingThumb();
  testBacklight();
  testPollPlan();
  testIrqWait();
  testBrightnessKeys();
  testCoverPower();
  testCoverInputRelease();
  testHallDebounce();
  testHallSim();
  testMt2Trackpad();
  {
    // Round-1/Round-2 MT2 & Clickpad adversarial regressions:
    using namespace pianokeyboard::mt2;
    using namespace pianokeyboard::clickpad;
    auto signExt13 = [](uint32_t v) -> int16_t { return int16_t(int32_t(v << 19) >> 19); };
    auto countStage = [&](const uint8_t *rep, uint32_t len, uint8_t stageWanted, uint8_t *outMtId = nullptr) -> unsigned {
      unsigned hits = 0;
      const unsigned n = (len - kHeaderBytes - kFrameHeaderBytes) / kContactBytes;
      for (unsigned idx = 0; idx < n; ++idx) {
        const uint8_t *cp = rep + kHeaderBytes + kFrameHeaderBytes + idx * kContactBytes;
        const uint32_t w = le32(cp);
        const uint8_t stg = uint8_t((w >> 29) & 7u);
        if (stg == stageWanted) {
          ++hits;
          if (outMtId) *outMtId = cp[8] & 0x0fu;
        }
        (void)signExt13;
      }
      return hits;
    };

    // (1) Cumulative maxTravelUm: slow bottom-fifth drag (10 steps of 25 Y counts ~0.49 mm/step = 4.9 mm > 4.0 mm)
    //     MUST survive a subsequent upper-area touch without being killed as a resting thumb.
    {
      Mt2Encoder enc;
      enc.configure(false, false, kScaleDefaultPct, true);
      uint8_t rep[kMaxReportBytes] = {};
      TpFrame f{};
      f.count = 1u;
      f.c[0] = {0u, true, true, true, 1600, 2020};
      uint8_t dragMtId = 0;
      uint32_t len = enc.encodeFrame(f, 7000000ull, rep);
      CHECK(countStage(rep, len, kStageMake, &dragMtId) == 1u && dragMtId != 0u);
      for (unsigned step = 1; step <= 10; ++step) {
        f.c[0].y = int32_t(2020 - 25 * step); // reaches y=1770 (>= kRestY=1708), cumulative travel ~4.93 mm > 4.0 mm
        len = enc.encodeFrame(f, 7000000ull + uint64_t(step) * 8000ull, rep);
        CHECK(countStage(rep, len, kStageTouch) == 1u);
      }
      // Upper contact brushes at y=800 while slow bottom drag continues: dragMtId MUST stay TOUCH (never BREAK)!
      f.count = 2u;
      f.c[0] = {0u, true, true, true, 1600, 1750};
      f.c[1] = {1u, true, true, true, 1200, 800};
      len = enc.encodeFrame(f, 7096000ull, rep);
      CHECK(countStage(rep, len, kStageBreak) == 0u && countStage(rep, len, kStageTouch) == 1u &&
            countStage(rep, len, kStageMake) == 1u);
    }

    // (2) Velocity-aware isSlotHijack: fast 2-finger vertical scroll (>12 mm/frame = 620 Y counts/frame)
    //     where finger 1 lifts MUST keep finger 0's mtId continuous with 0 jumps!
    {
      Mt2Encoder enc;
      enc.configure(false, false, kScaleDefaultPct, true);
      uint8_t rep[kMaxReportBytes] = {};
      TpFrame f{};
      f.count = 2u;
      f.c[0] = {0u, true, true, true, 1200, 1650};
      f.c[1] = {1u, true, true, true, 1700, 1650};
      uint32_t len0 = enc.encodeFrame(f, 8000000ull, rep);
      CHECK(countStage(rep, len0, kStageMake) == 2u);
      const uint8_t fastMtId0 = rep[kHeaderBytes + kFrameHeaderBytes + 8u] & 0x0fu;
      const uint8_t fastMtId1 = rep[kHeaderBytes + kFrameHeaderBytes + kContactBytes + 8u] & 0x0fu;
      // Frame 1: both fingers move up fast by -620 Y counts (~12.2 mm in 8 ms) -> establishes vy = -620
      f.c[0].y = 1030;
      f.c[1].y = 1030;
      enc.encodeFrame(f, 8008000ull, rep);
      CHECK(enc.stats().jumps == 0u);
      // Frame 2: finger 1 lifts while finger 0 continues at velocity vy = -620 -> y = 410 (~12.2 mm > 8 mm)
      f.count = 1u;
      f.c[0] = {0u, true, true, true, 1200, 410};
      uint32_t len = enc.encodeFrame(f, 8016000ull, rep);
      uint8_t touchId = 0, breakId = 0;
      CHECK(enc.stats().jumps == 0u && countStage(rep, len, kStageMake) == 0u &&
            countStage(rep, len, kStageTouch, &touchId) == 1u && touchId == fastMtId0 &&
            countStage(rep, len, kStageBreak, &breakId) == 1u && breakId == fastMtId1);
    }

    // (3) Clickpad + Mt2Encoder synchronization:
    //     (a) 2-finger right-click when one finger flattened (0x07 -> 0x03) mid-stroke;
    //     (b) invertY=true bottom-fifth resting-thumb left-click;
    //     (c) post-liftoff latched resting thumb alone pressing clickpad -> 0 confident fingers (left-click, not right);
    //     (d) duplicate raw ID & OOR contact immunity in both stateful and stateless countConfidentFingers.
    {
      Mt2Encoder enc;
      enc.configure(false, false, kScaleDefaultPct, true);
      Clickpad cp;
      uint8_t rep[kMaxReportBytes] = {};
      TpFrame f{};
      // Two fingers land confident (flags 0x07) within 45 mm (~17.6 mm apart)
      f.count = 2u;
      f.c[0] = {0u, true, true, true, 1300, 900};
      f.c[1] = {1u, true, true, true, 1900, 920};
      enc.encodeFrame(f, 9000000ull, rep);
      // Finger 0 flattens (confident=false) right as mechanical button presses:
      f.buttons = 1u;
      f.c[0].confident = false;
      CHECK(countConfidentFingers(f, enc) == 2u);
      uint32_t dispatched = 0;
      CHECK(cp.frame(f.buttons, countConfidentFingers(f, enc), true, [&](uint32_t m) { dispatched = m; }) == 0u);
      CHECK(dispatched == 2u && cp.stats().rightClicks == 1u);
      f.buttons = 0u;
      cp.frame(0u, 0u, true, [&](uint32_t m) { dispatched = m; });
      CHECK(dispatched == 0u);

      // invertY=true: raw y=150 transforms to cy = 2136 - 150 = 1986 (>= kRestY), raw y=1200 -> cy = 936 (< kRestY)
      Mt2Encoder invEnc;
      invEnc.configure(false, true, kScaleDefaultPct, true);
      TpFrame invF{};
      invF.count = 2u;
      invF.c[0] = {0u, true, true, true, 1500, 150};   // transformed bottom-fifth resting thumb
      invF.c[1] = {1u, true, true, true, 1600, 1200};  // transformed upper index finger
      CHECK(countConfidentFingers(invF, invEnc) == 1u);
      CHECK(countConfidentFingers(invF, true, false, true) == 1u);
      invEnc.encodeFrame(invF, 9100000ull, rep);
      // Upper finger lifts; latched resting thumb alone remains at raw y=150 -> countClickFingers == 0 (left click on press)
      invF.count = 1u;
      invF.c[0] = {0u, true, true, true, 1500, 150};
      CHECK(countConfidentFingers(invF, invEnc) == 0u);

      // Duplicate raw ID in TpFrame + OOR contact must NOT inflate finger count to 2:
      TpFrame dupF{};
      dupF.count = 3u;
      dupF.c[0] = {3u, true, true, true, 1500, 900};
      dupF.c[1] = {3u, true, true, true, 1800, 900};  // duplicate ID 3
      dupF.c[2] = {4u, true, true, true, 5000, 900};  // OOR X > kTouchXMax
      CHECK(countConfidentFingers(dupF, enc) == 1u);
      CHECK(countConfidentFingers(dupF, true, false, false) == 1u);
    }

    // (4) Multi-slot RestSlot independence (both slot orders) & slow thumb creep anchor refresh:
    {
      for (int order = 0; order < 2; ++order) {
        Mt2Encoder enc;
        enc.configure(false, false, kScaleDefaultPct, true);
        uint8_t rep[kMaxReportBytes] = {};
        TpFrame f{};
        // Thumb rests at (800, 1900) while upper finger moves at (1500, 900), creeping thumb slowly by 120 X counts (~3.5 mm)
        f.count = 2u;
        f.c[0] = {0u, true, true, true, 1500, 900};
        f.c[1] = {1u, true, true, true, 800, 1900};
        enc.encodeFrame(f, 10000000ull, rep);
        f.c[0].x = 1580;
        f.c[1].x = 920; // +3.53 mm slow creep while aboveRest==true refreshes anchorX to 920
        enc.encodeFrame(f, 10008000ull, rep);

        // Upper finger lifts (thumb rolls +20 X counts = 0.59 mm from 920 -> 940, total 4.12 mm from 800, <= 4.0 mm from refreshed anchor!)
        // AND a new deliberate finger touches bottom zone at (2200, 1920) in either slot order:
        f.count = 2u;
        const TpContact thumbC{1u, true, true, true, 940, 1900};
        const TpContact newBotC{2u, true, true, true, 2200, 1920};
        f.c[0] = (order == 0) ? thumbC : newBotC;
        f.c[1] = (order == 0) ? newBotC : thumbC;
        CHECK(countConfidentFingers(f, enc) == 1u); // thumb stays suppressed, only newBotC counts!
        uint32_t len = enc.encodeFrame(f, 10016000ull, rep);
        // Upper finger (id 0) breaks, newBotC (id 2) makes, and thumb (id 1) stays suppressed!
        CHECK(countStage(rep, len, kStageMake) == 1u && countStage(rep, len, kStageBreak) == 1u);
      }
    }

    // (5) Active finger dragging smoothly into bottom fifth near a lifting resting thumb keeps its mtId:
    //      AND unified 256-bit duplicate-ID filter drops trailing !tip/OOR duplicate without breaking live track:
    {
      Mt2Encoder enc;
      enc.configure(false, false, kScaleDefaultPct, true);
      uint8_t rep[kMaxReportBytes] = {};
      TpFrame f{};
      f.count = 2u;
      f.c[0] = {0u, true, true, true, 1650, 1680}; // active index just above kRestY (1708)
      f.c[1] = {1u, true, true, true, 1650, 1900}; // resting thumb
      uint8_t activeMtId = 0;
      uint32_t len = enc.encodeFrame(f, 11000000ull, rep);
      CHECK(countStage(rep, len, kStageMake, &activeMtId) == 1u);

      // Next frame: thumb (id=1) lifts while active index (id=0) drags smoothly down to y=1840 (within 4 mm of 1900),
      // AND a trailing duplicate slot with id=0 and tip=false appears in slot 1!
      f.count = 2u;
      f.c[0] = {0u, true, true, true, 1650, 1840};
      f.c[1] = {0u, false, false, false, 9999, 9999}; // duplicate raw.id=0 (OOR + tip=false)
      len = enc.encodeFrame(f, 11008000ull, rep);
      uint8_t touchMtId = 0;
      CHECK(countStage(rep, len, kStageTouch, &touchMtId) == 1u && touchMtId == activeMtId);
      CHECK(countStage(rep, len, kStageBreak) == 0u && enc.stats().duplicateIds == 1u);
    }
  }
  if (failures) {
    std::printf("keyboard_host: %d failure(s)\n", failures);
    return 1;
  }
  std::printf("keyboard_host: all passed (%u I2C waits)\n", gDelays);
  return 0;
}
