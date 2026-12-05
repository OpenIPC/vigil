#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""The memory split set at start (mode.auto_split, docs/management.md), end
to end.

    autosplit_test.py VIGILD

vigild runs on a fake system (VIGIL_SYS_ROOT: an OpenIPC os-release, a
/proc/cmdline, fake fw_printenv and fw_setenv keeping a U-Boot environment
in files) as the generic platform made to split 256 MB through osmem
(VIGIL_GENERIC_SPLIT=256), in mode 4xip:

  - first start on the firmware's default (osmem=32M, mem=32M on the
    kernel's command line): osmem and the marker written, the API says
    so, the operation log too, and vigild stops by itself for the reboot
    (the fake system's reboot is not run);
  - the "reboot" (the kernel's mem= now the mode's): no write, no reboot,
    the API says the split was set at first start;
  - a U-Boot that ignored osmem (mem=32M again, the marker there): logged,
    no write, no second reboot;
  - mode.auto_split false, the marker gone: nothing written, no reboot;
  - no fw_setenv: nothing written, no reboot, the API says why.

Only the standard library.
"""
import json
import os
import signal
import subprocess
import sys
import tempfile

from api_test import Api, check, failures, free_port, wait_for

PRINTENV = r"""#!/bin/sh
# fw_printenv [-n] NAME, from $VIGIL_SYS_ROOT/uboot-env/NAME
[ "$1" = "-n" ] && shift
f="$VIGIL_SYS_ROOT/uboot-env/$1"
[ -f "$f" ] || { echo "## Error: \"$1\" not defined" >&2; exit 1; }
cat "$f"; echo
"""
SETENV = r"""#!/bin/sh
# fw_setenv NAME [VALUE]: written, or unset without one; each call logged.
echo "fw_setenv $*" >> "$VIGIL_SYS_ROOT/fw.log"
mkdir -p "$VIGIL_SYS_ROOT/uboot-env"
if [ $# -ge 2 ]; then printf %s "$2" > "$VIGIL_SYS_ROOT/uboot-env/$1"; else rm -f "$VIGIL_SYS_ROOT/uboot-env/$1"; fi
"""


def main():
    vigild = sys.argv[1]
    tmp = tempfile.mkdtemp(prefix="vigil-autosplit-")
    root = os.path.join(tmp, "root")
    for d in ("etc", "tmp", "proc", "dev", "var/run", "usr/sbin", "uboot-env"):
        os.makedirs(os.path.join(root, d), exist_ok=True)
    with open(os.path.join(root, "etc/os-release"), "w") as f:
        f.write("NAME=Buildroot\nOPENIPC_VERSION=2.6\nBUILD_ID=test\nBUILD_PLATFORM=hi3521a_lite\n")
    with open(os.path.join(root, "proc/meminfo"), "w") as f:
        f.write("MemTotal: 26000 kB\nMemAvailable: 4000 kB\n")
    for name, text in (("fw_printenv", PRINTENV), ("fw_setenv", SETENV)):
        p = os.path.join(root, "usr/sbin", name)
        with open(p, "w") as f:
            f.write(text)
        os.chmod(p, 0o755)
    env_dir = os.path.join(root, "uboot-env")
    fwlog = os.path.join(root, "fw.log")

    def setenv(name, value):
        p = os.path.join(env_dir, name)
        if value is None:
            if os.path.exists(p):
                os.remove(p)
        else:
            with open(p, "w") as f:
                f.write(value)

    def getenv(name):
        p = os.path.join(env_dir, name)
        return open(p).read() if os.path.exists(p) else None

    def boot(mem):
        """The kernel's command line as U-Boot would pass it."""
        with open(os.path.join(root, "proc/cmdline"), "w") as f:
            f.write("mem=%s console=ttyAMA0,115200 panic=20 root=/dev/mtdblock3 rootfstype=squashfs\n" % mem)
        if os.path.exists(fwlog):
            os.remove(fwlog)

    def writes():
        return open(fwlog).read().splitlines() if os.path.exists(fwlog) else []

    setenv("osmem", "32M")
    setenv("totalmem", "256M")
    setenv("bootargs", "mem=${osmem} console=ttyAMA0,115200 panic=20 root=/dev/mtdblock3 rootfstype=squashfs")

    api_port = free_port()
    cfg = os.path.join(tmp, "vigil.yaml")

    def config(auto_split=True):
        with open(cfg, "w") as f:
            f.write("mode:\n  ip: 4\n  auto_split: %s\ncameras: []\nrecord:\n  path: \"\"\n"
                    "api:\n  listen: 127.0.0.1:%d\n  auth: false\nweb:\n  listen: \"\"\n"
                    "onvif_server:\n  enabled: false\nnetip_server:\n  enabled: false\nrtsp_server:\n  enabled: false\n"
                    % ("true" if auto_split else "false", api_port))

    env = dict(os.environ, VIGIL_SYS_ROOT=root, VIGIL_GENERIC_SPLIT="256")
    log_path = os.path.join(tmp, "vigild.log")
    open(log_path, "w").close()
    procs = []
    api = Api(api_port, user=None)

    def start(secs):
        log = open(log_path, "a")
        at = os.path.getsize(log_path)
        p = subprocess.Popen([vigild, "-f", cfg, "-t", str(secs)], stdout=log, stderr=subprocess.STDOUT, env=env)
        procs.append(p)
        check(wait_for(lambda: "api: listening" in open(log_path).read()[at:], 10), "vigild serves the API")
        return p, at

    def said(at, text):
        return text in open(log_path).read()[at:]

    def auto():
        st, _, d = api.json("GET", "/api/v1/system/mode")
        return (d or {}).get("auto_split", {}) if st == 200 else {}

    def settled():
        a = auto()
        return a if a.get("state") not in (None, "checking") else None

    def ops():
        st, _, d = api.json("GET", "/api/v1/logs/operations?limit=200&action=mode")
        return [e["detail"] for e in d["entries"]] if st == 200 else []

    try:
        # The first start on the firmware's default split. 4 IP 1080P
        # cameras, three sub-streams (D1) and a main stream at 7 bytes a
        # pixel, and 24 MB: 48 MB in steps of 8 (22.0 rounded up to 22, and
        # 24, 46), Linux the other 208.
        config()
        boot("32M")
        vd, at = start(60)
        a = wait_for(settled, 10) or {}
        check(a.get("state") == "rebooting" and a.get("linux_mb") == 208 and a.get("media_mb") == 48 and
              a.get("booted_linux_mb") == 32 and a.get("mode") == "4 channels", "the API: being set (%s)" % a)
        check(any("memory split set at start, osmem 208M" in d for d in ops()), "the operation log says so")
        check(wait_for(lambda: vd.poll() is not None, 20), "vigild stops by itself for the reboot")
        check(said(at, "memory split: Setting up memory for mode 4 channels: restarting") and
              said(at, "reboot asked for") and said(at, "reboot: not on a fake system"),
              "the log: the notice, the reboot asked for (not run on a fake system)")
        check(getenv("osmem") == "208M" and getenv("vigil_split") == "208M/256M" and getenv("totalmem") == "256M",
              "the environment: osmem %s, marker %s" % (getenv("osmem"), getenv("vigil_split")))
        check(writes() == ["fw_setenv osmem 208M", "fw_setenv vigil_split 208M/256M"], "written: %s" % writes())

        # After the reboot: the kernel booted with the mode's split.
        boot("208M")
        vd, at = start(5)
        a = wait_for(settled, 10) or {}
        check(a.get("state") == "set_at_start" and "set at first start" in a.get("message", ""),
              "second start: the split in force, set at first start (%s)" % a)
        check(wait_for(lambda: vd.poll() is not None, 20) and vd.returncode == 0, "ran its time and stopped")
        check(not writes() and not said(at, "reboot asked for"), "nothing written, no reboot: %s" % writes())

        # Within the margin (205M, under a step of 8 from 208M): left alone.
        boot("209920K")
        vd, at = start(4)
        a = wait_for(settled, 10) or {}
        check(a.get("state") == "set_at_start" and a.get("booted_linux_mb") == 205, "205 MB: within a step (%s)" % a)
        vd.wait(20)
        check(not writes() and not said(at, "reboot asked for"), "no reboot for a rounding")

        # U-Boot ignored osmem: the kernel still gets mem=32M.
        boot("32M")
        vd, at = start(4)
        a = wait_for(settled, 10) or {}
        check(a.get("state") == "not_taken" and "not rebooting again" in a.get("message", ""),
              "set before and not in force: said, not set again (%s)" % a)
        vd.wait(20)
        check(not writes() and not said(at, "reboot asked for") and said(at, "U-Boot does not pass osmem on"),
              "no second reboot, the log says why: %s" % writes())

        # Switched off: the marker gone, the default split back.
        setenv("vigil_split", None)
        setenv("osmem", "32M")
        config(auto_split=False)
        boot("32M")
        vd, at = start(4)
        a = wait_for(settled, 10) or {}
        check(a.get("state") == "off", "mode.auto_split false: off (%s)" % a)
        vd.wait(20)
        check(not writes() and not said(at, "reboot asked for"), "nothing written, no reboot")

        # No fw_setenv: nothing to write it with.
        config()
        os.remove(os.path.join(root, "usr/sbin/fw_setenv"))
        vd, at = start(4)
        a = wait_for(settled, 10) or {}
        check(a.get("state") == "failed" and "no fw_setenv" in a.get("message", ""), "no fw_setenv: failed (%s)" % a)
        vd.wait(20)
        check(not said(at, "reboot asked for") and getenv("osmem") == "32M", "no reboot")
    finally:
        for p in procs:
            if p.poll() is None:
                p.send_signal(signal.SIGTERM)
                try:
                    p.wait(10)
                except subprocess.TimeoutExpired:
                    p.kill()
                    p.wait()
    if failures:
        print("%d failed; vigild's log: %s" % (len(failures), log_path))
        sys.exit(1)
    print("all passed")


if __name__ == "__main__":
    main()
