// SPDX-License-Identifier: BSD-2-Clause-Patent
// Minimal read-only Android `super` (LpMetadata) + uncompressed EROFS parser for reading signed firmware files
// (devauth.mbn or split devauth.mdt + devauth.bNN) in place from vendor_a / odm_a / vendor_b / odm_b.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace piano_erofs {

typedef int (*ReadFn)(void *ctx, uint64_t offset, void *dst, size_t len);
typedef void *(*AllocFn)(void *ctx, size_t bytes);
typedef void (*FreeFn)(void *ctx, void *ptr, size_t bytes);

struct Extent {
  uint64_t offsetBytes;   // physical byte offset inside `super` (0 for LP_TARGET_TYPE_ZERO)
  uint64_t lengthBytes;
  bool zero;
};

constexpr unsigned kMaxExtents = 64;
constexpr unsigned kLpGeomOffset = 4096;
constexpr unsigned kLpBackupGeomOffset = 8192;
constexpr unsigned kLpPrimaryMetaOffset = 12288;
constexpr uint32_t kLpGeomMagic = 0x616c4467u;
constexpr uint32_t kLpHeaderMagic = 0x414c5030u;
constexpr uint32_t kErofsMagic = 0xe0f5e1e2u;
constexpr uint8_t kErofsLayoutFlatPlain = 0;
constexpr uint8_t kErofsLayoutFlatInline = 2;

struct Partition {
  ReadFn rawRead = nullptr;
  void *rawCtx = nullptr;
  Extent extents[kMaxExtents] = {};
  unsigned extentCount = 0;
  uint64_t totalBytes = 0;

  int read(uint64_t offset, void *dst, size_t len) const {
    if (!rawRead || offset > totalBytes || len > totalBytes - offset) return -1;
    uint8_t *out = static_cast<uint8_t *>(dst);
    uint64_t pos = offset;
    size_t rem = len;
    while (rem) {
      uint64_t base = 0;
      unsigned ei = 0;
      for (; ei < extentCount; ++ei) {
        if (pos < base + extents[ei].lengthBytes) break;
        base += extents[ei].lengthBytes;
      }
      if (ei >= extentCount) return -1;
      const uint64_t within = pos - base;
      const uint64_t left = extents[ei].lengthBytes - within;
      const size_t chunk = rem < left ? rem : static_cast<size_t>(left);
      if (extents[ei].zero) {
        memset(out, 0, chunk);
      } else {
        if (rawRead(rawCtx, extents[ei].offsetBytes + within, out, chunk) != 0) return -1;
      }
      out += chunk;
      pos += chunk;
      rem -= chunk;
    }
    return 0;
  }
};

struct ErofsInode {
  uint64_t size = 0;
  uint64_t inoOffset = 0;
  uint32_t rawBlkaddr = 0;
  uint16_t mode = 0;
  uint8_t layout = 0;
  uint32_t inlineOffset = 0;
};

struct ErofsVolume {
  Partition part;
  uint32_t blkSize = 0;
  uint8_t blkBits = 0;
  uint16_t rootNid = 0;
  uint64_t metaOffset = 0;
  uint8_t *scratch = nullptr;   // blkSize bytes, owned externally or via freeFn

  bool isDir(const ErofsInode &in) const { return (in.mode & 0170000u) == 0040000u; }
  bool isReg(const ErofsInode &in) const { return (in.mode & 0170000u) == 0100000u; }
};

inline uint16_t rd16(const uint8_t *p) { return static_cast<uint16_t>(p[0] | (static_cast<uint16_t>(p[1]) << 8)); }
inline uint32_t rd32(const uint8_t *p) {
  return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
         (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}
inline uint64_t rd64(const uint8_t *p) {
  return static_cast<uint64_t>(rd32(p)) | (static_cast<uint64_t>(rd32(p + 4)) << 32);
}

inline int lpFindPartition(ReadFn rawRead, void *rawCtx, uint64_t superBytes, AllocFn allocFn, FreeFn freeFn, void *allocCtx,
                           const char *name, Partition *out) {
  if (!rawRead || !allocFn || !freeFn || !name || !name[0] || !out || superBytes < 0x10000u) return -22;
  const size_t nameLen = strlen(name);
  if (nameLen > 36) return -22;
  uint8_t geom[64];
  bool geomOk = false;
  const uint64_t geomOffsets[2] = {kLpGeomOffset, kLpBackupGeomOffset};
  for (unsigned gi = 0; gi < 2; ++gi) {
    const uint64_t off = geomOffsets[gi];
    if (off + sizeof(geom) <= superBytes && rawRead(rawCtx, off, geom, sizeof(geom)) == 0 &&
        rd32(geom) == kLpGeomMagic && rd32(geom + 4) >= 52) {
      geomOk = true;
      break;
    }
  }
  if (!geomOk) return -2;   // ENOENT / no super LpMetadata geometry
  const uint32_t maxSize = rd32(geom + 40);
  const uint32_t slots = rd32(geom + 44);
  if (maxSize < 256 || maxSize > 1024u * 1024u || !slots || slots > 8) return -5;

  uint8_t hdr[256];
  for (uint32_t s = 0; s < slots; ++s) {
    const uint64_t slotOff = static_cast<uint64_t>(kLpPrimaryMetaOffset) + static_cast<uint64_t>(s) * maxSize;
    if (slotOff + 128 > superBytes) break;
    if (rawRead(rawCtx, slotOff, hdr, 128) != 0) continue;
    if (rd32(hdr) != kLpHeaderMagic || rd16(hdr + 4) != 10) continue;
    const uint32_t hdrSize = rd32(hdr + 8);
    const uint32_t tblSize = rd32(hdr + 44);
    if (hdrSize < 128 || hdrSize > maxSize || tblSize == 0 || tblSize > 512u * 1024u || slotOff + hdrSize + tblSize > superBytes) continue;
    const uint32_t pOff = rd32(hdr + 80), pCnt = rd32(hdr + 84), pEnt = rd32(hdr + 88);
    const uint32_t eOff = rd32(hdr + 92), eCnt = rd32(hdr + 96), eEnt = rd32(hdr + 100);
    if (pEnt < 52 || eEnt < 24 || pCnt > 256 || eCnt > 2048) continue;
    if (static_cast<uint64_t>(pOff) + static_cast<uint64_t>(pCnt) * pEnt > tblSize) continue;
    if (static_cast<uint64_t>(eOff) + static_cast<uint64_t>(eCnt) * eEnt > tblSize) continue;

    uint8_t *tbl = static_cast<uint8_t *>(allocFn(allocCtx, tblSize));
    if (!tbl) return -12;
    if (rawRead(rawCtx, slotOff + hdrSize, tbl, tblSize) != 0) {
      freeFn(allocCtx, tbl, tblSize);
      continue;
    }
    int found = -2;
    for (uint32_t pi = 0; pi < pCnt; ++pi) {
      const uint8_t *pe = tbl + pOff + static_cast<size_t>(pi) * pEnt;
      if (memcmp(pe, name, nameLen) != 0) continue;
      if (nameLen < 36 && pe[nameLen] != 0) continue;
      const uint32_t firstExt = rd32(pe + 40);
      const uint32_t numExt = rd32(pe + 44);
      if (!numExt || numExt > kMaxExtents || static_cast<uint64_t>(firstExt) + numExt > eCnt) {
        found = -7;
        break;
      }
      *out = Partition{};
      out->rawRead = rawRead;
      out->rawCtx = rawCtx;
      out->extentCount = numExt;
      bool bad = false;
      for (uint32_t ei = 0; ei < numExt; ++ei) {
        const uint8_t *ee = tbl + eOff + static_cast<size_t>(firstExt + ei) * eEnt;
        const uint64_t nsec = rd64(ee);
        const uint32_t ttype = rd32(ee + 8);
        const uint64_t tdata = rd64(ee + 12);
        const uint32_t tsrc = rd32(ee + 20);
        if (!nsec || nsec > superBytes / 512 || (ttype != 0 && ttype != 1) || tsrc != 0) { bad = true; break; }
        const uint64_t ebytes = nsec * 512ULL;
        const uint64_t poff = tdata * 512ULL;
        if (ttype == 0 && (tdata > superBytes / 512 || ebytes > superBytes || poff > superBytes - ebytes)) { bad = true; break; }
        if (out->totalBytes > UINT64_MAX - ebytes) { bad = true; break; }
        out->extents[ei] = {ttype == 0 ? poff : 0ULL, ebytes, ttype == 1};
        out->totalBytes += ebytes;
      }
      if (!bad) {
        found = 0;
      } else {
        *out = Partition{};
        found = -45;   // ENOTSUP (multi-block-device or malformed extent)
      }
      break;
    }
    freeFn(allocCtx, tbl, tblSize);
    if (found == 0 || found != -2) return found;
  }
  return -2;
}

inline int erofsMount(const Partition &part, uint8_t *scratch, size_t scratchCap, ErofsVolume *vol) {
  if (!scratch || scratchCap < 4096 || !vol || part.totalBytes < 4096) return -22;
  uint8_t sb[128];
  if (part.read(1024, sb, sizeof(sb)) != 0) return -5;
  if (rd32(sb) != kErofsMagic) return -2;
  const uint8_t blkBits = sb[12];
  if (blkBits < 9 || blkBits > 16) return -45;
  const uint32_t blkSize = 1u << blkBits;
  if (blkSize > scratchCap) return -45;
  vol->part = part;
  vol->blkSize = blkSize;
  vol->blkBits = blkBits;
  vol->rootNid = rd16(sb + 14);
  vol->metaOffset = static_cast<uint64_t>(rd32(sb + 40)) * blkSize;
  vol->scratch = scratch;
  if (vol->metaOffset >= part.totalBytes) return -5;
  return 0;
}

inline int erofsReadInode(const ErofsVolume &v, uint64_t nid, ErofsInode *out) {
  if (!out || v.metaOffset > v.part.totalBytes || nid > (v.part.totalBytes - v.metaOffset) / 32) return -22;
  const uint64_t off = v.metaOffset + nid * 32ULL;
  if (v.part.totalBytes - off < 32u) return -5;
  uint8_t raw[64];
  if (v.part.read(off, raw, 32) != 0) return -5;
  const uint16_t fmt = rd16(raw);
  const bool ext = (fmt & 1u) != 0;
  const uint8_t layout = static_cast<uint8_t>((fmt >> 1) & 7u);
  if (layout != kErofsLayoutFlatPlain && layout != kErofsLayoutFlatInline) return -45;   // ENOTSUP (compressed / chunk)
  const uint32_t hdrLen = ext ? 64u : 32u;
  if (v.part.totalBytes - off < hdrLen) return -5;
  if (ext && v.part.read(off, raw, 64) != 0) return -5;
  const uint16_t icount = rd16(raw + 2);
  const uint32_t xattrBytes = icount ? (12u + (static_cast<uint32_t>(icount) - 1u) * 4u) : 0u;
  if (v.part.totalBytes - off - hdrLen < xattrBytes) return -5;
  out->size = ext ? rd64(raw + 8) : static_cast<uint64_t>(rd32(raw + 8));
  out->inoOffset = off;
  out->rawBlkaddr = rd32(raw + 16);
  out->mode = rd16(raw + 4);
  out->layout = layout;
  out->inlineOffset = hdrLen + xattrBytes;
  return 0;
}

inline int erofsReadFile(const ErofsVolume &v, const ErofsInode &in, uint64_t offset, void *dst, size_t len) {
  if (offset > in.size || len > in.size - offset) return -22;
  if (!len) return 0;
  if (in.layout != kErofsLayoutFlatPlain && in.layout != kErofsLayoutFlatInline) return -45;
  uint8_t *out = static_cast<uint8_t *>(dst);
  const uint64_t fullEnd = (in.layout == kErofsLayoutFlatInline) ? ((in.size / v.blkSize) * v.blkSize) : in.size;
  uint64_t pos = offset;
  size_t rem = len;
  const uint64_t basePhys = static_cast<uint64_t>(in.rawBlkaddr) * v.blkSize;
  while (rem && pos < fullEnd) {
    const size_t chunk = (rem < fullEnd - pos) ? rem : static_cast<size_t>(fullEnd - pos);
    if (basePhys > v.part.totalBytes || pos > v.part.totalBytes - basePhys ||
        chunk > v.part.totalBytes - basePhys - pos) return -5;
    const uint64_t phys = basePhys + pos;
    if (v.part.read(phys, out, chunk) != 0) return -5;
    out += chunk;
    pos += chunk;
    rem -= chunk;
  }
  if (rem) {
    if (in.inoOffset > v.part.totalBytes || in.inlineOffset > v.part.totalBytes - in.inoOffset) return -5;
    const uint64_t inlineBase = in.inoOffset + in.inlineOffset;
    const uint64_t tailDelta = pos - fullEnd;
    if (tailDelta > v.part.totalBytes - inlineBase || rem > v.part.totalBytes - inlineBase - tailDelta) return -5;
    const uint64_t tailAt = inlineBase + tailDelta;
    if (v.part.read(tailAt, out, rem) != 0) return -5;
  }
  return 0;
}

inline int erofsLookup(const ErofsVolume &v, const char *path, ErofsInode *out) {
  if (!path || !out) return -22;
  ErofsInode cur;
  int rc = erofsReadInode(v, v.rootNid, &cur);
  if (rc) return rc;
  const char *p = path;
  while (*p) {
    while (*p == '/') ++p;
    if (!*p) break;
    const char *end = p;
    while (*end && *end != '/') ++end;
    const size_t segLen = static_cast<size_t>(end - p);
    if (!v.isDir(cur)) return -20;   // ENOTDIR
    constexpr uint64_t kMaxDirBytes = 4ULL * 1024ULL * 1024ULL;
    if (cur.size > kMaxDirBytes) return -5;
    bool found = false;
    for (uint64_t pos = 0; pos < cur.size && !found;) {
      const size_t blkLen = (cur.size - pos < v.blkSize) ? static_cast<size_t>(cur.size - pos) : v.blkSize;
      if (blkLen < 12) return -5;
      if ((rc = erofsReadFile(v, cur, pos, v.scratch, blkLen)) != 0) return rc;
      const uint16_t nameoff0 = rd16(v.scratch + 8);
      if (nameoff0 < 12 || (nameoff0 % 12) != 0 || nameoff0 > blkLen) return -5;
      const unsigned entries = nameoff0 / 12u;
      for (unsigned i = 0; i < entries; ++i) {
        const uint16_t noff = rd16(v.scratch + i * 12u + 8);
        const uint32_t eoff = (i + 1u < entries) ? rd16(v.scratch + (i + 1u) * 12u + 8) : static_cast<uint32_t>(blkLen);
        if (noff < nameoff0 || eoff < noff || eoff > blkLen) return -5;
        size_t nlen = eoff - noff;
        const uint8_t *nb = v.scratch + noff;
        while (nlen && nb[nlen - 1] == 0) --nlen;
        if (nlen == segLen && memcmp(nb, p, segLen) == 0) {
          const uint64_t nextNid = rd64(v.scratch + i * 12u);
          if ((rc = erofsReadInode(v, nextNid, &cur)) != 0) return rc;
          found = true;
          break;
        }
      }
      if (cur.size - pos <= v.blkSize) break;
      pos += v.blkSize;
    }
    if (!found) return -2;   // ENOENT
    p = end;
  }
  *out = cur;
  return 0;
}

}  // namespace piano_erofs
