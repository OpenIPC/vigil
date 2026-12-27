#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""The cameras' clocks set to the recorder's (cameras[].time_sync).

    time_sync_test.py VIGILD CLIP

A NETIP camera (netip_server.py) and RTSP cameras (fake_rtsp.py) whose
ONVIF service (fake_onvif_events.py) has a clock an hour slow, one in
another time zone, one that is right and one that is wrong but not to be
touched; vigild in Moscow's zone. The last one's switch is then turned on
over the API, its stream not reconnected. (Dahua's clock: dahua_test.py.)
"""
import json
import os
import re
import subprocess
import sys
import tempfile
import time

from api_test import Api, check, failures, free_port, wait_for

HERE = os.path.dirname(os.path.abspath(__file__))
PW = "camsecret"


def main():
    vigild, clip = sys.argv[1], sys.argv[2]
    tmp = tempfile.mkdtemp(prefix="vigil-time-", dir=os.getcwd())
    procs, port = [], {k: free_port() for k in ("api", "netip", "rtsp", "slow", "zone", "right", "off")}

    def run(name, *args, env=None):
        path = os.path.join(tmp, name + ".log")
        procs.append(subprocess.Popen(list(args), stdout=open(path, "w"), stderr=subprocess.STDOUT, env=env))
        return lambda: open(path).read()

    def fake(name, script, *args):
        return run(name, sys.executable, os.path.join(HERE, script), *args)

    netip = fake("netip", "netip_server.py", clip, "--port", str(port["netip"]), "--password", PW)
    fake("rtsp", "fake_rtsp.py", clip, "--port", str(port["rtsp"]), "--audio", "none")
    moscow = ("--tz", "MSK-3", "--tz-off", "10800")
    onvif = {k: fake(k, "fake_onvif_events.py", "--port", str(port[k]), "--password", PW, *a) for k, a in (
        ("slow", ("--clock-off", "-3600") + moscow),
        ("zone", ("--tz", "CST-8", "--tz-off", "28800", "--tz-new", "10800")),
        ("right", moscow),
        ("off", ("--clock-off", "7200") + moscow))}

    def rtsp(k, sync):
        return ("  - protocol: rtsp\n    host: 127.0.0.1\n    port: %d\n    user: admin\n    password: %s\n"
                "    path: /%s\n    onvif_port: %d\n    onvif_path: /onvif/device_service\n    events: \"off\"\n"
                "    time_sync: \"%s\"\n" % (port["rtsp"], PW, k, port[k], sync))
    cfg = os.path.join(tmp, "vigil.yaml")
    with open(cfg, "w") as f:
        f.write("version: 1\ncameras:\n"
                "  - protocol: netip\n    host: 127.0.0.1\n    port: %d\n    user: admin\n    password: %s\n"
                "    time_sync: \"on\"\n" % (port["netip"], PW)
                + rtsp("slow", "on") + rtsp("zone", "on") + rtsp("right", "on") + rtsp("off", "off") +
                "record:\n  path: \"\"\napi:\n  listen: \"127.0.0.1:%d\"\n  auth: false\n"
                "rtsp_server:\n  enabled: false\nonvif_server:\n  enabled: false\nnetip_server:\n  enabled: false\n"
                "web:\n  enabled: false\n" % port["api"])
    wait_for(lambda: all("events on" in f() for f in onvif.values()) and "netip_server" in netip(), 10)
    said = run("vigild", vigild, "-f", cfg, "-t", "90", env=dict(os.environ, TZ="MSK-3"))
    try:
        if not check(wait_for(lambda: "api: listening" in said(), 30), "vigild serves the API"):
            sys.exit(1)
        api = Api(port["api"])
        check(wait_for(lambda: "clock set: " in netip(), 20), "NETIP: the clock set")
        m = re.search(r"clock set: (\S+ \S+)", netip())
        now = time.gmtime(time.time() + 10800)
        t = m and time.strptime(m.group(1), "%Y-%m-%d %H:%M:%S")
        check(t and abs(time.mktime(t) - time.mktime(now)) < 25, "NETIP: Moscow's time (%s)" % (m and m.group(1)))
        check(wait_for(lambda: "clock set: 0 s off, zone MSK-3, Manual" in onvif["slow"](), 20) or
              "clock set: -1 s off, zone MSK-3" in onvif["slow"](), "ONVIF: an hour slow, set (%s)" % onvif["slow"]())
        check(wait_for(lambda: "clock set: " in onvif["zone"]() and "zone MSK-3" in onvif["zone"](), 20),
              "ONVIF: another zone, set to the recorder's (%s)" % onvif["zone"]())
        check(wait_for(lambda: all("CAM%d 127.0.0.1: its clock set to the recorder's" % n in said() for n in (1, 2, 3)), 10),
              "said for CAM1, 2 and 3")
        time.sleep(6)
        check("clock set" not in onvif["right"](), "ONVIF: a right clock left alone")
        check("clock set" not in onvif["off"](), "off: a wrong clock left alone")
        check(netip().count("clock set") == 1 and onvif["slow"]().count("clock set") == 1, "each set once")

        st, _, cams = api.json("GET", "/api/v1/config/cameras")
        cams[4]["time_sync"] = "on"
        st, _, err = api.json("PUT", "/api/v1/config/cameras", cams)
        check(st == 200, "CAM5's switched on (%s %s)" % (st, "" if st == 200 else json.dumps(err)))
        check(wait_for(lambda: "clock set: " in onvif["off"](), 20), "ONVIF: switched on, set")
        check(said().count("CAM5 127.0.0.1: online") == 1, "its stream not reconnected")
    finally:
        for p in reversed(procs):
            p.terminate()
        for p in procs:
            try:
                p.wait(15)
            except subprocess.TimeoutExpired:
                p.kill()
                check(False, "%s ends" % p.args[0])
    check(PW not in said(), "no password in the log")
    print("%d failures" % len(failures) if failures else "all passed")
    sys.exit(1 if failures else 0)


if __name__ == "__main__":
    main()
