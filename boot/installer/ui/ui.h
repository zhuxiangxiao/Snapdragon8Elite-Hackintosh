/* SPDX-License-Identifier: MIT */
/**
 * Bilingual Touch + Key-Navigable LVGL Installer UI State Machine & IPC Contract.
 */

#ifndef PIANO_INSTALLER_UI_H
#define PIANO_INSTALLER_UI_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

#define PIANO_MACOS_MIN_GIB     40
#define PIANO_LINUX_MIN_GIB     60
#define PIANO_MIN_BATTERY_PCT   30
#define PIANO_STAGE_COUNT       6
#define PIANO_MAX_WIFI_NETS     16
#define PIANO_LOG_BUF_BYTES     4096

typedef enum {
    UI_LANG_ZH = 0,
    UI_LANG_EN = 1,
} ui_lang_t;

typedef enum {
    UI_SCREEN_WELCOME  = 0,
    UI_SCREEN_LAYOUT   = 1,
    UI_SCREEN_NETWORK  = 2,
    UI_SCREEN_CONFIRM  = 3,
    UI_SCREEN_PROGRESS = 4,
} ui_screen_t;

typedef enum {
    UI_MODE_CLEAN_INSTALL   = 0, /* Mode A */
    UI_MODE_REINSTALL       = 1, /* Mode B */
    UI_MODE_UPGRADE_ONLY    = 2,
    UI_MODE_RESTORE_ANDROID = 3,
} ui_mode_t;

typedef enum {
    UI_PRESET_MACOS_HYPEROS       = 0,
    UI_PRESET_MACOS_HYPEROS_LINUX = 1,
    UI_PRESET_PURE_MACOS          = 2,
} ui_preset_t;

typedef struct {
    char ssid[64];
    int  rssi;
    bool secured;
} ui_wifi_net_t;

typedef void (*ui_ipc_send_fn)(const char *json_line, void *user_data);

typedef struct {
    int         width;
    int         height;
    ui_lang_t   initial_lang;
    const void *font_data;
    size_t      font_size;
    const char *acm_port;
} ui_config_t;

typedef struct {
    ui_lang_t   lang;
    ui_screen_t screen;
    ui_mode_t   mode;
    ui_preset_t preset;

    /* Hardware & partition telemetry */
    int  battery_pct;
    bool ac_online;
    bool unlocked;
    char slot[8];
    bool has_windows;
    int  windows_gib;
    int  android_gib;
    int  linux_gib;
    int  userdata_free_gib;
    int  macos_min_gib;
    int  macos_max_gib;
    int  linux_min_gib;
    int  macos_gib;
    int  linux_rootfs_gib;
    bool acm_ready;
    char acm_port[64];

    /* Network & clock */
    ui_wifi_net_t wifi_nets[PIANO_MAX_WIFI_NETS];
    int           wifi_net_count;
    char          ssid[64];
    char          password[128];
    char          proxy[128];
    bool          wifi_connected;
    char          ip_addr[64];
    bool          clock_synced;
    char          clock_date[64];

    /* Plan & two-step confirmation */
    char plan_summary[512];
    char plan_protected[256];
    char plan_actions[512];
    char plan_backup_target[128];
    bool confirm_step1_done;
    bool confirm_modal_open;
    bool install_emitted;
    bool restore_emitted;

    /* Progress & error recovery */
    int   stage_index; /* 0..5 */
    char  stage_name[32];
    int   progress_pct;
    double speed_mbps;
    int   eta_s;
    char  progress_msg[256];
    bool  error_active;
    char  error_code[32];
    char  error_msg[256];
    bool  can_retry;
    bool  can_restore;
    bool  done_active;
    char  done_msg[256];
    char  log_buf[PIANO_LOG_BUF_BYTES];
    size_t log_len;

    /* Diagnostics modal */
    bool diag_modal_open;
    char last_ipc_event[64];
} ui_state_t;

typedef struct ui_ctx ui_ctx_t;

ui_ctx_t *ui_init(const ui_config_t *cfg, ui_ipc_send_fn send_fn, void *send_user);
void      ui_destroy(ui_ctx_t *ctx);

const ui_state_t *ui_get_state(const ui_ctx_t *ctx);
lv_group_t       *ui_get_keypad_group(ui_ctx_t *ctx);

int  ui_handle_ipc_line(ui_ctx_t *ctx, const char *json_line);
void ui_set_lang(ui_ctx_t *ctx, ui_lang_t lang);
void ui_set_screen(ui_ctx_t *ctx, ui_screen_t screen);
void ui_set_mode(ui_ctx_t *ctx, ui_mode_t mode);
void ui_set_preset(ui_ctx_t *ctx, ui_preset_t preset);
int  ui_set_macos_gib(ui_ctx_t *ctx, int gib);
void ui_set_wifi_inputs(ui_ctx_t *ctx, const char *ssid, const char *password, const char *proxy);
int  ui_trigger_action(ui_ctx_t *ctx, const char *target);
void ui_refresh_texts(ui_ctx_t *ctx);

const char *ui_screen_name(ui_screen_t screen);
const char *ui_mode_name(ui_mode_t mode);
const char *ui_preset_name(ui_preset_t preset);

#ifdef __cplusplus
}
#endif

#endif /* PIANO_INSTALLER_UI_H */
