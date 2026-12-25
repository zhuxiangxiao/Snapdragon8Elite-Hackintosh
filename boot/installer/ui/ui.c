/* SPDX-License-Identifier: MIT */
/**
 * Bilingual Touch + Key-Navigable LVGL Installer UI State Machine & IPC Client.
 */

#include "ui.h"
#include "cJSON.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define COLOR_BG          lv_color_hex(0x0F141B)
#define COLOR_SURFACE     lv_color_hex(0x18202B)
#define COLOR_SURFACE_ALT lv_color_hex(0x222D3D)
#define COLOR_BORDER      lv_color_hex(0x334155)
#define COLOR_ACCENT      lv_color_hex(0x2563EB)
#define COLOR_GREEN       lv_color_hex(0x16A34A)
#define COLOR_AMBER       lv_color_hex(0xD97706)
#define COLOR_RED         lv_color_hex(0xDC2626)
#define COLOR_TEXT        lv_color_hex(0xF1F5F9)
#define COLOR_MUTED       lv_color_hex(0x94A3B8)

struct ui_ctx {
    ui_config_t    cfg;
    ui_state_t     state;
    ui_ipc_send_fn send_fn;
    void          *send_user;

    /* Fonts */
    const lv_font_t *font_body;
    const lv_font_t *font_title;
    const lv_font_t *font_small;
    lv_font_t       *ttf_body;
    lv_font_t       *ttf_title;
    lv_font_t       *ttf_small;

    /* Styles */
    lv_style_t st_screen;
    lv_style_t st_card;
    lv_style_t st_btn;
    lv_style_t st_btn_active;
    lv_style_t st_btn_danger;
    lv_style_t st_btn_warn;
    lv_style_t st_muted;

    /* Input group */
    lv_group_t *keypad_group;

    /* Top / Bottom Chrome */
    lv_obj_t *root;
    lv_obj_t *lbl_title;
    lv_obj_t *btn_lang;
    lv_obj_t *lbl_lang;
    lv_obj_t *lbl_battery;
    lv_obj_t *lbl_clock;
    lv_obj_t *btn_diag;
    lv_obj_t *lbl_acm;

    lv_obj_t *btn_back;
    lv_obj_t *lbl_back;
    lv_obj_t *lbl_footer_hint;
    lv_obj_t *btn_next;
    lv_obj_t *lbl_next;

    /* Screens */
    lv_obj_t *screens[5];

    /* Screen 0: Welcome */
    lv_obj_t *lbl_welcome_h;
    lv_obj_t *lbl_welcome_sub;
    lv_obj_t *btn_modes[4];
    lv_obj_t *lbl_modes[4];
    lv_obj_t *lbl_dev_summary;

    /* Screen 1: Layout */
    lv_obj_t *lbl_layout_h;
    lv_obj_t *btn_presets[3];
    lv_obj_t *lbl_presets[3];
    lv_obj_t *lbl_preset_lock;
    lv_obj_t *slider_macos;
    lv_obj_t *lbl_slider_val;
    lv_obj_t *lbl_layout_breakdown;
    lv_obj_t *lbl_protected_box;

    /* Screen 2: Network */
    lv_obj_t *lbl_net_h;
    lv_obj_t *btn_scan;
    lv_obj_t *lbl_scan;
    lv_obj_t *list_wifi;
    lv_obj_t *ta_ssid;
    lv_obj_t *ta_pass;
    lv_obj_t *ta_proxy;
    lv_obj_t *btn_connect;
    lv_obj_t *lbl_connect;
    lv_obj_t *lbl_net_status;
    lv_obj_t *kbd;

    /* Screen 3: Confirm */
    lv_obj_t *lbl_confirm_h;
    lv_obj_t *lbl_preflight;
    lv_obj_t *lbl_plan_box;
    lv_obj_t *btn_confirm_step1;
    lv_obj_t *lbl_confirm_step1;

    /* Screen 4: Progress */
    lv_obj_t *lbl_prog_h;
    lv_obj_t *stage_pills[PIANO_STAGE_COUNT];
    lv_obj_t *stage_labels[PIANO_STAGE_COUNT];
    lv_obj_t *bar_prog;
    lv_obj_t *lbl_prog_stats;
    lv_obj_t *lbl_prog_msg;
    lv_obj_t *lbl_log_title;
    lv_obj_t *lbl_log_drawer;
    lv_obj_t *panel_error;
    lv_obj_t *lbl_error_msg;
    lv_obj_t *btn_retry;
    lv_obj_t *lbl_retry;
    lv_obj_t *btn_restore_android;
    lv_obj_t *lbl_restore_android;

    /* Modals */
    lv_obj_t *modal_confirm;
    lv_obj_t *lbl_modal_title;
    lv_obj_t *lbl_modal_body;
    lv_obj_t *btn_modal_cancel;
    lv_obj_t *lbl_modal_cancel;
    lv_obj_t *btn_modal_ok;
    lv_obj_t *lbl_modal_ok;

    lv_obj_t *modal_diag;
    lv_obj_t *lbl_diag_body;
    lv_obj_t *btn_diag_close;
    lv_obj_t *lbl_diag_close;
};

static const char *STAGE_NAMES_EN[PIANO_STAGE_COUNT] = {
    "Preflight", "Backup", "Partition", "Download", "Assemble", "Bootloader"
};
static const char *STAGE_NAMES_ZH[PIANO_STAGE_COUNT] = {
    "预检", "备份", "分区", "下载", "装机", "引导写入"
};

static void emit_json_obj(ui_ctx_t *ctx, cJSON *obj) {
    if (!ctx || !obj) return;
    char *line = cJSON_PrintUnformatted(obj);
    if (line) {
        if (ctx->send_fn) {
            ctx->send_fn(line, ctx->send_user);
        }
        cJSON_free(line);
    }
    cJSON_Delete(obj);
}

static void emit_set_mode(ui_ctx_t *ctx) {
    cJSON *obj = cJSON_CreateObject();
    cJSON_AddStringToObject(obj, "cmd", "set_mode");
    cJSON_AddStringToObject(obj, "mode", ui_mode_name(ctx->state.mode));
    cJSON_AddStringToObject(obj, "preset", ui_preset_name(ctx->state.preset));
    cJSON_AddNumberToObject(obj, "macos_gib", ctx->state.macos_gib);
    cJSON_AddNumberToObject(obj, "linux_gib",
                            ctx->state.preset == UI_PRESET_MACOS_HYPEROS_LINUX
                                ? ctx->state.linux_rootfs_gib
                                : 0);
    emit_json_obj(ctx, obj);
}

static void emit_simple_cmd(ui_ctx_t *ctx, const char *cmd) {
    cJSON *obj = cJSON_CreateObject();
    cJSON_AddStringToObject(obj, "cmd", cmd);
    emit_json_obj(ctx, obj);
}

static const char *T(const ui_ctx_t *ctx, const char *zh, const char *en) {
    return ctx->state.lang == UI_LANG_ZH ? zh : en;
}

static bool preflight_ok(const ui_state_t *s) {
    bool power_ok = (s->battery_pct >= PIANO_MIN_BATTERY_PCT) || s->ac_online;
    bool slot_ok  = (strcmp(s->slot, "a") == 0) || (strcmp(s->slot, "_a") == 0);
    return power_ok && s->unlocked && slot_ok;
}

static void copy_str(char *dst, size_t dst_sz, const char *src) {
    if (!dst || dst_sz == 0) return;
    if (!src) {
        dst[0] = '\0';
        return;
    }
    snprintf(dst, dst_sz, "%s", src);
}

static void append_log_line(ui_state_t *s, const char *level, const char *line) {
    if (!s || !line) return;
    char entry[320];
    int n = snprintf(entry, sizeof(entry), "[%s] %s\n", level ? level : "info", line);
    if (n <= 0) return;
    size_t add_len = (size_t)n;
    if (add_len >= sizeof(s->log_buf)) {
        add_len = sizeof(s->log_buf) - 1;
    }
    if (s->log_len + add_len >= sizeof(s->log_buf)) {
        size_t drop = (s->log_len + add_len) - (sizeof(s->log_buf) - 1);
        if (drop >= s->log_len) {
            s->log_len = 0;
        } else {
            memmove(s->log_buf, s->log_buf + drop, s->log_len - drop);
            s->log_len -= drop;
        }
    }
    memcpy(s->log_buf + s->log_len, entry, add_len);
    s->log_len += add_len;
    s->log_buf[s->log_len] = '\0';
}

static void rebuild_focus_group(ui_ctx_t *ctx) {
    if (!ctx || !ctx->keypad_group) return;
    lv_group_remove_all_objs(ctx->keypad_group);

    if (ctx->state.confirm_modal_open) {
        lv_group_add_obj(ctx->keypad_group, ctx->btn_modal_cancel);
        lv_group_add_obj(ctx->keypad_group, ctx->btn_modal_ok);
        lv_group_focus_obj(ctx->btn_modal_cancel);
        return;
    }
    if (ctx->state.diag_modal_open) {
        lv_group_add_obj(ctx->keypad_group, ctx->btn_diag_close);
        lv_group_focus_obj(ctx->btn_diag_close);
        return;
    }

    lv_group_add_obj(ctx->keypad_group, ctx->btn_lang);
    lv_group_add_obj(ctx->keypad_group, ctx->btn_diag);

    switch (ctx->state.screen) {
    case UI_SCREEN_WELCOME:
        for (int i = 0; i < 4; i++) {
            lv_group_add_obj(ctx->keypad_group, ctx->btn_modes[i]);
        }
        break;
    case UI_SCREEN_LAYOUT:
        for (int i = 0; i < 3; i++) {
            lv_group_add_obj(ctx->keypad_group, ctx->btn_presets[i]);
        }
        lv_group_add_obj(ctx->keypad_group, ctx->slider_macos);
        break;
    case UI_SCREEN_NETWORK:
        lv_group_add_obj(ctx->keypad_group, ctx->btn_scan);
        lv_group_add_obj(ctx->keypad_group, ctx->ta_ssid);
        lv_group_add_obj(ctx->keypad_group, ctx->ta_pass);
        lv_group_add_obj(ctx->keypad_group, ctx->ta_proxy);
        lv_group_add_obj(ctx->keypad_group, ctx->btn_connect);
        break;
    case UI_SCREEN_CONFIRM:
        lv_group_add_obj(ctx->keypad_group, ctx->btn_confirm_step1);
        break;
    case UI_SCREEN_PROGRESS:
        if (ctx->state.error_active) {
            if (ctx->state.can_retry) lv_group_add_obj(ctx->keypad_group, ctx->btn_retry);
            if (ctx->state.can_restore) lv_group_add_obj(ctx->keypad_group, ctx->btn_restore_android);
        }
        break;
    }

    lv_group_add_obj(ctx->keypad_group, ctx->btn_back);
    lv_group_add_obj(ctx->keypad_group, ctx->btn_next);
}

static void style_mode_buttons(ui_ctx_t *ctx) {
    for (int i = 0; i < 4; i++) {
        bool active = ((int)ctx->state.mode == i);
        lv_obj_set_style_bg_color(ctx->btn_modes[i], active ? COLOR_ACCENT : COLOR_SURFACE_ALT, 0);
        lv_obj_set_style_border_color(ctx->btn_modes[i], active ? lv_color_hex(0x60A5FA) : COLOR_BORDER, 0);
    }
    for (int i = 0; i < 3; i++) {
        bool active = ((int)ctx->state.preset == i);
        bool editable = (ctx->state.mode == UI_MODE_CLEAN_INSTALL);
        lv_obj_set_style_bg_color(ctx->btn_presets[i], active ? COLOR_ACCENT : COLOR_SURFACE_ALT, 0);
        if (editable) {
            lv_obj_clear_state(ctx->btn_presets[i], LV_STATE_DISABLED);
        } else {
            lv_obj_add_state(ctx->btn_presets[i], LV_STATE_DISABLED);
        }
    }
    if (ctx->state.mode == UI_MODE_CLEAN_INSTALL) {
        lv_obj_clear_state(ctx->slider_macos, LV_STATE_DISABLED);
    } else {
        lv_obj_add_state(ctx->slider_macos, LV_STATE_DISABLED);
    }
}

static void wifi_list_item_cb(lv_event_t *e) {
    ui_ctx_t *ctx = (ui_ctx_t *)lv_event_get_user_data(e);
    int idx = (int)(intptr_t)lv_obj_get_user_data(lv_event_get_target_obj(e));
    if (!ctx || idx < 0 || idx >= ctx->state.wifi_net_count) return;
    copy_str(ctx->state.ssid, sizeof(ctx->state.ssid), ctx->state.wifi_nets[idx].ssid);
    lv_textarea_set_text(ctx->ta_ssid, ctx->state.ssid);
    ui_refresh_texts(ctx);
}

static void rebuild_wifi_list(ui_ctx_t *ctx) {
    lv_obj_clean(ctx->list_wifi);
    for (int i = 0; i < ctx->state.wifi_net_count; i++) {
        char item_txt[128];
        snprintf(item_txt, sizeof(item_txt), "%s (%d dBm)%s",
                 ctx->state.wifi_nets[i].ssid,
                 ctx->state.wifi_nets[i].rssi,
                 ctx->state.wifi_nets[i].secured ? " *" : "");
        lv_obj_t *btn = lv_list_add_button(ctx->list_wifi, NULL, item_txt);
        lv_obj_set_style_bg_color(btn, COLOR_SURFACE_ALT, 0);
        lv_obj_set_style_text_color(btn, COLOR_TEXT, 0);
        lv_obj_set_style_text_font(btn, ctx->font_small, 0);
        lv_obj_set_user_data(btn, (void *)(intptr_t)i);
        lv_obj_add_event_cb(btn, wifi_list_item_cb, LV_EVENT_CLICKED, ctx);
    }
}

void ui_refresh_texts(ui_ctx_t *ctx) {
    if (!ctx) return;
    ui_state_t *s = &ctx->state;
    char buf[2048];

    /* Header */
    lv_label_set_text(ctx->lbl_title, T(ctx, "Xiaomi Pad 8 Pro · macOS 27.3 安装器",
                                            "Xiaomi Pad 8 Pro · macOS 27.3 Installer"));
    lv_label_set_text(ctx->lbl_lang, s->lang == UI_LANG_ZH ? "English" : "中文");

    snprintf(buf, sizeof(buf), "%s %d%%%s",
             T(ctx, "电量", "Bat"),
             s->battery_pct,
             s->ac_online ? " (AC)" : "");
    lv_label_set_text(ctx->lbl_battery, buf);
    lv_obj_set_style_text_color(ctx->lbl_battery,
                                (s->battery_pct >= PIANO_MIN_BATTERY_PCT || s->ac_online)
                                    ? COLOR_GREEN : COLOR_RED, 0);

    lv_label_set_text(ctx->lbl_clock,
                      s->clock_synced ? T(ctx, "时钟已同步", "Clock Synced")
                                      : T(ctx, "时钟未同步", "Clock Unsynced"));
    lv_obj_set_style_text_color(ctx->lbl_clock, s->clock_synced ? COLOR_GREEN : COLOR_AMBER, 0);

    snprintf(buf, sizeof(buf), "ACM: %s", s->acm_port[0] ? s->acm_port : "/dev/ttyGS0");
    lv_label_set_text(ctx->lbl_acm, buf);

    /* Footer */
    lv_label_set_text(ctx->lbl_back, T(ctx, "上一步", "Back"));
    lv_label_set_text(ctx->lbl_next, T(ctx, "下一步", "Next"));
    lv_label_set_text(ctx->lbl_footer_hint,
                      T(ctx, "触控 / 音量+-切换 / 电源确认 / USB键鼠 / /dev/ttyGS0",
                             "Touch / Vol+- Nav / Power OK / USB HID / /dev/ttyGS0"));

    bool show_back = (s->screen > UI_SCREEN_WELCOME && s->screen < UI_SCREEN_PROGRESS);
    bool show_next = (s->screen < UI_SCREEN_CONFIRM);
    if (show_back) lv_obj_clear_flag(ctx->btn_back, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_add_flag(ctx->btn_back, LV_OBJ_FLAG_HIDDEN);
    if (show_next) lv_obj_clear_flag(ctx->btn_next, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_add_flag(ctx->btn_next, LV_OBJ_FLAG_HIDDEN);

    /* Visibility of screens */
    for (int i = 0; i < 5; i++) {
        if ((int)s->screen == i) lv_obj_clear_flag(ctx->screens[i], LV_OBJ_FLAG_HIDDEN);
        else lv_obj_add_flag(ctx->screens[i], LV_OBJ_FLAG_HIDDEN);
    }

    /* Screen 0: Welcome */
    lv_label_set_text(ctx->lbl_welcome_h, T(ctx, "选择安装或维护模式", "Select Installation or Recovery Mode"));
    lv_label_set_text(ctx->lbl_welcome_sub,
                      T(ctx, "零电脑直装原生 APFS 卷组 (PianoSystem + Data)",
                             "Zero-PC On-Device Native APFS Volume Group (PianoSystem + Data)"));
    lv_label_set_text(ctx->lbl_modes[0], T(ctx, "全新安装 (模式 A)\n重建 macos_esp + macos",
                                                 "Clean Install (Mode A)\nCreate macos_esp + macos"));
    lv_label_set_text(ctx->lbl_modes[1], T(ctx, "重装 macOS (模式 B)\n复用现有分区 · GPT 只读锁定",
                                                 "Reinstall macOS (Mode B)\nReuse Partitions · RO GPT"));
    lv_label_set_text(ctx->lbl_modes[2], T(ctx, "仅升级系统组件\n保留数据与分区布局",
                                                 "Upgrade Only\nKeep Data & Layout"));
    lv_label_set_text(ctx->lbl_modes[3], T(ctx, "恢复 Android 启动\n还原 boot_a 与出厂 GPT",
                                                 "Restore Android\nRestore boot_a & Stock GPT"));

    snprintf(buf, sizeof(buf),
             "%s\n• %s: %s  |  Bootloader: %s\n• windows (#37): %s (%d GiB %s)\n• Android: %d GiB  |  userdata %s: %d GiB",
             T(ctx, "设备与分区保护摘要", "Device & Protected Partition Summary"),
             T(ctx, "当前槽位", "Current Slot"), s->slot,
             s->unlocked ? T(ctx, "已解锁", "Unlocked") : T(ctx, "未解锁", "Locked"),
             s->has_windows ? T(ctx, "存在且受保护", "Present & Protected")
                            : T(ctx, "未检测到", "Not Present"),
             s->windows_gib, T(ctx, "禁写", "READ-ONLY"),
             s->android_gib, T(ctx, "可用", "Free"), s->userdata_free_gib);
    lv_label_set_text(ctx->lbl_dev_summary, buf);

    /* Screen 1: Layout */
    lv_label_set_text(ctx->lbl_layout_h, T(ctx, "分区布局与容量配置", "Partition Layout & Capacity"));
    lv_label_set_text(ctx->lbl_presets[0], T(ctx, "macOS + HyperOS", "macOS + HyperOS"));
    lv_label_set_text(ctx->lbl_presets[1], T(ctx, "macOS + HyperOS + Linux\n(linux_rootfs >= 60 GiB)",
                                                   "macOS + HyperOS + Linux\n(linux_rootfs >= 60 GiB)"));
    lv_label_set_text(ctx->lbl_presets[2], T(ctx, "纯 macOS\n(最大化 macos 空间)",
                                                   "Pure macOS\n(Max macos Capacity)"));

    if (s->mode == UI_MODE_CLEAN_INSTALL) {
        lv_label_set_text(ctx->lbl_preset_lock,
                          T(ctx, "模式 A：调整 macos 分区容量 (最低 40 GiB)",
                                 "Mode A: Adjust macos Partition Capacity (Minimum 40 GiB)"));
    } else {
        lv_label_set_text(ctx->lbl_preset_lock,
                          T(ctx, "模式 B / 维护：GPT 边界已严格只读锁定",
                                 "Mode B / Maintenance: GPT Boundaries Strictly Read-Only"));
    }

    int min_g = s->macos_min_gib >= PIANO_MACOS_MIN_GIB ? s->macos_min_gib : PIANO_MACOS_MIN_GIB;
    int max_g = s->macos_max_gib >= min_g ? s->macos_max_gib : min_g;
    lv_slider_set_range(ctx->slider_macos, min_g, max_g);
    lv_slider_set_value(ctx->slider_macos, s->macos_gib, LV_ANIM_OFF);

    snprintf(buf, sizeof(buf), "macos: %d GiB  (%s >= %d GiB)",
             s->macos_gib, T(ctx, "下限", "Min"), PIANO_MACOS_MIN_GIB);
    lv_label_set_text(ctx->lbl_slider_val, buf);

    snprintf(buf, sizeof(buf),
             "%s\n• macos_esp: 1 GiB (FAT32)   • macos: %d GiB (APFS PianoSystem + Data)\n• linux_rootfs: %d GiB (%s)   • windows: %d GiB (%s)",
             T(ctx, "方案明细", "Planned Allocation"),
             s->macos_gib,
             s->preset == UI_PRESET_MACOS_HYPEROS_LINUX ? s->linux_rootfs_gib : 0,
             s->preset == UI_PRESET_MACOS_HYPEROS_LINUX ? T(ctx, "已启用 >=60G", "Enabled >=60G")
                                                        : T(ctx, "未新增", "None"),
             s->windows_gib,
             T(ctx, "受保护", "PROTECTED"));
    lv_label_set_text(ctx->lbl_layout_breakdown, buf);

    lv_label_set_text(ctx->lbl_protected_box,
                      T(ctx, "安全锁：windows (#37)、Android 核心分区与现有 Linux 分区严格受保护，绝不擦写。",
                             "Safety Lock: windows (#37), Android core, and Linux partitions are strictly protected."));

    /* Screen 2: Network */
    lv_label_set_text(ctx->lbl_net_h, T(ctx, "Wi-Fi、HTTP 代理与时间同步",
                                              "Wi-Fi, HTTP Proxy & HTTP Date Clock Sync"));
    lv_label_set_text(ctx->btn_scan ? ctx->lbl_scan : ctx->lbl_net_h, T(ctx, "扫描 Wi-Fi", "Scan Wi-Fi"));
    lv_label_set_text(ctx->lbl_connect, T(ctx, "连接并同步时间", "Connect & Sync Clock"));
    lv_textarea_set_placeholder_text(ctx->ta_ssid, T(ctx, "Wi-Fi SSID", "Wi-Fi SSID"));
    lv_textarea_set_placeholder_text(ctx->ta_pass, T(ctx, "Wi-Fi 密码 (开放网络留空)", "Wi-Fi Password (blank if open)"));
    lv_textarea_set_placeholder_text(ctx->ta_proxy, T(ctx, "HTTP 代理 host:port (可选)", "HTTP Proxy host:port (optional)"));

    snprintf(buf, sizeof(buf),
             "%s: %s  |  IP: %s  |  Proxy: %s\nHTTP Date %s: %s",
             T(ctx, "网络", "Network"),
             s->wifi_connected ? T(ctx, "已连接", "Connected") : T(ctx, "未连接", "Disconnected"),
             s->ip_addr[0] ? s->ip_addr : "-",
             s->proxy[0] ? s->proxy : T(ctx, "直连", "Direct"),
             T(ctx, "时钟", "Clock"),
             s->clock_synced ? (s->clock_date[0] ? s->clock_date : "OK") : T(ctx, "待同步", "Pending"));
    lv_label_set_text(ctx->lbl_net_status, buf);

    /* Screen 3: Confirm */
    lv_label_set_text(ctx->lbl_confirm_h, T(ctx, "安装前两步安全确认", "Two-Step Pre-Install Safety Gate"));
    bool p_ok = preflight_ok(s);
    snprintf(buf, sizeof(buf),
             "%s: %s\n• %s: %d%%%s (min %d%%)\n• Bootloader: %s  |  Slot: %s",
             T(ctx, "预检状态", "Preflight"),
             p_ok ? T(ctx, "通过 — 允许继续", "PASS — Ready")
                  : T(ctx, "阻塞 — 不满足安全条件", "BLOCKED — Unsafe"),
             T(ctx, "电池", "Battery"), s->battery_pct,
             s->ac_online ? " + AC" : "", PIANO_MIN_BATTERY_PCT,
             s->unlocked ? "Unlocked" : "LOCKED", s->slot);
    lv_label_set_text(ctx->lbl_preflight, buf);
    lv_obj_set_style_border_color(ctx->lbl_preflight, p_ok ? COLOR_GREEN : COLOR_RED, 0);

    snprintf(buf, sizeof(buf),
             "%s: %s (%s)\n%s: %s\n%s: %s\n%s: %s",
             T(ctx, "模式", "Mode"), ui_mode_name(s->mode), ui_preset_name(s->preset),
             T(ctx, "摘要", "Summary"),
             s->plan_summary[0] ? s->plan_summary : T(ctx, "正在等待后端方案...", "Waiting for plan..."),
             T(ctx, "操作", "Actions"),
             s->plan_actions[0] ? s->plan_actions : "-",
             T(ctx, "备份目录", "Backup"),
             s->plan_backup_target[0] ? s->plan_backup_target : "EFI/piano-installer/backup/");
    lv_label_set_text(ctx->lbl_plan_box, buf);

    lv_label_set_text(ctx->lbl_confirm_step1,
                      s->mode == UI_MODE_RESTORE_ANDROID
                          ? T(ctx, "第 1 步：核对恢复方案并进入最终确认", "Step 1: Review & Open Restore Confirm")
                          : T(ctx, "第 1 步：核对方案并进入最终确认", "Step 1: Review & Open Final Confirm"));
    if (p_ok) lv_obj_clear_state(ctx->btn_confirm_step1, LV_STATE_DISABLED);
    else lv_obj_add_state(ctx->btn_confirm_step1, LV_STATE_DISABLED);

    /* Screen 4: Progress */
    lv_label_set_text(ctx->lbl_prog_h,
                      s->done_active ? T(ctx, "执行完成", "Completed")
                                     : T(ctx, "正在执行安装阶段", "Installation Progress"));
    for (int i = 0; i < PIANO_STAGE_COUNT; i++) {
        lv_label_set_text(ctx->stage_labels[i], s->lang == UI_LANG_ZH ? STAGE_NAMES_ZH[i] : STAGE_NAMES_EN[i]);
        lv_color_t c = COLOR_SURFACE_ALT;
        if (s->error_active && i == s->stage_index) c = COLOR_RED;
        else if (i < s->stage_index || s->done_active) c = COLOR_GREEN;
        else if (i == s->stage_index) c = COLOR_ACCENT;
        lv_obj_set_style_bg_color(ctx->stage_pills[i], c, 0);
    }
    lv_bar_set_value(ctx->bar_prog, s->progress_pct, LV_ANIM_OFF);
    snprintf(buf, sizeof(buf), "%d%%  |  %.1f MB/s  |  ETA: %02d:%02d",
             s->progress_pct, s->speed_mbps, s->eta_s / 60, s->eta_s % 60);
    lv_label_set_text(ctx->lbl_prog_stats, buf);
    lv_label_set_text(ctx->lbl_prog_msg,
                      s->done_active ? s->done_msg
                                     : (s->progress_msg[0] ? s->progress_msg : "..."));
    lv_label_set_text(ctx->lbl_log_title, T(ctx, "实时日志抽屉", "Live Log Drawer"));
    lv_label_set_text(ctx->lbl_log_drawer, s->log_buf[0] ? s->log_buf : T(ctx, "(暂无日志)", "(no logs yet)"));

    if (s->error_active) {
        lv_obj_clear_flag(ctx->panel_error, LV_OBJ_FLAG_HIDDEN);
        snprintf(buf, sizeof(buf), "%s [%s]: %s",
                 T(ctx, "安装出错", "Error"), s->error_code, s->error_msg);
        lv_label_set_text(ctx->lbl_error_msg, buf);
    } else {
        lv_obj_add_flag(ctx->panel_error, LV_OBJ_FLAG_HIDDEN);
    }
    lv_label_set_text(ctx->lbl_retry, T(ctx, "重试当前阶段", "Retry"));
    lv_label_set_text(ctx->lbl_restore_android, T(ctx, "恢复 Android", "Restore Android"));

    /* Step-2 Confirm Modal */
    if (s->confirm_modal_open) lv_obj_clear_flag(ctx->modal_confirm, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_add_flag(ctx->modal_confirm, LV_OBJ_FLAG_HIDDEN);
    lv_label_set_text(ctx->lbl_modal_title,
                      s->mode == UI_MODE_RESTORE_ANDROID
                          ? T(ctx, "第 2 步：最终确认恢复 Android", "Step 2: Final Confirm Restore Android")
                          : T(ctx, "第 2 步：最终确认写入 boot_a 并安装", "Step 2: Final Confirm Write boot_a & Install"));
    lv_label_set_text(ctx->lbl_modal_body,
                      s->mode == UI_MODE_RESTORE_ANDROID
                          ? T(ctx, "即将还原备份的 boot_a 与 GPT，并清除 sdam@7100。请再次确认。",
                                   "This will restore backed-up boot_a & GPT and clear sdam@7100. Confirm?")
                          : T(ctx, "已核对电量与分区方案。点击确认后将向后台发送不可逆写入指令。",
                                   "Preflight & plan verified. Clicking Confirm sends install=true to piano-setup."));
    lv_label_set_text(ctx->lbl_modal_cancel, T(ctx, "取消", "Cancel"));
    lv_label_set_text(ctx->lbl_modal_ok,
                      s->mode == UI_MODE_RESTORE_ANDROID
                          ? T(ctx, "确认恢复 Android", "Confirm Restore")
                          : T(ctx, "确认安装", "Confirm Install"));

    /* Diagnostics Modal */
    if (s->diag_modal_open) lv_obj_clear_flag(ctx->modal_diag, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_add_flag(ctx->modal_diag, LV_OBJ_FLAG_HIDDEN);
    snprintf(buf, sizeof(buf),
             "%s\n\n• USB CDC-ACM: %s (%s)\n• Host command: screen /dev/ttyACM0 115200\n• Physical keys: Vol+/Vol- (move focus), Power (activate)\n• Protected: windows #37 (%d GiB)",
             T(ctx, "串口回退与硬件输入说明", "CDC-ACM Fallback & Input Guide"),
             s->acm_port[0] ? s->acm_port : "/dev/ttyGS0",
             s->acm_ready ? T(ctx, "已就绪", "Ready") : T(ctx, "等待 USB 主机", "Waiting USB Host"),
             s->windows_gib);
    lv_label_set_text(ctx->lbl_diag_body, buf);
    lv_label_set_text(ctx->lbl_diag_close, T(ctx, "关闭", "Close"));

    style_mode_buttons(ctx);
}

/* ---------- Event Callbacks ---------- */

static void on_btn_lang(lv_event_t *e) {
    ui_ctx_t *ctx = (ui_ctx_t *)lv_event_get_user_data(e);
    ui_trigger_action(ctx, "btn_lang");
}
static void on_btn_back(lv_event_t *e) {
    ui_ctx_t *ctx = (ui_ctx_t *)lv_event_get_user_data(e);
    ui_trigger_action(ctx, "btn_back");
}
static void on_btn_next(lv_event_t *e) {
    ui_ctx_t *ctx = (ui_ctx_t *)lv_event_get_user_data(e);
    ui_trigger_action(ctx, "btn_next");
}
static void on_btn_mode(lv_event_t *e) {
    ui_ctx_t *ctx = (ui_ctx_t *)lv_event_get_user_data(e);
    int idx = (int)(intptr_t)lv_obj_get_user_data(lv_event_get_target_obj(e));
    ui_set_mode(ctx, (ui_mode_t)idx);
}
static void on_btn_preset(lv_event_t *e) {
    ui_ctx_t *ctx = (ui_ctx_t *)lv_event_get_user_data(e);
    int idx = (int)(intptr_t)lv_obj_get_user_data(lv_event_get_target_obj(e));
    ui_set_preset(ctx, (ui_preset_t)idx);
}
static void on_slider_changed(lv_event_t *e) {
    ui_ctx_t *ctx = (ui_ctx_t *)lv_event_get_user_data(e);
    int v = lv_slider_get_value(ctx->slider_macos);
    ui_set_macos_gib(ctx, v);
}
static void on_btn_scan(lv_event_t *e) {
    ui_ctx_t *ctx = (ui_ctx_t *)lv_event_get_user_data(e);
    ui_trigger_action(ctx, "btn_scan");
}
static void on_btn_connect(lv_event_t *e) {
    ui_ctx_t *ctx = (ui_ctx_t *)lv_event_get_user_data(e);
    ui_trigger_action(ctx, "btn_connect");
}
static void on_ta_focused(lv_event_t *e) {
    ui_ctx_t *ctx = (ui_ctx_t *)lv_event_get_user_data(e);
    lv_obj_t *ta = lv_event_get_target_obj(e);
    lv_keyboard_set_textarea(ctx->kbd, ta);
    lv_obj_clear_flag(ctx->kbd, LV_OBJ_FLAG_HIDDEN);
}
static void on_ta_defocused(lv_event_t *e) {
    ui_ctx_t *ctx = (ui_ctx_t *)lv_event_get_user_data(e);
    lv_obj_t *ta = lv_event_get_target_obj(e);
    if (ta == ctx->ta_ssid) copy_str(ctx->state.ssid, sizeof(ctx->state.ssid), lv_textarea_get_text(ta));
    if (ta == ctx->ta_pass) copy_str(ctx->state.password, sizeof(ctx->state.password), lv_textarea_get_text(ta));
    if (ta == ctx->ta_proxy) copy_str(ctx->state.proxy, sizeof(ctx->state.proxy), lv_textarea_get_text(ta));
}
static void on_kbd_ready(lv_event_t *e) {
    ui_ctx_t *ctx = (ui_ctx_t *)lv_event_get_user_data(e);
    lv_obj_add_flag(ctx->kbd, LV_OBJ_FLAG_HIDDEN);
}
static void on_btn_confirm_step1(lv_event_t *e) {
    ui_ctx_t *ctx = (ui_ctx_t *)lv_event_get_user_data(e);
    ui_trigger_action(ctx, "btn_confirm_step1");
}
static void on_btn_modal_cancel(lv_event_t *e) {
    ui_ctx_t *ctx = (ui_ctx_t *)lv_event_get_user_data(e);
    ui_trigger_action(ctx, "btn_confirm_cancel");
}
static void on_btn_modal_ok(lv_event_t *e) {
    ui_ctx_t *ctx = (ui_ctx_t *)lv_event_get_user_data(e);
    ui_trigger_action(ctx, "btn_confirm_step2");
}
static void on_btn_retry(lv_event_t *e) {
    ui_ctx_t *ctx = (ui_ctx_t *)lv_event_get_user_data(e);
    ui_trigger_action(ctx, "btn_retry");
}
static void on_btn_restore_android(lv_event_t *e) {
    ui_ctx_t *ctx = (ui_ctx_t *)lv_event_get_user_data(e);
    ui_trigger_action(ctx, "btn_restore_android");
}
static void on_btn_diag(lv_event_t *e) {
    ui_ctx_t *ctx = (ui_ctx_t *)lv_event_get_user_data(e);
    ui_trigger_action(ctx, "btn_diag");
}
static void on_btn_diag_close(lv_event_t *e) {
    ui_ctx_t *ctx = (ui_ctx_t *)lv_event_get_user_data(e);
    ui_trigger_action(ctx, "btn_diag_close");
}

/* ---------- Helper UI Builders ---------- */

static lv_obj_t *make_card(lv_obj_t *parent, ui_ctx_t *ctx, int w_pct) {
    lv_obj_t *c = lv_obj_create(parent);
    lv_obj_add_style(c, &ctx->st_card, 0);
    lv_obj_set_width(c, LV_PCT(w_pct));
    lv_obj_set_height(c, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(c, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(c, 8, 0);
    return c;
}

static lv_obj_t *make_btn(lv_obj_t *parent, ui_ctx_t *ctx, lv_obj_t **out_lbl,
                          lv_event_cb_t cb, const lv_style_t *extra_style) {
    lv_obj_t *b = lv_button_create(parent);
    lv_obj_add_style(b, &ctx->st_btn, 0);
    if (extra_style) lv_obj_add_style(b, extra_style, 0);
    lv_obj_t *l = lv_label_create(b);
    lv_obj_set_style_text_font(l, ctx->font_body, 0);
    lv_obj_center(l);
    if (out_lbl) *out_lbl = l;
    if (cb) lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, ctx);
    return b;
}

/* ---------- Public API ---------- */

ui_ctx_t *ui_init(const ui_config_t *cfg, ui_ipc_send_fn send_fn, void *send_user) {
    ui_ctx_t *ctx = (ui_ctx_t *)calloc(1, sizeof(*ctx));
    if (!ctx) return NULL;
    if (cfg) ctx->cfg = *cfg;
    if (ctx->cfg.width <= 0) ctx->cfg.width = 1280;
    if (ctx->cfg.height <= 0) ctx->cfg.height = 800;
    ctx->send_fn = send_fn;
    ctx->send_user = send_user;

    /* Default state */
    ui_state_t *s = &ctx->state;
    s->lang = ctx->cfg.initial_lang;
    s->screen = UI_SCREEN_WELCOME;
    s->mode = UI_MODE_CLEAN_INSTALL;
    s->preset = UI_PRESET_MACOS_HYPEROS;
    s->battery_pct = 80;
    s->ac_online = true;
    s->unlocked = true;
    copy_str(s->slot, sizeof(s->slot), "a");
    s->has_windows = true;
    s->windows_gib = 150;
    s->android_gib = 128;
    s->userdata_free_gib = 200;
    s->macos_min_gib = PIANO_MACOS_MIN_GIB;
    s->macos_max_gib = 180;
    s->linux_min_gib = PIANO_LINUX_MIN_GIB;
    s->macos_gib = 64;
    s->linux_rootfs_gib = PIANO_LINUX_MIN_GIB;
    s->acm_ready = true;
    copy_str(s->acm_port, sizeof(s->acm_port),
             (ctx->cfg.acm_port && ctx->cfg.acm_port[0]) ? ctx->cfg.acm_port : "/dev/ttyGS0");
    s->can_retry = true;
    s->can_restore = true;
    copy_str(s->stage_name, sizeof(s->stage_name), STAGE_NAMES_EN[0]);

    /* Load optional CJK TTF/OTF font */
    if (ctx->cfg.font_data && ctx->cfg.font_size > 0) {
        ctx->ttf_small = lv_tiny_ttf_create_data_ex(ctx->cfg.font_data, ctx->cfg.font_size,
                                                   14, LV_FONT_KERNING_NORMAL, 512);
        ctx->ttf_body  = lv_tiny_ttf_create_data_ex(ctx->cfg.font_data, ctx->cfg.font_size,
                                                   18, LV_FONT_KERNING_NORMAL, 512);
        ctx->ttf_title = lv_tiny_ttf_create_data_ex(ctx->cfg.font_data, ctx->cfg.font_size,
                                                   24, LV_FONT_KERNING_NORMAL, 512);
    }
    ctx->font_small = ctx->ttf_small ? ctx->ttf_small : &lv_font_montserrat_14;
    ctx->font_body  = ctx->ttf_body  ? ctx->ttf_body  : &lv_font_montserrat_16;
    ctx->font_title = ctx->ttf_title ? ctx->ttf_title : &lv_font_montserrat_24;

    /* Styles */
    lv_style_init(&ctx->st_screen);
    lv_style_set_bg_color(&ctx->st_screen, COLOR_BG);
    lv_style_set_bg_opa(&ctx->st_screen, LV_OPA_COVER);
    lv_style_set_text_color(&ctx->st_screen, COLOR_TEXT);
    lv_style_set_text_font(&ctx->st_screen, ctx->font_body);

    lv_style_init(&ctx->st_card);
    lv_style_set_bg_color(&ctx->st_card, COLOR_SURFACE);
    lv_style_set_bg_opa(&ctx->st_card, LV_OPA_COVER);
    lv_style_set_border_color(&ctx->st_card, COLOR_BORDER);
    lv_style_set_border_width(&ctx->st_card, 1);
    lv_style_set_radius(&ctx->st_card, 12);
    lv_style_set_pad_all(&ctx->st_card, 14);

    lv_style_init(&ctx->st_btn);
    lv_style_set_bg_color(&ctx->st_btn, COLOR_SURFACE_ALT);
    lv_style_set_bg_opa(&ctx->st_btn, LV_OPA_COVER);
    lv_style_set_border_color(&ctx->st_btn, COLOR_BORDER);
    lv_style_set_border_width(&ctx->st_btn, 1);
    lv_style_set_radius(&ctx->st_btn, 10);
    lv_style_set_pad_hor(&ctx->st_btn, 16);
    lv_style_set_pad_ver(&ctx->st_btn, 10);
    lv_style_set_text_color(&ctx->st_btn, COLOR_TEXT);

    lv_style_init(&ctx->st_btn_active);
    lv_style_set_bg_color(&ctx->st_btn_active, COLOR_ACCENT);
    lv_style_set_border_color(&ctx->st_btn_active, lv_color_hex(0x60A5FA));

    lv_style_init(&ctx->st_btn_danger);
    lv_style_set_bg_color(&ctx->st_btn_danger, COLOR_RED);
    lv_style_set_border_color(&ctx->st_btn_danger, lv_color_hex(0xF87171));

    lv_style_init(&ctx->st_btn_warn);
    lv_style_set_bg_color(&ctx->st_btn_warn, COLOR_AMBER);
    lv_style_set_border_color(&ctx->st_btn_warn, lv_color_hex(0xFBBF24));

    lv_style_init(&ctx->st_muted);
    lv_style_set_text_color(&ctx->st_muted, COLOR_MUTED);
    lv_style_set_text_font(&ctx->st_muted, ctx->font_small);

    ctx->keypad_group = lv_group_create();

    /* Root flex layout */
    ctx->root = lv_screen_active();
    lv_obj_clear_flag(ctx->root, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_style(ctx->root, &ctx->st_screen, 0);
    lv_obj_set_flex_flow(ctx->root, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_all(ctx->root, 0, 0);
    lv_obj_set_style_pad_row(ctx->root, 0, 0);

    /* Header */
    lv_obj_t *hdr = lv_obj_create(ctx->root);
    lv_obj_clear_flag(hdr, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(hdr, LV_PCT(100), 58);
    lv_obj_set_style_bg_color(hdr, COLOR_SURFACE, 0);
    lv_obj_set_style_border_width(hdr, 0, 0);
    lv_obj_set_style_radius(hdr, 0, 0);
    lv_obj_set_style_pad_hor(hdr, 16, 0);
    lv_obj_set_style_pad_ver(hdr, 0, 0);
    lv_obj_set_flex_flow(hdr, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(hdr, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    ctx->lbl_title = lv_label_create(hdr);
    lv_obj_set_style_text_font(ctx->lbl_title, ctx->font_title, 0);
    lv_obj_set_style_text_color(ctx->lbl_title, COLOR_TEXT, 0);
    lv_obj_set_flex_grow(ctx->lbl_title, 1);

    lv_obj_t *hdr_right = lv_obj_create(hdr);
    lv_obj_clear_flag(hdr_right, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(hdr_right, LV_SIZE_CONTENT, 46);
    lv_obj_set_style_bg_opa(hdr_right, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(hdr_right, 0, 0);
    lv_obj_set_style_pad_all(hdr_right, 0, 0);
    lv_obj_set_style_pad_column(hdr_right, 12, 0);
    lv_obj_set_flex_flow(hdr_right, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(hdr_right, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    ctx->lbl_battery = lv_label_create(hdr_right);
    lv_obj_set_style_text_font(ctx->lbl_battery, ctx->font_small, 0);
    ctx->lbl_clock = lv_label_create(hdr_right);
    lv_obj_set_style_text_font(ctx->lbl_clock, ctx->font_small, 0);

    ctx->btn_diag = make_btn(hdr_right, ctx, &ctx->lbl_acm, on_btn_diag, NULL);
    lv_obj_set_style_text_font(ctx->lbl_acm, ctx->font_small, 0);
    lv_obj_set_style_pad_ver(ctx->btn_diag, 6, 0);

    ctx->btn_lang = make_btn(hdr_right, ctx, &ctx->lbl_lang, on_btn_lang, &ctx->st_btn_active);
    lv_obj_set_style_text_font(ctx->lbl_lang, ctx->font_small, 0);
    lv_obj_set_style_pad_ver(ctx->btn_lang, 6, 0);

    /* Body container */
    lv_obj_t *body = lv_obj_create(ctx->root);
    lv_obj_clear_flag(body, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_width(body, LV_PCT(100));
    lv_obj_set_flex_grow(body, 1);
    lv_obj_set_style_bg_opa(body, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(body, 0, 0);
    lv_obj_set_style_pad_all(body, 16, 0);

    for (int i = 0; i < 5; i++) {
        ctx->screens[i] = lv_obj_create(body);
        lv_obj_clear_flag(ctx->screens[i], LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_size(ctx->screens[i], LV_PCT(100), LV_PCT(100));
        lv_obj_set_style_bg_opa(ctx->screens[i], LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(ctx->screens[i], 0, 0);
        lv_obj_set_style_pad_all(ctx->screens[i], 0, 0);
        lv_obj_set_flex_flow(ctx->screens[i], LV_FLEX_FLOW_COLUMN);
        lv_obj_set_style_pad_row(ctx->screens[i], 12, 0);
    }

    /* -------- Screen 0: Welcome -------- */
    ctx->lbl_welcome_h = lv_label_create(ctx->screens[0]);
    lv_obj_set_style_text_font(ctx->lbl_welcome_h, ctx->font_title, 0);
    ctx->lbl_welcome_sub = lv_label_create(ctx->screens[0]);
    lv_obj_add_style(ctx->lbl_welcome_sub, &ctx->st_muted, 0);

    lv_obj_t *mode_grid = lv_obj_create(ctx->screens[0]);
    lv_obj_set_size(mode_grid, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(mode_grid, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(mode_grid, 0, 0);
    lv_obj_set_style_pad_all(mode_grid, 0, 0);
    lv_obj_set_flex_flow(mode_grid, LV_FLEX_FLOW_ROW_WRAP);
    lv_obj_set_style_pad_column(mode_grid, 12, 0);
    lv_obj_set_style_pad_row(mode_grid, 12, 0);

    for (int i = 0; i < 4; i++) {
        ctx->btn_modes[i] = make_btn(mode_grid, ctx, &ctx->lbl_modes[i], on_btn_mode, NULL);
        lv_obj_set_user_data(ctx->btn_modes[i], (void *)(intptr_t)i);
        lv_obj_set_size(ctx->btn_modes[i], LV_PCT(48), 96);
    }

    lv_obj_t *dev_card = make_card(ctx->screens[0], ctx, 100);
    ctx->lbl_dev_summary = lv_label_create(dev_card);
    lv_obj_set_width(ctx->lbl_dev_summary, LV_PCT(100));

    /* -------- Screen 1: Layout -------- */
    ctx->lbl_layout_h = lv_label_create(ctx->screens[1]);
    lv_obj_set_style_text_font(ctx->lbl_layout_h, ctx->font_title, 0);

    lv_obj_t *preset_row = lv_obj_create(ctx->screens[1]);
    lv_obj_set_size(preset_row, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(preset_row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(preset_row, 0, 0);
    lv_obj_set_style_pad_all(preset_row, 0, 0);
    lv_obj_set_flex_flow(preset_row, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(preset_row, 12, 0);

    for (int i = 0; i < 3; i++) {
        ctx->btn_presets[i] = make_btn(preset_row, ctx, &ctx->lbl_presets[i], on_btn_preset, NULL);
        lv_obj_set_user_data(ctx->btn_presets[i], (void *)(intptr_t)i);
        lv_obj_set_flex_grow(ctx->btn_presets[i], 1);
        lv_obj_set_height(ctx->btn_presets[i], 76);
    }

    lv_obj_t *slider_card = make_card(ctx->screens[1], ctx, 100);
    ctx->lbl_preset_lock = lv_label_create(slider_card);
    ctx->lbl_slider_val = lv_label_create(slider_card);
    lv_obj_set_style_text_font(ctx->lbl_slider_val, ctx->font_title, 0);
    ctx->slider_macos = lv_slider_create(slider_card);
    lv_obj_set_width(ctx->slider_macos, LV_PCT(100));
    lv_slider_set_range(ctx->slider_macos, PIANO_MACOS_MIN_GIB, 180);
    lv_slider_set_value(ctx->slider_macos, s->macos_gib, LV_ANIM_OFF);
    lv_obj_add_event_cb(ctx->slider_macos, on_slider_changed, LV_EVENT_VALUE_CHANGED, ctx);

    ctx->lbl_layout_breakdown = lv_label_create(slider_card);
    lv_obj_set_width(ctx->lbl_layout_breakdown, LV_PCT(100));

    lv_obj_t *prot_card = make_card(ctx->screens[1], ctx, 100);
    lv_obj_set_style_border_color(prot_card, COLOR_AMBER, 0);
    ctx->lbl_protected_box = lv_label_create(prot_card);
    lv_obj_set_width(ctx->lbl_protected_box, LV_PCT(100));
    lv_obj_set_style_text_color(ctx->lbl_protected_box, lv_color_hex(0xFCD34D), 0);

    /* -------- Screen 2: Network -------- */
    ctx->lbl_net_h = lv_label_create(ctx->screens[2]);
    lv_obj_set_style_text_font(ctx->lbl_net_h, ctx->font_title, 0);

    lv_obj_t *net_cols = lv_obj_create(ctx->screens[2]);
    lv_obj_set_width(net_cols, LV_PCT(100));
    lv_obj_set_flex_grow(net_cols, 1);
    lv_obj_set_style_bg_opa(net_cols, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(net_cols, 0, 0);
    lv_obj_set_style_pad_all(net_cols, 0, 0);
    lv_obj_set_flex_flow(net_cols, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(net_cols, 12, 0);

    lv_obj_t *net_left = make_card(net_cols, ctx, 42);
    lv_obj_set_height(net_left, LV_PCT(100));
    ctx->btn_scan = make_btn(net_left, ctx, &ctx->lbl_scan, on_btn_scan, &ctx->st_btn_active);
    ctx->list_wifi = lv_list_create(net_left);
    lv_obj_set_width(ctx->list_wifi, LV_PCT(100));
    lv_obj_set_flex_grow(ctx->list_wifi, 1);
    lv_obj_set_style_bg_color(ctx->list_wifi, COLOR_BG, 0);

    lv_obj_t *net_right = make_card(net_cols, ctx, 56);
    lv_obj_set_height(net_right, LV_PCT(100));

    ctx->ta_ssid = lv_textarea_create(net_right);
    lv_textarea_set_one_line(ctx->ta_ssid, true);
    lv_obj_set_width(ctx->ta_ssid, LV_PCT(100));
    lv_obj_add_event_cb(ctx->ta_ssid, on_ta_focused, LV_EVENT_FOCUSED, ctx);
    lv_obj_add_event_cb(ctx->ta_ssid, on_ta_defocused, LV_EVENT_DEFOCUSED, ctx);

    ctx->ta_pass = lv_textarea_create(net_right);
    lv_textarea_set_one_line(ctx->ta_pass, true);
    lv_textarea_set_password_mode(ctx->ta_pass, true);
    lv_obj_set_width(ctx->ta_pass, LV_PCT(100));
    lv_obj_add_event_cb(ctx->ta_pass, on_ta_focused, LV_EVENT_FOCUSED, ctx);
    lv_obj_add_event_cb(ctx->ta_pass, on_ta_defocused, LV_EVENT_DEFOCUSED, ctx);

    ctx->ta_proxy = lv_textarea_create(net_right);
    lv_textarea_set_one_line(ctx->ta_proxy, true);
    lv_obj_set_width(ctx->ta_proxy, LV_PCT(100));
    lv_obj_add_event_cb(ctx->ta_proxy, on_ta_focused, LV_EVENT_FOCUSED, ctx);
    lv_obj_add_event_cb(ctx->ta_proxy, on_ta_defocused, LV_EVENT_DEFOCUSED, ctx);

    ctx->btn_connect = make_btn(net_right, ctx, &ctx->lbl_connect, on_btn_connect, &ctx->st_btn_active);
    ctx->lbl_net_status = lv_label_create(net_right);
    lv_obj_set_width(ctx->lbl_net_status, LV_PCT(100));

    ctx->kbd = lv_keyboard_create(ctx->screens[2]);
    lv_obj_set_size(ctx->kbd, LV_PCT(100), 190);
    lv_obj_add_flag(ctx->kbd, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_event_cb(ctx->kbd, on_kbd_ready, LV_EVENT_READY, ctx);
    lv_obj_add_event_cb(ctx->kbd, on_kbd_ready, LV_EVENT_CANCEL, ctx);

    /* -------- Screen 3: Confirm -------- */
    ctx->lbl_confirm_h = lv_label_create(ctx->screens[3]);
    lv_obj_set_style_text_font(ctx->lbl_confirm_h, ctx->font_title, 0);

    lv_obj_t *pref_card = make_card(ctx->screens[3], ctx, 100);
    ctx->lbl_preflight = lv_label_create(pref_card);
    lv_obj_set_width(ctx->lbl_preflight, LV_PCT(100));

    lv_obj_t *plan_card = make_card(ctx->screens[3], ctx, 100);
    lv_obj_set_flex_grow(plan_card, 1);
    ctx->lbl_plan_box = lv_label_create(plan_card);
    lv_obj_set_width(ctx->lbl_plan_box, LV_PCT(100));

    ctx->btn_confirm_step1 = make_btn(ctx->screens[3], ctx, &ctx->lbl_confirm_step1,
                                      on_btn_confirm_step1, &ctx->st_btn_danger);
    lv_obj_set_height(ctx->btn_confirm_step1, 52);

    /* -------- Screen 4: Progress -------- */
    ctx->lbl_prog_h = lv_label_create(ctx->screens[4]);
    lv_obj_set_style_text_font(ctx->lbl_prog_h, ctx->font_title, 0);

    lv_obj_t *stage_row = lv_obj_create(ctx->screens[4]);
    lv_obj_set_size(stage_row, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(stage_row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(stage_row, 0, 0);
    lv_obj_set_style_pad_all(stage_row, 0, 0);
    lv_obj_set_flex_flow(stage_row, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(stage_row, 8, 0);

    for (int i = 0; i < PIANO_STAGE_COUNT; i++) {
        ctx->stage_pills[i] = lv_obj_create(stage_row);
        lv_obj_clear_flag(ctx->stage_pills[i], LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_flex_grow(ctx->stage_pills[i], 1);
        lv_obj_set_height(ctx->stage_pills[i], 42);
        lv_obj_set_style_radius(ctx->stage_pills[i], 8, 0);
        lv_obj_set_style_border_width(ctx->stage_pills[i], 0, 0);
        lv_obj_set_style_bg_color(ctx->stage_pills[i], COLOR_SURFACE_ALT, 0);
        ctx->stage_labels[i] = lv_label_create(ctx->stage_pills[i]);
        lv_obj_set_style_text_font(ctx->stage_labels[i], ctx->font_small, 0);
        lv_obj_set_style_text_color(ctx->stage_labels[i], COLOR_TEXT, 0);
        lv_obj_center(ctx->stage_labels[i]);
    }

    lv_obj_t *prog_card = make_card(ctx->screens[4], ctx, 100);
    ctx->bar_prog = lv_bar_create(prog_card);
    lv_obj_set_size(ctx->bar_prog, LV_PCT(100), 22);
    lv_bar_set_range(ctx->bar_prog, 0, 100);
    ctx->lbl_prog_stats = lv_label_create(prog_card);
    ctx->lbl_prog_msg = lv_label_create(prog_card);

    lv_obj_t *log_card = make_card(ctx->screens[4], ctx, 100);
    lv_obj_set_flex_grow(log_card, 1);
    ctx->lbl_log_title = lv_label_create(log_card);
    lv_obj_set_style_text_font(ctx->lbl_log_title, ctx->font_small, 0);
    lv_obj_set_style_text_color(ctx->lbl_log_title, COLOR_MUTED, 0);
    ctx->lbl_log_drawer = lv_label_create(log_card);
    lv_obj_set_width(ctx->lbl_log_drawer, LV_PCT(100));
    lv_obj_set_style_text_font(ctx->lbl_log_drawer, ctx->font_small, 0);

    ctx->panel_error = make_card(ctx->screens[4], ctx, 100);
    lv_obj_set_style_border_color(ctx->panel_error, COLOR_RED, 0);
    ctx->lbl_error_msg = lv_label_create(ctx->panel_error);
    lv_obj_set_style_text_color(ctx->lbl_error_msg, lv_color_hex(0xFCA5A5), 0);
    lv_obj_t *err_btns = lv_obj_create(ctx->panel_error);
    lv_obj_set_size(err_btns, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(err_btns, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(err_btns, 0, 0);
    lv_obj_set_style_pad_all(err_btns, 0, 0);
    lv_obj_set_flex_flow(err_btns, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(err_btns, 12, 0);
    ctx->btn_retry = make_btn(err_btns, ctx, &ctx->lbl_retry, on_btn_retry, &ctx->st_btn_warn);
    ctx->btn_restore_android = make_btn(err_btns, ctx, &ctx->lbl_restore_android,
                                        on_btn_restore_android, &ctx->st_btn_danger);
    lv_obj_add_flag(ctx->panel_error, LV_OBJ_FLAG_HIDDEN);

    /* Footer */
    lv_obj_t *ftr = lv_obj_create(ctx->root);
    lv_obj_clear_flag(ftr, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(ftr, LV_PCT(100), 54);
    lv_obj_set_style_bg_color(ftr, COLOR_SURFACE, 0);
    lv_obj_set_style_border_width(ftr, 0, 0);
    lv_obj_set_style_radius(ftr, 0, 0);
    lv_obj_set_style_pad_hor(ftr, 16, 0);
    lv_obj_set_flex_flow(ftr, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(ftr, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    ctx->btn_back = make_btn(ftr, ctx, &ctx->lbl_back, on_btn_back, NULL);
    ctx->lbl_footer_hint = lv_label_create(ftr);
    lv_obj_add_style(ctx->lbl_footer_hint, &ctx->st_muted, 0);
    ctx->btn_next = make_btn(ftr, ctx, &ctx->lbl_next, on_btn_next, &ctx->st_btn_active);

    /* Step-2 Confirmation Modal Overlay */
    ctx->modal_confirm = lv_obj_create(ctx->root);
    lv_obj_add_flag(ctx->modal_confirm, LV_OBJ_FLAG_FLOATING);
    lv_obj_set_size(ctx->modal_confirm, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_bg_color(ctx->modal_confirm, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(ctx->modal_confirm, LV_OPA_70, 0);
    lv_obj_set_style_border_width(ctx->modal_confirm, 0, 0);
    lv_obj_set_flex_flow(ctx->modal_confirm, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(ctx->modal_confirm, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    lv_obj_t *mcard = make_card(ctx->modal_confirm, ctx, 62);
    lv_obj_set_style_border_color(mcard, COLOR_RED, 0);
    ctx->lbl_modal_title = lv_label_create(mcard);
    lv_obj_set_style_text_font(ctx->lbl_modal_title, ctx->font_title, 0);
    ctx->lbl_modal_body = lv_label_create(mcard);
    lv_obj_set_width(ctx->lbl_modal_body, LV_PCT(100));
    lv_obj_t *mbtns = lv_obj_create(mcard);
    lv_obj_set_size(mbtns, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(mbtns, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(mbtns, 0, 0);
    lv_obj_set_style_pad_all(mbtns, 0, 0);
    lv_obj_set_flex_flow(mbtns, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(mbtns, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(mbtns, 12, 0);
    ctx->btn_modal_cancel = make_btn(mbtns, ctx, &ctx->lbl_modal_cancel, on_btn_modal_cancel, NULL);
    ctx->btn_modal_ok = make_btn(mbtns, ctx, &ctx->lbl_modal_ok, on_btn_modal_ok, &ctx->st_btn_danger);
    lv_obj_add_flag(ctx->modal_confirm, LV_OBJ_FLAG_HIDDEN);

    /* Diagnostics / ACM Modal */
    ctx->modal_diag = lv_obj_create(ctx->root);
    lv_obj_add_flag(ctx->modal_diag, LV_OBJ_FLAG_FLOATING);
    lv_obj_set_size(ctx->modal_diag, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_bg_color(ctx->modal_diag, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(ctx->modal_diag, LV_OPA_70, 0);
    lv_obj_set_style_border_width(ctx->modal_diag, 0, 0);
    lv_obj_set_flex_flow(ctx->modal_diag, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(ctx->modal_diag, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    lv_obj_t *dcard = make_card(ctx->modal_diag, ctx, 62);
    ctx->lbl_diag_body = lv_label_create(dcard);
    lv_obj_set_width(ctx->lbl_diag_body, LV_PCT(100));
    ctx->btn_diag_close = make_btn(dcard, ctx, &ctx->lbl_diag_close, on_btn_diag_close, &ctx->st_btn_active);
    lv_obj_add_flag(ctx->modal_diag, LV_OBJ_FLAG_HIDDEN);

    ui_refresh_texts(ctx);
    rebuild_focus_group(ctx);
    emit_simple_cmd(ctx, "probe");
    return ctx;
}

void ui_destroy(ui_ctx_t *ctx) {
    if (!ctx) return;
    if (ctx->keypad_group) lv_group_delete(ctx->keypad_group);
    if (ctx->ttf_small) lv_tiny_ttf_destroy(ctx->ttf_small);
    if (ctx->ttf_body) lv_tiny_ttf_destroy(ctx->ttf_body);
    if (ctx->ttf_title) lv_tiny_ttf_destroy(ctx->ttf_title);
    lv_style_reset(&ctx->st_screen);
    lv_style_reset(&ctx->st_card);
    lv_style_reset(&ctx->st_btn);
    lv_style_reset(&ctx->st_btn_active);
    lv_style_reset(&ctx->st_btn_danger);
    lv_style_reset(&ctx->st_btn_warn);
    lv_style_reset(&ctx->st_muted);
    free(ctx);
}

const ui_state_t *ui_get_state(const ui_ctx_t *ctx) {
    return ctx ? &ctx->state : NULL;
}

lv_group_t *ui_get_keypad_group(ui_ctx_t *ctx) {
    return ctx ? ctx->keypad_group : NULL;
}

void ui_set_lang(ui_ctx_t *ctx, ui_lang_t lang) {
    if (!ctx) return;
    ctx->state.lang = lang;
    ui_refresh_texts(ctx);
}

void ui_set_screen(ui_ctx_t *ctx, ui_screen_t screen) {
    if (!ctx) return;
    if (screen != UI_SCREEN_CONFIRM) {
        ctx->state.confirm_step1_done = false;
        ctx->state.confirm_modal_open = false;
    }
    ctx->state.screen = screen;
    if (screen == UI_SCREEN_CONFIRM) {
        emit_simple_cmd(ctx, "plan_preview");
    }
    ui_refresh_texts(ctx);
    rebuild_focus_group(ctx);
}

void ui_set_mode(ui_ctx_t *ctx, ui_mode_t mode) {
    if (!ctx) return;
    ctx->state.mode = mode;
    emit_set_mode(ctx);
    ui_refresh_texts(ctx);
}

void ui_set_preset(ui_ctx_t *ctx, ui_preset_t preset) {
    if (!ctx) return;
    if (ctx->state.mode != UI_MODE_CLEAN_INSTALL) return;
    ctx->state.preset = preset;
    if (preset == UI_PRESET_MACOS_HYPEROS_LINUX && ctx->state.linux_rootfs_gib < PIANO_LINUX_MIN_GIB) {
        ctx->state.linux_rootfs_gib = PIANO_LINUX_MIN_GIB;
    }
    emit_set_mode(ctx);
    ui_refresh_texts(ctx);
}

int ui_set_macos_gib(ui_ctx_t *ctx, int gib) {
    if (!ctx) return -1;
    int min_g = ctx->state.macos_min_gib >= PIANO_MACOS_MIN_GIB
                    ? ctx->state.macos_min_gib
                    : PIANO_MACOS_MIN_GIB;
    int max_g = ctx->state.macos_max_gib >= min_g ? ctx->state.macos_max_gib : min_g;
    if (gib < min_g) gib = min_g;
    if (gib > max_g) gib = max_g;
    ctx->state.macos_gib = gib;
    emit_set_mode(ctx);
    ui_refresh_texts(ctx);
    return gib;
}

void ui_set_wifi_inputs(ui_ctx_t *ctx, const char *ssid, const char *password, const char *proxy) {
    if (!ctx) return;
    if (ssid) {
        copy_str(ctx->state.ssid, sizeof(ctx->state.ssid), ssid);
        lv_textarea_set_text(ctx->ta_ssid, ssid);
    }
    if (password) {
        copy_str(ctx->state.password, sizeof(ctx->state.password), password);
        lv_textarea_set_text(ctx->ta_pass, password);
    }
    if (proxy) {
        copy_str(ctx->state.proxy, sizeof(ctx->state.proxy), proxy);
        lv_textarea_set_text(ctx->ta_proxy, proxy);
    }
    ui_refresh_texts(ctx);
}

int ui_trigger_action(ui_ctx_t *ctx, const char *target) {
    if (!ctx || !target) return -1;
    ui_state_t *s = &ctx->state;

    if (strcmp(target, "btn_lang") == 0) {
        ui_set_lang(ctx, s->lang == UI_LANG_ZH ? UI_LANG_EN : UI_LANG_ZH);
        return 0;
    }
    if (strcmp(target, "btn_diag") == 0) {
        s->diag_modal_open = true;
        ui_refresh_texts(ctx);
        rebuild_focus_group(ctx);
        return 0;
    }
    if (strcmp(target, "btn_diag_close") == 0) {
        s->diag_modal_open = false;
        ui_refresh_texts(ctx);
        rebuild_focus_group(ctx);
        return 0;
    }
    if (strcmp(target, "btn_back") == 0) {
        if (s->screen > UI_SCREEN_WELCOME && s->screen < UI_SCREEN_PROGRESS) {
            ui_set_screen(ctx, (ui_screen_t)(s->screen - 1));
        }
        return 0;
    }
    if (strcmp(target, "btn_next") == 0) {
        if (s->screen < UI_SCREEN_CONFIRM) {
            if (s->screen == UI_SCREEN_WELCOME && s->mode == UI_MODE_RESTORE_ANDROID) {
                ui_set_screen(ctx, UI_SCREEN_CONFIRM);
            } else {
                ui_set_screen(ctx, (ui_screen_t)(s->screen + 1));
            }
        }
        return 0;
    }
    if (strcmp(target, "btn_scan") == 0) {
        emit_simple_cmd(ctx, "wifi_scan");
        return 0;
    }
    if (strcmp(target, "btn_connect") == 0) {
        const char *ssid = lv_textarea_get_text(ctx->ta_ssid);
        const char *pass = lv_textarea_get_text(ctx->ta_pass);
        const char *proxy = lv_textarea_get_text(ctx->ta_proxy);
        if (ssid && ssid[0]) copy_str(s->ssid, sizeof(s->ssid), ssid);
        if (pass) copy_str(s->password, sizeof(s->password), pass);
        if (proxy) copy_str(s->proxy, sizeof(s->proxy), proxy);

        cJSON *obj = cJSON_CreateObject();
        cJSON_AddStringToObject(obj, "cmd", "wifi_connect");
        cJSON_AddStringToObject(obj, "ssid", s->ssid);
        cJSON_AddStringToObject(obj, "password", s->password);
        cJSON_AddStringToObject(obj, "proxy", s->proxy);
        emit_json_obj(ctx, obj);
        return 0;
    }
    if (strcmp(target, "btn_confirm_step1") == 0) {
        if (!preflight_ok(s)) return -1;
        s->confirm_step1_done = true;
        s->confirm_modal_open = true;
        ui_refresh_texts(ctx);
        rebuild_focus_group(ctx);
        return 0;
    }
    if (strcmp(target, "btn_confirm_cancel") == 0) {
        s->confirm_modal_open = false;
        s->confirm_step1_done = false;
        ui_refresh_texts(ctx);
        rebuild_focus_group(ctx);
        return 0;
    }
    if (strcmp(target, "btn_confirm_step2") == 0) {
        /* Hard two-step confirmation guard */
        if (!s->confirm_step1_done || !s->confirm_modal_open || !preflight_ok(s)) {
            return -1;
        }
        s->confirm_modal_open = false;
        s->confirm_step1_done = false;
        s->error_active = false;
        s->done_active = false;

        if (s->mode == UI_MODE_RESTORE_ANDROID) {
            s->restore_emitted = true;
            cJSON *obj = cJSON_CreateObject();
            cJSON_AddStringToObject(obj, "cmd", "restore_android");
            cJSON_AddBoolToObject(obj, "confirm", 1);
            emit_json_obj(ctx, obj);
        } else {
            s->install_emitted = true;
            cJSON *obj = cJSON_CreateObject();
            cJSON_AddStringToObject(obj, "cmd", "install");
            cJSON_AddStringToObject(obj, "mode", ui_mode_name(s->mode));
            cJSON_AddStringToObject(obj, "preset", ui_preset_name(s->preset));
            cJSON_AddNumberToObject(obj, "macos_gib", s->macos_gib);
            cJSON_AddBoolToObject(obj, "confirm", 1);
            emit_json_obj(ctx, obj);
        }
        ui_set_screen(ctx, UI_SCREEN_PROGRESS);
        return 0;
    }
    if (strcmp(target, "btn_retry") == 0) {
        s->error_active = false;
        emit_simple_cmd(ctx, "retry");
        ui_refresh_texts(ctx);
        rebuild_focus_group(ctx);
        return 0;
    }
    if (strcmp(target, "btn_restore_android") == 0) {
        s->mode = UI_MODE_RESTORE_ANDROID;
        s->error_active = false;
        s->confirm_step1_done = true;
        s->confirm_modal_open = true;
        ui_refresh_texts(ctx);
        rebuild_focus_group(ctx);
        return 0;
    }
    return -1;
}

static int stage_index_from_name(const char *name) {
    if (!name) return 0;
    for (int i = 0; i < PIANO_STAGE_COUNT; i++) {
        if (strcmp(name, STAGE_NAMES_EN[i]) == 0) return i;
    }
    return 0;
}

int ui_handle_ipc_line(ui_ctx_t *ctx, const char *json_line) {
    if (!ctx || !json_line || !json_line[0]) return -1;
    cJSON *root = cJSON_Parse(json_line);
    if (!root) return -1;

    cJSON *ev = cJSON_GetObjectItemCaseSensitive(root, "event");
    if (!cJSON_IsString(ev) || !ev->valuestring) {
        cJSON_Delete(root);
        return -1;
    }

    ui_state_t *s = &ctx->state;
    copy_str(s->last_ipc_event, sizeof(s->last_ipc_event), ev->valuestring);

    if (strcmp(ev->valuestring, "state") == 0) {
        cJSON *it;
        if ((it = cJSON_GetObjectItemCaseSensitive(root, "battery_pct")) && cJSON_IsNumber(it))
            s->battery_pct = it->valueint;
        if ((it = cJSON_GetObjectItemCaseSensitive(root, "ac_online")) && cJSON_IsBool(it))
            s->ac_online = cJSON_IsTrue(it);
        if ((it = cJSON_GetObjectItemCaseSensitive(root, "unlocked")) && cJSON_IsBool(it))
            s->unlocked = cJSON_IsTrue(it);
        if ((it = cJSON_GetObjectItemCaseSensitive(root, "slot")) && cJSON_IsString(it))
            copy_str(s->slot, sizeof(s->slot), it->valuestring);
        if ((it = cJSON_GetObjectItemCaseSensitive(root, "has_windows")) && cJSON_IsBool(it))
            s->has_windows = cJSON_IsTrue(it);
        if ((it = cJSON_GetObjectItemCaseSensitive(root, "windows_gib")) && cJSON_IsNumber(it))
            s->windows_gib = it->valueint;
        if ((it = cJSON_GetObjectItemCaseSensitive(root, "android_gib")) && cJSON_IsNumber(it))
            s->android_gib = it->valueint;
        if ((it = cJSON_GetObjectItemCaseSensitive(root, "linux_gib")) && cJSON_IsNumber(it))
            s->linux_gib = it->valueint;
        if ((it = cJSON_GetObjectItemCaseSensitive(root, "userdata_free_gib")) && cJSON_IsNumber(it))
            s->userdata_free_gib = it->valueint;
        if ((it = cJSON_GetObjectItemCaseSensitive(root, "macos_min_gib")) && cJSON_IsNumber(it))
            s->macos_min_gib = it->valueint >= PIANO_MACOS_MIN_GIB ? it->valueint : PIANO_MACOS_MIN_GIB;
        if ((it = cJSON_GetObjectItemCaseSensitive(root, "macos_max_gib")) && cJSON_IsNumber(it))
            s->macos_max_gib = it->valueint >= s->macos_min_gib ? it->valueint : s->macos_min_gib;
        if ((it = cJSON_GetObjectItemCaseSensitive(root, "macos_gib")) && cJSON_IsNumber(it)) {
            int g = it->valueint;
            if (g < s->macos_min_gib) g = s->macos_min_gib;
            if (g > s->macos_max_gib) g = s->macos_max_gib;
            s->macos_gib = g;
        }
        if ((it = cJSON_GetObjectItemCaseSensitive(root, "acm_ready")) && cJSON_IsBool(it))
            s->acm_ready = cJSON_IsTrue(it);
        if ((it = cJSON_GetObjectItemCaseSensitive(root, "acm_port")) && cJSON_IsString(it))
            copy_str(s->acm_port, sizeof(s->acm_port), it->valuestring);
    } else if (strcmp(ev->valuestring, "wifi_list") == 0) {
        cJSON *nets = cJSON_GetObjectItemCaseSensitive(root, "networks");
        s->wifi_net_count = 0;
        if (cJSON_IsArray(nets)) {
            cJSON *item = NULL;
            cJSON_ArrayForEach(item, nets) {
                if (s->wifi_net_count >= PIANO_MAX_WIFI_NETS) break;
                cJSON *ssid = cJSON_GetObjectItemCaseSensitive(item, "ssid");
                cJSON *rssi = cJSON_GetObjectItemCaseSensitive(item, "rssi");
                cJSON *sec  = cJSON_GetObjectItemCaseSensitive(item, "secured");
                if (cJSON_IsString(ssid) && ssid->valuestring) {
                    ui_wifi_net_t *w = &s->wifi_nets[s->wifi_net_count++];
                    copy_str(w->ssid, sizeof(w->ssid), ssid->valuestring);
                    w->rssi = cJSON_IsNumber(rssi) ? rssi->valueint : -60;
                    w->secured = cJSON_IsBool(sec) ? cJSON_IsTrue(sec) : true;
                }
            }
        }
        rebuild_wifi_list(ctx);
    } else if (strcmp(ev->valuestring, "wifi_status") == 0) {
        cJSON *it;
        if ((it = cJSON_GetObjectItemCaseSensitive(root, "connected")) && cJSON_IsBool(it))
            s->wifi_connected = cJSON_IsTrue(it);
        if ((it = cJSON_GetObjectItemCaseSensitive(root, "ssid")) && cJSON_IsString(it))
            copy_str(s->ssid, sizeof(s->ssid), it->valuestring);
        if ((it = cJSON_GetObjectItemCaseSensitive(root, "ip")) && cJSON_IsString(it))
            copy_str(s->ip_addr, sizeof(s->ip_addr), it->valuestring);
        if ((it = cJSON_GetObjectItemCaseSensitive(root, "proxy")) && cJSON_IsString(it))
            copy_str(s->proxy, sizeof(s->proxy), it->valuestring);
        if ((it = cJSON_GetObjectItemCaseSensitive(root, "clock_synced")) && cJSON_IsBool(it))
            s->clock_synced = cJSON_IsTrue(it);
        if ((it = cJSON_GetObjectItemCaseSensitive(root, "date")) && cJSON_IsString(it))
            copy_str(s->clock_date, sizeof(s->clock_date), it->valuestring);
    } else if (strcmp(ev->valuestring, "plan") == 0) {
        cJSON *it;
        if ((it = cJSON_GetObjectItemCaseSensitive(root, "summary")) && cJSON_IsString(it))
            copy_str(s->plan_summary, sizeof(s->plan_summary), it->valuestring);
        if ((it = cJSON_GetObjectItemCaseSensitive(root, "backup_target")) && cJSON_IsString(it))
            copy_str(s->plan_backup_target, sizeof(s->plan_backup_target), it->valuestring);
        if ((it = cJSON_GetObjectItemCaseSensitive(root, "actions")) && cJSON_IsArray(it)) {
            s->plan_actions[0] = '\0';
            cJSON *a = NULL;
            cJSON_ArrayForEach(a, it) {
                if (cJSON_IsString(a) && a->valuestring) {
                    size_t cur = strlen(s->plan_actions);
                    snprintf(s->plan_actions + cur, sizeof(s->plan_actions) - cur,
                             "%s%s", cur ? "; " : "", a->valuestring);
                }
            }
        }
    } else if (strcmp(ev->valuestring, "progress") == 0) {
        cJSON *it;
        if ((it = cJSON_GetObjectItemCaseSensitive(root, "stage")) && cJSON_IsString(it)) {
            copy_str(s->stage_name, sizeof(s->stage_name), it->valuestring);
            s->stage_index = stage_index_from_name(it->valuestring);
        }
        if ((it = cJSON_GetObjectItemCaseSensitive(root, "stage_index")) && cJSON_IsNumber(it)) {
            if (it->valueint >= 0 && it->valueint < PIANO_STAGE_COUNT) s->stage_index = it->valueint;
        }
        if ((it = cJSON_GetObjectItemCaseSensitive(root, "pct")) && cJSON_IsNumber(it))
            s->progress_pct = it->valueint;
        if ((it = cJSON_GetObjectItemCaseSensitive(root, "speed_mbps")) && cJSON_IsNumber(it))
            s->speed_mbps = it->valuedouble;
        if ((it = cJSON_GetObjectItemCaseSensitive(root, "eta_s")) && cJSON_IsNumber(it))
            s->eta_s = it->valueint;
        if ((it = cJSON_GetObjectItemCaseSensitive(root, "message")) && cJSON_IsString(it))
            copy_str(s->progress_msg, sizeof(s->progress_msg), it->valuestring);
        s->error_active = false;
    } else if (strcmp(ev->valuestring, "log") == 0) {
        cJSON *lvl = cJSON_GetObjectItemCaseSensitive(root, "level");
        cJSON *ln  = cJSON_GetObjectItemCaseSensitive(root, "line");
        if (cJSON_IsString(ln) && ln->valuestring) {
            append_log_line(s, cJSON_IsString(lvl) ? lvl->valuestring : "info", ln->valuestring);
        }
    } else if (strcmp(ev->valuestring, "error") == 0) {
        s->error_active = true;
        cJSON *it;
        if ((it = cJSON_GetObjectItemCaseSensitive(root, "code")) && cJSON_IsString(it))
            copy_str(s->error_code, sizeof(s->error_code), it->valuestring);
        if ((it = cJSON_GetObjectItemCaseSensitive(root, "message")) && cJSON_IsString(it))
            copy_str(s->error_msg, sizeof(s->error_msg), it->valuestring);
        if ((it = cJSON_GetObjectItemCaseSensitive(root, "can_retry")) && cJSON_IsBool(it))
            s->can_retry = cJSON_IsTrue(it);
        if ((it = cJSON_GetObjectItemCaseSensitive(root, "can_restore")) && cJSON_IsBool(it))
            s->can_restore = cJSON_IsTrue(it);
        append_log_line(s, "error", s->error_msg);
        rebuild_focus_group(ctx);
    } else if (strcmp(ev->valuestring, "done") == 0) {
        s->done_active = true;
        s->error_active = false;
        s->progress_pct = 100;
        cJSON *it = cJSON_GetObjectItemCaseSensitive(root, "message");
        if (cJSON_IsString(it) && it->valuestring) {
            copy_str(s->done_msg, sizeof(s->done_msg), it->valuestring);
        }
    }

    cJSON_Delete(root);
    ui_refresh_texts(ctx);
    return 0;
}

const char *ui_screen_name(ui_screen_t screen) {
    switch (screen) {
    case UI_SCREEN_WELCOME:  return "welcome";
    case UI_SCREEN_LAYOUT:   return "layout";
    case UI_SCREEN_NETWORK:  return "network";
    case UI_SCREEN_CONFIRM:  return "confirm";
    case UI_SCREEN_PROGRESS: return "progress";
    }
    return "unknown";
}

const char *ui_mode_name(ui_mode_t mode) {
    switch (mode) {
    case UI_MODE_CLEAN_INSTALL:   return "clean_install";
    case UI_MODE_REINSTALL:       return "reinstall";
    case UI_MODE_UPGRADE_ONLY:    return "upgrade";
    case UI_MODE_RESTORE_ANDROID: return "restore_android";
    }
    return "clean_install";
}

const char *ui_preset_name(ui_preset_t preset) {
    switch (preset) {
    case UI_PRESET_MACOS_HYPEROS:       return "macos_hyperos";
    case UI_PRESET_MACOS_HYPEROS_LINUX: return "macos_hyperos_linux";
    case UI_PRESET_PURE_MACOS:          return "pure_macos";
    }
    return "macos_hyperos";
}
