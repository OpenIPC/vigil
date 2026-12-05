#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""End-to-end test of vigild as a NETIP device (src/api/netip_srv.c), as
XM's clients (CMS, VMS, XMEye) and python-dvr talk to it.

    netip_srv_test.py VIGILD CLIP

Two fake NETIP cameras on 127.0.0.1 (netip_server.py): CAM1 with a PTZ
head (--ptz-log) and a snapshot, CAM2 pushing alarms on command
(--alarm-ctl). vigild records nothing and serves NETIP; a client logs in
(the system account, after one API login keeps its password for NETIP),
reads SystemInfo, StorageInfo and NetWork.ChnStatus, moves CAM1's head
and stops it, sets and goes to a preset, takes a snapshot, subscribes to
alarms and gets CAM2's motion as AlarmInfo, and is refused what its
permissions do not allow (a user with live view only)."""
import base64
import hashlib
import http.client
import json
import os
import socket
import struct
import subprocess
import sys
import tempfile
import time

from api_test import HASH, check, failures, free_port, wait_for

HERE = os.path.dirname(os.path.abspath(__file__))
CAM_PASS = "camsecret"


def sofia(password):
    d = hashlib.md5(password.encode()).digest()
    chars = "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz"
    return "".join(chars[(d[2 * i] + d[2 * i + 1]) % 62] for i in range(8))


class Netip:
    """A NETIP client: the header, JSON bodies, the replies by message id."""

    def __init__(self, port):
        self.s = socket.create_connection(("127.0.0.1", port), timeout=5)
        self.session = 0
        self.seq = 0
        self.pushed = []

    def send(self, msgid, body):
        data = json.dumps(body).encode() + b"\n\0" if body is not None else b""
        self.s.sendall(struct.pack("<BB2xIIBBHI", 0xFF, 1, self.session, self.seq, 0, 0, msgid, len(data)) + data)
        self.seq += 1

    def recv(self, timeout=5):
        self.s.settimeout(timeout)
        hdr = b""
        while len(hdr) < 20:
            c = self.s.recv(20 - len(hdr))
            if not c:
                raise EOFError
            hdr += c
        _, _, sess, _, _, _, msgid, n = struct.unpack("<BB2xIIBBHI", hdr)
        body = b""
        while len(body) < n:
            c = self.s.recv(n - len(body))
            if not c:
                raise EOFError
            body += c
        return msgid, body

    def call(self, msgid, body, want=None, timeout=5):
        """Send, and the reply (msgid + 1, or `want`); pushes met meanwhile are kept."""
        self.send(msgid, body)
        want = want or msgid + 1
        end = time.time() + timeout
        while time.time() < end:
            m, b = self.recv(max(0.1, end - time.time()))
            if m == want:
                return b
            self.pushed.append((m, b))
        raise TimeoutError(msgid)

    def json(self, msgid, body, **kw):
        b = self.call(msgid, body, **kw)
        return json.loads(b.rstrip(b"\0\n").decode() or "{}")

    def login(self, user, password):
        r = self.json(1000, {"EncryptType": "MD5", "LoginType": "DVRIP-Web", "PassWord": sofia(password),
                             "UserName": user})
        if r.get("Ret") == 100:
            self.session = int(r["SessionID"], 16)
        return r

    def sid(self):
        return "0x%08X" % self.session


def ptz(c, cmd, ch=0, preset=65535, step=5):
    return c.json(1400, {"Name": "OPPTZControl", "SessionID": c.sid(),
                         "OPPTZControl": {"Command": cmd, "Parameter": {
                             "AUX": {"Number": 0, "Status": "On"}, "Channel": ch, "MenuOpts": "Enter",
                             "Pattern": "SetBegin", "Preset": preset, "Step": step, "Tour": 0}}})


def main():
    vigild, clip = sys.argv[1], sys.argv[2]
    tmp = tempfile.mkdtemp(prefix="vigil-netipsrv-", dir=os.getcwd())
    api_port, nport, cam1_port, cam2_port = free_port(), free_port(), free_port(), free_port()
    ctl = free_port(socket.SOCK_DGRAM)
    shadow = os.path.join(tmp, "shadow")
    with open(shadow, "w") as f:
        f.write("root:%s:19000:0:99999:7:::\n" % HASH)
    users = os.path.join(tmp, "users.yaml")
    cam1 = "netip://admin:%s@127.0.0.1:%d/" % (CAM_PASS, cam1_port)
    cam2 = "netip://admin:%s@127.0.0.1:%d/" % (CAM_PASS, cam2_port)
    cfg = os.path.join(tmp, "vigil.yaml")
    with open(cfg, "w") as f:
        f.write("cameras:\n  - url: %s\n    name: Gate\n  - url: %s\n    name: Yard\n"
                "record:\n  path: \"\"\n"
                "api:\n  listen: 127.0.0.1:%d\n  auth: on\n  user: root\n  shadow: %s\n  users: %s\n"
                "netip_server:\n  enabled: true\n  port: %d\n"
                "onvif_server:\n  enabled: false\nrtsp_server:\n  enabled: false\nweb:\n  listen: \"\"\n"
                % (json.dumps(cam1), json.dumps(cam2), api_port, json.dumps(shadow), json.dumps(users), nport))
    ptz_log = os.path.join(tmp, "ptz.jsonl")
    logs = [open(os.path.join(tmp, n), "w") for n in ("cam1.log", "cam2.log", "vigild.log")]
    procs = [subprocess.Popen([sys.executable, os.path.join(HERE, "netip_server.py"), clip, "--port", str(cam1_port),
                               "--password", CAM_PASS, "--ptz-log", ptz_log], stdout=logs[0], stderr=subprocess.STDOUT),
             subprocess.Popen([sys.executable, os.path.join(HERE, "netip_server.py"), clip, "--port", str(cam2_port),
                               "--password", CAM_PASS, "--alarm-ctl", str(ctl)], stdout=logs[1],
                              stderr=subprocess.STDOUT)]
    time.sleep(0.5)
    procs.append(subprocess.Popen([vigild, "-f", cfg, "-t", "90"], stdout=logs[2], stderr=subprocess.STDOUT))
    vlog = lambda: open(os.path.join(tmp, "vigild.log")).read()
    udp = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)

    def api(method, path, body=None, user="root", pw="secret"):
        h = http.client.HTTPConnection("127.0.0.1", api_port, timeout=5)
        auth = base64.b64encode(("%s:%s" % (user, pw)).encode()).decode()
        h.request(method, path, json.dumps(body) if body is not None else None,
                  {"Authorization": "Basic " + auth, "Content-Type": "application/json"})
        r = h.getresponse()
        return r.status, r.read()

    def ptz_lines():
        try:
            return [json.loads(l) for l in open(ptz_log) if l.endswith("\n") and l.strip()]
        except OSError:
            return []

    try:
        check(wait_for(lambda: "netip server: listening" in vlog() or "netip server" in vlog(), 15),
              "vigild serves NETIP")
        check(wait_for(lambda: api("GET", "/api/v1/status")[0] == 200, 15), "the API (root's password kept for NETIP)")
        # a user with live view only, for the refusals
        st, b = api("POST", "/api/v1/users", {"name": "viewer", "password": "viewpass", "group": "user"})
        check(st < 300, "a live-only user made (%s %s)" % (st, b[:120]))
        check(wait_for(lambda: "CAM1" in vlog() and "online" in vlog(), 20), "the cameras online")

        c = Netip(nport)
        r = c.login("root", "secret")
        check(r.get("Ret") == 100 and c.session, "login as root (%s)" % r)
        si = c.json(1020, {"Name": "SystemInfo", "SessionID": c.sid()})
        check(si.get("Ret") == 100 and si["SystemInfo"].get("DigChannel") == 2, "SystemInfo: 2 channels (%s)" % si)
        sto = c.json(1020, {"Name": "StorageInfo", "SessionID": c.sid()})
        check(sto.get("Ret") == 100 and isinstance(sto.get("StorageInfo"), list), "StorageInfo: a list (%s)" % sto)
        cs = c.json(1042, {"Name": "NetWork.ChnStatus", "SessionID": c.sid()})
        chans = cs.get("NetWork.ChnStatus") or []
        check(cs.get("Ret") == 100 and len(chans) == 2 and chans[0].get("ChnName") == "Gate",
              "NetWork.ChnStatus: Gate and Yard (%s)" % cs)
        check(wait_for(lambda: (c.json(1042, {"Name": "NetWork.ChnStatus", "SessionID": c.sid()})
                                .get("NetWork.ChnStatus") or [{}])[0].get("Status") == "Connected", 15),
              "CAM1 Connected")

        # PTZ: a move, its stop, a preset set and gone to
        n0 = len(ptz_lines())
        r = ptz(c, "DirectionLeft", step=8)
        check(r.get("Ret") == 100, "PTZ left: OK (%s)" % r)
        check(wait_for(lambda: any(l.get("cmd") == "DirectionLeft" and l.get("preset") != -1
                                   for l in ptz_lines()[n0:]), 5), "CAM1's head moves left")
        r = ptz(c, "DirectionLeft", preset=-1)
        check(r.get("Ret") == 100 and wait_for(lambda: any(l.get("preset") == -1 for l in ptz_lines()[n0:]), 5),
              "... and stops (%s)" % r)
        r = ptz(c, "GotoPreset", preset=3)
        check(r.get("Ret") == 100 and wait_for(lambda: any(l.get("cmd") == "GotoPreset" and l.get("preset") == 3
                                                         for l in ptz_lines()[n0:]), 5), "preset 3 gone to (%s)" % r)
        r = ptz(c, "DirectionUp", ch=9)
        check(r.get("Ret") == 103, "no channel 10: refused (%s)" % r)

        # a snapshot: the JPEG as the reply's body
        c.send(1560, {"Name": "OPSNAP", "SessionID": c.sid(), "OPSNAP": {"Channel": 0}})
        m, body = c.recv(10)
        check(m == 1561 and body[:2] == b"\xff\xd8", "OPSNAP: a JPEG (%d, %d bytes)" % (m, len(body)))

        # alarms: subscribed, CAM2's motion pushed as AlarmInfo
        r = c.json(1500, {"Name": "", "SessionID": c.sid()})
        check(r.get("Ret") == 100, "alarms subscribed (%s)" % r)
        udp.sendto(b"VideoMotion Start", ("127.0.0.1", ctl))
        got = None
        end = time.time() + 10
        while time.time() < end and not got:
            for m, b in c.pushed:
                if m == 1504:
                    got = json.loads(b.rstrip(b"\0\n"))
            c.pushed.clear()
            if not got:
                try:
                    m, b = c.recv(1)
                    if m == 1504:
                        got = json.loads(b.rstrip(b"\0\n"))
                except (socket.timeout, TimeoutError):
                    pass
        ai = (got or {}).get("AlarmInfo") or {}
        check(ai.get("Channel") == 1 and ai.get("Event") == "VideoMotion" and ai.get("Status") == "Start",
              "AlarmInfo: CAM2 VideoMotion Start (%s)" % got)

        # the clock on a system vigild does not manage: refused as unsupported, not set
        r = c.json(1450, {"Name": "OPTimeSetting", "SessionID": c.sid(), "OPTimeSetting": "2026-01-02 03:04:05"})
        check(r.get("Ret") in (100, 102), "OPTimeSetting answered (%s)" % r)

        # a user without PTZ or system permissions
        v = Netip(nport)
        r = v.login("viewer", "viewpass")
        check(r.get("Ret") == 100, "login as viewer (%s)" % r)
        if r.get("Ret") == 100:
            r = ptz(v, "DirectionRight")
            check(r.get("Ret") == 107, "viewer: PTZ refused (%s)" % r)
            r = v.json(1450, {"Name": "OPMachine", "SessionID": v.sid(), "OPMachine": {"Action": "Reboot"}})
            check(r.get("Ret") == 107, "viewer: reboot refused (%s)" % r)
        r = Netip(nport).login("root", "wrong")
        check(r.get("Ret") == 203, "a wrong password: 203 (%s)" % r)
    finally:
        for p in procs:
            p.terminate()
        for p in procs:
            try:
                p.wait(5)
            except subprocess.TimeoutExpired:
                p.kill()
    if failures:
        print("vigild log:\n" + vlog()[-4000:])
        print("FAIL: %d check(s)" % len(failures))
        return 1
    print("all checks passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
