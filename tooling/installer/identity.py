#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Per-device 3-code identity (gen-identity.py) and RSA-4096 AVB key management."""
from __future__ import annotations

import importlib.util
import os
import subprocess
import tempfile
from pathlib import Path

from .layout import assert_esp_write_allowed

REPO_ROOT = Path(__file__).resolve().parents[2]
GEN_IDENTITY_PATH = REPO_ROOT / "tools" / "gen-identity.py"
AVB_KEY_REL = Path("EFI/piano-installer/keys/avb.pem")
AVB_PUB_PEM_REL = Path("EFI/piano-installer/keys/avb.pub.pem")


def _load_gen_identity():
    spec = importlib.util.spec_from_file_location("piano_gen_identity", GEN_IDENTITY_PATH)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


_gen_id = _load_gen_identity()
KEYS = _gen_id.KEYS
new_identity = _gen_id.new_identity
apply_overrides = _gen_id.apply_overrides
normalize_serial = _gen_id.normalize_serial
normalize_mlb = _gen_id.normalize_mlb
normalize_rom = _gen_id.normalize_rom
normalize_uuid = _gen_id.normalize_uuid


def parse_machine_env(path: Path) -> dict[str, str]:
    out: dict[str, str] = {}
    if not path.is_file():
        return out
    for line in path.read_text(encoding="utf-8").splitlines():
        if "=" in line and not line.lstrip().startswith("#"):
            k, v = line.split("=", 1)
            out[k.strip()] = v.strip()
    return out


def ensure_device_identity(
    env_path: Path,
    *,
    serial: str | None = None,
    mlb: str | None = None,
    rom: str | None = None,
    platform_uuid: str | None = None,
    force: bool = False,
) -> dict[str, str]:
    """Generate or load per-device 3-codes in env_path (never committed to git)."""
    if env_path.is_file() and not force:
        existing = parse_machine_env(env_path)
        if all(existing.get(k) for k in KEYS):
            if any(v is not None for v in (serial, mlb, rom, platform_uuid)):
                merged = apply_overrides(
                    existing, serial=serial, mlb=mlb, rom=rom, platform_uuid=platform_uuid
                )
            else:
                return existing
        else:
            merged = apply_overrides(
                new_identity(), serial=serial, mlb=mlb, rom=rom, platform_uuid=platform_uuid
            )
    else:
        merged = apply_overrides(
            new_identity(), serial=serial, mlb=mlb, rom=rom, platform_uuid=platform_uuid
        )

    env_path.parent.mkdir(parents=True, exist_ok=True)
    content = "".join(f"{k}={merged[k]}\n" for k in KEYS)
    fd, tmp = tempfile.mkstemp(dir=str(env_path.parent), prefix=".machine.")
    try:
        with os.fdopen(fd, "w", encoding="utf-8") as fh:
            fh.write(content)
            fh.flush()
            os.fchmod(fh.fileno(), 0o600)
        os.replace(tmp, env_path)
    finally:
        Path(tmp).unlink(missing_ok=True)
    return merged


def _generate_rsa4096_pem_bytes() -> bytes:
    try:
        from cryptography.hazmat.primitives import serialization
        from cryptography.hazmat.primitives.asymmetric import rsa

        priv = rsa.generate_private_key(public_exponent=65537, key_size=4096)
        return priv.private_bytes(
            encoding=serialization.Encoding.PEM,
            format=serialization.PrivateFormat.PKCS8,
            encryption_algorithm=serialization.NoEncryption(),
        )
    except ImportError:
        res = subprocess.run(
            ["openssl", "genpkey", "-algorithm", "RSA", "-pkeyopt", "rsa_keygen_bits:4096"],
            capture_output=True,
            check=True,
        )
        return res.stdout


def extract_rsa4096_numbers(pem_path: Path) -> tuple[int, int]:
    """Return (modulus_n, public_exponent_e) and verify key is RSA-4096."""
    pem_bytes = pem_path.read_bytes()
    try:
        from cryptography.hazmat.primitives import serialization
        from cryptography.hazmat.primitives.asymmetric import rsa

        key = serialization.load_pem_private_key(pem_bytes, password=None)
        if not isinstance(key, rsa.RSAPrivateKey) or key.key_size != 4096:
            raise ValueError(f"{pem_path}: expected RSA-4096 private key")
        pub = key.public_key().public_numbers()
        return pub.n, pub.e
    except ImportError:
        res = subprocess.run(
            ["openssl", "rsa", "-in", str(pem_path), "-noout", "-text"],
            capture_output=True,
            text=True,
            check=True,
        )
        txt = res.stdout
        if "Private-Key: (4096 bit" not in txt and "RSA Private-Key: (4096 bit" not in txt:
            raise ValueError(f"{pem_path}: expected 4096-bit RSA private key")
        mod_res = subprocess.run(
            ["openssl", "rsa", "-in", str(pem_path), "-noout", "-modulus"],
            capture_output=True,
            text=True,
            check=True,
        )
        mod_line = mod_res.stdout.strip()
        if not mod_line.startswith("Modulus="):
            raise ValueError(f"{pem_path}: failed to read RSA modulus")
        n = int(mod_line.split("=", 1)[1], 16)
        return n, 65537


def extract_public_key_pem(pem_path: Path) -> bytes:
    """Return SPKI PEM bytes for the RSA-4096 key."""
    pem_bytes = pem_path.read_bytes()
    try:
        from cryptography.hazmat.primitives import serialization

        key = serialization.load_pem_private_key(pem_bytes, password=None)
        return key.public_key().public_bytes(
            encoding=serialization.Encoding.PEM,
            format=serialization.PublicFormat.SubjectPublicKeyInfo,
        )
    except ImportError:
        res = subprocess.run(
            ["openssl", "rsa", "-in", str(pem_path), "-pubout"],
            capture_output=True,
            check=True,
        )
        return res.stdout


def ensure_avb_key(esp_root: Path, *, force: bool = False) -> Path:
    """Ensure per-device RSA-4096 AVB key exists at EFI/piano-installer/keys/avb.pem."""
    key_path = assert_esp_write_allowed(esp_root, AVB_KEY_REL)
    pub_path = assert_esp_write_allowed(esp_root, AVB_PUB_PEM_REL)

    if key_path.is_file() and not force:
        extract_rsa4096_numbers(key_path)
        if not pub_path.is_file():
            pub_path.parent.mkdir(parents=True, exist_ok=True)
            pub_path.write_bytes(extract_public_key_pem(key_path))
        return key_path

    key_bytes = _generate_rsa4096_pem_bytes()
    key_path.parent.mkdir(parents=True, exist_ok=True)
    fd, tmp = tempfile.mkstemp(dir=str(key_path.parent), prefix=".avb.pem.")
    try:
        with os.fdopen(fd, "wb") as fh:
            fh.write(key_bytes)
            fh.flush()
            os.fchmod(fh.fileno(), 0o600)
        os.replace(tmp, key_path)
    finally:
        Path(tmp).unlink(missing_ok=True)

    extract_rsa4096_numbers(key_path)
    pub_bytes = extract_public_key_pem(key_path)
    fd2, tmp2 = tempfile.mkstemp(dir=str(pub_path.parent), prefix=".avb.pub.")
    try:
        with os.fdopen(fd2, "wb") as fh:
            fh.write(pub_bytes)
            fh.flush()
            os.fchmod(fh.fileno(), 0o644)
        os.replace(tmp2, pub_path)
    finally:
        Path(tmp2).unlink(missing_ok=True)

    return key_path
