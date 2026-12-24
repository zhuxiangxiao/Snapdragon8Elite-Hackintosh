/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Fixed, SHA-256-verified bindfs overlay for macOS 27.3 sysextd Helpers directory.
 * bindfs takes a source C string (the pinned XNU bindfs_mount copies user_data with copyinstr).
 * Requires com.apple.private.bindfs-allow.
 */
#include <CommonCrypto/CommonDigest.h>
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <unistd.h>

#define ROOT "/private/var/piano/camera-sysextd"
#define TARGET_DIR "/System/Library/Frameworks/SystemExtensions.framework/Versions/A/Helpers"
#define REL_PATH "Helpers/sysextd"
#define TARGET_FILE TARGET_DIR "/sysextd"
#define LOWER_SENTINEL "/System/Library/Frameworks/SystemExtensions.framework/Versions/A/Resources/Info.plist"

static unsigned char expected_sha[CC_SHA256_DIGEST_LENGTH];

static int fail(const char *step)
{
    fprintf(stderr, "piano-camera-sysextd mount: %s failed (%d)\n", step, errno ? errno : EINVAL);
    return 1;
}

static bool protected_stat(const struct stat *s, bool directory)
{
    return s->st_uid == 0 && !(s->st_mode & 0022) &&
           (directory ? S_ISDIR(s->st_mode) : S_ISREG(s->st_mode));
}

static bool directory_ok(const char *path)
{
    struct stat s;
    return !lstat(path, &s) && protected_stat(&s, true);
}

static int checked_open(const char *path, bool protected_mode)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    struct stat s;
    if (fd >= 0 && !fstat(fd, &s) && S_ISREG(s.st_mode) && (!protected_mode || protected_stat(&s, false))) {
        return fd;
    }
    if (fd >= 0) close(fd);
    errno = EPERM;
    return -1;
}

static bool digest_file(const char *path, unsigned char result[CC_SHA256_DIGEST_LENGTH], bool protected_mode)
{
    int fd = checked_open(path, protected_mode);
    if (fd < 0) return false;
    CC_SHA256_CTX ctx;
    CC_SHA256_Init(&ctx);
    unsigned char buffer[32768];
    ssize_t n;
    while ((n = read(fd, buffer, sizeof(buffer))) > 0) {
        CC_SHA256_Update(&ctx, buffer, (CC_LONG)n);
    }
    int err = n < 0 ? errno : 0;
    close(fd);
    if (err) {
        errno = err;
        return false;
    }
    CC_SHA256_Final(result, &ctx);
    return true;
}

static bool read_manifest(void)
{
    int fd = checked_open(ROOT "/sysextd.sha256", true);
    if (fd < 0) return false;
    FILE *f = fdopen(fd, "r");
    if (!f) {
        close(fd);
        return false;
    }
    char line[256], hex[65], name[128], extra;
    bool ok = false;
    if (fgets(line, sizeof(line), f) && sscanf(line, "%64[0-9a-f] %127s %c", hex, name, &extra) == 2 &&
        strlen(hex) == 64 && !strcmp(name, REL_PATH)) {
        ok = true;
        for (unsigned k = 0; k < CC_SHA256_DIGEST_LENGTH; ++k) {
            unsigned v = 0;
            if (sscanf(hex + 2 * k, "%2x", &v) != 1) {
                ok = false;
                break;
            }
            expected_sha[k] = (unsigned char)v;
        }
    }
    if (fgets(line, sizeof(line), f)) ok = false;
    if (ferror(f)) ok = false;
    fclose(f);
    if (!ok) errno = EINVAL;
    return ok;
}

static bool matches_expected(const char *path)
{
    unsigned char hash[CC_SHA256_DIGEST_LENGTH];
    return digest_file(path, hash, true) && !memcmp(hash, expected_sha, sizeof(hash));
}

int main(int argc, const char *argv[])
{
    (void)argv;
    if (argc != 1 || geteuid() != 0) {
        errno = EPERM;
        return fail("root-only fixed invocation");
    }
    if (!directory_ok(ROOT) || !directory_ok(ROOT "/Helpers") || !read_manifest()) {
        return fail("protected manifest");
    }
    if (!matches_expected(ROOT "/" REL_PATH)) {
        return fail("source SHA256");
    }

    unsigned char lower[CC_SHA256_DIGEST_LENGTH], after[CC_SHA256_DIGEST_LENGTH];
    if (!digest_file(LOWER_SENTINEL, lower, false)) {
        return fail("lower view before mount");
    }

    if (!matches_expected(TARGET_FILE)) {
        struct statfs fs;
        if (statfs(TARGET_DIR, &fs)) return fail("statfs target");
        if (!strcmp(fs.f_mntonname, TARGET_DIR)) {
            errno = EBUSY;
            return fail("existing foreign overlay");
        }
        if (mount("bindfs", TARGET_DIR, MNT_RDONLY | MNT_UNION, (void *)(ROOT "/Helpers"))) {
            return fail("bindfs union");
        }
        if (!matches_expected(TARGET_FILE)) {
            return fail("mounted SHA256");
        }
    }

    if (!digest_file(LOWER_SENTINEL, after, false) || memcmp(after, lower, sizeof(after))) {
        return fail("sealed lower visibility");
    }
    puts("piano-camera-sysextd mount: sysextd=verified lower=verified");
    return 0;
}
