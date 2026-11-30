#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""The scheduled reboot, end to end.

    maint_test.py VIGILD

vigild runs on a fake system (VIGIL_SYS_ROOT) in a +05:45 zone; the reboot
is due this minute but held while a firmware upload is under way (the API
says so), and goes as soon as the upload ends: vigild stops by itself,
"scheduled_reboot" in the operation log (the fake system's reboot is not
run); started again within the minute, it does not go again.

Only the standard library.
"""
import json
import os
import signal
import socket
import subprocess
import sys
import tempfile
import time
from datetime import datetime, timedelta, timezone

from api_test import HASH, Api, check, failures, free_port, wait_for

def main():
    vigild = sys.argv[1]
    tmp = tempfile.mkdtemp(prefix="vigil-maint-")
    root = os.path.join(tmp, "root")
    for d in ("etc", "tmp", "proc", "usr/sbin"):
        os.makedirs(os.path.join(root, d), exist_ok=True)
    with open(os.path.join(root, "etc/os-release"), "w") as f:
        f.write("NAME=Buildroot\nOPENIPC_VERSION=2.6\nBUILD_ID=test\nBUILD_PLATFORM=ssr621q_lite\n")
    with open(os.path.join(root, "proc/meminfo"), "w") as f:
        f.write("MemTotal: 84000 kB\nMemAvailable: 51200 kB\n")
    with open(os.path.join(root, "usr/sbin/sysupgrade"), "w") as f:
        f.write("#!/bin/sh\nexit 1\n")
    os.chmod(os.path.join(root, "usr/sbin/sysupgrade"), 0o755)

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
    # Kathmandu (+05:45): the schedule is the recorder's local time.
    zone = timezone(timedelta(hours=5, minutes=45))
    env = dict(os.environ, VIGIL_SYS_ROOT=root, TZ="<+0545>-5:45")
    log_path = os.path.join(tmp, "vigild.log")
    procs = []

    def start():
        log = open(log_path, "a")
        at = os.path.getsize(log_path)
        p = subprocess.Popen([vigild, "-f", cfg, "-t", "300"], stdout=log, stderr=subprocess.STDOUT, env=env)
        procs.append(p)
        check(wait_for(lambda: "api: listening" in open(log_path).read()[at:], 10), "vigild serves the API")
        return p, at

    def said(at, text):
        return text in open(log_path).read()[at:]

    def ops(action):
        st, _, d = api.json("GET", "/api/v1/logs/operations?limit=200&action=" + action)
        return [e["detail"] for e in d["entries"]] if st == 200 else []

    api = Api(api_port)
    try:
        # The scheduled reboot, held while a firmware upload is under way.
        vd, at = start()
        up = socket.create_connection(("127.0.0.1", api_port), timeout=10)
        up.sendall(("POST /api/v1/system/firmware/upgrade?confirm=0 HTTP/1.1\r\nHost: x\r\nAuthorization: %s\r\n"
                    "Content-Type: application/gzip\r\nContent-Length: 4000000\r\n\r\n" % api.auth).encode()
                   + b"\x1f\x8b" + b"\0" * 1000)
        check(wait_for(lambda: api.json("GET", "/api/v1/system/firmware/upgrade")[2].get("state") == "receiving", 5),
              "an upload under way")
        now = datetime.now(zone)
        if now.second > 40:
            time.sleep(61 - now.second)
            now = datetime.now(zone)
        hhmm = now.strftime("%H:%M")
        st, _, _ = api.json("PUT", "/api/v1/config/reboot", {"schedule": "daily", "day": "sun", "time": hhmm})
        check(st == 200, "reboot daily at %s (+05:45), this minute (%s)" % (hhmm, st))

        def held():
            d = api.json("GET", "/api/v1/system/maintenance")[2] or {}
            b = d.get("reboot", {})
            return b if b.get("held") else None
        b = wait_for(held, 5) or {}
        check("firmware upgrade" in b.get("held_by", "") and b.get("held_local", "").startswith(
              now.strftime("%a %Y-%m-%d ") + hhmm), "held, the API says by what: %s" % b)
        check(any("held: a firmware upgrade" in d for d in ops("scheduled_reboot")), "the operation log: held")
        time.sleep(2)
        check(vd.poll() is None, "not while the upload goes on")
        up.close()
        check(wait_for(lambda: vd.poll() is not None, 20), "the upload gone: vigild stops for the reboot")
        text = open(log_path).read()[at:]
        check("scheduled reboot (daily at %s" % hhmm in text and "after it was held" in text, "the log says so")
        check("reboot: not on a fake system" in text, "and the fake system's reboot not run")
        vd, at = start()
        check(any("daily at %s" % hhmm in d for d in ops("scheduled_reboot")), "the operation log: rebooted")
        time.sleep(1.5)
        check(vd.poll() is None and not said(at, "scheduled reboot (daily"),
              "started again within the minute: not again (the instant kept in /tmp)")
        vd.send_signal(signal.SIGTERM)
        vd.wait(15)
    finally:
        for p in procs:
            if p.poll() is None:
                p.kill()
                p.wait()
    if failures:
        print("%d failed; vigild's log: %s" % (len(failures), log_path))
        sys.exit(1)
    print("all passed")


if __name__ == "__main__":
    main()
