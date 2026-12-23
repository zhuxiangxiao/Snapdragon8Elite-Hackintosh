// SPDX-License-Identifier: BSD-2-Clause-Patent
// C11 ASan+UBSan cross-compatibility host test against
// reference/onepluspad-2pro-macos/boot/darwin/DarwinBundle.c (-DDARWIN_IDENTITY_HOST_TEST).

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint8_t UINT8;
typedef uint16_t UINT16;
typedef uint32_t UINT32;
typedef uint64_t UINT64;
typedef size_t UINTN;
typedef char CHAR8;
typedef bool BOOLEAN;
typedef void VOID;
#define TRUE true
#define FALSE false

#ifndef DARWIN_IDENTITY_HOST_TEST
#define DARWIN_IDENTITY_HOST_TEST
#endif
#include "DarwinBundle.h"

static unsigned g_checks = 0;

#define CHECK(expr)                                                                    \
    do {                                                                               \
        ++g_checks;                                                                    \
        if (!(expr)) {                                                                 \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr);            \
            exit(1);                                                                   \
        }                                                                              \
    } while (0)

static UINT16 get_le16(const UINT8 *p)
{
    return (UINT16)p[0] | ((UINT16)p[1] << 8);
}

static UINT32 get_le32(const UINT8 *p)
{
    return (UINT32)p[0] | ((UINT32)p[1] << 8) | ((UINT32)p[2] << 16) | ((UINT32)p[3] << 24);
}

static void put_le32(UINT8 *p, UINT32 v)
{
    p[0] = (UINT8)v;
    p[1] = (UINT8)(v >> 8);
    p[2] = (UINT8)(v >> 16);
    p[3] = (UINT8)(v >> 24);
}

static UINT32 crc32_ieee(const UINT8 *d, UINTN n)
{
    UINT32 c = 0xFFFFFFFFU;
    for (UINTN i = 0; i < n; ++i) {
        c ^= d[i];
        for (UINTN b = 0; b < 8U; ++b) {
            c = (c >> 1) ^ (0xEDB88320U & (0U - (c & 1U)));
        }
    }
    return ~c;
}

static const UINT8 kSystemGuid[16] = {
    0x40, 0xA0, 0xDD, 0xD2, 0x77, 0xF8, 0x43, 0x92, 0xB4, 0xA3, 0x1E, 0x73, 0x04, 0x20, 0x65, 0x16
};
static const UINT8 kAppleGuid[16] = {
    0x7C, 0x43, 0x61, 0x10, 0xAB, 0x2A, 0x4B, 0xBB, 0xA8, 0x80, 0xFE, 0x41, 0x99, 0x5C, 0x9F, 0x82
};
static const UINT8 kEfiGlobalGuid[16] = {
    0x4D, 0x1E, 0xDE, 0x05, 0x38, 0xC7, 0x4A, 0x6A, 0x9C, 0xC6, 0x4B, 0xCC, 0xA8, 0xB3, 0x8C, 0x14
};

static void build_v3_nvram(UINT8 *nv, UINT32 sz, UINT32 sys_sz, UINT32 com_sz)
{
    CHECK(sz >= 24U && com_sz >= 24U && sys_sz + com_sz == sz);
    memset(nv, 0xFF, sz);
    memset(nv, 0, 24);
    put_le32(nv + 0U, 0x4E565633U); // 'NVV3'
    put_le32(nv + 4U, sz);
    put_le32(nv + 8U, 1U);
    nv[14] = 1U;
    put_le32(nv + 16U, sys_sz);
    put_le32(nv + 20U, com_sz);
}

static const UINT8 *v3_find_var(const UINT8 *nv, UINTN sz, const UINT8 guid[16], const char *name,
                                UINTN *out_len, UINTN *out_count, bool *out_in_system,
                                UINTN *out_sys_used, UINTN *out_com_used)
{
    CHECK(sz >= 24U);
    CHECK(get_le32(nv + 0U) == 0x4E565633U);
    CHECK(get_le32(nv + 4U) == (UINT32)sz);
    CHECK(nv[14] == 1U);
    UINT32 sys_cap = get_le32(nv + 16U);
    UINT32 com_raw = get_le32(nv + 20U);
    CHECK(com_raw >= 24U && (UINT64)sys_cap + (UINT64)com_raw == (UINT64)sz);
    UINT32 com_cap = com_raw - 24U;

    UINTN off = 24U, sys_used = 0, com_used = 0, count = 0;
    const UINT8 *found_data = NULL;
    UINTN found_len = 0;
    bool found_sys = false;
    UINTN target_nlen = strlen(name) + 1U;

    while (off + 36U < sz) {
        bool all_clear = true;
        for (UINTN i = 0; i < 36U; ++i) {
            if (nv[off + i] != 0x00U && nv[off + i] != 0xFFU) {
                all_clear = false;
                break;
            }
        }
        if (all_clear) break;

        CHECK(get_le16(nv + off + 0U) == 0x55AAU);
        CHECK(nv[off + 2U] == 0x7FU);
        UINT32 nsz = get_le32(nv + off + 8U);
        UINT32 dsz = get_le32(nv + off + 12U);
        CHECK(nsz >= 2U && nsz <= sz - off - 36U && dsz <= sz - off - 36U - nsz);
        const UINT8 *vname = nv + off + 36U;
        CHECK(vname[nsz - 1U] == '\0');
        CHECK(strlen((const char *)vname) + 1U == nsz);
        const UINT8 *vdata = vname + nsz;
        CHECK(get_le32(nv + off + 32U) == crc32_ieee(vdata, dsz));

        bool in_sys = (sys_cap != 0U) && memcmp(nv + off + 16U, kSystemGuid, 16U) == 0;
        UINTN vlen = 36U + nsz + dsz;
        if (in_sys) {
            sys_used += vlen;
            CHECK(sys_used <= sys_cap);
        } else {
            com_used += vlen;
            CHECK(com_used <= com_cap);
        }

        if (memcmp(nv + off + 16U, guid, 16U) == 0 && nsz == target_nlen && memcmp(vname, name, nsz) == 0) {
            ++count;
            found_data = vdata;
            found_len = dsz;
            found_sys = in_sys;
        }
        off += vlen;
    }
    for (UINTN i = off; i < sz; ++i) {
        CHECK(nv[i] == 0xFFU);
    }

    if (out_len) *out_len = found_len;
    if (out_count) *out_count = count;
    if (out_in_system) *out_in_system = found_sys;
    if (out_sys_used) *out_sys_used = sys_used;
    if (out_com_used) *out_com_used = com_used;
    return found_data;
}

static void pack_v2(UINT8 out[64], const UINT8 ecid[8], const UINT8 mac[6], const char *serial, const char *mlb)
{
    memset(out, 0, 64);
    memcpy(out, "DRID", 4);
    out[4] = 2U;
    memcpy(out + 8, ecid, 8);
    memcpy(out + 16, mac, 6);
    memcpy(out + 28, serial, 10);
    memcpy(out + 38, mlb, 17);
    put_le32(out + 60, crc32_ieee(out, 60));
}

static void test_drid_v2_vectors(void)
{
    const UINT8 ecid[8] = {0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88};
    const UINT8 mac[6] = {0x02, 0xA1, 0xB2, 0xC3, 0xD4, 0xE5};
    const char *serial = "C02PIAN0M3";
    const char *mlb = "C02PIAN0M3MLB1234";

    UINT8 v2[64];
    pack_v2(v2, ecid, mac, serial, mlb);

    DEVICE_IDENTITY id;
    CHECK(darwin_identity_parse(v2, sizeof(v2), &id) == NULL);
    CHECK(id.Present);
    CHECK(memcmp(id.Ecid, ecid, 8) == 0);
    CHECK(memcmp(id.WifiMac, mac, 6) == 0);
    CHECK(strcmp(id.Serial, serial) == 0);
    CHECK(strcmp(id.Mlb, mlb) == 0);

    // Every single bit-flip across all 64 bytes must be rejected cleanly.
    for (UINTN i = 0; i < sizeof(v2); ++i) {
        UINT8 bad[64];
        memcpy(bad, v2, sizeof(v2));
        bad[i] ^= 0x01U;
        CHECK(darwin_identity_parse(bad, sizeof(bad), &id) != NULL);
        CHECK(!id.Present);
    }

    UINT8 bad[64];
    memcpy(bad, v2, 64); bad[4] = 1U; put_le32(bad + 60, crc32_ieee(bad, 60));
    CHECK(strcmp(darwin_identity_parse(bad, 64, &id), "format") == 0);

    memcpy(bad, v2, 64); bad[22] = 1U; put_le32(bad + 60, crc32_ieee(bad, 60));
    CHECK(strcmp(darwin_identity_parse(bad, 64, &id), "format") == 0);

    memcpy(bad, v2, 64); bad[55] = 1U; put_le32(bad + 60, crc32_ieee(bad, 60));
    CHECK(strcmp(darwin_identity_parse(bad, 64, &id), "format") == 0);

    memcpy(bad, v2, 64); memset(bad + 8, 0, 8); put_le32(bad + 60, crc32_ieee(bad, 60));
    CHECK(strcmp(darwin_identity_parse(bad, 64, &id), "ECID") == 0);

    memcpy(bad, v2, 64); bad[16] |= 1U; put_le32(bad + 60, crc32_ieee(bad, 60));
    CHECK(strcmp(darwin_identity_parse(bad, 64, &id), "MAC") == 0);

    memcpy(bad, v2, 64); bad[28] = 'a'; put_le32(bad + 60, crc32_ieee(bad, 60));
    CHECK(strcmp(darwin_identity_parse(bad, 64, &id), "serial") == 0);

    memcpy(bad, v2, 64); bad[38] = '-'; put_le32(bad + 60, crc32_ieee(bad, 60));
    CHECK(strcmp(darwin_identity_parse(bad, 64, &id), "MLB") == 0);
}

static void test_v3_nvram_roundtrip(void)
{
    UINT8 *nv = malloc(65536U);
    CHECK(nv != NULL);
    build_v3_nvram(nv, 65536U, 0x4000U, 0xC000U);

    const char *mlb = "C02PIAN0M3MLB1234";
    const UINT8 rom[6] = {0x02, 0xA1, 0xB2, 0xC3, 0xD4, 0xE5};
    const char *boot_args = "keepsysms=1 debug=0x144";
    const UINT8 bl[4] = {0x01, 0x00, 0xFF, 0x42};

    CHECK(darwin_nvram_set_var(nv, 65536U, "4D1EDE05-38C7-4A6A-9CC6-4BCCA8B38C14:MLB",
                               (const UINT8 *)mlb, 17U));
    CHECK(darwin_nvram_set_var(nv, 65536U, "4D1EDE05-38C7-4A6A-9CC6-4BCCA8B38C14:ROM",
                               rom, sizeof(rom)));
    CHECK(darwin_nvram_set_var(nv, 65536U, "boot-args",
                               (const UINT8 *)boot_args, strlen(boot_args)));
    CHECK(darwin_nvram_set_var(nv, 65536U, "backlight-level", bl, sizeof(bl)));

    UINTN len = 0, count = 0;
    bool in_sys = false;
    const UINT8 *got = v3_find_var(nv, 65536U, kEfiGlobalGuid, "MLB", &len, &count, &in_sys, NULL, NULL);
    CHECK(got && count == 1U && !in_sys && len == 17U && memcmp(got, mlb, 17U) == 0);

    got = v3_find_var(nv, 65536U, kEfiGlobalGuid, "ROM", &len, &count, &in_sys, NULL, NULL);
    CHECK(got && count == 1U && !in_sys && len == 6U && memcmp(got, rom, 6U) == 0);

    got = v3_find_var(nv, 65536U, kSystemGuid, "boot-args", &len, &count, &in_sys, NULL, NULL);
    CHECK(got && count == 1U && in_sys && len == strlen(boot_args) && memcmp(got, boot_args, len) == 0);

    got = v3_find_var(nv, 65536U, kAppleGuid, "backlight-level", &len, &count, &in_sys, NULL, NULL);
    CHECK(got && count == 1U && !in_sys && len == sizeof(bl) && memcmp(got, bl, sizeof(bl)) == 0);

    // Grow, shrink, idempotent replace, and invalid CRC rejection.
    const char *mlb2 = "C0299999999999999EXTRA";
    CHECK(darwin_nvram_set_var(nv, 65536U, "4d1ede05-38c7-4a6a-9cc6-4bcca8b38c14:MLB",
                               (const UINT8 *)mlb2, strlen(mlb2)));
    got = v3_find_var(nv, 65536U, kEfiGlobalGuid, "MLB", &len, &count, &in_sys, NULL, NULL);
    CHECK(got && count == 1U && len == strlen(mlb2) && memcmp(got, mlb2, len) == 0);

    CHECK(darwin_nvram_set_var(nv, 65536U, "4D1EDE05-38C7-4A6A-9CC6-4BCCA8B38C14:MLB",
                               (const UINT8 *)mlb, 17U));
    got = v3_find_var(nv, 65536U, kEfiGlobalGuid, "MLB", &len, &count, &in_sys, NULL, NULL);
    CHECK(got && count == 1U && len == 17U && memcmp(got, mlb, 17U) == 0);

    UINT8 *snap = malloc(65536U);
    CHECK(snap != NULL);
    memcpy(snap, nv, 65536U);
    nv[65500] = 0x00U; // corrupt 0xFF tail
    CHECK(!darwin_nvram_set_var(nv, 65536U, "test", (const UINT8 *)"1", 1U));
    nv[65500] = 0xFFU;
    CHECK(memcmp(snap, nv, 65536U) == 0);

    free(snap);
    free(nv);
}

static UINTN append_adt_prop(UINT8 *buf, UINTN off, const char *key, const void *val, UINTN vlen)
{
    UINTN pad = (vlen + 3U) & ~(UINTN)3U;
    memset(buf + off, 0, 36U + pad);
    memcpy(buf + off, key, strlen(key));
    put_le32(buf + off + 32U, (UINT32)vlen);
    if (vlen) memcpy(buf + off + 36U, val, vlen);
    return off + 36U + pad;
}

static void test_adt_root_props(void)
{
    UINT8 tree[512];
    memset(tree, 0, sizeof(tree));
    UINTN off = 0;
    put_le32(tree + off, 2); put_le32(tree + off + 4, 1); off += 8;
    off = append_adt_prop(tree, off, "name", "device-tree", 12);
    off = append_adt_prop(tree, off, "serial-number", "DVMPIANO001", 12);
    put_le32(tree + off, 1); put_le32(tree + off + 4, 0); off += 8;
    off = append_adt_prop(tree, off, "name", "chosen", 7);

    UINTN tlen = off, cap = sizeof(tree);
    CHECK(darwin_adt_set_root_property(tree, &tlen, cap, "serial-number", (const UINT8 *)"C02PIAN0M3", 11U));
    CHECK(darwin_adt_set_root_property(tree, &tlen, cap, "mlb-serial-number", (const UINT8 *)"C02PIAN0M3MLB1234", 18U));
    CHECK(get_le32(tree) == 3U);
}

static UINT8 *read_file_exact(const char *path, UINTN *out_len)
{
    FILE *fp = fopen(path, "rb");
    CHECK(fp != NULL);
    CHECK(fseek(fp, 0, SEEK_END) == 0);
    long sz = ftell(fp);
    CHECK(sz > 0);
    CHECK(fseek(fp, 0, SEEK_SET) == 0);
    UINT8 *buf = malloc((UINTN)sz);
    CHECK(buf != NULL);
    CHECK(fread(buf, 1, (UINTN)sz, fp) == (UINTN)sz);
    fclose(fp);
    *out_len = (UINTN)sz;
    return buf;
}

static void parse_hex_bytes(const char *hex, UINT8 *out, UINTN len)
{
    CHECK(strlen(hex) == len * 2U);
    for (UINTN i = 0; i < len; ++i) {
        unsigned byte = 0;
        CHECK(sscanf(hex + i * 2U, "%2x", &byte) == 1);
        out[i] = (UINT8)byte;
    }
}

static void test_cross_python_artifacts(int argc, char **argv)
{
    CHECK(argc == 9);
    const char *id_path = argv[2];
    const char *v3_empty_path = argv[3];
    const char *v3_exp_path = argv[4];
    const char *ecid_u64_hex = argv[5];
    const char *mac_hex = argv[6];
    const char *serial = argv[7];
    const char *mlb = argv[8];

    UINTN id_len = 0;
    UINT8 *id_blob = read_file_exact(id_path, &id_len);
    DEVICE_IDENTITY id;
    CHECK(darwin_identity_parse(id_blob, id_len, &id) == NULL);
    CHECK(id.Present);

    UINT64 ecid_u64 = 0;
    CHECK(sscanf(ecid_u64_hex, "%llx", (unsigned long long *)&ecid_u64) == 1);
    UINT8 expected_ecid[8];
    for (unsigned i = 0; i < 8U; ++i) {
        expected_ecid[i] = (UINT8)((ecid_u64 >> (i * 8U)) & 0xFFU);
    }
    UINT8 expected_mac[6];
    parse_hex_bytes(mac_hex, expected_mac, 6U);

    CHECK(memcmp(id.Ecid, expected_ecid, 8U) == 0);
    CHECK(memcmp(id.WifiMac, expected_mac, 6U) == 0);
    CHECK(strcmp(id.Serial, serial) == 0);
    CHECK(strcmp(id.Mlb, mlb) == 0);

    UINTN empty_len = 0, exp_len = 0;
    UINT8 *nv = read_file_exact(v3_empty_path, &empty_len);
    UINT8 *nv_exp = read_file_exact(v3_exp_path, &exp_len);
    CHECK(empty_len == exp_len);

    CHECK(darwin_nvram_set_var(nv, empty_len, "4D1EDE05-38C7-4A6A-9CC6-4BCCA8B38C14:MLB",
                               (const UINT8 *)id.Mlb, strlen(id.Mlb)));
    CHECK(darwin_nvram_set_var(nv, empty_len, "4D1EDE05-38C7-4A6A-9CC6-4BCCA8B38C14:ROM",
                               id.WifiMac, DARWIN_ROM_LEN));
    CHECK(memcmp(nv, nv_exp, exp_len) == 0);

    UINTN vlen = 0, vcnt = 0;
    bool in_sys = false;
    const UINT8 *got_mlb = v3_find_var(nv, empty_len, kEfiGlobalGuid, "MLB", &vlen, &vcnt, &in_sys, NULL, NULL);
    CHECK(got_mlb && vcnt == 1U && !in_sys && vlen == DARWIN_MLB_LEN && memcmp(got_mlb, id.Mlb, DARWIN_MLB_LEN) == 0);
    const UINT8 *got_rom = v3_find_var(nv, empty_len, kEfiGlobalGuid, "ROM", &vlen, &vcnt, &in_sys, NULL, NULL);
    CHECK(got_rom && vcnt == 1U && !in_sys && vlen == DARWIN_ROM_LEN && memcmp(got_rom, id.WifiMac, DARWIN_ROM_LEN) == 0);

    free(id_blob);
    free(nv);
    free(nv_exp);
}

int main(int argc, char **argv)
{
    test_drid_v2_vectors();
    test_v3_nvram_roundtrip();
    test_adt_root_props();
    if (argc > 1 && strcmp(argv[1], "--cross") == 0) {
        test_cross_python_artifacts(argc, argv);
        printf("identity_v2_nvram_host: PASS checks=%u cross=byte-identical\n", g_checks);
        return 0;
    }
    printf("identity_v2_nvram_host: PASS checks=%u\n", g_checks);
    return 0;
}
