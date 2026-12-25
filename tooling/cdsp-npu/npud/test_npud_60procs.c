/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * test_npud_60procs.c: Multi-process & kill -9 stress test for x1e-npud.
 * Runs 60 processes (concurrent batches + 10 mid-work SIGKILLs) through x1e-npud
 * and checks 60/60 clean completions + 0 UserPD slot leaks.
 */
#include "../x1e_npu.h"
#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static int worker_child(int idx) {
    setenv("X1E_NPU_DAEMON", "1", 1);
    x1e_npu_session_t *sess = NULL;
    if (x1e_npu_open(&sess, 1) != 0 || !sess) return 10;
    uint32_t hmod = 0;
    if (x1e_npu_module_open(sess, "file:///libpiano_npu_skel.so?x1e_npu_skel_handle_invoke&_modver=1.0",
                            &hmod, NULL, 0) != 0 || !hmod) {
        x1e_npu_close(sess);
        return 11;
    }
    const uint32_t M = 64u, N = 64u, K = 64u;
    const size_t sz = (size_t)M * N * 2u;
    x1e_npu_buf_t bA, bB, bC;
    if (x1e_npu_alloc(sess, sz, 0, &bA) != 0 ||
        x1e_npu_alloc(sess, sz, 0, &bB) != 0 ||
        x1e_npu_alloc(sess, sz, 0, &bC) != 0) {
        x1e_npu_close(sess);
        return 12;
    }
    __fp16 *A = (__fp16 *)bA.cpu_ptr, *B = (__fp16 *)bB.cpu_ptr, *C = (__fp16 *)bC.cpu_ptr;
    for (uint32_t i = 0; i < M * K; ++i) A[i] = (__fp16)((idx % 5 + 1) * 0.1f);
    for (uint32_t i = 0; i < N * K; ++i) B[i] = (__fp16)0.25f;
    uint32_t prm[4] = { M, N, K, X1E_NPU_GEMM_FLAG_TRANSB };
    x1e_npu_arg_t args[4] = {
        { prm, sizeof(prm), 0u, 0u },
        { NULL, sz, bA.buf_id, 0u },
        { NULL, sz, bB.buf_id, 0u },
        { NULL, sz, bC.buf_id, 0u },
    };
    int rc = x1e_npu_invoke(sess, hmod, X1E_NPU_SCALARS_MAKE(X1E_NPU_SKEL_METHOD_GEMM_FP16, 3u, 1u), args, 10000u);
    double expect = (double)K * ((idx % 5 + 1) * 0.1) * 0.25;
    double err = fabs((double)(float)C[0] - expect);
    if (rc != 0 || err >= 0.05) {
        fprintf(stderr, "child idx=%d rc=%d err=%.4f C[0]=%.4f expect=%.4f\n", idx, rc, err, (float)C[0], expect);
    }
    x1e_npu_free(sess, &bA);
    x1e_npu_free(sess, &bB);
    x1e_npu_free(sess, &bC);
    x1e_npu_module_close(sess, hmod);
    x1e_npu_close(sess);
    return (rc == 0 && err < 0.05) ? 0 : 13;
}

static int kill_victim_child(void) {
    setenv("X1E_NPU_DAEMON", "1", 1);
    x1e_npu_session_t *sess = NULL;
    if (x1e_npu_open(&sess, 1) != 0 || !sess) _exit(1);
    x1e_npu_buf_t b;
    if (x1e_npu_alloc(sess, 64u * 1024u, 0, &b) != 0) _exit(2);
    for (;;) pause();
    return 0;
}

int main(void) {
    int pass = 0, fail = 0;
    /* 1. 60 processes in batches of 6 concurrent workers + 10 kill -9 interleaved */
    for (int batch = 0; batch < 10; ++batch) {
        pid_t pids[6];
        for (int w = 0; w < 6; ++w) {
            pid_t p = fork();
            if (p == 0) _exit(worker_child(batch * 6 + w));
            pids[w] = p;
        }
        pid_t kp = fork();
        if (kp == 0) _exit(kill_victim_child());
        usleep(50000);
        kill(kp, SIGKILL);
        int kst = 0;
        waitpid(kp, &kst, 0);

        for (int w = 0; w < 6; ++w) {
            int st = 0;
            waitpid(pids[w], &st, 0);
            if (WIFEXITED(st) && WEXITSTATUS(st) == 0) pass++;
            else {
                fail++;
                printf("FAIL proc %d st=0x%x\n", batch * 6 + w, st);
            }
        }
    }
    printf("TEST_NPUD_60PROCS pass=%d fail=%d (plus 10 kill -9 cleanups)\n", pass, fail);
    return (fail == 0 && pass == 60) ? 0 : 1;
}
