/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Pure-C11 formatting, rate calculation, interval clamping, routing message
 * buffer iteration, interface filtering, and sparkline ring-buffer helpers. */
#ifndef PIANO_MENUBAR_STATUS_FORMAT_H
#define PIANO_MENUBAR_STATUS_FORMAT_H

#include <math.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

enum { kPianoSparklineCap = 28 };

typedef struct {
    double width;
    double scale;
    bool committed;
} PianoBarLayerState;

/* Returns true when a menu bar refresh must re-rasterize the offscreen CGImage
 * (initial commit, metric/appearance change, or backing scale change). */
static inline bool piano_bar_should_render(const PianoBarLayerState *state,
                                           bool sig_equal,
                                           bool appearance_equal,
                                           double scale) {
    if (!state || !isfinite(scale) || scale < 1.0) return false;
    return !state->committed || !sig_equal || !appearance_equal || scale != state->scale;
}

/* Commits the rendered width and scale into *state and reports whether
 * statusItem.length must change. Steady-state same-width ticks return false so
 * callers only swap CALayer.contents without triggering an AppKit redraw. */
static inline bool piano_bar_commit_needs_resize(PianoBarLayerState *state,
                                                 double new_width_pt,
                                                 double scale) {
    if (!state || !isfinite(new_width_pt) || new_width_pt <= 0.0 ||
        !isfinite(scale) || scale < 1.0) {
        return false;
    }
    bool resize = !state->committed || new_width_pt != state->width;
    state->width = new_width_pt;
    state->scale = scale;
    state->committed = true;
    return resize;
}

typedef struct {
    bool screen_asleep;
    bool session_active;
} PianoSuspensionState;

static inline bool piano_is_suspended(PianoSuspensionState state) {
    return state.screen_asleep || !state.session_active;
}

/* Explicit menu bar interaction proves the console session and display are awake. */
static inline PianoSuspensionState piano_wake_for_user_interaction(PianoSuspensionState state) {
    (void)state;
    PianoSuspensionState awake = { false, true };
    return awake;
}

/* Suppress immediate re-open when transient popover dismissal races with the
 * same status-bar click; tolerates unset timestamps and non-monotonic reads. */
static inline bool piano_popover_click_debounced(uint64_t last_close_ns,
                                                 uint64_t now_ns,
                                                 uint64_t window_ns) {
    return last_close_ns > 0 && now_ns >= last_close_ns &&
           (now_ns - last_close_ns) < window_ns;
}

typedef struct {
    uint16_t msglen;
    uint8_t version;
    uint8_t type;
    const uint8_t *payload;
} PianoRtMsgView;

/* Steps across heterogeneous NET_RT_IFLIST2 records using only the 4-byte
 * { msglen, version, type } header common to RTM_IFINFO2, RTM_NEWADDR, and
 * RTM_NEWMADDR2, so short address records (< sizeof(struct if_msghdr)) never
 * abort iteration before reaching physical en* interfaces. */
static inline bool piano_rtmsg_next(const uint8_t *buf, size_t len, size_t *offset, PianoRtMsgView *out) {
    if (!buf || !offset || !out || *offset + 4u > len) {
        return false;
    }
    uint16_t msglen = 0;
    memcpy(&msglen, buf + *offset, sizeof(msglen));
    if (msglen < 4u || *offset + (size_t)msglen > len) {
        return false;
    }
    out->msglen = msglen;
    out->version = buf[*offset + 2u];
    out->type = buf[*offset + 3u];
    out->payload = buf + *offset;
    *offset += (size_t)msglen;
    return true;
}

static inline bool piano_extract_rt_ifname(const uint8_t *msg, size_t msglen,
                                           size_t hdr_size, size_t sdl_family_off,
                                           size_t sdl_nlen_off, size_t sdl_data_off,
                                           uint8_t af_link_val,
                                           char *out_name, size_t out_cap) {
    if (!msg || !out_name || out_cap < 2u) {
        return false;
    }
    if (sdl_family_off >= sdl_data_off || sdl_nlen_off >= sdl_data_off) {
        return false;
    }
    size_t min_dl_off = hdr_size + sdl_data_off;
    if (msglen < min_dl_off) {
        return false;
    }
    uint8_t family = msg[hdr_size + sdl_family_off];
    uint8_t nlen = msg[hdr_size + sdl_nlen_off];
    if (family != af_link_val || nlen == 0u || min_dl_off + (size_t)nlen > msglen) {
        return false;
    }
    size_t copy_len = (size_t)nlen < (out_cap - 1u) ? (size_t)nlen : (out_cap - 1u);
    memcpy(out_name, msg + min_dl_off, copy_len);
    out_name[copy_len] = '\0';
    return true;
}

static inline uint64_t piano_compute_net_rate(uint64_t prev_bytes, uint64_t cur_bytes, double dt_sec) {
    if (!isfinite(dt_sec) || dt_sec <= 0.05 || cur_bytes <= prev_bytes) {
        return 0;
    }
    uint64_t delta = cur_bytes - prev_bytes;
    double rate = (double)delta / dt_sec;
    if (!isfinite(rate) || rate <= 0.0) {
        return 0;
    }
    /* Stay strictly below 2^64 in binary64 so double-to-uint64 conversion cannot overflow. */
    const double max_safe = (double)(UINT64_MAX >> 11) * 2048.0;
    if (rate >= max_safe) {
        return UINT64_MAX;
    }
    return (uint64_t)(rate + 0.5);
}

static inline const char *piano_format_net_rate(uint64_t bytes_per_sec, char *buf, size_t cap) {
    if (!buf || cap == 0) {
        return "";
    }
    if (bytes_per_sec < 512ULL) {
        snprintf(buf, cap, "0 KB/s");
        return buf;
    }
    const uint64_t one_kib = 1024ULL;
    const uint64_t one_mib = 1024ULL * 1024ULL;
    const uint64_t one_gib = 1024ULL * 1024ULL * 1024ULL;

    if (bytes_per_sec < 1000ULL * one_kib) {
        uint64_t kb = (bytes_per_sec + 512ULL) / one_kib;
        if (kb < 1ULL) {
            kb = 1ULL;
        }
        if (kb < 1000ULL) {
            snprintf(buf, cap, "%u KB/s", (unsigned)kb);
            return buf;
        }
    }

    if (bytes_per_sec < 100ULL * one_mib) {
        double mib = (double)bytes_per_sec / (double)one_mib;
        unsigned tenths = (unsigned)(mib * 10.0 + 0.5);
        if (tenths < 10u) {
            tenths = 10u;
        }
        if (tenths < 1000u) {
            snprintf(buf, cap, "%u.%u MB/s", tenths / 10u, tenths % 10u);
            return buf;
        }
    }

    if (bytes_per_sec < one_gib) {
        unsigned mb = (unsigned)(((double)bytes_per_sec / (double)one_mib) + 0.5);
        if (mb < 100u) {
            mb = 100u;
        }
        if (mb < 1024u) {
            snprintf(buf, cap, "%u MB/s", mb);
            return buf;
        }
    }

    double gib = (double)bytes_per_sec / (double)one_gib;
    uint64_t hundredths = (uint64_t)(gib * 100.0 + 0.5);
    if (hundredths < 100ULL) {
        hundredths = 100ULL;
    }
    snprintf(buf, cap, "%llu.%02llu GB/s",
             (unsigned long long)(hundredths / 100ULL),
             (unsigned long long)(hundredths % 100ULL));
    return buf;
}

static inline double piano_clamp_refresh_interval(double sec) {
    if (isnan(sec) || sec <= 0.0) {
        return 2.0;
    }
    if (sec >= 10.0) {
        return 10.0;
    }
    static const double choices[4] = { 1.0, 2.0, 5.0, 10.0 };
    double best = choices[0];
    double best_dist = fabs(sec - choices[0]);
    for (size_t i = 1; i < 4; ++i) {
        double dist = fabs(sec - choices[i]);
        if (dist < best_dist) {
            best_dist = dist;
            best = choices[i];
        }
    }
    return best;
}

static inline double piano_clamp_percent(double pct) {
    if (isnan(pct) || pct <= 0.0) {
        return 0.0;
    }
    if (pct >= 100.0) {
        return 100.0;
    }
    return pct;
}

static inline void piano_sparkline_push(double *buf, unsigned cap, unsigned *count, double value) {
    if (!buf || cap == 0u || !count) {
        return;
    }
    if (!isfinite(value) || value < 0.0) {
        value = 0.0;
    }
    if (*count < cap) {
        buf[*count] = value;
        *count += 1u;
    } else {
        if (cap > 1u) {
            memmove(buf, buf + 1, (size_t)(cap - 1u) * sizeof(double));
        }
        buf[cap - 1u] = value;
        *count = cap;
    }
}

static inline double piano_sparkline_peak(const double *buf, unsigned count, double floor_val) {
    double peak = (isfinite(floor_val) && floor_val > 0.0) ? floor_val : 1.0;
    if (!buf) {
        return peak;
    }
    for (unsigned i = 0; i < count; ++i) {
        if (isfinite(buf[i]) && buf[i] > peak) {
            peak = buf[i];
        }
    }
    return peak;
}

static inline bool piano_is_counted_net_interface(const char *name) {
    if (!name || name[0] == '\0') {
        return false;
    }
    static const char *const excluded[] = {
        "lo", "bridge", "utun", "awdl", "llw", "gif",
        "stf", "ap", "anpi", "pktap", "ipsec", "XHC",
    };
    for (size_t i = 0; i < sizeof(excluded) / sizeof(excluded[0]); ++i) {
        size_t pfx_len = strlen(excluded[i]);
        if (strncmp(name, excluded[i], pfx_len) == 0) {
            return false;
        }
    }
    return true;
}

static inline const char *piano_format_uptime_en(uint64_t seconds, char *buf, size_t cap) {
    if (!buf || cap == 0) return "";
    uint64_t mins = seconds / 60ULL;
    uint64_t hours = mins / 60ULL;
    uint64_t days = hours / 24ULL;
    if (days > 0) {
        snprintf(buf, cap, "%llud %lluh", (unsigned long long)days, (unsigned long long)(hours % 24ULL));
    } else if (hours > 0) {
        snprintf(buf, cap, "%lluh %llum", (unsigned long long)hours, (unsigned long long)(mins % 60ULL));
    } else {
        snprintf(buf, cap, "%llum", (unsigned long long)(mins > 0 ? mins : 1ULL));
    }
    return buf;
}

static inline const char *piano_format_uptime_zh(uint64_t seconds, char *buf, size_t cap) {
    if (!buf || cap == 0) return "";
    uint64_t mins = seconds / 60ULL;
    uint64_t hours = mins / 60ULL;
    uint64_t days = hours / 24ULL;
    if (days > 0) {
        snprintf(buf, cap, "%llu 天 %llu 小时", (unsigned long long)days, (unsigned long long)(hours % 24ULL));
    } else if (hours > 0) {
        snprintf(buf, cap, "%llu 小时 %llu 分", (unsigned long long)hours, (unsigned long long)(mins % 60ULL));
    } else {
        snprintf(buf, cap, "%llu 分钟", (unsigned long long)(mins > 0 ? mins : 1ULL));
    }
    return buf;
}

#endif /* PIANO_MENUBAR_STATUS_FORMAT_H */
