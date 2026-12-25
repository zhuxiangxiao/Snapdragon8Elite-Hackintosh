// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
// Shared production parser. Requires hostRead4k, SHA256, diagnostics and C memory primitives.
// ---- LUN 0 GPT and the root-image manifest -------------------------------------------------
struct RootWindow {
  char name[32];
  uint64_t offset;   // bytes from the start of the userdata partition
  uint64_t size;     // bytes
  uint8_t sha256[32];
};

struct RootLayout {
  uint64_t userdataFirst, userdataLast;   // 4096-byte LBAs on LUN 0
  uint64_t imageBytes;                    // size of the flashed root image from the manifest (0 when none)
  uint64_t gptEntriesLba;                 // GPT facts recorded for the persistent store's before/after comparison
  uint32_t gptHeaderCrc, gptEntriesCrc, gptEntryCount;
  uint32_t windows;
  RootWindow window[4];
  uint32_t objects;                       // version 2: data the kernel reads itself (policy tables, firmware)
  RootWindow object[4];
  uint32_t manifestStatus;                // 0 ok, 1 no manifest magic, 2 bad version/count, 3 hash, 4 bounds, 5 names, 6 overlap, 7 attributes
  uint32_t magic0, magic1;                // first 8 bytes of the partition's first block
  uint32_t ext4Magic;                     // 16 bits at byte 1080 of the partition (0xef53 on Linux ext4)
  uint32_t ext4Blocks;                    // s_blocks_count_lo at byte 1028
  bool isApfsContainer;                   // true when raw APFS ("NXSB" at +0x20) or inner-GPT APFS slice was verified
  bool isInnerGpt;                        // true when APFS container lives inside a legacy 512-byte inner GPT
  uint64_t apfsOffset;                    // byte offset of the APFS container from the partition start
  uint64_t apfsBytes;                     // byte length of the APFS container / slice
};

static constexpr uint32_t kApfsNxMagic = 0x4253584EU;   // "NXSB" little-endian at byte offset 0x20

static uint32_t le32 (const uint8_t *at)
{
  return uint32_t (at[0]) | (uint32_t (at[1]) << 8) | (uint32_t (at[2]) << 16) | (uint32_t (at[3]) << 24);
}

static uint64_t le64 (const uint8_t *at)
{
  return uint64_t (le32 (at)) | (uint64_t (le32 (at + 4)) << 32);
}

// GPT uses the reflected IEEE CRC32 polynomial. The header CRC field is zero
// during its own checksum; array CRC covers exactly count * entrySize bytes.
static uint32_t rootCrc32 (const uint8_t *data, size_t bytes, bool header = false)
{
  uint32_t crc = 0xffffffffU;
  for (size_t i = 0; i < bytes; ++i) {
    crc ^= header && i >= 16 && i < 20 ? 0 : data[i];
    for (unsigned bit = 0; bit < 8; ++bit)
      crc = (crc >> 1) ^ (0xedb88320U & (0U - (crc & 1)));
  }
  return ~crc;
}

static bool rootEntryUsed (const uint8_t *entry)
{
  uint8_t used = 0;
  for (unsigned i = 0; i < 16; ++i) used |= entry[i];
  return used != 0;
}

static bool rootParseApfsSuperblock (const uint8_t *block, uint64_t maxBytes, uint64_t *outContainerBytes = nullptr)
{
  if (!block || maxBytes < 4096) return false;
  if (le32 (block + 0x20) != kApfsNxMagic) return false;
  const uint32_t blkSize = le32 (block + 0x24);
  if (blkSize < 4096 || blkSize > 65536 || (blkSize & (blkSize - 1)) != 0) return false;
  const uint64_t blkCount = le64 (block + 0x28);
  if (!blkCount || blkCount > maxBytes / blkSize) return false;
  if (outContainerBytes) *outContainerBytes = blkCount * uint64_t (blkSize);
  return true;
}

static bool rootIsApfsTypeGuid (const uint8_t *entry)
{
  // {7C3457EF-0000-11AA-AA11-00306543ECAC} in mixed-endian GPT layout
  static constexpr uint8_t kApfsGuid[16] = {
    0xef, 0x57, 0x34, 0x7c, 0x00, 0x00, 0xaa, 0x11,
    0xaa, 0x11, 0x00, 0x30, 0x65, 0x43, 0xec, 0xac
  };
  return memcmp (entry, kApfsGuid, 16) == 0;
}

// Detect raw APFS container ("NXSB" at offset 0x20 of sector 0) OR legacy 512-byte inner GPT
// ("EFI PART" at LBA 1 containing an APFS partition with "NXSB" at partition-relative offset 0x20).
// `read4k(relLba4k, blocks4k, dst)` reads 4096-byte blocks relative to the partition start.
template <class Read4k>
static bool rootDetectApfsLayout (uint64_t partitionBytes, uint8_t *scratch, size_t scratchBytes,
                                  Read4k &&read4k, RootLayout *layout)
{
  if (!scratch || scratchBytes < 4096 || !layout || partitionBytes < 4096) return false;
  // 1) Raw APFS container: "NXSB" at byte offset 0x20 of sector 0.
  if (rootParseApfsSuperblock (scratch, partitionBytes)) {
    layout->isApfsContainer = true;
    layout->isInnerGpt = false;
    layout->apfsOffset = 0;
    layout->apfsBytes = partitionBytes & ~4095ULL;
    layout->imageBytes = layout->apfsBytes;
    layout->windows = 1;
    memcpy (layout->window[0].name, "macos", 6);
    layout->window[0].offset = 0;
    layout->window[0].size = layout->apfsBytes;
    layout->manifestStatus = 0;
    return true;
  }
  // 2) Legacy 512-byte inner GPT: "EFI PART" at LBA 1 (byte offset 512 of block 0).
  const uint8_t *hdr = scratch + 512;
  if (le32 (hdr) != 0x20494645U || le32 (hdr + 4) != 0x54524150U) return false;
  const uint32_t rev = le32 (hdr + 8);
  const uint32_t headerBytes = le32 (hdr + 12);
  const uint32_t headerCrc = le32 (hdr + 16);
  const uint64_t currentLba = le64 (hdr + 24);
  const uint64_t firstUsable = le64 (hdr + 40);
  const uint64_t lastUsable = le64 (hdr + 48);
  const uint64_t entriesLba = le64 (hdr + 72);
  const uint32_t count = le32 (hdr + 80);
  const uint32_t entrySize = le32 (hdr + 84);
  const uint32_t entriesCrc = le32 (hdr + 88);
  if (rev != 0x00010000U || headerBytes < 92 || headerBytes > 512 || currentLba != 1 ||
      le32 (hdr + 20) != 0 || entrySize != 128 || !count || count > 128 || entriesLba < 2) {
    return false;
  }
  if (rootCrc32 (hdr, headerBytes, true) != headerCrc) return false;
  const uint64_t tableOffsetBytes = entriesLba * 512ULL;
  const uint64_t tableBytes = uint64_t (count) * 128ULL;
  const uint64_t totalReadBytes = tableOffsetBytes + tableBytes;
  const uint32_t totalBlocks4k = static_cast<uint32_t> ((totalReadBytes + 4095ULL) / 4096ULL);
  if (totalReadBytes > partitionBytes || uint64_t (totalBlocks4k) * 4096ULL + 4096ULL > scratchBytes) return false;
  if (!read4k (0, totalBlocks4k, scratch)) return false;
  const uint8_t *entries = scratch + tableOffsetBytes;
  if (rootCrc32 (entries, tableBytes) != entriesCrc) return false;
  uint8_t *sliceBlock = scratch + uint64_t (totalBlocks4k) * 4096ULL;
  for (uint32_t index = 0; index < count; ++index) {
    const uint8_t *entry = entries + index * 128;
    if (!rootEntryUsed (entry)) continue;
    const uint64_t eFirst = le64 (entry + 32);
    const uint64_t eLast = le64 (entry + 40);
    if (eFirst < firstUsable || eLast < eFirst || (eLast + 1) * 512ULL > partitionBytes) continue;
    if (eLast > lastUsable) continue;
    const uint64_t innerOffset = eFirst * 512ULL;
    const uint64_t innerBytes = (eLast - eFirst + 1) * 512ULL;
    if ((innerOffset & 4095ULL) != 0 || innerBytes < 4096ULL) continue;
    const uint64_t sliceLba4k = innerOffset / 4096ULL;
    if (!read4k (sliceLba4k, 1, sliceBlock)) continue;
    if (rootParseApfsSuperblock (sliceBlock, innerBytes)) {
      if (!rootIsApfsTypeGuid (entry)) {
        // Accept any inner partition that carries valid NXSB at +0x20, or explicitly APFS GUID
      }
      layout->isApfsContainer = true;
      layout->isInnerGpt = true;
      layout->apfsOffset = innerOffset;
      layout->apfsBytes = innerBytes & ~4095ULL;
      layout->imageBytes = layout->apfsBytes;
      layout->windows = 1;
      memcpy (layout->window[0].name, "macos", 6);
      layout->window[0].offset = innerOffset;
      layout->window[0].size = layout->apfsBytes;
      layout->manifestStatus = 0;
      return true;
    }
  }
  return false;
}

// UniXNU-piano: allocated in NativeUfs::start (k27 links native kexts into gaps of the kernel collection, where a 128 KiB
// __bss does not fit).
static uint8_t *gScratch;

// UniXNU-piano: the GPT name of the root partition (at most 31 characters, as make-root-manifest.py's window names).
#ifdef UFS_ROOT_PARTITION
static char gRootPartition[32] = UFS_ROOT_PARTITION;
#else
static char gRootPartition[32] = "userdata";
#endif

// native-ufs-root-part=NAME: lower-case letters, digits and '_' only, 1 to 31 of them; anything else keeps the default.
static bool rootPartitionNameValid (const char *name)
{
  size_t n = 0;
  for (; name[n]; ++n) {
    char c = name[n];
    if (n >= 31 || !((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_')) return false;
  }
  return n > 0;
}

// Find the partition named "userdata" in LUN 0's primary GPT (4096-byte sectors), then read the
// manifest at its first block. Read-only. Returns false only if the GPT itself is unusable.
static bool findRootLayout (RootLayout *layout, const char **why)
{
  rootStage ("GPT header");
  bzero (layout, sizeof (*layout));
  if (hostRead4k (0, 1, 1, gScratch) != kIOReturnSuccess) {
    *why = "GPT header read";
    return false;
  }
  if (le32 (gScratch) != 0x20494645U || le32 (gScratch + 4) != 0x54524150U || le32 (gScratch + 84) != 128) {
    *why = "GPT header";
    return false;
  }
  uint32_t headerBytes = le32 (gScratch + 12);
  if (le32 (gScratch + 8) != 0x00010000 || headerBytes < 92 || headerBytes > 4096 ||
      le32 (gScratch + 20) || le64 (gScratch + 24) != 1 ||
      rootCrc32 (gScratch, headerBytes, true) != le32 (gScratch + 16)) {
    *why = "GPT header CRC/revision";
    return false;
  }
  uint64_t backup = le64 (gScratch + 32), first = le64 (gScratch + 40), last = le64 (gScratch + 48);
  uint32_t entriesCrc = le32 (gScratch + 88);
  uint64_t entriesLba = le64 (gScratch + 72);
  uint32_t count = le32 (gScratch + 80);
  layout->gptHeaderCrc = le32 (gScratch + 16);
  layout->gptEntriesCrc = entriesCrc;
  layout->gptEntriesLba = entriesLba;
  layout->gptEntryCount = count;
  if (entriesLba < 2 || entriesLba > 64 || !count || count > 128) {
    *why = "GPT geometry";
    return false;
  }
  uint32_t blocks = (count * 128 + 4095) / 4096;
  // This path uses READ(10), so reject geometry beyond its actual LBA range.
  if (first < entriesLba + blocks || last < first || backup <= last || backup > UINT32_MAX ||
      backup - last <= blocks) {
    *why = "GPT usable range";
    return false;
  }
  rootStage ("GPT entries");
  if (hostRead4k (0, entriesLba, blocks, gScratch) != kIOReturnSuccess) {
    *why = "GPT entries read";
    return false;
  }
  if (rootCrc32 (gScratch, count * 128) != entriesCrc) {
    *why = "GPT entries CRC";
    return false;
  }
  // UniXNU-piano: the board names its root partition (UFS_ROOT_PARTITION, linux_rootfs); native-ufs-root-part=NAME picks another
  // (gRootPartition, set in NativeUfs::start: the 27.3 line's root image on linux_data). The name is compared with its NUL, so a
  // partition whose name merely starts with it does not match.
  const char *wanted = gRootPartition;
  const size_t wantedBytes = strlen (gRootPartition) + 1;
  bool found = false;
  for (uint32_t index = 0; index < count; index++) {
    const uint8_t *entry = gScratch + index * 128;
    if (!rootEntryUsed (entry)) continue;
    uint64_t entryFirst = le64 (entry + 32), entryLast = le64 (entry + 40);
    if (entryFirst < first || entryLast < entryFirst || entryLast > last) {
      *why = "GPT partition bounds";
      return false;
    }
    for (uint32_t prior = 0; prior < index; ++prior) {
      const uint8_t *other = gScratch + prior * 128;
      if (rootEntryUsed (other) && entryFirst <= le64 (other + 40) && le64 (other + 32) <= entryLast) {
        *why = "GPT partition overlap";
        return false;
      }
    }
    bool match = true;
    for (unsigned c = 0; c < wantedBytes; c++) {
      if (entry[56 + 2 * c] != static_cast<uint8_t> (wanted[c]) || entry[57 + 2 * c] != 0) {
        match = false;
        break;
      }
    }
    if (match) {
      if (found) {
        *why = "duplicate userdata partition";
        return false;
      }
      layout->userdataFirst = le64 (entry + 32);
      layout->userdataLast = le64 (entry + 40);
      found = true;
    }
  }
  if (!found || layout->userdataLast < layout->userdataFirst) {
    *why = "no userdata partition";
    return false;
  }
  gRootDiagnostic.first = layout->userdataFirst;
  gRootDiagnostic.last = layout->userdataLast;
  rootStage ("root manifest");
  // First block of the partition: manifest if the root image was flashed, ext4 otherwise.
  if (hostRead4k (0, layout->userdataFirst, 1, gScratch) != kIOReturnSuccess) {
    *why = "userdata first block read";
    return false;
  }
  layout->magic0 = le32 (gScratch);
  layout->magic1 = le32 (gScratch + 4);
  layout->ext4Magic = uint32_t (gScratch[1080]) | (uint32_t (gScratch[1081]) << 8);
  layout->ext4Blocks = le32 (gScratch + 1028);
  layout->manifestStatus = 1;
  {
    const uint64_t partitionBytes = (layout->userdataLast - layout->userdataFirst + 1) * 4096ULL;
    auto readPart4k = [&] (uint64_t relLba, uint32_t blks, void *dst) -> bool {
      return hostRead4k (0, layout->userdataFirst + relLba, blks, dst) == kIOReturnSuccess;
    };
    if (rootDetectApfsLayout (partitionBytes, gScratch, kDataMax, readPart4k, layout)) {
      gRootDiagnostic.magic0 = layout->magic0;
      gRootDiagnostic.magic1 = layout->magic1;
      gRootDiagnostic.manifest = layout->manifestStatus;
      gRootDiagnostic.windows = layout->windows;
      return true;
    }
  }
  if (layout->magic0 == 0x474e4853U && layout->magic1 == 0x544f4f52U) {        // "SHNGROOT"
    uint32_t version = le32 (gScratch + 8), n = le32 (gScratch + 12);
    uint64_t imageBytes = le64 (gScratch + 16);
    layout->manifestStatus = 2;
    // Version 1 holds windows only. Version 2 adds data objects (flags 3, 4096-byte blocks), which are read
    // by the kernel and never published as block devices; a version 1 parser refuses such a manifest.
    if ((version == 1 && n && n <= 4) || (version == 2 && n && n <= 8)) {
      SHA256_CTX context;
      uint8_t digest[32];
      SHA256_Init (&context);
      SHA256_Update (&context, gScratch, 4064);
      SHA256_Final (digest, &context);
      layout->manifestStatus = 3;
      if (memcmp (digest, gScratch + 4064, 32) == 0) {
        uint64_t partitionBytes = (layout->userdataLast - layout->userdataFirst + 1) * 4096ULL;
        layout->manifestStatus = 4;
        bool bounds = imageBytes >= 4096 && !(imageBytes & 4095) && imageBytes <= partitionBytes;
        for (uint32_t index = 0; index < n && bounds; index++) {
          const uint8_t *entry = gScratch + 24 + 128 * index;
          uint64_t offset = le64 (entry + 32), size = le64 (entry + 40);
          const bool isWindow = le32 (entry + 48) == 512 && le32 (entry + 52) == 1;
          const bool isObject = version == 2 && le32 (entry + 48) == 4096 && le32 (entry + 52) == 3;
          if ((offset & 4095) || offset < 4096 || (isWindow && (size & 511)) || !size || offset >= imageBytes ||
              size > imageBytes - offset || ((size + 4095) & ~4095ULL) > imageBytes - offset) {
            bounds = false;
            break;
          }
          if ((!isWindow && !isObject) || (isWindow && layout->windows == 4) || (isObject && layout->objects == 4)) {
            layout->manifestStatus = 7; bounds = false; break;
          }
          unsigned length = 0;
          while (length < 32 && entry[length] >= 0x20 && entry[length] <= 0x7e) ++length;
          if (!length || length == 32 || entry[length] != 0) {
            layout->manifestStatus = 5; bounds = false; break;
          }
          for (uint32_t prior = 0; prior < layout->windows + layout->objects; ++prior) {
            const RootWindow &other = prior < layout->windows ? layout->window[prior] : layout->object[prior - layout->windows];
            if (!strcmp (reinterpret_cast<const char *> (entry), other.name)) {
              layout->manifestStatus = 5; bounds = false; break;
            }
            // Include the final sector padding that a physical 4K read fetches.
            if (offset < other.offset + ((other.size + 4095) & ~4095ULL) &&
                other.offset < offset + ((size + 4095) & ~4095ULL)) {
              layout->manifestStatus = 6; bounds = false; break;
            }
          }
          if (!bounds) break;
          RootWindow &slot = isWindow ? layout->window[layout->windows++] : layout->object[layout->objects++];
          memcpy (slot.name, entry, 32);
          slot.name[31] = 0;
          slot.offset = offset;
          slot.size = size;
          memcpy (slot.sha256, entry + 56, 32);
        }
        if (bounds && !layout->windows) {
          layout->manifestStatus = 7;
          bounds = false;
        }
        if (bounds) {
          layout->imageBytes = imageBytes;
          layout->manifestStatus = 0;
        } else {
          layout->windows = layout->objects = 0;
        }
      }
    }
  }
  gRootDiagnostic.magic0 = layout->magic0;
  gRootDiagnostic.magic1 = layout->magic1;
  gRootDiagnostic.manifest = layout->manifestStatus;
  gRootDiagnostic.windows = layout->windows;
  return true;
}
