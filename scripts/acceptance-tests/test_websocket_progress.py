#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Michael Glembotzki <Michael.Glembotzki@iris-sensing.com>
# SPDX-License-Identifier: GPL-2.0-or-later
"""Integration tests for the SWUpdate WebSocket progress connection.

Usage: test_websocket_progress.py /path/to/swupdate [unittest arguments]
"""

import base64
import hashlib
import http.client
import json
import os
from pathlib import Path
import shutil
import socket
import struct
import subprocess
import time
import unittest
import urllib.request
from unittest.mock import Mock, patch

import test_http_upload as fixture


class WebSocket:
    def __init__(self, port, path='/ws', headers=None, first_frame=b''):
        self.sock = socket.create_connection(('127.0.0.1', port), timeout=5)
        self.sock.settimeout(5)
        self.stream = self.sock.makefile('rb')
        self.key = base64.b64encode(os.urandom(16)).decode()
        lines = [f'GET {path} HTTP/1.1', f'Host: 127.0.0.1:{port}',
                 'Upgrade: websocket', 'Connection: Upgrade',
                 f'Sec-WebSocket-Key: {self.key}', 'Sec-WebSocket-Version: 13']
        lines.extend(f'{name}: {value}' for name, value in (headers or {}).items())
        self.sock.sendall(('\r\n'.join(lines) + '\r\n\r\n').encode() + first_frame)
        status = self.stream.readline().decode('ascii').strip()
        self.status = int(status.split()[1])
        self.headers = {}
        while True:
            line = self.stream.readline()
            if line in (b'\r\n', b''):
                break
            name, value = line.decode('ascii').split(':', 1)
            self.headers[name.lower()] = value.strip()

    @staticmethod
    def encode(opcode, payload=b'', final=True):
        mask = os.urandom(4)
        length = len(payload)
        if length < 126:
            size = bytes([0x80 | length])
        elif length < 65536:
            size = bytes([0xfe]) + struct.pack('!H', length)
        else:
            size = bytes([0xff]) + struct.pack('!Q', length)
        encoded = bytes(byte ^ mask[i % 4] for i, byte in enumerate(payload))
        return bytes([(0x80 if final else 0) | opcode]) + size + mask + encoded

    def send(self, opcode, payload=b'', final=True):
        self.sock.sendall(self.encode(opcode, payload, final))

    def frame(self):
        head = self.stream.read(2)
        if len(head) != 2:
            raise EOFError('WebSocket closed')
        opcode = head[0] & 15
        length = head[1] & 127
        if length == 126:
            length = struct.unpack('!H', self.stream.read(2))[0]
        elif length == 127:
            length = struct.unpack('!Q', self.stream.read(8))[0]
        if head[1] & 128:
            raise AssertionError('Server frames must not be masked')
        payload = self.stream.read(length)
        if len(payload) != length:
            raise EOFError('Truncated WebSocket frame')
        return opcode, payload

    def close(self):
        self.stream.close()
        self.sock.close()


class WebSocketProgressTest(unittest.TestCase):
    setUp = fixture.UploadTest.setUp
    stop_server = fixture.UploadTest.stop_server
    server_log = fixture.UploadTest.server_log
    make_description = fixture.UploadTest.make_description
    make_valid_swu = fixture.UploadTest.make_valid_swu
    multipart_body = fixture.UploadTest.multipart_body
    upload = fixture.UploadTest.upload
    assert_installer_log = fixture.UploadTest.assert_installer_log
    skip_if_mongoose_backend = fixture.UploadTest.skip_if_mongoose_backend
    webserver_pid = fixture.UploadTest.webserver_pid
    idle_webserver_descriptors = fixture.UploadTest.idle_webserver_descriptors

    # Fixture and assertion helpers.

    def configure_test_server(self, env):
        if self._testMethodName == 'test_origin_config_explicit':
            return ' --allowed-origin http://trusted.invalid'
        if self._testMethodName == 'test_origin_config_wildcard':
            return ' --allowed-origin *'
        if self._testMethodName == 'test_progress_ipc_disconnect_and_reconnect':
            compiler = shutil.which('cc')
            if not compiler:
                self.skipTest('C compiler required for isolated IPC fault injection')
            source = self.root / 'progress_fault.c'
            library = self.root / 'progress_fault.so'
            source.write_text(r'''
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
ssize_t read(int fd, void *buf, size_t count) {
    static ssize_t (*real_read)(int, void *, size_t);
    static int injected;
    struct sockaddr_un peer;
    socklen_t len = sizeof(peer);
    const char *trigger = getenv("SWUPDATE_TEST_PROGRESS_FAULT");
    if (!real_read) real_read = dlsym(RTLD_NEXT, "read");
    memset(&peer, 0, sizeof(peer));
    if (!injected && trigger && count > 2048 && access(trigger, F_OK) == 0 &&
        getpeername(fd, (struct sockaddr *)&peer, &len) == 0 &&
        peer.sun_family == AF_UNIX && strstr(peer.sun_path, "/swupdateprog")) {
        injected = 1;
        unlink(trigger);
        shutdown(fd, SHUT_RDWR);
        errno = ECONNRESET;
        return -1;
    }
    return real_read(fd, buf, count);
}
''')
            subprocess.run([compiler, '-shared', '-fPIC', '-o', str(library), str(source), '-ldl'],
                           check=True, capture_output=True)
            env['SWUPDATE_TEST_PROGRESS_FAULT'] = str(self.root / 'progress-fault-trigger')
            env['LD_PRELOAD'] = str(library) + (':' + env['LD_PRELOAD'] if env.get('LD_PRELOAD') else '')
        return ''

    def ws(self, path='/ws', headers=None, first_frame=b''):
        conn = WebSocket(self.port, path, headers, first_frame)
        self.addCleanup(conn.close)
        return conn

    def assert_server_healthy(self):
        with urllib.request.urlopen(self.url + '/index.html', timeout=5) as response:
            self.assertEqual(response.read().decode(), self.temp.name)

    def assert_auth_server_responds(self):
        connection = http.client.HTTPConnection('127.0.0.1', self.port, timeout=5)
        self.addCleanup(connection.close)
        connection.request('GET', '/index.html')
        response = connection.getresponse()
        self.assertEqual(response.status, 401)
        response.read()

    def assert_no_http_action(self, start):
        self.assertFalse(self.restart_marker.exists(), 'Post-update command was executed')
        self.assertNotIn('Software Update started', self.server_log()[start:])

    def assert_ws_ping(self, ws):
        ws.send(9, b'mixed-protocol')
        for _ in range(50):
            opcode, payload = ws.frame()
            if opcode == 10 and payload == b'mixed-protocol':
                return
            if opcode == 9:
                ws.send(10, payload)
        self.fail('No pong after mixed-protocol input')

    def raw_upgrade(self, request):
        with socket.create_connection(('127.0.0.1', self.port), timeout=3) as client:
            client.settimeout(3)
            try:
                client.sendall(request)
                return client.recv(4096)
            except (BrokenPipeError, ConnectionResetError):
                # A rejected upgrade may close without an HTTP response.
                # Callers still check the response and server health.
                return b''

    def assert_protocol_error(self, ws):
        deadline = time.monotonic() + 1
        while True:
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                break
            ws.sock.settimeout(remaining)
            try:
                opcode, _ = ws.frame()
            except (EOFError, ConnectionResetError):
                return
            except TimeoutError:
                break
            if opcode == 8:
                return
            # Progress/log frames may already be queued ahead of the close.
        self.fail('Invalid WebSocket frame left the connection open')

    def upload_and_collect(self, conn, archive=None, expected='SUCCESS'):
        # The progress subscription reconnects at one-second intervals.
        time.sleep(1.1)
        archive = archive or self.make_valid_swu()
        start = len(self.server_log())
        self.assertEqual(self.upload('-F', f'file=@{archive}'), 200)
        self.assert_installer_log('Waiting for requests...', start=start)
        messages = []
        deadline = time.monotonic() + 8
        while time.monotonic() < deadline:
            opcode, payload = conn.frame()
            if opcode == 9:
                conn.send(10, payload)
                continue
            self.assertEqual(opcode, 1)
            message = json.loads(payload)
            messages.append(message)
            if message.get('type') == 'status' and message.get('status') == expected:
                return messages
        self.fail(f'Missing {expected} progress event: {messages}')

    def collect_status(self, conn, status, require_running=False):
        events = []
        deadline = time.monotonic() + 8
        while time.monotonic() < deadline:
            opcode, payload = conn.frame()
            if opcode == 9:
                conn.send(10, payload)
                continue
            self.assertEqual(opcode, 1)
            try:
                event = json.loads(payload)
            except json.JSONDecodeError as error:
                self.fail(f'Invalid WebSocket JSON: {payload!r} ({error})')
            events.append(event)
            statuses = [item.get('status') for item in events if item.get('type') == 'status']
            if status in statuses and (not require_running or 'RUN' in statuses):
                return events
        self.fail(f'Missing {status} progress event: {events}')

    def start_partial_upload(self, archive):
        body = self.multipart_body(archive.read_bytes())
        connection = http.client.HTTPConnection('127.0.0.1', self.port, timeout=5)
        self.addCleanup(connection.close)
        start = len(self.server_log())
        connection.putrequest('POST', '/upload')
        connection.putheader('Content-Type', 'multipart/form-data; boundary=CaseBoundary123')
        connection.putheader('Content-Length', str(len(body)))
        connection.endheaders()
        connection.send(body[:160])
        self.assert_installer_log('Software Update started', start=start)
        return connection, body[160:], start

    def finish_partial_upload(self, connection, remaining, start):
        connection.send(remaining)
        response = connection.getresponse()
        self.assertEqual(response.status, 200)
        response.read()
        self.assert_installer_log('SWUPDATE successful !', start=start)
        self.assert_installer_log('Waiting for requests...', start=start)

    def completed_upload(self, ws, archive):
        start = len(self.server_log())
        self.assertEqual(self.upload('-F', f'file=@{archive}'), 200)
        self.assert_installer_log('SWUPDATE successful !', start=start)
        self.assert_installer_log('Waiting for requests...', start=start)
        return self.collect_status(ws, 'SUCCESS', require_running=True)

    def digest_authorization(self, path):
        challenge = self.ws(path).headers['www-authenticate']
        params = urllib.request.parse_keqv_list(urllib.request.parse_http_list(challenge.removeprefix('Digest ')))
        passwords = urllib.request.HTTPPasswordMgrWithDefaultRealm()
        passwords.add_password('testrealm', self.url, 'testuser', 'testpass')
        handler = urllib.request.HTTPDigestAuthHandler(passwords)
        request = urllib.request.Request(self.url + path, method='GET')
        return 'Digest ' + handler.get_authorization(request, params)

    def assert_invalid_utf8_frame(self, frame):
        ws = self.ws()
        ws.sock.sendall(frame)
        ws.sock.settimeout(1)
        try:
            opcode, payload = ws.frame()
        except (EOFError, ConnectionResetError):
            return
        except TimeoutError:
            self.fail('Invalid UTF-8 left the connection open')
        self.assertEqual(opcode, 8)
        self.assertEqual(payload[:2], struct.pack('!H', 1007),
                         'Invalid UTF-8 should close with code 1007')

    def assert_protocol_error_for_frame(self, frame):
        ws = self.ws()
        ws.sock.sendall(frame)
        self.assert_protocol_error(ws)

    # Upgrade handshake and request validation.

    def test_handshake_status_and_headers(self):
        ws = self.ws()
        self.assertEqual(ws.status, 101)
        self.assertEqual(ws.headers['upgrade'].lower(), 'websocket')
        self.assertIn('upgrade', ws.headers['connection'].lower())
        expected = base64.b64encode(hashlib.sha1((ws.key + '258EAFA5-E914-47DA-95CA-C5AB0DC85B11').encode()).digest()).decode()
        self.assertEqual(ws.headers['sec-websocket-accept'], expected)

    def test_handshake_query(self):
        self.assertEqual(self.ws('/ws?client=progress').status, 101)

    def test_handshake_legacy_and_arbitrary_paths(self):
        # The Python client uses /wss with --ssl and prepends --path. The
        # web app uses /<page-directory>/ws. Upgrades historically accept any URI.
        for path in ('/ws', '/wss', '/swupdate/wss', '/dashboard/ws',
                     '/swupdate/ws?client=progress', '/upload', '/restart', '/unrelated'):
            with self.subTest(path=path):
                ws = self.ws(path)
                self.assertEqual(ws.status, 101)
                self.assert_ws_ping(ws)
                ws.close()
        self.assert_server_healthy()

    def test_handshake_subprotocol(self):
        ws = self.ws(headers={'Sec-WebSocket-Protocol': 'progress'})
        self.assertEqual(ws.status, 101)
        self.assertEqual(ws.headers.get('sec-websocket-protocol'), 'progress')

    def test_handshake_without_upgrade_is_http(self):
        conn = http.client.HTTPConnection('127.0.0.1', self.port, timeout=5)
        self.addCleanup(conn.close)
        conn.request('GET', '/ws')
        response = conn.getresponse()
        self.assertEqual(response.status, 404)
        response.read()

    def test_security_handshake_required_headers_and_key(self):
        base = (b'GET /ws HTTP/1.1\r\nHost: localhost\r\n'
                b'Upgrade: websocket\r\nConnection: Upgrade\r\n'
                b'Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n'
                b'Sec-WebSocket-Version: 13\r\n\r\n')
        cases = {
            'missing upgrade': base.replace(b'Upgrade: websocket\r\n', b''),
            'missing connection upgrade': base.replace(b'Connection: Upgrade\r\n', b''),
            'missing key': base.replace(b'Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n', b''),
            'wrong version': base.replace(b'Version: 13', b'Version: 12'),
            'invalid key': base.replace(b'dGhlIHNhbXBsZSBub25jZQ==', b'not-base64'),
            'wrong key length': base.replace(b'dGhlIHNhbXBsZSBub25jZQ==', b'YQ=='),
            'invalid key padding': base.replace(b'dGhlIHNhbXBsZSBub25jZQ==', b'dGhlIHNhbXBsZSBub25jZR=='),
            'connection substring': base.replace(b'Connection: Upgrade', b'Connection: NotUpgrade'),
            'http 1.0': base.replace(b'HTTP/1.1', b'HTTP/1.0', 1),
        }
        for name, request in cases.items():
            with self.subTest(case=name):
                response = self.raw_upgrade(request)
                self.assertNotIn(b' 101 ', response.split(b'\r\n', 1)[0], response)
        self.assert_server_healthy()

    def test_handshake_connection_header_token_list(self):
        request = (b'GET /ws HTTP/1.1\r\nHost: localhost\r\n'
                   b'Upgrade: WebSocket\r\nConnection: keep-alive, Upgrade\r\n'
                   b'Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n'
                   b'Sec-WebSocket-Version: 13\r\n\r\n')
        self.assertIn(b' 101 ', self.raw_upgrade(request).split(b'\r\n', 1)[0])

    def test_security_upgrade_method(self):
        request = (b'GET /ws HTTP/1.1\r\nHost: localhost\r\n'
                   b'Upgrade: websocket\r\nConnection: Upgrade\r\n'
                   b'Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n'
                   b'Sec-WebSocket-Version: 13\r\nContent-Length: 0\r\n\r\n')
        with self.subTest(method='POST'):
            response = self.raw_upgrade(request.replace(b'GET ', b'POST ', 1))
            self.assertNotIn(b' 101 ', response.split(b'\r\n', 1)[0], response)
        self.assert_server_healthy()

    def test_security_large_and_incomplete_handshakes(self):
        with socket.create_connection(('127.0.0.1', self.port), timeout=3) as client:
            client.sendall(b'GET /ws HTTP/1.1\r\nHost: localhost\r\nX-Slow: ' + b'a' * 8192)
            self.assert_server_healthy()
        request = (b'GET /ws HTTP/1.1\r\nHost: localhost\r\nUpgrade: websocket\r\n'
                   b'Connection: Upgrade\r\nSec-WebSocket-Version: 13\r\n'
                   b'Sec-WebSocket-Key: ' + b'a' * 131072 + b'\r\n\r\n')
        response = self.raw_upgrade(request)
        self.assert_server_healthy()
        self.assertNotIn(b' 101 ', response.split(b'\r\n', 1)[0], response[:200])

    # Authentication, origins and reverse proxies.

    def test_digest_websocket_requires_authentication(self):
        self.assertEqual(self.ws().status, 401)

    def test_digest_websocket_accepts_valid_credentials(self):
        challenge = self.ws().headers['www-authenticate']
        params = urllib.request.parse_keqv_list(urllib.request.parse_http_list(challenge.removeprefix('Digest ')))
        passwords = urllib.request.HTTPPasswordMgrWithDefaultRealm()
        passwords.add_password('testrealm', self.url, 'testuser', 'testpass')
        handler = urllib.request.HTTPDigestAuthHandler(passwords)
        request = urllib.request.Request(self.url + '/ws', method='GET')
        authorization = 'Digest ' + handler.get_authorization(request, params)
        ws = self.ws(headers={'Authorization': authorization})
        self.assertEqual(ws.status, 101)
        ws.send(9, b'authenticated')
        self.assertEqual(ws.frame(), (10, b'authenticated'))

    def test_digest_websocket_replay_and_changed_target(self):
        authorization = self.digest_authorization('/ws?client=one')
        headers = {'Authorization': authorization}
        self.assertEqual(self.ws('/ws?client=two', headers).status, 401)
        self.assertEqual(self.ws('/other', headers).status, 401)
        self.assertEqual(self.ws('/ws?client=one', headers).status, 101)
        self.assertEqual(self.ws('/ws?client=one', headers).status, 401)
        self.assert_auth_server_responds()

    def test_digest_websocket_password_file_removed(self):
        authorization = self.digest_authorization('/ws')
        established = self.ws(headers={'Authorization': authorization})
        self.assertEqual(established.status, 101)
        (self.root / 'htdigest').unlink()
        self.assert_ws_ping(established)
        self.assertEqual(self.ws().status, 401)
        self.assert_auth_server_responds()

    def test_origin_config_explicit(self):
        self.assertEqual(self.ws(headers={'Origin': 'http://trusted.invalid'}).status, 101)
        for origin in ('http://untrusted.invalid', 'null'):
            with self.subTest(origin=origin):
                self.assertEqual(self.ws(headers={'Origin': origin}).status, 403)
        self.assertEqual(self.ws().status, 101)

    def test_origin_config_wildcard(self):
        for origin in ('http://untrusted.invalid', 'null'):
            with self.subTest(origin=origin):
                self.assertEqual(self.ws(headers={'Origin': origin}).status, 101)
        self.assertEqual(self.ws().status, 101)

    def test_origin_matches_public_proxy_host(self):
        for host in ('192.0.2.10', 'update.customer.example:8443'):
            for origin, expected in ((f'https://{host}', b'101'),
                                     ('https://untrusted.invalid', b'403')):
                with self.subTest(host=host, origin=origin):
                    request = (f'GET /ws HTTP/1.1\r\nHost: {host}\r\n'
                               f'Origin: {origin}\r\nUpgrade: websocket\r\n'
                               'Connection: Upgrade\r\nSec-WebSocket-Version: 13\r\n'
                               'Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n\r\n')
                    self.assertEqual(self.raw_upgrade(request.encode()).split(b' ')[1], expected)

    def test_security_websocket_cross_origin(self):
        ws = self.ws(headers={'Origin': 'http://untrusted.invalid'})
        self.assert_server_healthy()
        self.assertNotEqual(ws.status, 101, 'Untrusted origin can open the progress WebSocket')

    def test_security_cross_origin_cannot_read_upload_progress(self):
        trusted = self.ws(headers={'Origin': self.url})
        self.assertEqual(trusted.status, 101)
        foreign = self.ws(headers={'Origin': 'http://untrusted.invalid'})
        self.assertIn(foreign.status, (101, 403))
        trusted_events = self.upload_and_collect(trusted)
        self.assertTrue(any(event.get('status') == 'SUCCESS' for event in trusted_events))
        if foreign.status == 101:
            foreign_events = self.collect_status(foreign, 'SUCCESS')
            types = sorted({event.get('type') for event in foreign_events})
            self.fail(f'Untrusted origin received upload progress events: {types}')
        self.assert_server_healthy()

    # Control frames and connection close.

    def test_ping_pong(self):
        ws = self.ws()
        ws.send(9, b'progress-ping')
        self.assertEqual(ws.frame(), (10, b'progress-ping'))

    def test_empty_ping_pong(self):
        ws = self.ws()
        ws.send(9)
        self.assertEqual(ws.frame(), (10, b''))

    def test_close_handshake(self):
        ws = self.ws()
        ws.send(8, struct.pack('!H', 1000))
        opcode, payload = ws.frame()
        self.assertEqual(opcode, 8)
        self.assertEqual(payload, struct.pack('!H', 1000))

    def test_security_oversized_ping(self):
        # Reported in #3851; the RSV-bit fix in PR #3854 does not validate
        # control-frame lengths: https://github.com/cesanta/mongoose/issues/3851.
        self.skip_if_mongoose_backend("rejecting oversized WebSocket ping frames")
        self.assert_protocol_error_for_frame(WebSocket.encode(9, b'x' * 126))

    def test_security_fragmented_ping(self):
        # Reported in #3851; the RSV-bit fix in PR #3854 does not validate
        # control-frame fragmentation: https://github.com/cesanta/mongoose/issues/3851.
        self.skip_if_mongoose_backend("rejecting fragmented WebSocket control frames")
        self.assert_protocol_error_for_frame(WebSocket.encode(9, b'x', final=False))

    def test_security_oversized_pong(self):
        # Reported in #3851; the RSV-bit fix in PR #3854 does not validate
        # control-frame lengths: https://github.com/cesanta/mongoose/issues/3851.
        self.skip_if_mongoose_backend("rejecting oversized WebSocket pong frames")
        self.assert_protocol_error_for_frame(WebSocket.encode(10, b'x' * 126))

    def test_security_invalid_close_length(self):
        self.assert_protocol_error_for_frame(WebSocket.encode(8, b'x'))
        self.assert_server_healthy()

    # Data frames, fragmentation and UTF-8.

    def test_text_message_does_not_break_connection(self):
        ws = self.ws()
        ws.send(1, b'hello')
        ws.send(9, b'after-text')
        self.assertEqual(ws.frame(), (10, b'after-text'))

    def test_binary_message_does_not_break_connection(self):
        ws = self.ws()
        ws.send(2, b'\x00\xff')
        ws.send(9, b'after-binary')
        self.assertEqual(ws.frame(), (10, b'after-binary'))

    def test_multiple_frames_in_one_write_preserve_ping(self):
        ws = self.ws()
        ws.sock.sendall(ws.encode(1, b'hello') + ws.encode(2, b'\x00\xff')
                        + ws.encode(9, b'after-messages'))
        self.assertEqual(ws.frame(), (10, b'after-messages'))

    def test_fragmented_text_does_not_break_connection(self):
        ws = self.ws()
        ws.sock.sendall(ws.encode(1, b'hello ', final=False) + ws.encode(0, b'world')
                        + ws.encode(9, b'after-fragment'))
        self.assertEqual(ws.frame(), (10, b'after-fragment'))

    def test_fragmented_text_with_interleaved_ping(self):
        ws = self.ws()
        ws.send(1, b'first ', final=False)
        ws.send(9, b'interleaved')
        self.assertEqual(ws.frame(), (10, b'interleaved'))
        ws.send(0, b'last')
        time.sleep(0.1)
        self.assert_ws_ping(ws)

    def test_invalid_utf8_text_frame(self):
        # Upstream issue #3851 was closed after the RSV-bit fix; UTF-8 validation
        # was not included. Keep this test enabled for other backends:
        # https://github.com/cesanta/mongoose/issues/3851.
        self.skip_if_mongoose_backend("rejecting invalid UTF-8 in text frames")
        self.assert_invalid_utf8_frame(WebSocket.encode(1, b'\xff'))

    def test_invalid_utf8_close_reason(self):
        # Upstream issue #3851 was closed after the RSV-bit fix; close-reason
        # UTF-8 validation was not included:
        # https://github.com/cesanta/mongoose/issues/3851.
        self.skip_if_mongoose_backend("rejecting invalid UTF-8 in close reasons")
        self.assert_invalid_utf8_frame(
            WebSocket.encode(8, struct.pack('!H', 1000) + b'\xff'))

    def test_invalid_utf8_binary_payload_is_allowed(self):
        valid_binary = self.ws()
        valid_binary.send(2, b'\xff')
        time.sleep(0.1)
        self.assert_ws_ping(valid_binary)
        self.assert_server_healthy()

    def test_frame_length_boundaries_and_split_headers(self):
        for length in (125, 126, 65535, 65536):
            with self.subTest(length=length):
                ws = self.ws()
                encoded = WebSocket.encode(2, b'x' * length)
                for byte in encoded[:8]:
                    ws.sock.sendall(bytes([byte]))
                ws.sock.sendall(encoded[8:])
                time.sleep(0.1)
                self.assert_ws_ping(ws)
        self.assert_server_healthy()

    def test_large_client_message_does_not_break_connection(self):
        ws = self.ws()
        ws.send(1, b'a' * 1024)
        ws.send(9, b'after-large')
        self.assertEqual(ws.frame(), (10, b'after-large'))

    # Malformed frames and frame length limits.

    def test_security_invalid_frame_headers(self):
        for name, frame in (
            ('unmasked', b'\x81\x01x'),
            ('unexpected continuation', WebSocket.encode(0, b'x')),
        ):
            with self.subTest(case=name):
                ws = self.ws()
                self.assertEqual(ws.status, 101)
                ws.sock.sendall(frame)
                self.assert_protocol_error(ws)
        self.assert_server_healthy()

    def test_security_unknown_opcode(self):
        # PR #3854 addresses reserved bits only, not opcode validation; the
        # related parser-validation discussion is in issue #3851:
        # https://github.com/cesanta/mongoose/issues/3851
        # https://github.com/cesanta/mongoose/pull/3854.
        self.skip_if_mongoose_backend("rejecting reserved WebSocket opcodes")
        ws = self.ws()
        ws.sock.sendall(WebSocket.encode(3, b'x'))
        self.assert_protocol_error(ws)
        self.assert_server_healthy()

    def test_security_reserved_bit(self):
        # Fixed upstream in PR #3854, but not yet present in the vendored copy:
        # https://github.com/cesanta/mongoose/pull/3854.
        self.skip_if_mongoose_backend("rejecting reserved WebSocket frame bits")
        frame = WebSocket.encode(1, b'x')
        frame = bytes([frame[0] | 0x40]) + frame[1:]
        ws = self.ws()
        ws.sock.sendall(frame)
        self.assert_protocol_error(ws)

    def test_security_unreasonable_frame_length(self):
        # PR #3855 hardens length arithmetic but does not reject an unreasonable
        # declared length; the connection can still remain pending:
        # https://github.com/cesanta/mongoose/pull/3855.
        self.skip_if_mongoose_backend("rejecting unreasonable declared WebSocket frame lengths")
        ws = self.ws()
        ws.sock.sendall(b'\x82\xff' + struct.pack('!Q', (1 << 63) - 1) + b'1234')
        self.assert_server_healthy()
        self.assert_protocol_error(ws)

    def test_security_large_client_frames(self):
        ws = self.ws()
        try:
            for opcode in (1, 2):
                ws.send(opcode, b'a' * (512 * 1024))
        except (BrokenPipeError, ConnectionResetError):
            self.assert_server_healthy()
            return  # Rejecting an oversized client frame is acceptable.
        self.assert_server_healthy()
        ws.send(9, b'alive')
        self.assertEqual(ws.frame(), (10, b'alive'))

    # Connections and concurrent HTTP requests.

    def test_reconnect_after_close(self):
        first = self.ws()
        first.send(8, struct.pack('!H', 1000))
        self.assertEqual(first.frame()[0], 8)
        second = self.ws()
        second.send(9, b'reconnected')
        self.assertEqual(second.frame(), (10, b'reconnected'))

    def test_simultaneous_clients_receive_ping_replies(self):
        first, second = self.ws(), self.ws()
        first.send(9, b'one')
        second.send(9, b'two')
        self.assertEqual(first.frame(), (10, b'one'))
        self.assertEqual(second.frame(), (10, b'two'))

    def test_http_request_while_websocket_connected(self):
        ws = self.ws()
        with urllib.request.urlopen(self.url + '/index.html', timeout=5) as response:
            self.assertEqual(response.read().decode(), self.temp.name)
        ws.send(9, b'after-http')
        self.assertEqual(ws.frame(), (10, b'after-http'))

    # Upload progress, status messages and JSON encoding.

    def test_successful_upload_reports_success(self):
        events = self.upload_and_collect(self.ws())
        self.assertTrue(any(event.get('status') == 'SUCCESS' for event in events), events)

    def test_successful_upload_reports_running_status(self):
        events = self.upload_and_collect(self.ws())
        self.assertTrue(any(event.get('status') == 'RUN' for event in events), events)

    def test_successful_upload_reports_webserver_source(self):
        events = self.upload_and_collect(self.ws())
        self.assertTrue(any(event.get('type') == 'source' and event.get('source') == 'WEBSERVER' for event in events), events)

    def test_successful_upload_reports_messages(self):
        events = self.upload_and_collect(self.ws())
        self.assertTrue(any(event.get('type') == 'message' and event.get('text') for event in events), events)

    def test_successful_upload_reports_step(self):
        events = self.upload_and_collect(self.ws())
        steps = [event for event in events if event.get('type') == 'step']
        self.assertTrue(steps, events)
        self.assertEqual(steps[-1]['name'], 'payload')
        self.assertGreaterEqual(int(steps[-1]['percent']), 0)
        self.assertLessEqual(int(steps[-1]['percent']), 100)

    def test_multiple_image_steps_are_reported_in_order(self):
        archive = self.make_valid_swu(files={'first': b'first payload', 'second': b'second payload'})
        events = self.upload_and_collect(self.ws(), archive)
        steps = [event for event in events if event.get('type') == 'step']
        self.assertTrue(steps, events)
        self.assertEqual(list(dict.fromkeys(event['name'] for event in steps)), ['first', 'second'])
        for event in steps:
            self.assertEqual(int(event['number']), 2)
            self.assertIn(int(event['step']), (1, 2))
            self.assertTrue(0 <= int(event['percent']) <= 100)

    def test_invalid_upload_reports_failure(self):
        ws = self.ws()
        archive = self.make_valid_swu(description=b'invalid description\n')
        events = self.upload_and_collect(ws, archive, 'FAILURE')
        self.assertTrue(any(event.get('status') == 'FAILURE' for event in events), events)

    def test_special_characters_in_progress_messages_are_json(self):
        ws = self.ws()
        filename = 'payload-"quote\'-\\-%s'
        archive = self.make_valid_swu(files={filename: b'WebSocket progress test\n'})
        events = self.upload_and_collect(ws, archive)
        names = [event.get('name') for event in events if event.get('type') == 'step']
        self.assertIn(filename, names, events)

    # Post-update commands with progress clients.

    def test_restart_postupdate_runs_once_with_multiple_websockets(self):
        observer, other = self.ws(), self.ws()
        events = self.upload_and_collect(observer)
        self.assertTrue(any(event.get('status') == 'SUCCESS' for event in events))
        self.collect_status(other, 'SUCCESS')
        deadline = time.monotonic() + 5
        while time.monotonic() < deadline and not self.restart_marker.exists():
            time.sleep(0.05)
        self.assertEqual(self.restart_marker.read_text(), 'x')
        time.sleep(0.2)
        self.assertEqual(self.restart_marker.read_text(), 'x')

    def test_restart_postupdate_does_not_run_on_failure(self):
        ws = self.ws()
        archive = self.make_valid_swu(description=b'invalid description\n')
        self.upload_and_collect(ws, archive, 'FAILURE')
        self.assertFalse(self.restart_marker.exists())

    # Progress delivery, disconnects and IPC recovery.

    def test_two_clients_receive_progress(self):
        first, second = self.ws(), self.ws()
        events1 = self.upload_and_collect(first)
        events2 = []
        while True:
            opcode, payload = second.frame()
            if opcode == 9:
                second.send(10, payload)
                continue
            event = json.loads(payload)
            events2.append(event)
            if event.get('status') == 'SUCCESS':
                break
        self.assertTrue(any(event.get('status') == 'SUCCESS' for event in events1))
        self.assertTrue(any(event.get('status') == 'SUCCESS' for event in events2))

    def test_disconnected_client_does_not_block_progress(self):
        first, second = self.ws(), self.ws()
        first.close()
        events = self.upload_and_collect(second)
        self.assertTrue(any(event.get('status') == 'SUCCESS' for event in events))

    def test_interrupted_upload_then_successful_progress(self):
        ws = self.ws()
        time.sleep(1.1)
        body = self.multipart_body(self.make_valid_swu().read_bytes())
        start = len(self.server_log())
        with socket.create_connection(('127.0.0.1', self.port), timeout=5) as client:
            client.sendall(b'POST /upload HTTP/1.1\r\nHost: localhost\r\n'
                           b'Content-Type: multipart/form-data; boundary=CaseBoundary123\r\n'
                           + f'Content-Length: {len(body)}\r\n\r\n'.encode() + body[:160])
            self.assert_installer_log('Software Update started', start=start)
        self.assert_installer_log('Waiting for requests...', start=start)
        events = self.upload_and_collect(ws)
        self.assertTrue(any(event.get('status') == 'SUCCESS' for event in events), events)

    def test_progress_ipc_disconnect_and_reconnect(self):
        ws = self.ws()
        archive = self.make_valid_swu(payload=b'ipc check')
        time.sleep(1.1)
        self.completed_upload(ws, archive)
        trigger = self.root / 'progress-fault-trigger'
        trigger.touch()
        start = len(self.server_log())
        self.assertEqual(self.upload('-F', f'file=@{archive}'), 200)
        self.assert_installer_log('Waiting for requests...', start=start)
        deadline = time.monotonic() + 5
        while trigger.exists() and time.monotonic() < deadline:
            time.sleep(0.05)
        self.assertFalse(trigger.exists(), 'Progress IPC fault was not injected')
        self.completed_upload(ws, archive)
        self.assert_server_healthy()

    # Upload scenarios and connection churn.

    def test_scenario_connect_during_upload(self):
        time.sleep(1.1)
        connection, remaining, start = self.start_partial_upload(self.make_valid_swu())
        ws = self.ws()
        self.finish_partial_upload(connection, remaining, start)
        self.collect_status(ws, 'SUCCESS')
        self.assert_server_healthy()

    def test_scenario_disconnect_during_upload(self):
        first, observer = self.ws(), self.ws()
        time.sleep(1.1)
        connection, remaining, start = self.start_partial_upload(self.make_valid_swu())
        first.close()
        self.finish_partial_upload(connection, remaining, start)
        self.collect_status(observer, 'SUCCESS', require_running=True)
        self.assert_server_healthy()

    def test_scenario_reconnect_during_upload(self):
        descriptors, baseline = self.idle_webserver_descriptors()
        time.sleep(1.1)
        connection, remaining, start = self.start_partial_upload(self.make_valid_swu())
        for _ in range(5):
            self.ws().close()
        observer = self.ws()
        self.finish_partial_upload(connection, remaining, start)
        self.collect_status(observer, 'SUCCESS')
        observer.close()
        deadline = time.monotonic() + 5
        while time.monotonic() < deadline and len(list(descriptors.iterdir())) > baseline:
            time.sleep(0.1)
        self.assertLessEqual(len(list(descriptors.iterdir())), baseline)
        self.assert_server_healthy()

    def test_scenario_many_small_uploads(self):
        ws = self.ws()
        archive = self.make_valid_swu(payload=b'x')
        time.sleep(1.1)
        for index in range(8):
            with self.subTest(upload=index):
                self.completed_upload(ws, archive)
        self.assert_server_healthy()

    def test_scenario_competing_uploads_during_progress(self):
        ws = self.ws()
        archive = self.make_valid_swu()
        time.sleep(1.1)
        connection, remaining, start = self.start_partial_upload(archive)
        for index in range(4):
            with self.subTest(attempt=index):
                self.assertEqual(self.upload('-F', f'file=@{archive}'), 500)
        self.finish_partial_upload(connection, remaining, start)
        self.collect_status(ws, 'SUCCESS', require_running=True)
        self.completed_upload(ws, archive)

    def test_scenario_repeated_aborts_then_upload(self):
        ws = self.ws()
        archive = self.make_valid_swu()
        time.sleep(1.1)
        for _ in range(5):
            connection, _, start = self.start_partial_upload(archive)
            connection.close()
            self.assert_installer_log('Waiting for requests...', start=start)
            self.collect_status(ws, 'FAILURE')
        self.completed_upload(ws, archive)

    def test_scenario_failed_then_successful_upload(self):
        ws = self.ws()
        archive = self.make_valid_swu(description=b'invalid description\n')
        time.sleep(1.1)
        start = len(self.server_log())
        self.assertEqual(self.upload('-F', f'file=@{archive}'), 200)
        self.assert_installer_log('Waiting for requests...', start=start)
        self.collect_status(ws, 'FAILURE')
        self.completed_upload(ws, self.make_valid_swu())

    def test_scenario_websocket_frames_during_upload(self):
        ws, observer = self.ws(), self.ws()
        time.sleep(1.1)
        connection, remaining, start = self.start_partial_upload(self.make_valid_swu())
        ws.sock.sendall(ws.encode(1, b'client text') + ws.encode(2, b'\x00\xff')
                        + ws.encode(9, b'during-upload'))
        self.finish_partial_upload(connection, remaining, start)
        self.collect_status(observer, 'SUCCESS', require_running=True)
        while True:
            opcode, payload = ws.frame()
            if opcode == 10:
                self.assertEqual(payload, b'during-upload')
                break
            if opcode == 9:
                ws.send(10, payload)
        self.assert_server_healthy()

    def test_scenario_connection_churn_during_upload(self):
        observer = self.ws()
        time.sleep(1.1)
        connection, remaining, start = self.start_partial_upload(self.make_valid_swu())
        for _ in range(24):
            self.ws().close()
        self.finish_partial_upload(connection, remaining, start)
        self.collect_status(observer, 'SUCCESS', require_running=True)
        self.assert_server_healthy()

    # Slow consumers, backpressure and resource limits.

    def test_security_ping_flood_does_not_block_progress(self):
        flood, observer = self.ws(), self.ws()
        for _ in range(128):
            flood.send(9, b'x' * 64)
        events = self.upload_and_collect(observer)
        self.assertTrue(any(event.get('status') == 'SUCCESS' for event in events), events)
        self.assert_server_healthy()

    def test_security_many_slow_clients_do_not_block_progress(self):
        descriptors, baseline = self.idle_webserver_descriptors()
        clients = [self.ws() for _ in range(24)]
        observer = self.ws()
        for client in clients[::2]:
            client.close()
        events = self.upload_and_collect(observer)
        self.assertTrue(any(event.get('status') == 'SUCCESS' for event in events), events)
        for client in clients:
            client.close()
        observer.close()
        deadline = time.monotonic() + 5
        while time.monotonic() < deadline and len(list(descriptors.iterdir())) > baseline:
            time.sleep(0.1)
        self.assertLessEqual(len(list(descriptors.iterdir())), baseline)
        self.assert_server_healthy()

    def test_scenario_nonreading_client_with_repeated_uploads(self):
        slow, observer = self.ws(), self.ws()
        slow.sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 1024)
        archive = self.make_valid_swu(payload=b'x')
        time.sleep(1.1)
        # Keep the first client open without reading while observing every update
        # on a separate connection. This is a bounded test, not a memory soak.
        for index in range(24):
            with self.subTest(upload=index):
                self.completed_upload(observer, archive)
        self.assert_server_healthy()

    def test_slow_consumer_has_bounded_backlog_and_progress_continues(self):
        pid = self.webserver_pid()
        status_file = Path(f'/proc/{pid}/status')
        if not status_file.is_file() or not os.path.isfile('/proc/net/tcp'):
            self.skipTest('Linux procfs is required for queue and memory measurements')

        def resident_bytes():
            for line in status_file.read_text().splitlines():
                if line.startswith('VmRSS:'):
                    return int(line.split()[1]) * 1024
            self.fail('VmRSS is unavailable')

        def pending_bytes(client_port):
            for line in Path('/proc/net/tcp').read_text().splitlines()[1:]:
                fields = line.split()
                local_port = int(fields[1].split(':')[1], 16)
                remote_port = int(fields[2].split(':')[1], 16)
                if local_port == self.port and remote_port == client_port and fields[3] == '01':
                    return int(fields[4].split(':')[0], 16)
            self.fail('Slow WebSocket TCP connection disappeared')

        baseline = resident_bytes()
        slow, observer = self.ws(), self.ws()
        slow.sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 1024)
        client_port = slow.sock.getsockname()[1]
        archive = self.make_valid_swu(payload=b'x')
        time.sleep(1.1)
        observed_queue = 0
        for index in range(120):
            self.completed_upload(observer, archive)
            observed_queue = max(observed_queue, pending_bytes(client_port))
            if observed_queue and index >= 30:
                break
        self.assertGreater(observed_queue, 0, 'Test did not create an actual TCP send backlog')
        self.assertLess(resident_bytes() - baseline, 32 * 1024 * 1024,
                        'Webserver RSS grew by at least 32 MiB during the bounded test')
        self.assert_server_healthy()

    # HTTP and WebSocket protocol isolation.

    def test_restart_mixed_http_requests_in_websocket_frames(self):
        request = b'POST /restart HTTP/1.1\r\nHost: localhost\r\nContent-Length: 0\r\n\r\n'
        start = len(self.server_log())
        for opcode in (1, 2):
            with self.subTest(opcode=opcode):
                ws = self.ws()
                ws.send(opcode, request)
                time.sleep(0.1)
                self.assert_ws_ping(ws)
                self.assert_no_http_action(start)
        self.assert_server_healthy()

    def test_restart_mixed_upload_in_websocket_frames(self):
        body = self.multipart_body(self.make_valid_swu().read_bytes())
        request = (b'POST /upload HTTP/1.1\r\nHost: localhost\r\n'
                   b'Content-Type: multipart/form-data; boundary=CaseBoundary123\r\n'
                   + f'Content-Length: {len(body)}\r\n\r\n'.encode() + body)
        start = len(self.server_log())
        for opcode in (1, 2):
            with self.subTest(opcode=opcode):
                ws = self.ws()
                ws.send(opcode, request)
                time.sleep(0.1)
                self.assert_ws_ping(ws)
                self.assert_no_http_action(start)
        self.assert_server_healthy()

    def test_restart_mixed_upgrade_and_first_frame_in_one_write(self):
        start = len(self.server_log())
        request = (b'GET /ws HTTP/1.1\r\nHost: localhost\r\nUpgrade: websocket\r\n'
                   b'Connection: Upgrade\r\nSec-WebSocket-Version: 13\r\n'
                   b'Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n\r\n')
        with socket.create_connection(('127.0.0.1', self.port), timeout=1) as client:
            client.sendall(request + WebSocket.encode(9, b'first-frame'))
            try:
                client.recv(4096)
            except (ConnectionResetError, TimeoutError):
                pass  # The client sent a frame before receiving the handshake.
        self.assert_no_http_action(start)
        self.assert_server_healthy()
        self.assert_ws_ping(self.ws())

    def test_restart_mixed_http_request_then_upgrade_pipelined(self):
        start = len(self.server_log())
        request = (b'GET /index.html HTTP/1.1\r\nHost: localhost\r\n\r\n'
                   b'GET /ws HTTP/1.1\r\nHost: localhost\r\nUpgrade: websocket\r\n'
                   b'Connection: Upgrade\r\nSec-WebSocket-Version: 13\r\n'
                   b'Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n\r\n')
        with socket.create_connection(('127.0.0.1', self.port), timeout=5) as client:
            client.settimeout(5)
            with client.makefile('rb') as stream:
                client.sendall(request)
                self.assertIn(b' 200 ', stream.readline())
                headers = {}
                while (line := stream.readline()) != b'\r\n':
                    self.assertTrue(line, 'Connection closed in HTTP headers')
                    name, value = line.split(b':', 1)
                    headers[name.lower()] = value.strip()
                self.assertEqual(stream.read(int(headers[b'content-length'])).decode(), self.temp.name)
                self.assertIn(b' 101 ', stream.readline())
                while (line := stream.readline()) != b'\r\n':
                    self.assertTrue(line, 'Connection closed in upgrade headers')
                client.sendall(WebSocket.encode(9, b'pipeline'))
                self.assertEqual(stream.read(2), b'\x8a\x08')
                self.assertEqual(stream.read(8), b'pipeline')
        self.assert_no_http_action(start)
        self.assert_server_healthy()

    def test_restart_mixed_upgrade_on_action_paths_with_foreign_origin(self):
        request = (b'POST PATH HTTP/1.1\r\nHost: localhost\r\n'
                   b'Origin: http://untrusted.invalid\r\nUpgrade: websocket\r\n'
                   b'Connection: Upgrade\r\nSec-WebSocket-Version: 13\r\n'
                   b'Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n'
                   b'Content-Length: 0\r\n\r\n')
        start = len(self.server_log())
        for path in (b'/restart', b'/upload'):
            with self.subTest(path=path):
                response = self.raw_upgrade(request.replace(b'PATH', path))
                self.assertTrue(response.startswith((b'HTTP/1.1 400 ', b'HTTP/1.1 403 ')), response)
                self.assert_no_http_action(start)
        missing_key = request.replace(b'PATH', b'/restart').replace(
            b'Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n', b'')
        self.assertIn(b' 400 ', self.raw_upgrade(missing_key).split(b'\r\n', 1)[0])
        self.assert_no_http_action(start)
        self.assert_server_healthy()

    def test_restart_mixed_upgrade_inside_incomplete_upload(self):
        archive = self.make_valid_swu()
        connection, _, start = self.start_partial_upload(archive)
        connection.send(b'GET /ws HTTP/1.1\r\nHost: localhost\r\nUpgrade: websocket\r\n'
                        b'Connection: Upgrade\r\nSec-WebSocket-Version: 13\r\n'
                        b'Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n\r\n')
        connection.close()
        self.assert_installer_log('Waiting for requests...', start=start)
        self.assertEqual(self.server_log()[start:].count('Software Update started'), 1)
        self.assertFalse(self.restart_marker.exists())
        self.assert_server_healthy()

    def test_restart_mixed_fragmented_http_in_websocket(self):
        ws = self.ws()
        start = len(self.server_log())
        ws.sock.sendall(WebSocket.encode(1, b'POST /restart HTTP/1.1\r\n', final=False)
                        + WebSocket.encode(0, b'Host: localhost\r\nContent-Length: 0\r\n\r\n'))
        time.sleep(0.1)
        self.assert_ws_ping(ws)
        self.assert_no_http_action(start)
        self.assert_server_healthy()


class WebSocketCloseAssertionTest(unittest.TestCase):
    """Check the close assertion without a server or malformed network input."""

    def test_queued_data_before_connection_closes(self):
        for frames in (
            [(8, b'')],
            [(1, b'log'), (2, b'data'), (0, b'data'), (8, b'')],
            [(1, b'progress'), EOFError()],
            [(1, b'progress'), ConnectionResetError()],
        ):
            with self.subTest(frames=frames):
                ws = Mock()
                ws.frame.side_effect = frames
                WebSocketProgressTest.assert_protocol_error(self, ws)
                self.assertEqual(ws.frame.call_count, len(frames))

    def test_data_without_close_still_fails_on_socket_timeout(self):
        ws = Mock()
        ws.frame.side_effect = [(1, b'log'), TimeoutError()]
        with self.assertRaisesRegex(AssertionError, 'left the connection open'):
            WebSocketProgressTest.assert_protocol_error(self, ws)
        self.assertEqual(ws.frame.call_count, 2)

    def test_data_does_not_restart_the_overall_deadline(self):
        ws = Mock()
        ws.frame.return_value = (1, b'log')
        with patch.object(time, 'monotonic', side_effect=[0, 0.25, 0.75, 1.25]):
            with self.assertRaisesRegex(AssertionError, 'left the connection open'):
                WebSocketProgressTest.assert_protocol_error(self, ws)
        self.assertEqual(ws.frame.call_count, 2)
        self.assertEqual([call.args[0] for call in ws.sock.settimeout.call_args_list],
                         [0.75, 0.25])


if __name__ == '__main__':
    unittest.main(verbosity=2)
