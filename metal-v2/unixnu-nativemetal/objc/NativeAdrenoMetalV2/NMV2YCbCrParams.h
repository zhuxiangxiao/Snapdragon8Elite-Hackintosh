/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Pure-C/C++ YCbCr-to-RGB parameter generation shared by the
 * NativeAdrenoMetalV2 IOSurface converter and its host unit test — one
 * source of truth for the Apple-private YCbCr MTLPixelFormat table
 * (500..545), bit-depth classification, per-plane unorm scales, and the
 * BT.601/709/2020 full/limited-range matrices pre-collapsed into the
 * embedded MSL row layout (rgb = dot(row.xyz, yuv) + row.w, with
 * w = -dot(row.xyz, yuvBias), yuvBias = (yOff, cMid, cMid)).
 * No Metal, no IOSurface, no platform headers beyond stdint/stdbool. */
#ifndef NMV2_YCBCR_PARAMS_H
#define NMV2_YCBCR_PARAMS_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Mirrors the embedded MSL struct NMYCbCr2PParams (64 bytes):
 * row{0,1,2} = R/G/B weight rows over (Y, Cb, Cr) with the bias folded
 * into .w; scales = per-plane MSB unorm multipliers (1.0 for 8-bit,
 * 65535.0/65472.0 for 10-bit P010-family planes, where 65472 = 64*1023
 * converts the unorm-sampled value*64/65535 back to value/1023);
 * flags bit0 = raw code pass-through (R=Cr, G=Y, B=Cb), bit1 = sRGB EOTF. */
typedef struct {
    float row0[4];
    float row1[4];
    float row2[4];
    float scales[2];
    uint32_t flags;
    uint32_t pad;
} NMV2YCbCr2PParams;

#define NMV2_YCBCR2P_FLAG_RAW  1u
#define NMV2_YCBCR2P_FLAG_SRGB 2u

typedef enum {
    NMV2_YCBCR_MATRIX_601 = 0,
    NMV2_YCBCR_MATRIX_709 = 1,
    NMV2_YCBCR_MATRIX_2020 = 2,
} NMV2YCbCrMatrix;

typedef enum {
    NMV2_YCBCR_RANGE_FULL = 0,
    NMV2_YCBCR_RANGE_LIMITED = 1,
} NMV2YCbCrRange;

/* The converter claims exactly these Apple-private YCbCr IDs within the
 * 500..545 span: 8-bit 500/502/503 plus the sRGB family 520..523; 10-bit
 * 505/506/507; raw codes 540..545 (545 is 10-bit). IDs outside the table
 * (including other values in 500..545) are not claimed and fall through
 * to the caller's original path. */
static inline bool nm_v2_ycbcr_2p_is_format(uint64_t mtlFormat) {
    switch (mtlFormat) {
        case 500: case 502: case 503:             /* 8-bit 4:2:0 / 4:2:2 / 4:4:4 */
        case 505: case 506: case 507:             /* 10-bit P010 family          */
        case 520: case 521: case 522: case 523:   /* 8-bit sRGB family           */
        case 540: case 541: case 542: case 543: case 544: case 545: /* raw codes */
            return true;
        default:
            return false;
    }
}

static inline bool nm_v2_ycbcr_2p_is_10bit(uint64_t mtlFormat) {
    return mtlFormat == 505u || mtlFormat == 506u || mtlFormat == 507u ||
           mtlFormat == 545u;
}

static inline bool nm_v2_ycbcr_2p_is_srgb(uint64_t mtlFormat) {
    return mtlFormat >= 520u && mtlFormat <= 523u;
}

static inline bool nm_v2_ycbcr_2p_is_raw(uint64_t mtlFormat) {
    return mtlFormat >= 540u && mtlFormat <= 545u;
}

/* Fill `out` for `mtlFormat` (must satisfy nm_v2_ycbcr_2p_is_format):
 * scales, flags, and — for non-raw formats — the pre-collapsed matrix rows.
 * Raw formats zero the rows (the MSL passes codes through per flags bit0).
 * Returns false only for a format outside the table. Coefficients follow
 * ITU-R BT.709 section 2.3: R = Y' + 2(1-Kr)Cr', G = Y' -
 * 2(1-Kb)(Kb/Kg)Cb' - 2(1-Kr)(Kr/Kg)Cr', B = Y' + 2(1-Kb)Cb', applied to
 * the range-normalized Y'/Cb'/Cr' (limited: Y*255/219-16/219 or
 * Y*1023/876-64/876, C*255/224 or C*1023/896; full: center-only). */
static inline bool nm_v2_ycbcr_2p_fill_params(uint64_t mtlFormat,
                                              NMV2YCbCrMatrix matrix,
                                              NMV2YCbCrRange range,
                                              NMV2YCbCr2PParams *out) {
    if (!out || !nm_v2_ycbcr_2p_is_format(mtlFormat)) return false;
    const bool is10 = nm_v2_ycbcr_2p_is_10bit(mtlFormat);
    const bool isRaw = nm_v2_ycbcr_2p_is_raw(mtlFormat);
    const bool isSrgb = nm_v2_ycbcr_2p_is_srgb(mtlFormat);

    out->flags = (isRaw ? NMV2_YCBCR2P_FLAG_RAW : 0u) |
                (isSrgb ? NMV2_YCBCR2P_FLAG_SRGB : 0u);
    out->pad = 0u;
    const double s10 = 65535.0 / 65472.0; /* 65472 = 64 * 1023 */
    const float scale = (float)(is10 ? s10 : 1.0);
    out->scales[0] = scale;
    out->scales[1] = scale;

    if (isRaw) {
        for (int r = 0; r < 3; ++r) {
            out->row0[r] = out->row1[r] = out->row2[r] = 0.0f;
        }
        out->row0[3] = out->row1[3] = out->row2[3] = 0.0f;
        return true;
    }

    double kr, kb;
    switch (matrix) {
        case NMV2_YCBCR_MATRIX_601:
            kr = 0.299; kb = 0.114; break;
        case NMV2_YCBCR_MATRIX_2020:
            kr = 0.2627; kb = 0.0593; break;
        case NMV2_YCBCR_MATRIX_709:
        default:
            kr = 0.2126; kb = 0.0722; break;
    }
    const double kg = 1.0 - kr - kb;
    const bool full = (range == NMV2_YCBCR_RANGE_FULL);
    const double yOff = full ? 0.0 : (is10 ? (64.0 / 1023.0) : (16.0 / 255.0));
    const double yScale = full ? 1.0 : (is10 ? (1023.0 / 876.0) : (255.0 / 219.0));
    const double cMid = is10 ? (512.0 / 1023.0) : (128.0 / 255.0);
    const double cScale = full ? 1.0 : (is10 ? (1023.0 / 896.0) : (255.0 / 224.0));

    const double aCrR = 2.0 * (1.0 - kr);                 /* Cr -> R */
    const double aCbB = 2.0 * (1.0 - kb);                 /* Cb -> B */
    const double aCbG = 2.0 * (1.0 - kb) * kb / kg;      /* Cb -> G (negated) */
    const double aCrG = 2.0 * (1.0 - kr) * kr / kg;      /* Cr -> G (negated) */

    const double yBiasTerm = yScale * yOff;
    const double cBiasTerm = cScale * cMid;

    out->row0[0] = (float)yScale;
    out->row0[1] = 0.0f;
    out->row0[2] = (float)(aCrR * cScale);
    out->row0[3] = (float)-(yBiasTerm + aCrR * cBiasTerm);

    out->row1[0] = (float)yScale;
    out->row1[1] = (float)(-aCbG * cScale);
    out->row1[2] = (float)(-aCrG * cScale);
    out->row1[3] = (float)(-yBiasTerm + aCbG * cBiasTerm + aCrG * cBiasTerm);

    out->row2[0] = (float)yScale;
    out->row2[1] = (float)(aCbB * cScale);
    out->row2[2] = 0.0f;
    out->row2[3] = (float)-(yBiasTerm + aCbB * cBiasTerm);
    return true;
}

#ifdef __cplusplus
}
#endif

#endif /* NMV2_YCBCR_PARAMS_H */