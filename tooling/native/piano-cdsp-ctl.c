/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * piano-cdsp-ctl: Control and status CLI for PianoCdsp (SM8750 Hexagon V79 CDSP).
 * Usage: piano-cdsp-ctl [info | status | survey | boot | reset | stats | coherent 0|1]
 */
#include <IOKit/IOKitLib.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../drivers/PianoCdsp/PianoCdspAbi.h"

static io_connect_t open_cdsp(void)
{
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(PIANO_CDSP_SERVICE_NAME));
    if (!svc) {
        fprintf(stderr, "error: %s service not found in IORegistry\n", PIANO_CDSP_SERVICE_NAME);
        return IO_OBJECT_NULL;
    }
    io_connect_t conn = IO_OBJECT_NULL;
    kern_return_t kr = IOServiceOpen(svc, mach_task_self(), 0, &conn);
    IOObjectRelease(svc);
    if (kr != KERN_SUCCESS) {
        fprintf(stderr, "error: IOServiceOpen(%s) failed: 0x%x\n", PIANO_CDSP_SERVICE_NAME, kr);
        return IO_OBJECT_NULL;
    }
    return conn;
}

int main(int argc, char **argv)
{
    const char *cmd = (argc >= 2) ? argv[1] : "status";
    io_connect_t conn = open_cdsp();
    if (!conn) return 1;

    kern_return_t kr = KERN_SUCCESS;
    if (strcmp(cmd, "info") == 0) {
        struct PianoCdspInfo info;
        size_t outSz = sizeof(info);
        memset(&info, 0, sizeof(info));
        kr = IOConnectCallStructMethod(conn, PianoCdspMethodGetInfo, NULL, 0, &info, &outSz);
        if (kr != KERN_SUCCESS) {
            fprintf(stderr, "GetInfo failed: 0x%x\n", kr);
            IOServiceClose(conn);
            return 1;
        }
        printf("abi=%u ready=%u glinkUp=%u cb=%u bank=%u sid=0x%x pdMode=%u cid=%d inv=%llu mapped=%llu\n",
               info.abiVersion, info.cdspReady, info.glinkUp, info.cbReg, info.smmuBank,
               info.sid, info.pdMode, info.clientId,
               (unsigned long long)info.invokeCount, (unsigned long long)info.mappedBytes);
    } else if (strcmp(cmd, "stats") == 0) {
        struct PianoCdspStatsOut st;
        size_t outSz = sizeof(st);
        memset(&st, 0, sizeof(st));
        kr = IOConnectCallStructMethod(conn, PianoCdspMethodGetStats, NULL, 0, &st, &outSz);
        if (kr != KERN_SUCCESS) {
            fprintf(stderr, "GetStats failed: 0x%x\n", kr);
            IOServiceClose(conn);
            return 1;
        }
        printf("%s\n", st.text);
    } else if (strcmp(cmd, "coherent") == 0 && argc >= 3) {
        struct PianoCdspConfigIn cfg;
        memset(&cfg, 0, sizeof(cfg));
        cfg.coherent = (uint32_t)atoi(argv[2]);
        kr = IOConnectCallStructMethod(conn, PianoCdspMethodSetConfig, &cfg, sizeof(cfg), NULL, NULL);
        if (kr != KERN_SUCCESS) {
            fprintf(stderr, "SetConfig failed: 0x%x\n", kr);
            IOServiceClose(conn);
            return 1;
        }
        printf("coherent=%u\n", cfg.coherent);
    } else if (strcmp(cmd, "dump-dsp") == 0 && argc >= 4) {
        uint32_t slot = (strcmp(argv[2], "b") == 0) ? 1u : 0u;
        const char *outPath = argv[3];
        struct PianoCdspDspPartReadIn q;
        struct PianoCdspDspPartReadOut qo;
        memset(&q, 0, sizeof(q));
        memset(&qo, 0, sizeof(qo));
        q.slot = slot;
        q.blockCount = 0u;
        size_t outSz = sizeof(qo);
        kr = IOConnectCallStructMethod(conn, PianoCdspMethodReadDspPart, &q, sizeof(q), &qo, &outSz);
        if (kr != KERN_SUCCESS || qo.totalBlocks == 0) {
            fprintf(stderr, "ReadDspPart query failed: 0x%x blocks=%llu\n", kr, (unsigned long long)qo.totalBlocks);
            IOServiceClose(conn);
            return 1;
        }
        FILE *fp = fopen(outPath, "wb");
        if (!fp) {
            perror("fopen");
            IOServiceClose(conn);
            return 1;
        }
        uint8_t *buf = malloc(64u * 4096u);
        if (!buf) {
            fclose(fp);
            IOServiceClose(conn);
            return 1;
        }
        uint64_t lba = 0;
        while (lba < qo.totalBlocks) {
            uint32_t cnt = (qo.totalBlocks - lba > 64u) ? 64u : (uint32_t)(qo.totalBlocks - lba);
            q.slot = slot;
            q.blockCount = cnt;
            q.lba = lba;
            q.userVa = (uint64_t)(uintptr_t)buf;
            outSz = sizeof(qo);
            kr = IOConnectCallStructMethod(conn, PianoCdspMethodReadDspPart, &q, sizeof(q), &qo, &outSz);
            if (kr != KERN_SUCCESS || qo.blocksRead != cnt) {
                fprintf(stderr, "ReadDspPart failed at lba=%llu: 0x%x\n", (unsigned long long)lba, kr);
                free(buf);
                fclose(fp);
                IOServiceClose(conn);
                return 1;
            }
            if (fwrite(buf, 4096u, cnt, fp) != cnt) {
                perror("fwrite");
                free(buf);
                fclose(fp);
                IOServiceClose(conn);
                return 1;
            }
            lba += cnt;
        }
        free(buf);
        fclose(fp);
        printf("dumped dsp_%s (LUN %u, %llu blocks = %llu MiB) -> %s\n",
               slot ? "b" : "a", qo.lun, (unsigned long long)qo.totalBlocks,
               (unsigned long long)(qo.totalBlocks * 4096ULL / (1024ULL * 1024ULL)), outPath);
    } else {
        struct PianoCdspPasCtlIn in;
        struct PianoCdspPasCtlOut out;
        memset(&in, 0, sizeof(in));
        memset(&out, 0, sizeof(out));
        if (strcmp(cmd, "status") == 0) in.op = 0u;
        else if (strcmp(cmd, "survey") == 0) in.op = 1u;
        else if (strcmp(cmd, "boot") == 0) in.op = 2u;
        else if (strcmp(cmd, "reset") == 0) in.op = 3u;
        else {
            fprintf(stderr, "usage: %s [info|status|survey|boot|reset|stats|coherent 0|1]\n", argv[0]);
            IOServiceClose(conn);
            return 2;
        }
        size_t outSz = sizeof(out);
        kr = IOConnectCallStructMethod(conn, PianoCdspMethodBootPas, &in, sizeof(in), &out, &outSz);
        if (kr != KERN_SUCCESS) {
            fprintf(stderr, "BootPas(op=%u) failed: 0x%x\n", in.op, kr);
            IOServiceClose(conn);
            return 1;
        }
        printf("stage=%d lastErr=%d glinkUp=%u rootPdStage=%u\n%s\n",
               out.stage, out.lastErr, out.glinkUp, out.rootPdStage, out.summary);
    }

    IOServiceClose(conn);
    return 0;
}
