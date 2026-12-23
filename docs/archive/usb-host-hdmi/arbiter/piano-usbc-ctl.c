/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Copyright (c) 2026 Leo Zhang. */
/* piano-usbc-ctl: standalone C11 native arm64e utility for machdep.piano_usbc.*
 * (PianoPower's USB-C connector arbiter, package/include/PianoUsbcArbiter.h).
 *
 * Usage:
 *   piano-usbc-ctl [state]               Print connector plan, leases and switches
 *   piano-usbc-ctl arms                  List named safety/bring-up arms
 *   piano-usbc-ctl arm NAME [LEASE_S|--lease N]  Set lease_s FIRST, switches middle, renew=1 LAST
 *   piano-usbc-ctl set SWITCH VALUE      Set one switch (-1 = boot value) and renew=1
 *   piano-usbc-ctl renew                 Renew the dead-man timer (renew=1)
 *   piano-usbc-ctl keep [EVERY_S]        Renew every EVERY_S s (default 20); writes 'off' on SIGINT/SIGTERM/SIGHUP/SIGQUIT
 *   piano-usbc-ctl off                   Immediately turn off all function switches (host, dp, source, sinkhost, drswap)
 *   piano-usbc-ctl reset                 Reset every switch back to its boot value (reset=1)
 */
#if !defined(__APPLE__) || defined(PIANO_USBC_CTL_TEST)
#define _POSIX_C_SOURCE 200809L
#endif
#include <errno.h>
#include <limits.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <time.h>
#include <unistd.h>

#if defined(__APPLE__) && !defined(PIANO_USBC_CTL_TEST)
#include <sys/sysctl.h>
#endif

#ifdef PIANO_USBC_CTL_TEST
#include <fcntl.h>
#include <sys/wait.h>
#endif

#define NODE_PREFIX "machdep.piano_usbc."

typedef struct {
    const char *name;
    int32_t value;
} SwitchAssign;

typedef struct {
    const char *name;
    const SwitchAssign *assigns;
    size_t count;
    int requires_timer;
} ArmSpec;

static const SwitchAssign kArmOff[] = {
    {"host", 0}, {"dp", 0}, {"source", 0}, {"sinkhost", 0}, {"drswap", 0},
};
static const SwitchAssign kArmA1Otg[] = {
    {"host", 1}, {"host_deadline_s", 120}, {"strict", 1}, {"source", 1}, {"sinkhost", 0}, {"drswap", 0}, {"dp", 0},
};
static const SwitchAssign kArmA1OtgRep[] = {
    {"host", 1}, {"host_deadline_s", 120}, {"strict", 1}, {"source", 1}, {"sinkhost", 0}, {"drswap", 0}, {"dp", 0}, {"repeater", 1},
};
static const SwitchAssign kArmA2Dock[] = {
    {"host", 2}, {"host_deadline_s", 60}, {"strict", 1}, {"source", 0}, {"sinkhost", 1}, {"drswap", 0}, {"dp", 3}, {"lanes", 0}, {"dio_usb", 1},
};
static const SwitchAssign kArmA2DockDio0[] = {
    {"host", 2}, {"host_deadline_s", 60}, {"strict", 1}, {"source", 0}, {"sinkhost", 1}, {"drswap", 0}, {"dp", 3}, {"lanes", 0}, {"dio_usb", 0},
};
static const SwitchAssign kArmA2HostOnly[] = {
    {"host", 2}, {"host_deadline_s", 60}, {"strict", 1}, {"source", 0}, {"sinkhost", 1}, {"drswap", 0}, {"dp", 0},
};
static const SwitchAssign kArmA2DpOnly[] = {
    {"host", 0}, {"source", 0}, {"sinkhost", 0}, {"drswap", 0}, {"dp", 3}, {"lanes", 0}, {"dio_usb", 1},
};
static const SwitchAssign kArmA2DpProbe[] = {
    {"host", 0}, {"source", 0}, {"sinkhost", 0}, {"drswap", 0}, {"dp", 1}, {"lanes", 0}, {"dio_usb", 1},
};
static const SwitchAssign kArmA2DpTrain[] = {
    {"host", 0}, {"source", 0}, {"sinkhost", 0}, {"drswap", 0}, {"dp", 2}, {"lanes", 0}, {"dio_usb", 1},
};
static const SwitchAssign kArmA4DpOff[] = {
    {"dp", 0},
};
static const SwitchAssign kArmA4HostOff[] = {
    {"host", 0},
};
static const SwitchAssign kArmA5DrSwap[] = {
    {"host", 2}, {"host_deadline_s", 60}, {"strict", 1}, {"source", 0}, {"sinkhost", 1}, {"drswap", 1}, {"dp", 3}, {"lanes", 0}, {"dio_usb", 1},
};
static const SwitchAssign kArmA6PinD[] = {
    {"host", 2}, {"host_deadline_s", 60}, {"strict", 1}, {"source", 0}, {"sinkhost", 1}, {"drswap", 0}, {"dp", 3}, {"lanes", 2}, {"dio_usb", 1},
};

#define ARM_ENTRY(n, arr, req) { (n), (arr), sizeof(arr) / sizeof((arr)[0]), (req) }
static const ArmSpec kArms[] = {
    ARM_ENTRY("off", kArmOff, 0),
    ARM_ENTRY("a1-otg", kArmA1Otg, 1),
    ARM_ENTRY("a1-otg-rep", kArmA1OtgRep, 1),
    ARM_ENTRY("a2-dock", kArmA2Dock, 1),
    ARM_ENTRY("a2-dock-dio0", kArmA2DockDio0, 1),
    ARM_ENTRY("a2-host-only", kArmA2HostOnly, 1),
    ARM_ENTRY("a2-dp-only", kArmA2DpOnly, 1),
    ARM_ENTRY("a2-dp-probe", kArmA2DpProbe, 1),
    ARM_ENTRY("a2-dp-train", kArmA2DpTrain, 1),
    ARM_ENTRY("a4-dp-off", kArmA4DpOff, 0),
    ARM_ENTRY("a4-host-off", kArmA4HostOff, 0),
    ARM_ENTRY("a5-drswap", kArmA5DrSwap, 1),
    ARM_ENTRY("a6-pin-d", kArmA6PinD, 1),
};
static const size_t kArmCount = sizeof(kArms) / sizeof(kArms[0]);

static int parse_int32(const char *s, int32_t *out)
{
    if (!s || !*s) return -1;
    errno = 0;
    char *end = NULL;
    long v = strtol(s, &end, 10);
    if (errno != 0 || end == s || *end != '\0' || v < INT32_MIN || v > INT32_MAX) return -1;
    *out = (int32_t)v;
    return 0;
}

static int switch_valid(const char *name, int32_t v)
{
    if (!name) return 0;
    if (v == -1) {
        static const char *const unsettable[] = {
            "host", "host_deadline_s", "strict", "sinkhost", "repeater", "source",
            "drswap", "dp", "lanes", "dio_usb", "lease_s", "nopan",
        };
        for (size_t i = 0; i < sizeof(unsettable) / sizeof(unsettable[0]); ++i) {
            if (strcmp(name, unsettable[i]) == 0) return 1;
        }
        return 0;
    }
    if (strcmp(name, "host") == 0) return v >= 0 && v <= 2;
    if (strcmp(name, "host_deadline_s") == 0) return v >= 1 && v <= 3600;
    if (strcmp(name, "lease_s") == 0) return v >= 0 && v <= 3600;
    if (strcmp(name, "dp") == 0) return v >= 0 && v <= 3;
    if (strcmp(name, "lanes") == 0) return v == 0 || v == 2 || v == 4;
    if (strcmp(name, "strict") == 0 || strcmp(name, "sinkhost") == 0 ||
        strcmp(name, "repeater") == 0 || strcmp(name, "source") == 0 ||
        strcmp(name, "drswap") == 0 || strcmp(name, "dio_usb") == 0 ||
        strcmp(name, "nopan") == 0) {
        return v == 0 || v == 1;
    }
    return 0;
}

#ifdef PIANO_USBC_CTL_TEST
static unsigned g_test_renews = 0;

static int test_run_sysctl(const char *arg1, const char *arg2, char *out, size_t cap)
{
    const char *sysctl_bin = getenv("PIANO_USBC_SYSCTL");
    if (!sysctl_bin || !*sysctl_bin) return -1;
    int pipefd[2] = {-1, -1};
    if (out && pipe(pipefd) != 0) return -1;
    pid_t pid = fork();
    if (pid < 0) {
        if (out) { close(pipefd[0]); close(pipefd[1]); }
        return -1;
    }
    if (pid == 0) {
        if (out) {
            dup2(pipefd[1], STDOUT_FILENO);
            close(pipefd[0]);
            close(pipefd[1]);
        } else {
            int devnull = open("/dev/null", O_WRONLY);
            if (devnull >= 0) { dup2(devnull, STDOUT_FILENO); close(devnull); }
        }
        execl(sysctl_bin, sysctl_bin, arg1, arg2, (char *)NULL);
        _exit(127);
    }
    if (out) {
        close(pipefd[1]);
        size_t used = 0;
        while (used + 1 < cap) {
            ssize_t r = read(pipefd[0], out + used, cap - 1 - used);
            if (r <= 0) break;
            used += (size_t)r;
        }
        out[used] = '\0';
        while (used > 0 && (out[used - 1] == '\n' || out[used - 1] == '\r')) out[--used] = '\0';
        close(pipefd[0]);
    }
    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) return -1;
    }
    return WIFEXITED(status) && WEXITSTATUS(status) == 0 ? 0 : -1;
}

static int backend_write_int(const char *name, int32_t value)
{
    if (strcmp(name, "renew") == 0) {
        ++g_test_renews;
        const char *fail_after = getenv("PIANO_USBC_CTL_FAIL_RENEW_AFTER");
        if (fail_after && *fail_after) {
            int32_t limit = 0;
            if (parse_int32(fail_after, &limit) == 0 && limit >= 0 && g_test_renews > (unsigned)limit) {
                errno = EIO;
                return -1;
            }
        }
    }
    const char *log_path = getenv("PIANO_USBC_CTL_LOG");
    if (log_path && *log_path) {
        char line[160];
        int n = snprintf(line, sizeof(line), "-w %s%s=%d\n", NODE_PREFIX, name, (int)value);
        if (n <= 0 || (size_t)n >= sizeof(line)) { errno = ENAMETOOLONG; return -1; }
        int fd = open(log_path, O_WRONLY | O_CREAT | O_APPEND, 0644);
        if (fd < 0) return -1;
        ssize_t written = write(fd, line, (size_t)n);
        int saved = errno;
        close(fd);
        if (written != n) { errno = saved ? saved : EIO; return -1; }
        return 0;
    }
    char arg[128];
    snprintf(arg, sizeof(arg), "%s%s=%d", NODE_PREFIX, name, (int)value);
    return test_run_sysctl("-w", arg, NULL, 0);
}

static int backend_read_state(char *buf, size_t cap)
{
    const char *fake = getenv("PIANO_USBC_CTL_STATE");
    if (fake && *fake) {
        snprintf(buf, cap, "%s", fake);
        return 0;
    }
    if (getenv("PIANO_USBC_SYSCTL")) {
        return test_run_sysctl("-n", NODE_PREFIX "state", buf, cap);
    }
    snprintf(buf, cap, "plan v4 (test)");
    return 0;
}
#elif defined(__APPLE__)
static int backend_write_int(const char *name, int32_t value)
{
    char full[128];
    int n = snprintf(full, sizeof(full), "%s%s", NODE_PREFIX, name);
    if (n <= 0 || (size_t)n >= sizeof(full)) {
        errno = ENAMETOOLONG;
        return -1;
    }
    int32_t v = value;
    return sysctlbyname(full, NULL, NULL, &v, sizeof(v));
}

static int backend_read_state(char *buf, size_t cap)
{
    if (!buf || cap < 2) { errno = EINVAL; return -1; }
    size_t len = cap - 1;
    if (sysctlbyname(NODE_PREFIX "state", buf, &len, NULL, 0) != 0) return -1;
    if (len >= cap) len = cap - 1;
    buf[len] = '\0';
    return 0;
}
#else
#error "piano-usbc-ctl.c requires macOS (__APPLE__) or -DPIANO_USBC_CTL_TEST for host testing"
#endif

static int write_one(const char *name, int32_t value)
{
    if (backend_write_int(name, value) != 0) {
        fprintf(stderr, "piano-usbc-ctl: sysctl %s%s=%d failed: %s\n",
                NODE_PREFIX, name, (int)value, strerror(errno));
        return -1;
    }
    return 0;
}

static const ArmSpec *find_arm(const char *name)
{
    for (size_t i = 0; i < kArmCount; ++i) {
        if (strcmp(kArms[i].name, name) == 0) return &kArms[i];
    }
    return NULL;
}

static int cmd_state(void)
{
    char buf[1024];
    if (backend_read_state(buf, sizeof(buf)) != 0) {
        fprintf(stderr, "piano-usbc-ctl: sysctl %sstate failed: %s\n", NODE_PREFIX, strerror(errno));
        return 1;
    }
    printf("%s\n", buf);
    return 0;
}

static int cmd_arms(void)
{
    for (size_t i = 0; i < kArmCount; ++i) {
        printf("%-13s", kArms[i].name);
        for (size_t j = 0; j < kArms[i].count; ++j) {
            printf(" %s=%d", kArms[i].assigns[j].name, (int)kArms[i].assigns[j].value);
        }
        printf("\n");
    }
    return 0;
}

static int cmd_off(void)
{
    int rc = 0;
    for (size_t i = 0; i < sizeof(kArmOff) / sizeof(kArmOff[0]); ++i) {
        if (write_one(kArmOff[i].name, kArmOff[i].value) != 0) rc = 1;
    }
    return rc;
}

static int parse_lease_arg(const char *s, int32_t *lease_s)
{
    int32_t val = 0;
    if (parse_int32(s, &val) != 0 || val < 0 || val > 3600) {
        fprintf(stderr, "piano-usbc-ctl: invalid lease_s '%s' (expected 0..3600)\n", s ? s : "(null)");
        return -1;
    }
    *lease_s = val;
    return 0;
}

static int cmd_arm(int argc, char **argv)
{
    const char *arm_name = NULL;
    const char *lease_str = NULL;

    for (int i = 2; i < argc; ++i) {
        const char *arg = argv[i];
        if (strcmp(arg, "--lease") == 0) {
            if (lease_str || i + 1 >= argc) {
                fprintf(stderr, "usage: piano-usbc-ctl arm NAME [LEASE_S|--lease N]\n");
                return 2;
            }
            lease_str = argv[++i];
        } else if (strncmp(arg, "--lease=", 8) == 0) {
            if (lease_str || arg[8] == '\0') {
                fprintf(stderr, "usage: piano-usbc-ctl arm NAME [LEASE_S|--lease N]\n");
                return 2;
            }
            lease_str = arg + 8;
        } else if (arg[0] == '-') {
            fprintf(stderr, "usage: piano-usbc-ctl arm NAME [LEASE_S|--lease N]\n");
            return 2;
        } else if (!arm_name) {
            arm_name = arg;
        } else if (!lease_str) {
            lease_str = arg;
        } else {
            fprintf(stderr, "usage: piano-usbc-ctl arm NAME [LEASE_S|--lease N]\n");
            return 2;
        }
    }

    if (!arm_name) {
        fprintf(stderr, "usage: piano-usbc-ctl arm NAME [LEASE_S|--lease N]\n");
        return 2;
    }
    const ArmSpec *arm = find_arm(arm_name);
    if (!arm) {
        fprintf(stderr, "piano-usbc-ctl: unknown arm '%s' (see: piano-usbc-ctl arms)\n", arm_name);
        return 2;
    }
    int32_t lease_s = 120;
    if (lease_str && parse_lease_arg(lease_str, &lease_s) != 0) {
        return 2;
    }
    if (arm->requires_timer && lease_s == 0) {
        fprintf(stderr, "piano-usbc-ctl: refusing arm '%s' with lease_s=0 (dead-man timer required >= 1)\n", arm->name);
        return 2;
    }

    /* Dead-man contract: lease_s FIRST, switches MIDDLE, renew=1 LAST. */
    if (write_one("lease_s", lease_s) != 0) return 1;
    for (size_t i = 0; i < arm->count; ++i) {
        if (write_one(arm->assigns[i].name, arm->assigns[i].value) != 0) {
            (void)cmd_off();
            return 1;
        }
    }
    if (write_one("renew", 1) != 0) {
        (void)cmd_off();
        return 1;
    }

    printf("piano-usbc-ctl: arm %s set (lease_s %d):", arm->name, (int)lease_s);
    for (size_t i = 0; i < arm->count; ++i) {
        printf(" %s=%d", arm->assigns[i].name, (int)arm->assigns[i].value);
    }
    printf("\n");
    return cmd_state();
}

static int cmd_set(int argc, char **argv)
{
    if (argc != 4) {
        fprintf(stderr, "usage: piano-usbc-ctl set SWITCH VALUE\n");
        return 2;
    }
    int32_t val = 0;
    if (parse_int32(argv[3], &val) != 0 || !switch_valid(argv[2], val)) {
        fprintf(stderr, "piano-usbc-ctl: invalid switch/value '%s=%s'\n", argv[2], argv[3]);
        return 2;
    }
    if (write_one(argv[2], val) != 0) return 1;
    if (write_one("renew", 1) != 0) return 1;
    return 0;
}

static volatile sig_atomic_t g_keep_stop = 0;

static void keep_signal_handler(int sig)
{
    g_keep_stop = sig ? sig : 1;
}

static int cmd_keep(int argc, char **argv)
{
    if (argc > 3) {
        fprintf(stderr, "usage: piano-usbc-ctl keep [EVERY_S]\n");
        return 2;
    }
    int32_t every_s = 20;
    if (argc == 3) {
        if (parse_int32(argv[2], &every_s) != 0 || every_s < 1 || every_s > 3600) {
            fprintf(stderr, "piano-usbc-ctl: invalid interval '%s' (expected 1..3600)\n", argv[2]);
            return 2;
        }
    }

    sigset_t block_set, orig_set;
    sigemptyset(&block_set);
    sigaddset(&block_set, SIGINT);
    sigaddset(&block_set, SIGTERM);
    sigaddset(&block_set, SIGHUP);
    sigaddset(&block_set, SIGQUIT);
    if (sigprocmask(SIG_BLOCK, &block_set, &orig_set) != 0) {
        fprintf(stderr, "piano-usbc-ctl: sigprocmask failed: %s\n", strerror(errno));
        return 1;
    }

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = keep_signal_handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0; /* No SA_RESTART: pselect returns EINTR immediately on signal */
    if (sigaction(SIGINT, &sa, NULL) != 0 ||
        sigaction(SIGTERM, &sa, NULL) != 0 ||
        sigaction(SIGHUP, &sa, NULL) != 0 ||
        sigaction(SIGQUIT, &sa, NULL) != 0) {
        fprintf(stderr, "piano-usbc-ctl: sigaction failed: %s\n", strerror(errno));
        sigprocmask(SIG_SETMASK, &orig_set, NULL);
        return 1;
    }

    g_keep_stop = 0;
    int exit_rc = 0;
    for (;;) {
        if (g_keep_stop) break;
        if (write_one("renew", 1) != 0) {
            fprintf(stderr, "piano-usbc-ctl: renew failed; forcing off\n");
            exit_rc = 1;
            break;
        }
        if (g_keep_stop) break;
        struct timespec ts;
        ts.tv_sec = every_s;
        ts.tv_nsec = 0;
        int r = pselect(0, NULL, NULL, NULL, &ts, &orig_set);
        if (r < 0 && errno != EINTR) {
            fprintf(stderr, "piano-usbc-ctl: pselect failed: %s; forcing off\n", strerror(errno));
            exit_rc = 1;
            break;
        }
    }

    /* Signals remain blocked while writing off so cleanup completes atomically. */
    if (cmd_off() != 0) exit_rc = 1;
    sigprocmask(SIG_SETMASK, &orig_set, NULL);
    if (g_keep_stop) {
        fprintf(stderr, "piano-usbc-ctl: caught signal %d, wrote off\n", (int)g_keep_stop);
    }
    return exit_rc;
}

static void usage(void)
{
    fprintf(stderr,
            "usage: piano-usbc-ctl state|arms|arm NAME [LEASE_S|--lease N]|set SWITCH VALUE|renew|keep [EVERY_S]|off|reset\n");
}

int main(int argc, char **argv)
{
    const char *cmd = argc >= 2 ? argv[1] : "state";
    if (strcmp(cmd, "state") == 0) {
        if (argc > 2) { usage(); return 2; }
        return cmd_state();
    }
    if (strcmp(cmd, "arms") == 0) {
        if (argc != 2) { usage(); return 2; }
        return cmd_arms();
    }
    if (strcmp(cmd, "arm") == 0) {
        return cmd_arm(argc, argv);
    }
    if (strcmp(cmd, "set") == 0) {
        return cmd_set(argc, argv);
    }
    if (strcmp(cmd, "renew") == 0) {
        if (argc != 2) { usage(); return 2; }
        return write_one("renew", 1) != 0 ? 1 : 0;
    }
    if (strcmp(cmd, "keep") == 0) {
        return cmd_keep(argc, argv);
    }
    if (strcmp(cmd, "off") == 0) {
        if (argc != 2) { usage(); return 2; }
        return cmd_off();
    }
    if (strcmp(cmd, "reset") == 0) {
        if (argc != 2) { usage(); return 2; }
        return write_one("reset", 1) != 0 ? 1 : 0;
    }
    usage();
    return 2;
}
