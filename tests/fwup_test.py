#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""The firmware upgrade end to end through the API (docs/api.md, "Firmware").

    fwup_test.py VIGILD FAKE_SYSUPGRADE

vigild runs on a fake system (VIGIL_SYS_ROOT: an OpenIPC os-release, a
release archive on /mnt/sda1, tests/fake_sysupgrade.sh as sysupgrade) and
is driven as a web page would: what runs and what is offered, a damaged
upload refused, a good one received as a form and verified, the
confirmation, the WebSocket's "upgrade" messages, vigild stopped by
sysupgrade the way S95vigil stops it (and the screen kept), what the next
vigild says after a refusal in sysupgrade's own words, and after the
"reboot" onto the new build. The online check reads a manifest through a
file:// URL. Only the standard library.
"""
import hashlib
import io
import json
import os
import shutil
import struct
import subprocess
import sys
import tarfile
import tempfile
import time
import urllib.request
import uuid

from api_test import HASH, Api, WebSocket, check, failures, free_port, wait_for

OLD, NEW = "local-20261127-build", "nightly-20261128-aaaaaaa"


def release(build):
    return ("NAME=Buildroot\nOPENIPC_VERSION=2.6.11.27\nGITHUB_VERSION=\"test\"\n"
            "BUILD_OPTION=lite\nBUILD_ID=%s\nBUILD_PLATFORM=ssr621q_lite\n" % build)


def firmware_bin(soc):
    """A uImage named for `soc`, then a squashfs at the next 64 KiB."""
    payload = bytes((i * 7) & 0xFF for i in range(100000))
    hdr = bytearray(64)
    hdr[0:4] = b"\x27\x05\x19\x56"
    hdr[8:12] = struct.pack(">I", 1795805739)
    hdr[12:16] = struct.pack(">I", len(payload))
    name = ("Linux-4.9.84-%s" % soc).encode()
    hdr[32:32 + len(name)] = name
    img = bytes(hdr) + payload
    img += b"\xff" * (65536 * 2 - len(img))
    return img + b"hsqs" + bytes(i & 0xFF for i in range(50000))


def archive(path, soc="ssr621q", bad_md5=False):
    fw = firmware_bin(soc)
    md5 = "0" * 32 if bad_md5 else hashlib.md5(fw).hexdigest()
    buf = io.BytesIO()
    with tarfile.open(fileobj=buf, mode="w:gz") as t:
        for name, data in (("firmware.bin.%s" % soc, fw),
                           ("firmware.bin.%s.md5sum" % soc, ("%s  firmware.bin.%s\n" % (md5, soc)).encode())):
            ti = tarfile.TarInfo(name)
            ti.size = len(data)
            ti.mtime = 1795805739
            t.addfile(ti, io.BytesIO(data))
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "wb") as f:
        f.write(buf.getvalue())
    return buf.getvalue()


def multipart(fields, filename, data):
    b = uuid.uuid4().hex
    out = b""
    for k, v in fields:
        out += ("--%s\r\nContent-Disposition: form-data; name=\"%s\"\r\n\r\n%s\r\n" % (b, k, v)).encode()
    out += ("--%s\r\nContent-Disposition: form-data; name=\"firmware\"; filename=\"%s\"\r\n"
            "Content-Type: application/gzip\r\n\r\n" % (b, filename)).encode() + data + b"\r\n"
    out += ("--%s--\r\n" % b).encode()
    return "multipart/form-data; boundary=" + b, out


def post_raw(api, path, ctype, data):
    req = urllib.request.Request(api.base + path, data=data, method="POST")
    req.add_header("Authorization", api.auth)
    req.add_header("Content-Type", ctype)
    try:
        with urllib.request.urlopen(req, timeout=30) as r:
            return r.status, json.loads(r.read() or b"null")
    except urllib.error.HTTPError as e:
        return e.code, json.loads(e.read() or b"null")


def main():
    vigild, fake = sys.argv[1], sys.argv[2]
    # The manifest's and the archives' file:// URLs under it must fit
    # vigild's URL buffers (160 bytes): a build tree deep down works in the
    # system's temporary directory instead (nothing here needs a disk).
    tmp = tempfile.mkdtemp(prefix="vigil-fwup-", dir=os.getcwd() if len(os.getcwd()) < 60 else None)
    root = os.path.join(tmp, "root")
    for d in ("etc", "tmp", "proc", "usr/sbin", "mnt/sda1", "srv"):
        os.makedirs(os.path.join(root, d), exist_ok=True)
    with open(os.path.join(root, "etc/os-release"), "w") as f:
        f.write(release(OLD))
    with open(os.path.join(root, "proc/meminfo"), "w") as f:
        f.write("MemTotal: 84000 kB\nMemAvailable: 51200 kB\n")
    shutil.copy(fake, os.path.join(root, "usr/sbin/sysupgrade"))
    # What vigild looks for on the system (curl for the manifest) is the host's.
    os.makedirs(os.path.join(root, "usr/bin"), exist_ok=True)
    for prog in ("curl",):
        where = shutil.which(prog)
        if where:
            os.symlink(where, os.path.join(root, "usr/bin", prog))
    on_disk = "/mnt/sda1/openipc.ssr621q-nor-lite-split.tgz"
    good = archive(root + on_disk)
    bad = archive(os.path.join(tmp, "bad.tgz"), bad_md5=True)
    manifest = os.path.join(root, "srv/manifest.flat")
    with open(manifest, "w") as f:
        f.write("%s ssr621q_lite nor_split %d file://%s\n@channel nightly %s\n@channel latest %s\n"
                % (NEW, len(good), root + on_disk, NEW, NEW))

    api_port = free_port()
    shadow = os.path.join(tmp, "shadow")
    with open(shadow, "w") as f:
        f.write("root:%s:19000:0:99999:7:::\n" % HASH)
    cfg = os.path.join(tmp, "vigil.yaml")
    with open(cfg, "w") as f:
        f.write("cameras: []\nrecord:\n  path: \"\"\napi:\n  listen: 127.0.0.1:%d\n  auth: on\n  user: root\n"
                "  shadow: %s\n  users: %s\nweb:\n  listen: \"\"\nonvif_server:\n  enabled: false\n"
                "netip_server:\n  enabled: false\nrtsp_server:\n  enabled: false\n"
                % (api_port, json.dumps(shadow), json.dumps(os.path.join(tmp, "users.yaml"))))
    su_args = os.path.join(tmp, "su-args")
    restarted = os.path.join(tmp, "restarted")
    env = dict(os.environ, VIGIL_SYS_ROOT=root, FAKE_SU_ROOT=root, FAKE_SU_ARGS=su_args, FAKE_SU_DELAY="0.3",
               FAKE_SU_STOP="kill -TERM $PARENT", FAKE_SU_RESTART="touch %s" % restarted,
               MANIFEST_URL="file://" + manifest)
    env.pop("FAKE_SU_FAIL", None)
    log_path = os.path.join(tmp, "vigild.log")
    procs = []

    def start(fail=None):
        e = dict(env)
        if fail:
            e["FAKE_SU_FAIL"] = fail
        log = open(log_path, "a")
        mark = os.path.getsize(log_path)
        p = subprocess.Popen([vigild, "-f", cfg, "-t", "120"], stdout=log, stderr=subprocess.STDOUT, env=e)
        procs.append(p)
        ok = wait_for(lambda: "api: listening" in open(log_path).read()[mark:], 10)
        check(ok, "vigild serves the API")
        return p

    def state(api):
        st, _, d = api.json("GET", "/api/v1/system/firmware/upgrade")
        return d if st == 200 else {}

    def wait_state(api, want, secs=20):
        return wait_for(lambda: (lambda d: d if d.get("state") in want else None)(state(api)), secs) or state(api)

    try:
        vd = start("md5")
        api = Api(api_port)
        st, _, fw = api.json("GET", "/api/v1/system/firmware")
        check(st == 200 and fw["managed"] and fw["current"]["build"] == OLD and fw["current"]["soc"] == "ssr621q"
              and fw["upgrade"]["state"] == "idle", "what runs: %s" % (fw and fw.get("current")))
        check([a["path"] for a in fw["archives"]] == [on_disk] and fw["archives"][0]["ours"] and
              fw["archives"][0]["size"] == len(good), "the archive on the disk is offered")
        st, _, _ = Api(api_port, user=None).json("GET", "/api/v1/system/firmware")
        check(st == 401, "no credentials: 401")

        # The online check, from the manifest.
        if not shutil.which("curl"):
            print("no curl: the online check is not tried")
        st, _, d = api.json("POST", "/api/v1/system/firmware/check")
        check(st == 202, "check started (%s)" % st)
        on = wait_for(lambda: (lambda o: o if o.get("checked") and not o["running"] else None)(
            api.json("GET", "/api/v1/system/firmware")[2]["online"]), 15) or {}
        check(on.get("ok") and on["platform"] == "ssr621q_lite" and on["nightly"]["build"] == NEW and
              on["nightly"]["size"] == len(good) and not on["listed"] and len(on["builds"]) == 1,
              "online: nightly %s for ssr621q_lite" % (on.get("nightly") or {}).get("build"))

        ws = WebSocket(api_port, api.auth)
        check(ws.status == 101, "WebSocket")

        # A damaged archive, raw: received, then refused at the check.
        st, d = post_raw(api, "/api/v1/system/firmware/upgrade?confirm=0", "application/gzip", bad)
        check(st == 202 and d["source"] == "upload", "raw upload accepted (%s)" % st)
        d = wait_state(api, ("failed", "ready"))
        check(d.get("state") == "failed" and "does not match its checksum" in d["message"],
              "a damaged archive: %s" % d.get("message"))
        api.json("POST", "/api/v1/system/firmware/upgrade/dismiss")

        # Bad requests.
        st, _, _ = api.json("POST", "/api/v1/system/firmware/upgrade", {"channel": "beta"})
        check(st == 400, "an unknown channel: 400")
        st, _, _ = api.json("POST", "/api/v1/system/firmware/upgrade", {"path": "/etc/passwd"})
        check(st == 400, "a path off the disks: 400")
        st, _, _ = api.json("POST", "/api/v1/system/firmware/upgrade", {"path": on_disk, "build": NEW})
        check(st == 400, "two sources: 400")

        # A good one as a form, asked first.
        ctype, body = multipart([("wipe", "0"), ("confirm", "0")], "openipc.ssr621q-nor-lite-split.tgz", good)
        st, d = post_raw(api, "/api/v1/system/firmware/upgrade", ctype, body)
        check(st == 202, "form upload accepted (%s %s)" % (st, d))
        d = wait_state(api, ("ready", "failed"))
        check(d.get("state") == "ready" and d["from"]["build"] == OLD and d["to"]["kernel"] == "Linux-4.9.84-ssr621q"
              and d["what"] == "openipc.ssr621q-nor-lite-split.tgz" and d["percent"] == 50,
              "verified, waits: %s, %s" % (d.get("state"), d.get("message")))
        st, _, _ = api.json("POST", "/api/v1/system/firmware/upgrade", {"path": on_disk})
        check(st == 409, "a second upgrade: 409")
        st, _, d = api.json("POST", "/api/v1/system/firmware/upgrade/confirm")
        check(st == 202, "confirmed (%s)" % st)
        # sysupgrade stops vigild (S95vigil stop, here kill -TERM).
        check(wait_for(lambda: vd.poll() is not None, 15), "vigild stopped by sysupgrade")
        text = open(log_path).read()
        check("stopping for the firmware upgrade: the screen stays as it is" in text and
              "servers stopped" in text, "it said why, and kept the screen")
        msgs = ws.find(lambda m: m.get("type") == "upgrade")
        states = [m["data"]["state"] for m in msgs]
        # Every state, in order, however short (the damaged upload failed
        # and was dismissed, ready was confirmed, within one push).
        changes = [x for i, x in enumerate(states) if not i or x != states[i - 1]]
        want = ["failed", "idle", "ready", "stopping", "flashing"]
        check([x for x in changes if x in want] == want and states[-1] == "flashing" and
              next((m["data"]["message"] for m in msgs if m["data"]["state"] == "failed"), "").find(
                  "does not match its checksum") >= 0,
              "WebSocket \"upgrade\" messages: %s" % changes)
        ws.close()
        # It refused (FAKE_SU_FAIL=md5) and started vigild again.
        check(wait_for(lambda: os.path.exists(restarted), 15), "sysupgrade refused and started vigild again")
        vd = start()
        d = state(api)
        check(d.get("state") == "failed" and "Wrong checksum!" in d["message"] and
              "Nothing was written" in d["message"] and "Wrong checksum! Aborting." in d.get("log", ""),
              "the next vigild says why: %s" % d.get("message"))
        api.json("POST", "/api/v1/system/firmware/upgrade/dismiss")

        # From the disk, confirmed at once: through to the reboot.
        st, _, d = api.json("POST", "/api/v1/system/firmware/upgrade", {"path": on_disk, "wipe": False})
        check(st == 202, "from the disk (%s %s)" % (st, d))
        check(wait_for(lambda: vd.poll() is not None, 20), "vigild stopped by sysupgrade")
        check(wait_for(lambda: "Unconditional reboot" in open(os.path.join(root, "tmp/vigil-fwup/sysupgrade.log"))
                       .read(), 15), "sysupgrade went through to the reboot")
        with open(su_args) as f:
            check(f.read().strip() == "--archive=" + root + on_disk, "sysupgrade --archive=<the disk's file>")
        check(os.path.exists(os.path.join(root, "etc/vigil.upgrade")), "the marker on the overlay")
        # The reboot: /tmp gone, the new build.
        shutil.rmtree(os.path.join(root, "tmp"))
        os.makedirs(os.path.join(root, "tmp"))
        with open(os.path.join(root, "etc/os-release"), "w") as f:
            f.write(release(NEW))
        vd = start()
        st, _, fw = api.json("GET", "/api/v1/system/firmware")
        check(fw["current"]["build"] == NEW and fw["upgrade"]["state"] == "done" and
              OLD in fw["upgrade"]["message"], "after the reboot: %s" % fw["upgrade"]["message"])
        vd.send_signal(15)
        vd.wait(10)
    finally:
        for p in procs:
            if p.poll() is None:
                p.kill()
        if failures:
            print(open(log_path).read()[-4000:])
        shutil.rmtree(tmp, ignore_errors=True)
    if failures:
        print("%d FAILED" % len(failures))
        sys.exit(1)
    print("PASS")


if __name__ == "__main__":
    main()
