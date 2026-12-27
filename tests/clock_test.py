#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""End-to-end test of the recorder's clock being set while it runs: what is
timed must not follow it (src/arch/vg_wait.h).

    clock_test.py VIGILD CLOCK_SHIM_SO CLIP

A NETIP camera live, the hardware watchdog a FIFO; the wall clock then goes
ahead by 40 s five times (NTP over a slow clock chip) and back by as much.
The camera stays connected ("no video for 5 s" was said of one whose next
picture had not come yet: here a picture a second, so that it has not), the
watchdog is fed as before.
"""
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import threading
import time

from dahua_test import HERE, Api, check, failures, free_port, wait_for


def main():
    vigild, shim, clip = (os.path.abspath(x) for x in sys.argv[1:4])
    tmp = tempfile.mkdtemp(prefix="vigil-clock-")
    root = os.path.join(tmp, "root")
    os.makedirs(os.path.join(root, "dev"))
    dog = os.path.join(root, "dev/watchdog")
    os.mkfifo(dog)
    off = os.path.join(tmp, "off")
    vlog = os.path.join(tmp, "vigild.log")
    cam, port = free_port(), free_port()
    fed = []

    def eat():
        fd = os.open(dog, os.O_RDWR)
        while True:
            for _ in os.read(fd, 64):
                fed.append(time.monotonic())

    def step(s):
        with open(off, "r+b") as f:
            f.write(struct.pack("q", s))

    with open(off, "wb") as f:
        f.write(struct.pack("q", 0))
    threading.Thread(target=eat, daemon=True).start()
    cfg = os.path.join(tmp, "vigil.yaml")
    with open(cfg, "w") as f:
        f.write("cameras:\n  - protocol: netip\n    host: 127.0.0.1\n    port: %d\n    user: admin\n"
                "record:\n  path: \"\"\nwatchdog:\n  enabled: true\n  timeout: 10\n"
                "api:\n  listen: \"127.0.0.1:%d\"\n  auth: false\n"
                "rtsp_server:\n  enabled: false\nonvif_server:\n  enabled: false\nnetip_server:\n  enabled: false\n"
                "web:\n  enabled: false\n" % (cam, port))
    procs = [subprocess.Popen([sys.executable, os.path.join(HERE, "netip_server.py"), clip, "--port", str(cam), "--fps", "1", "--audio", "pcma"],
                              stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)]
    procs.append(subprocess.Popen([vigild, "-f", cfg], stdout=open(vlog, "w"), stderr=subprocess.STDOUT,
                                  env=dict(os.environ, LD_PRELOAD=shim, CLOCK_SHIM=off, VIGIL_SYS_ROOT=root)))
    api = Api(port)

    def log():
        return open(vlog).read()

    def frames():
        st, d = api.call("GET", "/api/v1/status")
        return next(iter((d or {}).get("channels", [])), {})

    try:
        check(wait_for(lambda: "CAM1 127.0.0.1: online" in log() and "api: listening" in log(), 20), "the camera is online")
        check(wait_for(lambda: len(fed) >= 3, 10), "the watchdog is fed (%d)" % len(fed))
        for steps, what in ((range(40, 201, 40), "ahead"), (range(160, -1, -40), "back")):
            n, t0 = log().count("online"), time.monotonic()
            for s in steps:
                step(s)
                time.sleep(1.3)
            times = [t0] + [t for t in fed if t > t0] + [time.monotonic()]
            gap = max(b - a for a, b in zip(times, times[1:]))
            check("no video for" not in log() and log().count("online") == n, "%s: the camera stays" % what)
            check(frames().get("state") == "live", "%s: live (%s)" % (what, frames().get("state")))
            check(gap < 4, "%s: the watchdog fed, %.1f s apart at most" % (what, gap))
        check("not turned" not in log(), "no thread counted as stalled")
        t0 = time.monotonic()
        procs[1].terminate()
        try:
            procs[1].wait(20)
        except subprocess.TimeoutExpired:
            pass
        check(procs[1].poll() == 0 and time.monotonic() - t0 < 10, "it stops as quickly (%.1f s)" % (time.monotonic() - t0))
    finally:
        for p in procs:
            if p.poll() is None:
                p.kill()
            p.wait()
        if failures:
            print("\n".join(log().splitlines()[-25:]))
        shutil.rmtree(tmp, ignore_errors=True)
    print("%d failed" % len(failures))
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
