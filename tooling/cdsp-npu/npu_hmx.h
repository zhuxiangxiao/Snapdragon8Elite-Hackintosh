/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * npu_hmx.h: Clean-room Hexagon v73 (X1E80100 CDSP) HMX & HAP_power_set helpers.
 *
 * References (clean-room specification & MIT-licensed patterns):
 *   - Instruction 32-bit encodings derived from upstream QEMU
 *     target/hexagon/imported/hmx/encode_ext.def & ext.idef.
 *   - HMX FP16/INT8 tile layout and VTCM/HMX lock patterns follow MIT-licensed
 *     ggml-hexagon (llama.cpp) and haozixu/htp-ops-lib:
 *       Copyright (c) 2024-2026 The ggml authors / haozixu (MIT License)
 *   - HAP_power_set type enum (1..13) & 120-byte HAP_power_request_t offsets
 *     verified against fastrpc_shell_unsigned_3 ELF.
 */
#ifndef X1E_NPU_HMX_H
#define X1E_NPU_HMX_H

#include <hexagon_types.h>
#include <stdint.h>
#include <stddef.h>

/* ==================== HAP_power_set ABI (0x78-byte payload) ==================== */

#define X1E_HAP_PWR_SET_MIPS_BW      1u
#define X1E_HAP_PWR_SET_HVX          2u
#define X1E_HAP_PWR_SET_APPTYPE      3u
#define X1E_HAP_PWR_SET_DCVS_V2      7u
#define X1E_HAP_PWR_SET_DCVS_V2_UPD 10u
#define X1E_HAP_PWR_SET_DCVS_V3     12u
#define X1E_HAP_PWR_SET_HMX         13u

#define X1E_HAP_CLIENT_COMPUTE       4u

/* HAP_dcvs_voltage_corner_t */
#define X1E_HAP_VCORNER_DISABLE      0u
#define X1E_HAP_VCORNER_SVS2         1u
#define X1E_HAP_VCORNER_SVS          2u
#define X1E_HAP_VCORNER_SVS_PLUS     3u
#define X1E_HAP_VCORNER_NOM          4u
#define X1E_HAP_VCORNER_NOM_PLUS     5u
#define X1E_HAP_VCORNER_TURBO        6u
#define X1E_HAP_VCORNER_TURBO_PLUS   7u
#define X1E_HAP_VCORNER_TURBO_L2     8u
#define X1E_HAP_VCORNER_TURBO_L3     9u
#define X1E_HAP_VCORNER_MAX          0xFFu

/* HAP_dcvs_v2_option_t */
#define X1E_HAP_DCVS_V2_ADJUST_UP_DOWN 0x01u
#define X1E_HAP_DCVS_V2_ADJUST_ONLY_UP 0x02u
#define X1E_HAP_DCVS_V2_POWER_SAVER    0x04u
#define X1E_HAP_DCVS_V2_PERFORMANCE    0x10u
#define X1E_HAP_DCVS_V2_DUTY_CYCLE     0x20u

/* Verified against fastrpc_shell_unsigned_3: total size = 0x78 (120) bytes, union at +0x08 */
typedef struct __attribute__((packed, aligned(8))) {
    uint32_t type;              /* +0x00 */
    uint32_t pad0;              /* +0x04 */
    union {
        struct __attribute__((packed)) {
            uint8_t power_up;   /* +0x08 */
        } hvx;
        struct __attribute__((packed)) {
            uint32_t apptype;   /* +0x08 */
        } apptype;
        struct __attribute__((packed)) {
            uint8_t power_up;   /* +0x08 */
        } hmx;
        struct __attribute__((packed)) {
            uint8_t  set_dcvs_enable;  /* +0x08 */
            uint8_t  dcvs_enable;      /* +0x09 */
            uint8_t  dcvs_option;      /* +0x0a */
            uint8_t  set_latency;      /* +0x0b */
            uint32_t latency;          /* +0x0c */
            uint8_t  set_core_params;  /* +0x10 */
            uint8_t  pad1[3];          /* +0x11 */
            uint32_t core_min;         /* +0x14 */
            uint32_t core_max;         /* +0x18 */
            uint32_t core_target;      /* +0x1c */
            uint32_t core_reserved;    /* +0x20 */
            uint8_t  set_bus_params;   /* +0x24 */
            uint8_t  pad2[3];          /* +0x25 */
            uint32_t bus_min;          /* +0x28 */
            uint32_t bus_max;          /* +0x2c */
            uint32_t bus_target;       /* +0x30 */
            uint32_t bus_reserved;     /* +0x34 */
            uint8_t  set_duty_cycle;   /* +0x38 */
            uint8_t  pad3[3];          /* +0x39 */
            uint32_t duty_max;         /* +0x3c */
            uint32_t duty_min;         /* +0x40 */
            uint8_t  pad4[16];         /* +0x44 */
            uint8_t  set_sleep_disable;/* +0x54 */
            uint8_t  sleep_disable;    /* +0x55 */
        } dcvs_v3;
        uint8_t raw[112];
    };
} x1e_hap_power_req_t;

_Static_assert(sizeof(x1e_hap_power_req_t) == 120, "HAP_power_request_t must be 0x78 bytes");

/* ==================== Hexagon v73 HMX Instruction Encodings ==================== */
/*
 * In Hexagon little-endian 32-bit instruction encoding:
 *   PP = bits [15:14]: 0b01 (0x4000) = packet continues, 0b11 (0xC000) = packet end.
 * Fixed-register inline asm binds inputs directly to r0/r1/r2/r3 so field s/t bits are known.
 */

static inline void hmx_clracc_f16(void) {
    /* M8_mxclracc_hf: 10100110111-----110-------010011 = 0xA6E0C013 */
    __asm__ volatile(".word 0xA6E0C013\n" ::: "memory");
}

static inline void hmx_clracc_int(void) {
    /* M8_mxclracc: 10100110111-----110-------010001 = 0xA6E0C011 */
    __asm__ volatile(".word 0xA6E0C011\n" ::: "memory");
}

static inline void hmx_set_bias_vtcm(const void *scales_256b_aligned) {
    /* M8_mxmem2_bias (s=r0, PP=11): 0x920003FE | (0<<16) | 0xC000 = 0x9200C3FE */
    register uint32_t r0 __asm__("r0") = (uint32_t)(uintptr_t)scales_256b_aligned;
    __asm__ volatile(".word 0x9200C3FE\n" :: "r"(r0) : "memory");
}

/*
 * FP16 32x32 tile dot-product packet:
 *   { activation.hf = mxmem(r0, r2):deep; weight.hf = mxmem(r1, r2) }
 *   word0 (s=r0, t=r2, PP=01): M8_mxmem_sm_act_hf  = 0x920000E2 | 0x4000 | (2<<8) = 0x920042E2
 *   word1 (s=r1, t=r2, PP=11): M8_mxmem_wei_hf     = 0x920020EF | (1<<16) | 0xC000 | (2<<8) = 0x9201E2EF
 */
static inline void hmx_load_mpy_deep_f16(const void *act_vtcm, const void *wt_vtcm, uint32_t range_bytes_m1) {
    register uint32_t r0 __asm__("r0") = (uint32_t)(uintptr_t)act_vtcm;
    register uint32_t r1 __asm__("r1") = (uint32_t)(uintptr_t)wt_vtcm;
    register uint32_t r2 __asm__("r2") = range_bytes_m1;
    __asm__ volatile(".word 0x920042E2\n\t.word 0x9201E2EF\n"
                     :: "r"(r0), "r"(r1), "r"(r2) : "memory");
}

/* Non-deep variant: M8_mxmem_blk_sm_act_hf (0x920042E4) + M8_mxmem_wei_hf (0x9201E2EF) */
static inline void hmx_load_mpy_blk_f16(const void *act_vtcm, const void *wt_vtcm, uint32_t range_bytes_m1) {
    register uint32_t r0 __asm__("r0") = (uint32_t)(uintptr_t)act_vtcm;
    register uint32_t r1 __asm__("r1") = (uint32_t)(uintptr_t)wt_vtcm;
    register uint32_t r2 __asm__("r2") = range_bytes_m1;
    __asm__ volatile(".word 0x920042E4\n\t.word 0x9201E2EF\n"
                     :: "r"(r0), "r"(r1), "r"(r2) : "memory");
}

/* Store FP16 accumulator to VTCM: mxmem(r0, r1):after.hf = acc (s=r0, t=r1, PP=11) */
static inline void hmx_store_after_f16(void *out_vtcm, uint32_t scale_reg) {
    /* M8_mxcvtr_sat_hf: 0xA6E02004 | 0xC000 | (1<<8) = 0xA6E0E104 */
    register uint32_t r0 __asm__("r0") = (uint32_t)(uintptr_t)out_vtcm;
    register uint32_t r1 __asm__("r1") = scale_reg;
    __asm__ volatile(".word 0xA6E0E104\n" :: "r"(r0), "r"(r1) : "memory");
}

/* Store FP16 accumulator with ReLU clamp: mxmem(r0, r1):after:pos.hf = acc */
static inline void hmx_store_after_pos_f16(void *out_vtcm, uint32_t scale_reg) {
    /* M8_mxcvtr_sat_pos_hf: 0xA6E02009 | 0xC000 | (1<<8) = 0xA6E0E109 */
    register uint32_t r0 __asm__("r0") = (uint32_t)(uintptr_t)out_vtcm;
    register uint32_t r1 __asm__("r1") = scale_reg;
    __asm__ volatile(".word 0xA6E0E109\n" :: "r"(r0), "r"(r1) : "memory");
}

/*
 * INT8 (U8 x S8) HMX packet:
 *   { activation.ub = mxmem(r0, r2):deep; weight.b = mxmem(r1, r3) }
 *   M8_mxmem_sm_act_ub (s=r0, t=r2, PP=01): 0x920000E0 | 0x4000 | (2<<8) = 0x920042E0
 *   M8_mxmem_wei_b     (s=r1, t=r3, PP=11): 0x920020E0 | (1<<16) | 0xC000 | (3<<8) = 0x9201E3E0
 */
static inline void hmx_load_mpy_deep_u8_s8_sm(const void *act_vtcm, uint32_t act_rt,
                                              const void *wt_vtcm, uint32_t wt_rt) {
    register uint32_t r0 __asm__("r0") = (uint32_t)(uintptr_t)act_vtcm;
    register uint32_t r1 __asm__("r1") = (uint32_t)(uintptr_t)wt_vtcm;
    register uint32_t r2 __asm__("r2") = act_rt;
    register uint32_t r3 __asm__("r3") = wt_rt;
    __asm__ volatile(".word 0x920042E0\n\t.word 0x9201E3E0\n"
                     :: "r"(r0), "r"(r1), "r"(r2), "r"(r3) : "memory");
}

static inline void hmx_cvt_uh_2x1(uint32_t ctrl) {
    /* M8_cvt_rs_uh_2x1 (s=r0, PP=11): 0xA6E01810 | 0xC000 = 0xA6E0D810 */
    register uint32_t r0 __asm__("r0") = ctrl;
    __asm__ volatile(".word 0xA6E0D810\n" :: "r"(r0) : "memory");
}

static inline void hmx_cvt_ub(uint32_t ctrl) {
    /* M8_cvt_rs_ub (s=r0, PP=11): 0xA6E01710 | 0xC000 = 0xA6E0D710 */
    register uint32_t r0 __asm__("r0") = ctrl;
    __asm__ volatile(".word 0xA6E0D710\n" :: "r"(r0) : "memory");
}

static inline void hmx_store_cvt_sm(void *out_vtcm, uint32_t range_rt) {
    /* M8_mxmem (s=r0, t=r1, PP=11): 0xA6E00018 | 0xC000 | (1<<8) = 0xA6E0C118 */
    register uint32_t r0 __asm__("r0") = (uint32_t)(uintptr_t)out_vtcm;
    register uint32_t r1 __asm__("r1") = range_rt;
    __asm__ volatile(".word 0xA6E0C118\n" :: "r"(r0), "r"(r1) : "memory");
}

static inline uint32_t hmx_cvt_ctrl(uint32_t bank, uint32_t frac_only, uint32_t sat_mode, uint32_t retain_acc) {
    return (1u << 15) | ((frac_only & 1u) << 14) | ((bank & 3u) << 12) | ((sat_mode & 1u) << 1) | (retain_acc & 1u);
}

static inline void hmx_init_scales_1_0(void *scales_vtcm) {
    HVX_Vector *pv = (HVX_Vector *)scales_vtcm;
    pv[0] = Q6_V_vsplat_R(0x3c00); /* scale=1.0f16, bias=0.0f16 for all 32 cols */
    pv[1] = Q6_V_vzero();
}

#endif /* X1E_NPU_HMX_H */
