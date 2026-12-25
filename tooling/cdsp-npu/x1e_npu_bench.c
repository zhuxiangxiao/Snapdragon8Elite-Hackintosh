/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * x1e_npu_bench.c: End-to-end User PD verification & performance benchmark for
 * X1E80100 Hexagon 45 TOPS CDSP NPU on bare-metal macOS 27.
 */
#include "x1e_npu.h"

#include <arm_neon.h>
#include <math.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static double now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1e3 + (double)ts.tv_nsec * 1e-6;
}

typedef struct __attribute__((packed)) {
    uint16_t d;
    uint8_t  qs[16];
} block_q4_0_t;

static void read_tsens(char *buf, size_t cap) {
    size_t sz = cap - 1u;
    if (sysctlbyname("debug.x1e_tsens", buf, &sz, NULL, 0) == 0) buf[sz] = '\0';
    else snprintf(buf, cap, "NA");
}

static void read_stats(char *buf, size_t cap) {
    size_t sz = cap - 1u;
    if (sysctlbyname("debug.x1e_cdsp_stats", buf, &sz, NULL, 0) == 0) buf[sz] = '\0';
    else snprintf(buf, cap, "NA");
}

static int run_child_alloc_and_die(void) {
    x1e_npu_session_t *s = NULL;
    if (x1e_npu_open(&s, 1) != 0 || !s) return 1;
    x1e_npu_buf_t b;
    if (x1e_npu_alloc(s, 4u * 1024u * 1024u, 0, &b) != 0) return 2;
    (void)x1e_npu_perf_vote(s, 1, 0);
    sleep(10);
    return 0;
}

int main(int argc, char **argv) {
    if (argc > 1 && strcmp(argv[1], "--child-leak-test") == 0) {
        return run_child_alloc_and_die();
    }

    char ts0[256], ts1[256], st0[512], st1[512];
    read_tsens(ts0, sizeof(ts0));
    read_stats(st0, sizeof(st0));
    printf("Initial tsens: %s\nInitial stats: %s\n", ts0, st0);

    double t0 = now_ms();
    x1e_npu_session_t *sess = NULL;
    int rc = x1e_npu_open(&sess, 1);
    double dt_open = now_ms() - t0;
    printf("x1e_npu_open(unsigned=1) rc=%d in %.2f ms\n", rc, dt_open);
    if (rc != 0 || !sess) return 1;

    x1e_npu_info_t info;
    x1e_npu_get_info(sess, &info);
    printf("Session info: abi=%u ready=%u glink=%u cb=%u bank=%u sid=0x%x clientId=%d\n",
           info.abi_version, info.cdsp_ready, info.glink_up, info.cb_reg,
           info.smmu_bank, info.sid, info.client_id);

    (void)x1e_npu_perf_vote(sess, 1, 0);

    const char *uri = "file:///libpiano_npu_skel.so?x1e_npu_skel_handle_invoke&_modver=1.0";
    uint32_t hmod = 0u;
    char dlerr[128] = {0};
    rc = x1e_npu_module_open(sess, uri, &hmod, dlerr, sizeof(dlerr));
    printf("module_open(%s) rc=%d h=%u err=\"%s\"\n", uri, rc, hmod, dlerr);
    if (rc != 0 || !hmod) { x1e_npu_close(sess); return 2; }

    /* 1. SYS_INFO */
    uint32_t sinfo[8] = {0};
    x1e_npu_arg_t si_args[1] = { { sinfo, sizeof(sinfo), 0u, 0u } };
    rc = x1e_npu_invoke(sess, hmod, X1E_NPU_SCALARS_MAKE(X1E_NPU_SKEL_METHOD_SYS_INFO, 0u, 1u), si_args, 5000u);
    printf("SYS_INFO rc=%d arch=0x%x hvx_units=%u pcycles_10k=%u diag=0x%08x vtcm_kb=%u hmx_flags=0x%x hmx_lock_rc=%d dsp_mhz=%u\n",
           rc, sinfo[0], sinfo[1], sinfo[2], sinfo[3], sinfo[4], sinfo[5], (int32_t)sinfo[6], sinfo[7]);

    /* 2. ECHO latency & 1000-call stability */
    uint32_t in_val = 0x12345678u, out_val[4] = {0};
    x1e_npu_arg_t echo_args[2] = {
        { &in_val, sizeof(in_val), 0u, 0u },
        { out_val, sizeof(out_val), 0u, 0u },
    };
    double te0 = now_ms();
    for (int i = 0; i < 1000; ++i) {
        in_val = 0xCAFE0000u + (uint32_t)i;
        rc = x1e_npu_invoke(sess, hmod, X1E_NPU_SCALARS_MAKE(X1E_NPU_SKEL_METHOD_ECHO, 1u, 1u), echo_args, 5000u);
        if (rc != 0 || out_val[0] != (in_val ^ 0x5A5A1234u)) {
            printf("ECHO FAIL at iter %d rc=%d got=0x%x want=0x%x\n", i, rc, out_val[0], in_val ^ 0x5A5A1234u);
            x1e_npu_close(sess);
            return 3;
        }
    }
    double te1 = now_ms();
    printf("ECHO 1000x OK: avg_rtt=%.3f ms (%.1f us/call), hvx_units=%u\n",
           (te1 - te0) / 1000.0, (te1 - te0), out_val[1]);

    /* 3. Zero-copy FP16 GEMM accuracy & GFLOPS */
    const uint32_t M = 256u, N = 256u, K = 256u;
    x1e_npu_buf_t bA, bB, bC;
    if (x1e_npu_alloc(sess, (size_t)M * K * 2u, 0, &bA) != 0 ||
        x1e_npu_alloc(sess, (size_t)K * N * 2u, 0, &bB) != 0 ||
        x1e_npu_alloc(sess, (size_t)M * N * 2u, 0, &bC) != 0) {
        printf("alloc GEMM failed\n");
        x1e_npu_close(sess);
        return 4;
    }
    __fp16 *A = (__fp16 *)bA.cpu_ptr;
    __fp16 *B = (__fp16 *)bB.cpu_ptr;
    __fp16 *C = (__fp16 *)bC.cpu_ptr;
    srand(42);
    for (uint32_t i = 0; i < M * K; ++i) A[i] = (__fp16)(((rand() % 200) - 100) * 0.01f);
    for (uint32_t i = 0; i < K * N; ++i) B[i] = (__fp16)(((rand() % 200) - 100) * 0.01f);
    memset(C, 0, (size_t)M * N * 2u);

    uint32_t gprm[4] = { M, N, K, 0u };
    x1e_npu_arg_t gargs[4] = {
        { gprm, sizeof(gprm), 0u, 0u },
        { NULL, (size_t)M * K * 2u, bA.buf_id, 0u },
        { NULL, (size_t)K * N * 2u, bB.buf_id, 0u },
        { NULL, (size_t)M * N * 2u, bC.buf_id, 0u },
    };
    double tg0 = now_ms();
    rc = x1e_npu_invoke(sess, hmod, X1E_NPU_SCALARS_MAKE(X1E_NPU_SKEL_METHOD_GEMM_FP16, 3u, 1u), gargs, 15000u);
    double tg1 = now_ms();
    if (rc != 0) {
        printf("GEMM_FP16 single FAILED rc=%d elapsed=%.2f ms (aborting bench)\n", rc, tg1 - tg0);
        x1e_npu_free(sess, &bA);
        x1e_npu_free(sess, &bB);
        x1e_npu_free(sess, &bC);
        x1e_npu_close(sess);
        return 5;
    }

    double max_err = 0.0;
    for (uint32_t m = 0; m < M; ++m) {
        for (uint32_t n = 0; n < N; ++n) {
            float ref = 0.0f;
            for (uint32_t k = 0; k < K; ++k) ref += (float)A[m * K + k] * (float)B[k * N + n];
            double err = fabs((double)(float)C[m * N + n] - (double)ref);
            if (err > max_err) max_err = err;
        }
    }
    const int iters = 20;
    double tb0 = now_ms();
    for (int i = 0; i < iters; ++i) {
        (void)x1e_npu_invoke(sess, hmod, X1E_NPU_SCALARS_MAKE(X1E_NPU_SKEL_METHOD_GEMM_FP16, 3u, 1u), gargs, 15000u);
    }
    double tb1 = now_ms();
    double flops = 2.0 * (double)M * N * K;
    double ms_per = (tb1 - tb0) / iters;
    printf("GEMM_FP16 %ux%ux%u rc=%d single=%.2f ms avg=%.2f ms (%.2f GFLOPS) max_err=%.5f\n",
           M, N, K, rc, tg1 - tg0, ms_per, (flops / (ms_per * 1e6)), max_err);

    x1e_npu_free(sess, &bA);
    x1e_npu_free(sess, &bB);
    x1e_npu_free(sess, &bC);

    /* 4. Zero-copy Q4_0 GEMM check */
    const uint32_t qM = 4u, qN = 256u, qK = 512u;
    x1e_npu_buf_t qbA, qbB, qbC;
    size_t qbB_sz = (size_t)qN * (qK / 32u) * sizeof(block_q4_0_t);
    if (x1e_npu_alloc(sess, (size_t)qM * qK * 4u, 0, &qbA) == 0 &&
        x1e_npu_alloc(sess, qbB_sz, 0, &qbB) == 0 &&
        x1e_npu_alloc(sess, (size_t)qM * qN * 4u, 0, &qbC) == 0) {
        float *qA = (float *)qbA.cpu_ptr;
        block_q4_0_t *qB = (block_q4_0_t *)qbB.cpu_ptr;
        float *qC = (float *)qbC.cpu_ptr;
        for (uint32_t i = 0; i < qM * qK; ++i) qA[i] = ((rand() % 100) - 50) * 0.02f;
        for (uint32_t n = 0; n < qN; ++n) {
            for (uint32_t b = 0; b < qK / 32u; ++b) {
                __fp16 d = (__fp16)0.125f;
                memcpy(&qB[n * (qK / 32u) + b].d, &d, 2u);
                for (int j = 0; j < 16; ++j) qB[n * (qK / 32u) + b].qs[j] = (uint8_t)(((j + 3) & 0xF) | (((12 - j) & 0xF) << 4));
            }
        }
        uint32_t qprm[4] = { qM, qN, qK, 0u };
        x1e_npu_arg_t qargs[4] = {
            { qprm, sizeof(qprm), 0u, 0u },
            { NULL, (size_t)qM * qK * 4u, qbA.buf_id, 0u },
            { NULL, qbB_sz, qbB.buf_id, 0u },
            { NULL, (size_t)qM * qN * 4u, qbC.buf_id, 0u },
        };
        double tq0 = now_ms();
        rc = x1e_npu_invoke(sess, hmod, X1E_NPU_SCALARS_MAKE(X1E_NPU_SKEL_METHOD_GEMM_Q4_0, 3u, 1u), qargs, 15000u);
        double tq1 = now_ms();
        double qerr = 0.0;
        for (uint32_t m = 0; m < qM; ++m) {
            for (uint32_t n = 0; n < qN; ++n) {
                float ref = 0.0f;
                for (uint32_t b = 0; b < qK / 32u; ++b) {
                    __fp16 hd;
                    memcpy(&hd, &qB[n * (qK / 32u) + b].d, 2u);
                    float d = (float)hd;
                    for (int j = 0; j < 16; ++j) {
                        uint8_t byte = qB[n * (qK / 32u) + b].qs[j];
                        ref += qA[m * qK + b * 32u + j] * ((float)((int)(byte & 0xF) - 8) * d);
                        ref += qA[m * qK + b * 32u + j + 16] * ((float)((int)(byte >> 4) - 8) * d);
                    }
                }
                double e = fabs((double)qC[m * qN + n] - (double)ref);
                if (e > qerr) qerr = e;
            }
        }
        printf("GEMM_Q4_0 %ux%ux%u rc=%d time=%.2f ms max_err=%.6f\n", qM, qN, qK, rc, tq1 - tq0, qerr);
        x1e_npu_free(sess, &qbA);
        x1e_npu_free(sess, &qbB);
        x1e_npu_free(sess, &qbC);
    }

    /* 4b. Large GEMM_FP16 throughput (flags=0, flags=1) & Decode 4-thread N-split */
    {
        const uint32_t L = 1024u;
        const size_t lbytes = (size_t)L * L * sizeof(__fp16);
        x1e_npu_buf_t lbA, lbB, lbC;
        if (x1e_npu_alloc(sess, lbytes, 0, &lbA) == 0 &&
            x1e_npu_alloc(sess, lbytes, 0, &lbB) == 0 &&
            x1e_npu_alloc(sess, lbytes, 0, &lbC) == 0) {
            __fp16 *lA = (__fp16 *)lbA.cpu_ptr;
            __fp16 *lB = (__fp16 *)lbB.cpu_ptr;
            __fp16 *lC = (__fp16 *)lbC.cpu_ptr;
            for (size_t i = 0; i < (size_t)L * L; ++i) {
                lA[i] = (__fp16)((float)((i * 17u) % 13u) * 0.01f - 0.05f);
                lB[i] = (__fp16)((float)((i * 31u) % 11u) * 0.01f - 0.04f);
            }
            for (uint32_t flags = 0u; flags <= 1u; ++flags) {
                uint32_t prm[4] = { L, L, L, flags };
                x1e_npu_arg_t args[4] = {
                    { prm, sizeof(prm), 0u, 0u },
                    { NULL, lbytes, lbA.buf_id, 0u },
                    { NULL, lbytes, lbB.buf_id, 0u },
                    { NULL, lbytes, lbC.buf_id, 0u },
                };
                (void)x1e_npu_invoke(sess, hmod, X1E_NPU_SCALARS_MAKE(X1E_NPU_SKEL_METHOD_GEMM_FP16, 3u, 1u), args, 15000u);
                double t0 = now_ms();
                rc = x1e_npu_invoke(sess, hmod, X1E_NPU_SCALARS_MAKE(X1E_NPU_SKEL_METHOD_GEMM_FP16, 3u, 1u), args, 15000u);
                double t1 = now_ms();
                double lerr = 0.0;
                for (int s = 0; s < 16; ++s) {
                    uint32_t r = (uint32_t)(s * 61u) % L;
                    uint32_t c = (uint32_t)(s * 97u) % L;
                    double ref = 0.0;
                    for (uint32_t k = 0; k < L; ++k) {
                        float bv = flags ? (float)lB[c * L + k] : (float)lB[k * L + c];
                        ref += (double)(float)lA[r * L + k] * (double)bv;
                    }
                    double e = fabs((double)(float)lC[r * L + c] - ref);
                    if (e > lerr) lerr = e;
                }
                double gflops = (2.0 * L * L * L) / ((t1 - t0) * 1e6);
                printf("GEMM_FP16 %ux%ux%u(f=%u) rc=%d time=%.2f ms (%.2f GFLOPS) sample_err=%.6f\n",
                       L, L, L, flags, rc, t1 - t0, gflops, lerr);
            }
            x1e_npu_free(sess, &lbA);
            x1e_npu_free(sess, &lbB);
            x1e_npu_free(sess, &lbC);
        }
    }

    /* 4c. Decode FP16 (1x1024x2048 flags=1), GEMM_Q4_0 (1/64 x 1024x2048), and PACK_Q4_F16 (7u) */
    {
        const uint32_t qN = 1024u, qK = 2048u, qM_big = 64u;
        const size_t qB_bytes = (size_t)qN * (qK / 32u) * 18u;
        const size_t a_f32_bytes = (size_t)qM_big * qK * sizeof(float);
        const size_t c_f32_bytes = (size_t)qM_big * qN * sizeof(float);
        const size_t w_f16_bytes = (size_t)qN * qK * sizeof(__fp16);
        const size_t a_f16_bytes = (size_t)qM_big * qK * sizeof(__fp16);
        const size_t c_f16_bytes = (size_t)qM_big * qN * sizeof(__fp16);

        x1e_npu_buf_t bA32, bBq4, bC32, bBf16, bAf16, bCf16;
        if (x1e_npu_alloc(sess, a_f32_bytes, 0, &bA32) == 0 &&
            x1e_npu_alloc(sess, qB_bytes, 0, &bBq4) == 0 &&
            x1e_npu_alloc(sess, c_f32_bytes, 0, &bC32) == 0 &&
            x1e_npu_alloc(sess, w_f16_bytes, 0, &bBf16) == 0 &&
            x1e_npu_alloc(sess, a_f16_bytes, 0, &bAf16) == 0 &&
            x1e_npu_alloc(sess, c_f16_bytes, 0, &bCf16) == 0) {
            float *pA32 = (float *)bA32.cpu_ptr;
            __fp16 *pAf16 = (__fp16 *)bAf16.cpu_ptr;
            for (size_t i = 0; i < (size_t)qM_big * qK; ++i) {
                float v = (float)((i * 19u) % 17u) * 0.02f - 0.16f;
                pA32[i] = v;
                pAf16[i] = (__fp16)v;
            }
            struct { __fp16 d; uint8_t qs[16]; } __attribute__((packed)) *qB = bBq4.cpu_ptr;
            for (size_t bi = 0; bi < (size_t)qN * (qK / 32u); ++bi) {
                qB[bi].d = (__fp16)(0.01f * (float)((bi % 7u) + 1u));
                for (int j = 0; j < 16; ++j) qB[bi].qs[j] = (uint8_t)(((bi + j * 3u) & 0xFu) | (((j * 5u + bi) & 0xFu) << 4));
            }

            /* Decode GEMM_Q4_0 1x1024x2048 & Prefill GEMM_Q4_0 64x1024x2048 */
            uint32_t qm_list[2] = { 1u, qM_big };
            for (int ti = 0; ti < 2; ++ti) {
                uint32_t mcur = qm_list[ti];
                uint32_t prm[4] = { mcur, qN, qK, 0u };
                x1e_npu_arg_t args[4] = {
                    { prm, sizeof(prm), 0u, 0u },
                    { NULL, (size_t)mcur * qK * sizeof(float), bA32.buf_id, 0u },
                    { NULL, qB_bytes, bBq4.buf_id, 0u },
                    { NULL, (size_t)mcur * qN * sizeof(float), bC32.buf_id, 0u },
                };
                (void)x1e_npu_invoke(sess, hmod, X1E_NPU_SCALARS_MAKE(X1E_NPU_SKEL_METHOD_GEMM_Q4_0, 3u, 1u), args, 15000u);
                double t0 = now_ms();
                rc = x1e_npu_invoke(sess, hmod, X1E_NPU_SCALARS_MAKE(X1E_NPU_SKEL_METHOD_GEMM_Q4_0, 3u, 1u), args, 15000u);
                double t1 = now_ms();
                float *pC32 = (float *)bC32.cpu_ptr;
                double qerr = 0.0;
                for (int s = 0; s < 8; ++s) {
                    uint32_t r = (uint32_t)(s * 7u) % mcur;
                    uint32_t c = (uint32_t)(s * 127u) % qN;
                    double ref = 0.0;
                    for (uint32_t b = 0; b < qK / 32u; ++b) {
                        __fp16 hd;
                        memcpy(&hd, &qB[c * (qK / 32u) + b].d, 2u);
                        double d = (double)(float)hd;
                        for (int j = 0; j < 16; ++j) {
                            uint8_t byte = qB[c * (qK / 32u) + b].qs[j];
                            ref += (double)pA32[r * qK + b * 32u + j] * ((double)((int)(byte & 0xF) - 8) * d);
                            ref += (double)pA32[r * qK + b * 32u + j + 16] * ((double)((int)(byte >> 4) - 8) * d);
                        }
                    }
                    double e = fabs((double)pC32[r * qN + c] - ref);
                    if (e > qerr) qerr = e;
                }
                double gops = (2.0 * mcur * qN * qK) / ((t1 - t0) * 1e6);
                printf("GEMM_Q4_0 %ux%ux%u rc=%d time=%.2f ms (%.2f GOPS) sample_err=%.6f\n",
                       mcur, qN, qK, rc, t1 - t0, gops, qerr);
            }

            /* PACK_Q4_F16 (method 7) + exact elementwise verification + FP16 flags=1 verify */
            uint32_t pprm[4] = { qN, qK, 0u, 0u };
            x1e_npu_arg_t pargs[3] = {
                { pprm, sizeof(pprm), 0u, 0u },
                { NULL, qB_bytes, bBq4.buf_id, 0u },
                { NULL, w_f16_bytes, bBf16.buf_id, 0u },
            };
            double pt0 = now_ms();
            rc = x1e_npu_invoke(sess, hmod, X1E_NPU_SCALARS_MAKE(X1E_NPU_SKEL_METHOD_PACK_Q4_F16, 2u, 1u), pargs, 15000u);
            double pt1 = now_ms();
            __fp16 *pBf16 = (__fp16 *)bBf16.cpu_ptr;
            double perr = 0.0;
            for (uint32_t n = 0; n < qN; ++n) {
                for (uint32_t b = 0; b < qK / 32u; ++b) {
                    __fp16 hd;
                    memcpy(&hd, &qB[n * (qK / 32u) + b].d, 2u);
                    float d = (float)hd;
                    for (int j = 0; j < 16; ++j) {
                        uint8_t byte = qB[n * (qK / 32u) + b].qs[j];
                        float r0 = (float)((int)(byte & 0xF) - 8) * d;
                        float r1 = (float)((int)(byte >> 4) - 8) * d;
                        double e0 = fabs((double)(float)pBf16[n * qK + b * 32u + j] - (double)(float)(__fp16)r0);
                        double e1 = fabs((double)(float)pBf16[n * qK + b * 32u + j + 16] - (double)(float)(__fp16)r1);
                        if (e0 > perr) perr = e0;
                        if (e1 > perr) perr = e1;
                    }
                }
            }
            printf("PACK_Q4_F16 %ux%u rc=%d time=%.2f ms max_err=%.6f\n", qN, qK, rc, pt1 - pt0, perr);

            /* Decode FP16 1x1024x2048 flags=1 + Prefill FP16 64x1024x2048 flags=1 */
            for (int ti = 0; ti < 2; ++ti) {
                uint32_t mcur = qm_list[ti];
                uint32_t fprm[4] = { mcur, qN, qK, 1u };
                x1e_npu_arg_t fargs[4] = {
                    { fprm, sizeof(fprm), 0u, 0u },
                    { NULL, (size_t)mcur * qK * sizeof(__fp16), bAf16.buf_id, 0u },
                    { NULL, w_f16_bytes, bBf16.buf_id, 0u },
                    { NULL, (size_t)mcur * qN * sizeof(__fp16), bCf16.buf_id, 0u },
                };
                (void)x1e_npu_invoke(sess, hmod, X1E_NPU_SCALARS_MAKE(X1E_NPU_SKEL_METHOD_GEMM_FP16, 3u, 1u), fargs, 15000u);
                double ft0 = now_ms();
                rc = x1e_npu_invoke(sess, hmod, X1E_NPU_SCALARS_MAKE(X1E_NPU_SKEL_METHOD_GEMM_FP16, 3u, 1u), fargs, 15000u);
                double ft1 = now_ms();
                __fp16 *pCf16 = (__fp16 *)bCf16.cpu_ptr;
                float *pC32 = (float *)bC32.cpu_ptr;
                double ferr = 0.0;
                if (ti == 1) {
                    for (int s = 0; s < 8; ++s) {
                        uint32_t r = (uint32_t)(s * 7u) % mcur;
                        uint32_t c = (uint32_t)(s * 127u) % qN;
                        double e = fabs((double)(float)pCf16[r * qN + c] - (double)pC32[r * qN + c]);
                        if (e > ferr) ferr = e;
                    }
                }
                double gflops = (2.0 * mcur * qN * qK) / ((ft1 - ft0) * 1e6);
                printf("GEMM_FP16 %ux%ux%u(f=1) rc=%d time=%.2f ms (%.2f GFLOPS) diff_vs_q4=%.6f\n",
                       mcur, qN, qK, rc, ft1 - ft0, gflops, ferr);
            }

            x1e_npu_free(sess, &bA32);
            x1e_npu_free(sess, &bBq4);
            x1e_npu_free(sess, &bC32);
            x1e_npu_free(sess, &bBf16);
            x1e_npu_free(sess, &bAf16);
            x1e_npu_free(sess, &bCf16);
        }
    }

    /* 5. Conv2D + DWConv3x3 smoke test */
    x1e_npu_buf_t cbIn, cbWt, cbOut;
    if (x1e_npu_alloc(sess, 64u * 1024u, 0, &cbIn) == 0 &&
        x1e_npu_alloc(sess, 64u * 1024u, 0, &cbWt) == 0 &&
        x1e_npu_alloc(sess, 64u * 1024u, 0, &cbOut) == 0) {
        __fp16 *in = (__fp16 *)cbIn.cpu_ptr;
        __fp16 *wt = (__fp16 *)cbWt.cpu_ptr;
        __fp16 *out = (__fp16 *)cbOut.cpu_ptr;
        for (int i = 0; i < 16 * 16 * 8; ++i) in[i] = (__fp16)0.5f;
        for (int i = 0; i < 8 * 8 * 9 + 8; ++i) wt[i] = (__fp16)0.1f;
        uint32_t cprm[12] = { 1u, 8u, 16u, 16u, 8u, 3u, 3u, 1u, 1u, 16u, 16u, 1u };
        x1e_npu_arg_t cargs[4] = {
            { cprm, sizeof(cprm), 0u, 0u },
            { NULL, 8u * 16u * 16u * 2u, cbIn.buf_id, 0u },
            { NULL, (8u * 8u * 9u + 8u) * 2u, cbWt.buf_id, 0u },
            { NULL, 8u * 16u * 16u * 2u, cbOut.buf_id, 0u },
        };
        rc = x1e_npu_invoke(sess, hmod, X1E_NPU_SCALARS_MAKE(X1E_NPU_SKEL_METHOD_CONV2D_FP16, 3u, 1u), cargs, 15000u);
        printf("CONV2D_FP16 8->8 16x16 rc=%d corner=%.3f center=%.3f\n", rc, (float)out[0], (float)out[8 * 16 + 8]);

        uint32_t dprm[8] = { 8u, 16u, 16u, 1u, 1u, 1u, 16u, 16u };
        x1e_npu_arg_t dargs[4] = {
            { dprm, sizeof(dprm), 0u, 0u },
            { NULL, 8u * 16u * 16u * 2u, cbIn.buf_id, 0u },
            { NULL, (8u * 9u + 8u) * 2u, cbWt.buf_id, 0u },
            { NULL, 8u * 16u * 16u * 2u, cbOut.buf_id, 0u },
        };
        rc = x1e_npu_invoke(sess, hmod, X1E_NPU_SCALARS_MAKE(X1E_NPU_SKEL_METHOD_DWCONV3_FP16, 3u, 1u), dargs, 15000u);
        printf("DWCONV3_FP16 8ch 16x16 rc=%d corner=%.3f center=%.3f\n", rc, (float)out[0], (float)out[8 * 16 + 8]);
        x1e_npu_free(sess, &cbIn);
        x1e_npu_free(sess, &cbWt);
        x1e_npu_free(sess, &cbOut);
    }

    /* 5b. Phase 1 HMX Hard Gates: PREPACK GEMM_FP16, Non-32 Bias+SiLU, W8A8, Conv2D 1x1 & 3x3, DWConv3, EXEC_GRAPH 6-layer CNN, 500x Stress */
    {
        /* (A) PREPACK_HMX_F16 + GEMM_FP16 1024^3 */
        const uint32_t L = 1024u;
        const size_t lbytes = (size_t)L * L * sizeof(__fp16);
        x1e_npu_buf_t bA, bB, bBp, bC;
        if (x1e_npu_alloc(sess, lbytes, 0, &bA) == 0 &&
            x1e_npu_alloc(sess, lbytes, 0, &bB) == 0 &&
            x1e_npu_alloc(sess, lbytes, 0, &bBp) == 0 &&
            x1e_npu_alloc(sess, lbytes, 0, &bC) == 0) {
            __fp16 *A = (__fp16 *)bA.cpu_ptr, *B = (__fp16 *)bB.cpu_ptr, *C = (__fp16 *)bC.cpu_ptr;
            for (size_t i = 0; i < (size_t)L * L; ++i) {
                A[i] = (__fp16)(((int)(i % 13u) - 6) * 0.01f);
                B[i] = (__fp16)(((int)((i * 7u) % 11u) - 5) * 0.01f);
            }
            uint32_t pprm[4] = { L, L, 1u, 0u };
            x1e_npu_arg_t pargs[3] = {
                { pprm, sizeof(pprm), 0u, 0u },
                { NULL, lbytes, bB.buf_id, 0u },
                { NULL, lbytes, bBp.buf_id, 0u },
            };
            double pt0 = now_ms();
            rc = x1e_npu_invoke(sess, hmod, X1E_NPU_SCALARS_MAKE(X1E_NPU_SKEL_METHOD_PREPACK_HMX_F16, 2u, 1u), pargs, 15000u);
            double pt1 = now_ms();
            if (rc != 0) printf("PREPACK_HMX_F16 rc=%d\n", rc);

            uint32_t gprm[4] = { L, L, L, X1E_NPU_GEMM_FLAG_TRANSB | X1E_NPU_GEMM_FLAG_B_PREPACKED };
            x1e_npu_arg_t gargs[4] = {
                { gprm, sizeof(gprm), 0u, 0u },
                { NULL, lbytes, bA.buf_id, 0u },
                { NULL, lbytes, bBp.buf_id, 0u },
                { NULL, lbytes, bC.buf_id, 0u },
            };
            (void)x1e_npu_invoke(sess, hmod, X1E_NPU_SCALARS_MAKE(X1E_NPU_SKEL_METHOD_GEMM_FP16, 3u, 1u), gargs, 15000u);
            const int reps = 20;
            double gt0 = now_ms();
            for (int r = 0; r < reps; ++r) {
                rc = x1e_npu_invoke(sess, hmod, X1E_NPU_SCALARS_MAKE(X1E_NPU_SKEL_METHOD_GEMM_FP16, 3u, 1u), gargs, 15000u);
            }
            double gt1 = now_ms();
            double avg_ms = (gt1 - gt0) / reps;
            double tflops = (2.0 * L * L * L) / (avg_ms * 1e9);
            double max_err = 0.0;
            for (int s = 0; s < 32; ++s) {
                uint32_t r = (uint32_t)(s * 97u) % L, c = (uint32_t)(s * 131u) % L;
                double ref = 0.0;
                for (uint32_t k = 0; k < L; ++k) ref += (double)(float)A[r * L + k] * (double)(float)B[c * L + k];
                double e = fabs((double)(float)C[r * L + c] - ref);
                if (e > max_err) max_err = e;
            }
            printf("HMX_GEMM_FP16_PREPACK %ux%ux%u prepack=%.2fms avg=%.2fms (%.3f TFLOPS) rc=%d max_err=%.6f\n",
                   L, L, L, pt1 - pt0, avg_ms, tflops, rc, max_err);
            x1e_npu_free(sess, &bA); x1e_npu_free(sess, &bB);
            x1e_npu_free(sess, &bBp); x1e_npu_free(sess, &bC);
        }

        /* (B) Unaligned GEMM_FP16 77x95x65 + Bias + SiLU */
        {
            const uint32_t uM = 77u, uN = 95u, uK = 65u;
            x1e_npu_buf_t bA, bB, bBias, bC;
            if (x1e_npu_alloc(sess, (size_t)uM * uK * 2u, 0, &bA) == 0 &&
                x1e_npu_alloc(sess, (size_t)uN * uK * 2u, 0, &bB) == 0 &&
                x1e_npu_alloc(sess, (size_t)uN * 2u, 0, &bBias) == 0 &&
                x1e_npu_alloc(sess, (size_t)uM * uN * 2u, 0, &bC) == 0) {
                __fp16 *A = (__fp16 *)bA.cpu_ptr, *B = (__fp16 *)bB.cpu_ptr, *Bs = (__fp16 *)bBias.cpu_ptr, *C = (__fp16 *)bC.cpu_ptr;
                for (uint32_t i = 0; i < uM * uK; ++i) A[i] = (__fp16)(((int)(i % 11u) - 5) * 0.05f);
                for (uint32_t i = 0; i < uN * uK; ++i) B[i] = (__fp16)(((int)(i % 9u) - 4) * 0.05f);
                for (uint32_t i = 0; i < uN; ++i) Bs[i] = (__fp16)(((int)(i % 7u) - 3) * 0.1f);
                uint32_t uprm[4] = {
                    uM, uN, uK,
                    X1E_NPU_GEMM_FLAG_TRANSB | X1E_NPU_GEMM_FLAG_HAS_BIAS | X1E_NPU_GEMM_FLAG_FORCE_HMX | X1E_NPU_FLAG_WITH_ACT(X1E_NPU_ACT_SILU)
                };
                x1e_npu_arg_t uargs[5] = {
                    { uprm, sizeof(uprm), 0u, 0u },
                    { NULL, (size_t)uM * uK * 2u, bA.buf_id, 0u },
                    { NULL, (size_t)uN * uK * 2u, bB.buf_id, 0u },
                    { NULL, (size_t)uN * 2u, bBias.buf_id, 0u },
                    { NULL, (size_t)uM * uN * 2u, bC.buf_id, 0u },
                };
                rc = x1e_npu_invoke(sess, hmod, X1E_NPU_SCALARS_MAKE(X1E_NPU_SKEL_METHOD_GEMM_FP16, 4u, 1u), uargs, 15000u);
                double max_err = 0.0;
                for (uint32_t m = 0; m < uM; ++m) {
                    for (uint32_t n = 0; n < uN; ++n) {
                        double acc = (double)(float)Bs[n];
                        for (uint32_t k = 0; k < uK; ++k) acc += (double)(float)A[m * uK + k] * (double)(float)B[n * uK + k];
                        double silu = acc / (1.0 + exp(-acc));
                        double e = fabs((double)(float)C[m * uN + n] - silu);
                        if (e > max_err) max_err = e;
                    }
                }
                printf("HMX_GEMM_UNALIGNED_BIAS_SILU %ux%ux%u rc=%d max_err=%.6f\n", uM, uN, uK, rc, max_err);
                x1e_npu_free(sess, &bA); x1e_npu_free(sess, &bB); x1e_npu_free(sess, &bBias); x1e_npu_free(sess, &bC);
            }
        }

        /* (C) W8A8 INT8 accuracy (64x32x32) + 1024^3 TOPS */
        {
            const uint32_t wM = 64u, wN = 32u, wK = 32u;
            x1e_npu_buf_t bA, bB, bS, bC;
            if (x1e_npu_alloc(sess, (size_t)wM * wK * 2u, 0, &bA) == 0 &&
                x1e_npu_alloc(sess, (size_t)wN * wK, 0, &bB) == 0 &&
                x1e_npu_alloc(sess, (size_t)wN * 4u, 0, &bS) == 0 &&
                x1e_npu_alloc(sess, (size_t)wM * wN * 2u, 0, &bC) == 0) {
                __fp16 *A = (__fp16 *)bA.cpu_ptr, *C = (__fp16 *)bC.cpu_ptr;
                int8_t *B = (int8_t *)bB.cpu_ptr;
                float *S = (float *)bS.cpu_ptr;
                for (uint32_t i = 0; i < wM * wK; ++i) A[i] = (__fp16)(((int)(i % 9u) - 4) * 0.25f);
                for (uint32_t i = 0; i < wN * wK; ++i) B[i] = (int8_t)(((int)(i * 3u % 7u)) - 3);
                for (uint32_t i = 0; i < wN; ++i) S[i] = 0.02f;
                uint32_t prm[4] = { wM, wN, wK, X1E_NPU_GEMM_FLAG_TRANSB };
                x1e_npu_arg_t args[5] = {
                    { prm, sizeof(prm), 0u, 0u },
                    { NULL, (size_t)wM * wK * 2u, bA.buf_id, 0u },
                    { NULL, (size_t)wN * wK, bB.buf_id, 0u },
                    { NULL, (size_t)wN * 4u, bS.buf_id, 0u },
                    { NULL, (size_t)wM * wN * 2u, bC.buf_id, 0u },
                };
                rc = x1e_npu_invoke(sess, hmod, X1E_NPU_SCALARS_MAKE(X1E_NPU_SKEL_METHOD_GEMM_INT8_W8A8, 4u, 1u), args, 15000u);
                double max_err = 0.0;
                int n_bad = 0;
                for (uint32_t m = 0; m < wM; ++m) {
                    for (uint32_t n = 0; n < wN; ++n) {
                        double ref = 0.0;
                        for (uint32_t k = 0; k < wK; ++k) ref += (double)(float)A[m * wK + k] * (double)B[n * wK + k] * (double)S[n];
                        double e = fabs((double)(float)C[m * wN + n] - ref);
                        if (e > max_err) max_err = e;
                        if (e > 0.05 && n_bad < 4) {
                            printf("  W8A8_BAD m=%u n=%u C=%.4f ref=%.4f err=%.4f\n",
                                   m, n, (float)C[m * wN + n], ref, e);
                            n_bad++;
                        }
                    }
                }
                printf("HMX_GEMM_W8A8_VERIFY %ux%ux%u rc=%d max_err=%.6f C[0..2]=[%.3f %.3f %.3f]\n",
                       wM, wN, wK, rc, max_err, (float)C[0], (float)C[1], (float)C[2]);
                x1e_npu_free(sess, &bA); x1e_npu_free(sess, &bB); x1e_npu_free(sess, &bS); x1e_npu_free(sess, &bC);
            }
        }

        /* (C2) W8A8 INT8 1024^3 TOPS (A pre-quantized U8, B S8) */
        {
            const uint32_t wL = 1024u;
            x1e_npu_buf_t bA, bB, bS, bC;
            if (x1e_npu_alloc(sess, (size_t)wL * wL, 0, &bA) == 0 &&
                x1e_npu_alloc(sess, (size_t)wL * wL, 0, &bB) == 0 &&
                x1e_npu_alloc(sess, (size_t)wL * 4u, 0, &bS) == 0 &&
                x1e_npu_alloc(sess, (size_t)wL * wL * 2u, 0, &bC) == 0) {
                uint8_t *Au = (uint8_t *)bA.cpu_ptr;
                int8_t  *Bs = (int8_t *)bB.cpu_ptr;
                float   *Sw = (float *)bS.cpu_ptr;
                __fp16  *Cf = (__fp16 *)bC.cpu_ptr;
                for (size_t i = 0; i < (size_t)wL * wL; ++i) {
                    Au[i] = (uint8_t)((i * 5u) % 13u);
                    Bs[i] = (int8_t)((int)((i * 3u) % 7u) - 3);
                }
                for (uint32_t i = 0; i < wL; ++i) Sw[i] = 0.002f;
                uint32_t prm[4] = { wL, wL, wL, X1E_NPU_GEMM_FLAG_TRANSB | (1u << 6) };
                x1e_npu_arg_t args[5] = {
                    { prm, sizeof(prm), 0u, 0u },
                    { NULL, (size_t)wL * wL, bA.buf_id, 0u },
                    { NULL, (size_t)wL * wL, bB.buf_id, 0u },
                    { NULL, (size_t)wL * 4u, bS.buf_id, 0u },
                    { NULL, (size_t)wL * wL * 2u, bC.buf_id, 0u },
                };
                (void)x1e_npu_invoke(sess, hmod, X1E_NPU_SCALARS_MAKE(X1E_NPU_SKEL_METHOD_GEMM_INT8_W8A8, 4u, 1u), args, 15000u);
                const int reps = 10;
                double wt0 = now_ms();
                for (int r = 0; r < reps; ++r) {
                    rc = x1e_npu_invoke(sess, hmod, X1E_NPU_SCALARS_MAKE(X1E_NPU_SKEL_METHOD_GEMM_INT8_W8A8, 4u, 1u), args, 15000u);
                }
                double wt1 = now_ms();
                double avg_ms = (wt1 - wt0) / reps;
                double gops = (2.0 * wL * wL * wL) / (avg_ms * 1e6);
                double max_err = 0.0;
                for (int s = 0; s < 16; ++s) {
                    uint32_t r = (uint32_t)(s * 97u) % wL, c = (uint32_t)(s * 131u) % wL;
                    double ref = 0.0;
                    for (uint32_t k = 0; k < wL; ++k) ref += (double)Au[r * wL + k] * (double)Bs[c * wL + k] * (double)Sw[c];
                    double e = fabs((double)(float)Cf[r * wL + c] - ref);
                    if (e > max_err) max_err = e;
                }
                printf("HMX_GEMM_W8A8_1024 %ux%ux%u rc=%d avg=%.2fms (%.1f GOPS) sample_err=%.6f\n",
                       wL, wL, wL, rc, avg_ms, gops, max_err);
                x1e_npu_free(sess, &bA); x1e_npu_free(sess, &bB); x1e_npu_free(sess, &bS); x1e_npu_free(sess, &bC);
            }
        }

        /* (D) Conv2D NHWC 1x1 & 3x3 (56x56x64 -> 64) + DWConv3x3 NHWC/NCHW (112x112x64) */
        {
            const uint32_t H = 56u, W = 56u, Ci = 64u, Co = 64u;
            const size_t io_sz = (size_t)H * W * Ci * 2u;
            const size_t w3_sz = (size_t)Co * Ci * 9u * 2u;
            const size_t b_sz  = (size_t)Co * 2u;
            x1e_npu_buf_t bIn, bWt, bBp, bOut;
            if (x1e_npu_alloc(sess, io_sz, 0, &bIn) == 0 &&
                x1e_npu_alloc(sess, w3_sz + b_sz, 0, &bWt) == 0 &&
                x1e_npu_alloc(sess, w3_sz + 65536u, 0, &bBp) == 0 &&
                x1e_npu_alloc(sess, io_sz, 0, &bOut) == 0) {
                __fp16 *in = (__fp16 *)bIn.cpu_ptr, *wt = (__fp16 *)bWt.cpu_ptr, *out = (__fp16 *)bOut.cpu_ptr;
                for (size_t i = 0; i < (size_t)H * W * Ci; ++i) in[i] = (__fp16)(((int)(i % 7u) - 3) * 0.05f);
                for (size_t i = 0; i < (size_t)Co * Ci * 9u; ++i) wt[i] = (__fp16)(((int)(i % 5u) - 2) * 0.02f);
                for (size_t i = 0; i < Co; ++i) wt[Co * Ci * 9u + i] = (__fp16)0.1f;

                /* 3x3 Conv NHWC */
                uint32_t cprm[13] = { 1u, Ci, H, W, Co, 3u, 3u, 1u, 1u, H, W, 1u, X1E_NPU_FLAG_NHWC | X1E_NPU_FLAG_WITH_ACT(X1E_NPU_ACT_RELU) };
                x1e_npu_arg_t cargs[4] = {
                    { cprm, sizeof(cprm), 0u, 0u },
                    { NULL, io_sz, bIn.buf_id, 0u },
                    { NULL, w3_sz + b_sz, bWt.buf_id, 0u },
                    { NULL, io_sz, bOut.buf_id, 0u },
                };
                (void)x1e_npu_invoke(sess, hmod, X1E_NPU_SCALARS_MAKE(X1E_NPU_SKEL_METHOD_CONV2D_FP16, 3u, 1u), cargs, 15000u);
                double ct0 = now_ms();
                for (int r = 0; r < 10; ++r) rc = x1e_npu_invoke(sess, hmod, X1E_NPU_SCALARS_MAKE(X1E_NPU_SKEL_METHOD_CONV2D_FP16, 3u, 1u), cargs, 15000u);
                double ct1 = now_ms();
                double cms = (ct1 - ct0) / 10.0;
                double cgflops = (2.0 * H * W * Ci * Co * 9.0) / (cms * 1e6);
                double cerr = 0.0;
                for (int s = 0; s < 16; ++s) {
                    uint32_t oh = (uint32_t)(s * 7u) % H, ow = (uint32_t)(s * 11u) % W, oc = (uint32_t)(s * 13u) % Co;
                    double ref = (double)(float)wt[Co * Ci * 9u + oc];
                    for (uint32_t kh = 0; kh < 3u; ++kh) {
                        int32_t ih = (int32_t)(oh + kh) - 1;
                        if (ih < 0 || ih >= (int32_t)H) continue;
                        for (uint32_t kw = 0; kw < 3u; ++kw) {
                            int32_t iw = (int32_t)(ow + kw) - 1;
                            if (iw < 0 || iw >= (int32_t)W) continue;
                            for (uint32_t ic = 0; ic < Ci; ++ic) {
                                ref += (double)(float)in[((size_t)ih * W + (uint32_t)iw) * Ci + ic]
                                     * (double)(float)wt[((size_t)oc * 9u + kh * 3u + kw) * Ci + ic];
                            }
                        }
                    }
                    if (ref < 0.0) ref = 0.0;
                    double e = fabs((double)(float)out[((size_t)oh * W + ow) * Co + oc] - ref);
                    if (e > cerr) cerr = e;
                }
                printf("HMX_CONV3X3_NHWC 56x56x64->64 rc=%d avg=%.2fms (%.2f GFLOPS) sample_err=%.6f\n", rc, cms, cgflops, cerr);

                /* DWConv3x3 NHWC 112x112x64 (alloc temp 112x112x64) */
                x1e_npu_buf_t bDIn, bDOut;
                const uint32_t dH = 112u, dW = 112u, dC = 64u;
                const size_t dio = (size_t)dH * dW * dC * 2u;
                if (x1e_npu_alloc(sess, dio, 0, &bDIn) == 0 && x1e_npu_alloc(sess, dio, 0, &bDOut) == 0) {
                    __fp16 *din = (__fp16 *)bDIn.cpu_ptr, *dout = (__fp16 *)bDOut.cpu_ptr;
                    for (size_t i = 0; i < (size_t)dH * dW * dC; ++i) din[i] = (__fp16)0.25f;
                    uint32_t dprm[10] = { dC, dH, dW, 1u, 1u, 1u, dH, dW, X1E_NPU_FLAG_NHWC | X1E_NPU_FLAG_WITH_ACT(X1E_NPU_ACT_RELU), 1u };
                    x1e_npu_arg_t dargs[4] = {
                        { dprm, sizeof(dprm), 0u, 0u },
                        { NULL, dio, bDIn.buf_id, 0u },
                        { NULL, (size_t)dC * 10u * 2u, bWt.buf_id, 0u },
                        { NULL, dio, bDOut.buf_id, 0u },
                    };
                    (void)x1e_npu_invoke(sess, hmod, X1E_NPU_SCALARS_MAKE(X1E_NPU_SKEL_METHOD_DWCONV3_FP16, 3u, 1u), dargs, 15000u);
                    double dt0 = now_ms();
                    for (int r = 0; r < 20; ++r) rc = x1e_npu_invoke(sess, hmod, X1E_NPU_SCALARS_MAKE(X1E_NPU_SKEL_METHOD_DWCONV3_FP16, 3u, 1u), dargs, 15000u);
                    double dt1 = now_ms();
                    double dms = (dt1 - dt0) / 20.0;
                    double dgflops = (2.0 * dH * dW * dC * 9.0) / (dms * 1e6);
                    printf("HVX_DWCONV3_NHWC 112x112x64 rc=%d avg=%.2fms (%.2f GFLOPS) sample=%.4f\n", rc, dms, dgflops, (float)dout[0]);
                    x1e_npu_free(sess, &bDIn); x1e_npu_free(sess, &bDOut);
                }

                x1e_npu_free(sess, &bIn); x1e_npu_free(sess, &bWt); x1e_npu_free(sess, &bBp); x1e_npu_free(sess, &bOut);
            }
        }

        /* (E) EXEC_GRAPH 6-layer CNN in 8 MB VTCM Arena + 500x Stress */
        {
            /* Topology (NHWC, H=W=16, C=32):
             * 0: Conv3x3+ReLU (t0 -> t_wt0 -> t_arena0)
             * 1: DWConv3x3+ReLU6 (t_arena0 -> t_wt1 -> t_arena1)
             * 2: Conv1x1 (t_arena1 -> t_wt2 -> t_arena2)
             * 3: Residual Add (t0 + t_arena2 -> t_arena3)
             * 4: GlobalAvgPool (t_arena3 -> t_arena4 [1x1x32])
             * 5: Linear (t_arena4 [1x32] * t_wt3^T [32x32] -> t_out [1x32])
             */
            const uint32_t H = 16u, W = 16u, C = 32u;
            const size_t fmap_sz = (size_t)H * W * C * 2u; /* 16 KB */
            const size_t wt0_sz = (size_t)C * 9u * C * 2u;
            const size_t wt1_sz = (size_t)C * 9u * 2u;
            const size_t wt2_sz = (size_t)C * C * 2u;
            const size_t wt3_sz = (size_t)C * C * 2u;
            x1e_npu_buf_t bIn, bW0, bW1, bW2, bW3, bOut;
            if (x1e_npu_alloc(sess, fmap_sz, 0, &bIn) == 0 &&
                x1e_npu_alloc(sess, wt0_sz, 0, &bW0) == 0 &&
                x1e_npu_alloc(sess, wt1_sz, 0, &bW1) == 0 &&
                x1e_npu_alloc(sess, wt2_sz, 0, &bW2) == 0 &&
                x1e_npu_alloc(sess, wt3_sz, 0, &bW3) == 0 &&
                x1e_npu_alloc(sess, C * 2u, 0, &bOut) == 0) {
                __fp16 *in = (__fp16 *)bIn.cpu_ptr, *w0 = (__fp16 *)bW0.cpu_ptr, *w1 = (__fp16 *)bW1.cpu_ptr;
                __fp16 *w2 = (__fp16 *)bW2.cpu_ptr, *w3 = (__fp16 *)bW3.cpu_ptr, *out = (__fp16 *)bOut.cpu_ptr;
                for (size_t i = 0; i < H * W * C; ++i) in[i] = (__fp16)(((int)(i % 5u) - 2) * 0.1f);
                for (size_t i = 0; i < C * 9u * C; ++i) w0[i] = (__fp16)0.01f;
                for (size_t i = 0; i < C * 9u; ++i) w1[i] = (__fp16)0.05f;
                for (size_t i = 0; i < C * C; ++i) { w2[i] = (__fp16)0.02f; w3[i] = (__fp16)0.03f; }

                struct {
                    x1e_npu_graph_hdr_t hdr;
                    x1e_npu_graph_tensor_t ts[10];
                    x1e_npu_graph_op_t ops[6];
                } __attribute__((packed)) plan;
                memset(&plan, 0, sizeof(plan));
                plan.hdr.magic = X1E_NPU_GRAPH_MAGIC;
                plan.hdr.version = 1u;
                plan.hdr.n_tensors = 10u;
                plan.hdr.n_ops = 6u;
                plan.hdr.arena_bytes = 64u * 1024u;

                /* Ext tensors 0..5 -> arg idx 1..6 */
                plan.ts[0] = (x1e_npu_graph_tensor_t){ X1E_NPU_TLOC_EXT_BUF, X1E_NPU_DTYPE_FP16, 1u, 0u, (uint32_t)fmap_sz, {1u,H,W,C} };
                plan.ts[1] = (x1e_npu_graph_tensor_t){ X1E_NPU_TLOC_EXT_BUF, X1E_NPU_DTYPE_FP16, 2u, 0u, (uint32_t)wt0_sz,  {C,3u,3u,C} };
                plan.ts[2] = (x1e_npu_graph_tensor_t){ X1E_NPU_TLOC_EXT_BUF, X1E_NPU_DTYPE_FP16, 3u, 0u, (uint32_t)wt1_sz,  {C,3u,3u,1u} };
                plan.ts[3] = (x1e_npu_graph_tensor_t){ X1E_NPU_TLOC_EXT_BUF, X1E_NPU_DTYPE_FP16, 4u, 0u, (uint32_t)wt2_sz,  {C,1u,1u,C} };
                plan.ts[4] = (x1e_npu_graph_tensor_t){ X1E_NPU_TLOC_EXT_BUF, X1E_NPU_DTYPE_FP16, 5u, 0u, (uint32_t)wt3_sz,  {C,C,1u,1u} };
                plan.ts[5] = (x1e_npu_graph_tensor_t){ X1E_NPU_TLOC_EXT_BUF, X1E_NPU_DTYPE_FP16, 6u, 0u, C * 2u,           {1u,1u,1u,C} };
                /* Arena intermediate tensors 6..9 (zero DDR traffic!) */
                plan.ts[6] = (x1e_npu_graph_tensor_t){ X1E_NPU_TLOC_VTCM_ARENA, X1E_NPU_DTYPE_FP16, 0u, 0u,     (uint32_t)fmap_sz, {1u,H,W,C} };
                plan.ts[7] = (x1e_npu_graph_tensor_t){ X1E_NPU_TLOC_VTCM_ARENA, X1E_NPU_DTYPE_FP16, 0u, 16384u, (uint32_t)fmap_sz, {1u,H,W,C} };
                plan.ts[8] = (x1e_npu_graph_tensor_t){ X1E_NPU_TLOC_VTCM_ARENA, X1E_NPU_DTYPE_FP16, 0u, 32768u, (uint32_t)fmap_sz, {1u,H,W,C} };
                plan.ts[9] = (x1e_npu_graph_tensor_t){ X1E_NPU_TLOC_VTCM_ARENA, X1E_NPU_DTYPE_FP16, 0u, 49152u, C * 2u,            {1u,1u,1u,C} };

                plan.ops[0] = (x1e_npu_graph_op_t){ X1E_NPU_GOP_CONV2D_F16, X1E_NPU_FLAG_NHWC, X1E_NPU_ACT_RELU, 2u, {0,1,0xFFFF,0xFFFF}, 6, 0u, {1,C,H,W,C,3,3,1,1,1,1,1} };
                plan.ops[1] = (x1e_npu_graph_op_t){ X1E_NPU_GOP_DWCONV3_F16, X1E_NPU_FLAG_NHWC, X1E_NPU_ACT_RELU6, 2u, {6,2,0xFFFF,0xFFFF}, 7, 0u, {C,H,W,1,1,H,W,1,0,0,0,0} };
                plan.ops[2] = (x1e_npu_graph_op_t){ X1E_NPU_GOP_CONV2D_F16, X1E_NPU_FLAG_NHWC, X1E_NPU_ACT_NONE, 2u, {7,3,0xFFFF,0xFFFF}, 8, 0u, {1,C,H,W,C,1,1,1,1,0,0,1} };
                plan.ops[3] = (x1e_npu_graph_op_t){ X1E_NPU_GOP_BINARY_EW, 0u, X1E_NPU_ACT_NONE, 2u, {0,8,0xFFFF,0xFFFF}, 6, 0u, {X1E_NPU_BIN_ADD,0,0,0,0,0,0,0,0,0,0,0} };
                plan.ops[4] = (x1e_npu_graph_op_t){ X1E_NPU_GOP_POOL, X1E_NPU_FLAG_NHWC, X1E_NPU_ACT_NONE, 1u, {6,0xFFFF,0xFFFF,0xFFFF}, 9, 0u, {X1E_NPU_POOL_GLOBAL_AVG,1,C,H,W,H,W,1,1,0,0,0} };
                plan.ops[5] = (x1e_npu_graph_op_t){ X1E_NPU_GOP_GEMM_F16, X1E_NPU_GEMM_FLAG_TRANSB, X1E_NPU_ACT_NONE, 2u, {9,4,0xFFFF,0xFFFF}, 5, 0u, {1,C,C,0,0,0,0,0,0,0,0,0} };

                x1e_npu_arg_t gargs[7] = {
                    { &plan, sizeof(plan), 0u, 0u },
                    { NULL, fmap_sz, bIn.buf_id, 0u },
                    { NULL, wt0_sz,  bW0.buf_id, 0u },
                    { NULL, wt1_sz,  bW1.buf_id, 0u },
                    { NULL, wt2_sz,  bW2.buf_id, 0u },
                    { NULL, wt3_sz,  bW3.buf_id, 0u },
                    { NULL, C * 2u,  bOut.buf_id, 0u },
                };
                double gt0 = now_ms();
                rc = x1e_npu_invoke(sess, hmod, X1E_NPU_SCALARS_MAKE(X1E_NPU_SKEL_METHOD_EXEC_GRAPH, 6u, 1u), gargs, 15000u);
                double gt1 = now_ms();

                /* CPU FP32 6-layer reference */
                float *r0 = (float *)calloc(H * W * C, sizeof(float));
                float *r1 = (float *)calloc(H * W * C, sizeof(float));
                float *r2 = (float *)calloc(H * W * C, sizeof(float));
                float *r3 = (float *)calloc(C, sizeof(float));
                for (uint32_t oh = 0; oh < H; ++oh) for (uint32_t ow = 0; ow < W; ++ow) for (uint32_t oc = 0; oc < C; ++oc) {
                    float s = 0.0f;
                    for (uint32_t kh = 0; kh < 3u; ++kh) for (uint32_t kw = 0; kw < 3u; ++kw) {
                        int32_t ih = (int32_t)(oh + kh) - 1, iw = (int32_t)(ow + kw) - 1;
                        if (ih >= 0 && ih < (int32_t)H && iw >= 0 && iw < (int32_t)W)
                            for (uint32_t ic = 0; ic < C; ++ic)
                                s += (float)in[((size_t)ih * W + (uint32_t)iw) * C + ic] * (float)w0[((size_t)oc * 9u + kh * 3u + kw) * C + ic];
                    }
                    r0[(oh * W + ow) * C + oc] = (s > 0.0f) ? s : 0.0f;
                }
                for (uint32_t oh = 0; oh < H; ++oh) for (uint32_t ow = 0; ow < W; ++ow) for (uint32_t c = 0; c < C; ++c) {
                    float s = 0.0f;
                    for (uint32_t kh = 0; kh < 3u; ++kh) for (uint32_t kw = 0; kw < 3u; ++kw) {
                        int32_t ih = (int32_t)(oh + kh) - 1, iw = (int32_t)(ow + kw) - 1;
                        if (ih >= 0 && ih < (int32_t)H && iw >= 0 && iw < (int32_t)W)
                            s += r0[(ih * W + iw) * C + c] * (float)w1[c * 9u + kh * 3u + kw];
                    }
                    if (s < 0.0f) s = 0.0f;
                    if (s > 6.0f) s = 6.0f;
                    r1[(oh * W + ow) * C + c] = s;
                }
                for (uint32_t p = 0; p < H * W; ++p) for (uint32_t oc = 0; oc < C; ++oc) {
                    float s = (float)in[p * C + oc];
                    for (uint32_t ic = 0; ic < C; ++ic) s += r1[p * C + ic] * (float)w2[oc * C + ic];
                    r2[p * C + oc] = s;
                }
                for (uint32_t c = 0; c < C; ++c) {
                    float s = 0.0f;
                    for (uint32_t p = 0; p < H * W; ++p) s += r2[p * C + c];
                    r3[c] = s / (float)(H * W);
                }
                double gerr = 0.0;
                for (uint32_t c = 0; c < C; ++c) {
                    double ref = 0.0;
                    for (uint32_t ic = 0; ic < C; ++ic) ref += (double)r3[ic] * (double)(float)w3[c * C + ic];
                    double e = fabs((double)(float)out[c] - ref);
                    if (e > gerr) gerr = e;
                }
                free(r0); free(r1); free(r2); free(r3);
                printf("EXEC_GRAPH_6LAYER_CNN rc=%d time=%.2fms max_err=%.6f\n", rc, gt1 - gt0, gerr);

                /* (F2) On-chip VTCM 8-layer 512x512 GEMM+ReLU chain in 1 RPC */
                {
                    const uint32_t GL = 512u, NL = 8u;
                    const size_t mat_bytes = (size_t)GL * GL * 2u; /* 512 KB */
                    x1e_npu_buf_t bGA, bGW, bGWp, bGC;
                    if (x1e_npu_alloc(sess, mat_bytes, 0, &bGA) == 0 &&
                        x1e_npu_alloc(sess, mat_bytes, 0, &bGW) == 0 &&
                        x1e_npu_alloc(sess, mat_bytes, 0, &bGWp) == 0 &&
                        x1e_npu_alloc(sess, mat_bytes, 0, &bGC) == 0) {
                        __fp16 *GA = (__fp16 *)bGA.cpu_ptr, *GW = (__fp16 *)bGW.cpu_ptr, *GC = (__fp16 *)bGC.cpu_ptr;
                        for (size_t i = 0; i < (size_t)GL * GL; ++i) {
                            GA[i] = (__fp16)(((int)(i % 9u) - 4) * 0.1f);
                            GW[i] = (__fp16)(((i / GL) == (i % GL)) ? 0.99f : (((int)((i * 3u) % 7u) - 3) * 0.0002f));
                        }
                        uint32_t pp_prm[4] = { GL, GL, 1u, 0u };
                        x1e_npu_arg_t pp_args[3] = {
                            { pp_prm, sizeof(pp_prm), 0u, 0u },
                            { NULL, mat_bytes, bGW.buf_id, 0u },
                            { NULL, mat_bytes, bGWp.buf_id, 0u },
                        };
                        (void)x1e_npu_invoke(sess, hmod, X1E_NPU_SCALARS_MAKE(X1E_NPU_SKEL_METHOD_PREPACK_HMX_F16, 2u, 1u), pp_args, 15000u);

                        /* Tensors: 0=ext_A, 1=ext_Wp, 2=ext_C, 3=vtcm_Wp, 4=vtcm_ping, 5=vtcm_pong (arena = 1.5MB) */
                        uint8_t vplan[sizeof(x1e_npu_graph_hdr_t) + 6u * sizeof(x1e_npu_graph_tensor_t) + (NL + 2u) * sizeof(x1e_npu_graph_op_t)];
                        memset(vplan, 0, sizeof(vplan));
                        x1e_npu_graph_hdr_t *vh = (x1e_npu_graph_hdr_t *)vplan;
                        vh->magic = X1E_NPU_GRAPH_MAGIC; vh->version = 1u;
                        vh->n_tensors = 6u; vh->n_ops = NL + 2u;
                        vh->arena_bytes = 3u * (uint32_t)mat_bytes;
                        x1e_npu_graph_tensor_t *vt = (x1e_npu_graph_tensor_t *)(vplan + sizeof(*vh));
                        vt[0] = (x1e_npu_graph_tensor_t){ X1E_NPU_TLOC_EXT_BUF, X1E_NPU_DTYPE_FP16, 1u, 0u, (uint32_t)mat_bytes, { GL, GL, 1u, 1u } };
                        vt[1] = (x1e_npu_graph_tensor_t){ X1E_NPU_TLOC_EXT_BUF, X1E_NPU_DTYPE_HMX_F16_PREPACK, 2u, 0u, (uint32_t)mat_bytes, { GL, GL, 1u, 1u } };
                        vt[2] = (x1e_npu_graph_tensor_t){ X1E_NPU_TLOC_EXT_BUF, X1E_NPU_DTYPE_FP16, 3u, 0u, (uint32_t)mat_bytes, { GL, GL, 1u, 1u } };
                        vt[3] = (x1e_npu_graph_tensor_t){ X1E_NPU_TLOC_VTCM_ARENA, X1E_NPU_DTYPE_HMX_F16_PREPACK, 0u, 0u, (uint32_t)mat_bytes, { GL, GL, 1u, 1u } };
                        vt[4] = (x1e_npu_graph_tensor_t){ X1E_NPU_TLOC_VTCM_ARENA, X1E_NPU_DTYPE_FP16, 0u, (uint32_t)mat_bytes, (uint32_t)mat_bytes, { GL, GL, 1u, 1u } };
                        vt[5] = (x1e_npu_graph_tensor_t){ X1E_NPU_TLOC_VTCM_ARENA, X1E_NPU_DTYPE_FP16, 0u, 2u * (uint32_t)mat_bytes, (uint32_t)mat_bytes, { GL, GL, 1u, 1u } };
                        x1e_npu_graph_op_t *vo = (x1e_npu_graph_op_t *)(vt + 6u);
                        vo[0].opcode = X1E_NPU_GOP_RESHAPE_CPY; vo[0].n_inputs = 1u; vo[0].in[0] = 1u; vo[0].out = 3u;
                        for (uint32_t l = 0u; l < NL; ++l) {
                            vo[1u + l].opcode = X1E_NPU_GOP_GEMM_F16;
                            vo[1u + l].flags = (uint16_t)X1E_NPU_GEMM_FLAG_TRANSB;
                            vo[1u + l].act = X1E_NPU_ACT_RELU;
                            vo[1u + l].n_inputs = 2u;
                            vo[1u + l].in[0] = (l == 0u) ? 0u : ((l & 1u) ? 4u : 5u);
                            vo[1u + l].in[1] = 3u;
                            vo[1u + l].out    = (l & 1u) ? 5u : 4u;
                            vo[1u + l].p[0] = GL; vo[1u + l].p[1] = GL; vo[1u + l].p[2] = GL;
                        }
                        vo[NL + 1u].opcode = X1E_NPU_GOP_RESHAPE_CPY; vo[NL + 1u].n_inputs = 1u;
                        vo[NL + 1u].in[0] = (NL & 1u) ? 4u : 5u; vo[NL + 1u].out = 2u;

                        x1e_npu_arg_t gargs[4] = {
                            { vplan, sizeof(vplan), 0u, 0u },
                            { NULL, mat_bytes, bGA.buf_id, 0u },
                            { NULL, mat_bytes, bGWp.buf_id, 0u },
                            { NULL, mat_bytes, bGC.buf_id, 0u },
                        };
                        (void)x1e_npu_invoke(sess, hmod, X1E_NPU_SCALARS_MAKE(X1E_NPU_SKEL_METHOD_EXEC_GRAPH, 3u, 1u), gargs, 15000u);
                        const int vg_reps = 10;
                        double vt0 = now_ms();
                        for (int r = 0; r < vg_reps; ++r) {
                            rc = x1e_npu_invoke(sess, hmod, X1E_NPU_SCALARS_MAKE(X1E_NPU_SKEL_METHOD_EXEC_GRAPH, 3u, 1u), gargs, 15000u);
                        }
                        double vt1 = now_ms();
                        double vms = (vt1 - vt0) / vg_reps;
                        double vtflops = ((double)NL * 2.0 * GL * GL * GL) / (vms * 1e9);

                        /* Verify row 0 against CPU ref */
                        float *buf0 = (float *)malloc(GL * sizeof(float));
                        float *buf1 = (float *)malloc(GL * sizeof(float));
                        for (uint32_t k = 0; k < GL; ++k) buf0[k] = (float)GA[k];
                        for (uint32_t l = 0u; l < NL; ++l) {
                            for (uint32_t c = 0; c < GL; ++c) {
                                float acc = 0.0f;
                                for (uint32_t k = 0; k < GL; ++k) acc += buf0[k] * (float)GW[c * GL + k];
                                buf1[c] = (acc > 0.0f) ? acc : 0.0f;
                            }
                            float *tmp = buf0; buf0 = buf1; buf1 = tmp;
                        }
                        double verr = 0.0;
                        for (uint32_t c = 0; c < GL; ++c) {
                            double e = fabs((double)(float)GC[c] - (double)buf0[c]);
                            if (e > verr) verr = e;
                        }
                        free(buf0); free(buf1);
                        printf("EXEC_GRAPH_8LAYER_VTCM %ux%ux%u rc=%d avg=%.2fms (%.3f TFLOPS) row0_err=%.6f\n",
                               GL, GL, GL, rc, vms, vtflops, verr);
                        x1e_npu_free(sess, &bGA); x1e_npu_free(sess, &bGW); x1e_npu_free(sess, &bGWp); x1e_npu_free(sess, &bGC);
                    }
                }

                /* 500x continuous HMX stress loop (256^3) */
                x1e_npu_buf_t sA, sB, sC;
                const uint32_t sL = 256u;
                const size_t sbytes = (size_t)sL * sL * 2u;
                if (x1e_npu_alloc(sess, sbytes, 0, &sA) == 0 &&
                    x1e_npu_alloc(sess, sbytes, 0, &sB) == 0 &&
                    x1e_npu_alloc(sess, sbytes, 0, &sC) == 0) {
                    uint32_t sprm[4] = { sL, sL, sL, X1E_NPU_GEMM_FLAG_TRANSB };
                    x1e_npu_arg_t sargs[4] = {
                        { sprm, sizeof(sprm), 0u, 0u },
                        { NULL, sbytes, sA.buf_id, 0u },
                        { NULL, sbytes, sB.buf_id, 0u },
                        { NULL, sbytes, sC.buf_id, 0u },
                    };
                    int fail_cnt = 0;
                    double st0 = now_ms();
                    for (int it = 0; it < 500; ++it) {
                        if (x1e_npu_invoke(sess, hmod, X1E_NPU_SCALARS_MAKE(X1E_NPU_SKEL_METHOD_GEMM_FP16, 3u, 1u), sargs, 15000u) != 0) {
                            fail_cnt++;
                            if (fail_cnt >= 3) break;
                        }
                    }
                    double st1 = now_ms();
                    printf("STRESS_HMX_500x %ux%ux%u total=%.2fms (%.3f ms/iter) fail=%d\n",
                           sL, sL, sL, st1 - st0, (st1 - st0) / 500.0, fail_cnt);
                    x1e_npu_free(sess, &sA); x1e_npu_free(sess, &sB); x1e_npu_free(sess, &sC);
                }

                x1e_npu_free(sess, &bIn); x1e_npu_free(sess, &bW0); x1e_npu_free(sess, &bW1);
                x1e_npu_free(sess, &bW2); x1e_npu_free(sess, &bW3); x1e_npu_free(sess, &bOut);
            }
        }
    }

    (void)x1e_npu_perf_vote(sess, 0, 0);
    x1e_npu_module_close(sess, hmod);
    x1e_npu_close(sess);

    /* 6. kill -9 leak regression test */
    int skip_leak = (argc > 1 && strcmp(argv[1], "--no-leak-test") == 0);
    if (!skip_leak) {
        pid_t pid = fork();
        if (pid == 0) {
            _exit(run_child_alloc_and_die());
        }
        usleep(500000);
        kill(pid, SIGKILL);
        int status = 0;
        waitpid(pid, &status, 0);
        usleep(200000);
    }

    read_tsens(ts1, sizeof(ts1));
    read_stats(st1, sizeof(st1));
    printf("Post tsens:  %s\nPost stats:  %s\n", ts1, st1);
    return 0;
}
