/* SPDX-License-Identifier: MIT */
/**
 * piano-installer-ui entrypoint: Linux DRM/fbdev + evdev (tablet) and
 * Headless XRGB8888 + JSONL script runner (--host).
 */

#define _POSIX_C_SOURCE 200809L

#include "ui.h"
#include "cJSON.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static void sleep_us(unsigned int us) {
    struct timespec ts;
    ts.tv_sec = (time_t)(us / 1000000U);
    ts.tv_nsec = (long)((us % 1000000U) * 1000U);
    nanosleep(&ts, NULL);
}

#ifdef __linux__
#include <dirent.h>
#include <drm/drm.h>
#include <drm/drm_mode.h>
#include <linux/fb.h>
#include <linux/input.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#endif

typedef enum {
    BACKEND_HEADLESS = 0,
    BACKEND_DRM      = 1,
} ui_backend_t;

/* ---------- Minimal PNG (uncompressed DEFLATE) & PPM writer ---------- */

static uint32_t crc32_update(uint32_t crc, const uint8_t *buf, size_t len) {
    crc = ~crc;
    for (size_t i = 0; i < len; i++) {
        crc ^= buf[i];
        for (int b = 0; b < 8; b++) {
            crc = (crc >> 1) ^ (0xEDB88320U & (-(int32_t)(crc & 1)));
        }
    }
    return ~crc;
}

static void write_be32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)(v);
}

static int write_png_chunk(FILE *fp, const char type[4], const uint8_t *data, uint32_t len) {
    uint8_t hdr[8];
    write_be32(hdr, len);
    memcpy(hdr + 4, type, 4);
    if (fwrite(hdr, 1, 8, fp) != 8) return -1;
    if (len > 0 && fwrite(data, 1, len, fp) != len) return -1;
    uint32_t crc = crc32_update(0, (const uint8_t *)type, 4);
    if (len > 0) crc = crc32_update(crc, data, len);
    uint8_t cbuf[4];
    write_be32(cbuf, crc);
    if (fwrite(cbuf, 1, 4, fp) != 4) return -1;
    return 0;
}

static int save_screenshot_ppm(const char *path, const uint32_t *xrgb, int w, int h) {
    FILE *fp = fopen(path, "wb");
    if (!fp) return -1;
    fprintf(fp, "P6\n%d %d\n255\n", w, h);
    uint8_t *row = (uint8_t *)malloc((size_t)w * 3);
    if (!row) {
        fclose(fp);
        return -1;
    }
    for (int y = 0; y < h; y++) {
        const uint32_t *src = xrgb + (size_t)y * (size_t)w;
        for (int x = 0; x < w; x++) {
            uint32_t px = src[x];
            row[x * 3 + 0] = (uint8_t)((px >> 16) & 0xFF);
            row[x * 3 + 1] = (uint8_t)((px >> 8) & 0xFF);
            row[x * 3 + 2] = (uint8_t)(px & 0xFF);
        }
        fwrite(row, 1, (size_t)w * 3, fp);
    }
    free(row);
    fclose(fp);
    return 0;
}

static int save_screenshot_png(const char *path, const uint32_t *xrgb, int w, int h) {
    FILE *fp = fopen(path, "wb");
    if (!fp) return -1;
    static const uint8_t sig[8] = {137, 80, 78, 71, 13, 10, 26, 10};
    if (fwrite(sig, 1, 8, fp) != 8) {
        fclose(fp);
        return -1;
    }

    uint8_t ihdr[13];
    write_be32(ihdr + 0, (uint32_t)w);
    write_be32(ihdr + 4, (uint32_t)h);
    ihdr[8] = 8; /* bit depth */
    ihdr[9] = 2; /* RGB */
    ihdr[10] = 0;
    ihdr[11] = 0;
    ihdr[12] = 0;
    if (write_png_chunk(fp, "IHDR", ihdr, sizeof(ihdr)) != 0) {
        fclose(fp);
        return -1;
    }

    /* Raw scanlines: 1 filter byte + 3 * w RGB bytes per row */
    size_t row_bytes = 1 + (size_t)w * 3;
    size_t raw_len = row_bytes * (size_t)h;
    uint8_t *raw = (uint8_t *)malloc(raw_len);
    if (!raw) {
        fclose(fp);
        return -1;
    }
    uint32_t s1 = 1, s2 = 0;
    for (int y = 0; y < h; y++) {
        uint8_t *dst = raw + (size_t)y * row_bytes;
        const uint32_t *src = xrgb + (size_t)y * (size_t)w;
        dst[0] = 0; /* filter type None */
        for (int x = 0; x < w; x++) {
            uint32_t px = src[x];
            dst[1 + x * 3 + 0] = (uint8_t)((px >> 16) & 0xFF);
            dst[1 + x * 3 + 1] = (uint8_t)((px >> 8) & 0xFF);
            dst[1 + x * 3 + 2] = (uint8_t)(px & 0xFF);
        }
        for (size_t i = 0; i < row_bytes; i++) {
            s1 = (s1 + dst[i]) % 65521U;
            s2 = (s2 + s1) % 65521U;
        }
    }

    /* Wrap in zlib stored deflate blocks (max 65535 bytes per block) */
    size_t max_blocks = (raw_len / 65535U) + 1;
    size_t zlen = 2 + max_blocks * 5 + raw_len + 4;
    uint8_t *zbuf = (uint8_t *)malloc(zlen);
    if (!zbuf) {
        free(raw);
        fclose(fp);
        return -1;
    }
    size_t pos = 0;
    zbuf[pos++] = 0x78;
    zbuf[pos++] = 0x01;
    size_t off = 0;
    while (off < raw_len) {
        size_t chunk = raw_len - off;
        if (chunk > 65535U) chunk = 65535U;
        uint8_t final_blk = (off + chunk == raw_len) ? 1 : 0;
        uint16_t len16 = (uint16_t)chunk;
        uint16_t nlen16 = (uint16_t)(~len16);
        zbuf[pos++] = final_blk;
        zbuf[pos++] = (uint8_t)(len16 & 0xFF);
        zbuf[pos++] = (uint8_t)(len16 >> 8);
        zbuf[pos++] = (uint8_t)(nlen16 & 0xFF);
        zbuf[pos++] = (uint8_t)(nlen16 >> 8);
        memcpy(zbuf + pos, raw + off, chunk);
        pos += chunk;
        off += chunk;
    }
    write_be32(zbuf + pos, (s2 << 16) | s1);
    pos += 4;

    int rc = write_png_chunk(fp, "IDAT", zbuf, (uint32_t)pos);
    free(zbuf);
    free(raw);
    if (rc == 0) rc = write_png_chunk(fp, "IEND", NULL, 0);
    fclose(fp);
    return rc;
}

static int save_screenshot(const char *dir, const char *name, const uint32_t *xrgb, int w, int h) {
    char path[4096];
    snprintf(path, sizeof(path), "%s/%s", dir, name);
    size_t n = strlen(name);
    if (n >= 4 && strcmp(name + n - 4, ".ppm") == 0) {
        return save_screenshot_ppm(path, xrgb, w, h);
    }
    return save_screenshot_png(path, xrgb, w, h);
}

/* ---------- IPC Child Process ---------- */

typedef struct {
    pid_t pid;
    int   fd_to_child;
    int   fd_from_child;
    char  rx_buf[8192];
    size_t rx_len;
} ipc_proc_t;

static int ipc_spawn(ipc_proc_t *p, const char *cmd) {
    memset(p, 0, sizeof(*p));
    p->pid = -1;
    p->fd_to_child = -1;
    p->fd_from_child = -1;
    if (!cmd || !cmd[0]) return 0;

    int p2c[2], c2p[2];
    if (pipe(p2c) != 0 || pipe(c2p) != 0) return -1;

    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        dup2(p2c[0], STDIN_FILENO);
        dup2(c2p[1], STDOUT_FILENO);
        close(p2c[0]);
        close(p2c[1]);
        close(c2p[0]);
        close(c2p[1]);
        execl("/bin/sh", "sh", "-c", cmd, (char *)NULL);
        _exit(127);
    }
    close(p2c[0]);
    close(c2p[1]);
    int flags = fcntl(c2p[0], F_GETFL, 0);
    if (flags >= 0) fcntl(c2p[0], F_SETFL, flags | O_NONBLOCK);
    p->pid = pid;
    p->fd_to_child = p2c[1];
    p->fd_from_child = c2p[0];
    return 0;
}

static void ipc_send_cb(const char *json_line, void *user) {
    ipc_proc_t *p = (ipc_proc_t *)user;
    if (!p || p->fd_to_child < 0 || !json_line) return;
    size_t len = strlen(json_line);
    ssize_t w1 = write(p->fd_to_child, json_line, len);
    ssize_t w2 = write(p->fd_to_child, "\n", 1);
    (void)w1;
    (void)w2;
}

static int ipc_poll(ipc_proc_t *p, ui_ctx_t *ctx) {
    if (!p || p->fd_from_child < 0) return 0;
    int events = 0;
    for (;;) {
        if (p->rx_len >= sizeof(p->rx_buf) - 1) p->rx_len = 0;
        ssize_t n = read(p->fd_from_child, p->rx_buf + p->rx_len,
                         sizeof(p->rx_buf) - 1 - p->rx_len);
        if (n <= 0) break;
        p->rx_len += (size_t)n;
        p->rx_buf[p->rx_len] = '\0';

        char *start = p->rx_buf;
        char *nl;
        while ((nl = strchr(start, '\n')) != NULL) {
            *nl = '\0';
            if (nl > start && nl[-1] == '\r') nl[-1] = '\0';
            if (start[0]) {
                ui_handle_ipc_line(ctx, start);
                events++;
            }
            start = nl + 1;
        }
        size_t rem = strlen(start);
        if (rem > 0 && start != p->rx_buf) {
            memmove(p->rx_buf, start, rem);
        }
        p->rx_len = rem;
        p->rx_buf[p->rx_len] = '\0';
    }
    return events;
}

static void ipc_close(ipc_proc_t *p) {
    if (!p) return;
    if (p->fd_to_child >= 0) close(p->fd_to_child);
    if (p->fd_from_child >= 0) close(p->fd_from_child);
    if (p->pid > 0) {
        int status = 0;
        waitpid(p->pid, &status, 0);
    }
}

/* ---------- Display & Input State ---------- */

typedef struct {
    int       width;
    int       height;
    uint32_t *fb_pixels;
    uint32_t *draw_buf;
    size_t    draw_buf_bytes;

    /* Headless injected input */
    int32_t ptr_x;
    int32_t ptr_y;
    bool    ptr_pressed;

    uint32_t pending_keys[16];
    int      key_head;
    int      key_tail;
    uint32_t active_key;
    bool     key_pressed;

#ifdef __linux__
    int      drm_fd;
    uint32_t drm_fb_id;
    uint32_t drm_crtc_id;
    uint32_t drm_conn_id;
    uint32_t drm_handle;
    uint8_t *drm_map;
    size_t   drm_size;
    uint32_t drm_pitch;
    int      fb_fd;
    uint8_t *fb_map;
    size_t   fb_size;
    uint32_t fb_pitch;
    int      ev_fds[16];
    int      ev_cnt;
    int      ev_max_x[16];
    int      ev_max_y[16];
#endif
} disp_drv_t;

static void queue_key(disp_drv_t *d, uint32_t lv_key) {
    int next = (d->key_tail + 1) % 16;
    if (next == d->key_head) return;
    d->pending_keys[d->key_tail] = lv_key;
    d->key_tail = next;
}

static void headless_flush_cb(lv_display_t *disp, const lv_area_t *area, uint8_t *px_map) {
    disp_drv_t *d = (disp_drv_t *)lv_display_get_user_data(disp);
    int32_t aw = area->x2 - area->x1 + 1;
    const uint32_t *src = (const uint32_t *)px_map;
    for (int32_t y = area->y1; y <= area->y2; y++) {
        if (y >= 0 && y < d->height) {
            uint32_t *dst = d->fb_pixels + (size_t)y * (size_t)d->width + area->x1;
            int32_t copy_w = aw;
            if (area->x1 + copy_w > d->width) copy_w = d->width - area->x1;
            if (copy_w > 0) memcpy(dst, src, (size_t)copy_w * 4);
        }
        src += aw;
    }
    lv_display_flush_ready(disp);
}

static void pointer_read_cb(lv_indev_t *indev, lv_indev_data_t *data) {
    disp_drv_t *d = (disp_drv_t *)lv_indev_get_user_data(indev);
    data->point.x = d->ptr_x;
    data->point.y = d->ptr_y;
    data->state = d->ptr_pressed ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
}

static void keypad_read_cb(lv_indev_t *indev, lv_indev_data_t *data) {
    disp_drv_t *d = (disp_drv_t *)lv_indev_get_user_data(indev);
    if (d->key_pressed) {
        data->key = d->active_key;
        data->state = LV_INDEV_STATE_PRESSED;
        d->key_pressed = false;
    } else if (d->active_key != 0) {
        data->key = d->active_key;
        data->state = LV_INDEV_STATE_RELEASED;
        d->active_key = 0;
    } else if (d->key_head != d->key_tail) {
        d->active_key = d->pending_keys[d->key_head];
        d->key_head = (d->key_head + 1) % 16;
        d->key_pressed = true;
        data->key = d->active_key;
        data->state = LV_INDEV_STATE_PRESSED;
    } else {
        data->state = LV_INDEV_STATE_RELEASED;
    }
}

#ifdef __linux__
static void linux_flush_cb(lv_display_t *disp, const lv_area_t *area, uint8_t *px_map) {
    disp_drv_t *d = (disp_drv_t *)lv_display_get_user_data(disp);
    int32_t aw = area->x2 - area->x1 + 1;
    const uint32_t *src = (const uint32_t *)px_map;
    uint8_t *target = d->drm_map ? d->drm_map : d->fb_map;
    uint32_t pitch = d->drm_map ? d->drm_pitch : (d->fb_pitch ? d->fb_pitch : (uint32_t)(d->width * 4));
    if (target) {
        for (int32_t y = area->y1; y <= area->y2; y++) {
            if (y >= 0 && y < d->height) {
                uint32_t *dst = (uint32_t *)(target + (size_t)y * pitch) + area->x1;
                int32_t cw = aw;
                if (area->x1 + cw > d->width) cw = d->width - area->x1;
                if (cw > 0) memcpy(dst, src, (size_t)cw * 4);
            }
            src += aw;
        }
    }
    if (d->drm_fd >= 0 && d->drm_fb_id) {
        struct drm_mode_fb_dirty_cmd dirty = {0};
        dirty.fb_id = d->drm_fb_id;
        ioctl(d->drm_fd, DRM_IOCTL_MODE_DIRTYFB, &dirty);
    }
    lv_display_flush_ready(disp);
}

static int linux_drm_init(disp_drv_t *d) {
    const char *cards[] = {"/dev/dri/card0", "/dev/dri/card1", NULL};
    for (int ci = 0; cards[ci]; ci++) {
        int fd = open(cards[ci], O_RDWR | O_CLOEXEC);
        if (fd < 0) {
            fprintf(stderr, "[ui-drm] open(%s) failed: %s\n", cards[ci], strerror(errno));
            continue;
        }
        struct drm_mode_card_res res = {0};
        if (ioctl(fd, DRM_IOCTL_MODE_GETRESOURCES, &res) != 0 || res.count_connectors == 0) {
            fprintf(stderr, "[ui-drm] %s: GETRESOURCES failed or 0 connectors (errno=%d)\n", cards[ci], errno);
            close(fd);
            continue;
        }
        uint32_t *conns = calloc(res.count_connectors, sizeof(uint32_t));
        uint32_t *crtcs = calloc(res.count_crtcs ? res.count_crtcs : 1, sizeof(uint32_t));
        res.connector_id_ptr = (uint64_t)(uintptr_t)conns;
        res.crtc_id_ptr = (uint64_t)(uintptr_t)crtcs;
        res.count_fbs = 0;
        res.count_encoders = 0;
        if (ioctl(fd, DRM_IOCTL_MODE_GETRESOURCES, &res) != 0) {
            fprintf(stderr, "[ui-drm] %s: GETRESOURCES(2) failed: %s\n", cards[ci], strerror(errno));
            free(conns);
            free(crtcs);
            close(fd);
            continue;
        }
        for (uint32_t i = 0; i < res.count_connectors; i++) {
            struct drm_mode_get_connector conn = {0};
            conn.connector_id = conns[i];
            if (ioctl(fd, DRM_IOCTL_MODE_GETCONNECTOR, &conn) != 0) continue;
            fprintf(stderr, "[ui-drm] %s: conn=%u status=%u modes=%u\n",
                    cards[ci], conn.connector_id, conn.connection, conn.count_modes);
            if (conn.connection != 1 || conn.count_modes == 0) continue;
            struct drm_mode_modeinfo *modes = calloc(conn.count_modes, sizeof(*modes));
            conn.modes_ptr = (uint64_t)(uintptr_t)modes;
            conn.count_props = 0;
            conn.count_encoders = 0;
            if (ioctl(fd, DRM_IOCTL_MODE_GETCONNECTOR, &conn) == 0) {
                struct drm_mode_modeinfo mode = modes[0];
                struct drm_mode_create_dumb creq = {0};
                creq.width = mode.hdisplay;
                creq.height = mode.vdisplay;
                creq.bpp = 32;
                if (ioctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &creq) == 0) {
                    struct drm_mode_fb_cmd fcmd = {0};
                    fcmd.width = creq.width;
                    fcmd.height = creq.height;
                    fcmd.pitch = creq.pitch;
                    fcmd.bpp = 32;
                    fcmd.depth = 24;
                    fcmd.handle = creq.handle;
                    if (ioctl(fd, DRM_IOCTL_MODE_ADDFB, &fcmd) == 0) {
                        struct drm_mode_map_dumb mreq = {0};
                        mreq.handle = creq.handle;
                        if (ioctl(fd, DRM_IOCTL_MODE_MAP_DUMB, &mreq) == 0) {
                            uint8_t *map = mmap(NULL, creq.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, mreq.offset);
                            if (map != MAP_FAILED) {
                                struct drm_mode_crtc crtc = {0};
                                crtc.crtc_id = res.count_crtcs ? crtcs[0] : 0;
                                if (conn.encoder_id) {
                                    struct drm_mode_get_encoder enc = {0};
                                    enc.encoder_id = conn.encoder_id;
                                    if (ioctl(fd, DRM_IOCTL_MODE_GETENCODER, &enc) == 0 && enc.crtc_id)
                                        crtc.crtc_id = enc.crtc_id;
                                }
                                crtc.fb_id = fcmd.fb_id;
                                crtc.set_connectors_ptr = (uint64_t)(uintptr_t)&conns[i];
                                crtc.count_connectors = 1;
                                crtc.mode_valid = 1;
                                crtc.mode = mode;
                                if (ioctl(fd, DRM_IOCTL_MODE_SETCRTC, &crtc) == 0) {
                                    fprintf(stderr, "[ui-drm] %s: SETCRTC ok (%ux%u pitch=%u crtc=%u)\n",
                                            cards[ci], mode.hdisplay, mode.vdisplay, creq.pitch, crtc.crtc_id);
                                    d->drm_fd = fd;
                                    d->drm_fb_id = fcmd.fb_id;
                                    d->drm_crtc_id = crtc.crtc_id;
                                    d->drm_conn_id = conns[i];
                                    d->drm_handle = creq.handle;
                                    d->drm_map = map;
                                    d->drm_size = creq.size;
                                    d->drm_pitch = creq.pitch;
                                    d->width = mode.hdisplay;
                                    d->height = mode.vdisplay;
                                    free(modes);
                                    free(conns);
                                    free(crtcs);
                                    return 0;
                                }
                                fprintf(stderr, "[ui-drm] %s: SETCRTC failed on conn=%u crtc=%u: %s\n",
                                        cards[ci], conns[i], crtc.crtc_id, strerror(errno));
                                munmap(map, creq.size);
                            }
                        }
                        ioctl(fd, DRM_IOCTL_MODE_RMFB, &fcmd.fb_id);
                    }
                    struct drm_mode_destroy_dumb dreq = { .handle = creq.handle };
                    ioctl(fd, DRM_IOCTL_MODE_DESTROY_DUMB, &dreq);
                }
            }
            free(modes);
        }
        free(conns);
        free(crtcs);
        close(fd);
    }
    int fbfd = open("/dev/fb0", O_RDWR | O_CLOEXEC);
    if (fbfd >= 0) {
        struct fb_var_screeninfo vinfo;
        struct fb_fix_screeninfo finfo;
        memset(&vinfo, 0, sizeof(vinfo));
        memset(&finfo, 0, sizeof(finfo));
        if (ioctl(fbfd, FBIOGET_VSCREENINFO, &vinfo) == 0 &&
            ioctl(fbfd, FBIOGET_FSCREENINFO, &finfo) == 0 &&
            vinfo.bits_per_pixel == 32) {
            uint32_t pitch = finfo.line_length ? finfo.line_length : (uint32_t)(vinfo.xres * 4);
            size_t sz = finfo.smem_len ? (size_t)finfo.smem_len : (size_t)pitch * vinfo.yres;
            uint8_t *map = mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_SHARED, fbfd, 0);
            if (map != MAP_FAILED) {
                fprintf(stderr, "[ui-drm] /dev/fb0 fallback ok (%ux%u pitch=%u sz=%zu)\n",
                        vinfo.xres, vinfo.yres, pitch, sz);
                d->fb_fd = fbfd;
                d->fb_map = map;
                d->fb_size = sz;
                d->fb_pitch = pitch;
                d->width = (int)vinfo.xres;
                d->height = (int)vinfo.yres;
                return 0;
            }
            fprintf(stderr, "[ui-drm] /dev/fb0 mmap failed: %s\n", strerror(errno));
        } else {
            fprintf(stderr, "[ui-drm] /dev/fb0 ioctl failed or bpp=%u != 32: %s\n",
                    vinfo.bits_per_pixel, strerror(errno));
        }
        close(fbfd);
    } else {
        fprintf(stderr, "[ui-drm] open(/dev/fb0) failed: %s\n", strerror(errno));
    }
    return -1;
}

static void linux_evdev_init(disp_drv_t *d) {
    DIR *dir = opendir("/dev/input");
    if (!dir) return;
    struct dirent *de;
    while ((de = readdir(dir)) != NULL && d->ev_cnt < 16) {
        if (strncmp(de->d_name, "event", 5) != 0) continue;
        char path[512];
        snprintf(path, sizeof(path), "/dev/input/%s", de->d_name);
        int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) continue;
        struct input_absinfo absx = {0}, absy = {0};
        ioctl(fd, EVIOCGABS(ABS_MT_POSITION_X), &absx);
        ioctl(fd, EVIOCGABS(ABS_MT_POSITION_Y), &absy);
        if (absx.maximum <= 0) ioctl(fd, EVIOCGABS(ABS_X), &absx);
        if (absy.maximum <= 0) ioctl(fd, EVIOCGABS(ABS_Y), &absy);
        d->ev_max_x[d->ev_cnt] = absx.maximum > 0 ? absx.maximum : d->width;
        d->ev_max_y[d->ev_cnt] = absy.maximum > 0 ? absy.maximum : d->height;
        d->ev_fds[d->ev_cnt++] = fd;
    }
    closedir(dir);
}

static void linux_evdev_poll(disp_drv_t *d) {
    struct input_event ev;
    for (int i = 0; i < d->ev_cnt; i++) {
        while (read(d->ev_fds[i], &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {
            if (ev.type == EV_ABS) {
                if (ev.code == ABS_MT_POSITION_X || ev.code == ABS_X) {
                    d->ptr_x = (int32_t)(((int64_t)ev.value * d->width) / d->ev_max_x[i]);
                } else if (ev.code == ABS_MT_POSITION_Y || ev.code == ABS_Y) {
                    d->ptr_y = (int32_t)(((int64_t)ev.value * d->height) / d->ev_max_y[i]);
                }
            } else if (ev.type == EV_REL) {
                if (ev.code == REL_X) d->ptr_x += ev.value;
                if (ev.code == REL_Y) d->ptr_y += ev.value;
                if (d->ptr_x < 0) d->ptr_x = 0;
                if (d->ptr_y < 0) d->ptr_y = 0;
                if (d->ptr_x >= d->width) d->ptr_x = d->width - 1;
                if (d->ptr_y >= d->height) d->ptr_y = d->height - 1;
            } else if (ev.type == EV_KEY && ev.value == 1) {
                if (ev.code == BTN_TOUCH || ev.code == BTN_LEFT) d->ptr_pressed = true;
                else if (ev.code == KEY_VOLUMEUP || ev.code == KEY_UP) queue_key(d, LV_KEY_PREV);
                else if (ev.code == KEY_VOLUMEDOWN || ev.code == KEY_DOWN) queue_key(d, LV_KEY_NEXT);
                else if (ev.code == KEY_POWER || ev.code == KEY_ENTER) queue_key(d, LV_KEY_ENTER);
                else if (ev.code == KEY_LEFT) queue_key(d, LV_KEY_LEFT);
                else if (ev.code == KEY_RIGHT) queue_key(d, LV_KEY_RIGHT);
                else if (ev.code == KEY_ESC) queue_key(d, LV_KEY_ESC);
            } else if (ev.type == EV_KEY && ev.value == 0) {
                if (ev.code == BTN_TOUCH || ev.code == BTN_LEFT) d->ptr_pressed = false;
            }
        }
    }
}
#endif

/* ---------- Headless Script Runner ---------- */

static uint32_t map_key_name(const char *k) {
    if (!k) return 0;
    if (strcmp(k, "vol_up") == 0 || strcmp(k, "up") == 0) return LV_KEY_PREV;
    if (strcmp(k, "vol_down") == 0 || strcmp(k, "down") == 0) return LV_KEY_NEXT;
    if (strcmp(k, "power") == 0 || strcmp(k, "enter") == 0) return LV_KEY_ENTER;
    if (strcmp(k, "esc") == 0) return LV_KEY_ESC;
    if (strcmp(k, "tab") == 0) return LV_KEY_NEXT;
    if (strcmp(k, "left") == 0) return LV_KEY_LEFT;
    if (strcmp(k, "right") == 0) return LV_KEY_RIGHT;
    return 0;
}

static void pump_lvgl(ui_ctx_t *ctx, ipc_proc_t *ipc, int ms) {
    int elapsed = 0;
    while (elapsed < ms) {
        ipc_poll(ipc, ctx);
        lv_tick_inc(16);
        lv_timer_handler();
        elapsed += 16;
        sleep_us(1000);
    }
}

static int run_headless_script(ui_ctx_t *ctx, disp_drv_t *drv, ipc_proc_t *ipc,
                               const char *script_path, const char *screenshot_dir) {
    FILE *fp = fopen(script_path, "r");
    if (!fp) {
        fprintf(stderr, "ERROR: cannot open headless script %s: %s\n", script_path, strerror(errno));
        return 1;
    }

    char line[4096];
    int lineno = 0;
    int rc = 0;
    while (fgets(line, sizeof(line), fp) != NULL) {
        lineno++;
        size_t len = strlen(line);
        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) line[--len] = '\0';
        if (len == 0 || line[0] == '#') continue;

        cJSON *obj = cJSON_Parse(line);
        if (!obj) {
            fprintf(stderr, "ERROR: %s:%d invalid JSON\n", script_path, lineno);
            rc = 1;
            break;
        }
        cJSON *act = cJSON_GetObjectItemCaseSensitive(obj, "action");
        if (!cJSON_IsString(act) || !act->valuestring) {
            cJSON_Delete(obj);
            continue;
        }
        const char *a = act->valuestring;

        if (strcmp(a, "wait_ms") == 0) {
            cJSON *ms = cJSON_GetObjectItemCaseSensitive(obj, "ms");
            pump_lvgl(ctx, ipc, cJSON_IsNumber(ms) ? ms->valueint : 32);
        } else if (strcmp(a, "wait_ipc") == 0) {
            cJSON *ev = cJSON_GetObjectItemCaseSensitive(obj, "event");
            cJSON *to = cJSON_GetObjectItemCaseSensitive(obj, "timeout_ms");
            const char *want = cJSON_IsString(ev) ? ev->valuestring : "";
            int timeout_ms = cJSON_IsNumber(to) ? to->valueint : 1500;
            int waited = 0;
            while (waited < timeout_ms) {
                ipc_poll(ipc, ctx);
                lv_tick_inc(16);
                lv_timer_handler();
                if (strcmp(ui_get_state(ctx)->last_ipc_event, want) == 0) break;
                sleep_us(5000);
                waited += 5;
            }
            if (strcmp(ui_get_state(ctx)->last_ipc_event, want) != 0) {
                fprintf(stderr, "ERROR: %s:%d timeout waiting for IPC event '%s' (last='%s')\n",
                        script_path, lineno, want, ui_get_state(ctx)->last_ipc_event);
                cJSON_Delete(obj);
                rc = 1;
                break;
            }
        } else if (strcmp(a, "ipc_event") == 0) {
            cJSON *ev = cJSON_GetObjectItemCaseSensitive(obj, "payload");
            if (ev) {
                char *s = cJSON_PrintUnformatted(ev);
                if (s) {
                    ui_handle_ipc_line(ctx, s);
                    cJSON_free(s);
                }
            }
        } else if (strcmp(a, "set_lang") == 0) {
            cJSON *l = cJSON_GetObjectItemCaseSensitive(obj, "lang");
            if (cJSON_IsString(l)) {
                ui_set_lang(ctx, strcmp(l->valuestring, "en") == 0 ? UI_LANG_EN : UI_LANG_ZH);
            }
        } else if (strcmp(a, "select_mode") == 0) {
            cJSON *m = cJSON_GetObjectItemCaseSensitive(obj, "mode");
            if (cJSON_IsString(m)) {
                ui_mode_t mode = UI_MODE_CLEAN_INSTALL;
                if (strcmp(m->valuestring, "reinstall") == 0) mode = UI_MODE_REINSTALL;
                else if (strcmp(m->valuestring, "upgrade") == 0) mode = UI_MODE_UPGRADE_ONLY;
                else if (strcmp(m->valuestring, "restore_android") == 0) mode = UI_MODE_RESTORE_ANDROID;
                ui_set_mode(ctx, mode);
            }
        } else if (strcmp(a, "select_preset") == 0) {
            cJSON *p = cJSON_GetObjectItemCaseSensitive(obj, "preset");
            if (cJSON_IsString(p)) {
                ui_preset_t pr = UI_PRESET_MACOS_HYPEROS;
                if (strcmp(p->valuestring, "macos_hyperos_linux") == 0) pr = UI_PRESET_MACOS_HYPEROS_LINUX;
                else if (strcmp(p->valuestring, "pure_macos") == 0) pr = UI_PRESET_PURE_MACOS;
                ui_set_preset(ctx, pr);
            }
        } else if (strcmp(a, "set_slider") == 0) {
            cJSON *v = cJSON_GetObjectItemCaseSensitive(obj, "value");
            if (cJSON_IsNumber(v)) ui_set_macos_gib(ctx, v->valueint);
        } else if (strcmp(a, "set_wifi") == 0) {
            cJSON *ssid = cJSON_GetObjectItemCaseSensitive(obj, "ssid");
            cJSON *pass = cJSON_GetObjectItemCaseSensitive(obj, "password");
            cJSON *prx  = cJSON_GetObjectItemCaseSensitive(obj, "proxy");
            ui_set_wifi_inputs(ctx,
                               cJSON_IsString(ssid) ? ssid->valuestring : NULL,
                               cJSON_IsString(pass) ? pass->valuestring : NULL,
                               cJSON_IsString(prx) ? prx->valuestring : NULL);
        } else if (strcmp(a, "click") == 0) {
            cJSON *tgt = cJSON_GetObjectItemCaseSensitive(obj, "target");
            if (cJSON_IsString(tgt)) {
                int r = ui_trigger_action(ctx, tgt->valuestring);
                cJSON *exp_ok = cJSON_GetObjectItemCaseSensitive(obj, "expect_fail");
                if (cJSON_IsTrue(exp_ok) && r == 0) {
                    fprintf(stderr, "ERROR: %s:%d expected click '%s' to fail\n",
                            script_path, lineno, tgt->valuestring);
                    cJSON_Delete(obj);
                    rc = 1;
                    break;
                }
                if (!cJSON_IsTrue(exp_ok) && r != 0) {
                    fprintf(stderr, "ERROR: %s:%d click '%s' failed\n",
                            script_path, lineno, tgt->valuestring);
                    cJSON_Delete(obj);
                    rc = 1;
                    break;
                }
            }
        } else if (strcmp(a, "key") == 0) {
            cJSON *k = cJSON_GetObjectItemCaseSensitive(obj, "key");
            uint32_t lv_k = map_key_name(cJSON_IsString(k) ? k->valuestring : NULL);
            if (lv_k) {
                queue_key(drv, lv_k);
                pump_lvgl(ctx, ipc, 48);
            }
        } else if (strcmp(a, "touch") == 0) {
            cJSON *x = cJSON_GetObjectItemCaseSensitive(obj, "x");
            cJSON *y = cJSON_GetObjectItemCaseSensitive(obj, "y");
            if (cJSON_IsNumber(x) && cJSON_IsNumber(y)) {
                drv->ptr_x = x->valueint;
                drv->ptr_y = y->valueint;
                drv->ptr_pressed = true;
                pump_lvgl(ctx, ipc, 32);
                drv->ptr_pressed = false;
                pump_lvgl(ctx, ipc, 32);
            }
        } else if (strcmp(a, "screenshot") == 0) {
            cJSON *nm = cJSON_GetObjectItemCaseSensitive(obj, "name");
            const char *name = cJSON_IsString(nm) ? nm->valuestring : "shot.png";
            lv_obj_invalidate(lv_screen_active());
            lv_refr_now(NULL);
            if (screenshot_dir && screenshot_dir[0]) {
                if (save_screenshot(screenshot_dir, name, drv->fb_pixels, drv->width, drv->height) != 0) {
                    fprintf(stderr, "ERROR: %s:%d failed writing screenshot %s/%s\n",
                            script_path, lineno, screenshot_dir, name);
                    cJSON_Delete(obj);
                    rc = 1;
                    break;
                }
            }
        } else if (strcmp(a, "assert_state") == 0) {
            const ui_state_t *s = ui_get_state(ctx);
            cJSON *it;
            if ((it = cJSON_GetObjectItemCaseSensitive(obj, "screen")) && cJSON_IsString(it)) {
                if (strcmp(ui_screen_name(s->screen), it->valuestring) != 0) {
                    fprintf(stderr, "ASSERT FAIL %s:%d screen=%s expected=%s\n",
                            script_path, lineno, ui_screen_name(s->screen), it->valuestring);
                    cJSON_Delete(obj);
                    rc = 1;
                    break;
                }
            }
            if ((it = cJSON_GetObjectItemCaseSensitive(obj, "macos_gib")) && cJSON_IsNumber(it)) {
                if (s->macos_gib != it->valueint) {
                    fprintf(stderr, "ASSERT FAIL %s:%d macos_gib=%d expected=%d\n",
                            script_path, lineno, s->macos_gib, it->valueint);
                    cJSON_Delete(obj);
                    rc = 1;
                    break;
                }
            }
            if ((it = cJSON_GetObjectItemCaseSensitive(obj, "lang")) && cJSON_IsString(it)) {
                const char *cur = s->lang == UI_LANG_ZH ? "zh" : "en";
                if (strcmp(cur, it->valuestring) != 0) {
                    fprintf(stderr, "ASSERT FAIL %s:%d lang=%s expected=%s\n",
                            script_path, lineno, cur, it->valuestring);
                    cJSON_Delete(obj);
                    rc = 1;
                    break;
                }
            }
            if ((it = cJSON_GetObjectItemCaseSensitive(obj, "install_emitted")) && cJSON_IsBool(it)) {
                if (s->install_emitted != cJSON_IsTrue(it)) {
                    fprintf(stderr, "ASSERT FAIL %s:%d install_emitted=%d\n",
                            script_path, lineno, s->install_emitted);
                    cJSON_Delete(obj);
                    rc = 1;
                    break;
                }
            }
            if ((it = cJSON_GetObjectItemCaseSensitive(obj, "restore_emitted")) && cJSON_IsBool(it)) {
                if (s->restore_emitted != cJSON_IsTrue(it)) {
                    fprintf(stderr, "ASSERT FAIL %s:%d restore_emitted=%d\n",
                            script_path, lineno, s->restore_emitted);
                    cJSON_Delete(obj);
                    rc = 1;
                    break;
                }
            }
        }
        cJSON_Delete(obj);
        pump_lvgl(ctx, ipc, 32);
    }

    fclose(fp);
    return rc;
}

static uint8_t *load_font_file(const char *explicit_path, size_t *out_size) {
    const char *candidates[] = {
        explicit_path,
        "out/installer-ui-cache/NotoSansCJKsc-Regular.otf",
        "/usr/share/fonts/NotoSansCJKsc-Regular.otf",
        "/etc/piano-installer/NotoSansCJKsc-Regular.otf",
        NULL,
    };
    for (int i = 0; i < 4; i++) {
        const char *p = candidates[i];
        if (!p || !p[0]) continue;
        FILE *fp = fopen(p, "rb");
        if (!fp) continue;
        fseek(fp, 0, SEEK_END);
        long sz = ftell(fp);
        fseek(fp, 0, SEEK_SET);
        if (sz <= 0 || sz > 64 * 1024 * 1024L) {
            fclose(fp);
            continue;
        }
        uint8_t *buf = (uint8_t *)malloc((size_t)sz);
        if (!buf) {
            fclose(fp);
            continue;
        }
        size_t rd = fread(buf, 1, (size_t)sz, fp);
        fclose(fp);
        if (rd == (size_t)sz) {
            *out_size = rd;
            return buf;
        }
        free(buf);
    }
    *out_size = 0;
    return NULL;
}

static void print_usage(const char *prog) {
    fprintf(stderr,
            "Usage: %s [--host] [--backend {drm,headless}] [--lang {zh,en}]\n"
            "          [--headless-script <actions.jsonl>] [--screenshot-dir <dir>]\n"
            "          [--ipc-cmd <cmd>] [--font <otf>] [--acm-dev <path>]\n"
            "          [--width <px>] [--height <px>]\n",
            prog);
}

int main(int argc, char **argv) {
    bool host_mode = false;
    bool backend_set = false;
    ui_backend_t backend = BACKEND_DRM;
    ui_lang_t lang = UI_LANG_ZH;
    const char *headless_script = NULL;
    const char *screenshot_dir = NULL;
    const char *ipc_cmd = NULL;
    const char *font_path = NULL;
    const char *acm_dev = "/dev/ttyGS0";
    int width = 1280;
    int height = 800;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--host") == 0) {
            host_mode = true;
            if (!backend_set) backend = BACKEND_HEADLESS;
        } else if (strcmp(argv[i], "--backend") == 0 && i + 1 < argc) {
            backend_set = true;
            const char *b = argv[++i];
            if (strcmp(b, "headless") == 0) backend = BACKEND_HEADLESS;
            else if (strcmp(b, "drm") == 0) backend = BACKEND_DRM;
            else {
                fprintf(stderr, "ERROR: unsupported backend '%s' (supported: drm, headless)\n", b);
                return 2;
            }
        } else if (strcmp(argv[i], "--lang") == 0 && i + 1 < argc) {
            const char *l = argv[++i];
            if (strcmp(l, "en") == 0) lang = UI_LANG_EN;
            else if (strcmp(l, "zh") == 0) lang = UI_LANG_ZH;
            else {
                fprintf(stderr, "ERROR: unsupported lang '%s'\n", l);
                return 2;
            }
        } else if (strcmp(argv[i], "--headless-script") == 0 && i + 1 < argc) {
            headless_script = argv[++i];
        } else if (strcmp(argv[i], "--screenshot-dir") == 0 && i + 1 < argc) {
            screenshot_dir = argv[++i];
        } else if (strcmp(argv[i], "--ipc-cmd") == 0 && i + 1 < argc) {
            ipc_cmd = argv[++i];
        } else if (strcmp(argv[i], "--font") == 0 && i + 1 < argc) {
            font_path = argv[++i];
        } else if (strcmp(argv[i], "--acm-dev") == 0 && i + 1 < argc) {
            acm_dev = argv[++i];
        } else if (strcmp(argv[i], "--width") == 0 && i + 1 < argc) {
            width = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--height") == 0 && i + 1 < argc) {
            height = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            print_usage(argv[0]);
            return 0;
        } else {
            fprintf(stderr, "ERROR: unknown argument '%s'\n", argv[i]);
            print_usage(argv[0]);
            return 2;
        }
    }

    if (host_mode && backend == BACKEND_DRM) {
        fprintf(stderr, "ERROR: --backend drm cannot be used with --host\n");
        return 2;
    }

    disp_drv_t drv;
    memset(&drv, 0, sizeof(drv));
    drv.width = width;
    drv.height = height;
#ifdef __linux__
    drv.drm_fd = -1;
    drv.fb_fd = -1;
#endif

    if (backend == BACKEND_DRM) {
#ifdef __linux__
        if (linux_drm_init(&drv) != 0) {
            fprintf(stderr, "ERROR: failed to initialize Linux DRM or /dev/fb0\n");
            return 1;
        }
        linux_evdev_init(&drv);
#else
        fprintf(stderr, "ERROR: DRM backend is only available on Linux\n");
        return 2;
#endif
    } else {
        drv.fb_pixels = (uint32_t *)calloc((size_t)drv.width * (size_t)drv.height, sizeof(uint32_t));
        if (!drv.fb_pixels) return 1;
    }

    drv.draw_buf_bytes = (size_t)drv.width * 64 * sizeof(uint32_t);
    drv.draw_buf = (uint32_t *)malloc(drv.draw_buf_bytes);
    if (!drv.draw_buf) return 1;

    lv_init();

    lv_display_t *disp = lv_display_create(drv.width, drv.height);
    lv_display_set_color_format(disp, LV_COLOR_FORMAT_XRGB8888);
    lv_display_set_user_data(disp, &drv);
    if (backend == BACKEND_HEADLESS) {
        lv_display_set_flush_cb(disp, headless_flush_cb);
    } else {
#ifdef __linux__
        lv_display_set_flush_cb(disp, linux_flush_cb);
#endif
    }
    lv_display_set_buffers(disp, drv.draw_buf, NULL, (uint32_t)drv.draw_buf_bytes,
                           LV_DISPLAY_RENDER_MODE_PARTIAL);

    size_t font_size = 0;
    uint8_t *font_data = load_font_file(font_path, &font_size);

    ipc_proc_t ipc;
    if (ipc_spawn(&ipc, ipc_cmd) != 0) {
        fprintf(stderr, "ERROR: failed to spawn --ipc-cmd '%s'\n", ipc_cmd);
        return 1;
    }

    ui_config_t cfg = {
        .width = drv.width,
        .height = drv.height,
        .initial_lang = lang,
        .font_data = font_data,
        .font_size = font_size,
        .acm_port = acm_dev,
    };
    ui_ctx_t *ctx = ui_init(&cfg, ipc_send_cb, &ipc);
    if (!ctx) return 1;

    lv_indev_t *ptr_indev = lv_indev_create();
    lv_indev_set_type(ptr_indev, LV_INDEV_TYPE_POINTER);
    lv_indev_set_read_cb(ptr_indev, pointer_read_cb);
    lv_indev_set_user_data(ptr_indev, &drv);

    lv_indev_t *kbd_indev = lv_indev_create();
    lv_indev_set_type(kbd_indev, LV_INDEV_TYPE_KEYPAD);
    lv_indev_set_read_cb(kbd_indev, keypad_read_cb);
    lv_indev_set_user_data(kbd_indev, &drv);
    lv_indev_set_group(kbd_indev, ui_get_keypad_group(ctx));

    if (screenshot_dir && screenshot_dir[0]) {
        mkdir(screenshot_dir, 0755);
    }

    int rc = 0;
    if (headless_script) {
        pump_lvgl(ctx, &ipc, 64);
        rc = run_headless_script(ctx, &drv, &ipc, headless_script, screenshot_dir);
    } else if (backend == BACKEND_HEADLESS) {
        pump_lvgl(ctx, &ipc, 64);
        if (screenshot_dir && screenshot_dir[0]) {
            lv_obj_invalidate(lv_screen_active());
            lv_refr_now(NULL);
            rc = save_screenshot(screenshot_dir, "welcome.png", drv.fb_pixels, drv.width, drv.height);
        }
    } else {
#ifdef __linux__
        for (;;) {
            linux_evdev_poll(&drv);
            ipc_poll(&ipc, ctx);
            lv_tick_inc(16);
            lv_timer_handler();
            sleep_us(16000);
        }
#endif
    }

    ui_destroy(ctx);
    ipc_close(&ipc);
    free(font_data);
    free(drv.draw_buf);
    free(drv.fb_pixels);
    return rc;
}
