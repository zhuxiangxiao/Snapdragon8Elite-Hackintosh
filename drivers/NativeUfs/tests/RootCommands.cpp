// SPDX-License-Identifier: BSD-2-Clause-Patent
// The production command, slot and queue path against the fault model (UfsModel.h): ShengUfs b11de87's tests/RootCommands.cpp (the
// command path, the slots, quarantine) and UniXNU-Odin3 6d58c09's SM8750 link tests (MCQ guard, auto-hibernate off, Hibern8 exit,
// aggregation off), unchanged in what they assert. UniXNU-piano: the same tests now run with the queue hold compiled in and
// RootQueue.h's hostLinkCommand taking DME_HIBERNATE_ENTER too, which must change nothing here (native-ufs-suspend=0 is today's).
#include "UfsModel.h"

int main ()
{
  reset ();
  assert (hostNop () == 0);
  uint32_t value = 0;
  assert (hostQueryRead (3, 2, &value) == 0 && value == 0x11);
  std::array<uint8_t, 131072> out;
  assert (hostRead4k (0, 1, 32, out.data ()) == 0);
  assert (std::all_of (out.begin (), out.end (), [] (uint8_t x) { return x == 0x7b; }));
  assert (*reinterpret_cast<uint32_t *> (m.device.data () + 20) == 8);
  assert (*reinterpret_cast<uint32_t *> (m.device.data () + 4096 + 1024 + 4) == 8);
  assert (hostRead4k (0, 0xffffffffULL, 1, out.data ()) == 0);   // the last READ(10) LBA is valid
  auto oldWrites = m.writes;
  assert (hostRead4k (0, 0xffffffffULL, 2, out.data ()) == kIOReturnBadArgument && m.writes == oldWrites);
  for (Fault f : { Fault::Empty, Fault::Type, Fault::Tag, Fault::Lun, Fault::Residual, Fault::Underflow, Fault::Oversize,
                   Fault::SenseLength, Fault::Timeout, Fault::Fatal }) {
    reset (f);
    out.fill (0xa5);
    assert (hostRead4k (0, 1, 1, out.data ()) != 0);
    assert (std::all_of (out.begin (), out.end (), [] (uint8_t x) { return x == 0xa5; }));
    assertQuarantined ();
  }
  reset (Fault::Query);
  value = 0xabcdef;
  assert (hostQueryRead (3, 2, &value) != 0 && value == 0xabcdef);
  assertQuarantined ();
  reset (Fault::CheckCondition);
  out.fill (0xa5);
  assert (hostRead4k (0, 1, 1, out.data ()) == kIOReturnNotReady);
  assert (!gHost.poisoned && gRootDiagnostic.sense == 0x062900);
  assert (out[0] == 0xa5);
  m.fault = Fault::None;
  assert (hostRead4k (0, 1, 1, out.data ()) == 0);
  reset ();
  uint8_t cdb[17] = {};
  uint32_t scsi;
  assert (ufs_test_scsi (0, cdb, 17, false, 0, &scsi) == kIOReturnBadArgument);
  assert (ufs_test_scsi (0, cdb, 6, true, kDataMax + 4, &scsi) == kIOReturnBadArgument);
  assert (ufs_test_scsi (0, cdb, 6, false, 4096, &scsi) == kIOReturnBadArgument);   // no writes to media
  assert (m.writes == 0 && m.releases == 0);
  // Odin3: the MCQ guard (CAP bit 30 with MCQ enabled refuses the takeover; ESI alone does not).
  reset (); reg (0x00) = 0x40000000; reg (0x300) = 1; assert (!ufs_test_stop_queue () && m.writes == 0);
  reset (); reg (0x00) = 0x40000000; reg (0x300) = 2; assert (ufs_test_stop_queue ());
  reset (); reg (0x00) = 0x40000000; reg (0x300) = 0; assert (ufs_test_stop_queue ());
  for (unsigned offset : { 0x58U, 0x78U }) {
    reset ();
    reg (offset) = 1;
    assert (!ufs_test_stop_queue () && m.writes == 0);
  }
  reset (); reg (0x34) = 0; assert (!ufs_test_stop_queue () && m.writes == 0);
  reset (); reg (0x20) = 0x20000;
  assert (!ufs_test_stop_queue () && m.writes == 0);
  assert (hostNop () != 0 && m.writes == 0 && m.releases == 0);
  assertQuarantined ();
  reset (Fault::Stop); assert (!ufs_test_stop_queue () && m.now >= 100000);
  reset (Fault::Start); m.bringUp = true; assert (ufs_test_stop_queue ()); assert (!ufs_test_start_queue ());
  reset (Fault::HighBase); m.bringUp = true; assert (ufs_test_stop_queue ()); assert (!ufs_test_start_queue ());
  reset (); m.bringUp = true; assert (ufs_test_stop_queue () && ufs_test_start_queue ());
  assert (reg (0x50) == 0xcb5e9000 && reg (0x54) == 8);
  // Odin3: the SM8750 link handling before the first command.
  assert (m.getCommands == 1 && m.exitCommands == 0 && gRootDiagnostic.txBefore == 5);
  reset (); m.bringUp = true; m.txState = 1; reg (0x20) = 0x420; reg (0x18) = 0x1501;
  assert (ufs_test_stop_queue () && ufs_test_start_queue ());
  assert (m.getCommands == 2 && m.exitCommands == 1 && m.sleeps == 0);
  assert (gRootDiagnostic.txBefore == 1 && gRootDiagnostic.txAfter == 5);
  assert (gRootDiagnostic.linkAhit == 0x1501 && reg (0x18) == 0);
  m.bringUp = false;
  assert (hostNop () == 0);
  reset (Fault::ExitDelayed); m.bringUp = true; m.txState = 1;
  assert (ufs_test_stop_queue () && ufs_test_start_queue () && m.now >= 250000 && m.sleeps == 0);
  assert (m.exitCommands == 1 && gRootDiagnostic.txAfter == 5);
  for (Fault f : { Fault::UicTimeout, Fault::UicResult, Fault::UicFatal, Fault::ExitTimeout, Fault::ExitStatus, Fault::StillHibern8,
                   Fault::AutoHibernate }) {
    reset (f); m.bringUp = true; m.txState = 1; reg (0x20) = 0x420; reg (0x18) = 0x1501;
    assert (ufs_test_stop_queue () && !ufs_test_start_queue ());
    assert (reg (0x50) == 0 && reg (0x60) == 0 && m.releases == 0 && m.sleeps == 0);
    assert (gRootDiagnostic.result != 0);
    if (f == Fault::UicTimeout || f == Fault::ExitTimeout) assert (m.now >= 100000);
    if (f == Fault::ExitTimeout) assert (m.now >= 500000 && m.now < 500100);
    if (f == Fault::UicFatal) assert (reg (0x20) & 0x20000);
  }
  reset (); m.bringUp = true; assert (ufs_test_stop_queue ()); reg (0x30) &= ~8U;
  assert (!ufs_test_start_queue () && m.getCommands == 0 && m.exitCommands == 0 && m.releases == 0);
  reset (); m.bringUp = true; reg (0x4c) = 0x81001f20;
  assert (ufs_test_stop_queue () && ufs_test_start_queue ());
  assert (gRootDiagnostic.iacrBefore == 0x81001f20 && gRootDiagnostic.iacr == 0);
  m.bringUp = false;
  assert (reg (0x4c) == 0 && hostNop () == 0);
  reset (Fault::Aggregation); m.bringUp = true; reg (0x4c) = 0x81001f20;
  assert (ufs_test_stop_queue () && !ufs_test_start_queue ());
  assert (reg (0x50) == 0 && reg (0x60) == 0 && m.releases == 0);
  // Command slots: each slot's entry, descriptor, tag and data area; the pool; busy retries; the panic slot; one-slot fallback.
  for (unsigned slot = 0; slot < kRegionSlots; ++slot) {
    reset ();
    uint8_t read10[10] = { 0x28, 0, 0, 0, 0, 1, 0, 0, 1, 0 };
    uint32_t status = 0xffff;
    assert (ufs_test_scsi_slot (slot, 0, read10, 10, 4096, &status) == 0 && status == 0 && m.lastSlot == slot);
    assert (memory[ufsSlotDataOffset (slot)] == uint8_t (0x7b + slot) && memory[ufsSlotDataOffset (slot) + 4095] == uint8_t (0x7b + slot));
  }
  reset ();
  assert (gSlotCount == kRegionSlots && gSlotFree == (1U << (kRegionSlots - 1)) - 1);   // the last slot is the panic's
  assert (ufs_test_slot_take () == 0 && ufs_test_slot_take () == 1);
  assert (hostRead4k (0, 7, 1, out.data ()) == 0 && m.lastSlot == 2 && out[0] == uint8_t (0x7b + 2));   // the first free slot
  assert (gSlotFree == (1U << (kRegionSlots - 1)) - 1 - 3);                                    // given back after the command
  ufs_test_slot_give (0);
  ufs_test_slot_give (1);
  assert (hostStoreOpen (100, 64));
  { std::vector<uint8_t> data (8192, 0x55); assert (hostWrite4k (0, 110, 2, data.data ()) == 0 && m.written == data); }
  assert (hostSyncCache () == 0 && gSlotFree == (1U << (kRegionSlots - 1)) - 1 && m.syncs == 1);
  reset (Fault::Busy); m.busyLeft = 3; assert (hostRead4k (0, 1, 1, out.data ()) == 0 && !gHost.poisoned);
  reset (Fault::TaskSetFull); m.busyLeft = 5; assert (hostStoreOpen (100, 64));
  { std::vector<uint8_t> data (4096, 0x66); assert (hostWrite4k (0, 100, 1, data.data ()) == 0 && m.written == data); }
  reset (Fault::Busy); m.busyLeft = 1000; assert (hostRead4k (0, 1, 1, out.data ()) == kIOReturnNotReady && !gHost.poisoned);
  assert (gSlotFree == (1U << (kRegionSlots - 1)) - 1);                                         // a failed command gives its slot back
  reset (); gHostPanic = true; assert (hostRead4k (0, 1, 1, out.data ()) == 0 && m.lastSlot == kRegionSlots - 1);
  assert (gSlotFree == (1U << (kRegionSlots - 1)) - 1);
  reset (); ufs_test_slots (1); assert (gSlotCount == 1 && gSlotFree == 1);
  assert (hostRead4k (0, 1, 1, out.data ()) == 0 && m.lastSlot == 0 && gSlotFree == 1);
  // One-slot fallback: allow an eligible queued Data read to pass a waiting
  // writer at a command boundary, but the next handoff must serve that writer.
  UfsSlotWaiter read2{nullptr, -1, true, false}, read1{&read2, -1, true, false},
                writer{&read1, -1, false, false};
  bool pooled;
  const auto single = hostSlotTake (&pooled);
  gSlotWaitHead = &writer;
  gSlotWaitTail = &read2;
  gSlotPreferred = 2;
  hostSlotGive (single, pooled);
  assert (read1.slot == 0 && writer.slot < 0 && read2.slot < 0);
  ++gSlotsBusy;  // the recipient has resumed from hostSlotTake
  hostSlotGive (single, pooled);
  assert (writer.slot == 0 && read2.slot < 0);
  ++gSlotsBusy;
  hostSlotGive (single, pooled);
  assert (read2.slot == 0 && !gSlotWaitHead && !gSlotWaitTail);
  ++gSlotsBusy;
  hostSlotGive (single, pooled);
  assert (gSlotFree == 1 && !gSlotsBusy && !gSlotPreferred);
  gHostPanic = true; assert (hostRead4k (0, 1, 1, out.data ()) == 0 && m.lastSlot == 0);
  // Tracked Data buffers: the actual transport distinguishes a live caller PRDT
  // from a completed error, a refusal before ringing and a timeout in the bounce area.
  uint8_t *stage = memory + ufsSlotDataOffset (2);
  for (Fault f : { Fault::Timeout, Fault::Fatal, Fault::Residual, Fault::Busy }) {
    for (bool direct : { false, true }) {
      for (bool write : { false, true }) {
        reset (f);
        if (direct) gTestDmaStage = stage;
        if (f == Fault::Busy) m.busyLeft = 1000;
        assert (hostStoreOpen (100, 64));
        bool live = true;
        const auto result = write ? hostWrite4k (0, 100, 1, stage, true, &live) : hostRead4k (0, 100, 1, stage, &live);
        assert (result != kIOReturnSuccess && live == (direct && (f == Fault::Timeout || f == Fault::Fatal)));
        if (write) assert (m.device[ufsSlotUcdOffset (0) + 17] == 0x08);  // Data and bitmap writes both use FUA.
        assert (m.doorbells == (f == Fault::Busy ? kBusyRetries + 1 : 1));
      }
    }
  }
  reset (); assert (hostStoreOpen (100, 64));
  gTestDmaStage = stage;
  bool live = true;
  assert (hostWrite4k (0, 99, 1, stage, true, &live) == kIOReturnBadArgument && !live && !m.doorbells);
  assert (hostWrite4k (0, 100, 1, stage, false, &live) == kIOReturnSuccess && !live);
  assert (m.device[ufsSlotUcdOffset (0) + 16] == 0x2a && m.device[ufsSlotUcdOffset (0) + 17] == 0);
  assert (hostSyncCache () == kIOReturnSuccess && m.syncs == 1);
  assert (m.device[ufsSlotUcdOffset (0) + 16] == 0x35 && m.device[ufsSlotUcdOffset (0) + 17] == 0);
  // A caller that cannot quarantine its buffer must use the controller-owned staging area.
  for (bool write : {false, true}) {
    reset ();
    assert (hostStoreOpen (100, 64));
    gTestDmaStage = stage;
    const auto result = write ? hostWrite4k (0, 100, 1, stage) : hostRead4k (0, 100, 1, stage);
    assert (result == kIOReturnSuccess);
    const auto *entry = m.device.data () + ufsSlotUcdOffset (0) + kPrdtOffset;
    uint32_t low, high;
    memcpy (&low, entry, sizeof (low));
    memcpy (&high, entry + 4, sizeof (high));
    assert ((uint64_t (high) << 32 | low) == gHost.phys + ufsSlotDataOffset (0));
  }
  // native-ufs-suspend=0 and native-ufs-ahit absent (today's): nothing here ever held the queue, entered Hibern8 or set AHIT.
  assert (!gHostHeld && gHoldWaits == 0 && m.enterCommands == 0 && reg (0x18) == 0 && gPower.suspends == 0);
  // A write past one command's kXferMax splits into kDataMax chunks through the slot's data area: no bad-argument refusal,
  // one WRITE(10) per chunk, and the model keeps the last command's data area (its bytes and the command count).
  reset ();
  assert (hostStoreOpen (100, 512));
  static std::array<uint8_t, 288 * 4096> src;
  src.fill (0x5a);
  assert (hostWrite4k (0, 100, 288, src.data ()) == kIOReturnSuccess);
  assert (m.doorbells == 9);   // 288 blocks = 9 chunks of 32
  unsigned writeEvents = 0;
  for (const auto &event : m.events) writeEvents += event == "write";
  assert (writeEvents == 9);
  assert (m.written.size () == 32 * 4096 &&
          std::all_of (m.written.begin (), m.written.end (), [] (uint8_t x) { return x == 0x5a; }));
  const uint8_t *lastCmd = m.device.data () + ufsSlotUcdOffset (m.lastSlot) + 16;
  assert (lastCmd[0] == 0x2a && lastCmd[1] == 0);   // WRITE(10), no FUA
  assert (lastCmd[2] == 0 && lastCmd[3] == 0 && lastCmd[4] == 1 && lastCmd[5] == 0x64);   // the last chunk at LBA 356
  assert (lastCmd[7] == 0 && lastCmd[8] == 32);   // 32 blocks = 128 KiB per chunk
  // The live flag ORs in across chunks: a chunk that completed through the slot's data area leaves it as it was; the next
  // chunk, zero copy from the caller's page and rung but not completed, ORs it in (the entry reset happens once, never per chunk).
  for (Fault f : { Fault::Timeout, Fault::Fatal }) {
    for (bool write : { false, true }) {
      reset ();
      uint8_t *second = stage + 32 * 4096;
      gTestDmaStage = second;
      assert (hostStoreOpen (100, 512));
      bool liveFlag = false;
      m.onBlockCommand = [f] (uint8_t, const uint8_t *, uint8_t *) { if (m.fault == Fault::None) m.fault = f; };
      const auto result = write ? hostWrite4k (0, 100, 33, stage, true, &liveFlag) : hostRead4k (0, 100, 33, stage, &liveFlag);
      m.onBlockCommand = nullptr;
      assert (result != kIOReturnSuccess && liveFlag);
      assertQuarantined ();
    }
  }
  // A single chunk zero copy from the caller's page, rung and not completed, ORs the live flag in from a false start.
  for (Fault f : { Fault::Timeout, Fault::Fatal }) {
    for (bool write : { false, true }) {
      reset (f);
      gTestDmaStage = stage;
      assert (hostStoreOpen (100, 64));
      bool liveFlag = false;
      const auto result = write ? hostWrite4k (0, 100, 1, stage, true, &liveFlag) : hostRead4k (0, 100, 1, stage, &liveFlag);
      assert (result != kIOReturnSuccess && liveFlag);
      assertQuarantined ();
    }
  }
  // A multi-chunk request whose first chunk is not zero copy fails fast through the data area: the loop does not run on
  // (one doorbell), the flag stays as the entry reset left it, and the transport is quarantined.
  for (bool write : { false, true }) {
    reset (Fault::Timeout);
    gTestDmaStage = stage;
    assert (hostStoreOpen (100, 512));
    bool liveFlag = false;
    const auto result = write ? hostWrite4k (0, 100, 33, stage, false, &liveFlag) : hostRead4k (0, 100, 33, stage, &liveFlag);
    assert (result == kIOReturnTimeout && !liveFlag && m.doorbells == 1);
    assertQuarantined ();
  }
  // RPMB well-known LU 0xC4 (non-quarantining): UFS 3.x + UFS 2.x descriptors, SPO/SPI frames, unit-attention retry, and fault isolation.
  {
    reset ();
    gRpmbState = 0;
    assert (hostRead4k (0, 7, 1, out.data ()) == kIOReturnSuccess);
    const uint32_t rootCmdBefore = gRootDiagnostic.command;
    const uint32_t rootLunBefore = gRootDiagnostic.lun;
    const uint32_t rootOpBefore = gRootDiagnostic.opcode;
    const uint32_t rootResBefore = gRootDiagnostic.result;
    uint32_t sectors = 0, rel = 0;
    m.rpmbAttentionOnce = 1;
    assert (hostRpmbInfo (&sectors, &rel) == kIOReturnSuccess && sectors == 4096 && rel == 32 && gRpmbState == 0);
    m.ufsSpec = 0x0210; m.rpmbRelWr = 16; m.rpmbRegion0 = 8;
    assert (hostRpmbInfo (&sectors, &rel) == kIOReturnSuccess && sectors == 2048 && rel == 16 && gRpmbState == 0);
    std::array<uint8_t, 512> tx {}, rx {};
    tx[0] = 0xaa; tx[511] = 0x55;
    m.onRpmb = [] (bool toDev, uint32_t frames, uint8_t *slotData) {
      assert (frames == 1);
      if (!toDev) { memset (slotData, 0, 512); slotData[0] = 0x5a; slotData[511] = 0xa5; }
    };
    assert (hostRpmbTransfer (true, tx.data (), 1) == kIOReturnSuccess && m.written.size () == 512 && m.written[0] == 0xaa && m.written[511] == 0x55);
    m.rpmbAttentionOnce = 1;
    assert (hostRpmbTransfer (false, rx.data (), 1) == kIOReturnSuccess && rx[0] == 0x5a && rx[511] == 0xa5 && gRpmbState == 0);
    assert (gRootDiagnostic.command == rootCmdBefore && gRootDiagnostic.lun == rootLunBefore &&
            gRootDiagnostic.opcode == rootOpBefore && gRootDiagnostic.result == rootResBefore);
    assert (gRpmbDiagnostic.command > 0 && gRpmbDiagnostic.lun == kRpmbLun && gRpmbDiagnostic.result == kIOReturnSuccess);
    // Descriptor / protocol / check-condition faults never poison the root host or overwrite gRootDiagnostic.
    reset ();
    gRpmbState = 0;
    assert (hostRead4k (0, 3, 1, out.data ()) == kIOReturnSuccess);
    const uint32_t snapCmd = gRootDiagnostic.command;
    m.queryRefused = 1ULL << 0x02;
    assert (hostRpmbInfo (&sectors, &rel) != kIOReturnSuccess && !gHost.poisoned && gHost.ready && gRpmbState == 0);
    assert (gRootDiagnostic.command == snapCmd && gRootDiagnostic.result == kIOReturnSuccess && gRootDiagnostic.lun == 0);
    assert (gRpmbDiagnostic.result == kIOReturnError);
    assert (hostRead4k (0, 1, 1, out.data ()) == kIOReturnSuccess);
    reset ();
    assert (hostRead4k (0, 5, 1, out.data ()) == kIOReturnSuccess);
    const uint32_t snapCmd2 = gRootDiagnostic.command;
    m.fault = Fault::CheckCondition;
    gRpmbState = 0;
    assert (hostRpmbTransfer (false, rx.data (), 1) == kIOReturnNotReady && !gHost.poisoned && gHost.ready && gRpmbState == 0);
    assert (gRootDiagnostic.command == snapCmd2 && gRootDiagnostic.sense == 0 && gRootDiagnostic.result == kIOReturnSuccess);
    assert (gRpmbDiagnostic.result == kIOReturnNotReady && gRpmbDiagnostic.sense == 0x062900);
    // A timed-out RPMB command keeps only its stuck slot out via gRpmbState == 2, without poisoning gHost or gRootDiagnostic.
    m.fault = Fault::Timeout;
    gRpmbState = 0;
    assert (hostRpmbTransfer (false, rx.data (), 1) == kIOReturnTimeout && !gHost.poisoned && gHost.ready && gRpmbState == 2);
    assert (gRootDiagnostic.command == snapCmd2 && gRootDiagnostic.result == kIOReturnSuccess);
    assert (gRpmbDiagnostic.result == kIOReturnTimeout);
    assert (hostRpmbInfo (&sectors, &rel) == kIOReturnNotReady);
    m.fault = Fault::None;
    assert (hostRead4k (0, 1, 1, out.data ()) == kIOReturnSuccess);
    gRpmbState = 0;
  }
  // Error handler control commands (NOP OUT, QUERY, TEST UNIT READY) run on the reserved recovery slot
  // (kRegionSlots - 1) via raw polling without clobbering a taken-back business descriptor in slot 0.
  {
    reset ();
    gTestIrqMode = true;
    m.recoverOwner = true;
    uint8_t *slot0Ucd = memory + ufsSlotUcdOffset (0);
    memset (slot0Ucd, 0xa7, 64);
    assert (hostNop () == kIOReturnSuccess && m.lastSlot == kRegionSlots - 1);
    uint32_t pwr = 0;
    assert (hostQueryRead (3, 2, &pwr) == kIOReturnSuccess && pwr == 0x11 && m.lastSlot == kRegionSlots - 1);
    const uint8_t tur[6] = {};
    uint32_t scsiSt = 0xffff;
    assert (hostScsi (0, tur, 6, false, 0, 200000, &scsiSt) == kIOReturnSuccess && scsiSt == 0 && m.lastSlot == kRegionSlots - 1);
    for (unsigned i = 0; i < 64; ++i) assert (slot0Ucd[i] == 0xa7);
    m.recoverOwner = false;
    gTestIrqMode = false;
  }
  puts ("PASS: command slots: per-slot entry, descriptor, tag and data; pool; busy and task-set-full retries; panic slot; one-slot fallback");
  puts ("PASS: command/queue path; malformed responses, bounds, short reads, sense, quarantine, queue refusal, MCQ guard, the SM8750 "
        "link (auto-hibernate off, Hibern8 exit and its faults, aggregation off): unchanged with the hold and Hibern8 enter compiled in");
}
