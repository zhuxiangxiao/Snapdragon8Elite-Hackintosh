#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Atomic stock backup, combined boot_a self-signing, O_DIRECT slot A 0x7F marking, and restore-android."""
from __future__ import annotations

import errno
import hashlib
import hmac
import json
import mmap
import os
import shutil
import stat
import struct
import subprocess
import sys
import tempfile
import zlib
from pathlib import Path

from . import avbtool
from .layout import (
    DEFAULT_LBA_BYTES,
    LayoutError,
    ProtectedPartitionError,
    assert_esp_write_allowed,
    parse_gpt_bytes,
    reread_partition_table,
    set_blockdev_rw,
    write_gpt_pair,
)

REPO_ROOT = Path(__file__).resolve().parents[2]
PACK_SELECTOR_PATH = REPO_ROOT / "tooling" / "switch" / "pack-selector.py"

BOOT_PARTITION_BYTES = 100663296  # 96 MiB
UNSIGNED_LIMIT = 95 * 1024 * 1024  # 99,614,720 B (BOOT_PARTITION - 1 MiB)
SLOT_A_ATTR_BYTE = 0x7F  # active + successful (bit 54) + retries=7
SDAM_BOOTFLAG_OFFSET = 0x49  # 73 (firmware/selector/bootflag.h)
BACKUP_REL_DIR = Path("EFI/piano-installer/backup")
BACKUP_PARTITIONS = ("boot_a", "init_boot_a", "vendor_boot_a")
LUN_NAMES = tuple(f"lun{i}" for i in range(6))


class BootSlotError(RuntimeError):
    """Raised on backup, AVB signing, slot marking, or Android restore failures."""


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as fh:
        while chunk := fh.read(1 << 20):
            h.update(chunk)
    return h.hexdigest()


def _is_block_device(path: Path) -> bool:
    if str(path).startswith("/dev/"):
        return True
    try:
        return stat.S_ISBLK(path.stat().st_mode)
    except OSError:
        return False


def _atomic_write_bytes(dest: Path, data: bytes, mode: int = 0o644) -> str:
    dest.parent.mkdir(parents=True, exist_ok=True)
    fd, tmp = tempfile.mkstemp(dir=str(dest.parent), prefix=f".{dest.name}.")
    try:
        with os.fdopen(fd, "wb") as fh:
            fh.write(data)
            fh.flush()
            os.fchmod(fh.fileno(), mode)
        os.replace(tmp, dest)
    finally:
        Path(tmp).unlink(missing_ok=True)
    digest = sha256_bytes(data)
    if sha256_file(dest) != digest:
        raise BootSlotError(f"{dest}: SHA-256 read-back mismatch")
    return digest


def _zstd_compress(raw: bytes) -> bytes:
    zstd_bin = shutil.which("zstd")
    if not zstd_bin:
        raise BootSlotError("zstd binary is required for compressed Mode B backups")
    res = subprocess.run([zstd_bin, "-q", "-3", "-c"], input=raw, capture_output=True)
    if res.returncode != 0:
        raise BootSlotError(f"zstd compression failed: {res.stderr.decode(errors='replace')}")
    return res.stdout


def _zstd_decompress(compressed: bytes) -> bytes:
    zstd_bin = shutil.which("zstd")
    if not zstd_bin:
        raise BootSlotError("zstd binary is required to decompress Mode B backups")
    res = subprocess.run([zstd_bin, "-q", "-d", "-c"], input=compressed, capture_output=True)
    if res.returncode != 0:
        raise BootSlotError(f"zstd decompression failed: {res.stderr.decode(errors='replace')}")
    return res.stdout


def _verify_existing_backup(backup_dir: Path) -> dict:
    manifest_path = backup_dir / "manifest.json"
    sums_path = backup_dir / "SHA256SUMS"
    if not manifest_path.is_file() or not sums_path.is_file():
        raise BootSlotError(f"{backup_dir}: incomplete backup (missing manifest.json or SHA256SUMS)")
    manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
    entries = manifest.get("files") or {}
    if not entries:
        raise BootSlotError(f"{backup_dir}/manifest.json: empty files map")

    # Verify SHA256SUMS matches manifest
    sums_map: dict[str, str] = {}
    for line in sums_path.read_text(encoding="utf-8").splitlines():
        line = line.strip()
        if not line:
            continue
        parts = line.split(None, 1)
        if len(parts) != 2:
            raise BootSlotError(f"{sums_path}: malformed line {line!r}")
        sums_map[parts[1].lstrip("*")] = parts[0]

    for rel_name, info in entries.items():
        fpath = backup_dir / rel_name
        if not fpath.is_file():
            raise BootSlotError(f"backup missing file {fpath}")
        actual = sha256_file(fpath)
        if not hmac.compare_digest(actual, info["stored_sha256"]):
            raise BootSlotError(f"backup file {fpath} SHA-256 mismatch")
        if sums_map.get(rel_name) != actual:
            raise BootSlotError(f"backup SHA256SUMS mismatch for {rel_name}")
    return manifest


def backup_stock(
    esp_root: Path,
    *,
    lun_gpts: dict[str, dict[str, bytes | Path]],
    partitions: dict[str, bytes | Path],
    compress_zstd: bool = False,
) -> dict:
    """Atomically back up all 6 LUN GPTs + boot_a/init_boot_a/vendor_boot_a + SHA-256 manifest.

    NEVER overwrites an existing initial stock backup.
    """
    backup_dir = assert_esp_write_allowed(esp_root, BACKUP_REL_DIR)
    manifest_path = backup_dir / "manifest.json"
    if manifest_path.exists():
        existing = _verify_existing_backup(backup_dir)
        return {
            "status": "preserved_existing",
            "backup_dir": str(backup_dir),
            "manifest": existing,
        }

    for lun in LUN_NAMES:
        if lun not in lun_gpts or "primary" not in lun_gpts[lun] or "backup" not in lun_gpts[lun]:
            raise BootSlotError(f"missing GPT primary/backup source for {lun}")
    for pname in BACKUP_PARTITIONS:
        if pname not in partitions:
            raise BootSlotError(f"missing stock partition source for {pname}")

    backup_dir.mkdir(parents=True, exist_ok=True)
    ext = ".zst" if compress_zstd else ""
    files_meta: dict[str, dict] = {}
    sum_lines: list[str] = []

    def _read_blob(src: bytes | Path) -> bytes:
        return src if isinstance(src, (bytes, bytearray)) else Path(src).read_bytes()

    items: list[tuple[str, str, bytes]] = []
    for lun in LUN_NAMES:
        for side in ("primary", "backup"):
            items.append((f"{lun}_gpt_{side}", f"{lun}-gpt-{side}.bin{ext}", _read_blob(lun_gpts[lun][side])))
    for pname in BACKUP_PARTITIONS:
        items.append((pname, f"{pname}.img{ext}", _read_blob(partitions[pname])))

    for key, fname, raw_bytes in items:
        raw_sha = sha256_bytes(raw_bytes)
        stored_bytes = _zstd_compress(raw_bytes) if compress_zstd else raw_bytes
        dest = assert_esp_write_allowed(esp_root, BACKUP_REL_DIR / fname)
        stored_sha = _atomic_write_bytes(dest, stored_bytes, mode=0o600)
        files_meta[fname] = {
            "role": key,
            "compression": "zstd" if compress_zstd else "none",
            "raw_bytes": len(raw_bytes),
            "raw_sha256": raw_sha,
            "stored_bytes": len(stored_bytes),
            "stored_sha256": stored_sha,
        }
        sum_lines.append(f"{stored_sha}  {fname}")

    sums_dest = assert_esp_write_allowed(esp_root, BACKUP_REL_DIR / "SHA256SUMS")
    _atomic_write_bytes(sums_dest, ("\n".join(sum_lines) + "\n").encode("utf-8"), mode=0o644)

    manifest = {
        "schema": 1,
        "compression": "zstd" if compress_zstd else "none",
        "luns": list(LUN_NAMES),
        "partitions": list(BACKUP_PARTITIONS),
        "files": files_meta,
    }
    _atomic_write_bytes(manifest_path, (json.dumps(manifest, indent=2, sort_keys=True) + "\n").encode("utf-8"), mode=0o644)
    _verify_existing_backup(backup_dir)

    return {
        "status": "created",
        "backup_dir": str(backup_dir),
        "manifest": manifest,
    }


def build_and_sign_boot_a(
    *,
    stock_boot_a: Path,
    selector_bin: Path,
    uefi_boot: Path,
    key_path: Path,
    out_signed: Path,
    unsigned_out: Path | None = None,
) -> dict:
    """Pack combined boot_a via pack-selector.py, enforce 95 MiB OTA gate, sign & verify via avbtool."""
    if not stock_boot_a.is_file():
        raise BootSlotError(f"missing stock boot_a: {stock_boot_a}")
    if not selector_bin.is_file():
        raise BootSlotError(f"missing selector.bin: {selector_bin}")
    if not uefi_boot.is_file():
        raise BootSlotError(f"missing UEFI_BOOT: {uefi_boot}")
    if not key_path.is_file():
        raise BootSlotError(f"missing RSA-4096 AVB key: {key_path}")

    with tempfile.TemporaryDirectory(prefix="piano-bootal-") as td:
        td_path = Path(td)
        unsigned_path = unsigned_out if unsigned_out is not None else (td_path / "boot_a-unsigned.img")
        sidecar_path = Path(str(unsigned_path) + ".avb.json")
        if unsigned_path.exists():
            unsigned_path.unlink()
        if sidecar_path.exists():
            sidecar_path.unlink()

        res = subprocess.run(
            [
                sys.executable,
                "-I",
                str(PACK_SELECTOR_PATH),
                str(stock_boot_a),
                str(selector_bin),
                str(uefi_boot),
                "-o",
                str(unsigned_path),
            ],
            capture_output=True,
            text=True,
        )
        if res.returncode != 0:
            raise BootSlotError(f"pack-selector.py failed: {(res.stderr or res.stdout).strip()}")

        unsigned_size = unsigned_path.stat().st_size
        if unsigned_size > UNSIGNED_LIMIT:
            raise BootSlotError(
                f"OTA gate REFUSED: unsigned combined boot_a is {unsigned_size} B "
                f"(> {UNSIGNED_LIMIT} B / 95 MiB limit)"
            )

        meta = json.loads(sidecar_path.read_text(encoding="utf-8"))
        avb_meta = meta["avb"]
        part_name = avb_meta["partition_name"]
        part_size = int(avb_meta["partition_size"])
        rollback_index = int(avb_meta["rollback_index"])
        props = avb_meta["props"]
        if part_name != "boot" or part_size != BOOT_PARTITION_BYTES:
            raise BootSlotError(f"unexpected AVB partition metadata: {part_name} ({part_size})")

        work_signed = td_path / "boot_a-signed.img"
        shutil.copyfile(unsigned_path, work_signed)

        avb_res = avbtool.add_hash_footer(
            image_path=work_signed,
            partition_name="boot",
            partition_size=BOOT_PARTITION_BYTES,
            key_path=key_path,
            rollback_index=rollback_index,
            props=props,
            algorithm="SHA256_RSA4096",
        )
        verified = avbtool.verify_image(
            work_signed,
            key_path=key_path,
            expected_partition_size=BOOT_PARTITION_BYTES,
        )

        # Cross-check with pack-selector.py --check-signed
        chk = subprocess.run(
            [
                sys.executable,
                "-I",
                str(PACK_SELECTOR_PATH),
                "--check-signed",
                str(work_signed),
                str(stock_boot_a),
                "--unsigned",
                str(unsigned_path),
            ],
            capture_output=True,
            text=True,
        )
        if chk.returncode != 0:
            raise BootSlotError(f"pack-selector --check-signed failed: {(chk.stdout + chk.stderr).strip()}")

        out_signed.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(work_signed, out_signed)
        if sha256_file(out_signed) != verified["sha256"]:
            raise BootSlotError("signed boot_a SHA-256 mismatch after copy")

        return {
            "unsigned_bytes": unsigned_size,
            "unsigned_limit": UNSIGNED_LIMIT,
            "signed_bytes": out_signed.stat().st_size,
            "sha256": verified["sha256"],
            "rollback_index": rollback_index,
            "props": props,
            "avb": avb_res,
        }


def write_partition_verified(
    image_path: Path,
    target_path: Path,
    *,
    offset_bytes: int = 0,
    confirm_tablet: bool = False,
) -> str:
    """Write image_path to target_path, fsync, and verify full SHA-256 read-back."""
    if _is_block_device(target_path):
        set_blockdev_rw(target_path, True, confirm_tablet=confirm_tablet)
    data = image_path.read_bytes()
    want_sha = sha256_bytes(data)

    flags = os.O_RDWR | (0 if target_path.exists() else os.O_CREAT)
    fd = os.open(str(target_path), flags, 0o644)
    try:
        os.lseek(fd, offset_bytes, os.SEEK_SET)
        view = memoryview(data)
        written = 0
        while written < len(data):
            n = os.write(fd, view[written:written + (1 << 20)])
            if n <= 0:
                raise BootSlotError(f"short write to {target_path}")
            written += n
        os.fsync(fd)

        os.lseek(fd, offset_bytes, os.SEEK_SET)
        h = hashlib.sha256()
        remaining = len(data)
        while remaining > 0:
            chunk = os.read(fd, min(remaining, 1 << 20))
            if not chunk:
                raise BootSlotError(f"unexpected EOF during read-back of {target_path}")
            h.update(chunk)
            remaining -= len(chunk)
        got_sha = h.hexdigest()
    finally:
        os.close(fd)

    if not hmac.compare_digest(got_sha, want_sha):
        raise BootSlotError(f"{target_path}: read-back SHA-256 mismatch ({got_sha} != {want_sha})")
    return got_sha


def _open_direct_or_fallback(path: Path) -> tuple[int, bool]:
    """Open path with O_RDWR | O_DIRECT when supported; fall back cleanly on tmpfs/macOS."""
    o_direct = getattr(os, "O_DIRECT", 0)
    if o_direct:
        try:
            fd = os.open(str(path), os.O_RDWR | o_direct)
            return fd, True
        except OSError as exc:
            if exc.errno not in (errno.EINVAL, errno.EOPNOTSUPP, errno.ENOTSUP):
                raise
    fd = os.open(str(path), os.O_RDWR)
    return fd, False


def _aligned_pread(fd: int, offset: int, size: int) -> bytes:
    buf = mmap.mmap(-1, size)
    try:
        with memoryview(buf) as mv:
            os.lseek(fd, offset, os.SEEK_SET)
            got = 0
            while got < size:
                chunk = os.read(fd, size - got)
                if not chunk:
                    raise BootSlotError(f"short aligned read at offset {offset} ({got} < {size})")
                mv[got:got + len(chunk)] = chunk
                got += len(chunk)
        return bytes(buf)
    finally:
        buf.close()


def _aligned_pwrite(fd: int, offset: int, data: bytes) -> None:
    buf = mmap.mmap(-1, len(data))
    try:
        buf[:] = data
        with memoryview(buf) as mv:
            os.lseek(fd, offset, os.SEEK_SET)
            written = 0
            while written < len(data):
                n = os.write(fd, mv[written:])
                if n <= 0:
                    raise BootSlotError(f"short aligned write at offset {offset}")
                written += n
        os.fsync(fd)
    finally:
        buf.close()


def _update_gpt_boot_a_blob(
    hdr_bytes: bytes,
    entries_bytes: bytes,
    *,
    attr_byte: int = SLOT_A_ATTR_BYTE,
    lba_bytes: int = DEFAULT_LBA_BYTES,
) -> tuple[bytes, bytes, int]:
    if len(hdr_bytes) != lba_bytes or hdr_bytes[:8] != b"EFI PART":
        raise BootSlotError("invalid GPT header for slot marking")
    hdr = bytearray(hdr_bytes)
    hdr_size = struct.unpack_from("<I", hdr, 12)[0]
    stored_hdr_crc = struct.unpack_from("<I", hdr, 16)[0]
    check_hdr = bytearray(hdr[:hdr_size])
    struct.pack_into("<I", check_hdr, 16, 0)
    if (zlib.crc32(check_hdr) & 0xFFFFFFFF) != stored_hdr_crc:
        raise BootSlotError("GPT header CRC32 mismatch prior to slot update")

    num_entries, entry_size, stored_ent_crc = struct.unpack_from("<III", hdr, 80)
    table_len = num_entries * entry_size
    if len(entries_bytes) < table_len:
        raise BootSlotError("GPT entry array truncated")
    entries = bytearray(entries_bytes)
    if (zlib.crc32(entries[:table_len]) & 0xFFFFFFFF) != stored_ent_crc:
        raise BootSlotError("GPT entry array CRC32 mismatch prior to slot update")

    boot_a_idx = None
    for idx in range(num_entries):
        off = idx * entry_size
        if entries[off:off + 16] == bytes(16):
            continue
        name = entries[off + 56:off + 128].decode("utf-16-le", errors="replace").split("\x00", 1)[0]
        if name == "boot_a":
            boot_a_idx = idx
            break
    if boot_a_idx is None:
        raise BootSlotError("partition 'boot_a' not found in GPT")

    # Byte offset 54 within the GPT partition entry is byte 6 of the 8-byte LE attributes (bits 48..55)
    entries[boot_a_idx * entry_size + 54] = attr_byte & 0xFF

    new_ent_crc = zlib.crc32(entries[:table_len]) & 0xFFFFFFFF
    struct.pack_into("<I", hdr, 88, new_ent_crc)
    struct.pack_into("<I", hdr, 16, 0)
    new_hdr_crc = zlib.crc32(hdr[:hdr_size]) & 0xFFFFFFFF
    struct.pack_into("<I", hdr, 16, new_hdr_crc)

    return bytes(hdr), bytes(entries), boot_a_idx


def mark_slot_a_active_successful(
    lun_disk_path: Path,
    *,
    lba_bytes: int = DEFAULT_LBA_BYTES,
    attr_byte: int = SLOT_A_ATTR_BYTE,
    confirm_tablet: bool = False,
) -> dict:
    """Update boot_a GPT attribute byte to 0x7F in both primary and backup GPTs via O_DIRECT."""
    is_blk = _is_block_device(lun_disk_path)
    if is_blk and not confirm_tablet:
        raise ProtectedPartitionError(
            f"REFUSED: modifying GPT on real device {lun_disk_path} requires explicit --confirm-tablet"
        )
    if is_blk:
        set_blockdev_rw(lun_disk_path, True, confirm_tablet=confirm_tablet)

    fd, used_direct = _open_direct_or_fallback(lun_disk_path)
    try:
        p_hdr_raw = _aligned_pread(fd, lba_bytes, lba_bytes)
        if p_hdr_raw[:8] != b"EFI PART":
            raise BootSlotError(f"{lun_disk_path}: primary GPT missing EFI PART")
        current_lba, backup_lba = struct.unpack_from("<QQ", p_hdr_raw, 24)
        p_entries_lba, num_entries, entry_size, _ = struct.unpack_from("<QIII", p_hdr_raw, 72)
        if current_lba != 1:
            raise BootSlotError(f"unexpected primary header LBA {current_lba}")
        table_bytes = ((num_entries * entry_size + lba_bytes - 1) // lba_bytes) * lba_bytes

        p_ent_raw = _aligned_pread(fd, p_entries_lba * lba_bytes, table_bytes)
        b_hdr_raw = _aligned_pread(fd, backup_lba * lba_bytes, lba_bytes)
        if b_hdr_raw[:8] != b"EFI PART":
            raise BootSlotError(f"{lun_disk_path}: backup GPT missing EFI PART at LBA {backup_lba}")
        b_entries_lba = struct.unpack_from("<Q", b_hdr_raw, 72)[0]
        b_ent_raw = _aligned_pread(fd, b_entries_lba * lba_bytes, table_bytes)

        new_p_hdr, new_p_ent, boot_a_idx = _update_gpt_boot_a_blob(
            p_hdr_raw, p_ent_raw, attr_byte=attr_byte, lba_bytes=lba_bytes
        )
        new_b_hdr, new_b_ent, b_idx = _update_gpt_boot_a_blob(
            b_hdr_raw, b_ent_raw, attr_byte=attr_byte, lba_bytes=lba_bytes
        )
        if b_idx != boot_a_idx:
            raise BootSlotError("primary and backup boot_a indices disagree")

        # Write backup GPT first (entries then header), then primary GPT (entries then header)
        _aligned_pwrite(fd, b_entries_lba * lba_bytes, new_b_ent)
        _aligned_pwrite(fd, backup_lba * lba_bytes, new_b_hdr)
        _aligned_pwrite(fd, p_entries_lba * lba_bytes, new_p_ent)
        _aligned_pwrite(fd, lba_bytes, new_p_hdr)

        # Read-back verification of both GPT copies
        rb_p_hdr = _aligned_pread(fd, lba_bytes, lba_bytes)
        rb_p_ent = _aligned_pread(fd, p_entries_lba * lba_bytes, table_bytes)
        rb_b_hdr = _aligned_pread(fd, backup_lba * lba_bytes, lba_bytes)
        rb_b_ent = _aligned_pread(fd, b_entries_lba * lba_bytes, table_bytes)
        if (rb_p_hdr, rb_p_ent, rb_b_hdr, rb_b_ent) != (new_p_hdr, new_p_ent, new_b_hdr, new_b_ent):
            raise BootSlotError("slot A GPT read-back verification failed")
        if rb_p_ent[boot_a_idx * entry_size + 54] != (attr_byte & 0xFF):
            raise BootSlotError("boot_a attribute byte did not persist in primary GPT")
        if rb_b_ent[boot_a_idx * entry_size + 54] != (attr_byte & 0xFF):
            raise BootSlotError("boot_a attribute byte did not persist in backup GPT")

        res = {
            "boot_a_index": boot_a_idx + 1,
            "attr_byte": f"0x{attr_byte & 0xFF:02x}",
            "used_o_direct": used_direct,
            "backup_lba": backup_lba,
        }
    finally:
        os.close(fd)
    if is_blk:
        reread_partition_table(lun_disk_path, confirm_tablet=confirm_tablet)
    return res


def _piano_bootflag_ours(val: int) -> bool:
    if val == 0:
        return True
    if (val & 0xF8) != 0xA0:
        return False
    return (val & 0x03) != 0x03


def clear_sdam_bootflag(nvmem_path: Path | None = None, *, confirm_tablet: bool = False) -> dict:
    """Clear sdam@7100 offset 0x49 (73) to 0x00, refusing any non-UniXNU foreign byte."""
    if nvmem_path is None:
        env_p = os.environ.get("PIANO_BOOTFLAG_NVMEM")
        if env_p:
            nvmem_path = Path(env_p)
        else:
            for dev in sorted(Path("/sys/bus/nvmem/devices").glob("*")):
                of_node = dev / "of_node"
                try:
                    if of_node.exists() and of_node.resolve().name == "sdam@7100":
                        nvmem_path = dev / "nvmem"
                        break
                except OSError:
                    continue
    if nvmem_path is None or not nvmem_path.exists():
        raise BootSlotError("sdam@7100 nvmem device not found")
    if str(nvmem_path).startswith("/sys/") and not confirm_tablet:
        raise ProtectedPartitionError(
            f"REFUSED: clearing live {nvmem_path} requires explicit --confirm-tablet"
        )

    fd = os.open(str(nvmem_path), os.O_RDWR)
    try:
        os.lseek(fd, SDAM_BOOTFLAG_OFFSET, os.SEEK_SET)
        cur_b = os.read(fd, 1)
        if len(cur_b) != 1:
            raise BootSlotError(f"failed to read sdam@7100 offset {SDAM_BOOTFLAG_OFFSET:#x}")
        cur_val = cur_b[0]
        if not _piano_bootflag_ours(cur_val):
            raise BootSlotError(
                f"REFUSED: sdam@7100 byte 0x{cur_val:02x} is not owned by piano selector; untouched"
            )
        if cur_val != 0:
            os.lseek(fd, SDAM_BOOTFLAG_OFFSET, os.SEEK_SET)
            if os.write(fd, b"\x00") != 1:
                raise BootSlotError("failed to write 0x00 to sdam@7100")
            os.fsync(fd)
            os.lseek(fd, SDAM_BOOTFLAG_OFFSET, os.SEEK_SET)
            rb = os.read(fd, 1)
            if rb != b"\x00":
                raise BootSlotError(f"sdam@7100 read-back mismatch ({rb!r} != b'\\x00')")
        return {"nvmem": str(nvmem_path), "previous": f"0x{cur_val:02x}", "current": "0x00"}
    finally:
        os.close(fd)


def restore_android(
    esp_root: Path,
    *,
    partition_targets: dict[str, Path],
    lun_targets: dict[str, dict],
    sdam_nvmem: Path | None = None,
    lba_bytes: int = DEFAULT_LBA_BYTES,
    confirm_tablet: bool = False,
) -> dict:
    """Restore backed-up boot_a/init_boot_a/vendor_boot_a, all 6 LUN GPTs, and clear sdam@7100."""
    backup_dir = esp_root.resolve() / BACKUP_REL_DIR
    manifest = _verify_existing_backup(backup_dir)
    files_meta = manifest["files"]
    by_role = {info["role"]: (fname, info) for fname, info in files_meta.items()}

    def _load_role(role: str) -> bytes:
        fname, info = by_role[role]
        raw = (backup_dir / fname).read_bytes()
        if info["compression"] == "zstd":
            raw = _zstd_decompress(raw)
        if sha256_bytes(raw) != info["raw_sha256"]:
            raise BootSlotError(f"decompressed SHA-256 mismatch for {role}")
        return raw

    restored_parts: dict[str, str] = {}
    for pname in BACKUP_PARTITIONS:
        if pname not in partition_targets:
            raise BootSlotError(f"missing restore target for {pname}")
        tgt = Path(partition_targets[pname])
        blob = _load_role(pname)
        with tempfile.NamedTemporaryFile(delete=False) as tf:
            tf.write(blob)
            tmp_p = Path(tf.name)
        try:
            restored_parts[pname] = write_partition_verified(tmp_p, tgt, confirm_tablet=confirm_tablet)
        finally:
            tmp_p.unlink(missing_ok=True)

    restored_luns: list[str] = []
    for lun in LUN_NAMES:
        if lun not in lun_targets:
            raise BootSlotError(f"missing LUN restore target for {lun}")
        info = lun_targets[lun]
        disk_path = Path(info["device"])
        backup_off = int(info["backup_offset_bytes"])
        if _is_block_device(disk_path) and not confirm_tablet:
            raise ProtectedPartitionError(
                f"REFUSED: restoring GPT on {disk_path} requires explicit --confirm-tablet"
            )
        p_blob = _load_role(f"{lun}_gpt_primary")
        b_blob = _load_role(f"{lun}_gpt_backup")
        write_gpt_pair(
            disk_path,
            p_blob,
            b_blob,
            backup_offset_bytes=backup_off,
            lba_bytes=lba_bytes,
            confirm_tablet=confirm_tablet,
        )
        restored_luns.append(lun)

    sdam_res = clear_sdam_bootflag(sdam_nvmem, confirm_tablet=confirm_tablet)
    return {
        "restored_partitions": restored_parts,
        "restored_luns": restored_luns,
        "sdam": sdam_res,
    }
