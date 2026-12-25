#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Host tests of NativeUfs's command, queue, power and async-engine code (no tablet, no kernel): the production headers
# (RootCommands.h, RootQueue.h, RootPower.h) built with the host compiler against the register model (UfsModel.h), with the
# SM8750 link handling and the development build's writable root windows as the kext builds them, plus the freestanding
# async engine, CPU QoS hold and clean-room reset (UfsAsyncQueue.h, UfsCpuQos.h, UfsReset.h) against their own minimal
# models, each once plain and once with ASan/UBSan.
#   package/NativeUfs/tests/run-tests.sh          UFS_TEST_VERBOSE=1 also prints RootPower.h's console lines
set -euo pipefail
T=$(cd "$(dirname "$0")" && pwd)
B=$(mktemp -d); trap 'rm -rf "$B"' EXIT
FLAGS=(-std=c++17 -UNDEBUG -Wall -Wextra -Werror -Wno-unused-parameter -Wno-unused-function -Wno-unused-variable
       -DNATIVE_UFS_SM8750=1 -DNATIVE_UFS_UNVERIFIED_ROOT=1)
fail=0
for t in RootCommands RootPower RootWindowRead RootDirect RootDevice smmu_takeover coherent_dma async_queue auto_hibern8 reset; do
  for mode in plain san; do
    extra=(-O2); [ $mode = san ] && extra=(-O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all)
    if ! clang++ "${FLAGS[@]}" "${extra[@]}" -o "$B/$t-$mode" "$T/$t.cpp" 2> "$B/$t-$mode.log"; then
      echo "FAIL $t ($mode): does not build"; cat "$B/$t-$mode.log"; fail=1; continue
    fi
    if out=$("$B/$t-$mode" 2>&1); then echo "$t ($mode):"; echo "$out" | sed 's/^/  /'; else echo "FAIL $t ($mode):"; echo "$out"; fail=1; fi
  done
done

cat > "$B/apfs_vg.cpp" <<'EOF'
// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "UfsModel.h"
#include <cassert>
#include <cstring>
#include <vector>

static inline void rootStage (const char *) {}
struct SHA256_CTX { uint32_t state[8]; };
static inline void SHA256_Init (SHA256_CTX *) {}
static inline void SHA256_Update (SHA256_CTX *, const void *, size_t) {}
static inline void SHA256_Final (uint8_t out[32], SHA256_CTX *) { memset (out, 0, 32); }

#include "../RootLayout.h"
#include "../RootPublication.h"

namespace {
void putLe32 (uint8_t *p, uint32_t v)
{
  p[0] = v & 0xff; p[1] = (v >> 8) & 0xff; p[2] = (v >> 16) & 0xff; p[3] = (v >> 24) & 0xff;
}
void putLe64 (uint8_t *p, uint64_t v)
{
  putLe32 (p, uint32_t (v));
  putLe32 (p + 4, uint32_t (v >> 32));
}
void writeNxsb (uint8_t *blk, uint32_t blockSize, uint64_t blockCount)
{
  memset (blk, 0, 4096);
  putLe32 (blk + 0x20, 0x4253584EU); // "NXSB" at byte offset 0x20
  putLe32 (blk + 0x24, blockSize);
  putLe64 (blk + 0x28, blockCount);
}
}  // namespace

int main ()
{
  // 1. Raw APFS container ("NXSB" at byte offset 0x20 of sector 0)
  {
    const uint64_t partBytes = 1024ULL * 4096ULL;
    std::vector<uint8_t> disk (partBytes, 0);
    writeNxsb (disk.data (), 4096, 1024);
    uint8_t scratch[kDataMax];
    memcpy (scratch, disk.data (), 4096);
    RootLayout layout = {};
    auto readFn = [&] (uint64_t relLba, uint32_t blks, void *dst) -> bool {
      if (relLba + blks > 1024) return false;
      memcpy (dst, disk.data () + relLba * 4096ULL, blks * 4096ULL);
      return true;
    };
    assert (rootDetectApfsLayout (partBytes, scratch, sizeof (scratch), readFn, &layout));
    assert (layout.isApfsContainer && !layout.isInnerGpt);
    assert (layout.apfsOffset == 0 && layout.apfsBytes == partBytes);
    assert (layout.windows == 1 && layout.manifestStatus == 0);
    assert (strcmp (layout.window[0].name, "macos") == 0);

    // Reject NXSB claiming more blocks than partition size or wrong offset
    writeNxsb (scratch, 4096, 2048);
    RootLayout bad = {};
    assert (!rootDetectApfsLayout (partBytes, scratch, sizeof (scratch), readFn, &bad));
    memset (scratch, 0, 4096);
    putLe32 (scratch, 0x4253584EU); // at offset 0x00 instead of 0x20 -> must NOT match
    assert (!rootDetectApfsLayout (partBytes, scratch, sizeof (scratch), readFn, &bad));
  }

  // 2. Legacy 512-byte inner-GPT ("EFI PART" at LBA 1) containing an APFS slice with "NXSB" at +0x20
  {
    const uint64_t total4k = 2048;
    const uint64_t partBytes = total4k * 4096ULL;
    std::vector<uint8_t> disk (partBytes, 0);
    // Inner GPT header at LBA 1 (byte 512)
    uint8_t *hdr = disk.data () + 512;
    memcpy (hdr, "EFI PART", 8);
    putLe32 (hdr + 8, 0x00010000U);
    putLe32 (hdr + 12, 92);
    putLe64 (hdr + 24, 1);           // current LBA
    putLe64 (hdr + 32, total4k * 8 - 1);
    putLe64 (hdr + 40, 34);          // first usable 512B LBA
    putLe64 (hdr + 48, total4k * 8 - 34);
    putLe64 (hdr + 72, 2);           // entries LBA (byte 1024)
    putLe32 (hdr + 80, 128);
    putLe32 (hdr + 84, 128);
    // Entry 0 at 512B LBA 40 (offset 20480 = 5 * 4096, 4K-aligned), 1024 sectors (128 * 4K)
    uint8_t *ent = disk.data () + 1024;
    static const uint8_t kApfsGuid[16] = {
      0xef, 0x57, 0x34, 0x7c, 0x00, 0x00, 0xaa, 0x11,
      0xaa, 0x11, 0x00, 0x30, 0x65, 0x43, 0xec, 0xac
    };
    memcpy (ent, kApfsGuid, 16);
    ent[16] = 1; // non-zero unique GUID
    putLe64 (ent + 32, 40);
    putLe64 (ent + 40, 40 + 1024 - 1);
    putLe32 (hdr + 88, rootCrc32 (ent, 128 * 128));
    putLe32 (hdr + 16, rootCrc32 (hdr, 92, true));
    // Place NXSB at partition-relative offset 0x20 inside inner slice (byte offset 20480)
    writeNxsb (disk.data () + 20480, 4096, 128);

    uint8_t scratch[kDataMax];
    memcpy (scratch, disk.data (), 4096);
    RootLayout layout = {};
    auto readFn = [&] (uint64_t relLba, uint32_t blks, void *dst) -> bool {
      if (relLba + blks > total4k) return false;
      memcpy (dst, disk.data () + relLba * 4096ULL, blks * 4096ULL);
      return true;
    };
    assert (rootDetectApfsLayout (partBytes, scratch, sizeof (scratch), readFn, &layout));
    assert (layout.isApfsContainer && layout.isInnerGpt);
    assert (layout.apfsOffset == 20480 && layout.apfsBytes == 1024ULL * 512ULL);
    assert (layout.windows == 1 && layout.manifestStatus == 0);
  }

  // 3. RW gating & publication plan
  {
    assert (ufsIsPartitionWritable ("macos", true));
    assert (!ufsIsPartitionWritable ("macos", false));
    assert (!ufsIsPartitionWritable ("windows", true));
    assert (!ufsIsPartitionWritable ("Windows", true));
    assert (!ufsIsPartitionWritable ("win11", true));
    assert (!ufsIsPartitionWritable ("userdata", true));
    assert (!ufsIsPartitionWritable ("super", true));
    assert (!ufsIsPartitionWritable ("linux_rootfs", true));
    assert (!ufsIsPartitionWritable ("linux_data", true));
    assert (!ufsIsPartitionWritable ("esp", true));
    assert (!ufsIsPartitionWritable ("macos_esp", true));
    assert (!ufsIsPartitionWritable ("boot_a", true));
    const char *single[1] = { "macos" };
    UfsRootPlan plan = {};
    assert (!ufsBuildRootPlan (single, 1, plan, false));
    assert (ufsBuildRootPlan (single, 1, plan, true) && plan.count == 1 && plan.order[0] == 0);
  }

  // 4. Concurrent async write ordering & completion drain barrier
  {
    UfsRangeSlot slots[4] = {};
    slots[0] = { 10, 19, true, false, true };
    assert (!ufsRangeConflicts (slots, 4, true, false, 20, 29));  // disjoint -> concurrent
    assert (ufsRangeConflicts (slots, 4, true, false, 15, 24));   // overlapping WAW -> serialize
    assert (ufsRangeConflicts (slots, 4, false, false, 15, 24));  // overlapping RAW -> serialize
    assert (ufsRangeConflicts (slots, 4, true, true, 100, 105));  // exclusive FUA -> serialize

    UfsWriteWaiter w1 = { 1, 0, 7, true, false, nullptr };
    UfsWriteWaiter w2 = { 2, 4, 11, true, false, nullptr };
    w1.next = &w2;
    assert (!ufsOlderWaiterConflicts (&w1, &w1));
    assert (ufsOlderWaiterConflicts (&w1, &w2));

    UfsWriteBarrier bar;
    const uint64_t s1 = bar.assignSeq ();
    assert (bar.canStart (s1));
    bar.startRequest ();
    const uint64_t t1 = bar.takeTicket ();
    assert (!bar.tryEnter (t1, false, 0)); // blocked while inFlight > 0
    const uint64_t s2 = bar.assignSeq ();
    assert (!bar.canStart (s2));          // newer write held behind waiting barrier
    bar.finishRequest ();
    assert (bar.tryEnter (t1, false, 0));  // barrier now active
    assert (!bar.canStart (s2));
    bar.leave ();
    assert (bar.canStart (s2));             // released after barrier leaves
  }

  // 5. doUnmap (SCSI UNMAP 0x42 CDB + 24B parameter list + 4K alignment)
  {
    uint8_t cdb[10] = {}, param[24] = {};
    uint64_t lba = 0;
    uint32_t lbaBlocks = 0;
    // Window starts at byte 4096*100, 1 MiB long; unmap 512B sector 3..20 (bytes +1536..+10240)
    // -> trims start up to +4096 (LBA 101) and end down to +8192 (1 block of 4096).
    assert (ufsBuildScsiUnmap (4096ULL * 100, 1ULL << 20, 3, 17, cdb, param, &lba, &lbaBlocks));
    assert (lba == 101 && lbaBlocks == 1);
    assert (cdb[0] == 0x42 && cdb[7] == 0 && cdb[8] == 24);
    assert (param[1] == 22 && param[3] == 16);
    assert (param[15] == 101 && param[19] == 1);
    // Sub-4K unaligned extent inside a single 4K block must be skipped (false)
    assert (!ufsBuildScsiUnmap (4096ULL * 100, 1ULL << 20, 1, 2, cdb, param, &lba, &lbaBlocks));
    // Out-of-bounds extent rejected
    assert (!ufsBuildScsiUnmap (4096ULL * 100, 4096ULL * 16, 128, 8, cdb, param, &lba, &lbaBlocks));
  }

  puts ("PASS: APFS NXSB raw/inner-GPT detection, RW gating, concurrent write ordering/barriers, and SCSI UNMAP");
  return 0;
}
EOF
for mode in plain san; do
  extra=(-O2); [ $mode = san ] && extra=(-O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all)
  if ! clang++ "${FLAGS[@]}" "${extra[@]}" -I"$T" -o "$B/apfs_vg-$mode" "$B/apfs_vg.cpp" 2> "$B/apfs_vg-$mode.log"; then
    echo "FAIL apfs_vg ($mode): does not build"; cat "$B/apfs_vg-$mode.log"; fail=1; continue
  fi
  if out=$("$B/apfs_vg-$mode" 2>&1); then echo "apfs_vg ($mode):"; echo "$out" | sed 's/^/  /'; else echo "FAIL apfs_vg ($mode):"; echo "$out"; fail=1; fi
done
exit $fail
