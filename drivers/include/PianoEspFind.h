/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Shared Wave-1 EFI System Partition (ESP) lookup over NativeUfs's partition API.
 * Canonical search order:
 *   1. "macos_esp"   (Mode A dedicated macOS ESP)
 *   2. "esp"         (Mode B stock/multiboot ESP)
 *   3. "sunuefi_esp" (legacy SunUEFI ESP alias)
 *   4. GPT EFI System Partition Type GUID {C12A7328-F81F-11D2-BA4B-00A0C93EC93B} across LUN 0..5.
 *
 * Callers supply a 4096-byte scratch buffer to avoid putting 4 KiB on XNU's 16 KiB kernel stack.
 */
#ifndef PIANO_ESP_FIND_H
#define PIANO_ESP_FIND_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PIANO_ESP_PART_MACOS "macos_esp"
#define PIANO_ESP_PART_DEFAULT "esp"
#define PIANO_ESP_PART_ALT "sunuefi_esp"
#define PIANO_ESP_GPT_GUID_STR "C12A7328-F81F-11D2-BA4B-00A0C93EC93B"
#define PIANO_ESP_SECTOR_BYTES 4096u
#define PIANO_ESP_MAX_LUNS 6u

typedef int (*PianoUfsPartFindFn)(const char *name, uint32_t *lun, uint64_t *first, uint64_t *blocks);
typedef int (*PianoUfsPartReadFn)(uint32_t lun, uint64_t lba, uint32_t blocks, void *dst);

static inline uint32_t pef_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline uint64_t pef_le64(const uint8_t *p)
{
    return (uint64_t)pef_le32(p) | ((uint64_t)pef_le32(p + 4) << 32);
}

static inline int pef_eq(const uint8_t *a, const uint8_t *b, size_t n)
{
    uint8_t diff = 0;
    for (size_t i = 0; i < n; ++i) {
        diff |= (uint8_t)(a[i] ^ b[i]);
    }
    return diff == 0;
}

/* Scan GPT headers across LUN 0..5 for an EFI System Partition Type GUID
 * {C12A7328-F81F-11D2-BA4B-00A0C93EC93B}.
 * Returns 1 if found (*lun, *first, *blocks set), 0 otherwise. */
static inline int piano_find_esp_gpt(
    PianoUfsPartReadFn read_fn,
    void *scratch_4k,
    uint32_t *lun,
    uint64_t *first,
    uint64_t *blocks)
{
    static const uint8_t kEfiPartSig[8] = {'E', 'F', 'I', ' ', 'P', 'A', 'R', 'T'};
    static const uint8_t kEfiSystemGuid[16] = {
        0x28, 0x73, 0x2A, 0xC1, 0x1F, 0xF8, 0xD2, 0x11,
        0xBA, 0x4B, 0x00, 0xA0, 0xC9, 0x3E, 0xC9, 0x3B
    };
    if (!read_fn || !scratch_4k || !lun || !first || !blocks) {
        return 0;
    }
    uint8_t *buf = (uint8_t *)scratch_4k;
    for (uint32_t l = 0; l < PIANO_ESP_MAX_LUNS; ++l) {
        if (!read_fn(l, 1, 1, buf)) {
            continue;
        }
        if (!pef_eq(buf, kEfiPartSig, sizeof kEfiPartSig)) {
            continue;
        }
        const uint64_t entries_lba = pef_le64(buf + 72);
        const uint32_t num_entries = pef_le32(buf + 80);
        const uint32_t entry_size = pef_le32(buf + 84);
        if (entries_lba < 2u || num_entries == 0u || num_entries > 128u ||
            entry_size < 128u || entry_size > PIANO_ESP_SECTOR_BYTES) {
            continue;
        }
        uint64_t cached_lba = ~(uint64_t)0;
        for (uint32_t i = 0; i < num_entries; ++i) {
            const uint64_t byte_off = (uint64_t)i * entry_size;
            const uint64_t lba = entries_lba + byte_off / PIANO_ESP_SECTOR_BYTES;
            const uint32_t off = (uint32_t)(byte_off % PIANO_ESP_SECTOR_BYTES);
            if (off + 128u > PIANO_ESP_SECTOR_BYTES) {
                continue;
            }
            if (lba != cached_lba) {
                if (!read_fn(l, lba, 1, buf)) {
                    break;
                }
                cached_lba = lba;
            }
            const uint8_t *entry = buf + off;
            if (!pef_eq(entry, kEfiSystemGuid, sizeof kEfiSystemGuid)) {
                continue;
            }
            const uint64_t first_lba = pef_le64(entry + 32);
            const uint64_t last_lba = pef_le64(entry + 40);
            if (!first_lba || last_lba < first_lba) {
                continue;
            }
            *lun = l;
            *first = first_lba;
            *blocks = last_lba - first_lba + 1u;
            return 1;
        }
    }
    return 0;
}

/* Locate the ESP partition in canonical order ("macos_esp" -> "esp" -> "sunuefi_esp" -> GPT EFI System GUID).
 * Returns 1 if found, 0 otherwise. matched_label (optional) receives a static string describing the match. */
static inline int piano_find_esp_partition(
    PianoUfsPartFindFn find_fn,
    PianoUfsPartReadFn read_fn,
    void *scratch_4k,
    uint32_t *lun,
    uint64_t *first,
    uint64_t *blocks,
    const char **matched_label)
{
    static const char *const kNames[3] = {
        PIANO_ESP_PART_MACOS,
        PIANO_ESP_PART_DEFAULT,
        PIANO_ESP_PART_ALT
    };
    if (!lun || !first || !blocks) {
        return 0;
    }
    if (find_fn) {
        for (size_t i = 0; i < 3; ++i) {
            if (find_fn(kNames[i], lun, first, blocks)) {
                if (matched_label) {
                    *matched_label = kNames[i];
                }
                return 1;
            }
        }
    }
    if (piano_find_esp_gpt(read_fn, scratch_4k, lun, first, blocks)) {
        if (matched_label) {
            *matched_label = PIANO_ESP_GPT_GUID_STR;
        }
        return 1;
    }
    return 0;
}

#ifdef __cplusplus
}
#endif

#endif
