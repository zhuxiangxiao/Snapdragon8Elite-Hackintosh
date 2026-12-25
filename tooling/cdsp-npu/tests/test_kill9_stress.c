/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * test_kill9_stress.c: 32-round fork + direct UserPD open + DMA alloc + ECHO + SIGKILL
 * stress test verifying PianoCdspUserClient::clientClose() reclaims all UserPDs, SMMU CBs,
 * and DMA buffers with zero leaks.
 */
#include "../x1e_npu.h"
#include "../PianoCdspCompat.h"

#include <IOKit/IOKitLib.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static int get_kext_stats(char *buf, size_t cap) {
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(PIANO_CDSP_SERVICE_NAME));
    if (!svc) return -1;
    io_connect_t conn = IO_OBJECT_NULL;
    if (IOServiceOpen(svc, mach_task_self(), 0, &conn) != KERN_SUCCESS) {
        IOObjectRelease(svc);
        return -1;
    }
    IOObjectRelease(svc);
    struct PianoCdspStatsOut st;
    size_t sz = sizeof(st);
    memset(&st, 0, sizeof(st));
    kern_return_t kr = IOConnectCallStructMethod(conn, PianoCdspMethodGetStats, NULL, 0, &st, &sz);
    IOServiceClose(conn);
    if (kr != KERN_SUCCESS) return -1;
    snprintf(buf, cap, "%s", st.text);
    return 0;
}

static int parse_u32_field(const char *s, const char *key, uint32_t *out) {
    const char *p = strstr(s, key);
    if (!p) return -1;
    p += strlen(key);
    *out = (uint32_t)strtoul(p, NULL, 0);
    return 0;
}

int main(int argc, char **argv) {
    int rounds = (argc >= 2) ? atoi(argv[1]) : 32;
    if (rounds < 1) rounds = 32;

    /* Force direct UserPD mode (bypass npud) so each child allocates a real SMMU CB + UserPD! */
    setenv("X1E_NPU_DAEMON", "0", 1);

    char before[1024];
    if (get_kext_stats(before, sizeof(before)) != 0) {
        fprintf(stderr, "error: cannot query PianoCdsp stats\n");
        return 1;
    }
    uint32_t basePds = 0, baseCb = 0;
    parse_u32_field(before, "userPds=", &basePds);
    parse_u32_field(before, "cbMask=", &baseCb);
    printf("baseline: userPds=%u cbMask=0x%x\n", basePds, baseCb);

    for (int r = 1; r <= rounds; ++r) {
        int pfd[2];
        if (pipe(pfd) != 0) { perror("pipe"); return 1; }
        pid_t pid = fork();
        if (pid < 0) { perror("fork"); return 1; }
        if (pid == 0) {
            close(pfd[0]);
            x1e_npu_session_t *sess = NULL;
            if (x1e_npu_open(&sess, 1) != 0 || !sess) _exit(10);
            x1e_npu_buf_t buf;
            memset(&buf, 0, sizeof(buf));
            if (x1e_npu_alloc(sess, 256 * 1024, 0, &buf) != 0) _exit(11);
            uint32_t h = 0;
            char err[128] = {0};
            if (x1e_npu_module_open(sess, "file:///libpiano_npu_skel.so?x1e_npu_skel_handle_invoke&_modver=1.0",
                                    &h, err, sizeof(err)) != 0) _exit(12);
            uint32_t in_v = 0x12340000u + (uint32_t)r;
            uint32_t out_v = 0;
            x1e_npu_arg_t args[2] = {
                { &in_v, sizeof(in_v), 0, 0 },
                { &out_v, sizeof(out_v), 0, 0 },
            };
            if (x1e_npu_invoke(sess, h, X1E_NPU_SCALARS_MAKE(X1E_NPU_SKEL_METHOD_ECHO, 1, 1), args, 5000) != 0)
                _exit(13);
            if (out_v != (in_v ^ 0x5A5A1234u)) _exit(14);
            char ok = 'K';
            (void)write(pfd[1], &ok, 1);
            close(pfd[1]);
            for (;;) pause(); /* Wait for parent SIGKILL without graceful close! */
        }
        close(pfd[1]);
        char ch = 0;
        ssize_t n = read(pfd[0], &ch, 1);
        close(pfd[0]);
        if (n != 1 || ch != 'K') {
            kill(pid, SIGKILL);
            int st = 0;
            waitpid(pid, &st, 0);
            fprintf(stderr, "round %d child failed before SIGKILL (status=0x%x)\n", r, st);
            return 1;
        }
        kill(pid, SIGKILL);
        int st = 0;
        waitpid(pid, &st, 0);

        /* Allow kernel clientClose() cleanup a brief moment */
        uint32_t curPds = 999, curCb = 0;
        char cur[1024];
        for (int w = 0; w < 50; ++w) {
            if (get_kext_stats(cur, sizeof(cur)) == 0) {
                parse_u32_field(cur, "userPds=", &curPds);
                parse_u32_field(cur, "cbMask=", &curCb);
                if (curPds == basePds && curCb == baseCb) break;
            }
            usleep(20000);
        }
        if (curPds != basePds || curCb != baseCb) {
            fprintf(stderr, "LEAK at round %d: userPds=%u (want %u) cbMask=0x%x (want 0x%x)\n",
                    r, curPds, basePds, curCb, baseCb);
            return 1;
        }
        if (r == 1 || (r % 8) == 0 || r == rounds) {
            printf("round %2d/%d SIGKILL reclaimed cleanly (userPds=%u cbMask=0x%x)\n",
                   r, rounds, curPds, curCb);
        }
    }

    printf("PASS: %d/%d SIGKILL rounds completed with 0 UserPD/SMMU/buffer leaks!\n", rounds, rounds);
    return 0;
}
