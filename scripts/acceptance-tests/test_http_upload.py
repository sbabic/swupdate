#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Michael Glembotzki <Michael.Glembotzki@iris-sensing.com>
# SPDX-License-Identifier: GPL-2.0-or-later
"""Integration tests for SWUpdate's HTTP upload endpoint.

Requires test_defconfig or lws_defconfig (CMS signatures and hardware checks).
CI selects these suites only for test_defconfig until the LWS failures have been
resolved. Either backend can be tested manually with make:
    make O=/path/to/build WEBSERVER_API_TESTS=1 tests

Usage: test_http_upload.py /path/to/swupdate [unittest arguments]
"""

import atexit
import functools
import hashlib
import json
import http.client
import concurrent.futures
import errno
import os
from pathlib import Path
import select
import re
import signal
import socket
import subprocess
import sys
import tempfile
import time
import unittest
import urllib.error
import urllib.request


if len(sys.argv) < 2:
    sys.exit(__doc__)
SWUPDATE = str(Path(sys.argv.pop(1)).resolve())


DEFAULT_PAYLOAD = b"upload test payload\n"
# The size limit also applies to sw-description.sig; leave room for CMS metadata.
DESCRIPTION_SIZE_LIMIT = 4096


@functools.lru_cache(maxsize=1)
def signing_material():
    """Share an ephemeral test certificate and private key for this process."""
    temporary = tempfile.TemporaryDirectory(prefix="swupdate-http-signing-")
    atexit.register(temporary.cleanup)
    directory = Path(temporary.name)
    key, certificate = directory / "key.pem", directory / "certificate.pem"
    subprocess.run(
        ["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "2",
         "-subj", "/CN=SWUpdate integration tests", "-addext", "basicConstraints=critical,CA:TRUE",
         "-addext", "keyUsage=critical,digitalSignature,keyCertSign",
         "-addext", "extendedKeyUsage=emailProtection", "-keyout", str(key), "-out", str(certificate)],
        stdout=subprocess.PIPE, stderr=subprocess.PIPE, check=True,
    )
    return key, certificate


class UploadTest(unittest.TestCase):
    # Fixture and assertion helpers.

    def skip_if_mongoose_backend(self, reason):
        """Skip known Mongoose-backend gaps while keeping other backends tested."""
        if "Mongoose web server" in self.server_log():
            self.skipTest(f"Mongoose backend limitation: {reason}")

    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.runtime = self.root / "runtime"
        self.runtime.mkdir(mode=0o700)
        self.www = self.root / "www"
        self.www.mkdir()
        (self.www / "index.html").write_text(self.temp.name)
        limit = DESCRIPTION_SIZE_LIMIT if self._testMethodName.startswith("test_description_size_") else None
        settings = f" sw-description-max-size = {limit};" if limit else ""
        auth = self._testMethodName.startswith(("test_digest_", "test_restart_digest_"))
        webserver = ""
        if auth:
            password_file = self.root / "htdigest"
            ha1 = hashlib.md5(b"testuser:testrealm:testpass", usedforsecurity=False).hexdigest()
            password_file.write_text(f"testuser:testrealm:{ha1}\n")
            webserver = f'webserver: {{ auth-domain = "testrealm"; global-auth-file = "{password_file}"; }};\n'
        (self.root / "swupdate.cfg").write_text(f"globals: {{{settings} }};\n{webserver}")
        self.log_path = self.root / "swupdate.log"
        self.log = self.log_path.open("w")
        self.addCleanup(self.log.close)

        with socket.socket() as sock:
            sock.bind(("127.0.0.1", 0))
            port = sock.getsockname()[1]
        self.port = port
        self.url = f"http://127.0.0.1:{port}"
        env = os.environ.copy()
        env.update(RUNTIME_DIRECTORY=str(self.runtime), TMPDIR=str(self.runtime))
        configure_server = getattr(self, 'configure_test_server', None)
        webserver_extra = configure_server(env) if configure_server else ''
        restart = self._testMethodName.startswith("test_restart_")
        dry_run = [] if restart or self._testMethodName.startswith("test_install_") else ["-n"]
        postupdate = []
        if restart:
            self.restart_marker = self.root / "restart-marker"
            command = "/bin/false" if self._testMethodName == "test_restart_postupdate_failure" else (
                f"printf x >> {self.restart_marker}")
            postupdate = ["-p", command]
        timeout = " -t 1" if self._testMethodName in (
            "test_stalled_upload_times_out_and_server_recovers",
            "test_stalled_after_boundary_times_out_and_server_recovers",
        ) else ""
        _, certificate = signing_material()
        self.process = subprocess.Popen(
            [SWUPDATE, "-f", str(self.root / "swupdate.cfg"), "-B", "none",
             "-k", str(certificate), "--digest-provider", "opensslCMS", "-H", "test:1.0",
             "-v", *dry_run, *postupdate, "-M", "-m", "-w", f"-p {self.port} -r {self.www}{timeout}{webserver_extra}"],
            env=env, stdout=self.log, stderr=subprocess.STDOUT, start_new_session=True,
        )
        self.addCleanup(self.stop_server)
        deadline = time.monotonic() + 10
        while time.monotonic() < deadline:
            if self.process.poll() is not None:
                # Older libwebsockets builds cannot enforce server-side Digest
                # authentication. Skip only this explicit capability rejection;
                # configuration errors and authentication failures remain errors.
                if auth and ("libwebsockets was built without server-side Digest auth support, access denied"
                             in self.server_log()):
                    self.skipTest("libwebsockets dependency lacks server-side Digest authentication")
                self.fail(f"SWUpdate exited during startup:\n{self.server_log()}")
            try:
                with urllib.request.urlopen(self.url + "/index.html", timeout=0.5) as response:
                    if response.read().decode() == self.temp.name:
                        return
            except urllib.error.HTTPError as error:
                ready = auth and error.code == 401
                error.close()
                if ready:
                    return
            except (OSError, urllib.error.URLError):
                pass
            time.sleep(0.1)
        self.fail(f"SWUpdate did not become ready:\n{self.server_log()}")

    def stop_server(self):
        try:
            os.killpg(self.process.pid, signal.SIGTERM)
        except ProcessLookupError:
            pass
        try:
            self.process.wait(timeout=5)
        except subprocess.TimeoutExpired:
            os.killpg(self.process.pid, signal.SIGKILL)
            self.process.wait()

    def server_log(self):
        return self.log_path.read_text(errors="replace")

    def make_description(self, files, destination=None, properties=None):
        artifacts = []
        handler = "rawfile" if destination is not None else "dummy"
        for name, data in files.items():
            fields = [f'filename = {json.dumps(name)};',
                      f'type = "{handler}";',
                      f'sha256 = "{hashlib.sha256(data).hexdigest()}";']
            if destination is not None:
                fields.append(f'path = {json.dumps(str(destination))};')
            if properties:
                values = " ".join(f'{key} = {json.dumps(value)};' for key, value in properties.items())
                fields.append(f'properties: {{ {values} }};')
            artifacts.append("{ " + " ".join(fields) + " }")
        section = "files" if destination is not None else "images"
        return ('software = { version = "1.0"; hardware-compatibility: [ "1.0" ]; '
                + section + ': ( ' + ", ".join(artifacts) + ' ); };\n').encode()

    def make_valid_swu(self, description=None, payload=DEFAULT_PAYLOAD, include_payload=True,
                       destination=None, properties=None, files=None):
        image = self.root / "image"
        image.mkdir(exist_ok=True)
        files = {"payload": payload} if files is None else files
        for name, data in files.items():
            (image / name).write_bytes(data)
        if description is None:
            description = self.make_description(files, destination, properties)
        (image / "sw-description").write_bytes(description)
        key, certificate = signing_material()
        subprocess.run(
            ["openssl", "cms", "-sign", "-binary", "-md", "sha256", "-nosmimecap",
             "-signer", str(certificate), "-inkey", str(key), "-outform", "DER",
             "-in", str(image / "sw-description"), "-out", str(image / "sw-description.sig")],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, check=True,
        )
        archive = self.root / "valid.swu"
        entries = ["sw-description", "sw-description.sig"]
        if include_payload:
            entries.extend(files)
        with archive.open("wb") as output:
            subprocess.run(["cpio", "-o", "-H", "crc"], cwd=image,
                           input=("\n".join(entries) + "\n").encode(), stdout=output,
                           stderr=subprocess.PIPE, check=True)
        return archive

    def upload(self, *args):
        result = subprocess.run(
            ["curl", "-sS", "--max-time", "5", "-o", str(self.root / "response"),
             "-w", "%{http_code}", *args, self.url + "/upload"],
            capture_output=True, text=True, timeout=7,
        )
        self.assertEqual(result.returncode, 0, f"curl failed: {result.stderr}\n{self.server_log()}")
        return int(result.stdout)

    def assert_installer_log(self, message, start=0):
        deadline = time.monotonic() + 10
        while time.monotonic() < deadline:
            if message in self.server_log()[start:]:
                return
            time.sleep(0.1)
        self.fail(f"Installer did not report {message!r}:\n{self.server_log()}")

    def multipart_body(self, data, filename="valid.swu", field="file", before=b"", after=b"", part_type=True,
                       boundary=b"CaseBoundary123"):
        disposition = f'Content-Disposition: form-data; name="{field}"'
        if filename is not None:
            disposition += f'; filename="{filename}"'
        headers = disposition.encode("utf-8") + b"\r\n"
        if part_type:
            headers += b"Content-Type: application/octet-stream\r\n"
        return (before + b"--" + boundary + b"\r\n" + headers + b"\r\n" + data
                + b"\r\n" + after + b"--" + boundary + b"--\r\n")

    def upload_body(self, body, content_type="multipart/form-data; boundary=CaseBoundary123"):
        body_file = self.root / "request-body"
        body_file.write_bytes(body)
        return self.upload("-H", f"Content-Type: {content_type}", "--data-binary", f"@{body_file}")

    def assert_valid_upload(self, **kwargs):
        archive = self.make_valid_swu()
        log_start = len(self.server_log())
        self.assertEqual(self.upload_body(self.multipart_body(archive.read_bytes(), **kwargs)), 200)
        self.assert_installer_log("SWUPDATE successful !", start=log_start)

    def assert_media_type_rejected(self, content_type):
        self.assertEqual(self.upload("-H", f"Content-Type: {content_type}",
                                     "--data-binary", "data"), 415)

    def assert_nul_in_http_request_rejected(self, target=b"/upload", extra_header=b""):
        archive = self.make_valid_swu()
        body = self.multipart_body(archive.read_bytes())
        request = (b"POST " + target + b" HTTP/1.1\r\nHost: localhost\r\n" + extra_header
                   + b"Content-Type: multipart/form-data; boundary=CaseBoundary123\r\n"
                   + f"Content-Length: {len(body)}\r\n".encode()
                   + b"Connection: close\r\n\r\n" + body)
        try:
            response = self.raw_request(request)
        except (BrokenPipeError, ConnectionResetError):
            response = b""
        self.assertTrue(not response or response.startswith((b"HTTP/1.1 400 ", b"HTTP/1.0 400 ")),
                        f"Unexpected response: {response!r}")
        self.assertNotIn("Software Update started", self.server_log())
        self.assert_valid_upload()

    def assert_ambiguous_framing_rejected(self, framing_headers):
        request = (b"POST /upload HTTP/1.1\r\nHost: localhost\r\n"
                   b"Content-Type: multipart/form-data; boundary=CaseBoundary123\r\n"
                   + framing_headers + b"Connection: close\r\n\r\n")
        response = self.raw_request(request)
        self.assertTrue(not response or response.startswith((b"HTTP/1.1 400 ", b"HTTP/1.0 400 ")),
                        f"Unexpected response: {response!r}")
        self.assertNotIn("Software Update started", self.server_log())
        self.assert_valid_upload()

    def check_description_size(self, size, expected_log):
        description = self.make_description({"payload": DEFAULT_PAYLOAD})
        self.assertLess(len(description), size)
        archive = self.make_valid_swu(description=description.ljust(size, b" "))
        self.assertEqual(self.upload("-F", f"file=@{archive}"), 200)
        self.assert_installer_log(expected_log)

    def raw_request(self, request):
        with socket.create_connection(("127.0.0.1", self.port), timeout=5) as client:
            client.settimeout(5)
            response = bytearray()
            try:
                client.sendall(request)
                while True:
                    chunk = client.recv(4096)
                    if not chunk:
                        break
                    response.extend(chunk)
            except (BrokenPipeError, ConnectionResetError):
                # Preserve any response received before the server rejected
                # the request. Callers verify rejection and recovery.
                pass
            return bytes(response)

    def head_response(self):
        return self.raw_request(b"HEAD /upload HTTP/1.1\r\nHost: localhost\r\n"
                                b"Connection: close\r\n\r\n")

    def webserver_pid(self):
        # The supervisor reports the child independently of the webserver backend.
        match = re.search(r"Started webserver with pid (\d+) and fd \d+", self.server_log())
        self.assertIsNotNone(match, self.server_log())
        return int(match.group(1))

    def idle_webserver_descriptors(self):
        descriptors = Path(f"/proc/{self.webserver_pid()}/fd")
        if not descriptors.is_dir():
            self.skipTest("Linux process file descriptors are unavailable")
        deadline = time.monotonic() + 5
        previous = None
        stable_since = time.monotonic()
        while time.monotonic() < deadline:
            count = len(list(descriptors.iterdir()))
            if count != previous:
                previous = count
                stable_since = time.monotonic()
            elif time.monotonic() - stable_since >= 0.5:
                return descriptors, count
            time.sleep(0.1)
        self.fail("Webserver file descriptor count did not stabilize")

    # Upload requests, responses and connection reuse.

    def test_valid_swu_is_processed_successfully(self):
        archive = self.make_valid_swu()
        self.assertEqual(self.upload("-F", f"file=@{archive}"), 200)
        self.assert_installer_log("SWUPDATE successful !")


    def test_upload_query_parameters_and_special_characters(self):
        body = self.multipart_body(self.make_valid_swu().read_bytes())
        for path in ("/upload?", "/upload?a=&a=2&&", "/upload?value=%00",
                     "/upload?value=%22%27", '/upload?value="\''):
            with self.subTest(path=path):
                connection = http.client.HTTPConnection("127.0.0.1", self.port, timeout=5)
                self.addCleanup(connection.close)
                log_start = len(self.server_log())
                connection.request("POST", path, body,
                                   {"Content-Type": "multipart/form-data; boundary=CaseBoundary123"})
                response = connection.getresponse()
                self.assertEqual(response.status, 200)
                response.read()
                connection.close()
                self.assert_installer_log("SWUPDATE successful !", start=log_start)
                self.assert_installer_log("Waiting for requests...", start=log_start)


    def test_upload_query_with_nul_is_rejected_and_server_recovers(self):
        log_start = len(self.server_log())
        with socket.create_connection(("127.0.0.1", self.port), timeout=5) as client:
            client.sendall(b"POST /upload?value=\x00 HTTP/1.1\r\nHost: localhost\r\n"
                           b"Content-Length: 0\r\nConnection: close\r\n\r\n")
            try:
                response = client.recv(4096)
            except ConnectionResetError:
                response = b""
        self.assertTrue(not response or response.startswith((b"HTTP/1.1 400 ", b"HTTP/1.0 400 ")),
                        response)
        self.assertNotIn("Software Update started", self.server_log()[log_start:])
        self.assert_valid_upload()


    def test_upload_long_query_is_processed_and_server_recovers(self):
        body = self.multipart_body(self.make_valid_swu().read_bytes())
        log_start = len(self.server_log())
        connection = http.client.HTTPConnection("127.0.0.1", self.port, timeout=5)
        self.addCleanup(connection.close)
        connection.request("POST", "/upload?value=" + "a" * 131072, body,
                           {"Content-Type": "multipart/form-data; boundary=CaseBoundary123"})
        response = connection.getresponse()
        self.assertEqual(response.status, 200)
        response.read()
        connection.close()
        self.assert_installer_log("SWUPDATE successful !", start=log_start)
        self.assert_installer_log("Waiting for requests...", start=log_start)
        self.assert_valid_upload()


    def test_upload_query_reuses_connection_after_get(self):
        body = self.multipart_body(self.make_valid_swu().read_bytes())
        connection = http.client.HTTPConnection("127.0.0.1", self.port, timeout=5)
        self.addCleanup(connection.close)
        connection.request("GET", "/index.html")
        response = connection.getresponse()
        self.assertEqual(response.status, 200)
        self.assertEqual(response.read().decode(), self.temp.name)
        original_socket = connection.sock
        self.assertIsNotNone(original_socket)
        log_start = len(self.server_log())
        connection.request("POST", "/upload?source=test", body,
                           {"Content-Type": "multipart/form-data; boundary=CaseBoundary123"})
        self.assertIs(connection.sock, original_socket)
        response = connection.getresponse()
        self.assertEqual(response.status, 200)
        self.assertEqual(response.getheader("Connection", "").lower(), "close")
        response.read()
        self.assert_installer_log("SWUPDATE successful !", start=log_start)
        self.assert_installer_log("Waiting for requests...", start=log_start)
        self.assertIsNone(connection.sock)
        connection.request("GET", "/index.html")
        response = connection.getresponse()
        self.assertEqual(response.status, 200)
        self.assertEqual(response.read().decode(), self.temp.name)


    def test_upload_reuses_connection_after_get(self):
        archive = self.make_valid_swu()
        body = self.multipart_body(archive.read_bytes())
        connection = http.client.HTTPConnection("127.0.0.1", self.port, timeout=5)
        self.addCleanup(connection.close)
        connection.request("GET", "/index.html")
        response = connection.getresponse()
        self.assertEqual(response.status, 200)
        self.assertEqual(response.read().decode(), self.temp.name)
        original_socket = connection.sock
        self.assertIsNotNone(original_socket)
        connection.request("POST", "/upload", body, {
            "Content-Type": "multipart/form-data; boundary=CaseBoundary123",
        })
        self.assertIs(connection.sock, original_socket)
        response = connection.getresponse()
        self.assertEqual(response.status, 200)
        response.read()
        self.assert_installer_log("SWUPDATE successful !")


    def test_success_response_reports_swu_byte_count(self):
        archive = self.make_valid_swu()
        self.assertEqual(self.upload("-F", f"file=@{archive}"), 200)
        self.assertIn(f"{archive.stat().st_size} bytes", (self.root / "response").read_text())
        self.assert_installer_log("SWUPDATE successful !")


    # Allowed HTTP methods and HEAD responses.

    def test_get_cannot_start_an_upload(self):
        response = self.raw_request(b"GET /upload HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n")
        headers, _, body = response.partition(b"\r\n\r\n")
        self.assertIn(b" 405 ", headers.split(b"\r\n", 1)[0])
        self.assertIn(b"allow: post\r\n", headers.lower() + b"\r\n")
        self.assertEqual(body, b"Method Not Allowed\n")


    def test_put_cannot_start_an_upload(self):
        archive = self.make_valid_swu()
        self.assertEqual(self.upload("-X", "PUT", "-F", f"file=@{archive}"), 405)


    def test_head_is_rejected_without_starting_installer(self):
        response = self.head_response()
        self.assertIn(b" 405 ", response.split(b"\r\n", 1)[0])
        self.assertNotIn("Software Update started", self.server_log())


    def test_head_response_has_no_body(self):
        response = self.head_response()
        self.assertIn(b"\r\n\r\n", response)
        self.assertEqual(response.partition(b"\r\n\r\n")[2], b"")


    def test_method_not_allowed_includes_allow_header(self):
        response = self.head_response()
        headers = response.partition(b"\r\n\r\n")[0].lower().split(b"\r\n")
        self.assertTrue(any(line.startswith(b"allow:") and b"post" in line for line in headers),
                        "HTTP 405 must include an Allow header listing POST")


    def test_delete_cannot_start_an_upload(self):
        self.assertEqual(self.upload("-X", "DELETE"), 405)


    def test_patch_cannot_start_an_upload(self):
        self.assertEqual(self.upload("-X", "PATCH"), 405)


    def test_options_cannot_start_an_upload(self):
        self.assertEqual(self.upload("-X", "OPTIONS"), 405)


    def test_trace_cannot_start_an_upload(self):
        self.assertEqual(self.upload("-X", "TRACE"), 405)


    # Authentication and origin checks.

    def test_digest_upload_without_credentials_is_rejected(self):
        archive = self.make_valid_swu()
        self.assertEqual(self.upload("-F", f"file=@{archive}"), 401)
        self.assertNotIn("Software Update started", self.server_log())

    def test_digest_upload_with_wrong_password_is_rejected(self):
        archive = self.make_valid_swu()
        self.assertEqual(self.upload("--digest", "-u", "testuser:wrong", "-F", f"file=@{archive}"), 401)
        self.assertNotIn("Software Update started", self.server_log())

    def test_digest_upload_with_valid_credentials_succeeds(self):
        archive = self.make_valid_swu()
        self.assertEqual(self.upload("--digest", "-u", "testuser:testpass", "-F", f"file=@{archive}"), 200)
        self.assert_installer_log("SWUPDATE successful !")

    def test_digest_upload_query_is_authenticated(self):
        connection = http.client.HTTPConnection("127.0.0.1", self.port, timeout=5)
        self.addCleanup(connection.close)
        connection.request("POST", "/upload?source=one", b"")
        response = connection.getresponse()
        self.assertEqual(response.status, 401)
        challenge = response.getheader("WWW-Authenticate")
        response.read()
        connection.close()
        params = urllib.request.parse_keqv_list(urllib.request.parse_http_list(challenge.removeprefix("Digest ")))
        passwords = urllib.request.HTTPPasswordMgrWithDefaultRealm()
        passwords.add_password("testrealm", self.url, "testuser", "testpass")
        handler = urllib.request.HTTPDigestAuthHandler(passwords)
        request = urllib.request.Request(self.url + "/upload?source=one", method="POST")
        authorization = "Digest " + handler.get_authorization(request, params)
        archive = self.make_valid_swu()
        body = self.multipart_body(archive.read_bytes())
        headers = {"Authorization": authorization,
                   "Content-Type": "multipart/form-data; boundary=CaseBoundary123"}
        connection.request("POST", "/upload?source=two", body, headers)
        response = connection.getresponse()
        self.assertEqual(response.status, 401)
        response.read()
        connection.close()
        self.assertNotIn("Software Update started", self.server_log())
        connection.request("POST", "/upload?source=one", body, headers)
        response = connection.getresponse()
        self.assertEqual(response.status, 200)
        response.read()
        self.assert_installer_log("SWUPDATE successful !")

    def test_digest_missing_password_file_denies_access(self):
        (self.root / "htdigest").unlink()
        archive = self.make_valid_swu()
        self.assertEqual(self.upload("--digest", "-u", "testuser:testpass", "-F", f"file=@{archive}"), 401)
        self.assertNotIn("Software Update started", self.server_log())

    def test_digest_replayed_authorization_is_rejected(self):
        connection = http.client.HTTPConnection("127.0.0.1", self.port, timeout=5)
        self.addCleanup(connection.close)
        connection.request("POST", "/upload", b"")
        response = connection.getresponse()
        self.assertEqual(response.status, 401)
        challenge = response.getheader("WWW-Authenticate")
        response.read()
        connection.close()
        params = urllib.request.parse_keqv_list(urllib.request.parse_http_list(challenge.removeprefix("Digest ")))
        passwords = urllib.request.HTTPPasswordMgrWithDefaultRealm()
        passwords.add_password("testrealm", self.url, "testuser", "testpass")
        handler = urllib.request.HTTPDigestAuthHandler(passwords)
        request = urllib.request.Request(self.url + "/upload", method="POST")
        authorization = "Digest " + handler.get_authorization(request, params)
        archive = self.make_valid_swu()
        body = self.multipart_body(archive.read_bytes())
        headers = {"Authorization": authorization,
                   "Content-Type": "multipart/form-data; boundary=CaseBoundary123"}
        log_start = len(self.server_log())
        connection.request("POST", "/upload", body, headers)
        response = connection.getresponse()
        self.assertEqual(response.status, 200)
        response.read()
        self.assert_installer_log("SWUPDATE successful !", start=log_start)
        self.assert_installer_log("Waiting for requests...", start=log_start)
        connection.request("POST", "/upload", body, headers)
        response = connection.getresponse()
        self.assertEqual(response.status, 401)
        response.read()
        self.assertEqual(self.server_log().count("Software Update started"), 1)

    def test_upload_origin_is_checked(self):
        archive = self.make_valid_swu()
        self.assertEqual(self.upload("-H", "Origin: http://untrusted.invalid", "-F", f"file=@{archive}"), 403)
        self.assertNotIn("Software Update started", self.server_log())
        self.assertEqual(self.upload("-H", f"Origin: {self.url}", "-F", f"file=@{archive}"), 200)
        self.assert_installer_log("SWUPDATE successful !")

    # HTTP headers and request syntax.

    def test_upload_with_many_additional_headers_is_processed_successfully(self):
        archive = self.make_valid_swu()
        headers = [arg for number in range(20)
                   for arg in ("-H", f"X-Extra-Header-{number}: valid-value-{number}")]
        self.assertEqual(self.upload(*headers, "-F", f"file=@{archive}"), 200)
        self.assert_installer_log("SWUPDATE successful !")

    def test_upload_with_special_characters_in_extra_header(self):
        archive = self.make_valid_swu()
        self.assertEqual(self.upload("-H", 'X-Extra-Header: %s %p "quoted" + (value)',
                                     "-F", f"file=@{archive}"), 200)
        self.assert_installer_log("SWUPDATE successful !")

    def test_upload_with_single_quotes_in_extra_headers(self):
        archive = self.make_valid_swu()
        self.assertEqual(self.upload("-H", 'X-Double-Quote: "', "-H", "X-Single-Quote: '",
                                     "-H", "X-Double-Single: \"'", "-H", "X-Single-Double: '\"",
                                     "-F", f"file=@{archive}"), 200)
        self.assert_installer_log("SWUPDATE successful !")

    def test_upload_with_duplicate_identical_headers_is_processed_successfully(self):
        archive = self.make_valid_swu()
        self.assertEqual(self.upload("-H", "X-Extra-Header: first",
                                     "-H", "X-Extra-Header: first",
                                     "-F", f"file=@{archive}"), 200)
        self.assert_installer_log("SWUPDATE successful !")

    def test_upload_with_duplicate_different_headers_is_processed_successfully(self):
        archive = self.make_valid_swu()
        self.assertEqual(self.upload("-H", "X-Extra-Header: first",
                                     "-H", "X-Extra-Header: second",
                                     "-F", f"file=@{archive}"), 200)
        self.assert_installer_log("SWUPDATE successful !")

    def test_nul_in_http_header_is_rejected_and_server_recovers(self):
        self.assert_nul_in_http_request_rejected(extra_header=b"X-Test: foo\x00bar\r\n")

    def test_nul_in_request_target_is_rejected_and_server_recovers(self):
        self.assert_nul_in_http_request_rejected(target=b"/upload\x00other")

    def test_request_headers_around_receive_buffer_limit(self):
        if "Mongoose web server" not in self.server_log():
            self.skipTest("This receive buffer limit applies to Mongoose builds")
        # mongoose/Makefile sets MG_MAX_RECV_SIZE to 262144 bytes.
        limit = 262144
        archive = self.make_valid_swu()
        body = self.multipart_body(archive.read_bytes())
        prefix = (b"POST /upload HTTP/1.1\r\nHost: localhost\r\n"
                  b"Content-Type: multipart/form-data; boundary=CaseBoundary123\r\n"
                  + f"Content-Length: {len(body)}\r\n".encode()
                  + b"Connection: close\r\nX-Padding: ")
        suffix = b"\r\n\r\n"

        def headers(size):
            return prefix + b"a" * (size - len(prefix) - len(suffix)) + suffix

        with socket.create_connection(("127.0.0.1", self.port), timeout=10) as client:
            client.settimeout(10)
            client.sendall(headers(limit - 1))
            client.sendall(body)
            response = client.recv(4096)
        self.assertIn(b" 200 ", response.split(b"\r\n", 1)[0])
        self.assert_installer_log("SWUPDATE successful !")

        with socket.create_connection(("127.0.0.1", self.port), timeout=10) as client:
            client.settimeout(10)
            try:
                client.sendall(headers(limit + 1))
                response = client.recv(4096)
            except (BrokenPipeError, ConnectionResetError):
                response = b""
        self.assertTrue(not response or response.startswith((b"HTTP/1.1 4", b"HTTP/1.0 4",
                                                             b"HTTP/1.1 5", b"HTTP/1.0 5")),
                        f"Unexpected response to oversized headers: {response!r}")
        log_start = len(self.server_log())
        self.assertEqual(self.upload("-F", f"file=@{archive}"), 200)
        self.assert_installer_log("SWUPDATE successful !", start=log_start)

    # Content types and multipart boundaries.

    def test_content_type_with_optional_whitespace_is_accepted(self):
        archive = self.make_valid_swu()
        body = self.multipart_body(archive.read_bytes())
        request = (b"POST /upload HTTP/1.1\r\nHost: localhost\r\n"
                   b"Content-Type:\t multipart/form-data; boundary=CaseBoundary123 \t\r\n"
                   + f"Content-Length: {len(body)}\r\n".encode()
                   + b"Connection: close\r\n\r\n" + body)
        response = self.raw_request(request)
        self.assertIn(b" 200 ", response.split(b"\r\n", 1)[0])
        self.assert_installer_log("SWUPDATE successful !")

    def test_non_multipart_upload_is_rejected(self):
        archive = self.make_valid_swu()
        self.assertEqual(self.upload("-H", "Content-Type: application/octet-stream",
                                     "--data-binary", f"@{archive}"), 415)

    def test_text_content_type_is_rejected(self):
        self.assert_media_type_rejected("text/plain")

    def test_json_content_type_is_rejected(self):
        self.assert_media_type_rejected("application/json")

    def test_html_content_type_is_rejected(self):
        self.assert_media_type_rejected("text/html")

    def test_empty_content_type_is_rejected(self):
        # A semicolon asks curl to send an explicitly empty header.
        self.assertEqual(self.upload("-H", "Content-Type;", "--data-binary", "data"), 415)

    def test_missing_content_type_is_rejected(self):
        self.assertEqual(self.upload("-H", "Content-Type:", "--data-binary", "data"), 415)

    def test_multipart_content_type_is_case_insensitive(self):
        archive = self.make_valid_swu()
        body = self.multipart_body(archive.read_bytes())
        self.assertEqual(self.upload_body(body, "Multipart/Form-Data; boundary=CaseBoundary123"), 200)
        self.assert_installer_log("SWUPDATE successful !")

    def test_quoted_boundary_is_accepted(self):
        archive = self.make_valid_swu()
        body = self.multipart_body(archive.read_bytes())
        self.assertEqual(self.upload_body(body, 'multipart/form-data; boundary="CaseBoundary123"'), 200)
        self.assert_installer_log("SWUPDATE successful !")

    def test_short_boundary_is_accepted(self):
        # Upstream fixed the one-character parameter lookup in PR #3849:
        # https://github.com/cesanta/mongoose/pull/3849. The vendored Mongoose
        # copy does not include that fix yet; other webserver backends run this test.
        self.skip_if_mongoose_backend("single-character multipart boundary parsing")
        archive = self.make_valid_swu()
        body = self.multipart_body(archive.read_bytes(), boundary=b"x")
        self.assertEqual(self.upload_body(body, "multipart/form-data; boundary=x"), 200)
        self.assert_installer_log("SWUPDATE successful !")

    def test_long_boundary_is_accepted(self):
        archive = self.make_valid_swu()
        boundary = "x" * 70
        body = self.multipart_body(archive.read_bytes(), boundary=boundary.encode())
        self.assertEqual(self.upload_body(body, f"multipart/form-data; boundary={boundary}"), 200)
        self.assert_installer_log("SWUPDATE successful !")

    def test_extra_content_type_parameter_is_accepted(self):
        archive = self.make_valid_swu()
        body = self.multipart_body(archive.read_bytes())
        self.assertEqual(self.upload_body(body, "multipart/form-data; boundary=CaseBoundary123; charset=UTF-8"), 200)
        self.assert_installer_log("SWUPDATE successful !")

    def test_missing_boundary_is_rejected_and_server_recovers(self):
        response = self.raw_request(
            b"POST /upload HTTP/1.1\r\nHost: localhost\r\n"
            b"Content-Type: multipart/form-data\r\nContent-Length: 0\r\n"
            b"Connection: close\r\n\r\n")
        self.assertTrue(not response or response.startswith((b"HTTP/1.1 400 ", b"HTTP/1.0 400 ")),
                        f"Unexpected response: {response!r}")
        self.assertNotIn("Software Update started", self.server_log())
        self.assert_valid_upload()

    def test_missing_closing_boundary_is_rejected(self):
        archive = self.make_valid_swu()
        body = self.multipart_body(archive.read_bytes()).removesuffix(b"--CaseBoundary123--\r\n")
        self.assertEqual(self.upload_body(body), 400)
        # The SWU stream reaches the installer before multipart completion is
        # checked, so a complete SWU can succeed despite the HTTP 400 response.
        self.assert_installer_log("Waiting for requests...")
        log_start = len(self.server_log())
        self.assertEqual(self.upload("-F", f"file=@{archive}"), 200)
        self.assert_installer_log("SWUPDATE successful !", start=log_start)

    def test_install_with_missing_closing_boundary_returns_error(self):
        if "rawfile" not in self.server_log():
            self.skipTest("SWUpdate build does not provide the rawfile handler")
        target = self.root / "installed-file"
        payload = b"installed before multipart completion\n"
        archive = self.make_valid_swu(destination=target, payload=payload)
        body = self.multipart_body(archive.read_bytes()).removesuffix(b"--CaseBoundary123--\r\n")
        self.assertEqual(self.upload_body(body), 400)
        self.assert_installer_log("SWUPDATE successful !")
        self.assertEqual(target.read_bytes(), payload)

    def test_missing_opening_boundary_is_rejected(self):
        archive = self.make_valid_swu()
        body = self.multipart_body(archive.read_bytes()).removeprefix(b"--CaseBoundary123\r\n")
        self.assertEqual(self.upload_body(body), 400)
        self.assertEqual(self.upload("-F", f"file=@{archive}"), 200)
        self.assert_installer_log("SWUPDATE successful !")

    # Multipart fields and part headers.

    def test_multipart_field_without_filename_is_rejected(self):
        self.assertEqual(self.upload("-F", "file=not-a-file"), 400)

    def test_empty_multipart_form_is_rejected(self):
        self.assertEqual(self.upload_body(b"--CaseBoundary123--\r\n"), 400)

    def test_other_file_field_name_is_currently_accepted(self):
        # The API example uses "file" but does not require that field name.
        self.assert_valid_upload(field="document")

    def test_file_part_without_filename_is_rejected(self):
        self.assertEqual(self.upload_body(self.multipart_body(b"data", filename=None)), 400)

    def test_upload_with_quotes_in_extra_part_header(self):
        archive = self.make_valid_swu()
        body = self.multipart_body(archive.read_bytes()).replace(
            b"Content-Type: application/octet-stream\r\n",
            b"Content-Type: application/octet-stream\r\nX-Quotes: \" ' \"' '\"\r\n", 1)
        self.assertEqual(self.upload_body(body), 200)
        self.assert_installer_log("SWUPDATE successful !")

    def test_nul_in_extra_part_header_is_rejected_and_server_recovers(self):
        archive = self.make_valid_swu()
        body = self.multipart_body(archive.read_bytes()).replace(
            b"Content-Type: application/octet-stream\r\n",
            b"Content-Type: application/octet-stream\r\nX-Test: foo\x00bar\r\n", 1)
        self.assertEqual(self.upload_body(body), 400)
        self.assertNotIn("Software Update started", self.server_log())
        self.assert_valid_upload()

    def test_text_field_after_file_does_not_prevent_upload(self):
        text = b'--CaseBoundary123\r\nContent-Disposition: form-data; name="note"\r\n\r\nhello\r\n'
        self.assert_valid_upload(after=text)

    def test_text_field_before_file_is_currently_rejected(self):
        # Support for a text field before the file is an open contract question.
        text = b'--CaseBoundary123\r\nContent-Disposition: form-data; name="note"\r\n\r\nhello\r\n'
        archive = self.make_valid_swu()
        self.assertEqual(self.upload_body(self.multipart_body(archive.read_bytes(), before=text)), 400)

    def test_missing_part_content_type_is_accepted(self):
        self.assert_valid_upload(part_type=False)

    def test_install_only_first_of_two_file_parts(self):
        if "rawfile" not in self.server_log():
            self.skipTest("SWUpdate build does not provide the rawfile handler")
        first, second = self.root / "first", self.root / "second"
        archives = []
        for target in (first, second):
            archives.append(self.make_valid_swu(destination=target, payload=b"file data").read_bytes())
        after = (b'--CaseBoundary123\r\nContent-Disposition: form-data; name="file"; '
                 b'filename="second.swu"\r\n\r\n' + archives[1] + b"\r\n")
        log_start = len(self.server_log())
        self.assertEqual(self.upload_body(self.multipart_body(archives[0], after=after)), 200)
        self.assert_installer_log("SWUPDATE successful !", start=log_start)
        self.assert_installer_log("Waiting for requests...", start=log_start)
        self.assertEqual(first.read_bytes(), b"file data")
        self.assertFalse(second.exists())
        self.assertEqual(self.server_log().count("Software Update started"), 1)

    def test_invalid_first_file_does_not_install_second_file(self):
        archive = self.make_valid_swu()
        after = (b'--CaseBoundary123\r\nContent-Disposition: form-data; name="file"; '
                 b'filename="second.swu"\r\n\r\n' + archive.read_bytes() + b"\r\n")
        log_start = len(self.server_log())
        self.assertEqual(self.upload_body(self.multipart_body(b"invalid SWU", after=after)), 200)
        self.assert_installer_log("Error happened. Not installing", start=log_start)
        self.assert_installer_log("Waiting for requests...", start=log_start)
        self.assertEqual(self.server_log()[log_start:].count("Software Update started"), 1)
        self.assertNotIn("SWUPDATE successful !", self.server_log()[log_start:])

    # Filenames and parameter quoting.

    def test_filename_with_spaces(self):
        self.assert_valid_upload(filename="test update.swu")

    def test_filename_with_apostrophe_is_returned_literally(self):
        archive = self.make_valid_swu()
        filename = "update's.swu"
        self.assertEqual(self.upload_body(self.multipart_body(archive.read_bytes(), filename=filename)), 200)
        self.assertIn(filename, (self.root / "response").read_text())
        self.assert_installer_log("SWUPDATE successful !")

    def test_filename_with_format_strings_is_returned_literally(self):
        archive = self.make_valid_swu()
        filename = "update-%s-%p-%%.swu"
        self.assertEqual(self.upload_body(self.multipart_body(archive.read_bytes(), filename=filename)), 200)
        self.assertIn(filename, (self.root / "response").read_text())
        self.assert_installer_log("SWUPDATE successful !")

    def test_filename_with_escaped_quote(self):
        # Quoted-pair parsing is tracked upstream in issue #3852; no fix is
        # included in the vendored copy: https://github.com/cesanta/mongoose/issues/3852.
        self.skip_if_mongoose_backend("escaped quote in a multipart filename")
        archive = self.make_valid_swu()
        body = self.multipart_body(archive.read_bytes(), filename='update\\"quoted.swu')
        self.assertEqual(self.upload_body(body), 200)
        self.assertIn('update"quoted.swu', (self.root / "response").read_text())
        self.assert_installer_log("SWUPDATE successful !")

    def test_filename_with_escaped_backslash(self):
        # Quoted-pair parsing is tracked upstream in issue #3852; no fix is
        # included in the vendored copy: https://github.com/cesanta/mongoose/issues/3852.
        self.skip_if_mongoose_backend("escaped backslash in a multipart filename")
        archive = self.make_valid_swu()
        body = self.multipart_body(archive.read_bytes(), filename='update\\\\')
        self.assertEqual(self.upload_body(body), 200)
        self.assertIn('update\\ - ', (self.root / "response").read_text())
        self.assert_installer_log("SWUPDATE successful !")

    def test_unterminated_filename_is_rejected_and_server_recovers(self):
        # Malformed parameter rejection is tracked in upstream issue #3852;
        # the vendored copy still accepts this input:
        # https://github.com/cesanta/mongoose/issues/3852.
        self.skip_if_mongoose_backend("rejecting an unterminated quoted multipart filename")
        archive = self.make_valid_swu()
        body = self.multipart_body(archive.read_bytes()).replace(
            b'filename="valid.swu"\r\n', b'filename="unterminated.swu\r\n', 1)
        status = self.upload_body(body)
        self.assertNotIn("Software Update started", self.server_log())
        self.assert_valid_upload()
        self.assertEqual(status, 400)

    def test_nul_in_filename_is_rejected_and_server_recovers(self):
        archive = self.make_valid_swu()
        body = self.multipart_body(archive.read_bytes()).replace(
            b'filename="valid.swu"', b'filename="foo\x00bar.swu"', 1)
        status = self.upload_body(body)
        self.assertNotIn("Software Update started", self.server_log())
        self.assert_valid_upload()
        self.assertEqual(status, 400)

    def test_empty_filename_is_rejected(self):
        archive = self.make_valid_swu()
        self.assertEqual(self.upload_body(self.multipart_body(archive.read_bytes(), filename="")), 400)

    def test_very_long_filename_is_accepted(self):
        self.assert_valid_upload(filename="a" * 4096 + ".swu")

    def test_filename_with_unicode(self):
        self.assert_valid_upload(filename="aktualisierung-äöü.swu")

    def test_filename_with_special_characters(self):
        self.assert_valid_upload(filename="update+(test).swu")

    # Request framing and incremental multipart parsing.

    def test_missing_content_length_is_rejected(self):
        with socket.create_connection(("127.0.0.1", self.port), timeout=5) as client:
            client.sendall(b"POST /upload HTTP/1.1\r\nHost: localhost\r\n"
                           b"Content-Type: multipart/form-data; boundary=CaseBoundary123\r\n\r\n")
            client.settimeout(5)
            response = client.recv(4096)
        self.assertIn(b" 400 ", response)
        self.assert_valid_upload()

    def test_duplicate_identical_content_length_is_rejected(self):
        self.assert_ambiguous_framing_rejected(b"Content-Length: 10\r\nContent-Length: 10\r\n")

    def test_duplicate_conflicting_content_length_is_rejected(self):
        self.assert_ambiguous_framing_rejected(b"Content-Length: 10\r\nContent-Length: 20\r\n")

    def test_content_length_with_transfer_encoding_is_rejected(self):
        self.assert_ambiguous_framing_rejected(b"Content-Length: 10\r\nTransfer-Encoding: chunked\r\n")

    def test_content_length_shorter_than_multipart_body(self):
        archive = self.make_valid_swu()
        body = self.multipart_body(archive.read_bytes())
        log_start = len(self.server_log())
        short_body = body[:-20]
        request = (b"POST /upload HTTP/1.1\r\nHost: localhost\r\n"
                   b"Content-Type: multipart/form-data; boundary=CaseBoundary123\r\n"
                   + f"Content-Length: {len(short_body)}\r\n".encode()
                   + b"Connection: close\r\n\r\n" + body)
        response = self.raw_request(request)
        self.assertIn(b" 400 ", response.split(b"\r\n", 1)[0])
        self.assert_installer_log("Waiting for requests...", start=log_start)
        log_start = len(self.server_log())
        self.assertEqual(self.upload("-F", f"file=@{archive}"), 200)
        self.assert_installer_log("SWUPDATE successful !", start=log_start)

    def test_content_length_longer_than_multipart_body(self):
        archive = self.make_valid_swu()
        body = self.multipart_body(archive.read_bytes())
        log_start = len(self.server_log())
        headers = (b"POST /upload HTTP/1.1\r\nHost: localhost\r\n"
                   b"Content-Type: multipart/form-data; boundary=CaseBoundary123\r\n"
                   + f"Content-Length: {len(body) + 100}\r\n".encode()
                   + b"Connection: close\r\n\r\n")
        with socket.create_connection(("127.0.0.1", self.port), timeout=5) as client:
            client.settimeout(5)
            client.sendall(headers + body)
            client.shutdown(socket.SHUT_WR)
            response = client.recv(4096)
        self.assertTrue(not response or response.startswith((b"HTTP/1.1 400 ", b"HTTP/1.0 400 ")),
                        f"Unexpected response: {response!r}")
        self.assert_installer_log("Waiting for requests...", start=log_start)
        log_start = len(self.server_log())
        self.assertEqual(self.upload("-F", f"file=@{archive}"), 200)
        self.assert_installer_log("SWUPDATE successful !", start=log_start)

    def test_waits_for_http_body_after_closing_boundary(self):
        archive = self.make_valid_swu()
        body = self.multipart_body(archive.read_bytes())
        epilogue = b"multipart epilogue"
        connection = http.client.HTTPConnection("127.0.0.1", self.port, timeout=5)
        self.addCleanup(connection.close)
        connection.request("POST", "/upload", body, {
            "Content-Type": "multipart/form-data; boundary=CaseBoundary123",
            "Content-Length": str(len(body) + len(epilogue)),
        })
        self.assertFalse(select.select([connection.sock], [], [], 0.5)[0],
                         "Server responded before receiving the declared HTTP body")
        connection.send(epilogue)
        response = connection.getresponse()
        self.assertEqual(response.status, 200)
        response.read()
        self.assert_installer_log("SWUPDATE successful !")

    def test_disconnect_before_declared_content_length_allows_next_upload(self):
        archive = self.make_valid_swu(payload=b"binary data\x00" * 1024)
        body = self.multipart_body(archive.read_bytes())
        headers = (b"POST /upload HTTP/1.1\r\nHost: localhost\r\n"
                   b"Content-Type: multipart/form-data; boundary=CaseBoundary123\r\n"
                   + f"Content-Length: {len(body) + 100}\r\n\r\n".encode())
        with socket.create_connection(("127.0.0.1", self.port), timeout=5) as client:
            client.sendall(headers + body[:len(body) // 2])
            self.assert_installer_log("Software Update started")
            log_start = len(self.server_log())
        self.assert_installer_log("Error happened. Not installing")
        self.assert_installer_log("Waiting for requests...", start=log_start)
        log_start = len(self.server_log())
        self.assertEqual(self.upload("-F", f"file=@{archive}"), 200)
        self.assert_installer_log("SWUPDATE successful !", start=log_start)

    def test_negative_content_length_is_rejected_and_server_recovers(self):
        request = (b"POST /upload HTTP/1.1\r\nHost: localhost\r\n"
                   b"Content-Type: multipart/form-data; boundary=CaseBoundary123\r\n"
                   b"Content-Length: -1\r\nConnection: close\r\n\r\n")
        response = self.raw_request(request)
        self.assertTrue(not response or response.startswith((b"HTTP/1.1 400 ", b"HTTP/1.0 400 ")),
                        f"Unexpected response: {response!r}")
        self.assert_valid_upload()

    def test_swu_with_split_closing_boundary(self):
        archive = self.make_valid_swu()
        body = self.multipart_body(archive.read_bytes())
        end = b"--CaseBoundary123--\r\n"
        connection = http.client.HTTPConnection("127.0.0.1", self.port, timeout=5)
        self.addCleanup(connection.close)
        connection.putrequest("POST", "/upload")
        connection.putheader("Content-Type", "multipart/form-data; boundary=CaseBoundary123")
        connection.putheader("Content-Length", str(len(body)))
        connection.endheaders()
        connection.send(body[:-len(end)])
        for byte in end:
            connection.send(bytes([byte]))
            time.sleep(0.01)
        response = connection.getresponse()
        self.assertEqual(response.status, 200)
        response.read()
        self.assert_installer_log("SWUPDATE successful !")

    def test_split_multipart_headers_keep_correct_upload_length(self):
        archive = self.make_valid_swu()
        body = self.multipart_body(archive.read_bytes())
        header_end = body.index(b"\r\n\r\n") + 4
        connection = http.client.HTTPConnection("127.0.0.1", self.port, timeout=5)
        self.addCleanup(connection.close)
        connection.putrequest("POST", "/upload")
        connection.putheader("Content-Type", "multipart/form-data; boundary=CaseBoundary123")
        connection.putheader("Content-Length", str(len(body)))
        connection.endheaders()
        for offset in range(0, header_end, 16):
            connection.send(body[offset:min(offset + 16, header_end)])
            time.sleep(0.01)
        connection.send(body[header_end:])
        response = connection.getresponse()
        self.assertEqual(response.status, 200)
        self.assertIn(f"{archive.stat().st_size} bytes".encode(), response.read())
        self.assert_installer_log("SWUPDATE successful !")

    # Interrupted, slow and repeated uploads.

    def test_multiple_uploads_on_same_server(self):
        for number in range(3):
            with self.subTest(upload=number + 1):
                archive = self.make_valid_swu(payload=f"upload {number + 1}\n".encode())
                log_start = len(self.server_log())
                self.assertEqual(self.upload("-F", f"file=@{archive}"), 200)
                self.assert_installer_log("SWUPDATE successful !", start=log_start)
                self.assert_installer_log("Waiting for requests...", start=log_start)

    def test_parallel_upload_attempt_then_valid_upload(self):
        archive = self.make_valid_swu()
        body = self.multipart_body(archive.read_bytes())
        connection = http.client.HTTPConnection("127.0.0.1", self.port, timeout=5)
        self.addCleanup(connection.close)
        connection.putrequest("POST", "/upload")
        connection.putheader("Content-Type", "multipart/form-data; boundary=CaseBoundary123")
        connection.putheader("Content-Length", str(len(body)))
        connection.endheaders()
        connection.send(body[:160])
        self.assert_installer_log("Software Update started")

        self.assertEqual(self.upload("-F", f"file=@{archive}"), 500)
        log_start = len(self.server_log())
        connection.send(body[160:])
        response = connection.getresponse()
        self.assertEqual(response.status, 200)
        response.read()
        self.assert_installer_log("SWUPDATE successful !", start=log_start)
        self.assert_installer_log("Waiting for requests...", start=log_start)

        log_start = len(self.server_log())
        self.assertEqual(self.upload("-F", f"file=@{archive}"), 200)
        self.assert_installer_log("SWUPDATE successful !", start=log_start)

    def test_rejected_request_does_not_prevent_next_upload(self):
        self.assert_media_type_rejected("text/plain")
        self.assert_valid_upload()

    def test_interrupted_upload_does_not_prevent_next_upload(self):
        archive = self.make_valid_swu()
        body = self.multipart_body(archive.read_bytes())
        headers = (
            "POST /upload HTTP/1.1\r\n"
            "Host: 127.0.0.1\r\n"
            "Content-Type: multipart/form-data; boundary=CaseBoundary123\r\n"
            f"Content-Length: {len(body)}\r\n\r\n"
        ).encode("ascii")
        with socket.create_connection(("127.0.0.1", self.port), timeout=5) as client:
            client.sendall(headers + body[:160])
        self.assert_installer_log("Error happened. Not installing")
        self.assertEqual(self.upload_body(body), 200)
        self.assert_installer_log("SWUPDATE successful !")

    def test_disconnect_during_multipart_headers_allows_next_upload(self):
        with socket.create_connection(("127.0.0.1", self.port), timeout=5) as client:
            client.sendall(b"POST /upload HTTP/1.1\r\nHost: localhost\r\n"
                           b"Content-Type: multipart/form-data; boundary=CaseBoundary123\r\n"
                           b"Content-Length: 1000\r\n\r\n--CaseBoundary123\r\n"
                           b"Content-Disposition: form-data; name=\"file")
        self.assert_valid_upload()

    def test_slow_upload_is_processed_successfully(self):
        archive = self.make_valid_swu()
        body = self.multipart_body(archive.read_bytes())
        connection = http.client.HTTPConnection("127.0.0.1", self.port, timeout=10)
        self.addCleanup(connection.close)
        connection.putrequest("POST", "/upload")
        connection.putheader("Content-Type", "multipart/form-data; boundary=CaseBoundary123")
        connection.putheader("Content-Length", str(len(body)))
        connection.endheaders()
        for offset in range(0, len(body), 64):
            connection.send(body[offset:offset + 64])
            time.sleep(0.01)
        response = connection.getresponse()
        self.assertEqual(response.status, 200)
        response.read()
        self.assert_installer_log("SWUPDATE successful !")

    def test_stalled_upload_times_out_and_server_recovers(self):
        archive = self.make_valid_swu()
        body = self.multipart_body(archive.read_bytes())
        with socket.create_connection(("127.0.0.1", self.port), timeout=5) as client:
            client.settimeout(6)
            headers = (b"POST /upload HTTP/1.1\r\nHost: localhost\r\n"
                       b"Content-Type: multipart/form-data; boundary=CaseBoundary123\r\n"
                       + f"Content-Length: {len(body)}\r\n\r\n".encode())
            client.sendall(headers + body[:160])
            response = client.recv(4096)
        self.assertIn(b" 408 ", response.split(b"\r\n", 1)[0])
        self.assert_installer_log("Error happened. Not installing")
        self.assertEqual(self.upload("-F", f"file=@{archive}"), 200)
        self.assert_installer_log("SWUPDATE successful !")

    def test_stalled_after_boundary_times_out_and_server_recovers(self):
        archive = self.make_valid_swu()
        body = self.multipart_body(archive.read_bytes())
        connection = http.client.HTTPConnection("127.0.0.1", self.port, timeout=6)
        self.addCleanup(connection.close)
        log_start = len(self.server_log())
        connection.request("POST", "/upload", body, {
            "Content-Type": "multipart/form-data; boundary=CaseBoundary123",
            "Content-Length": str(len(body) + 100),
        })
        self.assertEqual(connection.getresponse().status, 408)
        self.assert_installer_log("Waiting for requests...", start=log_start)
        log_start = len(self.server_log())
        self.assertEqual(self.upload("-F", f"file=@{archive}"), 200)
        self.assert_installer_log("SWUPDATE successful !", start=log_start)

    # Archive validation and file installation.

    def test_invalid_swu_is_rejected_by_installer(self):
        archive = self.root / "invalid.swu"
        archive.write_text("invalid SWU\n")
        self.assertEqual(self.upload("-F", f"file=@{archive}"), 200)
        self.assert_installer_log("Error happened. Not installing")

    def test_empty_swu_is_rejected_by_installer(self):
        self.assertEqual(self.upload_body(self.multipart_body(b"")), 200)
        self.assert_installer_log("Error happened. Not installing")

    def test_large_swu_is_processed_successfully(self):
        archive = self.make_valid_swu(payload=b"test data\n" * 131072)
        self.assertEqual(self.upload("-F", f"file=@{archive}"), 200)
        self.assert_installer_log("SWUPDATE successful !")

    def test_invalid_description_is_rejected_by_installer(self):
        archive = self.make_valid_swu(description=b"this is not a valid sw-description\n")
        self.assertEqual(self.upload("-F", f"file=@{archive}"), 200)
        self.assert_installer_log("Error happened. Not installing")

    def test_missing_payload_is_rejected_by_installer(self):
        archive = self.make_valid_swu(include_payload=False)
        self.assertEqual(self.upload("-F", f"file=@{archive}"), 200)
        self.assert_installer_log("Error happened. Not installing")

    def test_description_size_below_limit(self):
        self.check_description_size(DESCRIPTION_SIZE_LIMIT - 1, "SWUPDATE successful !")

    def test_description_size_at_limit(self):
        self.check_description_size(DESCRIPTION_SIZE_LIMIT, "Error happened. Not installing")

    def test_description_size_above_limit(self):
        self.check_description_size(DESCRIPTION_SIZE_LIMIT + 1, "Error happened. Not installing")

    def test_install_file_to_temporary_directory(self):
        if "rawfile" not in self.server_log():
            self.skipTest("SWUpdate build does not provide the rawfile handler")
        target = self.root / "installed-file"
        payload = b"installed by SWUpdate\n"
        archive = self.make_valid_swu(destination=target, payload=payload)
        self.assertEqual(self.upload("-F", f"file=@{archive}"), 200)
        self.assert_installer_log("SWUPDATE successful !")
        self.assertEqual(target.read_bytes(), payload)

    def test_install_file_containing_format_strings_and_quotes(self):
        if "rawfile" not in self.server_log():
            self.skipTest("SWUpdate build does not provide the rawfile handler")
        target = self.root / "installed-special"
        payload = b'Literal %s %p %% and "quotes" + \' + "\' + \'" + (parentheses)\n'
        archive = self.make_valid_swu(destination=target, payload=payload)
        self.assertEqual(self.upload_body(self.multipart_body(archive.read_bytes())), 200)
        self.assert_installer_log("SWUPDATE successful !")
        self.assertEqual(target.read_bytes(), payload)

    def test_install_file_containing_boundary_text(self):
        if "rawfile" not in self.server_log():
            self.skipTest("SWUpdate build does not provide the rawfile handler")
        target = self.root / "installed-file"
        payload = b"before CaseBoundary123 and --CaseBoundary123 after\n"
        archive = self.make_valid_swu(destination=target, payload=payload)
        self.assertEqual(self.upload("-F", f"file=@{archive}"), 200)
        self.assert_installer_log("SWUPDATE successful !")
        self.assertEqual(target.read_bytes(), payload)

    def test_install_binary_with_split_boundary_lookalike(self):
        if "rawfile" not in self.server_log():
            self.skipTest("SWUpdate build does not provide the rawfile handler")
        target = self.root / "installed-binary"
        payload = b"binary\x00\xff\r\n--CaseBoundary123X\x00end"
        body = self.multipart_body(self.make_valid_swu(destination=target, payload=payload).read_bytes())
        split = body.index(payload) + payload.index(b"Boundary") + 4
        connection = http.client.HTTPConnection("127.0.0.1", self.port, timeout=5)
        self.addCleanup(connection.close)
        connection.putrequest("POST", "/upload")
        connection.putheader("Content-Type", "multipart/form-data; boundary=CaseBoundary123")
        connection.putheader("Content-Length", str(len(body)))
        connection.endheaders()
        connection.send(body[:split])
        time.sleep(0.1)
        connection.send(body[split:])
        response = connection.getresponse()
        self.assertEqual(response.status, 200)
        response.read()
        self.assert_installer_log("SWUPDATE successful !")
        self.assertEqual(target.read_bytes(), payload)

    def test_install_file_with_binary_data_and_null_bytes(self):
        if "rawfile" not in self.server_log():
            self.skipTest("SWUpdate build does not provide the rawfile handler")
        target = self.root / "installed-binary"
        payload = bytes(range(256)) * 16 + b"\x00\xff\x00"
        archive = self.make_valid_swu(destination=target, payload=payload)
        self.assertEqual(self.upload("-F", f"file=@{archive}"), 200)
        self.assert_installer_log("SWUPDATE successful !")
        self.assertEqual(target.read_bytes(), payload)

    # Resource limits, cleanup and installation failures.

    def test_resource_repeated_connections_and_uploads(self):
        descriptors, baseline = self.idle_webserver_descriptors()
        archive = self.make_valid_swu()
        for _ in range(12):
            with urllib.request.urlopen(self.url + "/index.html", timeout=5) as response:
                self.assertEqual(response.read().decode(), self.temp.name)
            log_start = len(self.server_log())
            self.assertEqual(self.upload("-F", f"file=@{archive}"), 200)
            self.assert_installer_log("SWUPDATE successful !", start=log_start)
            self.assert_installer_log("Waiting for requests...", start=log_start)
        deadline = time.monotonic() + 5
        while time.monotonic() < deadline and len(list(descriptors.iterdir())) > baseline:
            time.sleep(0.1)
        self.assertLessEqual(len(list(descriptors.iterdir())), baseline)

    def test_resource_aborted_uploads_release_connections(self):
        descriptors, baseline = self.idle_webserver_descriptors()
        body = self.multipart_body(self.make_valid_swu().read_bytes())
        for _ in range(8):
            log_start = len(self.server_log())
            with socket.create_connection(("127.0.0.1", self.port), timeout=5) as client:
                client.sendall(b"POST /upload HTTP/1.1\r\nHost: localhost\r\n"
                               b"Content-Type: multipart/form-data; boundary=CaseBoundary123\r\n"
                               + f"Content-Length: {len(body)}\r\n\r\n".encode() + body[:160])
                self.assert_installer_log("Software Update started", start=log_start)
            self.assert_installer_log("Waiting for requests...", start=log_start)
        deadline = time.monotonic() + 5
        while time.monotonic() < deadline and len(list(descriptors.iterdir())) > baseline:
            time.sleep(0.1)
        self.assertLessEqual(len(list(descriptors.iterdir())), baseline)
        self.assert_valid_upload()

    def test_resource_parallel_connections(self):
        def fetch(_):
            with urllib.request.urlopen(self.url + "/index.html", timeout=5) as response:
                return response.read().decode()
        with concurrent.futures.ThreadPoolExecutor(max_workers=8) as pool:
            self.assertEqual(list(pool.map(fetch, range(32))), [self.temp.name] * 32)
        self.assert_valid_upload()

    def test_install_resource_missing_destination_and_recovery(self):
        if "rawfile" not in self.server_log():
            self.skipTest("SWUpdate build does not provide the rawfile handler")
        target = self.root / "missing-directory" / "file"
        archive = self.make_valid_swu(destination=target)
        log_start = len(self.server_log())
        self.assertEqual(self.upload("-F", f"file=@{archive}"), 200)
        self.assert_installer_log(f"I cannot open {target} {errno.ENOENT}", start=log_start)
        self.assert_installer_log("Installation failed !", start=log_start)
        self.assert_installer_log("Waiting for requests...", start=log_start)
        self.assertFalse(target.exists())
        self.assert_valid_upload()

    def test_install_resource_atomic_rename_failure_and_recovery(self):
        if "rawfile" not in self.server_log():
            self.skipTest("SWUpdate build does not provide the rawfile handler")
        target = self.root / "existing-directory"
        target.mkdir()
        archive = self.make_valid_swu(destination=target, properties={"atomic-install": "true"})
        log_start = len(self.server_log())
        self.assertEqual(self.upload("-F", f"file=@{archive}"), 200)
        self.assert_installer_log(f"Error renaming {target}.tmp to {target}:", start=log_start)
        self.assert_installer_log("Installation failed !", start=log_start)
        self.assert_installer_log("Waiting for requests...", start=log_start)
        self.assertTrue(target.is_dir())
        self.assertFalse(Path(str(target) + ".tmp").exists())
        self.assert_valid_upload()

    def test_resource_webserver_shutdown(self):
        pid = self.webserver_pid()
        os.kill(pid, signal.SIGTERM)
        try:
            self.process.wait(timeout=10)
        except subprocess.TimeoutExpired:
            self.fail("SWUpdate did not exit after webserver shutdown")
        with socket.socket() as sock:
            sock.settimeout(1)
            self.assertNotEqual(sock.connect_ex(("127.0.0.1", self.port)), 0)
        self.assertIn(f"Child {pid}(webserver)", self.server_log())


class RestartTest(unittest.TestCase):
    setUp = UploadTest.setUp
    stop_server = UploadTest.stop_server
    server_log = UploadTest.server_log
    raw_request = UploadTest.raw_request

    # Fixture and assertion helpers.

    def request(self, method="POST", path="/restart", body=None, headers=None):
        connection = http.client.HTTPConnection("127.0.0.1", self.port, timeout=5)
        self.addCleanup(connection.close)
        connection.request(method, path, body=body, headers=headers or {})
        response = connection.getresponse()
        return response.status, response.read()

    def assert_restarts(self, count):
        contents = self.restart_marker.read_text() if self.restart_marker.exists() else ""
        self.assertEqual(contents, "x" * count, self.server_log())

    # Restart responses and command execution.

    def test_restart_post_executes_postupdate_once(self):
        status, body = self.request()
        self.assertEqual((status, body), (201, b"Device will reboot now.\n"))
        self.assert_restarts(1)

    def test_restart_postupdate_failure(self):
        status, body = self.request()
        self.assertEqual((status, body), (500, b"Failed to queue command\n"))

    # Methods, paths and request bodies.

    def test_restart_other_methods_are_rejected(self):
        for method in ("GET", "HEAD", "PUT", "PATCH", "DELETE", "OPTIONS", "TRACE"):
            with self.subTest(method=method):
                connection = http.client.HTTPConnection("127.0.0.1", self.port, timeout=5)
                self.addCleanup(connection.close)
                connection.request(method, "/restart")
                response = connection.getresponse()
                self.assertEqual(response.status, 405)
                self.assertEqual(response.getheader("Allow"), "POST")
                response.read()
                connection.close()
                self.assert_restarts(0)
        self.assertEqual(self.request()[0], 201)
        self.assert_restarts(1)

    def test_restart_head_response_has_no_body(self):
        response = self.raw_request(b"HEAD /restart HTTP/1.1\r\nHost: localhost\r\n"
                                    b"Connection: close\r\n\r\n")
        headers, separator, body = response.partition(b"\r\n\r\n")
        self.assertIn(b" 405 ", headers.split(b"\r\n", 1)[0])
        self.assertIn(b"allow: post\r\n", headers.lower() + b"\r\n")
        self.assertEqual(separator, b"\r\n\r\n")
        self.assertEqual(body, b"")
        self.assert_restarts(0)

    def test_restart_content_types_and_bodies(self):
        for count, (content_type, body) in enumerate((
            ("application/json", b'{}'),
            ("text/plain", b"restart"),
            ("application/octet-stream", b"\x00\xff"),
        ), start=1):
            with self.subTest(content_type=content_type):
                self.assertEqual(self.request(body=body, headers={"Content-Type": content_type})[0], 201)
                self.assert_restarts(count)

    def test_restart_special_characters_in_body_query_and_headers(self):
        cases = (
            ("/restart", b'"', {}),
            ("/restart", b"'", {}),
            ("/restart", b"%s %n $(touch marker) <>&", {}),
            ("/restart?value=%22%27%25", b"", {"X-Extra": "\"' %s %n"}),
        )
        for count, (path, body, headers) in enumerate(cases, start=1):
            with self.subTest(path=path, body=body):
                self.assertEqual(self.request(path=path, body=body, headers=headers)[0], 201)
                self.assert_restarts(count)

    def test_restart_path_variants(self):
        for path in ("/restart/", "/restart/extra", "/restart-other", "/Restart",
                     "/restart/%22", "/restart/%27"):
            with self.subTest(path=path):
                self.assertEqual(self.request(path=path)[0], 404)
                self.assert_restarts(0)
        self.assertEqual(self.request(path="/restart?source=test")[0], 201)
        self.assert_restarts(1)

    def test_restart_parent_directory_paths_are_rejected(self):
        for path in ("/restart/../../", "/restart/%2e%2e/%2e%2e/"):
            with self.subTest(path=path):
                self.assertEqual(self.request(path=path)[0], 400)
                self.assert_restarts(0)
        self.assertEqual(self.request()[0], 201)
        self.assert_restarts(1)

    # Authentication and origin checks.

    def test_restart_origin_validation(self):
        self.assertEqual(self.request(headers={"Origin": "http://untrusted.invalid"})[0], 403)
        self.assert_restarts(0)
        self.assertEqual(self.request(headers={"Origin": self.url})[0], 201)
        self.assert_restarts(1)

    def test_restart_digest_unauthenticated_is_rejected(self):
        self.assertEqual(self.request()[0], 401)
        self.assert_restarts(0)

    def test_restart_digest_valid_credentials(self):
        result = subprocess.run(
            ["curl", "-sS", "--max-time", "5", "--digest", "-u", "testuser:testpass",
             "-o", "/dev/null", "-w", "%{http_code}", "-X", "POST", self.url + "/restart"],
            capture_output=True, text=True, timeout=7,
        )
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stdout, "201")
        self.assert_restarts(1)

    # Request framing and incomplete bodies.

    def test_restart_waits_for_declared_content_length(self):
        with socket.create_connection(("127.0.0.1", self.port), timeout=5) as client:
            client.sendall(b"POST /restart HTTP/1.1\r\nHost: localhost\r\n"
                           b"Content-Length: 4\r\nConnection: close\r\n\r\nab")
            self.assertFalse(select.select([client], [], [], 0.3)[0],
                             "Server replied before receiving the declared body")
            self.assert_restarts(0)
            client.sendall(b"cd")
            response = http.client.HTTPResponse(client)
            response.begin()
            self.assertEqual(response.status, 201)
            response.read()
        self.assert_restarts(1)

    def test_restart_incomplete_body_does_not_execute(self):
        with socket.create_connection(("127.0.0.1", self.port), timeout=5) as client:
            client.sendall(b"POST /restart HTTP/1.1\r\nHost: localhost\r\n"
                           b"Content-Length: 10\r\n\r\nab")
        self.assertEqual(self.request()[0], 201)
        self.assert_restarts(1)

    def test_restart_ambiguous_request_framing_is_rejected(self):
        for headers in (
            b"Content-Length: -1\r\n",
            b"Content-Length: 4\r\nContent-Length: 4\r\n",
            b"Content-Length: 4\r\nContent-Length: 8\r\n",
            b"Content-Length: 4\r\nTransfer-Encoding: chunked\r\n",
        ):
            with self.subTest(headers=headers):
                with socket.create_connection(("127.0.0.1", self.port), timeout=5) as client:
                    client.sendall(b"POST /restart HTTP/1.1\r\nHost: localhost\r\n" + headers
                                   + b"Connection: close\r\n\r\n")
                    client.shutdown(socket.SHUT_WR)
                    response = client.recv(4096)
                self.assertTrue(not response or response.startswith((b"HTTP/1.1 400 ", b"HTTP/1.0 400 ")),
                                response)
                self.assert_restarts(0)
        self.assertEqual(self.request()[0], 201)
        self.assert_restarts(1)


if __name__ == "__main__":
    unittest.main(verbosity=2)
