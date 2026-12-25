// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit test for NMV2YCbCrParams.h (pure C++, no Metal/IOSurface):
// the Apple-private YCbCr format table, classification flags, unorm
// scales, and the pre-collapsed BT.601/709/2020 full/limited matrices,
// simulated through the embedded MSL math (rgb = dot(row, yuv) + w).
// Runs on the Debian build chain; prints "test_ycbcr_params: passed".
#include "../NMV2YCbCrParams.h"

#include <cmath>
#include <cstdio>
#include <initializer_list>

namespace {

int gFailures = 0;

void check(bool ok, const char *what) {
    if (!ok) {
        std::printf("FAIL: %s\n", what);
        ++gFailures;
    }
}

void checkNear(double got, double want, double tol, const char *what) {
    if (!(std::fabs(got - want) <= tol)) {
        std::printf("FAIL: %s (got %.9f want %.9f)\n", what, got, want);
        ++gFailures;
    }
}

// Simulate the MSL fragment math for one output component: the texture
// sampler yields unorm values (8-bit: value/255; P010 10-bit stored as
// value<<6 in 16-bit: value*64/65535), then params.scales normalizes to
// value/top (top = 255 or 1023), then row dot + w.
double simComponent(const NMV2YCbCr2PParams &p, const float row[4],
                    double ySampled, double cbSampled, double crSampled) {
    const double y = ySampled * p.scales[0];
    const double cb = cbSampled * p.scales[1];
    const double cr = crSampled * p.scales[1];
    return (double)row[0] * y + (double)row[1] * cb + (double)row[2] * cr +
           (double)row[3];
}

void simGray8(const NMV2YCbCr2PParams &p, int yVal, double out[3]) {
    out[0] = simComponent(p, p.row0, yVal / 255.0, 128.0 / 255.0, 128.0 / 255.0);
    out[1] = simComponent(p, p.row1, yVal / 255.0, 128.0 / 255.0, 128.0 / 255.0);
    out[2] = simComponent(p, p.row2, yVal / 255.0, 128.0 / 255.0, 128.0 / 255.0);
}

void simGray10(const NMV2YCbCr2PParams &p, int yVal, double out[3]) {
    // P010 packs 10-bit codes as value<<6 in 16-bit planes; unorm sampling
    // yields value*64/65535, and scales (65535/65472) recover value/1023.
    const double yS = (yVal * 64.0) / 65535.0;
    const double cS = (512.0 * 64.0) / 65535.0;
    out[0] = simComponent(p, p.row0, yS, cS, cS);
    out[1] = simComponent(p, p.row1, yS, cS, cS);
    out[2] = simComponent(p, p.row2, yS, cS, cS);
}

void checkGrayTriple(const double out[3], const char *what) {
    checkNear(out[0], 0.0, 1e-4, what);
    checkNear(out[1], 0.0, 1e-4, what);
    checkNear(out[2], 0.0, 1e-4, what);
}

void checkWhiteTriple(const double out[3], const char *what) {
    checkNear(out[0], 1.0, 1e-4, what);
    checkNear(out[1], 1.0, 1e-4, what);
    checkNear(out[2], 1.0, 1e-4, what);
}

} // namespace

int main(void) {
    const double kTol = 1e-4;

    // 1. Table membership: the claimed IDs, and non-claimed IDs inside the
    //    500..545 span fall through.
    const uint64_t claimed[] = {500, 502, 503, 505, 506, 507,
                                520, 521, 522, 523,
                                540, 541, 542, 543, 544, 545};
    for (uint64_t f : claimed) {
        check(nm_v2_ycbcr_2p_is_format(f), "claimed id is_format");
    }
    const uint64_t unclaimed[] = {499, 501, 504, 508, 519, 524, 539, 546};
    for (uint64_t f : unclaimed) {
        check(!nm_v2_ycbcr_2p_is_format(f), "unclaimed id is_format");
    }

    // 2. Classification bits.
    for (uint64_t f : {505u, 506u, 507u, 545u}) {
        check(nm_v2_ycbcr_2p_is_10bit(f), "10-bit id");
    }
    for (uint64_t f : {500u, 502u, 503u, 520u, 523u, 540u, 544u}) {
        check(!nm_v2_ycbcr_2p_is_10bit(f), "8-bit id not 10-bit");
    }
    for (uint64_t f : {520u, 521u, 522u, 523u}) {
        check(nm_v2_ycbcr_2p_is_srgb(f), "srgb family id");
    }
    check(!nm_v2_ycbcr_2p_is_srgb(500), "non-srgb id");
    for (uint64_t f : {540u, 541u, 542u, 543u, 544u, 545u}) {
        check(nm_v2_ycbcr_2p_is_raw(f), "raw code id");
    }
    check(!nm_v2_ycbcr_2p_is_raw(503), "non-raw id");

    // 3. Flags and scales per class.
    NMV2YCbCr2PParams p{};
    check(nm_v2_ycbcr_2p_fill_params(500, NMV2_YCBCR_MATRIX_709,
                                     NMV2_YCBCR_RANGE_LIMITED, &p),
          "fill 8-bit");
    check(p.flags == 0u, "8-bit plain flags");
    checkNear(p.scales[0], 1.0, 0.0, "8-bit scale y");
    checkNear(p.scales[1], 1.0, 0.0, "8-bit scale uv");

    check(nm_v2_ycbcr_2p_fill_params(521, NMV2_YCBCR_MATRIX_709,
                                     NMV2_YCBCR_RANGE_LIMITED, &p),
          "fill srgb");
    check(p.flags == NMV2_YCBCR2P_FLAG_SRGB, "srgb flags bit1");

    for (uint64_t f : {540u, 541u, 542u, 543u, 544u}) {
        check(nm_v2_ycbcr_2p_fill_params(f, NMV2_YCBCR_MATRIX_709,
                                         NMV2_YCBCR_RANGE_LIMITED, &p),
              "fill raw 8-bit");
        check(p.flags == NMV2_YCBCR2P_FLAG_RAW, "raw flags bit0");
        checkNear(p.scales[0], 1.0, 0.0, "raw 8-bit scale");
    }
    // 545 is raw AND 10-bit: scales recover value/1023 from P010 packing.
    check(nm_v2_ycbcr_2p_fill_params(545, NMV2_YCBCR_MATRIX_709,
                                     NMV2_YCBCR_RANGE_LIMITED, &p),
          "fill raw 10-bit");
    check(p.flags == NMV2_YCBCR2P_FLAG_RAW, "raw 545 flags");
    check(nm_v2_ycbcr_2p_is_10bit(545), "545 is 10-bit");
    checkNear(p.scales[0], (float)(65535.0 / 65472.0), 0.0, "10-bit scale y");
    checkNear(p.scales[1], (float)(65535.0 / 65472.0), 0.0, "10-bit scale uv");
    for (uint64_t f : {505u, 506u, 507u}) {
        check(nm_v2_ycbcr_2p_fill_params(f, NMV2_YCBCR_MATRIX_709,
                                         NMV2_YCBCR_RANGE_LIMITED, &p),
              "fill 10-bit");
        checkNear(p.scales[0], (float)(65535.0 / 65472.0), 0.0, "10-bit scale y");
    }

    // 4. Gray anchors, limited range, 8-bit, every matrix:
    //    (16,128,128) -> (0,0,0) and (235,128,128) -> (1,1,1).
    struct { NMV2YCbCrMatrix m; const char *name; } matrices[] = {
        {NMV2_YCBCR_MATRIX_601, "601"},
        {NMV2_YCBCR_MATRIX_709, "709"},
        {NMV2_YCBCR_MATRIX_2020, "2020"},
    };
    for (const auto &mi : matrices) {
        check(nm_v2_ycbcr_2p_fill_params(500, mi.m, NMV2_YCBCR_RANGE_LIMITED, &p),
              "fill limited");
        double out[3];
        simGray8(p, 16, out);
        char what[96];
        std::snprintf(what, sizeof(what), "limited black %s", mi.name);
        checkGrayTriple(out, what);
        simGray8(p, 235, out);
        std::snprintf(what, sizeof(what), "limited white %s", mi.name);
        checkWhiteTriple(out, what);
    }

    // 5. Gray anchors, full range, 8-bit: (0,128,128) -> (0,0,0),
    //    (255,128,128) -> (1,1,1).
    for (const auto &mi : matrices) {
        check(nm_v2_ycbcr_2p_fill_params(503, mi.m, NMV2_YCBCR_RANGE_FULL, &p),
              "fill full");
        double out[3];
        char what[96];
        simGray8(p, 0, out);
        std::snprintf(what, sizeof(what), "full black %s", mi.name);
        checkGrayTriple(out, what);
        simGray8(p, 255, out);
        std::snprintf(what, sizeof(what), "full white %s", mi.name);
        checkWhiteTriple(out, what);
    }

    // 6. 10-bit P010 anchors through the 65535/65472 scaling path:
    //    limited (64,512,512) -> (0,0,0), (940,512,512) -> (1,1,1);
    //    full (0,512,512) -> (0,0,0), (1023,512,512) -> (1,1,1).
    for (const auto &mi : matrices) {
        check(nm_v2_ycbcr_2p_fill_params(505, mi.m, NMV2_YCBCR_RANGE_LIMITED, &p),
              "fill 10-bit limited");
        double out[3];
        char what[96];
        simGray10(p, 64, out);
        std::snprintf(what, sizeof(what), "10-bit limited black %s", mi.name);
        checkGrayTriple(out, what);
        simGray10(p, 940, out);
        std::snprintf(what, sizeof(what), "10-bit limited white %s", mi.name);
        checkWhiteTriple(out, what);

        check(nm_v2_ycbcr_2p_fill_params(507, mi.m, NMV2_YCBCR_RANGE_FULL, &p),
              "fill 10-bit full");
        simGray10(p, 0, out);
        std::snprintf(what, sizeof(what), "10-bit full black %s", mi.name);
        checkGrayTriple(out, what);
        simGray10(p, 1023, out);
        std::snprintf(what, sizeof(what), "10-bit full white %s", mi.name);
        checkWhiteTriple(out, what);
    }

    // 7. Row structure and bias identity (w = -dot(row.xyz, yuvBias)) for
    //    a known coefficient set: 709 limited 8-bit.
    check(nm_v2_ycbcr_2p_fill_params(502, NMV2_YCBCR_MATRIX_709,
                                     NMV2_YCBCR_RANGE_LIMITED, &p),
          "fill coefficient check");
    const double yScale = 255.0 / 219.0;
    const double cScale = 255.0 / 224.0;
    const double yOff = 16.0 / 255.0;
    const double cMid = 128.0 / 255.0;
    checkNear(p.row0[0], yScale, kTol, "row0 y weight");
    checkNear(p.row0[1], 0.0, kTol, "row0 cb weight");
    checkNear(p.row0[2], 2.0 * (1.0 - 0.2126) * cScale, kTol, "row0 cr weight");
    checkNear(p.row0[3], -(yScale * yOff + p.row0[2] * cMid), kTol, "row0 bias");
    checkNear(p.row2[1], 2.0 * (1.0 - 0.0722) * cScale, kTol, "row2 cb weight");
    checkNear(p.row2[2], 0.0, kTol, "row2 cr weight");
    // G row: negative chroma weights, magnitudes per ITU-R BT.709 section 2.3.
    const double kg = 1.0 - 0.2126 - 0.0722;
    check(p.row1[1] < 0.0 && p.row1[2] < 0.0, "row1 signs");
    checkNear(p.row1[1], -2.0 * (1.0 - 0.0722) * 0.0722 / kg * cScale, kTol,
              "row1 cb weight");
    checkNear(p.row1[2], -2.0 * (1.0 - 0.2126) * 0.2126 / kg * cScale, kTol,
              "row1 cr weight");

    // 8. Outside-table formats are rejected by fill_params.
    check(!nm_v2_ycbcr_2p_fill_params(501, NMV2_YCBCR_MATRIX_709,
                                      NMV2_YCBCR_RANGE_LIMITED, &p),
          "unclaimed fill rejected");
    check(!nm_v2_ycbcr_2p_fill_params(80, NMV2_YCBCR_MATRIX_709,
                                      NMV2_YCBCR_RANGE_LIMITED, &p),
          "rgba8 fill rejected");

    // 9. Regression: BT.709 limited 10-bit (P010, format 505) double-conversion / uncentered
    //    UV produces a bright green cast (G dominates while R and B go negative).
    //    Hardware bi-planar bindBiPlanarYCbCr handles 500..505 directly unless NM_V2_YCBCR_CONVERT=1.
    {
        NMV2YCbCr2PParams p709{};
        check(nm_v2_ycbcr_2p_fill_params(505, NMV2_YCBCR_MATRIX_709,
                                         NMV2_YCBCR_RANGE_LIMITED, &p709),
              "fill 10-bit BT.709 limited regression");
        double once[3];
        simGray10(p709, 512, once);
        checkNear(once[0], once[1], 1e-4, "single BT.709 10-bit gray R==G");
        checkNear(once[1], once[2], 1e-4, "single BT.709 10-bit gray G==B");
        const double badR = simComponent(p709, p709.row0, once[0], 0.0, 0.0);
        const double badG = simComponent(p709, p709.row1, once[1], 0.0, 0.0);
        const double badB = simComponent(p709, p709.row2, once[2], 0.0, 0.0);
        check(badG > 0.85 && badR < 0.0 && badB < 0.0 && (badG - badR) > 1.2 && (badG - badB) > 1.4,
              "BT.709 limited 10-bit uncentered UV signature produces green cast");
    }

    if (gFailures != 0) {
        std::printf("test_ycbcr_params: %d failure(s)\n", gFailures);
        return 1;
    }
    std::puts("test_ycbcr_params: passed");
    return 0;
}