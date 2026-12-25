#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""AVB v2.0 (avbtool 1.3.0-compatible) SHA256_RSA4096 signer and verifier."""
from __future__ import annotations

import argparse
import hashlib
import hmac
import secrets
import struct
import subprocess
import sys
from pathlib import Path

AVBTOOL_VERSION = "avbtool 1.3.0"
AVB_MAGIC = b"AVB0"
AVB_FOOTER_MAGIC = b"AVBf"
AVB_HEADER_SIZE = 256
AVB_FOOTER_SIZE = 64
AVB_PAGE_SIZE = 4096
AVB_VERSION_MAJOR = 1
AVB_VERSION_MINOR = 0
ALGORITHM_SHA256_RSA4096 = 2
DEFAULT_PARTITION_SIZE = 100663296  # 96 MiB

# ASN.1 DigestInfo prefix for SHA-256 (RFC 8017 §9.2)
SHA256_DIGEST_INFO_PREFIX = bytes.fromhex("3031300d060960864801650304020105000420")


class AvbError(RuntimeError):
    """Raised on AVB signing, bounds, or verification failure."""


def _align_up(n: int, a: int) -> int:
    return ((n + a - 1) // a) * a


def encode_avb_rsa_pubkey(n: int, e: int = 65537) -> bytes:
    """Encode RSA-4096 public key in AOSP AvbRSAPublicKeyHeader binary format."""
    if n.bit_length() <= 3072 or n.bit_length() > 4096:
        raise AvbError(f"expected 4096-bit RSA modulus, got {n.bit_length()} bits")
    if e != 65537:
        raise AvbError(f"expected e=65537, got {e}")
    key_bits = 4096
    nbytes = key_bits // 8  # 512
    # n0inv = -N^(-1) mod 2^32
    r32 = 1 << 32
    n0inv = (-pow(n, -1, r32)) & 0xFFFFFFFF
    r = 1 << key_bits
    rr = (r * r) % n
    return (
        struct.pack(">II", key_bits, n0inv)
        + n.to_bytes(nbytes, "big")
        + rr.to_bytes(nbytes, "big")
    )


def decode_avb_rsa_pubkey(blob: bytes) -> tuple[int, int]:
    """Decode AOSP AvbRSAPublicKeyHeader -> (key_bits, modulus_n)."""
    if len(blob) < 8:
        raise AvbError("truncated AVB public key blob")
    key_bits, n0inv = struct.unpack_from(">II", blob, 0)
    if key_bits != 4096:
        raise AvbError(f"unsupported AVB public key size {key_bits} (want 4096)")
    nbytes = key_bits // 8
    if len(blob) != 8 + 2 * nbytes:
        raise AvbError(f"invalid AVB public key blob length {len(blob)}")
    n = int.from_bytes(blob[8:8 + nbytes], "big")
    expected_n0inv = (-pow(n, -1, 1 << 32)) & 0xFFFFFFFF
    if n0inv != expected_n0inv:
        raise AvbError("AVB public key n0inv mismatch")
    return key_bits, n


def _load_key_modulus(key_path: Path) -> tuple[int, int]:
    try:
        raw = key_path.read_bytes()
    except OSError as exc:
        raise AvbError(f"{key_path}: unable to read key: {exc}") from exc
    if len(raw) == 8 + 1024 and not raw.startswith(b"-----BEGIN"):
        _, n = decode_avb_rsa_pubkey(raw)
        return n, 65537
    try:
        from cryptography.hazmat.primitives import serialization
        from cryptography.hazmat.primitives.asymmetric import rsa

        try:
            if b"PUBLIC KEY" in raw:
                pub = serialization.load_pem_public_key(raw)
            else:
                priv = serialization.load_pem_private_key(raw, password=None)
                pub = priv.public_key()
        except Exception as exc:
            raise AvbError(f"{key_path}: malformed PEM key: {exc}") from exc
        if not isinstance(pub, rsa.RSAPublicKey) or pub.key_size != 4096:
            raise AvbError(f"{key_path}: expected 4096-bit RSA key")
        nums = pub.public_numbers()
        return nums.n, nums.e
    except ImportError:
        is_pub = b"PUBLIC KEY" in raw
        cmd = ["openssl", "rsa"] + (["-pubin"] if is_pub else []) + ["-in", str(key_path), "-noout", "-modulus"]
        try:
            res = subprocess.run(cmd, capture_output=True, text=True)
        except OSError as exc:
            raise AvbError(f"{key_path}: openssl invocation failed: {exc}") from exc
        if res.returncode != 0 or not res.stdout.strip().startswith("Modulus="):
            raise AvbError(f"{key_path}: unable to parse RSA key: {res.stderr.strip()}")
        n = int(res.stdout.strip().split("=", 1)[1], 16)
        if n.bit_length() <= 3072 or n.bit_length() > 4096:
            raise AvbError(f"{key_path}: expected 4096-bit RSA key")
        return n, 65537


def _sign_pkcs1v15_sha256(key_path: Path, data: bytes) -> bytes:
    try:
        pem = key_path.read_bytes()
    except OSError as exc:
        raise AvbError(f"{key_path}: unable to read signing key: {exc}") from exc
    try:
        from cryptography.hazmat.primitives import hashes, serialization
        from cryptography.hazmat.primitives.asymmetric import padding, rsa

        try:
            priv = serialization.load_pem_private_key(pem, password=None)
        except Exception as exc:
            raise AvbError(f"{key_path}: malformed RSA private key: {exc}") from exc
        if not isinstance(priv, rsa.RSAPrivateKey) or priv.key_size != 4096:
            raise AvbError(f"{key_path}: expected RSA-4096 private key")
        try:
            return priv.sign(data, padding.PKCS1v15(), hashes.SHA256())
        except Exception as exc:
            raise AvbError(f"{key_path}: RSA-4096 sign failed: {exc}") from exc
    except ImportError:
        try:
            res = subprocess.run(
                ["openssl", "dgst", "-sha256", "-sign", str(key_path)],
                input=data,
                capture_output=True,
            )
        except OSError as exc:
            raise AvbError(f"openssl invocation failed: {exc}") from exc
        if res.returncode != 0 or len(res.stdout) != 512:
            raise AvbError(f"openssl RSA-4096 sign failed: {res.stderr.decode(errors='replace').strip()}")
        return res.stdout


def _verify_pkcs1v15_sha256(n: int, e: int, data: bytes, sig: bytes) -> bool:
    if len(sig) != 512:
        return False
    em = pow(int.from_bytes(sig, "big"), e, n).to_bytes(512, "big")
    digest_info = SHA256_DIGEST_INFO_PREFIX + hashlib.sha256(data).digest()
    ps_len = 512 - 3 - len(digest_info)
    if ps_len < 8:
        return False
    expected = b"\x00\x01" + (b"\xff" * ps_len) + b"\x00" + digest_info
    return hmac.compare_digest(em, expected)


def _encode_property_descriptor(key: str, value: str) -> bytes:
    if "\0" in key or "\0" in value:
        raise AvbError("AVB property key/value cannot contain NUL bytes")
    kb = key.encode("utf-8")
    vb = value.encode("utf-8")
    body = struct.pack(">QQ", len(kb), len(vb)) + kb + b"\x00" + vb + b"\x00"
    body += bytes((-len(body)) % 8)
    return struct.pack(">QQ", 0, len(body)) + body


def _encode_hash_descriptor(
    partition_name: str,
    image_data: bytes,
    *,
    salt: bytes | None = None,
) -> bytes:
    pname = partition_name.encode("utf-8")
    if not pname:
        raise AvbError("partition_name must not be empty")
    salt_bytes = salt if salt is not None else secrets.token_bytes(32)
    digest = hashlib.sha256(salt_bytes + image_data).digest()
    alg_field = b"sha256".ljust(32, b"\x00")
    body = (
        struct.pack(">Q", len(image_data))
        + alg_field
        + struct.pack(">IIII", len(pname), len(salt_bytes), len(digest), 0)
        + bytes(60)
        + pname
        + salt_bytes
        + digest
    )
    body += bytes((-len(body)) % 8)
    return struct.pack(">QQ", 2, len(body)) + body


def extract_public_key(key_path: Path, output_path: Path) -> bytes:
    n, e = _load_key_modulus(key_path)
    blob = encode_avb_rsa_pubkey(n, e)
    output_path.parent.mkdir(parents=True, exist_ok=True)
    output_path.write_bytes(blob)
    return blob


def add_hash_footer(
    *,
    image_path: Path,
    partition_name: str,
    partition_size: int,
    key_path: Path,
    rollback_index: int = 0,
    props: dict[str, str] | None = None,
    algorithm: str = "SHA256_RSA4096",
    salt: bytes | None = None,
) -> dict:
    """Append AVB v2.0 vbmeta + AVBf footer to image_path in-place, sized to partition_size."""
    if algorithm != "SHA256_RSA4096":
        raise AvbError(f"unsupported algorithm {algorithm!r} (expected SHA256_RSA4096)")
    if partition_size % AVB_PAGE_SIZE != 0 or partition_size < AVB_PAGE_SIZE * 4:
        raise AvbError(f"invalid partition_size {partition_size}")

    payload = image_path.read_bytes()
    if len(payload) >= AVB_FOOTER_SIZE and payload[-AVB_FOOTER_SIZE:-AVB_FOOTER_SIZE + 4] == AVB_FOOTER_MAGIC:
        raise AvbError(f"{image_path}: image already carries an AVB footer")

    orig_size = len(payload)
    n, e = _load_key_modulus(key_path)
    pubkey_blob = encode_avb_rsa_pubkey(n, e)

    desc_parts = [_encode_hash_descriptor(partition_name, payload, salt=salt)]
    for k, v in sorted((props or {}).items()):
        desc_parts.append(_encode_property_descriptor(k, str(v)))
    descriptors = b"".join(desc_parts)

    desc_off = 0
    desc_size = len(descriptors)
    pubkey_off = desc_size
    pubkey_size = len(pubkey_blob)
    aux_raw = descriptors + pubkey_blob
    aux_size = _align_up(len(aux_raw), 64)
    aux_data = aux_raw.ljust(aux_size, b"\x00")

    hash_off = 0
    hash_size = 32
    sig_off = 32
    sig_size = 512
    auth_size = _align_up(hash_size + sig_size, 64)  # 576

    hdr = bytearray(AVB_HEADER_SIZE)
    hdr[:4] = AVB_MAGIC
    struct.pack_into(
        ">IIQQIQQQQQQQQQQQII",
        hdr,
        4,
        AVB_VERSION_MAJOR,
        AVB_VERSION_MINOR,
        auth_size,
        aux_size,
        ALGORITHM_SHA256_RSA4096,
        hash_off,
        hash_size,
        sig_off,
        sig_size,
        pubkey_off,
        pubkey_size,
        0,  # pubkey_meta_off
        0,  # pubkey_meta_size
        desc_off,
        desc_size,
        int(rollback_index),
        0,  # flags
        0,  # rollback_index_location
    )
    rel_bytes = AVBTOOL_VERSION.encode("ascii")[:47]
    hdr[132:132 + len(rel_bytes)] = rel_bytes

    data_to_sign = bytes(hdr) + aux_data
    auth_hash = hashlib.sha256(data_to_sign).digest()
    sig = _sign_pkcs1v15_sha256(key_path, data_to_sign)
    if len(sig) != sig_size:
        raise AvbError(f"unexpected signature length {len(sig)}")
    auth_block = (auth_hash + sig).ljust(auth_size, b"\x00")

    vbmeta = bytes(hdr) + auth_block + aux_data
    vb_off = _align_up(orig_size, AVB_PAGE_SIZE)
    vb_size = len(vbmeta)

    if vb_off + vb_size > partition_size - AVB_FOOTER_SIZE:
        raise AvbError(
            f"image ({orig_size} B) + vbmeta ({vb_size} B) exceeds partition_size ({partition_size} B)"
        )

    out = bytearray(partition_size)
    out[:orig_size] = payload
    out[vb_off:vb_off + vb_size] = vbmeta
    footer = struct.pack(
        ">4sIIQQQ28x",
        AVB_FOOTER_MAGIC,
        1,
        0,
        orig_size,
        vb_off,
        vb_size,
    )
    out[-AVB_FOOTER_SIZE:] = footer
    image_path.write_bytes(bytes(out))

    return {
        "partition_name": partition_name,
        "partition_size": partition_size,
        "original_size": orig_size,
        "vbmeta_offset": vb_off,
        "vbmeta_size": vb_size,
        "rollback_index": int(rollback_index),
        "algorithm": algorithm,
        "sha256": hashlib.sha256(out).hexdigest(),
    }


def verify_image(
    image_path: Path,
    *,
    key_path: Path | None = None,
    expected_partition_size: int | None = None,
) -> dict:
    """Verify AVB footer, hash descriptor, SHA256 auth hash, and RSA-4096 signature."""
    data = image_path.read_bytes()
    if expected_partition_size is not None and len(data) != expected_partition_size:
        raise AvbError(
            f"{image_path}: image size {len(data)} != expected partition_size {expected_partition_size}"
        )
    if len(data) < AVB_FOOTER_SIZE + AVB_HEADER_SIZE:
        raise AvbError(f"{image_path}: image truncated")

    footer = data[-AVB_FOOTER_SIZE:]
    if footer[:4] != AVB_FOOTER_MAGIC:
        raise AvbError(f"{image_path}: missing AVBf footer")
    _, _, orig_size, vb_off, vb_size = struct.unpack_from(">IIQQQ", footer, 4)
    if not (0 < orig_size <= vb_off and AVB_HEADER_SIZE <= vb_size and vb_off + vb_size <= len(data) - AVB_FOOTER_SIZE):
        raise AvbError(f"{image_path}: invalid AVB footer bounds")

    vb = data[vb_off:vb_off + vb_size]
    if vb[:4] != AVB_MAGIC:
        raise AvbError(f"{image_path}: missing AVB0 vbmeta magic")

    fields = struct.unpack_from(">IIQQIQQQQQQQQQQQII", vb, 4)
    (
        _maj,
        _min,
        auth_size,
        aux_size,
        alg,
        hash_off,
        hash_size,
        sig_off,
        sig_size,
        pubkey_off,
        pubkey_size,
        _pk_meta_off,
        _pk_meta_size,
        desc_off,
        desc_size,
        rollback,
        _flags,
        _ri_loc,
    ) = fields

    if alg != ALGORITHM_SHA256_RSA4096:
        raise AvbError(f"{image_path}: expected algorithm 2 (SHA256_RSA4096), got {alg}")
    if AVB_HEADER_SIZE + auth_size + aux_size > vb_size:
        raise AvbError(f"{image_path}: invalid vbmeta auth/aux bounds")
    if desc_off + desc_size > aux_size or desc_off % 8 or desc_size % 8:
        raise AvbError(f"{image_path}: invalid descriptor bounds")
    if pubkey_off + pubkey_size > aux_size or pubkey_size < 8:
        raise AvbError(f"{image_path}: invalid embedded public key bounds")
    if hash_off + hash_size > auth_size or sig_off + sig_size > auth_size:
        raise AvbError(f"{image_path}: invalid auth offset bounds")

    hdr = vb[:AVB_HEADER_SIZE]
    auth = vb[AVB_HEADER_SIZE:AVB_HEADER_SIZE + auth_size]
    aux = vb[AVB_HEADER_SIZE + auth_size:AVB_HEADER_SIZE + auth_size + aux_size]

    signed_blob = hdr + aux
    calc_auth_hash = hashlib.sha256(signed_blob).digest()
    stored_auth_hash = auth[hash_off:hash_off + hash_size]
    if not hmac.compare_digest(calc_auth_hash, stored_auth_hash):
        raise AvbError(f"{image_path}: vbmeta auth hash mismatch")

    emb_bits, emb_n = decode_avb_rsa_pubkey(aux[pubkey_off:pubkey_off + pubkey_size])
    if key_path is not None:
        exp_n, exp_e = _load_key_modulus(key_path)
        if emb_n != exp_n:
            raise AvbError(f"{image_path}: embedded AVB public key does not match {key_path}")
        verify_n, verify_e = exp_n, exp_e
    else:
        verify_n, verify_e = emb_n, 65537

    sig = auth[sig_off:sig_off + sig_size]
    if not _verify_pkcs1v15_sha256(verify_n, verify_e, signed_blob, sig):
        raise AvbError(f"{image_path}: RSA-4096 PKCS#1 v1.5 signature verification failed")

    # Parse & verify descriptors
    p = desc_off
    end = desc_off + desc_size
    props: dict[str, str] = {}
    part_name: str | None = None
    while p < end:
        if end - p < 16:
            raise AvbError("truncated AVB descriptor header")
        tag, nbytes = struct.unpack_from(">QQ", aux, p)
        p += 16
        if nbytes % 8 or p + nbytes > end:
            raise AvbError("invalid AVB descriptor size")
        body = aux[p:p + nbytes]
        p += nbytes
        if tag == 0:
            if nbytes < 16:
                raise AvbError("truncated AVB property descriptor")
            kl, vl = struct.unpack_from(">QQ", body, 0)
            key_end = 16 + kl
            val_end = key_end + 1 + vl
            if not kl or val_end >= nbytes or body[key_end] != 0 or body[val_end] != 0:
                raise AvbError("malformed AVB property descriptor")
            k = body[16:key_end].decode("utf-8")
            v = body[key_end + 1:val_end].decode("utf-8")
            props[k] = v
        elif tag == 2:
            if nbytes < 116 or part_name is not None:
                raise AvbError("invalid or duplicate AVB hash descriptor")
            h_img_size = struct.unpack_from(">Q", body, 0)[0]
            h_alg = body[8:40].split(b"\x00", 1)[0]
            name_len, salt_len, digest_len = struct.unpack_from(">III", body, 40)
            name_end = 116 + name_len
            salt_end = name_end + salt_len
            digest_end = salt_end + digest_len
            if h_img_size != orig_size or h_alg != b"sha256" or digest_end > nbytes or not name_len:
                raise AvbError("invalid AVB hash descriptor")
            part_name = body[116:name_end].decode("utf-8")
            salt_b = body[name_end:salt_end]
            digest_b = body[salt_end:digest_end]
            calc_digest = hashlib.sha256(salt_b + data[:orig_size]).digest()
            if not hmac.compare_digest(calc_digest, digest_b):
                raise AvbError(f"{image_path}: payload SHA-256 mismatch")

    if part_name is None:
        raise AvbError(f"{image_path}: missing AVB hash descriptor")

    return {
        "verified": True,
        "partition_name": part_name,
        "partition_size": len(data),
        "original_size": orig_size,
        "rollback_index": rollback,
        "algorithm": "SHA256_RSA4096",
        "key_bits": emb_bits,
        "props": props,
        "sha256": hashlib.sha256(data).hexdigest(),
    }


def _parse_props(raw_props: list[str]) -> dict[str, str]:
    out: dict[str, str] = {}
    for item in raw_props:
        if ":" not in item:
            raise AvbError(f"invalid --prop {item!r} (expected KEY:VALUE)")
        k, v = item.split(":", 1)
        out[k] = v
    return out


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    sub = ap.add_subparsers(dest="cmd", required=True)

    sub.add_parser("version")

    p_add = sub.add_parser("add_hash_footer")
    p_add.add_argument("--image", type=Path, required=True)
    p_add.add_argument("--partition_name", required=True)
    p_add.add_argument("--partition_size", type=int, default=DEFAULT_PARTITION_SIZE)
    p_add.add_argument("--algorithm", default="SHA256_RSA4096")
    p_add.add_argument("--key", type=Path, required=True)
    p_add.add_argument("--rollback_index", type=int, default=0)
    p_add.add_argument("--prop", action="append", default=[])

    p_ver = sub.add_parser("verify_image")
    p_ver.add_argument("--image", type=Path, required=True)
    p_ver.add_argument("--key", type=Path, default=None)

    p_ext = sub.add_parser("extract_public_key")
    p_ext.add_argument("--key", type=Path, required=True)
    p_ext.add_argument("--output", type=Path, required=True)

    args = ap.parse_args(argv)
    try:
        if args.cmd == "version":
            print(AVBTOOL_VERSION)
            return 0
        if args.cmd == "add_hash_footer":
            add_hash_footer(
                image_path=args.image,
                partition_name=args.partition_name,
                partition_size=args.partition_size,
                key_path=args.key,
                rollback_index=args.rollback_index,
                props=_parse_props(args.prop),
                algorithm=args.algorithm,
            )
            return 0
        if args.cmd == "verify_image":
            verify_image(args.image, key_path=args.key)
            return 0
        if args.cmd == "extract_public_key":
            extract_public_key(args.key, args.output)
            return 0
    except AvbError as exc:
        print(f"avbtool: error: {exc}", file=sys.stderr)
        return 1
    return 1


if __name__ == "__main__":
    raise SystemExit(main())
