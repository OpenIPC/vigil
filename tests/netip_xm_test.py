#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""End-to-end test of vigild as a NETIP device (src/api/netip_srv.c), as
XM's clients (CMS, VMS, XMEye) and python-dvr talk to it.

    netip_xm_test.py VIGILD CLIP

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
import math
import wave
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
    aictl = free_port(socket.SOCK_DGRAM)
    shadow = os.path.join(tmp, "shadow")
    with open(shadow, "w") as f:
        f.write("root:%s:19000:0:99999:7:::\n" % HASH)
    users = os.path.join(tmp, "users.yaml")
    cam1 = "netip://admin:%s@127.0.0.1:%d/" % (CAM_PASS, cam1_port)
    cam2 = "netip://admin:%s@127.0.0.1:%d/" % (CAM_PASS, cam2_port)
    cfg = os.path.join(tmp, "vigil.yaml")
    with open(cfg, "w") as f:
        f.write("cameras:\n  - url: %s\n    name: Gate\n    ai_push: plates\n  - url: %s\n    name: Yard\n"
                "record:\n  path: %s\n  allow_rootfs: true\n  chunk_mb: 4\n  pool_mb: 16\n"
                "api:\n  listen: 127.0.0.1:%d\n  auth: on\n  user: root\n  shadow: %s\n  users: %s\n"
                "netip_server:\n  enabled: true\n  port: %d\n"
                "onvif_server:\n  enabled: false\nrtsp_server:\n  enabled: false\nweb:\n  listen: \"\"\n"
                % (json.dumps(cam1), json.dumps(cam2), json.dumps(os.path.join(tmp, "rec")), api_port,
                   json.dumps(shadow), json.dumps(users), nport))
    ptz_log = os.path.join(tmp, "ptz.jsonl")
    talk_wav = os.path.join(tmp, "talk.wav")
    cs_log = os.path.join(tmp, "camset.jsonl")
    logs = [open(os.path.join(tmp, n), "w") for n in ("cam1.log", "cam2.log", "vigild.log")]
    procs = [subprocess.Popen([sys.executable, os.path.join(HERE, "netip_server.py"), clip, "--port", str(cam1_port),
                               "--password", CAM_PASS, "--ptz-log", ptz_log, "--talk-wav", talk_wav, "--ai", "CarPlate,HumanDetection,Face", "--ai-ctl", str(aictl),
                               "--clock-skew", "-2700",       # the camera's clock 45 min behind
                               "--detect-log", os.path.join(tmp, "detect.jsonl"),
                               "--camset-log", cs_log], stdout=logs[0],
                              stderr=subprocess.STDOUT),
             subprocess.Popen([sys.executable, os.path.join(HERE, "netip_server.py"), clip, "--port", str(cam2_port),
                               "--password", CAM_PASS, "--alarm-ctl", str(ctl)], stdout=logs[1],
                              stderr=subprocess.STDOUT)]
    time.sleep(0.5)
    venv = dict(os.environ, VIGIL_GENERIC_STILL="1")      # recordings' pictures (2038) decoded on the side
    procs.append(subprocess.Popen([vigild, "-f", cfg, "-t", "90"], stdout=logs[2], stderr=subprocess.STDOUT, env=venv))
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

        # recordings: the files of today, a download as python-dvr does it,
        # a playback as XM's clients do it (the claim on a second connection)
        time.sleep(8)                                   # some recording
        now = time.time()
        fmt = lambda t: time.strftime("%Y-%m-%d %H:%M:%S", time.localtime(t))
        fq = c.json(1440, {"Name": "OPFileQuery", "SessionID": c.sid(), "OPFileQuery": {
            "BeginTime": fmt(now - 3600), "Channel": 0, "DriverTypeMask": "0x0000FFFF", "EndTime": fmt(now + 60),
            "Event": "*", "StreamType": "0x00000000", "Type": "h264"}})
        files = fq.get("OPFileQuery") or []
        check(fq.get("Ret") == 100 and files and files[0]["FileName"].startswith("/idea0/") and
              files[0]["FileName"].endswith("[0].h264"), "OPFileQuery: CAM1's recording (%s)" % fq)
        # a range of more than six hours (the windows the store is read in): the same files
        fq13 = c.json(1440, {"Name": "OPFileQuery", "SessionID": c.sid(), "OPFileQuery": {
            "BeginTime": fmt(now - 13 * 3600), "Channel": 0, "DriverTypeMask": "0x0000FFFF", "EndTime": fmt(now + 60),
            "Event": "*", "StreamType": "0x00000000", "Type": "h264"}})
        names = lambda q: [f["FileName"] for f in q.get("OPFileQuery") or []]
        check(fq13.get("Ret") == 100 and names(fq13) and names(fq13)[:len(names(fq))] == names(fq),
              "OPFileQuery over 13 hours (windows, nothing recorded in most): the same files (%d, %d)"
              % (len(names(fq13)), len(names(fq))))
        if files:
            f0 = files[0]
            par = {"PlayMode": "ByName", "FileName": f0["FileName"], "StreamType": 0, "Value": 0, "TransMode": "TCP"}
            claim = {"Name": "OPPlayBack", "SessionID": c.sid(), "OPPlayBack": {
                "Action": "Claim", "Parameter": par, "StartTime": f0["BeginTime"], "EndTime": fmt(now)}}
            # python-dvr's style: a Stop before any Start ends the claim, and a new one is taken
            r = c.json(1424, claim)
            r2 = c.json(1420, {"Name": "OPPlayBack", "SessionID": c.sid(), "OPPlayBack": {
                "Action": "Stop", "Parameter": par, "StartTime": f0["BeginTime"], "EndTime": fmt(now)}})
            check(r.get("Ret") == 100 and r2.get("Ret") == 100, "a claim stopped before its start (%s %s)" % (r, r2))
            r = c.json(1424, claim)
            check(r.get("Ret") == 100, "playback claimed again after it (%s)" % r)
            c.send(1420, {"Name": "OPPlayBack", "SessionID": c.sid(), "OPPlayBack": {
                "Action": "DownloadStart", "Parameter": par, "StartTime": f0["BeginTime"], "EndTime": fmt(now)}})
            data, ids, end = bytearray(), set(), False
            t_end = time.time() + 20
            while time.time() < t_end and not end:
                m, b = c.recv(5)
                if m in (1426, 1423):
                    ids.add(m)
                    if not b:
                        end = True
                    data += b
            check(end and 1426 in ids and len(data) > 10000 and data[:4] == b"\0\0\x01\xfc",
                  "the download: XM frames from a keyframe, then the empty end (%d bytes, %s, %s)"
                  % (len(data), sorted(ids), bytes(data[:4]).hex()))
            # every frame whole: its XM header's length up to the next one, H.264 inside
            off, frames, keys, bad = 0, 0, 0, ""
            while off + 8 <= len(data) and not bad:
                kind = struct.unpack(">I", data[off:off + 4])[0]
                if kind == 0x1FC:
                    n, hl = struct.unpack("<I", data[off + 12:off + 16])[0], 16
                    keys += 1
                elif kind == 0x1FD:
                    n, hl = struct.unpack("<I", data[off + 4:off + 8])[0], 8
                elif kind == 0x1FA:
                    n, hl = struct.unpack("<H", data[off + 6:off + 8])[0], 8
                else:
                    bad = "unknown frame %#x at %d" % (kind, off)
                    break
                if kind != 0x1FA and data[off + hl:off + hl + 4] not in (b"\0\0\0\x01", b"\0\0\x01\x09"[:4]) \
                        and data[off + hl:off + hl + 3] != b"\0\0\x01":
                    bad = "no start code in the frame at %d" % off
                off += hl + n
                frames += 1
            check(not bad and off == len(data) and keys >= 1 and frames > 50,
                  "the download parses: %d frames, %d keyframes, %s" % (frames, keys, bad or "whole"))
            r = c.json(1420, {"Name": "OPPlayBack", "SessionID": c.sid(), "OPPlayBack": {
                "Action": "DownloadStop", "Parameter": par, "StartTime": f0["BeginTime"], "EndTime": fmt(now)}})
            check(r.get("Ret") == 100, "DownloadStop answered (%s)" % r)

            # XM's clients: claim on a new connection with the session id, start on the logged-in one
            m2 = Netip(nport)
            m2.session = c.session
            r = m2.json(1424, claim)
            check(r.get("Ret") == 100, "a second connection claims the playback (%s)" % r)
            r = c.json(1420, {"Name": "OPPlayBack", "SessionID": c.sid(), "OPPlayBack": {
                "Action": "Start", "Parameter": par, "StartTime": f0["BeginTime"], "EndTime": fmt(now)}})
            check(r.get("Ret") == 100, "Start answered on the logged-in connection (%s)" % r)
            got, t_end = 0, time.time() + 10
            while time.time() < t_end and got < 20000:
                m, b = m2.recv(5)
                if m == 1422:
                    got += len(b)
            check(got >= 20000, "playback: 1422 data on the claiming connection (%d bytes)" % got)
            # smart playback (XM's "intelligent"): the events asked for at the speed set, the rest fast
            r = c.json(1420, {"Name": "OPPlayBack", "SessionID": c.sid(), "OPPlayBack": {
                "Action": "SetIntelligentType", "Parameter": dict(par, IntelligentPlayBackEvent="MOTION|TRIPWIRE",
                                                                 IntelligentPlayBackSpeed=4),
                "StartTime": f0["BeginTime"], "EndTime": fmt(now)}})
            ok_smart = r.get("Ret") == 100 and wait_for(lambda: "smart playback of CAM1" in vlog(), 5)
            check(ok_smart, "smart playback: SetIntelligentType taken (%s)" % r)
            r = c.json(1420, {"Name": "OPPlayBack", "SessionID": c.sid(), "OPPlayBack": {
                "Action": "Stop", "Parameter": par, "StartTime": f0["BeginTime"], "EndTime": fmt(now)}})
            check(r.get("Ret") == 100, "Stop answered (%s)" % r)

            # XM's SDK (fcloudsdk): the claim carries its template's dates, the
            # real range only the Start: played from the Start's
            m3 = Netip(nport)
            m3.session = c.session
            tpar = {"Channel": 0, "FileName": "", "PlayMode": "ByTime", "StreamType": 0, "TransMode": "TCP"}
            r = m3.json(1424, {"Name": "OPPlayBack", "SessionID": c.sid(), "OPPlayBack": {
                "Action": "Claim", "Parameter": tpar,
                "StartTime": "2018-09-12 00:00:00", "EndTime": "2018-09-12 23:59:59"}})
            check(r.get("Ret") == 100, "the SDK's claim with its template's dates taken (%s)" % r)
            r = c.json(1420, {"Name": "OPPlayBack", "SessionID": c.sid(), "OPPlayBack": {
                "Action": "Start", "Parameter": dict(tpar, FileName="01_" + f0["BeginTime"]),
                "StartTime": f0["BeginTime"], "EndTime": fmt(now + 60)}})
            check(r.get("Ret") == 100, "the SDK's Start answered (%s)" % r)
            got, t_end = 0, time.time() + 10
            while time.time() < t_end and got < 20000:
                m, b = m3.recv(5)
                if m == 1422:
                    got += len(b)
                elif m == 1423 and not b:
                    break
            check(got >= 20000, "the SDK's playback: the Start's range played (%d bytes)" % got)
            # its seek: Stop, Stop, Start with the new range on the logged-in
            # connection, no new claim: played again on the same media connection
            stopm = {"Name": "OPPlayBack", "SessionID": c.sid(), "OPPlayBack": {
                "Action": "Stop", "Parameter": tpar, "StartTime": f0["BeginTime"], "EndTime": fmt(now + 60)}}
            r, r2 = c.json(1420, stopm), c.json(1420, stopm)
            t_end = time.time() + 3
            while time.time() < t_end:                      # what was on its way before the Stop
                try:
                    m3.recv(0.5)
                except socket.timeout:
                    break
            c.send(1420, {"Name": "OPPlayBack", "SessionID": c.sid(), "OPPlayBack": {
                "Action": "Start", "Parameter": dict(tpar, FileName="01_" + f0["BeginTime"]),
                "StartTime": fmt(time.mktime(time.strptime(f0["BeginTime"], "%Y-%m-%d %H:%M:%S")) + 2),
                "EndTime": fmt(now + 60)}})
            got, t_end = 0, time.time() + 10
            while time.time() < t_end and got < 20000:
                try:
                    m, b = m3.recv(5)
                except socket.timeout:
                    break
                if m == 1422:
                    got += len(b)
            check(r.get("Ret") == 100 and r2.get("Ret") == 100 and got >= 20000,
                  "the SDK's seek: Stop, Stop, Start, played again on its claim's connection (%d bytes)" % got)
            c.json(1420, stopm)
            # XMEye: by time, the camera in Channel and always the same made-up
            # FileName, of another camera: Channel's is played
            m4 = Netip(nport)
            m4.session = c.session
            xpar = dict(tpar, FileName="/idea0/2015-10-20/002/00.00.00-00.00.09[H][@bff][0].h264")
            xreq = lambda act: {"Name": "OPPlayBack", "SessionID": c.sid(), "OPPlayBack": {
                "Action": act, "Parameter": xpar, "StartTime": f0["BeginTime"], "EndTime": fmt(now + 60)}}
            r, r2 = m4.json(1424, xreq("Claim")), c.json(1420, xreq("Start"))
            got, t_end = 0, time.time() + 10
            while time.time() < t_end and got < 20000:
                try:
                    m, b = m4.recv(5)
                except (socket.timeout, EOFError):
                    break
                if m == 1422:
                    got += len(b)
            # both cameras play the same clip: the log says which was opened
            played = [l for l in vlog().splitlines() if ": playback of CAM" in l][-1]
            check(r.get("Ret") == 100 and r2.get("Ret") == 100 and got >= 20000 and "playback of CAM1 main" in played,
                  "XMEye's playback: Channel's camera, not its made-up FileName's (%d bytes, %s)" % (got, played))
            c.json(1420, xreq("Stop"))
            m4.s.close()
            # its playback strip (DownloadRecordThumbnail): Type *, the clip's
            # range, no event pictures: the recording's own picture
            c.send(2038, {"Name": "OPBreviaryPic", "SessionID": c.sid(), "OPBreviaryPic": {
                "Channel": 0, "NumJpg": 1, "Type": "*", "StartTime": f0["BeginTime"], "EndTime": fmt(now)}})
            first, frames, t_end = None, [], time.time() + 15
            while time.time() < t_end:
                try:
                    m, b = c.recv(10)
                except socket.timeout:
                    break
                if m != 2039:
                    c.pushed.append((m, b))
                    continue
                if first is None:
                    first = json.loads(b.rstrip(b"\0\n").decode())
                    if not first.get("JpgNum"):
                        break
                else:
                    frames.append(b)
                    if len(frames) >= first["JpgNum"]:
                        break
            fr = frames[0] if frames else b""
            check(first and first.get("JpgNum") == 1 and len(frames) == 1 and fr[:4] == b"\x00\x00\x01\xfe" and
                  fr[16:18] == b"\xff\xd8" and struct.unpack("<I", fr[12:16])[0] == len(fr) - 16,
                  "2038 for a recording's range: its own picture in a 0x1FE frame (%s, %d bytes)" % (first, len(fr)))
            # neither the claim nor the Start names a range: refused, not an empty playback
            m4 = Netip(nport)
            m4.session = c.session
            r = m4.json(1424, {"Name": "OPPlayBack", "SessionID": c.sid(), "OPPlayBack": {
                "Action": "Claim", "Parameter": tpar}})
            check(r.get("Ret") == 100, "a claim with no range taken (%s)" % r)
            r = c.json(1420, {"Name": "OPPlayBack", "SessionID": c.sid(), "OPPlayBack": {
                "Action": "Start", "Parameter": tpar}})
            check(r.get("Ret") == 103, "... and a Start with none refused (%s)" % r)
            c.json(1420, {"Name": "OPPlayBack", "SessionID": c.sid(), "OPPlayBack": {
                "Action": "Stop", "Parameter": tpar}})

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

        # a camera's detection through vigil, as an XM NVR passes it through: read, and set
        md = c.json(1042, {"Name": "Detect.MotionDetect.[0]", "SessionID": c.sid()})
        mo = md.get("Detect.MotionDetect.[0]") or {}
        check(md.get("Ret") == 100 and len(mo.get("Region") or []) == 18 and "Enable" in mo and "Level" in mo,
              "Detect.MotionDetect.[0]: CAM1's motion detection, its 18-row grid (%s)" % str(md)[:200])
        hd = c.json(1042, {"Name": "Detect.HumanDetection.[0]", "SessionID": c.sid()})
        hu = hd.get("Detect.HumanDetection.[0]") or {}
        check(hd.get("Ret") == 100 and hu.get("Enable") is True and isinstance(hu.get("PedRule"), list),
              "Detect.HumanDetection.[0]: on, with its rules (%s)" % str(hd)[:200])
        hu["Enable"] = False
        hs = c.json(1040, {"Name": "Detect.HumanDetection.[0]", "SessionID": c.sid(), "Detect.HumanDetection.[0]": hu})
        dl = [json.loads(x) for x in open(os.path.join(tmp, "detect.jsonl"))] if os.path.exists(os.path.join(tmp, "detect.jsonl")) else []
        wrote = [x for x in dl if x.get("name") == "Detect.HumanDetection"]
        check(hs.get("Ret") == 100 and wrote, "Detect.HumanDetection.[0] set: written to CAM1 (%s, %d writes)" % (hs, len(wrote)))
        hd2 = c.json(1042, {"Name": "Detect.HumanDetection.[0]", "SessionID": c.sid()})
        check((hd2.get("Detect.HumanDetection.[0]") or {}).get("Enable") is False, "... and reads back off (%s)" % str(hd2)[:160])
        # only what a set holds changes: a sensitivity alone leaves the switch as it is (off here)
        ss = c.json(1040, {"Name": "Detect.HumanDetection.[0]", "SessionID": c.sid(), "Detect.HumanDetection.[0]": {"Sensitivity": 3}})
        hd3 = c.json(1042, {"Name": "Detect.HumanDetection.[0]", "SessionID": c.sid()}).get("Detect.HumanDetection.[0]") or {}
        check(ss.get("Ret") == 100 and hd3.get("Enable") is False and hd3.get("Sensitivity") == 3,
              "a set of the sensitivity alone: the switch kept (%s, %s)" % (ss, str(hd3)[:120]))
        # rules vigil cannot write as sent (a field before a line): refused, not rewritten
        bad = dict(hu)
        bad["PedRule"] = [{"Enable": True, "RuleType": 1, "RuleRegion": {"PtsNum": 3, "Pts": [{"X": 100, "Y": 100}, {"X": 900, "Y": 100}, {"X": 500, "Y": 900}]}},
                          {"Enable": True, "RuleType": 0, "RuleLine": {"AlarmDirect": 0, "Pts": {"StartX": 100, "StartY": 500, "StopX": 900, "StopY": 500}}}]
        br = c.json(1040, {"Name": "Detect.HumanDetection.[0]", "SessionID": c.sid(), "Detect.HumanDetection.[0]": bad})
        check(br.get("Ret") == 103, "rules in an order vigil cannot write: refused (%s)" % br)
        nd = c.json(1042, {"Name": "Detect.HumanDetection.[9]", "SessionID": c.sid()})
        check(nd.get("Ret") == 607, "a channel there is not: 607 (%s)" % nd)

        # each channel's camera's abilities, as VMS asks an NVR (1362)
        cs = lambda n: c.json(1362, {"Name": n, "SessionID": c.sid()})
        pea = {}
        end = time.time() + 15
        while time.time() < end:
            pea = cs("ChannelSystemFunction@SupportPeaInHumanPed")
            if pea.get("ChannelSystemFunction@SupportPeaInHumanPed") == [1, 1]:
                break
            time.sleep(0.5)
        check(pea.get("Ret") == 100 and pea.get("ChannelSystemFunction@SupportPeaInHumanPed") == [1, 1],
              "1362 ChannelSystemFunction@SupportPeaInHumanPed: both cameras' rules (%s)" % pea)
        wl = cs("ChannelSystemFunction@SupportCameraWhiteLight.[0]")
        check(wl.get("ChannelSystemFunction@SupportCameraWhiteLight.[0]") == [0, 0], "... a white light vigil knows of on none (%s)" % wl)
        by = cs("bypass@SystemFunction")
        bl = by.get("bypass@SystemFunction") or []
        check(len(bl) == 2 and all((x.get("AlarmFunction") or {}).get("HumanDection") is True for x in bl),
              "1362 bypass@SystemFunction: each camera's SystemFunction (%s)" % str(by)[:200])
        check(cs("ChannelCameraAbility").get("Ret") == 607, "an ability vigil has not: 607")

        # by-time search (1444): today's recordings minute by minute, the raw SDK_SearchByTimeResult
        lt0 = time.localtime()
        day0 = time.strftime("%Y-%m-%d 00:00:00", lt0)
        bt = c.call(1444, {"Name": "OPFileQuery", "SessionID": c.sid(), "OPFileQuery": {
            "BeginTime": day0, "EndTime": time.strftime("%Y-%m-%d 23:59:59", lt0), "LowChannel": 1, "HighChannel": 0,
            "Type": "h264", "Event": "*", "Sync": 0, "LowStreamType": "0x00000000", "HighStreamType": "0x00000000"}})
        cnt = struct.unpack("<I", bt[:4])[0] if len(bt) >= 4 else -1
        chn = struct.unpack("<I", bt[4:8])[0] if len(bt) >= 8 else -1
        mins = lt0.tm_hour * 60 + lt0.tm_min
        bmap = bt[8:8 + 720]
        nib = lambda m: (bmap[m // 2] >> ((m & 1) * 4)) & 15 if len(bmap) == 720 else 0
        check(len(bt) == 4 + 724 and cnt == 1 and chn == 0 and (nib(mins) or nib(max(0, mins - 1))) in (1, 2, 3),
              "1444: CAM1's day, a bitmap of 1440 minutes, this minute recorded (%d bytes, %d, %d, %d)" % (len(bt), cnt, chn, nib(mins)))

        # AI pushes, server side: CarPlate subscribed, the records on a second connection that claimed them
        r = c.json(2060, {"Name": "OPIntelAnalysePushImg", "SessionID": c.sid(), "OPIntelAnalysePushImg": {
            "Channel": 0, "IntelType": "CarPlate", "Opr": "Start", "ImgTypeMsk": 3}})
        check(r.get("Ret") == 100, "2060 CarPlate subscribed (%s)" % r)
        p3 = Netip(nport)
        p3.session = c.session
        r = p3.json(2062, {"Name": "OPIntelAnalysePushImg", "SessionID": c.sid(), "OPIntelAnalysePushImg": {
            "Channel": 0, "IntelType": "CarPlate", "Opr": "Claim"}})
        check(r.get("Ret") == 100 and r.get("Name") == "", "2062 claim on a second connection: 2063 Ret 100 (%s)" % r)

        def pushed(msgid, want=2, secs=15):
            """`want` records that came as `msgid`: (JPEG, JSON)."""
            buf, recs, t_end = b"", [], time.time() + secs
            while time.time() < t_end and len(recs) < want:
                try:
                    m, b = p3.recv(2)
                except (socket.timeout, TimeoutError):
                    continue
                if m != msgid:
                    continue
                buf += b
                while len(buf) >= 32:
                    il, _, jl, _ = struct.unpack("<IIII", buf[:16])
                    if len(buf) < 32 + il + jl:
                        break
                    recs.append((buf[32:32 + il], json.loads(buf[32 + il:32 + il + jl].rstrip(b"\0").decode())))
                    buf = buf[32 + il + jl:]
            return recs

        udp.sendto(b"plate text=XY777Z order=full,target,plate said=1", ("127.0.0.1", aictl))
        recs = pushed(2064)
        js = [r[1].get("OPIntelAnalysePushImg") or {} for r in recs]
        check(len(recs) == 2 and all(r[0][:2] == b"\xff\xd8" for r in recs) and all(j.get("CarPlate") == "XY777Z" and
              j.get("PlateCode") == "XY777Z" for j in js) and sorted(j.get("ImgType") for j in js) == [1, 2],
              "2064: the plate's two pictures, whole and target, with its text (%s)" % js)
        pt = [time.mktime(time.strptime(j.get("Time", "1970-01-02 00:00:00"), "%Y-%m-%d %H:%M:%S")) for j in js]
        check(js and all(abs(t - time.time()) < 120 for t in pt) and all(j.get("CameraTime") for j in js),
              "2064: Time the recorder's clock, as its recordings, the camera's 45 min off in CameraTime (%s)"
              % [(j.get("Time"), j.get("CameraTime")) for j in js])
        # its own picture (ImgTypeMsk 4) to who asks; a record of the first plate's here would be one not asked for
        r = c.json(2060, {"Name": "OPIntelAnalysePushImg", "SessionID": c.sid(), "OPIntelAnalysePushImg": {
            "Channel": 0, "IntelType": "CarPlate", "Opr": "Start", "ImgTypeMsk": 7}})
        udp.sendto(b"plate text=XY888Z order=full,target,plate said=1", ("127.0.0.1", aictl))
        recs = pushed(2064, 3)
        js = [x[1].get("OPIntelAnalysePushImg") or {} for x in recs]
        check(r.get("Ret") == 100 and [j.get("ImgType") for j in js] == [1, 2, 3] and
              all(j.get("CarPlate") == "XY888Z" for j in js) and len({x[0] for x in recs}) == 3,
              "2064, asked with 7: the plate's own picture third (%s)" % js)

        # the cameras' event pictures in the archive: listed (Type jpg), downloaded, as thumbnails (2038)
        nowp = time.time()
        pics = []
        end = time.time() + 15
        while time.time() < end and not pics:
            pq = c.json(1440, {"Name": "OPFileQuery", "SessionID": c.sid(), "OPFileQuery": {
                "BeginTime": fmt(nowp - 600), "Channel": 0, "DriverTypeMask": "0x0000FFFF", "EndTime": fmt(nowp + 60),
                "Event": "N", "StreamType": "0x00000000", "Type": "jpg"}})
            pics = [f for f in pq.get("OPFileQuery") or [] if f.get("CarPlate") == "XY777Z"]
            if not pics:
                time.sleep(0.5)
        check(pics and pics[0]["FileName"].endswith("[1].jpg") and "[N]" in pics[0]["FileName"],
              "OPFileQuery Type jpg: the plate's picture as a file, with its text (%s)" % pics[:1])
        # by the plate's text: a part of it, ? and * (the whole plate's pattern), pictures and recordings alike
        for typ in ("jpg", "h264"):
            def by_plate(text):
                q = c.json(1440, {"Name": "OPFileQuery", "SessionID": c.sid(), "OPFileQuery": {
                    "BeginTime": fmt(nowp - 600), "Channel": 0, "DriverTypeMask": "0x0000FFFF", "EndTime": fmt(nowp + 60),
                    "Event": "*", "StreamType": "0x00000000", "Type": typ, "Plate": text}})
                return {f.get("CarPlate") for f in q.get("OPFileQuery") or []}
            # a recording is listed with the plate once the fragment it was read in is written
            t0 = time.time()
            while time.time() < t0 + 20 and not by_plate("y777"):
                time.sleep(0.3)
            waited = time.time() - t0
            got = {p: by_plate(p) for p in ("y777", "xy7?7z", "XY7*", "*77z", "x*7*z", "777*", "*XY", "x?z")}
            check(all(got[p] == {"XY777Z"} for p in ("y777", "xy7?7z", "XY7*", "*77z", "x*7*z")) and
                  not (got["777*"] or got["*XY"] or got["x?z"]), "OPFileQuery %s by Plate, with ? and * (%.1f s): %s" % (typ, waited, got))
        if pics:
            pf = pics[0]
            ppar = {"PlayMode": "ByName", "FileName": pf["FileName"], "StreamType": 0, "Value": 0, "TransMode": "TCP"}
            pclaim = {"Name": "OPPlayBack", "SessionID": c.sid(), "OPPlayBack": {
                "Action": "Claim", "Parameter": ppar, "StartTime": pf["BeginTime"], "EndTime": pf["EndTime"]}}
            d4 = Netip(nport)
            d4.session = c.session
            r = d4.json(1424, pclaim)
            r2 = c.json(1420, {"Name": "OPPlayBack", "SessionID": c.sid(), "OPPlayBack": {
                "Action": "DownloadStart", "Parameter": ppar, "StartTime": pf["BeginTime"], "EndTime": pf["EndTime"]}})
            data, t_end = b"", time.time() + 10
            while time.time() < t_end:
                m, b = d4.recv(5)
                if m == 1426:
                    data += b
                elif m == 1423:
                    break
            check(r.get("Ret") == 100 and r2.get("Ret") == 100 and data[:2] == b"\xff\xd8" and data[-2:] == b"\xff\xd9",
                  "a picture file downloaded as a recording is: its JPEG (%d bytes)" % len(data))
        c.send(2038, {"Name": "OPBreviaryPic", "SessionID": c.sid(), "OPBreviaryPic": {
            "Channel": 0, "NumJpg": 4, "Type": "N", "StartTime": fmt(nowp - 600), "EndTime": fmt(nowp + 60)}})
        first, frames, t_end = None, [], time.time() + 10
        while time.time() < t_end:
            m, b = c.recv(5)
            if m != 2039:
                c.pushed.append((m, b))
                continue
            if first is None:
                first = json.loads(b.rstrip(b"\0\n").decode())
                if not first.get("JpgNum"):
                    break
            else:
                frames.append(b)
                if len(frames) >= first["JpgNum"]:
                    break
        fr = frames[0] if frames else b""
        check(first and first.get("Ret") == 100 and first.get("JpgNum", 0) >= 1 and len(frames) == first["JpgNum"] and
              fr[:4] == b"\x00\x00\x01\xfe" and struct.unpack("<I", fr[12:16])[0] == len(fr) - 16 and fr[16:18] == b"\xff\xd8",
              "2038 OPBreviaryPic: JpgNum, then each picture in a 0x1FE frame (%s, %d)" % (first, len(frames)))

        # issue #60: what the cameras send in SystemFunction (CAM1 ai_push: plates)
        # (CAM1 accepts plate pushes, CAM2 refuses them: the keys are what a camera accepted)
        sfn = lambda: c.json(1360, {"Name": "SystemFunction", "SessionID": c.sid()}).get("SystemFunction") or {}
        sf = {}
        end = time.time() + 30                          # the camera's subscription: after it connects
        while time.time() < end:
            sf = sfn()
            if (sf.get("OtherFunction") or {}).get("SupportPlateDetect"):
                break
            time.sleep(0.5)
        oth, alf = sf.get("OtherFunction") or {}, sf.get("AlarmFunction") or {}
        check(oth.get("SupportPlateDetect") is True and alf.get("CarShapeDetection") is True and "SupportFaceDetect" not in oth
              and "HumanDection" not in alf,
              "SystemFunction: plates from the camera that accepted them, no people or faces (refused, not asked) (%s, %s)" % (oth, alf))
        # a plate read: PlateDetect (its own event, not CarShapeDetect), Start then Stop, its text
        plate_t0 = time.time()
        st, _ = api("POST", "/api/v1/channels/1/plates", {"plate": "AB123C", "confidence": 93})
        pd = []
        end = time.time() + 10
        while time.time() < end and len(pd) < 2:
            for m, b in c.pushed:
                if m == 1504:
                    x = (json.loads(b.rstrip(b"\0\n")).get("AlarmInfo") or {})
                    if x.get("Event") == "PlateDetect" and x.get("CarPlate") == "AB123C":
                        pd.append(x)
            c.pushed.clear()
            try:
                m, b = c.recv(1)
                if m == 1504:
                    x = (json.loads(b.rstrip(b"\0\n")).get("AlarmInfo") or {})
                    if x.get("Event") == "PlateDetect" and x.get("CarPlate") == "AB123C":
                        pd.append(x)
            except (socket.timeout, TimeoutError):
                pass
        check(st == 200 and [x.get("Status") for x in pd] == ["Start", "Stop"] and all(x.get("Channel") == 0 and x.get("CarPlate") == "AB123C" for x in pd),
              "AlarmInfo: a plate read is PlateDetect, Start then Stop, with its text (%s)" % pd)
        # the archive's filters: N the recordings with a plate (its text), U none (no people), a Plate asked for
        time.sleep(2)
        now = time.time()
        q = lambda ev, **kw: c.json(1440, {"Name": "OPFileQuery", "SessionID": c.sid(), "OPFileQuery": dict({
            "BeginTime": fmt(now - 3600), "Channel": 0, "DriverTypeMask": "0x0000FFFF", "EndTime": fmt(now + 60),
            "Event": ev, "StreamType": "0x00000000", "Type": "h264"}, **kw)})
        fn, fu, ft = q("N"), q("U"), q("T")
        fx2 = q("X")
        check(ft.get("Ret") == 100 and not ft.get("OPFileQuery") and fx2.get("Ret") == 119,
              "OPFileQuery T (car shape, XMApp's): taken, none with no vehicle recorded; X: 119 as a stock XVR (%s, %s)" % (ft, fx2))
        nf = fn.get("OPFileQuery") or []
        check(fn.get("Ret") == 100 and nf and all(f.get("CarPlate") in ("AB123C", "XY777Z") and f.get("PlateCode") == f.get("CarPlate") and "[N]" in f["FileName"] for f in nf),
              "OPFileQuery N: the recordings with a plate, its text, named [N] (%s)" % nf)
        check(fu.get("Ret") == 100 and not fu.get("OPFileQuery"), "OPFileQuery U: none, no people recorded (%s)" % fu)
        fp, fx = q("*", Plate="ab 123c"), q("*", Plate="ZZ999")
        fpl = fp.get("OPFileQuery") or []
        check(fpl and all(f.get("CarPlate") == "AB123C" for f in fpl) and not fx.get("OPFileQuery"),
              "OPFileQuery with a Plate: the recordings with it (look-alikes, case, spaces), none for another (%s, %s)"
              % ([f.get("CarPlate") for f in fpl], fx))
        # OPSCalendar: today's bit (bit 0 day 1), for * and N, not for U
        lt = time.localtime(plate_t0)
        cal = lambda ev: c.json(1446, {"Name": "OPSCalendar", "SessionID": c.sid(), "OPSCalendar": {
            "Event": ev, "FileType": "h264", "Month": lt.tm_mon, "Rev": "", "Year": lt.tm_year}})
        ca, cn, cu = cal("*"), cal("N"), cal("U")
        bit = 1 << (lt.tm_mday - 1)
        mask = lambda r: (r.get("OPSCalendar") or {}).get("Mask")
        check(ca.get("Ret") == 100 and mask(ca) is not None and mask(ca) & bit and mask(cn) & bit and mask(cu) == 0,
              "OPSCalendar: today in the Mask for * and N, not for U (%s, %s, %s)" % (mask(ca), mask(cn), mask(cu)))

        # talk: the voice as A-law, into CAM1's speaker (the fake camera's WAV)
        ta = c.json(1360, {"Name": "TalkAudioFormat", "SessionID": c.sid()})
        check(ta.get("Ret") == 100 and any(f.get("EncodeType") == "G711_ALAW" for f in ta.get("TalkAudioFormat") or []),
              "TalkAudioFormat: G.711 A-law (%s)" % ta)
        talk = {"Name": "OPTalk", "SessionID": c.sid(), "OPTalk": {"Action": "Claim", "AudioFormat": {
            "BitRate": 0, "EncodeType": "G711_ALAW", "SampleBit": 8, "SampleRate": 8}, "Channel": 0}}
        r = c.json(1434, talk)
        check(r.get("Ret") == 100, "talk claimed (%s)" % r)
        talk["OPTalk"]["Action"] = "Start"
        r = c.json(1430, talk)
        check(r.get("Ret") == 100, "talk started (%s)" % r)

        def alaw(x):
            """G.711 A-law of a 16-bit sample (ITU-T G.711)."""
            sign = 0x80 if x >= 0 else 0
            x = min(abs(x) >> 3, 0xFFF)
            if x < 32:
                code = x >> 1
            else:
                e = x.bit_length() - 5
                code = (e << 4) | ((x >> e) & 0x0F)
            return (sign | code) ^ 0x55

        tone = bytes(alaw(int(8000 * math.sin(2 * math.pi * 1000 * i / 8000))) for i in range(320))
        frame = b"\0\0\x01\xfa" + bytes([14, 2]) + struct.pack("<H", 320) + tone
        for _ in range(50):                                 # 2 s, a frame every 40 ms
            c.s.sendall(struct.pack("<BB2xIIBBHI", 0xFF, 1, c.session, 0, 0, 0, 1432, len(frame)) + frame)
            time.sleep(0.04)
        talk["OPTalk"]["Action"] = "Stop"
        r = c.json(1430, talk)
        check(r.get("Ret") == 100, "talk stopped (%s)" % r)

        def heard():
            try:
                w = wave.open(talk_wav)
                n = w.getnframes()
                w.close()
                return n
            except Exception:
                return 0
        check(wait_for(lambda: heard() >= 8000, 10), "CAM1's speaker got the voice (%d samples)" % heard())

        def loud():
            w = wave.open(talk_wav)
            pcm = w.readframes(w.getnframes())
            w.close()
            v = struct.unpack("<%dh" % (len(pcm) // 2), pcm)
            return max(abs(x) for x in v) if v else 0
        check(heard() and loud() > 2000, "... the tone, not silence (peak %d)" % (loud() if heard() else 0))

        # the channels' cameras: read, no password in it; written back swapped,
        # Yard off; renamed through ChannelTitle
        # the camera's own settings, as an XM NVR passes them through
        def cs_sets(name):
            try:
                return [json.loads(l)["value"] for l in open(cs_log) if json.loads(l)["name"] == name]
            except OSError:
                return []
        de = c.json(1042, {"Name": "NetUse.DigitalEncode.[0]", "SessionID": c.sid()})
        mv = ((de.get("NetUse.DigitalEncode.[0]") or {}).get("MainFormat") or {}).get("Video") or {}
        check(de.get("Ret") == 100 and mv.get("Resolution") == "1080P" and mv.get("Compression") == "H.264" and
              mv.get("BitRate") == 4096, "DigitalEncode.[0]: CAM1's main stream (%s)" % de)
        mv.update({"BitRate": 2048, "BitRateControl": "CBR"})      # in VBR the quality sets it
        r = c.json(1040, {"Name": "NetUse.DigitalEncode.[0]", "SessionID": c.sid(),
                          "NetUse.DigitalEncode.[0]": de.get("NetUse.DigitalEncode.[0]")})
        enc = cs_sets("Simplify.Encode")
        check(r.get("Ret") == 100 and enc and enc[-1][0]["MainFormat"]["Video"]["BitRate"] == 2048,
              "DigitalEncode.[0] written: the camera's bitrate 2048 (%s, %s)" % (r, enc[-1:]))
        mv["Resolution"] = "4K"
        r = c.json(1040, {"Name": "NetUse.DigitalEncode.[0]", "SessionID": c.sid(),
                          "NetUse.DigitalEncode.[0]": de.get("NetUse.DigitalEncode.[0]")})
        check(r.get("Ret") == 103 and len(cs_sets("Simplify.Encode")) == len(enc),
              "a resolution the camera lacks: refused, nothing written (%s)" % r)
        cp = c.json(1042, {"Name": "Camera.Param.[0]", "SessionID": c.sid()})
        pv = cp.get("Camera.Param.[0]") or {}
        check(cp.get("Ret") == 100 and pv.get("PictureMirror") == "0x00000000" and "DayNightColor" in pv,
              "Camera.Param.[0] (%s)" % cp)
        pv["PictureMirror"] = "0x00000001"
        pv["DayNightColor"] = "0x00000002"
        r = c.json(1040, {"Name": "Camera.Param.[0]", "SessionID": c.sid(), "Camera.Param.[0]": pv})
        prm = cs_sets("Camera.Param")
        check(r.get("Ret") == 100 and prm and prm[-1][0]["PictureMirror"] == "0x00000001" and
              int(prm[-1][0]["DayNightColor"], 16) == 2, "Camera.Param.[0] written: mirrored, night (%s)" % prm[-1:])
        vc = c.json(1042, {"Name": "AVEnc.VideoColor.[0]", "SessionID": c.sid()})
        sec = (vc.get("AVEnc.VideoColor.[0]") or [{}])[0]
        check(vc.get("Ret") == 100 and sec.get("VideoColorParam", {}).get("Brightness") == 50,
              "AVEnc.VideoColor.[0] (%s)" % vc)
        sec["VideoColorParam"]["Brightness"] = 70
        r = c.json(1040, {"Name": "AVEnc.VideoColor.[0]", "SessionID": c.sid(),
                          "AVEnc.VideoColor.[0]": vc.get("AVEnc.VideoColor.[0]")})
        col = cs_sets("AVEnc.VideoColor")
        check(r.get("Ret") == 100 and col and col[-1][0][0]["VideoColorParam"]["Brightness"] == 70,
              "AVEnc.VideoColor.[0] written: brightness 70 (%s)" % col[-1:])
        px = c.json(1042, {"Name": "Camera.ParamEx.[0]", "SessionID": c.sid()})
        check(px.get("Ret") == 100 and px.get("Camera.ParamEx.[0]", {}).get("BroadTrends", {}).get("AutoGain") == 0,
              "Camera.ParamEx.[0]: WDR off (%s)" % px)
        se = c.json(1042, {"Name": "Simplify.Encode", "SessionID": c.sid()})
        check(se.get("Ret") == 100 and (se.get("Simplify.Encode") or [{}])[0]["MainFormat"]["Video"].get("BitRate") == 2048,
              "Simplify.Encode: what the camera has now (%s)" % str(se)[:300])
        # written whole: CAM1 (read before) changed; CAM2 not read yet: said, read in the background, then written
        arr = se.get("Simplify.Encode") or []
        if len(arr) >= 2:
            arr[0]["MainFormat"]["Video"]["BitRate"] = 3072
            n0 = len(cs_sets("Simplify.Encode"))
            r = c.json(1040, {"Name": "Simplify.Encode", "SessionID": c.sid(), "Simplify.Encode": arr})
            enc = cs_sets("Simplify.Encode")
            check(r.get("Ret") == 103 and len(enc) == n0 + 1 and enc[-1][0]["MainFormat"]["Video"]["BitRate"] == 3072 and
                  "channel 2: the camera's encoding is not known" in vlog(),
                  "Simplify.Encode whole: CAM1 written, CAM2 not known yet: said (%s)" % r)
            ok = wait_for(lambda: c.json(1040, {"Name": "Simplify.Encode", "SessionID": c.sid(),
                                                "Simplify.Encode": arr}).get("Ret") == 100, 20)
            check(ok and len(cs_sets("Simplify.Encode")) == n0 + 1,
                  "... once read in the background: accepted, nothing unchanged written again")

        rd = c.json(1042, {"Name": "NetWork.RemoteDeviceV3", "SessionID": c.sid()})
        devs = rd.get("NetWork.RemoteDeviceV3") or []
        d0 = (devs[0].get("Decoder") or [{}])[0] if devs else {}
        check(rd.get("Ret") == 100 and len(devs) >= 2 and d0.get("IPAddress") == "127.0.0.1" and
              d0.get("Port") == cam1_port and d0.get("Protocol") == "TCP" and d0.get("PassWord") == "",
              "RemoteDeviceV3: CAM1 NETIP on its port, no password (%s)" % (devs[:2],))
        if len(devs) >= 2:
            new = [devs[1], devs[0]] + devs[2:]
            new[0] = dict(new[0], Enable=False)
            r = c.json(1040, {"Name": "NetWork.RemoteDeviceV3", "SessionID": c.sid(), "NetWork.RemoteDeviceV3": new})
            check(r.get("Ret") == 100, "RemoteDeviceV3 written: swapped, Yard off (%s)" % r)
            def cams():
                st, b = api("GET", "/api/v1/config/cameras")
                return json.loads(b) if st == 200 else []
            cs = cams()
            check(len(cs) >= 2 and cs[0].get("name") == "Yard" and cs[0].get("port") == cam2_port and
                  cs[0].get("enabled") is False and cs[1].get("name") == "Gate" and cs[1].get("port") == cam1_port,
                  "the config: Yard (off) on 1, Gate on 2 (%s)" % [(x.get("name"), x.get("port"), x.get("enabled"))
                                                                   for x in cs[:2]])
            check(wait_for(lambda: "CAM2 127.0.0.1: online" in vlog()[vlog().rfind("set the channels"):], 20),
                  "Gate, now CAM2, connects again: its password kept")
            r = c.json(1046, {"Name": "ChannelTitle", "SessionID": c.sid(), "ChannelTitle": ["Back", "Front"]})
            cs = cams()
            check(r.get("Ret") == 100 and cs[0].get("name") == "Back" and cs[1].get("name") == "Front",
                  "ChannelTitle written (%s, %s)" % (r, [x.get("name") for x in cs[:2]]))
            # a shorter list: the channels after it emptied; then the camera given back (its password too)
            rd = c.json(1042, {"Name": "NetWork.RemoteDeviceV3", "SessionID": c.sid()}).get("NetWork.RemoteDeviceV3") or []
            if len(rd) >= 2:
                r = c.json(1040, {"Name": "NetWork.RemoteDeviceV3", "SessionID": c.sid(), "NetWork.RemoteDeviceV3": rd[:1]})
                cs = cams()
                check(r.get("Ret") == 100 and len(cs) >= 1 and cs[0].get("protocol") and
                      (len(cs) < 2 or not cs[1].get("protocol")),
                      "RemoteDeviceV3 of one channel: the second emptied (%s %s)" % (r, [x.get("protocol") for x in cs[:2]]))
                back = [rd[0], dict(rd[1], Decoder=[dict(rd[1]["Decoder"][0], PassWord=CAM_PASS)])]
                r = c.json(1040, {"Name": "NetWork.RemoteDeviceV3", "SessionID": c.sid(), "NetWork.RemoteDeviceV3": back})
                cs = cams()
                check(r.get("Ret") == 100 and len(cs) >= 2 and cs[1].get("protocol") == "netip",
                      "... and given back (%s)" % r)

        # the log: root's logins and the alarm are in it, a page at a time
        lq = c.json(1442, {"Name": "OPLogQuery", "SessionID": c.sid(), "OPLogQuery": {
            "BeginTime": fmt(now - 3600), "EndTime": fmt(time.time() + 60), "LogPosition": 0, "Type": "LogAll"}})
        logs = lq.get("OPLogQuery") or []
        check(lq.get("Ret") == 100 and any(l.get("Type") == "LogIn" and l.get("User") == "root" for l in logs) and
              any(l.get("Type") == "AlarmStart" for l in logs) and [l["Position"] for l in logs] == list(range(len(logs))),
              "OPLogQuery: root's login and the alarm, positions in order (%d: %s)" % (len(logs), logs[:4]))
        if logs:
            lq2 = c.json(1442, {"Name": "OPLogQuery", "SessionID": c.sid(), "OPLogQuery": {
                "BeginTime": fmt(now - 3600), "EndTime": fmt(time.time() + 60), "LogPosition": len(logs),
                "Type": "LogAll"}})
            check(lq2.get("Ret") == 100 and not lq2.get("OPLogQuery"), "... and nothing past the end (%s)" % lq2)

        # users and groups. The per-channel rights are the channels in force:
        # the cameras just given back are applied by the main thread a moment
        # after the write (a new configuration's generation), so wait for them:
        # applied after the last save, and still so a second later (several
        # saves in a row are applied one behind the other, and until then the
        # old cameras run).
        def running():
            log = vlog()
            if log.rfind(" applied") < log.rfind(" saved"):
                return False
            st, body = api("GET", "/api/v1/status")
            return st == 200 and any(ch.get("running") for ch in json.loads(body).get("channels", []))
        settled, t_end = 0, time.time() + 20
        while settled < 5 and time.time() < t_end:
            settled = settled + 1 if running() else 0
            time.sleep(0.2)
        al = c.json(1470, {"Name": "AuthorityList", "SessionID": c.sid()})
        check(al.get("Ret") == 100 and "Monitor_01" in al.get("AuthorityList", []) and
              "Account" in al.get("AuthorityList", []), "AuthorityList (%s)" % str(al)[:200])
        us = c.json(1472, {"Name": "Users", "SessionID": c.sid()})
        vw = [u for u in us.get("Users") or [] if u.get("Name") == "viewer"]
        check(us.get("Ret") == 100 and vw and vw[0].get("Group") == "user" and vw[0].get("Password") == "" and
              "Monitor_01" in vw[0].get("AuthorityList", []) and "PTZControl" not in vw[0].get("AuthorityList", []),
              "Users: viewer in group user, live view only, no password (%s)" % vw)
        gs = c.json(1474, {"Name": "Groups", "SessionID": c.sid()})
        check(gs.get("Ret") == 100 and any(g.get("Name") == "admin" for g in gs.get("Groups") or []),
              "Groups (%s)" % str(gs)[:200])
        r = c.json(1476, {"Name": "AddGroup", "SessionID": c.sid(),
                          "Group": {"Name": "guards", "Memo": "", "AuthorityList": ["Monitor_01", "PTZControl"]}})
        check(r.get("Ret") == 100, "AddGroup guards (%s)" % r)
        r = c.json(1478, {"Name": "ModifyGroup", "SessionID": c.sid(), "GroupName": "guards",
                          "Group": {"Name": "guards", "Memo": "", "AuthorityList": ["Monitor_01", "Replay_01"]}})
        check(r.get("Ret") == 100, "ModifyGroup guards (%s)" % r)
        st, b = api("GET", "/api/v1/groups")
        check(st == 200 and b'"guards"' in b, "the group in vigil (%s)" % b[:300])
        r = c.json(1484, {"Name": "ModifyUser", "SessionID": c.sid(), "UserName": "viewer",
                          "User": {"Name": "viewer", "Group": "guards", "Password": "", "Memo": ""}})
        check(r.get("Ret") == 100, "ModifyUser viewer -> guards (%s)" % r)
        us = c.json(1472, {"Name": "Users", "SessionID": c.sid()})
        vw = [u for u in us.get("Users") or [] if u.get("Name") == "viewer"]
        check(vw and vw[0].get("Group") == "guards" and "Replay_01" in vw[0].get("AuthorityList", []) and
              "PTZControl" not in vw[0].get("AuthorityList", []), "... read back (%s)" % vw)
        r = c.json(1482, {"Name": "AddUser", "SessionID": c.sid(),
                          "User": {"Name": "x", "Group": "user", "Password": sofia("xpass"), "Memo": ""}})
        check(r.get("Ret") == 102 and "send only an 8-character hash" in vlog(), "AddUser refused, why logged (%s)" % r)
        r = c.json(1488, {"Name": "ModifyPassword", "SessionID": c.sid(), "UserName": "viewer",
                          "PassWord": sofia("viewpass"), "NewPassWord": sofia("x"), "EncryptType": "MD5"})
        check(r.get("Ret") == 102, "ModifyPassword refused (%s)" % r)
        r = c.json(1486, {"Name": "root", "SessionID": c.sid()})
        check(r.get("Ret") == 107, "DelUser root refused (%s)" % r)
        r = c.json(1480, {"Name": "guards", "SessionID": c.sid()})
        check(r.get("Ret") == 103, "DelGroup of a group in use refused (%s)" % r)
        r = c.json(1484, {"Name": "ModifyUser", "SessionID": c.sid(), "UserName": "viewer",
                          "User": {"Name": "viewer", "Group": "user", "Password": "", "Memo": ""}})
        r = c.json(1480, {"Name": "guards", "SessionID": c.sid()})
        check(r.get("Ret") == 100, "DelGroup guards (%s)" % r)

        # the clock on a system vigild does not manage: refused as unsupported, not set
        r = c.json(1450, {"Name": "OPTimeSetting", "SessionID": c.sid(), "OPTimeSetting": "2026-01-02 03:04:05"})
        check(r.get("Ret") in (100, 102), "OPTimeSetting answered (%s)" % r)

        # netip_server.changes off: every change refused, reading and watching go on
        st, b = api("PUT", "/api/v1/config/netip_server", {"enabled": True, "port": nport, "changes": False})
        check(st == 200, "netip_server.changes off (%s %s)" % (st, b[:120]))
        wait_for(lambda: "changes from XM's clients refused" in vlog(), 10)
        r = c.json(1040, {"Name": "Camera.Param.[0]", "SessionID": c.sid(), "Camera.Param.[0]": {}})
        r2 = c.json(1450, {"Name": "OPMachine", "SessionID": c.sid(), "OPMachine": {"Action": "Reboot"}})
        r3 = c.json(1042, {"Name": "NetWork.ChnStatus", "SessionID": c.sid()})
        check(r.get("Ret") == 107 and r2.get("Ret") == 107 and r3.get("Ret") == 100,
              "changes off: a setting and a reboot refused, reading answered (%s %s %s)" % (r.get("Ret"), r2.get("Ret"), r3.get("Ret")))
        api("PUT", "/api/v1/config/netip_server", {"enabled": True, "port": nport, "changes": True})
        wait_for(lambda: "changes from XM's clients allowed" in vlog(), 10)

        # a user without PTZ or system permissions
        v = Netip(nport)
        r = v.login("viewer", "viewpass")
        check(r.get("Ret") == 100, "login as viewer (%s)" % r)
        if r.get("Ret") == 100:
            r = ptz(v, "DirectionRight")
            check(r.get("Ret") == 107, "viewer: PTZ refused (%s)" % r)
            r = v.json(1450, {"Name": "OPMachine", "SessionID": v.sid(), "OPMachine": {"Action": "Reboot"}})
            check(r.get("Ret") == 107, "viewer: reboot refused (%s)" % r)
            r = v.json(1040, {"Name": "NetWork.RemoteDeviceV3", "SessionID": v.sid(), "NetWork.RemoteDeviceV3": []})
            check(r.get("Ret") == 107, "viewer: the channels' cameras refused (%s)" % r)
            r = v.json(1472, {"Name": "Users", "SessionID": v.sid()})
            check(r.get("Ret") == 107, "viewer: the users refused (%s)" % r)
            r = v.json(1042, {"Name": "NetWork.RemoteDeviceV3", "SessionID": v.sid()})
            check(r.get("Ret") == 107, "viewer: the cameras' addresses and logins refused (%s)" % r)
            r = v.json(1040, {"Name": "Camera.Param.[0]", "SessionID": v.sid(), "Camera.Param.[0]": {}})
            check(r.get("Ret") == 107, "viewer: the camera's settings refused (%s)" % r)
        r = Netip(nport).login("root", "wrong")
        check(r.get("Ret") == 203, "a wrong password: 203 (%s)" % r)

        # people and faces: last, the checks above have a day without them
        def ai_on():
            """The kinds Gate was asked for."""
            return {l.split()[3] for l in open(os.path.join(tmp, "cam1.log")) if "AI subscription" in l and " Start " in l}

        cams = json.loads(api("GET", "/api/v1/config/cameras")[1])
        gate = [x.get("name") for x in cams].index("Gate")      # the swap above left it on channel 2
        cams[gate]["ai_push"] = "all"
        st, b = api("PUT", "/api/v1/config/cameras", cams)
        check(st == 200 and wait_for(lambda: ai_on() >= {"CarPlate", "HumanDetection", "Face"}, 15),
              "Gate asked for people and faces too (%s %s, %s)" % (st, b[:120], ai_on()))
        p3 = Netip(nport)
        p3.session = c.session
        p3.json(2062, {"Name": "OPIntelAnalysePushImg", "SessionID": c.sid(), "OPIntelAnalysePushImg": {
            "Channel": gate, "IntelType": "Face", "Opr": "Claim"}})
        for intel, ctl_kind, fdt in (("HumanDetection", b"human", "Pedestrian"), ("Face", b"face", "Face")):
            r = c.json(2060, {"Name": "OPIntelAnalysePushImg", "SessionID": c.sid(), "OPIntelAnalysePushImg": {
                "Channel": gate, "IntelType": intel, "Opr": "Start", "ImgTypeMsk": 3}})
            udp.sendto(ctl_kind, ("127.0.0.1", aictl))
            js = [x[1].get("OPIntelAnalysePushImg") or {} for x in pushed(3016)]
            check(r.get("Ret") == 100 and len(js) == 2 and all(j.get("FaceDetectType") == fdt for j in js),
                  "3016, not the plates' 2064: %s's two pictures (%s)" % (intel, js))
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
