#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
"""Cross-platform pure-Python Apple Encrypted Archive (AEA1) & RFC 9180 HPKE FCS decryptor.

Enables Linux, Windows, and macOS hosts to fetch Apple WKMS FCS decryption keys
and stream-decrypt Apple Restore IPSW `.dmg.aea` archives without requiring macOS
`/usr/bin/aea` or external `ipsw` binaries.

Dependencies:
  - Python 3.10+ standard library
  - `cryptography` (AES-256-CTR, AES-256-GCM, P-256 ECDH, HKDF-SHA256)
  - LZFSE decoder (only when archive uses LZFSE compression `'e'`):
      * macOS: built-in `/usr/lib/libcompression.dylib` (in-process ctypes)
      * Linux/Windows: `liblzfse` shared library (in-process ctypes) or `lzfse` CLI
"""
from __future__ import annotations

import argparse
import base64
import ctypes
import hashlib
import hmac
import json
import lzma
import os
import re
import shutil
import struct
import subprocess
import sys
import urllib.parse
import urllib.request
import zlib
from pathlib import Path
from typing import Any, Callable

AEA_MAGIC = b"AEA1"
AEA_PROFILE_SYMMETRIC_NONE = 1
SUPPORTED_COMP_ALGOS = frozenset({ord("-"), ord("z"), ord("x"), ord("e")})

# RFC 9180 HPKE constants for Apple WKMS FCS key unwrapping:
#   KEM  = DHKEM(P-256, HKDF-SHA256) = 0x0010
#   KDF  = HKDF-SHA256               = 0x0001
#   AEAD = AES-256-GCM               = 0x0002
HPKE_MODE_BASE = 0x00
HPKE_KEM_P256_SHA256 = 0x0010
HPKE_KDF_SHA256 = 0x0001
HPKE_AEAD_AES256_GCM = 0x0002

_KEM_SUITE_ID = b"KEM" + struct.pack(">H", HPKE_KEM_P256_SHA256)
_HPKE_SUITE_ID = b"HPKE" + struct.pack(">HHH", HPKE_KEM_P256_SHA256, HPKE_KDF_SHA256, HPKE_AEAD_AES256_GCM)

# Allowed Apple WKMS hosts for automatic FCS key fetch (SSRF guard).
_ALLOWED_FCS_HOST_SUFFIXES = (".apple.com", ".cdn-apple.com")


class AeaError(RuntimeError):
    """Raised on malformed AEA archives, authentication failures, or key errors."""


def _require_cryptography():
    try:
        from cryptography.hazmat.primitives import serialization
        from cryptography.hazmat.primitives.asymmetric import ec
        from cryptography.hazmat.primitives.ciphers import Cipher, algorithms, modes
        from cryptography.hazmat.primitives.ciphers.aead import AESGCM
    except ImportError as exc:
        raise AeaError(
            "Pure-Python AEA backend requires the 'cryptography' package "
            "(install via `pip install cryptography`)"
        ) from exc
    return serialization, ec, Cipher, algorithms, modes, AESGCM


def has_python_aea_deps() -> bool:
    """Return True if the `cryptography` package is importable."""
    try:
        _require_cryptography()
        return True
    except AeaError:
        return False


# ---------------------------------------------------------------------------
# RFC 9180 HPKE Base Mode: DHKEM(P-256, HKDF-SHA256) + HKDF-SHA256 + AES-256-GCM
# ---------------------------------------------------------------------------

def _hkdf_extract(salt: bytes, ikm: bytes) -> bytes:
    if not salt:
        salt = b"\x00" * 32
    return hmac.new(salt, ikm, hashlib.sha256).digest()


def _hkdf_expand(prk: bytes, info: bytes, length: int) -> bytes:
    if length < 0 or length > 255 * 32:
        raise AeaError(f"Invalid HKDF-Expand length: {length}")
    out = bytearray()
    t = b""
    counter = 1
    while len(out) < length:
        t = hmac.new(prk, t + info + bytes([counter]), hashlib.sha256).digest()
        out.extend(t)
        counter += 1
    return bytes(out[:length])


def _labeled_extract(suite_id: bytes, salt: bytes, label: bytes, ikm: bytes) -> bytes:
    return _hkdf_extract(salt, b"HPKE-v1" + suite_id + label + ikm)


def _labeled_expand(suite_id: bytes, prk: bytes, label: bytes, info: bytes, length: int) -> bytes:
    labeled_info = struct.pack(">H", length) + b"HPKE-v1" + suite_id + label + info
    return _hkdf_expand(prk, labeled_info, length)


def _dhkem_p256_extract_and_expand(dh: bytes, kem_context: bytes) -> bytes:
    eae_prk = _labeled_extract(_KEM_SUITE_ID, b"", b"eae_prk", dh)
    return _labeled_expand(_KEM_SUITE_ID, eae_prk, b"shared_secret", kem_context, 32)


def _hpke_key_schedule_base(shared_secret: bytes, info: bytes) -> tuple[bytes, bytes]:
    psk_id_hash = _labeled_extract(_HPKE_SUITE_ID, b"", b"psk_id_hash", b"")
    info_hash = _labeled_extract(_HPKE_SUITE_ID, b"", b"info_hash", info)
    ks_context = bytes([HPKE_MODE_BASE]) + psk_id_hash + info_hash
    secret = _labeled_extract(_HPKE_SUITE_ID, shared_secret, b"secret", b"")
    key = _labeled_expand(_HPKE_SUITE_ID, secret, b"key", ks_context, 32)
    base_nonce = _labeled_expand(_HPKE_SUITE_ID, secret, b"base_nonce", ks_context, 12)
    return key, base_nonce


def hpke_p256_aes256gcm_open_base(
    *,
    enc: bytes,
    ciphertext: bytes,
    recipient_privkey_pem: bytes,
    info: bytes = b"",
    aad: bytes = b"",
) -> bytes:
    """Decrypt an RFC 9180 HPKE Base Mode message (P-256 / HKDF-SHA256 / AES-256-GCM)."""
    serialization, ec, _, _, _, AESGCM = _require_cryptography()
    if len(enc) != 65 or enc[0] != 0x04:
        raise AeaError(f"Invalid P-256 encapsulated public key length/prefix (len={len(enc)})")
    try:
        priv = serialization.load_pem_private_key(recipient_privkey_pem, password=None)
    except Exception as exc:
        raise AeaError(f"Failed to parse recipient P-256 PEM private key: {exc}") from exc
    if not isinstance(priv, ec.EllipticCurvePrivateKey) or not isinstance(priv.curve, ec.SECP256R1):
        raise AeaError("Recipient private key must be an EC P-256 (secp256r1) key")
    try:
        peer_pub = ec.EllipticCurvePublicKey.from_encoded_point(ec.SECP256R1(), enc)
        dh = priv.exchange(ec.ECDH(), peer_pub)
        pk_r = priv.public_key().public_bytes(
            serialization.Encoding.X962,
            serialization.PublicFormat.UncompressedPoint,
        )
    except Exception as exc:
        raise AeaError(f"P-256 ECDH exchange failed: {exc}") from exc
    shared_secret = _dhkem_p256_extract_and_expand(dh, enc + pk_r)
    key, base_nonce = _hpke_key_schedule_base(shared_secret, info)
    try:
        return AESGCM(key).decrypt(base_nonce, ciphertext, aad)
    except Exception as exc:
        raise AeaError(f"HPKE AES-256-GCM open failed: {exc}") from exc


def hpke_p256_aes256gcm_seal_base(
    *,
    recipient_pubkey_uncompressed: bytes,
    plaintext: bytes,
    info: bytes = b"",
    aad: bytes = b"",
    ephemeral_privkey: Any = None,
) -> tuple[bytes, bytes]:
    """Encrypt an RFC 9180 HPKE Base Mode message (P-256 / HKDF-SHA256 / AES-256-GCM)."""
    serialization, ec, _, _, _, AESGCM = _require_cryptography()
    if len(recipient_pubkey_uncompressed) != 65 or recipient_pubkey_uncompressed[0] != 0x04:
        raise AeaError(
            f"Recipient P-256 public key must be 65-byte uncompressed X9.62 point (got len={len(recipient_pubkey_uncompressed)})"
        )
    try:
        peer_pub = ec.EllipticCurvePublicKey.from_encoded_point(ec.SECP256R1(), recipient_pubkey_uncompressed)
        eph = ephemeral_privkey if ephemeral_privkey is not None else ec.generate_private_key(ec.SECP256R1())
        enc = eph.public_key().public_bytes(
            serialization.Encoding.X962,
            serialization.PublicFormat.UncompressedPoint,
        )
        dh = eph.exchange(ec.ECDH(), peer_pub)
    except Exception as exc:
        raise AeaError(f"P-256 ECDH seal failed: {exc}") from exc
    shared_secret = _dhkem_p256_extract_and_expand(dh, enc + recipient_pubkey_uncompressed)
    key, base_nonce = _hpke_key_schedule_base(shared_secret, info)
    ct = AESGCM(key).encrypt(base_nonce, plaintext, aad)
    return enc, ct


# ---------------------------------------------------------------------------
# Apple AEA1 Header, Auth-Data TLV & WKMS FCS Key Unwrapping
# ---------------------------------------------------------------------------

def parse_aea_auth_data(auth_data: bytes) -> dict[str, bytes]:
    """Parse AEA key-value auth_data TLV blob (`<u32_le entry_len><key>\\0<value>`)."""
    out: dict[str, bytes] = {}
    pos = 0
    n = len(auth_data)
    while pos < n:
        if pos + 4 > n:
            raise AeaError(f"Truncated auth_data entry header at offset {pos}")
        entry_len = struct.unpack_from("<I", auth_data, pos)[0]
        if entry_len < 4 or pos + entry_len > n:
            raise AeaError(f"Invalid auth_data entry length {entry_len} at offset {pos}")
        body = auth_data[pos + 4 : pos + entry_len]
        pos += entry_len
        nul = body.find(b"\x00")
        if nul <= 0:
            raise AeaError("Malformed auth_data TLV entry (missing NUL-terminated key)")
        try:
            key = body[:nul].decode("utf-8", errors="strict")
        except UnicodeDecodeError as exc:
            raise AeaError(f"Invalid UTF-8 key in auth_data TLV: {exc}") from exc
        out[key] = body[nul + 1 :]
    return out


def read_aea_prologue(path: Path) -> tuple[int, int, bytes, int]:
    """Read AEA1 prologue and return (profile_word, profile, auth_data, salt_offset)."""
    try:
        with path.open("rb") as f:
            hdr = f.read(12)
            if len(hdr) != 12 or hdr[:4] != AEA_MAGIC:
                raise AeaError(f"{path}: missing AEA1 magic header")
            prof_word, auth_len = struct.unpack_from("<II", hdr, 4)
            profile = prof_word & 0xFFFFFF
            if auth_len > 16 * 1024 * 1024:
                raise AeaError(f"{path}: auth_data too large ({auth_len} B)")
            auth_data = f.read(auth_len)
            if len(auth_data) != auth_len:
                raise AeaError(f"{path}: truncated auth_data ({len(auth_data)} < {auth_len})")
    except OSError as exc:
        raise AeaError(f"Failed to read AEA archive {path}: {exc}") from exc
    return prof_word, profile, auth_data, 12 + auth_len


def unwrap_fcs_key(fcs_response_raw: bytes, fcs_privkey_pem: bytes) -> bytes:
    """Unwrap the 32-byte AEA symmetric key from `com.apple.wkms.fcs-response` JSON."""
    try:
        obj = json.loads(fcs_response_raw.decode("utf-8"))
    except Exception as exc:
        raise AeaError(f"Invalid com.apple.wkms.fcs-response JSON: {exc}") from exc
    if not isinstance(obj, dict) or "enc-request" not in obj or "wrapped-key" not in obj:
        raise AeaError("com.apple.wkms.fcs-response missing 'enc-request' or 'wrapped-key'")
    try:
        enc = base64.b64decode(obj["enc-request"], validate=True)
        wrapped = base64.b64decode(obj["wrapped-key"], validate=True)
    except Exception as exc:
        raise AeaError(f"Invalid base64 in com.apple.wkms.fcs-response: {exc}") from exc
    key = hpke_p256_aes256gcm_open_base(
        enc=enc,
        ciphertext=wrapped,
        recipient_privkey_pem=fcs_privkey_pem,
        info=b"",
        aad=b"",
    )
    if len(key) != 32:
        raise AeaError(f"Unwrapped FCS symmetric key has unexpected length {len(key)} (expected 32)")
    return key


_DNS_LABEL_RE = re.compile(r"^[a-z0-9](?:[a-z0-9-]{0,61}[a-z0-9])?$")


def _validate_fcs_url(url: str) -> str:
    if not url or "\\" in url or any(ord(c) <= 0x20 or ord(c) >= 0x7F for c in url):
        raise AeaError(f"Refusing malformed FCS key URL with unsafe characters: {url!r}")
    parsed = urllib.parse.urlparse(url)
    host = (parsed.hostname or "").lower()
    try:
        port = parsed.port
    except ValueError as exc:
        raise AeaError(f"Refusing FCS key URL with invalid port: {url!r}") from exc
    labels = host.split(".") if host else []
    valid_dns = bool(labels) and len(host) <= 253 and all(_DNS_LABEL_RE.match(lbl) for lbl in labels)
    if (
        parsed.scheme != "https"
        or parsed.username is not None
        or parsed.password is not None
        or port not in (None, 443)
        or not valid_dns
        or not any(host == s.lstrip(".") or host.endswith(s) for s in _ALLOWED_FCS_HOST_SUFFIXES)
    ):
        raise AeaError(f"Refusing non-Apple or non-HTTPS FCS key URL: {url!r}")
    return url


class _AppleHttpsRedirectHandler(urllib.request.HTTPRedirectHandler):
    def redirect_request(self, req, fp, code, msg, headers, newurl):
        resolved = urllib.parse.urljoin(req.full_url, newurl)
        _validate_fcs_url(resolved)
        return super().redirect_request(req, fp, code, msg, headers, resolved)


def fetch_fcs_key(aea_path: Path, *, timeout: int = 30) -> bytes:
    """Read WKMS FCS metadata from an AEA archive, fetch the Apple FCS PEM, and unwrap the 32-byte key."""
    _, profile, auth_data, _ = read_aea_prologue(aea_path)
    if profile != AEA_PROFILE_SYMMETRIC_NONE:
        raise AeaError(f"Unsupported AEA profile {profile} for WKMS FCS key fetch (expected 1)")
    tlv = parse_aea_auth_data(auth_data)
    raw_url = tlv.get("com.apple.wkms.fcs-key-url")
    raw_resp = tlv.get("com.apple.wkms.fcs-response")
    if not raw_url or not raw_resp:
        raise AeaError(f"{aea_path.name}: auth_data missing com.apple.wkms.fcs-key-url / fcs-response")
    try:
        url_str = raw_url.decode("utf-8", errors="strict").strip()
    except UnicodeDecodeError as exc:
        raise AeaError(f"{aea_path.name}: invalid UTF-8 in com.apple.wkms.fcs-key-url: {exc}") from exc
    fcs_url = _validate_fcs_url(url_str)
    req = urllib.request.Request(fcs_url, headers={"User-Agent": "OPD2515-SHNGROOT-Builder/1.0"})
    opener = urllib.request.build_opener(_AppleHttpsRedirectHandler())
    max_pem = 256 * 1024
    try:
        with opener.open(req, timeout=timeout) as resp:
            if resp.status != 200:
                raise AeaError(f"FCS key HTTP {resp.status} for {fcs_url}")
            pem_bytes = resp.read(max_pem + 1)
            if len(pem_bytes) > max_pem:
                raise AeaError(f"FCS key response exceeds {max_pem} bytes for {fcs_url}")
    except AeaError:
        raise
    except Exception as exc:
        raise AeaError(f"Failed to fetch FCS key from {fcs_url}: {exc}") from exc
    return unwrap_fcs_key(raw_resp, pem_bytes)


# ---------------------------------------------------------------------------
# Fast In-Process / Fallback LZFSE Decompression
# ---------------------------------------------------------------------------

class _LzfseDecoder:
    def __init__(self) -> None:
        self._mode: str | None = None
        self._lib: Any = None
        self._cli: str | None = None
        self._init()

    def _init(self) -> None:
        # 1. macOS built-in libcompression.dylib (lives in dyld shared cache on macOS 11+,
        #    so probe via dlopen directly without checking filesystem .exists()).
        if sys.platform == "darwin":
            try:
                lib = ctypes.CDLL("/usr/lib/libcompression.dylib")
                lib.compression_decode_buffer.argtypes = [
                    ctypes.c_void_p, ctypes.c_size_t,
                    ctypes.c_void_p, ctypes.c_size_t,
                    ctypes.c_void_p, ctypes.c_int,
                ]
                lib.compression_decode_buffer.restype = ctypes.c_size_t
                self._lib = lib
                self._mode = "darwin_libcompression"
                return
            except (OSError, AttributeError):
                pass
        # 2. Linux / BSD / Windows liblzfse shared library
        for lib_name in ("liblzfse.so.1", "liblzfse.so", "liblzfse.dylib", "lzfse.dll"):
            try:
                lib = ctypes.CDLL(lib_name)
                lib.lzfse_decode_buffer.argtypes = [
                    ctypes.c_void_p, ctypes.c_size_t,
                    ctypes.c_void_p, ctypes.c_size_t,
                    ctypes.c_void_p,
                ]
                lib.lzfse_decode_buffer.restype = ctypes.c_size_t
                self._lib = lib
                self._mode = "liblzfse"
                return
            except (OSError, AttributeError):
                continue
        # 3. CLI fallback (`lzfse` or macOS `compression_tool`)
        cli = shutil.which("lzfse") or shutil.which("compression_tool")
        if cli:
            self._cli = cli
            self._mode = "cli"

    @property
    def available(self) -> bool:
        return self._mode is not None

    def decode(self, comp: bytes, expected_len: int) -> bytes:
        if expected_len == 0:
            return b""
        if self._mode == "darwin_libcompression":
            # Allocate +1 byte sentinel so exact-fill buffers cannot be confused with truncation.
            out = ctypes.create_string_buffer(expected_len + 1)
            n = self._lib.compression_decode_buffer(out, expected_len + 1, comp, len(comp), None, 0x801)
            if n != expected_len:
                raise AeaError(f"LZFSE decode size mismatch: got {n}, expected {expected_len}")
            return out.raw[:n]
        if self._mode == "liblzfse":
            out = ctypes.create_string_buffer(expected_len + 1)
            n = self._lib.lzfse_decode_buffer(out, expected_len + 1, comp, len(comp), None)
            if n != expected_len:
                raise AeaError(f"liblzfse decode size mismatch: got {n}, expected {expected_len}")
            return out.raw[:n]
        if self._mode == "cli" and self._cli:
            cmd = (
                [self._cli, "-decode", "-a", "lzfse"]
                if Path(self._cli).name == "compression_tool"
                else [self._cli, "-decode"]
            )
            try:
                res = subprocess.run(cmd, input=comp, capture_output=True, check=False)
            except OSError as exc:
                raise AeaError(f"Failed to execute LZFSE CLI {self._cli}: {exc}") from exc
            if res.returncode != 0 or len(res.stdout) != expected_len:
                raise AeaError(
                    f"LZFSE CLI decode failed (rc={res.returncode}, got {len(res.stdout)} != {expected_len})"
                )
            return res.stdout
        raise AeaError(
            "LZFSE decompression requires liblzfse (`liblzfse.so` / `lzfse` CLI) on Linux/Windows "
            "or built-in libcompression on macOS"
        )


_LZFSE_DECODER: _LzfseDecoder | None = None


def _get_lzfse_decoder() -> _LzfseDecoder:
    global _LZFSE_DECODER
    if _LZFSE_DECODER is None:
        _LZFSE_DECODER = _LzfseDecoder()
    return _LZFSE_DECODER


def has_lzfse_decoder() -> bool:
    return _get_lzfse_decoder().available


# ---------------------------------------------------------------------------
# Streaming AEA1 Profile 1 Decryptor
# ---------------------------------------------------------------------------

def _aea_hmac(mac_key: bytes, ct: bytes, auth_data: bytes = b"") -> bytes:
    return hmac.new(mac_key, auth_data + ct + struct.pack("<Q", len(auth_data)), hashlib.sha256).digest()


def _aea_hkdf(ikm: bytes, salt: bytes, info: bytes, length: int) -> bytes:
    prk = _hkdf_extract(salt, ikm)
    return _hkdf_expand(prk, info, length)


def _aes_ctr_decrypt(Cipher, algorithms, modes, key: bytes, iv: bytes, data: bytes) -> bytes:
    dec = Cipher(algorithms.AES(key), modes.CTR(iv)).decryptor()
    return dec.update(data) + dec.finalize()


def _decompress_segment(comp_algo: int, data: bytes, raw_len: int) -> bytes:
    if comp_algo not in SUPPORTED_COMP_ALGOS:
        raise AeaError(f"Unsupported AEA segment compression algorithm: {chr(comp_algo)!r} ({comp_algo:#x})")
    # AEA stores incompressible segments verbatim when comp_len == raw_len.
    if comp_algo == ord("-") or len(data) == raw_len:
        if len(data) != raw_len:
            raise AeaError(f"Uncompressed segment length mismatch: {len(data)} != {raw_len}")
        return data
    if comp_algo == ord("z"):
        try:
            d = zlib.decompressobj()
            out = d.decompress(data, raw_len + 1)
            if len(out) <= raw_len:
                out += d.flush()
            if not d.eof or d.unconsumed_tail:
                raise AeaError("zlib segment stream truncated or exceeded expected raw_len")
        except zlib.error as exc:
            raise AeaError(f"zlib segment decompression failed: {exc}") from exc
    elif comp_algo == ord("x"):
        try:
            d = lzma.LZMADecompressor()
            out = d.decompress(data, max_length=raw_len + 1)
            if not d.eof:
                raise AeaError("lzma segment stream exceeded expected raw_len or truncated")
        except lzma.LZMAError as exc:
            raise AeaError(f"lzma segment decompression failed: {exc}") from exc
    elif comp_algo == ord("e"):
        out = _get_lzfse_decoder().decode(data, raw_len)
    else:
        raise AeaError(f"Unsupported AEA segment compression algorithm: {chr(comp_algo)!r} ({comp_algo:#x})")
    if len(out) != raw_len:
        raise AeaError(f"Decompressed segment length mismatch: got {len(out)}, expected {raw_len}")
    return out


def decrypt_aea_file(
    src_path: Path,
    dst_path: Path,
    *,
    key: bytes | None = None,
    progress_cb: Callable[[int, int], None] | None = None,
) -> dict[str, Any]:
    """Stream-decrypt an AEA1 Profile 1 archive to `dst_path` with full HMAC + SHA-256 verification."""
    _, _, Cipher, algorithms, modes, _ = _require_cryptography()
    src_path = Path(src_path)
    dst_path = Path(dst_path)
    try:
        file_size = src_path.stat().st_size
    except OSError as exc:
        raise AeaError(f"Failed to stat AEA archive {src_path}: {exc}") from exc

    prof_word, profile, auth_data, salt_offset = read_aea_prologue(src_path)
    if profile != AEA_PROFILE_SYMMETRIC_NONE:
        raise AeaError(
            f"{src_path.name}: unsupported AEA profile {profile} "
            f"(only Profile 1 symmetric AES-CTR+HMAC is supported)"
        )
    if key is None:
        key = fetch_fcs_key(src_path)
    if len(key) != 32:
        raise AeaError(f"AEA symmetric key must be 32 bytes (got {len(key)})")

    dst_path.parent.mkdir(parents=True, exist_ok=True)
    partial = dst_path.with_name(dst_path.name + ".partial")

    try:
        with src_path.open("rb") as fin:
            fin.seek(salt_offset)
            main_salt = fin.read(32)
            rh_hmac = fin.read(32)
            rh_ct = fin.read(48)
            expected_chmac = fin.read(32)
            if len(main_salt) != 32 or len(rh_hmac) != 32 or len(rh_ct) != 48 or len(expected_chmac) != 32:
                raise AeaError(f"{src_path.name}: truncated root header")

            amk = _aea_hkdf(key, main_salt, b"AEA_AMK" + struct.pack("<I", prof_word), 32)
            rhek = _aea_hkdf(amk, b"", b"AEA_RHEK", 80)
            rh_mac_key, rh_enc_key, rh_iv = rhek[:32], rhek[32:64], rhek[64:80]

            calc_rh_hmac = _aea_hmac(rh_mac_key, rh_ct, expected_chmac + auth_data)
            if not hmac.compare_digest(calc_rh_hmac, rh_hmac):
                raise AeaError(f"{src_path.name}: root header HMAC verification failed (wrong key or corrupt archive)")

            rh_pt = _aes_ctr_decrypt(Cipher, algorithms, modes, rh_enc_key, rh_iv, rh_ct)
            raw_size, container_size, seg_size, spc, comp_algo, cksum_algo = struct.unpack_from("<QQIIBB", rh_pt, 0)
            if container_size != file_size:
                raise AeaError(f"{src_path.name}: container_size ({container_size}) != file size ({file_size})")
            if spc == 0 or spc > 65536 or seg_size == 0 or seg_size > 256 * 1024 * 1024:
                raise AeaError(f"{src_path.name}: invalid root parameters (seg_size={seg_size}, spc={spc})")
            if comp_algo not in SUPPORTED_COMP_ALGOS:
                raise AeaError(f"{src_path.name}: unsupported compression algorithm {chr(comp_algo)!r} ({comp_algo:#x})")
            if cksum_algo not in (0, 2):
                raise AeaError(
                    f"{src_path.name}: unsupported checksum algorithm {cksum_algo} (only none=0 and sha256=2 are supported)"
                )
            cksum_len = 32 if cksum_algo == 2 else 0
            sh_entry_len = 8 + cksum_len
            sh_total_len = spc * sh_entry_len

            written = 0
            cidx = 0
            with partial.open("wb") as fout:
                while written < raw_size:
                    ck = _aea_hkdf(amk, b"", b"AEA_CK" + struct.pack("<I", cidx), 32)
                    chek = _aea_hkdf(ck, b"", b"AEA_CHEK", 80)
                    ch_mac_key, ch_enc_key, ch_iv = chek[:32], chek[32:64], chek[64:80]

                    sh_ct = fin.read(sh_total_len)
                    next_chmac = fin.read(32)
                    seg_hmacs = fin.read(spc * 32)
                    if len(sh_ct) != sh_total_len or len(next_chmac) != 32 or len(seg_hmacs) != spc * 32:
                        raise AeaError(f"{src_path.name}: truncated cluster {cidx} header")

                    calc_chmac = _aea_hmac(ch_mac_key, sh_ct, next_chmac + seg_hmacs)
                    if not hmac.compare_digest(calc_chmac, expected_chmac):
                        raise AeaError(f"{src_path.name}: cluster {cidx} HMAC verification failed")

                    sh_pt = _aes_ctr_decrypt(Cipher, algorithms, modes, ch_enc_key, ch_iv, sh_ct)
                    cluster_raw_total = 0
                    for sidx in range(spc):
                        off = sidx * sh_entry_len
                        s_raw, s_comp = struct.unpack_from("<II", sh_pt, off)
                        if s_raw == 0:
                            if s_comp != 0:
                                raise AeaError(f"{src_path.name}: cluster {cidx} seg {sidx} has raw=0 but comp={s_comp}")
                            continue
                        if s_raw > seg_size or s_comp > seg_size * 2:
                            raise AeaError(
                                f"{src_path.name}: cluster {cidx} seg {sidx} invalid sizes (raw={s_raw}, comp={s_comp})"
                            )
                        s_ct = fin.read(s_comp)
                        if len(s_ct) != s_comp:
                            raise AeaError(f"{src_path.name}: truncated segment {cidx}:{sidx}")
                        sk = _aea_hkdf(ck, b"", b"AEA_SK" + struct.pack("<I", sidx), 80)
                        s_mac_key, s_enc_key, s_iv = sk[:32], sk[32:64], sk[64:80]
                        want_smac = seg_hmacs[sidx * 32 : (sidx + 1) * 32]
                        if not hmac.compare_digest(_aea_hmac(s_mac_key, s_ct, b""), want_smac):
                            raise AeaError(f"{src_path.name}: segment {cidx}:{sidx} HMAC verification failed")

                        s_dec = _aes_ctr_decrypt(Cipher, algorithms, modes, s_enc_key, s_iv, s_ct)
                        s_plain = _decompress_segment(comp_algo, s_dec, s_raw)
                        if cksum_algo == 2:
                            want_sha = sh_pt[off + 8 : off + 40]
                            if hashlib.sha256(s_plain).digest() != want_sha:
                                raise AeaError(f"{src_path.name}: segment {cidx}:{sidx} SHA-256 checksum mismatch")
                        fout.write(s_plain)
                        written += s_raw
                        cluster_raw_total += s_raw
                        if written > raw_size:
                            raise AeaError(f"{src_path.name}: decoded output exceeds root raw_size ({written} > {raw_size})")
                    if cluster_raw_total == 0:
                        raise AeaError(f"{src_path.name}: empty cluster {cidx} before reaching raw_size")
                    if progress_cb is not None:
                        progress_cb(written, raw_size)
                    expected_chmac = next_chmac
                    cidx += 1

            # Authenticate any trailing Padmé padding bytes through EOF via Apple's AEA_PAK key
            # (raw HMAC-SHA256(HKDF(AMK, "", "AEA_PAK", 32), padding_bytes), matching Apple libAppleArchive).
            pak = _aea_hkdf(amk, b"", b"AEA_PAK", 32)
            pad_mac = hmac.new(pak, digestmod=hashlib.sha256)
            tail_len = 0
            while True:
                tail_chunk = fin.read(1 << 20)
                if not tail_chunk:
                    break
                pad_mac.update(tail_chunk)
                tail_len += len(tail_chunk)
            if tail_len > 0 and not hmac.compare_digest(pad_mac.digest(), expected_chmac):
                raise AeaError(f"{src_path.name}: trailing padding authentication failed (AEA_PAK HMAC mismatch)")
            if fin.tell() != file_size:
                raise AeaError(f"{src_path.name}: unconsumed bytes before EOF ({fin.tell()} != {file_size})")

        if written != raw_size:
            raise AeaError(f"{src_path.name}: decoded size {written} != root raw_size {raw_size}")
        os.replace(partial, dst_path)
    except BaseException:
        partial.unlink(missing_ok=True)
        raise

    return {
        "source": str(src_path),
        "output": str(dst_path),
        "raw_size": raw_size,
        "container_size": container_size,
        "clusters": cidx,
        "compression": chr(comp_algo),
        "checksum": cksum_algo,
    }


def _decode_key_arg(key_b64: str | None, key_file: Path | None) -> bytes | None:
    if key_b64 is not None and key_file is not None:
        raise AeaError("Cannot specify both --key-value and --key-file")
    if key_b64 is not None:
        raw = key_b64.strip()
        if not raw:
            raise AeaError("Empty key value provided")
        try:
            if raw.startswith("base64:"):
                return base64.b64decode(raw[7:], validate=True)
            if raw.startswith("hex:"):
                return bytes.fromhex(raw[4:])
            return base64.b64decode(raw, validate=True)
        except (ValueError, TypeError) as exc:
            raise AeaError(f"Invalid key encoding: {exc}") from exc
    if key_file is not None:
        try:
            data = key_file.read_bytes()
        except OSError as exc:
            raise AeaError(f"Failed to read key file {key_file}: {exc}") from exc
        if len(data) == 32:
            return data
        try:
            text = data.decode("utf-8", errors="strict").strip()
        except UnicodeDecodeError as exc:
            raise AeaError(f"Key file {key_file} is neither 32 raw bytes nor valid UTF-8: {exc}") from exc
        if not text:
            raise AeaError(f"Key file {key_file} is empty")
        return _decode_key_arg(text, None)
    return None


def main() -> int:
    ap = argparse.ArgumentParser(description="Cross-platform Apple Encrypted Archive (AEA1) & HPKE FCS decryptor.")
    sub = ap.add_subparsers(dest="cmd", required=True)

    p_key = sub.add_parser("key", help="Fetch and unwrap the 32-byte symmetric key via Apple WKMS FCS HPKE")
    p_key.add_argument("input", type=Path)

    p_dec = sub.add_parser("decrypt", help="Decrypt an AEA1 Profile 1 archive")
    p_dec.add_argument("-i", "--input", type=Path, required=True)
    p_dec.add_argument("-o", "--output", type=Path, required=True)
    p_dec.add_argument("--key-value", default=None, help="Symmetric key (base64:... or hex:...)")
    p_dec.add_argument("--key-file", type=Path, default=None, help="32-byte binary or base64:/hex: key file")

    args = ap.parse_args()
    try:
        if args.cmd == "key":
            k = fetch_fcs_key(args.input)
            print("base64:" + base64.b64encode(k).decode("ascii"))
            return 0
        if args.cmd == "decrypt":
            k = _decode_key_arg(args.key_value, args.key_file)
            rep = decrypt_aea_file(args.input, args.output, key=k)
            print(json.dumps(rep, indent=2, sort_keys=True))
            return 0
    except AeaError as err:
        print(f"ERROR: {err}", file=sys.stderr)
        return 1
    return 2


if __name__ == "__main__":
    raise SystemExit(main())
