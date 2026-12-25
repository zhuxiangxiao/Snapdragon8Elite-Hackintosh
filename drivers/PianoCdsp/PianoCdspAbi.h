/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * PianoCdspAbi.h: Shared kernel/userspace ABI for PianoCdsp (Qualcomm SM8750
 * Snapdragon 8 Elite Hexagon V79 CDSP / NPU FastRPC + ANE bridge on macOS 27).
 */
#ifndef PIANO_CDSP_ABI_H
#define PIANO_CDSP_ABI_H

#include <stdint.h>

#define PIANO_CDSP_SERVICE_NAME    "PianoCdsp"
#define PIANO_CDSP_ABI_VERSION     1u
#define PIANO_CDSP_MAX_INVOKE_ARGS 16u

enum {
    PianoCdspMethodGetInfo     = 0u,
    PianoCdspMethodInitAttach  = 1u,
    PianoCdspMethodInitCreate  = 2u,
    PianoCdspMethodBufAlloc    = 3u,
    PianoCdspMethodBufImport   = 4u,
    PianoCdspMethodBufFree     = 5u,
    PianoCdspMethodInvoke      = 6u,
    PianoCdspMethodPerfVote    = 7u,
    PianoCdspMethodAneDequeue  = 8u,
    PianoCdspMethodAneComplete = 9u,
    PianoCdspMethodSurfaceRW   = 10u,
    PianoCdspMethodBootPas     = 11u, /* SM8750 control (no static sysctl): 0=status, 1=survey, 2=bringup, 3=reset-refused */
    PianoCdspMethodSetConfig   = 12u, /* runtime knobs: coherent (0/1) */
    PianoCdspMethodGetStats    = 13u, /* formatted GLINK/listener/SMMU/ANE stats */
    PianoCdspMethodReadDspPart = 14u, /* admin-only read-only block read of dsp_a / dsp_b */
};

#define PIANO_ANE_MAX_STRUCT 3584u

enum {
    PianoCdspPdRoot    = 0u,
    PianoCdspPdUser    = 1u,
    PianoCdspPdSensors = 2u,
};

#define PIANO_CDSP_ATTR_UNSIGNED_MODULE (1u << 3)
#define PIANO_CDSP_MEM_FLAG_CONTIG      (1u << 0)
#define PIANO_CDSP_MEM_FLAG_STATIC_RO   (1u << 1)
#define PIANO_CDSP_MEM_FLAG_DSP_ONLY    (1u << 2)
#define PIANO_CDSP_IMPORT_IOSURFACE     (1u << 0)

struct PianoCdspInfo {
    uint32_t abiVersion;
    uint32_t cdspReady;
    uint32_t glinkUp;
    uint32_t cbReg;
    uint32_t smmuBank;
    uint32_t sid;
    uint32_t pdMode;
    int32_t  clientId;
    uint64_t invokeCount;
    uint64_t mappedBytes;
};

struct PianoCdspAttachArgs {
    uint32_t pd;          /* PianoCdspPdRoot / Sensors */
    uint32_t reserved;
    int32_t  dspRet;
    int32_t  clientId;
};

struct PianoCdspCreateArgs {
    uint64_t shellUserVa; /* user buffer holding fastrpc_shell_unsigned_3 */
    uint32_t shellLen;
    uint32_t attrs;       /* e.g. PIANO_CDSP_ATTR_UNSIGNED_MODULE */
    uint32_t sigLen;
    uint32_t initMemBytes;/* 0 -> auto max(4 MiB, shellLen * 4) */
    char     comm[32];    /* process name */
    int32_t  dspRet;      /* [out] */
    int32_t  clientId;    /* [out] */
};

struct PianoCdspBufAllocIn {
    uint64_t size;
    uint32_t flags;       /* PIANO_CDSP_MEM_FLAG_* */
    uint32_t reserved;
};

struct PianoCdspBufAllocOut {
    uint32_t bufId;
    uint32_t cpuToken;    /* pass to IOConnectMapMemory(..., cpuToken, ...) */
    uint64_t dspIova;     /* 64-bit DSP address: ((uint64_t)cbReg << 32) | iova32 */
    uint64_t alignedSize;
};

struct PianoCdspBufImportIn {
    uint64_t userVaOrSurfaceId; /* user VA or IOSurfaceID when PIANO_CDSP_IMPORT_IOSURFACE */
    uint64_t size;
    uint32_t flags;
    uint32_t reserved;
};

struct PianoCdspBufImportOut {
    uint32_t bufId;
    uint32_t reserved;
    uint64_t dspIova;
    uint64_t alignedSize;
};

struct PianoCdspBufFreeIn {
    uint32_t bufId;
    uint32_t reserved;
};

struct PianoCdspInvokeArg {
    uint64_t ptr;         /* user VA (inline) or offset within bufId (when bufId != 0) */
    uint64_t length;
    uint32_t bufId;       /* 0 = inline copy, != 0 = zero-copy mapped DMA buffer */
    uint32_t attr;
};

struct PianoCdspInvokeIn {
    uint32_t handle;
    uint32_t sc;
    uint32_t timeoutMs;
    uint32_t flags;
    struct PianoCdspInvokeArg args[PIANO_CDSP_MAX_INVOKE_ARGS];
};

struct PianoCdspInvokeOut {
    int32_t  dspRet;
    uint32_t reserved;
};

struct PianoCdspPerfVoteIn {
    uint32_t enable;      /* 1 = boost NSP + DDR BW floor, 0 = release */
    uint32_t nspLevel;    /* 0 = max */
};

struct PianoCdspSurfaceRWIn {
    uint32_t surfaceId;
    uint32_t op;          /* 0 = read (IOSurface -> userVa), 1 = write (userVa -> IOSurface) */
    uint64_t offset;
    uint64_t len;
    uint64_t userVa;
};

struct PianoCdspSurfaceRWOut {
    uint64_t bytesDone;
    uint64_t surfaceCap;
};

struct PianoCdspAneDequeueIn {
    uint32_t timeoutMs;
    uint32_t reserved;
};

struct PianoCdspAneReq {
    uint64_t reqId;
    uint32_t pid;
    uint32_t ucType;
    uint32_t selector;
    uint32_t isAsync;
    uint32_t scalarInCnt;
    uint32_t structInSz;
    uint32_t structOutCap;
    uint32_t reserved;
    uint64_t scalarIn[16];
    uint8_t  structIn[PIANO_ANE_MAX_STRUCT];
};

struct PianoCdspAneResp {
    uint64_t reqId;
    int32_t  kr;
    uint32_t sendAsync;
    int32_t  asyncStatus;
    uint32_t asyncRefCnt;
    uint32_t scalarOutCnt;
    uint32_t structOutSz;
    uint64_t scalarOut[16];
    uint64_t asyncRefs[16];
    uint8_t  structOut[PIANO_ANE_MAX_STRUCT];
};

struct PianoCdspPasCtlIn {
    uint32_t op;          /* 0 = status, 1 = survey, 2 = bringup, 3 = clear refused fuse */
    uint32_t reserved;
};

struct PianoCdspPasCtlOut {
    int32_t  stage;
    int32_t  lastErr;
    uint32_t glinkUp;
    uint32_t rootPdStage;
    char     summary[512];
};

struct PianoCdspConfigIn {
    uint32_t coherent;    /* 0 = explicit cleanDcache, 1 = dsb ish (dma-coherent fastpath) */
    uint32_t reserved;
};

struct PianoCdspStatsOut {
    char     text[1024];
};

struct PianoCdspDspPartReadIn {
    uint32_t slot;        /* 0 = dsp_a, 1 = dsp_b */
    uint32_t blockCount;  /* 0 = query size only, 1..64 = read 4 KiB blocks */
    uint64_t lba;         /* starting 4 KiB block inside partition */
    uint64_t userVa;      /* user destination buffer (blockCount * 4096 bytes) */
};

struct PianoCdspDspPartReadOut {
    uint64_t totalBlocks;
    uint32_t lun;
    uint32_t blocksRead;
};

#if defined(__cplusplus)
static_assert(sizeof(struct PianoCdspAneReq) <= 4096u, "PianoCdspAneReq exceeds inline IOKit 4KB limit");
static_assert(sizeof(struct PianoCdspAneResp) <= 4096u, "PianoCdspAneResp exceeds inline IOKit 4KB limit");
static_assert(sizeof(struct PianoCdspPasCtlOut) <= 4096u, "PianoCdspPasCtlOut exceeds inline IOKit 4KB limit");
static_assert(sizeof(struct PianoCdspStatsOut) <= 4096u, "PianoCdspStatsOut exceeds inline IOKit 4KB limit");
#else
_Static_assert(sizeof(struct PianoCdspAneReq) <= 4096u, "PianoCdspAneReq exceeds inline IOKit 4KB limit");
_Static_assert(sizeof(struct PianoCdspAneResp) <= 4096u, "PianoCdspAneResp exceeds inline IOKit 4KB limit");
_Static_assert(sizeof(struct PianoCdspPasCtlOut) <= 4096u, "PianoCdspPasCtlOut exceeds inline IOKit 4KB limit");
_Static_assert(sizeof(struct PianoCdspStatsOut) <= 4096u, "PianoCdspStatsOut exceeds inline IOKit 4KB limit");
#endif

#endif /* PIANO_CDSP_ABI_H */
