// SPDX-License-Identifier: BSD-2-Clause-Patent
// The coherent DMA path against the register and device model (UfsModel.h): the last-match boot-arg parser, the
// stage-1 coherent command flow (barriers instead of cache maintenance) and the write-combined fallback, each once.
#include "UfsModel.h"

// The coherent fabric: with gUfsCoherent the command path issues barriers instead of cache hooks, so the model
// transfers the slot's descriptor and response around the doorbell itself; the fallback keeps the cache hooks and
// runs through io unchanged.
static uint64_t coherentIo (unsigned op, uint64_t address, uint64_t value, void *bytes)
{
  if (gUfsCoherent && op == 1 && address == 0x58) {
    memcpy (m.device.data (), memory, sizeof (memory));
    m.released = true;
  }
  const uint64_t result = io (op, address, value, bytes);
  if (gUfsCoherent && op == 1 && address == 0x58) memcpy (memory, m.device.data (), sizeof (memory));
  return result;
}

int main ()
{
  // The last-match parser: the appended override wins over the profile's token, in either order; a missing key and
  // a prefix collision do not match; 0x values parse.
  uint32_t value = 99;
  assert (ufsParseLastBootArgU32 ("native-ufs-dma-coherent=2 data-persist=2 native-ufs-dma-coherent=0",
                                  "native-ufs-dma-coherent", &value) && value == 0);
  value = 99;
  assert (ufsParseLastBootArgU32 ("native-ufs-dma-coherent=0 native-ufs-dma-coherent=2",
                                  "native-ufs-dma-coherent", &value) && value == 2);
  value = 99;
  assert (!ufsParseLastBootArgU32 ("data-persist=2", "native-ufs-dma-coherent", &value) && value == 99);
  assert (!ufsParseLastBootArgU32 ("xnative-ufs-dma-coherent=0", "native-ufs-dma-coherent", &value));
  value = 99;
  assert (ufsParseLastBootArgU32 ("native-ufs-dma-coherent=0x2", "native-ufs-dma-coherent", &value) && value == 2);

  // Coherent reads: the command completes with no cache hook (the barriers replace them) and the data arrives
  // through the fabric.
  reset ();
  callback = coherentIo;
  gUfsCoherent = true;
  std::array<uint8_t, 131072> out;
  assert (hostRead4k (0, 1, 32, out.data ()) == 0);
  assert (std::all_of (out.begin (), out.end (), [] (uint8_t x) { return x == 0x7b; }));
  assert (m.releases == 0);

  // Coherent writes: the open store window takes the data and the fabric carries it to the device.
  reset ();
  callback = coherentIo;
  gUfsCoherent = true;
  assert (hostStoreOpen (100, 64));
  std::array<uint8_t, 4096> src;
  src.fill (0x5a);
  assert (hostWrite4k (0, 100, 1, src.data ()) == 0);
  assert (m.written.size () == 4096);
  assert (std::all_of (m.written.begin (), m.written.end (), [] (uint8_t x) { return x == 0x5a; }));
  assert (m.releases == 0);

  // Fallback: the per-command cache hooks run again and the same commands still complete.
  reset ();
  gUfsCoherent = false;
  assert (hostRead4k (0, 1, 32, out.data ()) == 0);
  assert (std::all_of (out.begin (), out.end (), [] (uint8_t x) { return x == 0x7b; }));
  assert (m.releases == 3);   // the slot's descriptor, its command area and the data area
  reset ();
  gUfsCoherent = false;
  assert (hostStoreOpen (100, 64));
  assert (hostWrite4k (0, 100, 1, src.data ()) == 0);
  assert (m.written.size () == 4096);
  assert (std::all_of (m.written.begin (), m.written.end (), [] (uint8_t x) { return x == 0x5a; }));
  assert (m.releases == 3);
  return 0;
}