#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
"""Host unit tests for cross-platform scripts/apple_aea.py and build_shngroot --aea-backend python."""
from __future__ import annotations

import base64
import hashlib
import io
import json
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

REPO_ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(REPO_ROOT / "scripts"))
import apple_aea  # noqa: E402
import build_shngroot  # noqa: E402


class _FakeHttpResponse:
    def __init__(self, body: bytes, status: int = 200) -> None:
        self._buf = io.BytesIO(body)
        self.status = status

    def read(self, n: int = -1) -> bytes:
        return self._buf.read(n)

    def __enter__(self):
        return self

    def __exit__(self, *_exc):
        return False


class TestAppleAea(unittest.TestCase):
    def test_rfc9180_official_cfrg_p256_aes256gcm_test_vector(self) -> None:
        """Authoritative IETF CFRG RFC 9180 vector: mode=0, KEM=0x0010 (P-256), KDF=0x0001, AEAD=0x0002 (AES-256-GCM)."""
        if not apple_aea.has_python_aea_deps():
            self.skipTest("cryptography package not installed")
        from cryptography.hazmat.primitives import serialization
        from cryptography.hazmat.primitives.asymmetric import ec

        info = bytes.fromhex("4f6465206f6e2061204772656369616e2055726e")
        sk_rm_int = int("317f915db7bc629c48fe765587897e01e282d3e8445f79f27f65d031a88082b2", 16)
        pk_rm_hex = "04abc7e49a4c6b3566d77d0304addc6ed0e98512ffccf505e6a8e3eb25c685136f853148544876de76c0f2ef99cdc3a05ccf5ded7860c7c021238f9e2073d2356c"
        enc = bytes.fromhex("04c06b4f6bebc7bb495cb797ab753f911aff80aefb86fd8b6fcc35525f3ab5f03e0b21bd31a86c6048af3cb2d98e0d3bf01da5cc4c39ff5370d331a4f1f7d5a4e0")
        want_shared = bytes.fromhex("48893fecd82f7c3456af6a42d8f56325d21e08c10fa81299986aaff54cde7b49")
        want_key = bytes.fromhex("ee16802a936d5f544771131900ee6973d0551de9e852ece2ef34bf0d5f9e1d1d")
        want_nonce = bytes.fromhex("9bc50980832a7b4b58c40161")
        aad = bytes.fromhex("436f756e742d30")
        ct = bytes.fromhex("58c61a45059d0c5704560e9d88b564a8b63f1364b8d1fcb3c4c6ddc1d291742465e902cd216f8908da49f8f96f")
        want_pt = bytes.fromhex("4265617574792069732074727574682c20747275746820626561757479")

        priv = ec.derive_private_key(sk_rm_int, ec.SECP256R1())
        pk_rm = priv.public_key().public_bytes(serialization.Encoding.X962, serialization.PublicFormat.UncompressedPoint)
        self.assertEqual(pk_rm.hex(), pk_rm_hex)
        priv_pem = priv.private_bytes(serialization.Encoding.PEM, serialization.PrivateFormat.PKCS8, serialization.NoEncryption())

        # Verify exact intermediate RFC 9180 KEM shared_secret + key schedule values
        peer_pub = ec.EllipticCurvePublicKey.from_encoded_point(ec.SECP256R1(), enc)
        dh = priv.exchange(ec.ECDH(), peer_pub)
        shared = apple_aea._dhkem_p256_extract_and_expand(dh, enc + pk_rm)
        self.assertEqual(shared, want_shared)
        key, base_nonce = apple_aea._hpke_key_schedule_base(shared, info)
        self.assertEqual(key, want_key)
        self.assertEqual(base_nonce, want_nonce)

        # Verify end-to-end HPKE open matches RFC 9180 plaintext
        got_pt = apple_aea.hpke_p256_aes256gcm_open_base(
            enc=enc, ciphertext=ct, recipient_privkey_pem=priv_pem, info=info, aad=aad,
        )
        self.assertEqual(got_pt, want_pt)

    def test_hpke_p256_aes256gcm_seal_open_and_tamper_fail_closed(self) -> None:
        if not apple_aea.has_python_aea_deps():
            self.skipTest("cryptography package not installed")
        from cryptography.hazmat.primitives import serialization
        from cryptography.hazmat.primitives.asymmetric import ec

        priv = ec.generate_private_key(ec.SECP256R1())
        priv_pem = priv.private_bytes(
            serialization.Encoding.PEM,
            serialization.PrivateFormat.PKCS8,
            serialization.NoEncryption(),
        )
        pub_raw = priv.public_key().public_bytes(
            serialization.Encoding.X962,
            serialization.PublicFormat.UncompressedPoint,
        )
        symkey = bytes(range(32))
        enc, ct = apple_aea.hpke_p256_aes256gcm_seal_base(
            recipient_pubkey_uncompressed=pub_raw,
            plaintext=symkey,
        )
        opened = apple_aea.hpke_p256_aes256gcm_open_base(
            enc=enc,
            ciphertext=ct,
            recipient_privkey_pem=priv_pem,
        )
        self.assertEqual(opened, symkey)

        # Flip 1 bit in ciphertext -> MUST fail closed
        bad_ct = bytearray(ct)
        bad_ct[-1] ^= 0x01
        with self.assertRaises(apple_aea.AeaError):
            apple_aea.hpke_p256_aes256gcm_open_base(
                enc=enc,
                ciphertext=bytes(bad_ct),
                recipient_privkey_pem=priv_pem,
            )

        # Wrong recipient key -> MUST fail closed
        wrong_pem = ec.generate_private_key(ec.SECP256R1()).private_bytes(
            serialization.Encoding.PEM,
            serialization.PrivateFormat.PKCS8,
            serialization.NoEncryption(),
        )
        with self.assertRaises(apple_aea.AeaError):
            apple_aea.hpke_p256_aes256gcm_open_base(
                enc=enc,
                ciphertext=ct,
                recipient_privkey_pem=wrong_pem,
            )

    def test_fcs_url_ssrf_and_redirect_validation(self) -> None:
        self.assertEqual(
            apple_aea._validate_fcs_url("https://wkms-public.apple.com/fcs/key.pem"),
            "https://wkms-public.apple.com/fcs/key.pem",
        )
        self.assertEqual(
            apple_aea._validate_fcs_url("https://updates.cdn-apple.com/fcs/key.pem"),
            "https://updates.cdn-apple.com/fcs/key.pem",
        )
        for bad in (
            "http://wkms-public.apple.com/fcs/key.pem",
            "https://evil.example.com/key.pem",
            "https://wkms-public.apple.com.evil.com/key.pem",
            "https://evil.com\\.apple.com/fcs/key.pem",
            "https://foo..apple.com/fcs/key.pem",
            "https://user:pass@wkms-public.apple.com/key.pem",
            "https://wkms-public.apple.com:8443/fcs/key.pem",
            "https://.apple.com/fcs/key.pem",
            "https://wkms-public.apple.com/fcs/key.pem\r\nX-Injected: 1",
            "file:///etc/passwd",
        ):
            with self.subTest(url=bad):
                with self.assertRaises(apple_aea.AeaError):
                    apple_aea._validate_fcs_url(bad)

        # Exercise _AppleHttpsRedirectHandler directly
        handler = apple_aea._AppleHttpsRedirectHandler()
        orig_req = apple_aea.urllib.request.Request("https://wkms-public.apple.com/fcs/v1/key.pem")
        rel_req = handler.redirect_request(orig_req, None, 302, "Found", {}, "/fcs/v2/key.pem")
        self.assertEqual(rel_req.full_url, "https://wkms-public.apple.com/fcs/v2/key.pem")
        with self.assertRaises(apple_aea.AeaError):
            handler.redirect_request(orig_req, None, 302, "Found", {}, "https://evil.example.com/key.pem")
        with self.assertRaises(apple_aea.AeaError):
            handler.redirect_request(orig_req, None, 302, "Found", {}, "http://wkms-public.apple.com/fcs/key.pem")

    def test_parse_aea_auth_data_tlv_and_malformed_rejection(self) -> None:
        entry1 = b"k1\x00val1"
        entry2 = b"com.apple.wkms.fcs-key-url\x00https://wkms-public.apple.com/a.pem"
        blob = (
            struct.pack("<I", 4 + len(entry1)) + entry1
            + struct.pack("<I", 4 + len(entry2)) + entry2
        )
        parsed = apple_aea.parse_aea_auth_data(blob)
        self.assertEqual(parsed["k1"], b"val1")
        self.assertEqual(parsed["com.apple.wkms.fcs-key-url"], b"https://wkms-public.apple.com/a.pem")

        with self.assertRaises(apple_aea.AeaError):
            apple_aea.parse_aea_auth_data(b"\x01\x00")
        with self.assertRaises(apple_aea.AeaError):
            apple_aea.parse_aea_auth_data(struct.pack("<I", 99) + b"short")
        with self.assertRaises(apple_aea.AeaError):
            apple_aea.parse_aea_auth_data(struct.pack("<I", 8) + b"nonul")
        with self.assertRaises(apple_aea.AeaError):
            apple_aea.parse_aea_auth_data(struct.pack("<I", 8) + b"\xff\xfe\x00v")
        # Corrupt compressed segment payloads must raise AeaError (never raw zlib/lzma error)
        with self.assertRaises(apple_aea.AeaError):
            apple_aea._decompress_segment(ord("z"), b"not-zlib", 64)
        with self.assertRaises(apple_aea.AeaError):
            apple_aea._decompress_segment(ord("x"), b"not-lzma", 64)
        with self.assertRaises(apple_aea.AeaError):
            apple_aea._decompress_segment(ord("4"), b"xxxx", 4)

    def test_apple_aea_interop_algorithms_multicluster_fcs_and_tamper(self) -> None:
        """Authoritative interop test against Apple's real /usr/bin/aea binary."""
        if not (Path("/usr/bin/aea").is_file() and apple_aea.has_python_aea_deps()):
            self.skipTest("Requires macOS /usr/bin/aea and cryptography package")
        from cryptography.hazmat.primitives import serialization
        from cryptography.hazmat.primitives.asymmetric import ec

        symkey = hashlib.sha256(b"opd2515-aea-interop-key").digest()
        priv = ec.generate_private_key(ec.SECP256R1())
        priv_pem = priv.private_bytes(
            serialization.Encoding.PEM,
            serialization.PrivateFormat.PKCS8,
            serialization.NoEncryption(),
        )
        pub_raw = priv.public_key().public_bytes(
            serialization.Encoding.X962,
            serialization.PublicFormat.UncompressedPoint,
        )
        enc, wrapped = apple_aea.hpke_p256_aes256gcm_seal_base(
            recipient_pubkey_uncompressed=pub_raw,
            plaintext=symkey,
        )
        fcs_resp = json.dumps({
            "enc-request": base64.b64encode(enc).decode("ascii"),
            "wrapped-key": base64.b64encode(wrapped).decode("ascii"),
        }).encode("utf-8")
        fcs_url = b"https://wkms-public.apple.com/fcs/test-key.pem"

        with tempfile.TemporaryDirectory(prefix="opd-aea-test-") as td:
            root = Path(td)
            key_file = root / "sym.key"
            key_file.write_bytes(symkey)
            fcs_url_file = root / "fcs_url.txt"
            fcs_url_file.write_bytes(fcs_url)
            fcs_resp_file = root / "fcs_resp.json"
            fcs_resp_file.write_bytes(fcs_resp)

            # 1. All supported compression modes + empty 0-byte archive + incompressible random payload
            payloads = [
                ("none", b"OPD2515_RAW_" * 6000),
                ("zlib", b"OPD2515_ZLIB_" * 6000),
                ("lzma", b"OPD2515_LZMA_" * 6000),
                ("lzfse", b"OPD2515_LZFSE_" * 6000),
                ("lzfse_incomp", os.urandom(70000)),
                ("empty", b""),
            ]
            for label, data in payloads:
                with self.subTest(case=label):
                    alg = "lzfse" if label.startswith("lzfse") else ("none" if label == "empty" else label)
                    src = root / f"{label}.bin"
                    aea = root / f"{label}.bin.aea"
                    out = root / f"{label}.dec"
                    src.write_bytes(data)
                    subprocess.run(
                        [
                            "/usr/bin/aea", "encrypt",
                            "-i", str(src), "-o", str(aea),
                            "-key", str(key_file),
                            "-a", alg, "-b", "64k",
                            "-auth-data-key", "com.apple.wkms.fcs-key-url",
                            "-auth-data", str(fcs_url_file),
                            "-auth-data-key", "com.apple.wkms.fcs-response",
                            "-auth-data", str(fcs_resp_file),
                        ],
                        check=True, capture_output=True,
                    )
                    rep = apple_aea.decrypt_aea_file(aea, out, key=symkey)
                    self.assertEqual(rep["raw_size"], len(data))
                    self.assertEqual(out.read_bytes(), data)

            # 2. End-to-end WKMS FCS HPKE fetch + build_shngroot.decrypt_aea_if_needed(backend="python")
            fcs_aea = root / "lzfse.bin.aea"
            fcs_plain = root / "lzfse.bin"
            fcs_plain.unlink()
            fake_opener = mock.MagicMock()
            fake_opener.open.return_value = _FakeHttpResponse(priv_pem, status=200)
            with mock.patch.object(apple_aea.urllib.request, "build_opener", return_value=fake_opener):
                dec_path = build_shngroot.decrypt_aea_if_needed(fcs_aea, backend="python", delete_aea=False)
                self.assertEqual(dec_path, fcs_plain)
                self.assertEqual(dec_path.read_bytes(), b"OPD2515_LZFSE_" * 6000)

            # 3. Tamper detection: root header HMAC, wrong key, truncated file -> fail closed, no .partial left
            tamper_src = (root / "none.bin.aea").read_bytes()
            tamper_path = root / "tampered.aea"
            tamper_out = root / "tampered.dec"

            bad_root = bytearray(tamper_src)
            bad_root[len(tamper_src) // 2] ^= 0x80
            tamper_path.write_bytes(bytes(bad_root))
            with self.assertRaises(apple_aea.AeaError):
                apple_aea.decrypt_aea_file(tamper_path, tamper_out, key=symkey)
            self.assertFalse(tamper_out.exists())
            self.assertFalse((root / "tampered.dec.partial").exists())

            with self.assertRaises(apple_aea.AeaError):
                apple_aea.decrypt_aea_file(root / "none.bin.aea", tamper_out, key=b"\x00" * 32)

            trunc_path = root / "trunc.aea"
            trunc_path.write_bytes(tamper_src[:-16])
            with self.assertRaises(apple_aea.AeaError):
                apple_aea.decrypt_aea_file(trunc_path, tamper_out, key=symkey)

            # Flip 1 byte in trailing Padmé padding -> MUST fail closed via AEA_PAK HMAC!
            pad_aea = root / "padded.bin.aea"
            subprocess.run(
                ["/usr/bin/aea", "encrypt", "-i", str(root / "none.bin"), "-o", str(pad_aea),
                 "-key", str(key_file), "-a", "none", "-b", "64k", "-padding", "adaptive"],
                check=True, capture_output=True,
            )
            pad_raw = bytearray(pad_aea.read_bytes())
            pad_raw[-1] ^= 0x01
            bad_pad = root / "bad_padded.bin.aea"
            bad_pad.write_bytes(bytes(pad_raw))
            with self.assertRaisesRegex(apple_aea.AeaError, "AEA_PAK"):
                apple_aea.decrypt_aea_file(bad_pad, tamper_out, key=symkey)

            # SSRF refusal on macOS `aea` backend MUST fail closed and NEVER fall back to `ipsw`!
            evil_url_file = root / "evil_url.txt"
            evil_url_file.write_bytes(b"https://evil.example.com/key.pem")
            evil_aea = root / "evil.dmg.aea"
            subprocess.run(
                [
                    "/usr/bin/aea", "encrypt", "-i", str(root / "none.bin"), "-o", str(evil_aea),
                    "-key", str(key_file), "-a", "none", "-b", "64k",
                    "-auth-data-key", "com.apple.wkms.fcs-key-url", "-auth-data", str(evil_url_file),
                    "-auth-data-key", "com.apple.wkms.fcs-response", "-auth-data", str(fcs_resp_file),
                ],
                check=True, capture_output=True,
            )
            with mock.patch.object(build_shngroot.subprocess, "run") as mock_sub:
                with self.assertRaisesRegex(build_shngroot.BuildError, "Refusing non-Apple"):
                    build_shngroot.decrypt_aea_if_needed(evil_aea, backend="aea", delete_aea=False)
                mock_sub.assert_not_called()

            # Verify macOS uses in-process libcompression.dylib (not per-segment subprocess fork!)
            if sys.platform == "darwin":
                self.assertEqual(apple_aea._get_lzfse_decoder()._mode, "darwin_libcompression")

            # 4. Multi-cluster archive (> 256 segments at 64 KiB = 16+ MiB -> 2 clusters)
            mc_data = bytes([(i * 29) & 0xFF for i in range(65536 * 258 + 321)])
            mc_src = root / "mc.bin"
            mc_aea = root / "mc.bin.aea"
            mc_out = root / "mc.dec"
            mc_src.write_bytes(mc_data)
            subprocess.run(
                ["/usr/bin/aea", "encrypt", "-i", str(mc_src), "-o", str(mc_aea),
                 "-key", str(key_file), "-a", "none", "-b", "64k"],
                check=True, capture_output=True,
            )
            mc_rep = apple_aea.decrypt_aea_file(mc_aea, mc_out, key=symkey)
            self.assertGreaterEqual(mc_rep["clusters"], 2)
            self.assertEqual(mc_out.read_bytes(), mc_data)

    def test_build_shngroot_auto_backend_prefers_python_when_ipsw_missing(self) -> None:
        if not (apple_aea.has_python_aea_deps() and apple_aea.has_lzfse_decoder()):
            self.skipTest("Requires cryptography and LZFSE decoder")
        with mock.patch.object(build_shngroot.platform, "system", return_value="Linux"), \
             mock.patch.object(build_shngroot.shutil, "which", return_value=None):
            self.assertEqual(build_shngroot.resolve_aea_backend("auto"), "python")
            self.assertEqual(build_shngroot.resolve_aea_backend("python"), "python")

    def test_decode_key_arg_fails_closed_on_empty_or_conflicting_inputs(self) -> None:
        self.assertIsNone(apple_aea._decode_key_arg(None, None))
        with self.assertRaisesRegex(apple_aea.AeaError, "Empty"):
            apple_aea._decode_key_arg("", None)
        with self.assertRaisesRegex(apple_aea.AeaError, "Empty"):
            apple_aea._decode_key_arg("   \n", None)
        with tempfile.TemporaryDirectory() as td:
            empty_f = Path(td) / "empty.key"
            empty_f.write_text("", encoding="utf-8")
            ws_f = Path(td) / "ws.key"
            ws_f.write_text("   \n\t ", encoding="utf-8")
            with self.assertRaisesRegex(apple_aea.AeaError, "empty"):
                apple_aea._decode_key_arg(None, empty_f)
            with self.assertRaisesRegex(apple_aea.AeaError, "empty"):
                apple_aea._decode_key_arg(None, ws_f)
            with self.assertRaisesRegex(apple_aea.AeaError, "both"):
                apple_aea._decode_key_arg("hex:" + "11" * 32, empty_f)
            with self.assertRaises(apple_aea.AeaError):
                apple_aea.read_aea_prologue(Path(td) / "missing.aea")


if __name__ == "__main__":
    unittest.main()
