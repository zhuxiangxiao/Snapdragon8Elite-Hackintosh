#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""USB CDC-ACM framing, resumable HTTP/HTTPS download with proxy & clock sync, and sanitized logging."""
from __future__ import annotations

import email.utils
import hashlib
import hmac
import json
import os
import re
import time
import urllib.error
import urllib.request
from datetime import timezone
from pathlib import Path
from typing import Callable

DEFAULT_ACM_DEVICE = "/dev/ttyGS0"
DEFAULT_TIME_SYNC_URL = "https://swscan.apple.com/"

_URL_CREDS_RE = re.compile(r"(https?://)([^/@:\s]+:[^/@\s]+)@")
_PASS_KV_RE = re.compile(r'("(?:password|psk|secret|token)"\s*:\s*")([^"]*)(")', re.I)
_MAC_RE = re.compile(r"\b[0-9a-f]{2}(?::[0-9a-f]{2}){5}\b", re.I)
_UUID_RE = re.compile(r"\b[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}\b", re.I)


class TransportError(RuntimeError):
    """Raised on ACM framing, proxy validation, clock sync, or download errors."""


def sanitize_text(text: str) -> str:
    """Redact credentials, Wi-Fi PSKs, MACs, and UUIDs before emitting logs."""
    out = _URL_CREDS_RE.sub(r"\1<redacted>@", text)
    out = _PASS_KV_RE.sub(r"\1<redacted>\3", out)
    out = _MAC_RE.sub("<MAC>", out)
    out = _UUID_RE.sub("<UUID>", out)
    return out


class SanitizedLogger:
    """Callback-backed sanitized log collector."""

    def __init__(self, sink: Callable[[str, str], None] | None = None):
        self._sink = sink
        self.records: list[tuple[str, str]] = []

    def log(self, level: str, msg: str) -> str:
        clean = sanitize_text(str(msg))
        self.records.append((level, clean))
        if self._sink is not None:
            self._sink(level, clean)
        return clean

    def info(self, msg: str) -> str:
        return self.log("info", msg)

    def warn(self, msg: str) -> str:
        return self.log("warn", msg)

    def error(self, msg: str) -> str:
        return self.log("error", msg)


def normalize_http_proxy(proxy: str | None) -> str | None:
    """Validate and normalize HTTP/HTTPS proxy URL (rejects SOCKS)."""
    if proxy is None:
        return None
    val = proxy.strip()
    if not val:
        return None
    low = val.lower()
    if low.startswith("socks"):
        raise TransportError(f"SOCKS proxies are unsupported: {val}")
    if low.startswith(("http://", "https://")):
        return val
    if "://" in val:
        raise TransportError(f"unsupported proxy scheme (expected http:// or https://): {val}")
    if ":" not in val:
        raise TransportError(f"invalid proxy (expected host:port or http://host:port): {val}")
    return f"http://{val}"


def _build_opener(proxy: str | None):
    norm_proxy = normalize_http_proxy(proxy)
    handlers = []
    if norm_proxy:
        handlers.append(urllib.request.ProxyHandler({"http": norm_proxy, "https": norm_proxy}))
    return urllib.request.build_opener(*handlers)


def sync_clock_from_http_date(
    url: str = DEFAULT_TIME_SYNC_URL,
    *,
    proxy: str | None = None,
    timeout: float = 10.0,
) -> dict:
    """Fetch HTTP Date header (falling back to HTTP if TLS clock is skewed) and parse UTC time."""
    opener = _build_opener(proxy)
    urls = [url]
    if url.startswith("https://"):
        urls.append("http://" + url[len("https://"):])

    last_err: Exception | None = None
    for cand in urls:
        req = urllib.request.Request(
            cand,
            method="HEAD",
            headers={"User-Agent": "piano-installer/1.0"},
        )
        try:
            with opener.open(req, timeout=timeout) as resp:
                date_hdr = resp.headers.get("Date")
                if not date_hdr:
                    raise TransportError(f"{cand}: missing HTTP Date header")
                dt = email.utils.parsedate_to_datetime(date_hdr)
                if dt.tzinfo is not None:
                    dt = dt.astimezone(timezone.utc)
                utc_iso = dt.strftime("%Y-%m-%dT%H:%M:%SZ")
                return {
                    "clock_synced": True,
                    "url": cand,
                    "date": utc_iso,
                    "epoch": int(dt.timestamp()),
                    "proxy": normalize_http_proxy(proxy) or "",
                }
        except Exception as exc:
            last_err = exc
            continue
    raise TransportError(f"HTTP Date clock sync failed for {url}: {last_err}")


def download_resumable(
    url: str,
    dest: Path,
    *,
    proxy: str | None = None,
    expected_sha256: str | None = None,
    progress_cb: Callable[[int, int, float, int], None] | None = None,
    chunk_size: int = 1 << 20,
    timeout: float = 30.0,
    retries: int = 3,
) -> dict:
    """Download url to dest with Range resume, optional HTTP proxy, and SHA-256 verification."""
    dest = Path(dest)
    dest.parent.mkdir(parents=True, exist_ok=True)
    part_path = dest.with_name(dest.name + ".part")
    opener = _build_opener(proxy)

    if dest.is_file() and expected_sha256:
        h = hashlib.sha256()
        with dest.open("rb") as fh:
            while b := fh.read(chunk_size):
                h.update(b)
        if hmac.compare_digest(h.hexdigest(), expected_sha256.lower()):
            size = dest.stat().st_size
            return {
                "path": str(dest),
                "bytes": size,
                "sha256": expected_sha256.lower(),
                "resumed_from": size,
                "cached": True,
            }

    last_err: Exception | None = None
    resumed_from = 0
    for attempt in range(max(1, retries)):
        existing = part_path.stat().st_size if part_path.is_file() else 0
        resumed_from = existing
        headers = {"User-Agent": "piano-installer/1.0"}
        if existing > 0:
            headers["Range"] = f"bytes={existing}-"

        req = urllib.request.Request(url, headers=headers)
        try:
            with opener.open(req, timeout=timeout) as resp:
                status = getattr(resp, "status", 200)
                clen_hdr = resp.headers.get("Content-Length")
                content_len = int(clen_hdr) if clen_hdr and clen_hdr.isdigit() else 0

                if status == 206 and existing > 0:
                    mode = "ab"
                    downloaded = existing
                    total = existing + content_len if content_len else 0
                else:
                    mode = "wb"
                    existing = 0
                    downloaded = 0
                    total = content_len

                t0 = time.monotonic()
                bytes_this_run = 0
                with part_path.open(mode) as out_fh:
                    while True:
                        buf = resp.read(chunk_size)
                        if not buf:
                            break
                        out_fh.write(buf)
                        downloaded += len(buf)
                        bytes_this_run += len(buf)
                        if progress_cb is not None:
                            dt = max(0.001, time.monotonic() - t0)
                            mbps = (bytes_this_run / (1024 * 1024)) / dt
                            eta_s = int((total - downloaded) / max(1.0, bytes_this_run / dt)) if total > downloaded else 0
                            progress_cb(downloaded, total, mbps, eta_s)
                    out_fh.flush()
            break
        except urllib.error.HTTPError as exc:
            # Handle 416 Range Not Satisfiable (partial already complete)
            if exc.code == 416 and part_path.is_file() and existing > 0:
                break
            last_err = exc
        except Exception as exc:
            last_err = exc
        if attempt + 1 >= max(1, retries):
            raise TransportError(f"download failed for {sanitize_text(url)}: {last_err}")

    h = hashlib.sha256()
    with part_path.open("rb") as fh:
        while b := fh.read(chunk_size):
            h.update(b)
    actual_sha = h.hexdigest()
    if expected_sha256 and not hmac.compare_digest(actual_sha, expected_sha256.lower()):
        part_path.unlink(missing_ok=True)
        raise TransportError(
            f"{dest.name}: SHA-256 mismatch ({actual_sha} != {expected_sha256.lower()})"
        )

    os.replace(part_path, dest)
    return {
        "path": str(dest),
        "bytes": dest.stat().st_size,
        "sha256": actual_sha,
        "resumed_from": resumed_from,
        "cached": False,
    }


class AcmChannel:
    """Line-delimited JSON RPC channel over /dev/ttyGS0 or stream objects."""

    def __init__(self, reader, writer):
        self._reader = reader
        self._writer = writer

    @classmethod
    def open_device(cls, device: str | Path = DEFAULT_ACM_DEVICE) -> "AcmChannel":
        path = Path(device)
        if not path.exists():
            raise TransportError(f"ACM device {path} not present")
        fh = path.open("r+", encoding="utf-8", errors="replace", buffering=1)
        return cls(fh, fh)

    def send(self, payload: dict) -> None:
        line = json.dumps(payload, separators=(",", ":")) + "\n"
        self._writer.write(line)
        self._writer.flush()

    def recv(self) -> dict | None:
        raw = self._reader.readline()
        if not raw:
            return None
        line = raw.strip()
        if not line:
            return None
        return json.loads(line)

    def request(self, payload: dict) -> dict:
        self.send(payload)
        resp = self.recv()
        if resp is None:
            raise TransportError("ACM peer closed stream before responding")
        return resp

    def close(self) -> None:
        if self._reader is self._writer:
            self._reader.close()
        else:
            self._reader.close()
            self._writer.close()
