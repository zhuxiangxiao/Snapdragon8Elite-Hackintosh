#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Host regression tests for Milestone M5 (boot/installer/ui/ + pins/installer-ui.lock.toml)."""

from __future__ import annotations

import hashlib
import json
import os
import re
import struct
import subprocess
import sys
import tempfile
import unittest
import zlib
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
UI_DIR = REPO_ROOT / "boot" / "installer" / "ui"
BUILD_SCRIPT = UI_DIR / "build"
LOCK_FILE = REPO_ROOT / "pins" / "installer-ui.lock.toml"
HOST_BIN = REPO_ROOT / "out" / "installer-ui" / "host" / "piano-installer-ui"


def _load_toml(path: Path) -> dict:
    text = path.read_text(encoding="utf-8")
    try:
        import tomllib
        return tomllib.loads(text)
    except ImportError:
        data: dict = {"package": {}, "asset": {}}
        section = None
        for raw in text.splitlines():
            line = raw.split("#", 1)[0].strip()
            if not line:
                continue
            m = re.match(r"^\[([A-Za-z0-9_]+)\.([A-Za-z0-9_]+)\]$", line)
            if m:
                section = data.setdefault(m.group(1), {}).setdefault(m.group(2), {})
                continue
            kv = re.match(r'^([A-Za-z0-9_]+)\s*=\s*"([^"]*)"$', line)
            if kv and section is not None:
                section[kv.group(1)] = kv.group(2)
        return data


def _decode_png_rgb(path: Path) -> tuple[int, int, bytes]:
    raw = path.read_bytes()
    if raw[:8] != b"\x89PNG\r\n\x1a\n":
        raise AssertionError(f"{path} missing PNG signature")
    pos = 8
    w = h = 0
    idat = bytearray()
    while pos + 8 <= len(raw):
        length = struct.unpack(">I", raw[pos:pos + 4])[0]
        ctype = raw[pos + 4:pos + 8]
        chunk = raw[pos + 8:pos + 8 + length]
        pos += 12 + length
        if ctype == b"IHDR":
            w, h = struct.unpack(">II", chunk[:8])
        elif ctype == b"IDAT":
            idat.extend(chunk)
        elif ctype == b"IEND":
            break
    decompressed = zlib.decompress(bytes(idat))
    return w, h, decompressed


def _decode_ppm_rgb(path: Path) -> tuple[int, int, bytes]:
    raw = path.read_bytes()
    m = re.match(rb"P6\s+(\d+)\s+(\d+)\s+255\s", raw)
    if not m:
        raise AssertionError(f"{path} invalid PPM header")
    w, h = int(m.group(1)), int(m.group(2))
    payload = raw[m.end():]
    if len(payload) != w * h * 3:
        raise AssertionError(f"{path} PPM byte size mismatch: {len(payload)} != {w * h * 3}")
    return w, h, payload


def _assert_nonblank(buf: bytes, label: str) -> str:
    samples = set()
    step = max(1, len(buf) // 4096)
    for i in range(0, len(buf), step):
        samples.add(buf[i])
    if len(samples) < 4:
        raise AssertionError(f"{label} appears blank (only {len(samples)} distinct sampled bytes)")
    return hashlib.sha256(buf).hexdigest()


def _write_mock_ipc_script(path: Path, battery_pct: int = 85, ac_online: bool = True) -> None:
    path.write_text(
        f"""#!/usr/bin/env python3
import json, sys
log_path = sys.argv[1]
for raw in sys.stdin:
    raw = raw.strip()
    if not raw:
        continue
    with open(log_path, "a", encoding="utf-8") as lf:
        lf.write(raw + "\\n")
    msg = json.loads(raw)
    cmd = msg.get("cmd")
    if cmd == "probe":
        print(json.dumps({{
            "event": "state",
            "battery_pct": {battery_pct},
            "ac_online": {str(ac_online)},
            "unlocked": True,
            "slot": "a",
            "has_windows": True,
            "windows_gib": 150,
            "android_gib": 128,
            "userdata_free_gib": 220,
            "macos_min_gib": 40,
            "macos_max_gib": 180,
            "macos_gib": 64,
            "acm_ready": True,
            "acm_port": "/dev/ttyGS0"
        }}), flush=True)
    elif cmd == "wifi_scan":
        print(json.dumps({{
            "event": "wifi_list",
            "networks": [
                {{"ssid": "Lab-WiFi-5G", "rssi": -42, "secured": True}},
                {{"ssid": "Guest-Open", "rssi": -68, "secured": False}}
            ]
        }}), flush=True)
    elif cmd == "wifi_connect":
        print(json.dumps({{
            "event": "wifi_status",
            "connected": True,
            "ssid": msg.get("ssid", ""),
            "ip": "192.0.2.42",
            "proxy": msg.get("proxy", ""),
            "clock_synced": True,
            "date": "2026-12-25T12:00:00Z"
        }}), flush=True)
    elif cmd == "plan_preview":
        print(json.dumps({{
            "event": "plan",
            "summary": "Mode A Clean Install (windows #37 150 GiB protected)",
            "actions": ["Create macos_esp (1 GiB FAT32)", "Create macos (40 GiB APFS)"],
            "backup_target": "EFI/piano-installer/backup/"
        }}), flush=True)
    elif cmd == "install":
        print(json.dumps({{
            "event": "log",
            "level": "info",
            "line": "Starting staged installation..."
        }}), flush=True)
        print(json.dumps({{
            "event": "progress",
            "stage": "Download",
            "stage_index": 3,
            "pct": 60,
            "speed_mbps": 52.3,
            "eta_s": 75,
            "message": "Downloading OS.dmg.aea..."
        }}), flush=True)
    elif cmd == "retry":
        print(json.dumps({{
            "event": "progress",
            "stage": "Download",
            "stage_index": 3,
            "pct": 75,
            "speed_mbps": 44.0,
            "eta_s": 40,
            "message": "Retrying Download..."
        }}), flush=True)
    elif cmd == "restore_android":
        print(json.dumps({{
            "event": "done",
            "mode": "restore_android",
            "message": "Stock boot_a and GPT restored; sdam@7100 cleared."
        }}), flush=True)
""",
        encoding="utf-8",
    )


class TestInstallerUi(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        if not HOST_BIN.is_file():
            subprocess.run([str(BUILD_SCRIPT), "--host", "--build-only"], check=True)

    def test_01_lockfile_and_oss_hygiene(self) -> None:
        self.assertTrue(LOCK_FILE.is_file(), "Missing pins/installer-ui.lock.toml")
        self.assertTrue(os.access(BUILD_SCRIPT, os.X_OK), "boot/installer/ui/build must be executable")
        lock = _load_toml(LOCK_FILE)
        for grp, key in (("package", "lvgl"), ("package", "cjson"), ("asset", "noto_cjk_sc")):
            entry = lock[grp][key]
            self.assertTrue(entry["url"].startswith("https://"), f"{grp}.{key} URL must be HTTPS")
            self.assertRegex(entry["sha256"], r"^[0-9a-f]{64}$", f"{grp}.{key} invalid SHA-256")
            self.assertRegex(entry["commit"], r"^[0-9a-f]{40}$", f"{grp}.{key} invalid commit")

        # Ensure zero fonts or binaries are committed under boot/installer/ui/ or pins/
        for folder in (UI_DIR, REPO_ROOT / "pins"):
            for p in folder.rglob("*"):
                if p.is_file():
                    self.assertNotIn(p.suffix.lower(), {".otf", ".ttf", ".o", ".a", ".so", ".png", ".ppm"})

    def test_02_cli_rejects_sdl_and_host_drm(self) -> None:
        self.assertTrue(HOST_BIN.is_file())
        r_sdl = subprocess.run([str(HOST_BIN), "--host", "--backend", "sdl"], capture_output=True, text=True)
        self.assertNotEqual(r_sdl.returncode, 0)
        self.assertIn("unsupported backend", r_sdl.stderr)

        r_drm = subprocess.run([str(HOST_BIN), "--host", "--backend", "drm"], capture_output=True, text=True)
        self.assertNotEqual(r_drm.returncode, 0)

    def test_03_full_mode_a_flow_screenshots_and_ipc(self) -> None:
        with tempfile.TemporaryDirectory(prefix="m5-ui-flow-") as td:
            td_path = Path(td)
            mock_py = td_path / "mock_setup.py"
            ipc_log = td_path / "ipc.jsonl"
            shot_dir = td_path / "shots"
            script_path = td_path / "actions.jsonl"
            _write_mock_ipc_script(mock_py, battery_pct=85, ac_online=True)

            actions = [
                {"action": "wait_ipc", "event": "state"},
                {"action": "screenshot", "name": "01_welcome_zh.png"},
                {"action": "screenshot", "name": "01_welcome_zh.ppm"},
                {"action": "click", "target": "btn_lang"},
                {"action": "assert_state", "lang": "en"},
                {"action": "screenshot", "name": "02_welcome_en.png"},
                {"action": "click", "target": "btn_next"},
                {"action": "assert_state", "screen": "layout"},
                # Lower-bound enforcement (< 40 GiB clamps to 40)
                {"action": "set_slider", "value": 12},
                {"action": "assert_state", "macos_gib": 40},
                {"action": "select_preset", "preset": "macos_hyperos_linux"},
                {"action": "screenshot", "name": "03_layout_en.png"},
                {"action": "click", "target": "btn_next"},
                {"action": "assert_state", "screen": "network"},
                {"action": "click", "target": "btn_scan"},
                {"action": "wait_ipc", "event": "wifi_list"},
                {"action": "set_wifi", "ssid": "Lab-WiFi-5G", "password": "example_pass", "proxy": "127.0.0.1:8080"},
                {"action": "click", "target": "btn_connect"},
                {"action": "wait_ipc", "event": "wifi_status"},
                {"action": "screenshot", "name": "04_network_en.png"},
                {"action": "click", "target": "btn_next"},
                {"action": "wait_ipc", "event": "plan"},
                # Two-step gate: step2 cannot fire without step1
                {"action": "click", "target": "btn_confirm_step2", "expect_fail": True},
                {"action": "assert_state", "install_emitted": False},
                {"action": "click", "target": "btn_confirm_step1"},
                {"action": "click", "target": "btn_confirm_cancel"},
                {"action": "assert_state", "install_emitted": False},
                {"action": "click", "target": "btn_confirm_step1"},
                {"action": "screenshot", "name": "05_confirm_modal.png"},
                {"action": "click", "target": "btn_confirm_step2"},
                {"action": "wait_ipc", "event": "progress"},
                {"action": "assert_state", "screen": "progress", "install_emitted": True},
                {"action": "screenshot", "name": "06_progress.png"},
            ]
            script_path.write_text("\n".join(json.dumps(a) for a in actions) + "\n", encoding="utf-8")

            cmd = [
                str(HOST_BIN), "--host", "--backend", "headless", "--lang", "zh",
                "--headless-script", str(script_path),
                "--screenshot-dir", str(shot_dir),
                "--ipc-cmd", f"{sys.executable} {mock_py} {ipc_log}",
            ]
            subprocess.run(cmd, check=True)

            # Verify PNG + PPM screenshots exist and are non-blank & distinct
            hashes = set()
            for png_name in ("01_welcome_zh.png", "02_welcome_en.png", "03_layout_en.png",
                             "04_network_en.png", "05_confirm_modal.png", "06_progress.png"):
                w, h, buf = _decode_png_rgb(shot_dir / png_name)
                self.assertEqual((w, h), (1280, 800))
                hashes.add(_assert_nonblank(buf, png_name))
            self.assertEqual(len(hashes), 6, "All 6 captured screens should render distinct pixels")

            pw, ph, pbuf = _decode_ppm_rgb(shot_dir / "01_welcome_zh.ppm")
            self.assertEqual((pw, ph), (1280, 800))
            _assert_nonblank(pbuf, "01_welcome_zh.ppm")

            # Verify IPC payloads
            cmds = [json.loads(ln) for ln in ipc_log.read_text().splitlines() if ln.strip()]
            set_modes = [c for c in cmds if c["cmd"] == "set_mode"]
            self.assertTrue(any(c["macos_gib"] == 40 for c in set_modes))
            self.assertTrue(any(c["preset"] == "macos_hyperos_linux" and c["linux_gib"] >= 60 for c in set_modes))

            wifi_conn = [c for c in cmds if c["cmd"] == "wifi_connect"]
            self.assertEqual(len(wifi_conn), 1)
            self.assertEqual(wifi_conn[0]["ssid"], "Lab-WiFi-5G")
            self.assertEqual(wifi_conn[0]["proxy"], "127.0.0.1:8080")

            installs = [c for c in cmds if c["cmd"] == "install"]
            self.assertEqual(len(installs), 1)
            self.assertTrue(installs[0]["confirm"])
            self.assertEqual(installs[0]["macos_gib"], 40)

    def test_04_low_battery_blocks_confirm_and_mode_b_locks_presets(self) -> None:
        with tempfile.TemporaryDirectory(prefix="m5-ui-guard-") as td:
            td_path = Path(td)
            mock_py = td_path / "mock_setup.py"
            ipc_log = td_path / "ipc.jsonl"
            script_path = td_path / "actions.jsonl"
            _write_mock_ipc_script(mock_py, battery_pct=18, ac_online=False)

            actions = [
                {"action": "wait_ipc", "event": "state"},
                {"action": "select_mode", "mode": "reinstall"},
                {"action": "click", "target": "btn_next"},
                {"action": "assert_state", "screen": "layout"},
                # Mode B must ignore preset change
                {"action": "select_preset", "preset": "macos_hyperos_linux"},
                {"action": "click", "target": "btn_next"},
                {"action": "click", "target": "btn_next"},
                {"action": "wait_ipc", "event": "plan"},
                # Low battery without AC blocks step1
                {"action": "click", "target": "btn_confirm_step1", "expect_fail": True},
                {"action": "assert_state", "install_emitted": False},
            ]
            script_path.write_text("\n".join(json.dumps(a) for a in actions) + "\n", encoding="utf-8")

            subprocess.run(
                [
                    str(HOST_BIN), "--host", "--backend", "headless",
                    "--headless-script", str(script_path),
                    "--ipc-cmd", f"{sys.executable} {mock_py} {ipc_log}",
                ],
                check=True,
            )
            cmds = [json.loads(ln) for ln in ipc_log.read_text().splitlines() if ln.strip()]
            self.assertFalse(any(c["cmd"] == "install" for c in cmds))
            self.assertFalse(any(c.get("preset") == "macos_hyperos_linux" for c in cmds))

    def test_05_error_retry_restore_android_and_key_navigation(self) -> None:
        with tempfile.TemporaryDirectory(prefix="m5-ui-err-") as td:
            td_path = Path(td)
            mock_py = td_path / "mock_setup.py"
            ipc_log = td_path / "ipc.jsonl"
            script_path = td_path / "actions.jsonl"
            _write_mock_ipc_script(mock_py, battery_pct=90, ac_online=True)

            actions = [
                {"action": "wait_ipc", "event": "state"},
                # Physical key navigation: vol_down moves focus from btn_lang -> btn_diag, power opens ACM dialog
                {"action": "key", "key": "vol_down"},
                {"action": "key", "key": "power"},
                {"action": "key", "key": "power"},  # closes diag modal via focused btn_diag_close
                {"action": "click", "target": "btn_next"},
                {"action": "click", "target": "btn_next"},
                {"action": "click", "target": "btn_next"},
                {"action": "wait_ipc", "event": "plan"},
                {"action": "click", "target": "btn_confirm_step1"},
                {"action": "click", "target": "btn_confirm_step2"},
                {"action": "wait_ipc", "event": "progress"},
                # Inject network error -> Retry -> second error -> Restore Android
                {"action": "ipc_event", "payload": {
                    "event": "error", "stage": "Download", "code": "E_NET",
                    "message": "HTTP 503 fetching OS.dmg.aea", "can_retry": True, "can_restore": True
                }},
                {"action": "click", "target": "btn_retry"},
                {"action": "wait_ipc", "event": "progress"},
                {"action": "ipc_event", "payload": {
                    "event": "error", "stage": "Download", "code": "E_NET",
                    "message": "HTTP 503 again", "can_retry": True, "can_restore": True
                }},
                {"action": "click", "target": "btn_restore_android"},
                {"action": "click", "target": "btn_confirm_step2"},
                {"action": "wait_ipc", "event": "done"},
                {"action": "assert_state", "restore_emitted": True},
            ]
            script_path.write_text("\n".join(json.dumps(a) for a in actions) + "\n", encoding="utf-8")

            subprocess.run(
                [
                    str(HOST_BIN), "--host", "--backend", "headless",
                    "--headless-script", str(script_path),
                    "--ipc-cmd", f"{sys.executable} {mock_py} {ipc_log}",
                ],
                check=True,
            )
            cmds = [json.loads(ln) for ln in ipc_log.read_text().splitlines() if ln.strip()]
            names = [c["cmd"] for c in cmds]
            self.assertIn("retry", names)
            restores = [c for c in cmds if c["cmd"] == "restore_android"]
            self.assertEqual(len(restores), 1)
            self.assertTrue(restores[0]["confirm"])


if __name__ == "__main__":
    unittest.main()
