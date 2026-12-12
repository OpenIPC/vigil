#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""End to end: a device with several channels described by hand
(POST /api/v1/channels/N/assign with "manual", docs/api.md) -- a camera on
another subnet, added by address.

    manual_channels_test.py VIGILD

A fake device with three pictures (fake_discovery.py --channels 3: NETIP's
ChannelNum, three ONVIF video sources) is added over NETIP and, at another
address, over ONVIF, each with no channel given: all three channels each,
the first on the channel asked for and the others on the next empty ones.
With a channel given, that one alone. Its own vigild, so these jobs with
credentials do not eat discovery_e2e's rate budget.
"""
import json
import os
import socket
import subprocess
import sys
import tempfile

from discovery_test import Api, PW, check, failures, wait_lines
from test_ports import free_port                  # noqa: E402  one registry for parallel ctest

HERE = os.path.dirname(os.path.abspath(__file__))


def main():
    vigild = sys.argv[1]
    tmp = tempfile.mkdtemp(prefix="vigil-manual-", dir=os.getcwd())
    api_port = free_port()
    tcp = [free_port() for _ in range(3)]
    cfg = os.path.join(tmp, "vigil.yaml")
    with open(cfg, "w") as f:
        f.write("cameras: []\napi:\n  listen: \"127.0.0.1:%d\"\n  auth: false\n"
                "netip_server:\n  enabled: false\n" % api_port)
    fake_log = os.path.join(tmp, "fake.log")
    fake = subprocess.Popen(
        [sys.executable, os.path.join(HERE, "fake_discovery.py"), "--ports",
         ",".join(str(free_port(socket.SOCK_DGRAM)) for _ in range(3)), "--tcp-ports", ",".join(map(str, tcp)),
         "--password", PW, "--channels", "3", "--device", "netip@127.0.0.31/02:00:00:00:00:31",
         "--device", "onvif@127.0.0.32/02:00:00:00:00:32"],
        stdout=open(fake_log, "w"), stderr=subprocess.STDOUT)
    log_path = os.path.join(tmp, "vigild.log")
    vd = subprocess.Popen([vigild, "-f", cfg, "-t", "60"], stdout=open(log_path, "w"), stderr=subprocess.STDOUT)
    api = Api(api_port)
    try:
        check(wait_lines([fake_log], "fake: ready", 15), "the fake device is up")
        for _ in range(50):
            try:
                if api.call("GET", "/api/v1/discovery")[0] == 200:
                    break
            except OSError:
                pass
            __import__("time").sleep(0.2)

        n3 = {"protocol": "netip", "address": "127.0.0.31", "port": tcp[0], "user": "admin", "password": PW}
        st, doc, _ = api.job("POST", "/api/v1/channels/1/assign", {"manual": n3, "name": "Pair"})
        r = doc["results"][0]
        check(r["ok"] and r["channel"] == 1 and r["message"] == "added to channel 1; its other channels to 2, 3",
              "NETIP by hand, no channel: all three: %s" % r)
        o3 = {"protocol": "onvif", "address": "127.0.0.32", "port": tcp[1], "user": "admin", "password": PW}
        st, doc, _ = api.job("POST", "/api/v1/channels/5/assign", {"manual": o3})
        r = doc["results"][0]
        check(r["ok"] and r["channel"] == 5 and r["message"] == "added to channel 5; its other channels to 4, 6",
              "ONVIF by hand, no channel: all three, the first on 5, the others on the first empty: %s" % r)
        st, doc, _ = api.job("POST", "/api/v1/channels/8/assign", {"manual": dict(n3, channel=2)})
        r = doc["results"][0]
        check(r["ok"] and r["message"] == "added to channel 8", "a channel given: that one alone: %s" % r)
        st, doc, _ = api.job("POST", "/api/v1/channels/9/assign",
                             {"manual": {"protocol": "dahua", "address": "10.0.0.7", "password": PW}})
        r = doc["results"][0]
        check(r["ok"] and r["message"] == "added to channel 9" and "channel=1&subtype=0" in r["url"],
              "another protocol with no channel: channel 1 alone: %s" % r)

        st, cams, _ = api.call("GET", "/api/v1/config/cameras")
        got = {i + 1: (c["protocol"], c["host"], c["channel"], c["path"].split("?")[0], c["name"])
               for i, c in enumerate(cams) if c["protocol"]}
        want = {1: ("netip", "127.0.0.31", 0, "", "Pair"), 2: ("netip", "127.0.0.31", 1, ""),
                3: ("netip", "127.0.0.31", 2, ""), 5: ("rtsp", "127.0.0.32", 0, "/main0"),
                4: ("rtsp", "127.0.0.32", 1, "/main1"), 6: ("rtsp", "127.0.0.32", 2, "/main2"),
                8: ("netip", "127.0.0.31", 1, "")}
        check(all(got.get(k, ())[:len(v)] == v for k, v in want.items()) and
              all(cams[k - 1]["onvif_port"] == tcp[1] for k in (4, 5, 6)) and
              [cams[k - 1]["sub_path"].split("?")[0] for k in (5, 4, 6)] == ["/sub0", "/sub1", "/sub2"],
              "the configuration: %s" % json.dumps(got))
    finally:
        vd.terminate()
        try:
            vd.wait(10)
        except subprocess.TimeoutExpired:
            vd.kill()
        fake.terminate()
    log = open(log_path, "rb").read()
    check(PW.encode() not in log, "no password in vigild's log")
    if failures:
        print("vigild log:\n" + log.decode(errors="replace")[-3000:])
        print("%d failed" % len(failures))
        return 1
    print("all passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
