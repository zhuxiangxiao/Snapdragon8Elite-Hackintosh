/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * piano_ane_stat.c: CLI telemetry viewer for PianoCdsp kext + piano-npud + piano-aned.
 * Queries PianoCdspMethodGetStats via IOKit and PianoThermal from IORegistry (zero static sysctls).
 */
#include "../x1e_npu.h"
#include "../npud/x1e_npud_proto.h"
#include "../PianoCdspCompat.h"
#include "x1e_ane_stats.h"

#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

static int query_kext_stats(char *buf, size_t cap) {
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(PIANO_CDSP_SERVICE_NAME));
    if (!svc) return -1;
    io_connect_t conn = IO_OBJECT_NULL;
    kern_return_t kr = IOServiceOpen(svc, mach_task_self(), 0, &conn);
    IOObjectRelease(svc);
    if (kr != KERN_SUCCESS) return -1;

    struct PianoCdspStatsOut st;
    size_t outSz = sizeof(st);
    memset(&st, 0, sizeof(st));
    kr = IOConnectCallStructMethod(conn, PianoCdspMethodGetStats, NULL, 0, &st, &outSz);
    IOServiceClose(conn);
    if (kr != KERN_SUCCESS) return -1;
    snprintf(buf, cap, "%s", st.text);
    return 0;
}

static int query_thermal_nsp(char *buf, size_t cap) {
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("PianoThermal"));
    if (!svc) return -1;
    CFTypeRef ref = IORegistryEntryCreateCFProperty(svc, CFSTR("TemperaturesDeciC"), kCFAllocatorDefault, 0);
    IOObjectRelease(svc);
    if (!ref || CFGetTypeID(ref) != CFDictionaryGetTypeID()) {
        if (ref) CFRelease(ref);
        return -1;
    }
    CFDictionaryRef d = (CFDictionaryRef)ref;
    int32_t nsp = 0, gpu = 0, cpu0 = 0;
    CFNumberRef n;
    if ((n = (CFNumberRef)CFDictionaryGetValue(d, CFSTR("nsp"))) && CFGetTypeID(n) == CFNumberGetTypeID())
        CFNumberGetValue(n, kCFNumberSInt32Type, &nsp);
    if ((n = (CFNumberRef)CFDictionaryGetValue(d, CFSTR("gpu"))) && CFGetTypeID(n) == CFNumberGetTypeID())
        CFNumberGetValue(n, kCFNumberSInt32Type, &gpu);
    if ((n = (CFNumberRef)CFDictionaryGetValue(d, CFSTR("cpu0"))) && CFGetTypeID(n) == CFNumberGetTypeID())
        CFNumberGetValue(n, kCFNumberSInt32Type, &cpu0);
    CFRelease(ref);
    snprintf(buf, cap, "nsp=%.1fC gpu=%.1fC cpu0=%.1fC", nsp / 10.0, gpu / 10.0, cpu0 / 10.0);
    return 0;
}

static int read_exact(int fd, void *buf, size_t len) {
    uint8_t *p = (uint8_t *)buf;
    size_t got = 0u;
    while (got < len) {
        ssize_t n = recv(fd, p + got, len - got, 0);
        if (n == 0) return -1;
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        got += (size_t)n;
    }
    return 0;
}

static int write_exact(int fd, const void *buf, size_t len) {
    const uint8_t *p = (const uint8_t *)buf;
    size_t sent = 0u;
    while (sent < len) {
        ssize_t n = send(fd, p + sent, len - sent, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        sent += (size_t)n;
    }
    return 0;
}

static int query_npud_stats(x1e_npud_stats_resp_t *out) {
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct timeval tv = { 2, 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", X1E_NPUD_SOCK_PATH);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(fd);
        return -1;
    }

    x1e_npud_hdr_t req = { X1E_NPUD_MAGIC, X1E_NPUD_CMD_STATS, 0u, 0, 0u };
    if (write_exact(fd, &req, sizeof(req)) != 0) {
        close(fd);
        return -1;
    }
    x1e_npud_hdr_t resp;
    if (read_exact(fd, &resp, sizeof(resp)) != 0 ||
        resp.magic != X1E_NPUD_MAGIC || resp.cmd != X1E_NPUD_CMD_STATS ||
        resp.status != 0 || resp.payload_len != sizeof(*out)) {
        close(fd);
        return -1;
    }
    int rc = read_exact(fd, out, sizeof(*out));
    close(fd);
    return rc;
}

static int read_bridge_stats(x1e_ane_bridge_stats_t *out) {
    int fd = open(X1E_ANE_BRIDGE_STATS_PATH, O_RDONLY);
    if (fd < 0) return -1;
    flock(fd, LOCK_SH);
    ssize_t n = read(fd, out, sizeof(*out));
    flock(fd, LOCK_UN);
    close(fd);
    if (n != (ssize_t)sizeof(*out) ||
        out->magic != X1E_ANE_BRIDGE_STATS_MAGIC ||
        out->version != X1E_ANE_BRIDGE_STATS_VER) {
        return -1;
    }
    return 0;
}

static void print_json_escaped(const char *s) {
    putchar('"');
    for (; *s; ++s) {
        if (*s == '"' || *s == '\\') putchar('\\');
        if ((unsigned char)*s >= 0x20u) putchar(*s);
    }
    putchar('"');
}

int main(int argc, char **argv) {
    int json_mode = 0;
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--json") == 0) {
            json_mode = 1;
        } else if (strcmp(argv[i], "--reset-bridge") == 0) {
            unlink(X1E_ANE_BRIDGE_STATS_PATH);
            printf("reset %s\n", X1E_ANE_BRIDGE_STATS_PATH);
            return 0;
        } else {
            fprintf(stderr, "Usage: %s [--json] [--reset-bridge]\n", argv[0]);
            return 1;
        }
    }

    char cdsp_stats[1024];
    int has_cdsp = (query_kext_stats(cdsp_stats, sizeof(cdsp_stats)) == 0);
    char tsens[128];
    int has_tsens = (query_thermal_nsp(tsens, sizeof(tsens)) == 0);

    x1e_npud_stats_resp_t npud;
    int has_npud = (query_npud_stats(&npud) == 0);

    x1e_ane_bridge_stats_t bridge;
    int has_bridge = (read_bridge_stats(&bridge) == 0);

    if (json_mode) {
        printf("{\n  \"kext_cdsp_stats\": ");
        if (has_cdsp) print_json_escaped(cdsp_stats); else printf("null");
        printf(",\n  \"tsens\": ");
        if (has_tsens) print_json_escaped(tsens); else printf("null");
        printf(",\n  \"npud\": ");
        if (!has_npud) {
            printf("{\"online\": false}");
        } else {
            printf("{\"online\": true, \"pid\": %u, \"uptime_sec\": %llu, \"hmx_ready\": %u, "
                   "\"mhz\": %u, \"vtcm_kb\": %u, \"active_clients\": %u, \"total_clients\": %u, "
                   "\"active_bufs\": %u, \"total_invokes\": %llu, \"total_invoke_errs\": %llu, "
                   "\"total_exec_graphs\": %llu, \"total_prepacks\": %llu}",
                   npud.daemon_pid, (unsigned long long)npud.uptime_sec, npud.hmx_ready,
                   npud.mhz, npud.vtcm_kb, npud.active_clients, npud.total_clients,
                   npud.active_bufs, (unsigned long long)npud.total_invokes,
                   (unsigned long long)npud.total_invoke_errs,
                   (unsigned long long)npud.total_exec_graphs,
                   (unsigned long long)npud.total_prepacks);
        }
        printf("\n}\n");
        return 0;
    }

    printf("=== Piano SM8750 NPU / ANE Telemetry ===\n");
    printf("kext  : %s\n", has_cdsp ? cdsp_stats : "unavailable");
    if (has_tsens) printf("tsens : %s\n", tsens);

    if (!has_npud) {
        printf("npud  : offline (%s)\n", X1E_NPUD_SOCK_PATH);
    } else {
        printf("npud  : online pid=%u uptime=%llus hmx=%u mhz=%u vtcm=%uKB activeClients=%u totalClients=%u activeBufs=%u\n",
               npud.daemon_pid, (unsigned long long)npud.uptime_sec, npud.hmx_ready,
               npud.mhz, npud.vtcm_kb, npud.active_clients, npud.total_clients, npud.active_bufs);
        printf("calls : total=%llu err=%llu exec_graph=%llu prepack=%llu | lat_us p50=%llu p95=%llu p99=%llu avg=%llu max=%llu\n",
               (unsigned long long)npud.total_invokes, (unsigned long long)npud.total_invoke_errs,
               (unsigned long long)npud.total_exec_graphs, (unsigned long long)npud.total_prepacks,
               (unsigned long long)npud.p50_us, (unsigned long long)npud.p95_us,
               (unsigned long long)npud.p99_us, (unsigned long long)npud.avg_us,
               (unsigned long long)npud.max_us);
        uint32_t nc = npud.n_client_stats;
        if (nc > X1E_NPUD_MAX_CLIENT_STATS) nc = X1E_NPUD_MAX_CLIENT_STATS;
        if (nc > 0u) {
            printf("clients:\n");
            for (uint32_t i = 0u; i < nc; ++i) {
                printf("  - %-28s invokes=%llu errs=%llu\n",
                       npud.clients[i].name,
                       (unsigned long long)npud.clients[i].invokes,
                       (unsigned long long)npud.clients[i].errors);
            }
        }
    }

    if (!has_bridge) {
        printf("bridge: no stats yet (%s)\n", X1E_ANE_BRIDGE_STATS_PATH);
    } else {
        printf("bridge: compile_ok=%llu compile_fallback=%llu eval_ok=%llu eval_err=%llu hostCopyBytes=%llu\n",
               (unsigned long long)bridge.compile_ok,
               (unsigned long long)bridge.compile_fallback,
               (unsigned long long)bridge.eval_ok,
               (unsigned long long)bridge.eval_err,
               (unsigned long long)bridge.host_copy_bytes);
    }
    return 0;
}
