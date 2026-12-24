// SPDX-License-Identifier: BSD-2-Clause-Patent
// The stage-1 takeover's freestanding pieces against a register model: the identity table's L0/L1 layout and its
// TTBR0 start per hardware address width, the planner's ASID collision avoidance and firmware-bank migration, and
// the context prepare's CBAR bypass write with its readback refusal.
#include "../SmmuTakeover.h"

#include <cassert>
#include <map>

namespace {

// A small apps-SMMU register file: the interface registers, the stream-match groups and the context banks, read
// through the planner's callback and written through the prepare's. `sticky` false makes writes land nowhere (the
// readback refusal paths).
struct SmmuModel {
  static constexpr unsigned kPages = 2, kBanks = 4, kGroups = 8;
  std::map<unsigned, uint32_t> regs;
  bool sticky = true;
  uint32_t read (unsigned offset) const { auto it = regs.find (offset); return it == regs.end () ? 0 : it->second; }
  void write (unsigned offset, uint32_t value) { if (sticky) regs[offset] = value; }
  SmmuModel ()
  {
    regs[0x20] = (1U << 30) | kGroups;                     // IDR0: AArch64 stage 1, 8 stream-match groups
    regs[0x24] = kBanks;                                   // IDR1: 4 context banks, global registers on 2 pages
    regs[0x28] = (1U << 12) | 1U | (1U << 4) | (1U << 8); // IDR2: 36-bit IDs at every width
  }
  unsigned cb (unsigned bank) const { return (kPages + bank) * 4096; }
};

}  // namespace

int main ()
{
  // The identity table: a pure L0 page over a pure L1 page of 1 GiB WB-RWA ISH blocks; the TTBR0 start
  // follows the hardware's address width (L1 start at or below 39 bits, L0 start above).
  alignas(4096) uint64_t pages[1024];
  const uint64_t tablePhys = 0x8cb000000ULL;
  uint64_t base = buildUfsStage1IdentityTable (pages, tablePhys, 36);
  assert (base == tablePhys + 4096);
  assert (pages[0] == ((tablePhys + 4096ULL) | 3ULL));
  for (unsigned i = 1; i < 512; ++i) assert (pages[i] == 0ULL);
  assert (kSmmuStage1Block == 0x741ULL);
  for (unsigned i = 0; i < 512; ++i) {
    assert (pages[512 + i] == ((uint64_t (i) << 30) | kSmmuStage1Block));
  }
  base = buildUfsStage1IdentityTable (pages, tablePhys, 40);
  assert (base == tablePhys);

  // An active stage-1 bank elsewhere holds the top bank's ASID: the planner steps down to the next free one.
  {
    SmmuModel model;
    model.regs[0x1000 + 4 * 1] = 0x10000U;   // bank 1: an active stage-1 bank
    model.regs[model.cb (1)] = 1;                       // SCTLR.M
    model.regs[model.cb (1) + 0x24] = 3U << 16;         // TTBR0_HI: ASID 3
    auto read = [&model] (unsigned offset) -> uint32_t { return model.read (offset); };
    UfsSmmuPlan plan = planUfsSmmu (0x60, 0x9c900000ULL, 8ULL << 20, read);
    assert (!plan.error && plan.bank == 2 && plan.slot == SmmuModel::kGroups - 1 && !plan.reuse);
  }

  // The firmware left the storage SID on a non-zero bank: the planner migrates the transferable mapping and keeps
  // the group's registers.
  {
    SmmuModel model;
    model.regs[0x800] = 0x80000060U;   // the firmware's stream-match group for SID 0x60
    model.regs[0xc00] = 1U;            // S2CR: type 0, bank 1
    auto read = [&model] (unsigned offset) -> uint32_t { return model.read (offset); };
    UfsSmmuPlan plan = planUfsSmmu (0x60, 0x9c900000ULL, 8ULL << 20, read);
    assert (!plan.error && plan.bank == 3 && plan.slot == 0 && !plan.reuse);
    assert (plan.smr == 0x80000060U && plan.s2cr == 1U);
  }

  // The context prepare: the CBAR bypass and the CBA2R write, read back; a bank that ignores the write fails the readback.
  {
    SmmuModel model;
    UfsSmmuPlan plan;
    plan.slot = 0; plan.bank = 3; plan.pages = SmmuModel::kPages;
    auto read = [&model] (unsigned offset) -> uint32_t { return model.read (offset); };
    auto write = [&model] (unsigned offset, uint32_t value) { model.write (offset, value); };
    assert (!prepareUfsContext (plan, read, write));
    assert (model.read (0x1000 + 4 * 3) == 0x10000U);   // CBAR: stage-1 translation, stage-2 bypass
    assert (model.read (0x1800 + 4 * 3) == 1U);         // CBA2R
    model.sticky = false;
    model.regs[0x1000 + 4 * 3] = 0xdeadU;   // the bank ignores the write from here on
    const char *failure = prepareUfsContext (plan, read, write);
    assert (failure && !__builtin_strcmp (failure, "SMMU VA64 bypass readback"));
  }

  return 0;
}
