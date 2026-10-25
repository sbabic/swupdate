#!/usr/bin/env python3
#
# Author: Stefano Babic <stefano.babic@swupdate.org>
# Copyright (C) 2026, Stefano Babic
#
# SPDX-License-Identifier:     GPL-2.0-or-later

"""
Suricatta Mender Server Mock

Mock of the device API of a Mender Server, to try the Mender Lua
Suricatta module (suricatta/server_mender.lua) without a server.
It uses the Python standard library only.

It accepts devices (optionally after some refused requests, as a server
where the device is accepted by an operator), verifies the signature of
the authentication requests with the openssl command line tool, offers
one deployment and logs every status, log and inventory sent by the
device.

The deployment is a Mender Artifact, given with --artifact, or built
from a SWU with --swu (payload type "swu", as mender-artifact would do).

Example:

    ./server_mender.py --swu update.swu --name release-2 --device-type board

and on the device, with the [suricatta] section of swupdate.cfg:

    suricatta : {
        url = "http://<host>:8080";
        device_type = "board";
        artifact_name = "release-1";
    };

    swupdate -f swupdate.cfg -u "-S lua"
"""

import argparse
import base64
import gzip
import hashlib
import http.server
import io
import json
import logging
import os
import shutil
import socketserver
import subprocess
import sys
import tarfile
import tempfile
import threading
import time
import urllib.parse

API = "/api/devices/v1"
FINAL = ("success", "failure", "already-installed")


def make_artifact(swu, name, device_types, payload_type="swu"):
    """Build a Mender Artifact (version 3) with the SWU as payload."""

    def tar(files, compress):
        bio = io.BytesIO()
        with tarfile.open(fileobj=bio, mode="w", format=tarfile.USTAR_FORMAT) as t:
            for fname, data in files:
                info = tarfile.TarInfo(fname)
                info.size = len(data)
                info.mtime = int(time.time())
                t.addfile(info, io.BytesIO(data))
        return gzip.compress(bio.getvalue()) if compress else bio.getvalue()

    def sha(data):
        return hashlib.sha256(data).hexdigest()

    version = json.dumps({"format": "mender", "version": 3}).encode()
    header = tar([
        ("header-info", json.dumps({
            "payloads": [{"type": payload_type}],
            "artifact_provides": {"artifact_name": name},
            "artifact_depends": {"device_type": device_types},
        }).encode()),
        ("headers/0000/type-info", json.dumps({"type": payload_type}).encode()),
        ("headers/0000/meta-data", b"{}"),
    ], True)
    payload_name = "update.swu"
    data = tar([(payload_name, swu)], True)
    manifest = "".join("%s  %s\n" % (sha(d), n) for n, d in sorted([
        ("version", version),
        ("header.tar.gz", header),
        ("data/0000/" + payload_name, swu),
    ])).encode()
    return tar([("version", version), ("manifest", manifest),
                ("header.tar.gz", header), ("data/0000.tar.gz", data)], False)


def read_header(artifact):
    """Artifact name and device types from the header of an artifact."""
    with tarfile.open(fileobj=io.BytesIO(artifact)) as outer:
        for member in outer:
            if member.name.startswith("header.tar"):
                header = outer.extractfile(member).read()
                with tarfile.open(fileobj=io.BytesIO(header)) as inner:
                    info = json.load(inner.extractfile("header-info"))
                return (info["artifact_provides"]["artifact_name"],
                        info["artifact_depends"]["device_type"])
    raise ValueError("no header in the artifact")


def verify_signature(pubkey, body, signature):
    """Verify X-MEN-Signature with openssl, as the server does."""
    with tempfile.TemporaryDirectory() as d:
        pub, msg, sig = (os.path.join(d, n) for n in ("pub.pem", "body", "sig"))
        with open(pub, "w") as f:
            f.write(pubkey)
        with open(msg, "wb") as f:
            f.write(body)
        with open(sig, "wb") as f:
            f.write(base64.b64decode(signature))
        text = subprocess.run(["openssl", "pkey", "-pubin", "-in", pub, "-text", "-noout"],
                              capture_output=True, text=True).stdout
        if "ED25519" in text:
            cmd = ["openssl", "pkeyutl", "-verify", "-pubin", "-inkey", pub,
                   "-rawin", "-in", msg, "-sigfile", sig]
        else:
            cmd = ["openssl", "dgst", "-sha256", "-verify", pub, "-signature", sig, msg]
        return subprocess.run(cmd, capture_output=True).returncode == 0


class Server:
    lock = threading.Lock()
    deployment = None       # {"id", "name", "types", "artifact"}
    accept_after = 0        # refused requests before a device is accepted
    verify = True
    attempts = {}           # public key -> authentication requests
    tokens = {}             # token -> identity
    aborted = False         # the deployment is aborted: its status is refused
    api_v1 = False          # no v2 deployments API, as an older server
    rate = 0                # download rate limit in bytes/s, 0: none
    events = []             # what the devices sent, for tests

    @classmethod
    def record(cls, kind, **data):
        with cls.lock:
            cls.events.append(dict(data, type=kind))

    @classmethod
    def reset(cls):
        """Forget devices, deployment and events"""
        with cls.lock:
            cls.deployment = None
            cls.attempts = {}
            cls.tokens = {}
            cls.aborted = False
            cls.api_v1 = False
            cls.rate = 0
            cls.events = []


class Handler(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, fmt, *args):
        logging.debug("%s %s", self.address_string(), fmt % args)

    def handle(self):
        try:
            super().handle()
        except (BrokenPipeError, ConnectionResetError):
            # the device stops reading, e.g. after it rejected an artifact
            logging.debug("connection closed by %s", self.address_string())

    def reply(self, code, body=b"", ctype="application/json"):
        if isinstance(body, str):
            body = body.encode()
        self.send_response(code)
        if code != 204:
            self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        if body and self.command != "HEAD":
            self.wfile.write(body)

    def body(self):
        length = int(self.headers.get("Content-Length") or 0)
        return self.rfile.read(length) if length else b""

    def identity(self):
        auth = self.headers.get("Authorization", "")
        with Server.lock:
            identity = Server.tokens.get(auth[7:]) if auth.startswith("Bearer ") else None
        if identity is None:
            self.reply(401, '{"error": "unauthorized"}')
        return identity

    def do_POST(self):
        body = self.body()
        if self.path == API + "/authentication/auth_requests":
            self.authenticate(body)
        elif self.path.startswith("/api/devices/v2/deployments/device/deployments/next"):
            if Server.api_v1:
                logging.info("v2 deployments API requested, answering 404 as an older server")
                Server.record("next", api="v2", refused=True)
                self.reply(404, '{"error": "not found"}')
            elif self.identity() is not None:
                provides = json.loads(body).get("device_provides", {})
                Server.record("next", api="v2", provides=provides)
                self.next_deployment(provides.get("artifact_name"), provides.get("device_type"))
        else:
            self.reply(404, "{}")

    def do_GET(self):
        if self.path.startswith(API + "/deployments/device/deployments/next"):
            if self.identity() is not None:
                query = urllib.parse.parse_qs(urllib.parse.urlsplit(self.path).query)
                logging.info("v1 deployments API")
                provides = {k: v[0] for k, v in query.items()}
                Server.record("next", api="v1", provides=provides)
                self.next_deployment(provides.get("artifact_name"), provides.get("device_type"))
        elif self.path.startswith("/artifacts/"):
            self.download()
        else:
            self.reply(404, "{}")

    do_HEAD = do_GET

    def do_PUT(self):
        body = self.body()
        parts = self.path.split("/")
        if not self.path.startswith(API + "/deployments/device/deployments/") or len(parts) < 3:
            self.reply(404, "{}")
            return
        identity = self.identity()
        if identity is None:
            return
        dep_id = parts[-2]
        if parts[-1] == "status":
            status = json.loads(body).get("status")
            with Server.lock:
                aborted = Server.aborted
                current = Server.deployment and Server.deployment["id"] == dep_id
                # an aborted deployment is not offered anymore
                if current and (aborted or status in FINAL):
                    Server.deployment = None
            logging.info("%s: deployment %s: %s%s", identity, dep_id, status,
                         " (aborted, refused)" if aborted else "")
            Server.record("status", deployment=dep_id, status=status, refused=aborted)
            self.reply(409 if aborted else 204)
        elif parts[-1] == "log":
            messages = json.loads(body).get("messages", [])
            for m in messages:
                logging.warning("%s: deployment %s log: %s %s", identity, dep_id,
                                m.get("level"), m.get("message"))
            Server.record("log", deployment=dep_id, messages=messages)
            self.reply(204)
        else:
            self.reply(404, "{}")

    def do_PATCH(self):
        body = self.body()
        if self.path != API + "/inventory/device/attributes":
            self.reply(404, "{}")
            return
        identity = self.identity()
        if identity is None:
            return
        attributes = {a["name"]: a["value"] for a in json.loads(body)}
        logging.info("%s: inventory %s", identity, json.dumps(attributes, sort_keys=True))
        Server.record("inventory", identity=identity, attributes=attributes)
        self.reply(200)

    def authenticate(self, body):
        request = json.loads(body)
        pubkey = request.get("pubkey", "")
        identity = request.get("id_data", "")
        if Server.verify and not verify_signature(pubkey, body, self.headers.get("X-MEN-Signature", "")):
            logging.error("%s: invalid signature", identity)
            Server.record("auth", identity=identity, pubkey=pubkey, valid=False, accepted=False)
            self.reply(401, '{"error": "invalid signature"}')
            return
        with Server.lock:
            n = Server.attempts.get(pubkey, 0)
            Server.attempts[pubkey] = n + 1
            if n < Server.accept_after:
                token = None
            else:
                token = base64.urlsafe_b64encode(os.urandom(24)).decode()
                Server.tokens[token] = identity
        Server.record("auth", identity=identity, pubkey=pubkey, valid=True,
                      accepted=token is not None)
        if token is None:
            logging.info("%s: not accepted yet (%d/%d)", identity, n + 1, Server.accept_after)
            self.reply(401, '{"error": "device not accepted"}')
            return
        logging.info("%s: authenticated", identity)
        self.reply(200, token, "application/jwt")

    def next_deployment(self, artifact_name, device_type):
        with Server.lock:
            d = Server.deployment
        if not d:
            self.reply(204)
            return
        logging.info("device %s, %s: offering deployment %s (%s)", device_type, artifact_name,
                     d["id"], d["name"])
        self.reply(200, json.dumps({
            "id": d["id"],
            "artifact": {
                "artifact_name": d["name"],
                "source": {"uri": "http://%s/artifacts/%s" % (self.headers.get("Host"), d["id"]),
                           "expire": time.strftime("%Y-%m-%dT%H:%M:%SZ",
                                                   time.gmtime(time.time() + 3600))},
                "device_types_compatible": d["types"],
            },
        }))

    def download(self):
        with Server.lock:
            d = Server.deployment
        if not d or self.path.split("/")[-1] != d["id"]:
            self.reply(404, "{}")
            return
        if "Authorization" in self.headers:
            logging.warning("artifact download with a device token")
        rate = Server.rate
        if self.command != "GET" or not rate:
            if self.command == "GET":
                logging.info("downloading %s", d["id"])
                Server.record("download", deployment=d["id"], token="Authorization" in self.headers)
            self.reply(200, d["artifact"], "application/octet-stream")
            return
        logging.info("downloading %s at %d bytes/s", d["id"], rate)
        Server.record("download", deployment=d["id"], token="Authorization" in self.headers)
        data = d["artifact"]
        self.send_response(200)
        self.send_header("Content-Type", "application/octet-stream")
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        step = 16 * 1024
        try:
            for i in range(0, len(data), step):
                self.wfile.write(data[i:i + step])
                time.sleep(step / rate)
        except (BrokenPipeError, ConnectionResetError):
            logging.info("download of %s stopped by the device", d["id"])


class ThreadingServer(socketserver.ThreadingMixIn, http.server.HTTPServer):
    daemon_threads = True
    allow_reuse_address = True


def main():
    parser = argparse.ArgumentParser(description="Mender Server mock for SWUpdate's Mender Lua module")
    parser.add_argument("--host", default="0.0.0.0", help="address to listen on (default: %(default)s)")
    parser.add_argument("--port", type=int, default=8080, help="port (default: %(default)s)")
    source = parser.add_mutually_exclusive_group()
    source.add_argument("--artifact", help="Mender Artifact to deploy")
    source.add_argument("--swu", help="SWU to deploy, wrapped into a Mender Artifact")
    parser.add_argument("--name", default="release-2", help="artifact name for --swu (default: %(default)s)")
    parser.add_argument("--device-type", action="append",
                        help="device type for --swu, can be repeated (default: from the artifact, or 'board')")
    parser.add_argument("--accept-after", type=int, default=1,
                        help="authentication requests refused before a device is accepted (default: %(default)s)")
    parser.add_argument("--no-verify", action="store_true", help="do not verify the request signatures")
    parser.add_argument("--api-v1", action="store_true",
                        help="answer 404 to the v2 deployments API, as an older server")
    parser.add_argument("--abort", action="store_true",
                        help="abort the deployment: its first status is refused with 409")
    parser.add_argument("--rate", type=int, default=0,
                        help="limit the download to RATE KiB/s, e.g. to abort it meanwhile")
    parser.add_argument("-v", "--verbose", action="store_true", help="log every request")
    args = parser.parse_args()

    logging.basicConfig(level=logging.DEBUG if args.verbose else logging.INFO,
                        format="%(asctime)s %(levelname)s %(message)s")

    Server.accept_after = args.accept_after
    Server.verify = not args.no_verify
    Server.aborted = args.abort
    Server.api_v1 = args.api_v1
    Server.rate = args.rate * 1024
    if Server.verify and not shutil.which("openssl"):
        sys.exit("openssl not found, install it or use --no-verify")

    if args.swu or args.artifact:
        if args.swu:
            with open(args.swu, "rb") as f:
                swu = f.read()
            types = args.device_type or ["board"]
            artifact = make_artifact(swu, args.name, types)
            name = args.name
        else:
            with open(args.artifact, "rb") as f:
                artifact = f.read()
            name, types = read_header(artifact)
            types = args.device_type or types
        Server.deployment = {"id": hashlib.sha256(artifact).hexdigest()[:16], "name": name,
                             "types": types, "artifact": artifact}
        logging.info("deployment %s: %s for %s, %d bytes", Server.deployment["id"], name,
                     ", ".join(types), len(artifact))
    else:
        logging.info("no deployment, devices only authenticate and send their inventory")

    httpd = ThreadingServer((args.host, args.port), Handler)
    logging.info("listening on %s:%d", args.host, args.port)
    try:
        httpd.serve_forever()
    except KeyboardInterrupt:
        pass


if __name__ == "__main__":
    main()
