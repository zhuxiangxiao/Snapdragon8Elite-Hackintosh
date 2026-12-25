#include "../x1e_npu.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void run_one(const char *label, uint32_t L, uint32_t flags, size_t extra) {
    setenv("X1E_NPU_DAEMON", "0", 1);
    x1e_npu_session_t *s = NULL;
    if (x1e_npu_open(&s, 1) != 0) { printf("%s: open fail\n", label); return; }
    uint32_t h = 0; char err[128] = {0};
    if (x1e_npu_module_open(s, "file:///libpiano_npu_skel.so?x1e_npu_skel_handle_invoke&_modver=1.0", &h, err, sizeof(err)) != 0) {
        printf("%s: mod fail %s\n", label, err); x1e_npu_close(s); return;
    }
    size_t sz = (size_t)L * L * 2;
    x1e_npu_buf_t bA, bB, bC;
    if (x1e_npu_alloc(s, sz + extra, 0, &bA) || x1e_npu_alloc(s, sz + extra, 0, &bB) || x1e_npu_alloc(s, sz + extra, 0, &bC)) {
        printf("%s: alloc fail\n", label); x1e_npu_close(s); return;
    }
    __fp16 *A = (__fp16*)bA.cpu_ptr, *B = (__fp16*)bB.cpu_ptr, *C = (__fp16*)bC.cpu_ptr;
    for (size_t i = 0; i < (size_t)L*L; ++i) { A[i] = (__fp16)0.01f; B[i] = (__fp16)0.02f; }
    memset(C, 0, sz);
    uint32_t prm[4] = {L, L, L, flags};
    x1e_npu_arg_t args[4] = {
        {prm, sizeof(prm), 0, 0},
        {NULL, sz, bA.buf_id, 0},
        {NULL, sz, bB.buf_id, 0},
        {NULL, sz, bC.buf_id, 0},
    };
    int rc = x1e_npu_invoke(s, h, X1E_NPU_SCALARS_MAKE(X1E_NPU_SKEL_METHOD_GEMM_FP16, 3, 1), args, 15000);
    double ref = (double)L * 0.01 * 0.02;
    printf("%-24s: rc=%d (0x%x) C[0]=%.4f ref=%.4f iovaA=0x%llx\n",
           label, rc, (unsigned)rc, (float)C[0], ref, (unsigned long long)bA.dsp_iova);
    x1e_npu_free(s, &bA); x1e_npu_free(s, &bB); x1e_npu_free(s, &bC);
    x1e_npu_module_close(s, h);
    x1e_npu_close(s);
}

int main(void) {
    run_one("GEMM 768x768 HMX",       768, 0, 0);
    run_one("GEMM 960x960 HMX",       960, 0, 0);
    run_one("GEMM 1024x1024 HVX",    1024, X1E_NPU_GEMM_FLAG_FORCE_HVX, 0);
    run_one("GEMM 1024x1024 HMX",    1024, 0, 0);
    run_one("GEMM 512x512 2Mbuf",     512, 0, 2*1024*1024);
    return 0;
}
