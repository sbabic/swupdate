#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Michael Glembotzki <Michael.Glembotzki@iris-sensing.com>
"""Exercise signed AES-CBC installation, metadata, I/O failures and recovery.

Requires OpenSSL, CMS, ENCRYPTED_IMAGES, LIBCONFIG, RAW and tools/swupdate-client. Pass
--encrypt-description for builds with ENCRYPTED_SW_DESCRIPTION, and
--hardware-check for builds with HW_COMPATIBILITY. Pass --gzip and --zstd for
the corresponding decompressors (zstd fixtures also require the zstd CLI).
Pass --shellscripts when SHELLSCRIPTHANDLER is enabled.
Test keys and certificates are generated locally; installations use private
temporary directories. File writes are real, including during IPC streaming.

Usage: test_signed_encryption.py /path/to/swupdate [options] [unittest arguments]
"""

import contextlib
import gzip
import hashlib
import itertools
import json
import os
from pathlib import Path
import signal
import shlex
import subprocess
import sys
import tempfile
import time
import unittest


if len(sys.argv) < 2:
    sys.exit(__doc__)
SWUPDATE = str(Path(sys.argv.pop(1)).resolve())
CLIENT = str(Path(SWUPDATE).parent / "tools" / "swupdate-client")
ENCRYPT_DESCRIPTION = "--encrypt-description" in sys.argv
HARDWARE_CHECK = "--hardware-check" in sys.argv
GZIP = "--gzip" in sys.argv
ZSTD = "--zstd" in sys.argv
SHELLSCRIPTS = "--shellscripts" in sys.argv
for option in ("--encrypt-description", "--hardware-check", "--gzip", "--zstd", "--shellscripts"):
    if option in sys.argv:
        sys.argv.remove(option)

BLOCK_SIZE = 16
BOUNDARY = 16 * 1024
DEFAULT_KEY = bytes(range(32)).hex()
DEFAULT_IV = bytes(range(16, 32)).hex()


def openssl(*arguments, data=None):
    return subprocess.run(
        ["openssl", *map(str, arguments)], input=data,
        stdout=subprocess.PIPE, stderr=subprocess.PIPE, check=True, timeout=30,
    ).stdout


class SignedEncryptionTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        temporary = tempfile.TemporaryDirectory(prefix="swupdate-crypt-signing-")
        cls.addClassCleanup(temporary.cleanup)
        cls.signing_key = Path(temporary.name) / "key.pem"
        cls.certificate = Path(temporary.name) / "certificate.pem"
        openssl(
            "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "2",
            "-subj", "/CN=SWUpdate signed encryption tests",
            "-addext", "basicConstraints=critical,CA:TRUE",
            "-addext", "keyUsage=critical,digitalSignature,keyCertSign",
            "-addext", "extendedKeyUsage=emailProtection",
            "-keyout", cls.signing_key, "-out", cls.certificate,
        )

    def make_swu(self, root, payload_size, key_bits, description_size, *,
                 payload_encrypted=True, encrypted_flag=True, modes=("copied", "streamed"),
                 iv_in_description=False):
        # Fixed test material only; never use these keys for real updates.
        key = bytes(range(key_bits // 8)).hex()
        default_iv = bytes(range(16, 32)).hex()
        # A distinct image IV makes silently ignoring the override observable.
        iv = bytes(range(32, 48)).hex() if iv_in_description else default_iv
        payload = (bytes(range(256)) * (payload_size // 256 + 1))[:payload_size]
        stored = payload
        if payload_encrypted:
            stored = openssl("enc", f"-aes-{key_bits}-cbc", "-K", key, "-iv", iv, data=payload)
            self.assertEqual(len(stored), (payload_size // BLOCK_SIZE + 1) * BLOCK_SIZE)
        (root / "aes.key").write_text(f"{key} {default_iv}\n")
        # Hash the actual archive bytes so a flag mismatch is tested independently
        # of signature or hash validation.
        digest = hashlib.sha256(stored).hexdigest()
        encryption = "" if encrypted_flag is None else f'encrypted = {str(encrypted_flag).lower()}; '
        iv_attribute = f'ivt = "{iv}"; ' if iv_in_description else ""
        artifacts = []
        entries = ["sw-description", "sw-description.sig"]
        for mode in modes:
            name = f"{mode}.enc"
            (root / name).write_bytes(stored)
            entries.append(name)
            artifacts.append(
                '{ filename = "' + name + '"; '
                + f'path = {json.dumps(str(root / (mode + ".out")))}; '
                + f'sha256 = "{digest}"; ' + encryption + iv_attribute
                + f'installed-directly = {str(mode == "streamed").lower()}; }}'
            )
        description = (
            'software = { version = "1.0"; hardware-compatibility = [ "1.0" ]; '
            + 'files: ( ' + ", ".join(artifacts) + ' ); };\n'
        ).encode()
        if description_size is not None:
            self.assertLessEqual(len(description), description_size)
            description += b" " * (description_size - len(description))
            self.assertEqual(len(description), description_size)
        return self.pack_update(root, description, entries[2:], key=key, iv=default_iv), payload, stored

    def pack_update(self, root, description, names, *, key=DEFAULT_KEY, iv=DEFAULT_IV,
                    signature="valid", encrypt_description=None):
        desc_path = root / "sw-description"
        desc_path.write_bytes(description)
        # SWUpdate verifies the decrypted description, so sign its plaintext.
        openssl(
            "cms", "-sign", "-binary", "-md", "sha256", "-nosmimecap",
            "-signer", self.certificate, "-inkey", self.signing_key,
            "-outform", "DER", "-in", desc_path,
            "-out", root / "sw-description.sig",
        )
        if signature == "invalid":
            (root / "sw-description.sig").write_bytes(b"not a CMS signature")
        elif signature == "mismatched":
            description = description.replace(b'version = "1.0"', b'version = "1.1"', 1)
            desc_path.write_bytes(description)
        elif signature == "untrusted":
            other_key, other_cert = root / "other.key", root / "other.cert"
            openssl("req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "2",
                    "-subj", "/CN=Untrusted test signer", "-keyout", other_key, "-out", other_cert)
            openssl("cms", "-sign", "-binary", "-md", "sha256", "-nosmimecap",
                    "-signer", other_cert, "-inkey", other_key, "-outform", "DER",
                    "-in", desc_path, "-out", root / "sw-description.sig")
        if ENCRYPT_DESCRIPTION if encrypt_description is None else encrypt_description:
            # The description is read before per-image IV overrides are parsed.
            desc_path.write_bytes(openssl(
                "enc", f"-aes-{len(key) * 4}-cbc", "-K", key, "-iv", iv, data=description,
            ))
        entries = ["sw-description"]
        if signature != "missing":
            entries.append("sw-description.sig")
        entries.extend(names)
        archive = root / "image.swu"
        with archive.open("wb") as output:
            subprocess.run(
                ["cpio", "-o", "-H", "crc"], cwd=root,
                input=("\n".join(entries) + "\n").encode(),
                stdout=output, stderr=subprocess.PIPE, check=True, timeout=10,
            )
        return archive

    def make_update(self, root, artifacts=None, *, signature="valid", encrypt_description=None):
        """Build signed fixtures with independently configurable artifact metadata."""
        artifacts = artifacts if artifacts is not None else [{}]
        (root / "aes.key").write_text(f"{DEFAULT_KEY} {DEFAULT_IV}\n")
        entries, expected = [], {}
        descriptions = {"files": [], "images": [], "scripts": []}

        def literal(value):
            if isinstance(value, dict):
                return "{ " + " ".join(f"{key} = {literal(item)};" for key, item in value.items()) + " }"
            return json.dumps(value)

        for index, artifact in enumerate(artifacts):
            name = artifact.get("name", f"payload-{index}.enc")
            payload = artifact.get("payload", bytes(range(256)) * 65 + b"end")
            key = artifact.get("key", DEFAULT_KEY)
            iv = artifact.get("iv", DEFAULT_IV)
            stored = payload
            compression = artifact.get("compression")
            if compression == "zlib":
                stored = gzip.compress(stored, mtime=0)
            elif compression == "zstd":
                stored = subprocess.run(["zstd", "-q", "-c"], input=stored,
                                        capture_output=True, check=True, timeout=10).stdout
            if artifact.get("encrypted", True):
                stored = openssl("enc", f"-aes-{len(key) * 4}-cbc", "-K", key, "-iv", iv, data=stored)
            (root / name).write_bytes(stored)
            destination = root / artifact.get("destination", f"payload-{index}.out")
            section = artifact.get("section", "files")
            if section != "scripts":
                expected[destination] = payload
            fields = {
                "filename": name, "path": str(destination), "encrypted": artifact.get("encrypted", True),
                "sha256": hashlib.sha256(stored).hexdigest(),
                "installed-directly": artifact.get("direct", True),
            }
            if compression:
                fields["compressed"] = compression
            if artifact.get("atomic"):
                fields["properties"] = {"atomic-install": "true"}
            if section == "images":
                del fields["path"]
                fields.update(type="raw", device=str(destination))
            elif section == "scripts":
                del fields["path"]
                fields.update(type="shellscript")
                fields["installed-directly"] = False
            fields.update(artifact.get("attributes", {}))
            descriptions[section].append("{ " + " ".join(
                f"{name} = {literal(value)};" for name, value in fields.items() if value is not None
            ) + " }")
            entries.append(name)
        description = ('software = { version = "1.0"; hardware-compatibility = [ "1.0" ]; '
                       + " ".join(section + ": ( " + ", ".join(items) + " );"
                                  for section, items in descriptions.items() if items) + ' };\n').encode()
        return self.pack_update(root, description, entries, signature=signature,
                                encrypt_description=encrypt_description), expected

    @contextlib.contextmanager
    def running_server(self, root, *, save_stream=False, keyfile="aes.key", dry_run=False,
                       startup_failure=False, description_limit=None, tmpdir=None,
                       output_path=None, extra_env=None, script_timeout=None, stream_timeout=None):
        runtime = root / "runtime"
        runtime.mkdir(mode=0o700, exist_ok=True)
        # A previous test may have killed the daemon before it removed sockets.
        for name in ("sockinstctrl", "swupdateprog"):
            (runtime / name).unlink(missing_ok=True)
        config = root / "swupdate.cfg"
        setting = f"sw-description-max-size = {description_limit};" if description_limit is not None else ""
        if script_timeout is not None:
            setting += f"script-timeout = {script_timeout};"
        if stream_timeout is not None:
            setting += f"stream-timeout = {stream_timeout};"
        config.write_text(f"globals: {{ {setting} }};\n")
        env = os.environ.copy()
        env.update(TMPDIR=str(tmpdir or runtime), RUNTIME_DIRECTORY=str(runtime))
        env["LD_LIBRARY_PATH"] = os.pathsep.join(filter(None, (
            str(Path(SWUPDATE).parent), env.get("LD_LIBRARY_PATH"),
        )))
        env.update(extra_env or {})
        command = [SWUPDATE, "-f", str(config), "-B", "none", "-M", "-m", "-v",
                   "-k", str(self.certificate), "--digest-provider", "opensslCMS",
                   "--hash-provider", "opensslSHA256", "--decrypt-provider", "opensslAES"]
        if keyfile is not None:
            command.extend(["-K", str(root / keyfile)])
        if save_stream or output_path is not None:
            command.extend(["-o", str(output_path or root / "saved.swu")])
        if dry_run:
            command.append("-n")
        if HARDWARE_CHECK:
            command.extend(["-H", "test:1.0"])
        log_path = root / "swupdate.log"
        with log_path.open("wb") as log, subprocess.Popen(
            command, env=env, stdout=log, stderr=subprocess.STDOUT, start_new_session=True,
        ) as process:
            try:
                session = dict(process=process, log=log_path, env=env, root=root)
                if startup_failure:
                    process.wait(timeout=10)
                    self.assertNotEqual(process.returncode, 0, log_path.read_text(errors="replace"))
                else:
                    deadline = time.monotonic() + 10
                    while not (runtime / "sockinstctrl").exists():
                        if process.poll() is not None or time.monotonic() >= deadline:
                            self.fail("SWUpdate did not start:\n" + log_path.read_text(errors="replace"))
                        time.sleep(0.05)
                yield session
            finally:
                try:
                    os.killpg(process.pid, signal.SIGTERM)
                except ProcessLookupError:
                    pass
                try:
                    process.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    os.killpg(process.pid, signal.SIGKILL)
                    process.wait(timeout=5)

    def upload_update(self, session, archive, *, dry_run=False, fragmented=False):
        start = session["log"].stat().st_size
        command = [CLIENT, *(["-d"] if dry_run else []), "-" if fragmented else str(archive)]
        if not fragmented:
            result = subprocess.run(command, env=session["env"], capture_output=True, text=True, timeout=30)
        else:
            output_path = session["root"] / "client.log"
            with output_path.open("wb") as output, subprocess.Popen(
                command, env=session["env"], stdin=subprocess.PIPE, stdout=output, stderr=subprocess.STDOUT,
            ) as client:
                try:
                    data = archive.read_bytes()
                    offset = 0
                    for size in itertools.cycle((1, 7, 15, 16, 17, 109, 4093)):
                        if offset >= len(data):
                            break
                        client.stdin.write(data[offset:offset + size])
                        client.stdin.flush()
                        offset += size
                        time.sleep(0.002)
                    client.stdin.close()
                    client.wait(timeout=30)
                finally:
                    if client.poll() is None:
                        client.kill()
                        client.wait(timeout=5)
                result = subprocess.CompletedProcess(command, client.returncode,
                                                     output_path.read_text(errors="replace"), "")
        log = session["log"].read_bytes()[start:].decode(errors="replace")
        return result, log

    def assert_uploaded(self, session, archive, expected, **options):
        result, log = self.upload_update(session, archive, **options)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr + log)
        for destination, payload in expected.items():
            self.assertEqual(destination.read_bytes(), payload, log)
        self.assertIsNone(session["process"].poll(), log)
        return log

    def assert_rejected(self, session, archive, *, message=None):
        result, log = self.upload_update(session, archive)
        diagnostics = result.stdout + result.stderr + log
        self.assertNotEqual(result.returncode, 0, diagnostics)
        if message is not None:
            self.assertIn(message, log, diagnostics)
        self.assertIsNone(session["process"].poll(), diagnostics)
        return log

    def wait_for_log(self, session, message, start=0):
        deadline = time.monotonic() + 10
        while time.monotonic() < deadline:
            log = session["log"].read_bytes()[start:].decode(errors="replace")
            if message in log:
                return log
            if session["process"].poll() is not None:
                break
            time.sleep(0.02)
        self.fail(f"Expected {message!r} in installer log:\n{log}")

    @contextlib.contextmanager
    def streaming_client(self, session):
        with (session["root"] / "stream-client.log").open("wb") as output, subprocess.Popen(
            [CLIENT, "-"], env=session["env"], stdin=subprocess.PIPE,
            stdout=output, stderr=subprocess.STDOUT,
        ) as client:
            try:
                yield client
            finally:
                if client.poll() is None:
                    client.kill()
                client.wait(timeout=5)
                client.stdin.close()

    def archive_entries(self, archive):
        """Find fixture entry boundaries in the newc archive produced by cpio."""
        data, offset, entries = archive.read_bytes(), 0, {}
        while offset + 110 <= len(data):
            header = data[offset:offset + 110]
            self.assertEqual(header[:6], b"070702")
            size, namesize = int(header[54:62], 16), int(header[94:102], 16)
            name = data[offset + 110:offset + 110 + namesize - 1].decode()
            start = (offset + 110 + namesize + 3) & ~3
            entries[name] = (start, size)
            if name == "TRAILER!!!":
                break
            offset = (start + size + 3) & ~3
        return entries

    def assert_install(self, payload_size, description_size=None, *,
                       payload_encrypted=True, encrypted_flag=True,
                       modes=("copied", "streamed"), expect_success=True, save_stream=True):
        for key_bits, iv_in_description in itertools.product((128, 192, 256), (False, True)):
            with self.subTest(key_bits=key_bits, payload_size=payload_size,
                              description_size=description_size, modes=modes,
                              payload_encrypted=payload_encrypted, encrypted_flag=encrypted_flag,
                              iv_source="sw-description" if iv_in_description else "default",
                              save_stream=save_stream):
                with tempfile.TemporaryDirectory(prefix="swupdate-crypt-") as temporary:
                    root = Path(temporary)
                    archive, payload, stored = self.make_swu(
                        root, payload_size, key_bits, description_size,
                        payload_encrypted=payload_encrypted, encrypted_flag=encrypted_flag, modes=modes,
                        iv_in_description=iv_in_description,
                    )
                    with self.running_server(root, save_stream=save_stream) as session:
                        result, log = self.upload_update(session, archive)
                        diagnostics = result.stdout + result.stderr + log
                        if expect_success:
                            self.assertEqual(result.returncode, 0, diagnostics)
                            expected = payload if encrypted_flag else stored
                            for mode in modes:
                                self.assertEqual((root / f"{mode}.out").read_bytes(), expected)
                        else:
                            self.assertNotEqual(result.returncode, 0, diagnostics)
                            self.assertIn("Error copying extracted file", log, diagnostics)
                            for mode in modes:
                                self.assertIn(f"Installing file {mode}.enc", log, diagnostics)
                                destination = root / f"{mode}.out"
                                if destination.exists():
                                    self.assertNotEqual(destination.read_bytes(), payload, diagnostics)
                        if save_stream:
                            self.assertEqual((root / "saved.swu").read_bytes(), archive.read_bytes())
                        else:
                            self.assertFalse((root / "saved.swu").exists())

    def assert_flag_mismatch(self, *, payload_encrypted, encrypted_flag, expect_success):
        for size in (BOUNDARY - 1, BOUNDARY, BOUNDARY + 1):
            for mode in ("copied", "streamed"):
                # Isolate each installation path: a streamed failure otherwise
                # aborts the update before the copied artifact is installed.
                self.assert_install(
                    size, payload_encrypted=payload_encrypted, encrypted_flag=encrypted_flag,
                    modes=(mode,), expect_success=expect_success,
                )

    def test_install_without_saving_archive(self):
        self.assert_install(BOUNDARY + 1, save_stream=False)

    def assert_compressed_encrypted(self, compression):
        sizes = (0, 1, 15, 16, 17, BOUNDARY - 1, BOUNDARY, BOUNDARY + 1, 1024 * 1024 + 17)
        with tempfile.TemporaryDirectory(prefix="swupdate-crypt-") as temporary:
            root = Path(temporary)
            self.make_update(root)
            with self.running_server(root) as session:
                for size in sizes:
                    with self.subTest(compression=compression, size=size):
                        payload = (bytes(range(256)) * (size // 256 + 1))[:size]
                        archive, expected = self.make_update(root, [
                            {"payload": payload, "direct": False, "compression": compression},
                            {"payload": payload, "direct": True, "compression": compression},
                        ])
                        self.assert_uploaded(session, archive, expected)

    def test_payload_ciphertext_below_16k(self):
        self.assert_install(BOUNDARY - BLOCK_SIZE - 1)

    def test_payload_below_16k(self):
        self.assert_install(BOUNDARY - 1)

    def test_payload_exactly_16k(self):
        self.assert_install(BOUNDARY)

    def test_payload_above_16k(self):
        self.assert_install(BOUNDARY + 1)

    def test_description_ciphertext_below_16k(self):
        self.assert_install(257, BOUNDARY - BLOCK_SIZE - 1)

    def test_description_below_16k(self):
        self.assert_install(257, BOUNDARY - 1)

    def test_description_exactly_16k(self):
        self.assert_install(257, BOUNDARY)

    def test_description_above_16k(self):
        self.assert_install(257, BOUNDARY + 1)

    def test_encrypted_payload_without_encrypted_flag(self):
        # No flag means a raw copy; SWUpdate does not autodetect encryption.
        self.assert_flag_mismatch(payload_encrypted=True, encrypted_flag=None, expect_success=True)

    def test_encrypted_payload_with_encrypted_false(self):
        self.assert_flag_mismatch(payload_encrypted=True, encrypted_flag=False, expect_success=True)

    def test_plaintext_payload_with_encrypted_true(self):
        # Fixed payload/key/IV fixtures exercise rejected aligned and unaligned
        # input without relying on randomized test data.
        self.assert_flag_mismatch(payload_encrypted=False, encrypted_flag=True, expect_success=False)

    def test_plaintext_payload_without_encrypted_flag(self):
        self.assert_install(257, payload_encrypted=False, encrypted_flag=None)

    def test_fragmented_upload_without_saving_archive(self):
        with tempfile.TemporaryDirectory(prefix="swupdate-crypt-") as temporary:
            root = Path(temporary)
            archive, expected = self.make_update(root, [{"direct": False}, {"direct": True}])
            with self.running_server(root) as session:
                self.assert_uploaded(session, archive, expected, fragmented=True)
            self.assertFalse((root / "saved.swu").exists())

    def test_signature_rejected_before_destination_is_opened(self):
        for signature, save_stream in itertools.product(
            ("missing", "invalid", "mismatched", "untrusted"), (False, True),
        ):
            with self.subTest(signature=signature, save_stream=save_stream):
                with tempfile.TemporaryDirectory(prefix="swupdate-crypt-") as temporary:
                    root = Path(temporary)
                    archive, expected = self.make_update(
                        root, [{"direct": False}, {"direct": True}], signature=signature,
                    )
                    for destination in expected:
                        destination.write_bytes(b"previous firmware")
                    with self.running_server(root, save_stream=save_stream) as session:
                        result, log = self.upload_update(session, archive)
                        self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr + log)
                        self.assertNotIn("Installing file ", log)
                        for destination in expected:
                            self.assertEqual(destination.read_bytes(), b"previous firmware")
                        archive, expected = self.make_update(root)
                        self.assert_uploaded(session, archive, expected)

    def test_hash_rejection_preserves_atomic_destination_and_recovers(self):
        for direct, hash_kind in itertools.product((False, True), ("missing", "wrong", "plaintext")):
            with self.subTest(direct=direct, hash=hash_kind):
                with tempfile.TemporaryDirectory(prefix="swupdate-crypt-") as temporary:
                    root = Path(temporary)
                    payload = b"hash contract test\x00" * 1024
                    digest = {"missing": None, "wrong": "a5" * 32,
                              "plaintext": hashlib.sha256(payload).hexdigest()}[hash_kind]
                    archive, expected = self.make_update(root, [{
                        "payload": payload, "direct": direct, "atomic": True,
                        "attributes": {"sha256": digest},
                    }])
                    destination = next(iter(expected))
                    destination.write_bytes(b"previous firmware")
                    with self.running_server(root) as session:
                        self.assert_rejected(session, archive)
                        self.assertEqual(destination.read_bytes(), b"previous firmware")
                        self.assertFalse(Path(str(destination) + ".tmp").exists())
                        archive, expected = self.make_update(root, [{"payload": payload, "direct": direct}])
                        self.assert_uploaded(session, archive, expected)

    def test_invalid_key_files_rejected_at_startup(self):
        cases = {
            "absent": None, "empty": "", "only-key": DEFAULT_KEY,
            "short-key": "0011 " + DEFAULT_IV,
            "short-iv": DEFAULT_KEY + " 0011",
            "nonhex-key": "z" + DEFAULT_KEY[1:] + " " + DEFAULT_IV,
            "nonhex-iv": DEFAULT_KEY + " z" + DEFAULT_IV[1:],
        }
        for name, content in cases.items():
            with self.subTest(keyfile=name):
                with tempfile.TemporaryDirectory(prefix="swupdate-crypt-") as temporary:
                    root = Path(temporary)
                    _, expected = self.make_update(root)
                    keyfile = root / "invalid.key"
                    if content is not None:
                        keyfile.write_text(content)
                    with self.running_server(root, keyfile=keyfile.name, startup_failure=True) as session:
                        log = session["log"].read_text(errors="replace")
                        self.assertIn("valid AES key", log)
                        self.assertNotIn("Installing file ", log)
                        for destination in expected:
                            self.assertFalse(destination.exists())

    def test_missing_and_wrong_default_key_reject_update(self):
        for key_kind in ("missing", "wrong"):
            with self.subTest(key=key_kind):
                with tempfile.TemporaryDirectory(prefix="swupdate-crypt-") as temporary:
                    root = Path(temporary)
                    archive, expected = self.make_update(root, [{"atomic": True}])
                    destination = next(iter(expected))
                    destination.write_bytes(b"previous firmware")
                    (root / "wrong.key").write_text(f'{"55" * 32} {DEFAULT_IV}\n')
                    with self.running_server(root, keyfile=None if key_kind == "missing" else "wrong.key") as session:
                        self.assert_rejected(session, archive)
                        self.assertEqual(destination.read_bytes(), b"previous firmware")
                        self.assertFalse(Path(str(destination) + ".tmp").exists())

    def test_invalid_image_key_and_iv_metadata(self):
        for direct, attribute, value in itertools.product(
            (False, True), ("ivt", "aes-key"), ("short", "odd", "nonhex"),
        ):
            # Wrong lengths are dropped by the parser, using the default;
            # correctly sized non-hex values reach and fail decryption setup.
            length = 32 if attribute == "ivt" else 64
            text = {"short": "ab", "odd": "a" * (length - 1), "nonhex": "z" * length}[value]
            with self.subTest(direct=direct, attribute=attribute, value=value):
                with tempfile.TemporaryDirectory(prefix="swupdate-crypt-") as temporary:
                    root = Path(temporary)
                    archive, expected = self.make_update(root, [{
                        "direct": direct, "atomic": True, "attributes": {attribute: text},
                    }])
                    destination = next(iter(expected))
                    with self.running_server(root) as session:
                        if value == "nonhex":
                            destination.write_bytes(b"previous firmware")
                            self.assert_rejected(session, archive, message="Invalid image")
                            self.assertEqual(destination.read_bytes(), b"previous firmware")
                            self.assertFalse(Path(str(destination) + ".tmp").exists())
                        else:
                            log = self.assert_uploaded(session, archive, expected)
                            self.assertIn(f"Invalid {attribute} length", log)

    def test_truncated_uploads_rejected_and_server_recovers(self):
        for direct, save_stream in itertools.product((False, True), (False, True)):
            for entry in ("header", "sw-description", "sw-description.sig", "payload-0.enc"):
                with self.subTest(direct=direct, save_stream=save_stream, entry=entry):
                    with tempfile.TemporaryDirectory(prefix="swupdate-crypt-") as temporary:
                        root = Path(temporary)
                        archive, expected = self.make_update(root, [{"direct": direct, "atomic": True}])
                        entries = self.archive_entries(archive)
                        cutoff = 50 if entry == "header" else entries[entry][0] + entries[entry][1] // 2
                        truncated = root / "truncated.swu"
                        truncated.write_bytes(archive.read_bytes()[:cutoff])
                        destination = next(iter(expected))
                        destination.write_bytes(b"previous firmware")
                        with self.running_server(root, save_stream=save_stream) as session:
                            self.assert_rejected(session, truncated)
                            self.assertEqual(destination.read_bytes(), b"previous firmware")
                            self.assertFalse(Path(str(destination) + ".tmp").exists())
                            self.assert_uploaded(session, archive, expected)

    def test_disconnected_upload_cleans_up_and_recovers(self):
        with tempfile.TemporaryDirectory(prefix="swupdate-crypt-") as temporary:
            root = Path(temporary)
            archive, expected = self.make_update(root, [{"atomic": True}])
            destination = next(iter(expected))
            destination.write_bytes(b"previous firmware")
            start, _ = self.archive_entries(archive)["payload-0.enc"]
            with self.running_server(root) as session:
                log_start = session["log"].stat().st_size
                with (root / "aborted-client.log").open("wb") as output, subprocess.Popen(
                    [CLIENT, "-"], env=session["env"], stdin=subprocess.PIPE,
                    stdout=output, stderr=subprocess.STDOUT,
                ) as client:
                    try:
                        client.stdin.write(archive.read_bytes()[:start + 1024])
                        client.stdin.flush()
                        self.wait_for_log(session, "Installing file payload-0.enc", log_start)
                    finally:
                        client.kill()
                        client.wait(timeout=5)
                log = self.wait_for_log(session, "Waiting for requests...", log_start)
                self.assertIn("Error copying extracted file", log)
                self.assertEqual(destination.read_bytes(), b"previous firmware")
                self.assertFalse(Path(str(destination) + ".tmp").exists())
                self.assert_uploaded(session, archive, expected)

    def test_mixed_image_keys_ivs_and_plaintext(self):
        key128, key192 = "a1" * 16, "b2" * 24
        iv128, iv192 = "c3" * 16, "d4" * 16
        specs = [
            {"payload": b"AES-128 image\x00" * 1400, "direct": False, "key": key128, "iv": iv128,
             "attributes": {"aes-key": key128, "ivt": iv128}},
            {"payload": b"plaintext image\xff" * 1100, "encrypted": False},
            {"payload": b"AES-192 image\x01" * 1200, "key": key192, "iv": iv192,
             "attributes": {"aes-key": key192, "ivt": iv192}},
            {"payload": b"default AES-256 image\x02" * 1300, "direct": False},
        ]
        with tempfile.TemporaryDirectory(prefix="swupdate-crypt-") as temporary:
            root = Path(temporary)
            archive, expected = self.make_update(root, specs)
            with self.running_server(root) as session:
                self.assert_uploaded(session, archive, expected)
                # Reverse order in the next request to catch retained key/IV state.
                archive, expected = self.make_update(root, list(reversed(specs)))
                self.assert_uploaded(session, archive, expected)

    @unittest.skipUnless(GZIP, "build without gzip support (pass --gzip when enabled)")
    def test_gzip_encrypted_installation(self):
        self.assert_compressed_encrypted("zlib")

    @unittest.skipUnless(ZSTD, "build without zstd support (pass --zstd when enabled)")
    def test_zstd_encrypted_installation(self):
        self.assert_compressed_encrypted("zstd")

    def test_dry_run_and_failure_then_real_install(self):
        for direct in (False, True):
            with self.subTest(direct=direct):
                with tempfile.TemporaryDirectory(prefix="swupdate-crypt-") as temporary:
                    root = Path(temporary)
                    archive, expected = self.make_update(root, [{"direct": direct, "atomic": True}])
                    destination = next(iter(expected))
                    destination.write_bytes(b"previous firmware")
                    with self.running_server(root) as session:
                        result, log = self.upload_update(session, archive, dry_run=True)
                        self.assertEqual(result.returncode, 0, result.stdout + result.stderr + log)
                        self.assertEqual(destination.read_bytes(), b"previous firmware")
                        self.assertFalse(Path(str(destination) + ".tmp").exists())
                        archive, _ = self.make_update(root, [{
                            "direct": direct, "atomic": True, "attributes": {"sha256": "a5" * 32},
                        }])
                        result, log = self.upload_update(session, archive, dry_run=True)
                        self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr + log)
                        self.assertEqual(destination.read_bytes(), b"previous firmware")
                        archive, expected = self.make_update(root, [{"direct": direct, "atomic": True}])
                        self.assert_uploaded(session, archive, expected)

    def test_server_dry_run_preserves_destinations(self):
        with tempfile.TemporaryDirectory(prefix="swupdate-crypt-") as temporary:
            root = Path(temporary)
            archive, expected = self.make_update(root, [{"direct": False}, {"direct": True}])
            for destination in expected:
                destination.write_bytes(b"previous firmware")
            with self.running_server(root, dry_run=True) as session:
                result, log = self.upload_update(session, archive)
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr + log)
                for destination in expected:
                    self.assertEqual(destination.read_bytes(), b"previous firmware")

    def test_small_payloads_and_multiple_buffers(self):
        sizes = (0, 1, 15, 16, 17, 1024 * 1024 + 17)
        with tempfile.TemporaryDirectory(prefix="swupdate-crypt-") as temporary:
            root = Path(temporary)
            self.make_update(root)
            with self.running_server(root) as session:
                for size in sizes:
                    with self.subTest(size=size):
                        payload = (bytes(range(256)) * (size // 256 + 1))[:size]
                        archive, expected = self.make_update(root, [
                            {"payload": payload, "direct": False}, {"payload": payload, "direct": True},
                        ])
                        self.assert_uploaded(session, archive, expected)

    def test_description_encryption_mode_mismatch(self):
        for save_stream in (False, True):
            with self.subTest(save_stream=save_stream):
                with tempfile.TemporaryDirectory(prefix="swupdate-crypt-") as temporary:
                    root = Path(temporary)
                    archive, expected = self.make_update(root, encrypt_description=not ENCRYPT_DESCRIPTION)
                    for destination in expected:
                        destination.write_bytes(b"previous firmware")
                    with self.running_server(root, save_stream=save_stream) as session:
                        log = self.assert_rejected(session, archive)
                        self.assertNotIn("Installing file ", log)
                        for destination in expected:
                            self.assertEqual(destination.read_bytes(), b"previous firmware")
                        archive, expected = self.make_update(root)
                        self.assert_uploaded(session, archive, expected)

    def test_partial_multi_artifact_failure_and_retry(self):
        for direct in (False, True):
            with self.subTest(direct=direct), tempfile.TemporaryDirectory(prefix="swupdate-partial-") as temporary:
                root = Path(temporary)
                specs = [{"payload": bytes([index]) * (BOUNDARY + index),
                          "direct": direct, "atomic": True} for index in range(3)]
                # The hash remains valid: fail at the second installation, after caching.
                specs[1]["attributes"] = {"ivt": "z" * 32}
                archive, expected = self.make_update(root, specs)
                targets = list(expected)
                for target in targets:
                    target.write_bytes(b"previous firmware")
                with self.running_server(root) as session:
                    self.assert_rejected(session, archive)
                    self.assertEqual(targets[0].read_bytes(), expected[targets[0]])
                    for target in targets[1:]:
                        self.assertEqual(target.read_bytes(), b"previous firmware")
                    self.assertFalse(any(root.glob("*.tmp")))
                    del specs[1]["attributes"]
                    archive, expected = self.make_update(root, specs)
                    self.assert_uploaded(session, archive, expected)

    def test_configured_description_and_signature_size_limits(self):
        # The limit applies to stored CPIO bytes, including AES padding, and is exclusive.
        for save_stream, entry, padding in itertools.product(
                (False, True), ("sw-description", "sw-description.sig"), (-1, 0, 1)):
            for description_size in ((4095, 4096, 4097) if entry == "sw-description" else (None,)):
                with self.subTest(save_stream=save_stream, entry=entry, padding=padding,
                                  description_size=description_size):
                    with tempfile.TemporaryDirectory(prefix="swupdate-limits-") as temporary:
                        root = Path(temporary)
                        archive, payload, _ = self.make_swu(root, 257, 256, description_size,
                                                            modes=("copied",))
                        target = root / "copied.out"
                        target.write_bytes(b"previous firmware")
                        size = self.archive_entries(archive)[entry][1]
                        with self.running_server(root, save_stream=save_stream,
                                                 description_limit=size + padding) as session:
                            if padding > 0:
                                self.assert_uploaded(session, archive, {target: payload})
                            else:
                                self.assert_rejected(session, archive)
                                self.assertEqual(target.read_bytes(), b"previous firmware")

    def test_concurrent_encrypted_updates_are_serialized(self):
        for direct in (False, True):
            with self.subTest(direct=direct), tempfile.TemporaryDirectory(prefix="swupdate-concurrent-") as temporary:
                root = Path(temporary)
                archive, first = self.make_update(root, [{"direct": direct, "atomic": True}])
                data = archive.read_bytes()
                cutoff = self.archive_entries(archive)["payload-0.enc"][0] + 1024
                # The competing request has its own key and IV in signed metadata.
                key, iv = "ab" * 16, "cd" * 16
                archive, second = self.make_update(root, [{
                    "name": "second.enc", "destination": "second.out", "direct": direct,
                    "key": key, "iv": iv, "attributes": {"aes-key": key, "ivt": iv},
                }])
                for target in (*first, *second):
                    target.write_bytes(b"previous firmware")
                with self.running_server(root) as session, self.streaming_client(session) as client:
                    start = session["log"].stat().st_size
                    client.stdin.write(data[:cutoff])
                    client.stdin.flush()
                    self.wait_for_log(session, "filename payload-0.enc", start)
                    self.assert_rejected(session, archive)
                    self.assertIsNone(client.poll())
                    for target in second:
                        self.assertEqual(target.read_bytes(), b"previous firmware")
                    client.stdin.write(data[cutoff:])
                    client.stdin.close()
                    self.assertEqual(client.wait(timeout=10), 0,
                                     (root / "stream-client.log").read_text(errors="replace"))
                    self.wait_for_log(session, "Waiting for requests...", start)
                    for target, payload in first.items():
                        self.assertEqual(target.read_bytes(), payload)
                    self.assert_uploaded(session, archive, second)

    @unittest.skipUnless(SHELLSCRIPTS, "build without shell script handler (pass --shellscripts when enabled)")
    def test_encrypted_script_phases_and_failure_boundaries(self):
        # All hooks are encrypted archive entries covered by the signed description.
        cases = {
            "success": (["preinst", "postinst"], True),
            "preinst": (["preinst", "postfailure"], False),
            "postinst": (["preinst", "postinst", "postfailure"], True),
            "cached-handler": (["preinst", "postfailure"], False),
            "script-decryption": (["postfailure"], False),
            "postfailure-error": (["preinst", "postfailure"], False),
            "streamed-handler": ([], False),
            "signature": ([], False),
            "hash": ([], False),
            "dry-run": ([], False),
        }
        for case, (phases, installed) in cases.items():
            with self.subTest(case=case), tempfile.TemporaryDirectory(prefix="swupdate-hooks-") as temporary:
                root = Path(temporary)
                phase_log = root / "phases.log"
                script = (f'#!/bin/sh\necho "$1" >> {shlex.quote(str(phase_log))}\n'
                          + (f'[ "$1" != "{case}" ]\n' if case in ("preinst", "postinst") else "exit 0\n"))
                if case == "postfailure-error":
                    script = f'#!/bin/sh\necho "$1" >> {shlex.quote(str(phase_log))}\nexit 23\n'
                image = {"direct": case == "streamed-handler", "atomic": True}
                if case.endswith("handler"):
                    image["attributes"] = {"ivt": "z" * 32}
                elif case == "hash":
                    image["attributes"] = {"sha256": "a5" * 32}
                artifacts = [{"section": "scripts", "payload": script.encode()}, image]
                if case == "script-decryption":
                    artifacts.append({"section": "scripts", "payload": b"#!/bin/sh\nexit 0\n",
                                      "attributes": {"ivt": "z" * 32}})
                archive, expected = self.make_update(
                    root, artifacts, signature="invalid" if case == "signature" else "valid",
                )
                target, payload = next(iter(expected.items()))
                target.write_bytes(b"previous firmware")
                with self.running_server(root) as session:
                    result, log = self.upload_update(session, archive, dry_run=case == "dry-run")
                    self.assertEqual(result.returncode == 0, case in ("success", "dry-run"),
                                     result.stdout + result.stderr + log)
                    actual = phase_log.read_text().splitlines() if phase_log.exists() else []
                    self.assertEqual(actual, phases, log)
                    if case == "postfailure-error":
                        self.assertIn("POST FAILURE scripts return error, ignoring", log)
                    self.assertEqual(target.read_bytes(), payload if installed else b"previous firmware", log)
                    self.assertIsNone(session["process"].poll(), log)
                    # The next accepted update runs both phases after any failure.
                    phase_log.unlink(missing_ok=True)
                    archive, expected = self.make_update(root, [
                        {"section": "scripts", "payload": (f'#!/bin/sh\necho "$1" >> '
                         f'{shlex.quote(str(phase_log))}\n').encode()},
                        {"direct": False, "atomic": True},
                    ])
                    self.assert_uploaded(session, archive, expected)
                    self.assertEqual(phase_log.read_text().splitlines(), ["preinst", "postinst"])

    def test_temp_directory_preparation_failure_and_recovery(self):
        for directory, save_stream in itertools.product(("scripts", "datadst"), (False, True)):
            with self.subTest(directory=directory, save_stream=save_stream):
                with tempfile.TemporaryDirectory(prefix="swupdate-crypt-") as temporary:
                    root = Path(temporary)
                    archive, expected = self.make_update(root, [{"atomic": True}])
                    destination = next(iter(expected))
                    with self.running_server(root, save_stream=save_stream) as session:
                        # Establish a completed transaction and stable daemon FD baseline.
                        self.assert_uploaded(session, archive, expected)
                        self.wait_for_log(session, "Waiting for requests...")
                        fd_directory = Path(f"/proc/{session['process'].pid}/fd")
                        before_fds = len(list(fd_directory.iterdir())) if fd_directory.exists() else None
                        destination.write_bytes(b"previous firmware")
                        blocker = root / "runtime" / directory
                        blocker.write_bytes(b"not a directory")

                        for dry_run in (False, True):
                            start = session["log"].stat().st_size
                            result, log = self.upload_update(session, archive, dry_run=dry_run)
                            self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr + log)
                            log = self.wait_for_log(session, "Waiting for requests...", start)
                            self.assertIn("Previous dirs cannot be removed", log)
                            self.assertIn("Error happened. Not installing", log)
                            self.assertEqual(destination.read_bytes(), b"previous firmware")
                            self.assertEqual(blocker.read_bytes(), b"not a directory")
                            if before_fds is not None:
                                deadline = time.monotonic() + 2
                                while len(list(fd_directory.iterdir())) != before_fds and time.monotonic() < deadline:
                                    time.sleep(0.02)
                                self.assertEqual(len(list(fd_directory.iterdir())), before_fds, log)

                        blocker.unlink()
                        # The failed dry-run request must not affect the next real installation.
                        self.assert_uploaded(session, archive, expected)


if __name__ == "__main__":
    unittest.main()
