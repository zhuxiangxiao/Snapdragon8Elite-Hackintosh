# `boot/installer/ui/` — Bilingual Touch & Key-Navigable LVGL Installer Frontend

`piano-installer-ui` is the standalone, zero-SDL LVGL v9.2.2 graphical frontend for the on-device Xiaomi Pad 8 Pro (`piano`) zero-PC macOS 27.3 installer.

## Dependencies & Pinning

All external dependencies are pinned by URL, commit, and SHA-256 digest in [`pins/installer-ui.lock.toml`](../../../pins/installer-ui.lock.toml) and fetched only at build time into gitignored `out/installer-ui-cache/` (never committed to Git):

- `lvgl` (`v9.2.2`) — software renderer + TinyTTF + widget toolkit
- `cJSON` (`v1.7.18`) — JSON Line IPC parser/serializer
- `NotoSansCJKsc-Regular.otf` (`Sans2.004`) — Simplified Chinese + ASCII font

## Building & Host Testing

```bash
# Native host build + headless framebuffer & JSON IPC regression
./boot/installer/ui/build --host

# Static ARM64 cross-build for installer.img initramfs (on Linux build host)
./boot/installer/ui/build --arch arm64
```

## CLI Options

```text
piano-installer-ui [--host] [--backend {drm,headless}] [--lang {zh,en}]
                   [--headless-script <actions.jsonl>] [--screenshot-dir <dir>]
                   [--ipc-cmd <cmd>] [--font <otf>] [--acm-dev <path>]
                   [--width <px>] [--height <px>]
```

- `--backend drm`: Linux DRM dumb-buffer (`/dev/dri/card0` with `/dev/fb0` fallback) + Linux `evdev` touch/keys/mouse (no `libdrm` or SDL runtime dependency).
- `--backend headless`: Software `XRGB8888` framebuffer driven by `--headless-script` with PNG/PPM screenshot capture.
- Input support: Touch (`evdev`), `Volume+` / `Volume-` / `Power` physical key focus navigation, USB/cover keyboard + mouse, and `/dev/ttyGS0` CDC-ACM fallback status/guide.

## JSON Line IPC Contract (`ui.c` <-> `piano-setup`)

- Outgoing commands: `probe`, `set_mode`, `wifi_scan`, `wifi_connect`, `plan_preview`, `install` (`confirm: true` gated behind two-step modal + battery/AC preflight), `restore_android` (`confirm: true`), `retry`.
- Incoming events: `state`, `wifi_list`, `wifi_status`, `plan`, `progress`, `log`, `error`, `done`.
