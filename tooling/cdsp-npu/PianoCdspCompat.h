/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * PianoCdspCompat.h: Maps X1ECdsp / X1EFastRpc userspace symbols to
 * SM8750 PianoCdsp kernel ABI (drivers/PianoCdsp/PianoCdspAbi.h) and
 * reverse listener core (drivers/PianoCdsp/PianoFastRpcCore.h).
 */
#ifndef PIANO_CDSP_COMPAT_H
#define PIANO_CDSP_COMPAT_H

#include "../../drivers/PianoCdsp/PianoCdspAbi.h"
#include "../../drivers/PianoCdsp/PianoFastRpcCore.h"

#define X1E_CDSP_SERVICE_NAME        PIANO_CDSP_SERVICE_NAME
#define X1E_CDSP_ABI_VERSION         PIANO_CDSP_ABI_VERSION
#define X1E_CDSP_MAX_INVOKE_ARGS     PIANO_CDSP_MAX_INVOKE_ARGS
#define X1E_ANE_MAX_STRUCT           PIANO_ANE_MAX_STRUCT

#define X1ECdspMethodGetInfo         PianoCdspMethodGetInfo
#define X1ECdspMethodInitAttach      PianoCdspMethodInitAttach
#define X1ECdspMethodInitCreate      PianoCdspMethodInitCreate
#define X1ECdspMethodBufAlloc        PianoCdspMethodBufAlloc
#define X1ECdspMethodBufImport       PianoCdspMethodBufImport
#define X1ECdspMethodBufFree         PianoCdspMethodBufFree
#define X1ECdspMethodInvoke          PianoCdspMethodInvoke
#define X1ECdspMethodPerfVote        PianoCdspMethodPerfVote
#define X1ECdspMethodAneDequeue      PianoCdspMethodAneDequeue
#define X1ECdspMethodAneComplete     PianoCdspMethodAneComplete
#define X1ECdspMethodSurfaceRW       PianoCdspMethodSurfaceRW

#define X1ECdspPdRoot                PianoCdspPdRoot
#define X1ECdspPdUser                PianoCdspPdUser
#define X1ECdspPdSensors             PianoCdspPdSensors

#define X1E_CDSP_ATTR_UNSIGNED_MODULE PIANO_CDSP_ATTR_UNSIGNED_MODULE
#define X1E_CDSP_MEM_FLAG_CONTIG      PIANO_CDSP_MEM_FLAG_CONTIG
#define X1E_CDSP_MEM_FLAG_STATIC_RO   PIANO_CDSP_MEM_FLAG_STATIC_RO
#define X1E_CDSP_MEM_FLAG_DSP_ONLY    PIANO_CDSP_MEM_FLAG_DSP_ONLY
#define X1E_CDSP_IMPORT_IOSURFACE     PIANO_CDSP_IMPORT_IOSURFACE

#define X1ECdspInfo                  PianoCdspInfo
#define X1ECdspAttachArgs            PianoCdspAttachArgs
#define X1ECdspCreateArgs            PianoCdspCreateArgs
#define X1ECdspBufAllocIn            PianoCdspBufAllocIn
#define X1ECdspBufAllocOut           PianoCdspBufAllocOut
#define X1ECdspBufImportIn           PianoCdspBufImportIn
#define X1ECdspBufImportOut          PianoCdspBufImportOut
#define X1ECdspBufFreeIn             PianoCdspBufFreeIn
#define X1ECdspInvokeArg             PianoCdspInvokeArg
#define X1ECdspInvokeIn              PianoCdspInvokeIn
#define X1ECdspInvokeOut             PianoCdspInvokeOut
#define X1ECdspPerfVoteIn            PianoCdspPerfVoteIn
#define X1ECdspSurfaceRWIn           PianoCdspSurfaceRWIn
#define X1ECdspSurfaceRWOut          PianoCdspSurfaceRWOut
#define X1ECdspAneDequeueIn          PianoCdspAneDequeueIn
#define X1ECdspAneReq                PianoCdspAneReq
#define X1ECdspAneResp               PianoCdspAneResp

#define X1E_FRPC_HANDLE_REMOTECTL     PIANO_FRPC_HANDLE_REMOTECTL
#define X1E_FRPC_HANDLE_INIT          PIANO_FRPC_HANDLE_INIT
#define X1E_FRPC_HANDLE_LISTENER      PIANO_FRPC_HANDLE_LISTENER
#define X1E_FRPC_LISTENER_INIT2       PIANO_FRPC_LISTENER_INIT2
#define X1E_FRPC_LISTENER_NEXT2       PIANO_FRPC_LISTENER_NEXT2
#define X1E_FRPC_LISTENER_GET_INBUFS2 PIANO_FRPC_LISTENER_GET_INBUFS2
#define X1E_FRPC_AEE_SUCCESS          PIANO_FRPC_AEE_SUCCESS
#define X1E_FRPC_AEE_EFAILED          PIANO_FRPC_AEE_EFAILED
#define X1E_FRPC_AEE_ENOMEMORY        PIANO_FRPC_AEE_ENOMEMORY
#define X1E_FRPC_AEE_EUNSUPPORTED     PIANO_FRPC_AEE_EUNSUPPORTED
#define X1E_FRPC_AEE_EBADPARM         PIANO_FRPC_AEE_EBADPARM
#define X1E_FRPC_AEE_ENOENT           PIANO_FRPC_AEE_ENOENT

#define X1EFrpcStat                   PianoFrpcStat
#define X1EAppsStdOps                 PianoAppsStdOps
#define x1e_frpc_dispatch_reverse     piano_frpc_dispatch_reverse

#endif /* PIANO_CDSP_COMPAT_H */
