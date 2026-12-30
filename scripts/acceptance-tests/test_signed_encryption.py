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


if __name__ == "__main__":
    unittest.main()
