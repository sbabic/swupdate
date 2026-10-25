#!/usr/bin/env python3
#
# Author: Stefano Babic <stefano.babic@swupdate.org>
# Copyright (C) 2026, Stefano Babic
#
# SPDX-License-Identifier:     GPL-2.0-or-later

"""
End-to-end test of the Mender Suricatta Lua module

Runs swupdate against the Mender Server mock in examples/suricatta and
checks what reaches the server and the device: authentication with a
signed request, inventory, deployments, installation, confirmation or
rejection after a "reboot" (a restart of swupdate), corrupted artifacts,
aborts, expired tokens and the v1 deployments API.

swupdate must be built with CONFIG_SURICATTA_MENDER and CONFIG_UBOOT: the
environment is a file handled by libubootenv, so that the state survives
the restarts. openssl and fw_printenv / fw_setenv are needed.

    test/suricatta/mender_e2e.py <build dir>/swupdate [--keep]

Exit code: 0 passed, 1 failed, 77 skipped (something is missing).
"""

import argparse
import hashlib
import json
import logging
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import threading
import time
import zlib

sys.dont_write_bytecode = True
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)),
                                "..", "..", "examples", "suricatta"))
import server_mender as mock  # noqa: E402

ENV_SIZE = 0x4000
DEVICE_TYPE = "qemu"
failures = []


def check(cond, what):
    print(("  ok   " if cond else "  FAIL ") + what, flush=True)
    if not cond:
        failures.append(what)


# ------------------------------------------------------------- update files

def make_swu(image, device):
    """SWU (newc cpio) that writes image to device with the raw handler"""
    sw_description = """software =
{
    version = "2.0";
    hardware-compatibility: [ "1.0" ];
    images: (
        {
            filename = "image.raw";
            device = "%s";
            type = "raw";
            sha256 = "%s";
        }
    );
}
""" % (device, hashlib.sha256(image).hexdigest())
    out = bytearray()
    for ino, (name, data) in enumerate([("sw-description", sw_description.encode()),
                                        ("image.raw", image), ("TRAILER!!!", b"")], 1):
        namez = name.encode() + b"\0"
        mode = 0 if name == "TRAILER!!!" else 0o100644
        fields = [ino, mode, 0, 0, 1, 0, len(data), 0, 0, 0, 0, len(namez), 0]
        out += ("070701" + "".join("%08x" % v for v in fields)).encode() + namez
        out += b"\0" * (-len(out) % 4)
        out += data
        out += b"\0" * (-len(out) % 4)
    out += b"\0" * (-len(out) % 512)
    return bytes(out)


def artifact(swu, name, depends=(DEVICE_TYPE,), corrupt=False):
    data = mock.make_artifact(swu, name, list(depends))
    if corrupt:
        # wrong checksum of the payload in the manifest
        good = hashlib.sha256(swu).hexdigest().encode()
        bad = (b"0" if good[:1] != b"0" else b"1") + good[1:]
        assert data.count(good) == 1
        data = data.replace(good, bad)
    return data


def deploy(dep_id, name, data, types=(DEVICE_TYPE,)):
    with mock.Server.lock:
        mock.Server.deployment = {"id": dep_id, "name": name, "types": list(types),
                                  "artifact": data}


def events(kind):
    with mock.Server.lock:
        return [e for e in mock.Server.events if e["type"] == kind]


def statuses(dep):
    """Statuses of a deployment, "409:" if the server refused them"""
    return [("409:" if e["refused"] else "") + e["status"]
            for e in events("status") if e["deployment"] == dep]


# ------------------------------------------------------------- device

def env_image(text=b"bootcmd=boot\0"):
    data = text + b"\0" * (ENV_SIZE - 4 - len(text))
    return struct.pack("<I", zlib.crc32(data) & 0xffffffff) + data


class Device:
    """swupdate with its configuration, environment and target files"""

    # pylint: disable=too-many-arguments
    def __init__(self, work, name, port, swupdate, key_type=None, namespace=None):
        self.swupdate = swupdate
        self.dir = os.path.join(work, name)
        os.makedirs(self.dir)
        self.name = name
        self.namespace = namespace
        self.envcfg = os.path.join(self.dir, "fw_env.yaml")
        with open(self.envcfg, "w") as f:
            for ns in ("uboot", "mender"):
                with open(os.path.join(self.dir, ns + ".env"), "wb") as env:
                    env.write(env_image())
                f.write("%s:\n  size : 0x%x\n  lockfile : %s/%s.lock\n  devices:\n"
                        "    - path : %s/%s.env\n      offset : 0x0\n      sectorsize : 0x%x\n"
                        % (ns, ENV_SIZE, self.dir, ns, self.dir, ns, ENV_SIZE))
        options = ['url = "http://127.0.0.1:%d";' % port,
                   'device_type = "%s";' % DEVICE_TYPE,
                   'private_key = "%s/key.pem";' % self.dir,
                   'artifact_name = "release-1";',
                   'id = "dev-%s";' % name,
                   "polldelay = 1;", "inventory_interval = 3600;",
                   "abort_check_interval = 1;", "retries = 1;"]
        if key_type:
            options.append('key_type = "%s";' % key_type)
        if namespace:
            options.append('namespace = "%s";' % namespace)
        self.cfg = os.path.join(self.dir, "swupdate.cfg")
        with open(self.cfg, "w") as f:
            f.write('globals : {\n\tloglevel = 5;\n\tbootloader = "uboot";\n'
                    '\tfwenv-config-location = "%s";\n};\n' % self.envcfg)
            f.write("suricatta : {\n\t%s\n};\n" % "\n\t".join(options))
        self.proc = None
        self.nlog = 0
        self.log = None

    def start(self, args=""):
        self.nlog += 1
        self.log = os.path.join(self.dir, "swupdate-%d.log" % self.nlog)
        cmd = [self.swupdate, "-f", self.cfg, "-H", DEVICE_TYPE + ":1.0", "-l", "5",
               "-u", ("-S lua " + args).strip()]
        # sockets in the device directory, with a short relative path
        with open(self.log, "w") as log:
            self.proc = subprocess.Popen(cmd, cwd=self.dir, env=dict(os.environ, TMPDIR="."),
                                         stdin=subprocess.DEVNULL, stdout=log,
                                         stderr=subprocess.STDOUT)

    def stop(self):
        if self.proc:
            self.proc.terminate()
            try:
                self.proc.wait(10)
            except subprocess.TimeoutExpired:
                self.proc.kill()
                self.proc.wait()
            self.proc = None
        for f in os.listdir(self.dir):
            if f.startswith(("sockinst", "swupdateprog")):
                os.remove(os.path.join(self.dir, f))

    def wait(self, pred, timeout=60):
        end = time.time() + timeout
        while time.time() < end:
            if pred():
                return True
            if self.proc and self.proc.poll() is not None:
                print("  swupdate exited with %d" % self.proc.returncode)
                return pred()
            time.sleep(0.2)
        return False

    def env(self, var, ns="uboot"):
        r = subprocess.run(["fw_printenv", "-c", self.envcfg, "-m", ns, "-n", var],
                           capture_output=True, text=True, check=False)
        return r.stdout.strip() if r.returncode == 0 and r.stdout.strip() else None

    def setenv(self, var, value, ns="uboot"):
        subprocess.run(["fw_setenv", "-c", self.envcfg, "-m", ns, var, value],
                       capture_output=True, check=True)

    def state(self, var):
        """A variable of the module, where the module keeps it"""
        return self.env(var, self.namespace or "uboot")

    def other(self, var):
        """The same variable where the module must not keep it"""
        return self.env(var, "uboot" if self.namespace else "mender")

    def target(self, name):
        """A file the updates write, created empty"""
        path = os.path.join(self.dir, name)
        open(path, "wb").close()
        return path

    def read(self, path):
        with open(path, "rb") as f:
            return f.read()

    def tail(self, n=40):
        if self.log:
            print("  --- last lines of %s" % self.log)
            with open(self.log) as f:
                print("".join(f.readlines()[-n:]))


# ------------------------------------------------------------- scenarios

def update_cycle(dev):
    print(" install release-2")
    img1 = os.urandom(300 * 1024)
    out1 = dev.target("out1.img")
    deploy("dep1", "release-2", artifact(make_swu(img1, out1), "release-2"))
    dev.start()
    ok = dev.wait(lambda: "rebooting" in statuses("dep1"))
    time.sleep(3)   # no other deployment is polled while INSTALLED
    auth = events("auth")
    check(ok, "dep1 installed, status rebooting")
    check(os.path.exists(os.path.join(dev.dir, "key.pem")), "device key created")
    check(len(auth) >= 2 and not auth[0]["accepted"] and auth[-1]["accepted"],
          "refused until accepted, then authenticated")
    check(all(a["valid"] for a in auth), "signatures valid")
    check(json.loads(auth[0]["identity"]) == {"id": "dev-" + dev.name}, "identity sent")
    inv = events("inventory")
    check(inv and inv[0]["attributes"].get("artifact_name") == "release-1"
          and inv[0]["attributes"].get("device_type") == DEVICE_TYPE, "inventory sent")
    nxt = events("next")
    check(nxt and nxt[0].get("provides") == {"device_type": DEVICE_TYPE,
                                             "artifact_name": "release-1"},
          "next deployment asked for release-1")
    check(statuses("dep1")[:1] == ["downloading"], "downloading reported first")
    check([e["token"] for e in events("download") if e["deployment"] == "dep1"] == [False],
          "artifact downloaded once, without token")
    check(dev.read(out1) == img1, "image written")
    check(dev.state("mender_deployment") == "dep1"
          and dev.state("mender_deployment_artifact") == "release-2", "deployment stored")
    check(dev.other("mender_deployment") is None, "deployment not in the other environment")
    check(dev.env("ustate") == "1", "ustate INSTALLED")
    check(dev.state("mender_artifact_name") is None, "artifact name not changed yet")
    dev.stop()

    print(" reboot, not confirmed")
    dev.start()
    time.sleep(4)
    check(statuses("dep1")[-1] == "rebooting", "waits while INSTALLED")
    dev.stop()

    print(" confirmed by the new system (ustate=2)")
    dev.setenv("ustate", "2")
    dev.start()
    check(dev.wait(lambda: "success" in statuses("dep1")), "dep1 success reported")
    check(dev.wait(lambda: any(e["attributes"].get("artifact_name") == "release-2"
                               for e in events("inventory"))), "inventory with release-2")
    check(dev.state("mender_artifact_name") == "release-2", "artifact name stored")
    check(dev.state("mender_deployment") is None, "deployment cleared")
    check(dev.env("ustate") == "0", "ustate OK")
    check(dev.wait(lambda: events("next")[-1].get("provides", {}).get("artifact_name")
                   == "release-2"), "next deployment asked for release-2")

    print(" corrupted payload")
    img2 = os.urandom(200 * 1024)
    out2 = dev.target("out2.img")
    deploy("dep2", "release-3", artifact(make_swu(img2, out2), "release-3", corrupt=True))
    check(dev.wait(lambda: "failure" in statuses("dep2")), "dep2 failure reported")
    check("rebooting" not in statuses("dep2"), "dep2 not installed")
    check(any(e["deployment"] == "dep2" for e in events("log")), "dep2 log uploaded")
    check(dev.read(out2) != img2, "image of dep2 not complete")
    check(dev.state("mender_artifact_name") == "release-2", "artifact name unchanged")

    print(" already installed, with an expired token")
    with mock.Server.lock:
        mock.Server.tokens.clear()
    nauth = len(events("auth"))
    deploy("dep3", "release-2", artifact(make_swu(img1, out1), "release-2"))
    check(dev.wait(lambda: "already-installed" in statuses("dep3")), "dep3 already-installed")
    check(len(events("auth")) > nauth, "authenticated again after 401")
    check(not [e for e in events("download") if e["deployment"] == "dep3"], "dep3 not downloaded")

    print(" artifact for another device type")
    deploy("dep4", "release-4", artifact(make_swu(img2, out2), "release-4", depends=("other",)))
    check(dev.wait(lambda: "failure" in statuses("dep4")), "dep4 failure reported")
    check("rebooting" not in statuses("dep4"), "dep4 not installed")

    print(" aborted during the download")
    img5 = os.urandom(1024 * 1024)       # does not compress: the download takes a while
    out5 = dev.target("out5.img")
    with mock.Server.lock:
        mock.Server.rate = 64 * 1024
    deploy("dep5", "release-5", artifact(make_swu(img5, out5), "release-5"))
    dev.wait(lambda: "downloading" in statuses("dep5"))
    with mock.Server.lock:
        mock.Server.aborted = True
    check(dev.wait(lambda: "409:failure" in statuses("dep5"), 30), "abort seen, download stopped")
    with mock.Server.lock:
        mock.Server.aborted = False
        mock.Server.rate = 0
    check("409:rebooting" not in statuses("dep5") and dev.state("mender_deployment") is None,
          "aborted update not installed")
    check(dev.read(out5) != img5, "image of dep5 not complete")

    print(" rejected after the reboot (-c failed)")
    img6 = os.urandom(100 * 1024)
    out6 = dev.target("out6.img")
    deploy("dep6", "release-6", artifact(make_swu(img6, out6), "release-6"))
    check(dev.wait(lambda: "rebooting" in statuses("dep6")), "dep6 installed")
    dev.stop()
    dev.start("-c failed")
    check(dev.wait(lambda: "failure" in statuses("dep6")), "dep6 failure reported")
    check(any(e["deployment"] == "dep6" for e in events("log")), "dep6 log uploaded")
    check(dev.state("mender_artifact_name") == "release-2", "artifact name unchanged")
    check(dev.state("mender_deployment") is None and dev.env("ustate") == "0", "state cleared")


def api_v1(dev):
    with mock.Server.lock:
        mock.Server.api_v1 = True
    img = os.urandom(100 * 1024)
    out = dev.target("out.img")
    deploy("depv1", "release-2", artifact(make_swu(img, out), "release-2"))
    dev.start()
    check(dev.wait(lambda: "rebooting" in statuses("depv1")), "installed over the v1 API")
    nxt = events("next")
    check(len([e for e in nxt if e["api"] == "v2"]) == 1, "v2 asked once, then v1 only")
    check(any(e["api"] == "v1" and e["provides"].get("artifact_name") == "release-1"
              for e in nxt), "v1 query with the artifact name")
    check(dev.read(out) == img, "image written")


def keys(dev, kind):
    dev.start()
    check(dev.wait(lambda: len(events("inventory")) > 0, 30), "%s: authenticated" % kind)
    auth = events("auth")
    check(auth and all(a["valid"] for a in auth), "%s: signatures valid" % kind)
    key = subprocess.run(["openssl", "pkey", "-in", os.path.join(dev.dir, "key.pem"),
                          "-text", "-noout"], capture_output=True, text=True, check=False).stdout
    expected = {"ed25519": "ED25519", "ec": "prime256v1", "rsa": "Private-Key: (3072 bit"}[kind]
    check(expected in key, "%s: key type" % kind)


SCENARIOS = [
    ("update cycle, state in a libubootenv namespace",
     dict(name="ns", key_type="rsa", namespace="mender"), update_cycle),
    ("update cycle, state in the bootloader environment",
     dict(name="bootenv"), update_cycle),
    ("server without the v2 deployments API", dict(name="v1"), api_v1),
    ("default key (ed25519)", dict(name="ed25519"), lambda d: keys(d, "ed25519")),
    ("ec key", dict(name="ec", key_type="ec"), lambda d: keys(d, "ec")),
]


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("swupdate", help="swupdate built with CONFIG_SURICATTA_MENDER and CONFIG_UBOOT")
    parser.add_argument("--keep", action="store_true", help="keep the work directory")
    args = parser.parse_args()
    swupdate = os.path.abspath(args.swupdate)

    missing = [t for t in ("openssl", "fw_printenv", "fw_setenv") if not shutil.which(t)]
    if missing:
        print("SKIP: %s not found" % ", ".join(missing))
        return 77
    helptext = subprocess.run([swupdate, "-h"], capture_output=True, text=True,
                              check=False).stdout
    if "Mender Server URL" not in helptext:
        print("SKIP: %s has no Mender module (CONFIG_SURICATTA_MENDER)" % swupdate)
        return 77

    # the device logs tell what went wrong, not the mock
    logging.disable(logging.WARNING)
    httpd = mock.ThreadingServer(("127.0.0.1", 0), mock.Handler)
    port = httpd.server_address[1]
    threading.Thread(target=httpd.serve_forever, daemon=True).start()
    work = tempfile.mkdtemp(prefix="swupdate-mender-e2e-")
    try:
        for title, opts, scenario in SCENARIOS:
            print(title)
            mock.Server.reset()
            mock.Server.accept_after = 1
            before = len(failures)
            dev = Device(work, opts["name"], port, swupdate,
                         opts.get("key_type"), opts.get("namespace"))
            try:
                scenario(dev)
            finally:
                dev.stop()
            if len(failures) > before:
                dev.tail()
    finally:
        httpd.shutdown()
        if args.keep or failures:
            print("work directory: %s" % work)
        else:
            shutil.rmtree(work)

    print("\n%d failure(s)" % len(failures))
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
