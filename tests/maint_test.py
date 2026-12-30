#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""The hardware watchdog and the scheduled reboot, end to end.

    maint_test.py VIGILD

vigild runs on a fake system (VIGIL_SYS_ROOT) whose /dev/watchdog is a
FIFO this test reads, with VIGIL_HEALTH_LIMIT_S=3 so that a stalled thread
counts after 3 s:

  - armed at start, fed every second, the mark S95vigil reads;
  - its main thread stopped alone (ptrace's PTRACE_INTERRUPT on that one
    thread; the others, the watchdog's among them, run on): no longer fed,
    said in the log, the API and the operation log; fed again once it runs;
  - the whole process stopped (SIGSTOP, as a locked-up board): nothing fed;
    SIGCONT: fed again;
  - SIGTERM: the magic close ('V'), the mark removed;
  - SIGKILL: closed without it, the mark left for S95vigil;
  - the scheduled reboot in a +05:45 zone: due this minute but held while a
    firmware upload is under way (the API says so), gone as soon as the
    upload ends: vigild stops by itself, fed through the stop, the
    watchdog left counting (no 'V'), "scheduled_reboot" in the operation
    log (the fake system's reboot is not run).

Only the standard library.
"""
import ctypes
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

PTRACE_DETACH, PTRACE_SEIZE, PTRACE_INTERRUPT = 17, 0x4206, 0x4207
WALL = 0x40000000
LIMIT = 3


class Fifo:
    def __init__(self, path):
        os.mkfifo(path, 0o600)
        self.fd = os.open(path, os.O_RDONLY | os.O_NONBLOCK)

    def drain(self, secs):
        """What arrives within `secs`, and whether the writer closed it."""
        out, eof, end = b"", False, time.time() + secs
        while time.time() < end:
            try:
                b = os.read(self.fd, 256)
            except BlockingIOError:
                b = None
            if b:
                out += b
                continue
            if b == b"":
                eof = True
            time.sleep(0.05)
        return out, eof


def main():
    vigild = sys.argv[1]
    tmp = tempfile.mkdtemp(prefix="vigil-maint-")
    root = os.path.join(tmp, "root")
    for d in ("etc", "tmp", "proc", "dev", "var/run", "usr/sbin"):
        os.makedirs(os.path.join(root, d), exist_ok=True)
    with open(os.path.join(root, "etc/os-release"), "w") as f:
        f.write("NAME=Buildroot\nOPENIPC_VERSION=2.6\nBUILD_ID=test\nBUILD_PLATFORM=ssr621q_lite\n")
    with open(os.path.join(root, "proc/meminfo"), "w") as f:
        f.write("MemTotal: 84000 kB\nMemAvailable: 51200 kB\n")
    with open(os.path.join(root, "usr/sbin/sysupgrade"), "w") as f:
        f.write("#!/bin/sh\nexit 1\n")
    os.chmod(os.path.join(root, "usr/sbin/sysupgrade"), 0o755)
    fifo = Fifo(os.path.join(root, "dev/watchdog"))
    mark = os.path.join(root, "var/run/vigild.watchdog")

    api_port = free_port()
    shadow = os.path.join(tmp, "shadow")
    with open(shadow, "w") as f:
        f.write("root:%s:19000:0:99999:7:::\n" % HASH)
    cfg = os.path.join(tmp, "vigil.yaml")
    with open(cfg, "w") as f:
        f.write("cameras: []\nrecord:\n  path: \"\"\napi:\n  listen: 127.0.0.1:%d\n  auth: on\n  user: root\n"
                "  shadow: %s\n  users: %s\nweb:\n  listen: \"\"\nonvif_server:\n  enabled: false\n"
                "netip_server:\n  enabled: false\nrtsp_server:\n  enabled: false\n"
                "watchdog:\n  enabled: true\n  timeout: 30\n"
                % (api_port, json.dumps(shadow), json.dumps(os.path.join(tmp, "users.yaml"))))
    # Kathmandu (+05:45): the schedule is the recorder's local time.
    zone = timezone(timedelta(hours=5, minutes=45))
    env = dict(os.environ, VIGIL_SYS_ROOT=root, VIGIL_HEALTH_LIMIT_S=str(LIMIT), TZ="<+0545>-5:45")
    log_path = os.path.join(tmp, "vigild.log")
    procs = []
    libc = ctypes.CDLL(None, use_errno=True)
    libc.ptrace.argtypes = [ctypes.c_long, ctypes.c_long, ctypes.c_void_p, ctypes.c_void_p]

    def start():
        log = open(log_path, "a")
        at = os.path.getsize(log_path)
        p = subprocess.Popen([vigild, "-f", cfg, "-t", "300"], stdout=log, stderr=subprocess.STDOUT, env=env)
        procs.append(p)
        check(wait_for(lambda: "api: listening" in open(log_path).read()[at:], 10), "vigild serves the API")
        check(wait_for(lambda: "watchdog: /dev/watchdog armed" in open(log_path).read()[at:], 5), "armed at start")
        return p, at

    def said(at, text):
        return text in open(log_path).read()[at:]

    def ops(action):
        st, _, d = api.json("GET", "/api/v1/logs/operations?limit=200&action=" + action)
        return [e["detail"] for e in d["entries"]] if st == 200 else []

    api = Api(api_port)
    try:
        vd, at = start()
        got, _ = fifo.drain(3)
        check(got.count(b".") >= 2 and b"V" not in got, "fed every second (%r)" % got)
        check(open(mark).read().strip() == "30", "the mark for S95vigil: the timeout")
        st, _, m = api.json("GET", "/api/v1/system/maintenance")
        w = (m or {}).get("watchdog", {})
        check(st == 200 and w.get("armed") and w.get("fed") and w.get("timeout") == 30 and "fed" in w.get("state", ""),
              "the API: %s" % w)

        # The main thread alone stopped: the others run on, the dog goes hungry.
        rc = libc.ptrace(PTRACE_SEIZE, vd.pid, None, None)
        check(rc == 0, "ptrace seize (errno %d)" % ctypes.get_errno())
        libc.ptrace(PTRACE_INTERRUPT, vd.pid, None, None)
        os.waitpid(vd.pid, WALL)
        fifo.drain(LIMIT + 1.5)                     # what came before its limit
        got, _ = fifo.drain(2.5)
        check(got == b"", "main thread stuck: not fed (%r)" % got)
        check(said(at, "watchdog: main loop has not turned"), "the log says which thread")
        st, _, m = api.json("GET", "/api/v1/system/maintenance")
        w = (m or {}).get("watchdog", {})
        check(st == 200 and w.get("armed") and not w.get("fed") and "main loop" in w.get("state", ""),
              "the API (its own threads run): %s" % w.get("state"))
        check(any("main loop stalled" in d for d in ops("watchdog")), "the operation log too")
        libc.ptrace(PTRACE_DETACH, vd.pid, None, None)
        got, _ = fifo.drain(2.5)
        check(got.count(b".") >= 1, "it runs again: fed again (%r)" % got)
        check(wait_for(lambda: said(at, "every thread turns again"), 3), "said")

        # The whole process stopped (a board, or vigild, locked up).
        vd.send_signal(signal.SIGSTOP)
        fifo.drain(0.5)
        got, _ = fifo.drain(2.5)
        check(got == b"", "vigild stopped: not fed (%r)" % got)
        vd.send_signal(signal.SIGCONT)
        got, _ = fifo.drain(2.5)
        check(got.count(b".") >= 1, "SIGCONT: fed again (%r)" % got)

        # A clean stop: the magic close.
        vd.send_signal(signal.SIGTERM)
        check(wait_for(lambda: vd.poll() is not None, 15), "SIGTERM: stopped")
        got, eof = fifo.drain(1)
        check(eof and got.endswith(b"V"), "the magic close on a clean stop (%r)" % got[-8:])
        check(not os.path.exists(mark), "the mark removed")
        check(said(at, "watchdog: disarmed: vigild stopping"), "said")

        # Killed: no magic close, the mark left behind.
        vd, at = start()
        fifo.drain(1.5)
        vd.kill()
        vd.wait()
        got, eof = fifo.drain(1)
        check(eof and b"V" not in got, "SIGKILL: closed without the magic close (%r)" % got)
        check(os.path.exists(mark), "the mark left for S95vigil")

        # The scheduled reboot, held while a firmware upload is under way.
        # All within one minute, and that waited for before the upload: one
        # that stands still is dropped after 10 to 20 s, and holds nothing.
        if datetime.now(zone).second > 40:
            time.sleep(61 - datetime.now(zone).second)
        vd, at = start()
        up = socket.create_connection(("127.0.0.1", api_port), timeout=10)
        up.sendall(("POST /api/v1/system/firmware/upgrade?confirm=0 HTTP/1.1\r\nHost: x\r\nAuthorization: %s\r\n"
                    "Content-Type: application/gzip\r\nContent-Length: 4000000\r\n\r\n" % api.auth).encode()
                   + b"\x1f\x8b" + b"\0" * 1000)
        check(wait_for(lambda: api.json("GET", "/api/v1/system/firmware/upgrade")[2].get("state") == "receiving", 5),
              "an upload under way")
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
        check("watchdog: left counting (30 s) for the reboot" in text, "the watchdog left counting")
        check("reboot: not on a fake system" in text, "and the fake system's reboot not run")
        got, eof = fifo.drain(1)
        check(eof and b"V" not in got and got.count(b".") >= 1, "fed to the end, no magic close (%r)" % got[-8:])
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
