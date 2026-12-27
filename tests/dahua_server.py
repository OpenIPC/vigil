#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""A fake Dahua camera for vigil's tests: Dahua's private protocol on TCP
(37777 on a real one), as src/core/dahua_proto.h describes it.

Serves an Annex-B H.264/H.265 file in a loop as live video in DHAV frames:

  login     a0 01 (realm request) -> b0 "Realm:Login to FAKE..\\r\\nRandom:N";
            a0 05 "<user>&&H2H1" -> b0, bytes 8-9 0x0008 (done), 0x0100
            (wrong password), 0x0101 (no such user); the session at 16,
            the channel count at 10, --version in the high nibble of 3
  heartbeat a1 -> b1
  live      --version 5 or lower: f1 on a second connection (session,
            channel + 1) -> f1, then 11 on the login's connection names the
            channels (header bytes 8..) and streams (payload bytes);
            above 5: the text commands (f4) AddObject Passive -> a
            ConnectionID, AckSubChannel on the second connection, then
            Monitor.General state:1 / state:0, DeleteObject.
            Media: bc packets of DHAV frames cut at --chunk bytes (frames
            split over packets and several in one): fd I-frames with the
            size (80) and codec (81) extensions, fc P-frames without, and
            with --audio pcma f0 frames (83: mono, G.711A, 8 kHz) of a
            1 kHz tone. The sub-stream gets --sub-file when given.
  JSON-RPC  f6 (id at 8, total length at 16, session at 24):
              global.keepAlive / logout / getCurrentTime / setCurrentTime
              configManager.getConfig ChannelTitle (--title; --rpc-split N
                cuts the answer in N-byte parts)
              magicBox.getDeviceType
              eventManager.factory.instance, attach, detach (--no-events:
                refused); then client.notifyEventStream calls
              ptz.factory.instance, getCurrentProtocolCaps (--no-ptz:
                refused), getPresets, start, stop: a simulated head
              with --settings KEY (a camera of tests/data/dahua_settings.json):
                configManager.getConfig / setConfig / getDefault of its
                tables, devVideoInput's and encode's abilities, the log,
                magicBox.reboot; each setConfig logged with what changed
              devVideoEncode.factory.instance {channel, stream}, then
                setIFrame on that object: the stream's next frame is the
                file's next keyframe (--no-iframe: refused; --iframe-late S:
                answered S seconds after, the keyframe sent at once)
            --gop N sends the file's keyframes as I-frames N frames apart
            at least, --mid-gop starts each stream past its first one
            other methods: an error

Control (--ctl PORT, UDP on 127.0.0.1), one command a datagram:
  event CODE ACTION [INDEX]   pushed to every connection that attached
  events CODE:ACTION:INDEX,...  several in one call
  drop                        every connection closed (a camera rebooting)

--log FILE appends a JSON line per thing done (login, rpc, ptz, monitor,
time, events). --dhip-udp PORT answers Dahua's LAN search
(DHDiscover.search, src/core/disc_proto.h) on --host:PORT.

    dahua_server.py FILE [--host 127.0.0.1] [--port 37777] [--user admin]
                    [--password ''] [--fps 25] [--width 640 --height 360]
                    [--sub-file FILE] [--version 5] [--channels 1]
                    [--title NAME] [--audio pcma] [--chunk 7000]
                    [--ctl PORT] [--log FILE] [--dhip-udp PORT]
                    [--mac 02:00:00:00:00:31] [--no-ptz] [--no-events]
                    [--no-factory] [--rpc-split N] [--gop N] [--mid-gop]
                    [--no-iframe] [--iframe-late S] [--settings KEY] [--clock-ahead H]
"""
import argparse
import hashlib
import json
import os
import socket
import struct
import sys
import threading
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from netip_server import access_units  # noqa: E402
from fake_audio import load as load_audio  # noqa: E402

LOCK = threading.Lock()
ARGS = None
SETTINGS = None
ENC_OBJ = {}                    # devVideoEncode objects: (channel, stream)
FORCE_KEY = {}                  # (channel, stream) -> its setIFrame calls so far: the encoder's, so every
                                # viewer's next frame is a keyframe, whichever login asked (a DHIP
                                # login's video may come over a DVRIP one's)
LOGF = [None]
SESSIONS = {}           # session -> Main
PASSIVE = {}            # ConnectionID -> (session, Data or None)
CONNS = set()           # every Conn, for drop
NEXT = {"session": 0x1000, "cid": 500}


def log(**kw):
    kw["t"] = round(time.time(), 3)
    line = json.dumps(kw)
    print("dahua_server:", line, flush=True)
    if LOGF[0]:
        with LOCK:
            with open(LOGF[0], "a") as f:
                f.write(line + "\n")


def md5u(s):
    return hashlib.md5(s.encode("latin-1")).hexdigest().upper()


def gen1(password):
    d = hashlib.md5(password.encode("latin-1")).digest()
    chars = "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz"
    return "".join(chars[(d[2 * i] + d[2 * i + 1]) % 62] for i in range(8))


def header(cmd, length=0, b1=0, at8=0, at16=0, at24=0):
    h = bytearray(32)
    h[0], h[1] = cmd, b1
    struct.pack_into("<I", h, 4, length)
    struct.pack_into("<I", h, 8, at8)
    struct.pack_into("<I", h, 16, at16)
    struct.pack_into("<I", h, 24, at24)
    return h


def kv(text):
    out = {}
    for line in text.split("\r\n"):
        k, sep, v = line.partition(":")
        if sep:
            out[k.strip()] = v.strip()
    return out


def dhav(ftype, payload, seq, ext=b""):
    total = 24 + len(ext) + len(payload) + 8
    now = time.localtime()
    date = (now.tm_year % 100) << 26 | now.tm_mon << 22 | now.tm_mday << 17 | now.tm_hour << 12 | \
        now.tm_min << 6 | now.tm_sec
    h = bytearray(b"DHAV" + bytes([ftype, 0, 0, 0]) + struct.pack("<IIIHBB", seq, total, date,
                                                                    int(time.time() * 1000) & 0xFFFF, len(ext), 0))
    h[23] = sum(h[:23]) & 0xFF
    return bytes(h) + ext + payload + b"dhav" + struct.pack("<I", total)


class Head:
    """A PTZ head: where it points, what moves it, its presets."""
    DIRS = {"Up": (0, 1), "Down": (0, -1), "Left": (-1, 0), "Right": (1, 0), "LeftUp": (-1, 1),
            "LeftDown": (-1, -1), "RightUp": (1, 1), "RightDown": (1, -1)}

    def __init__(self):
        self.pan = self.tilt = 0.0
        self.zoom = 1.0
        self.move = None            # (code, speed, since)
        self.presets = {}           # n -> (pan, tilt, zoom)
        self.lock = threading.Lock()

    def _settle(self, now):
        if not self.move:
            return
        code, speed, since = self.move
        dt = now - since
        if code in self.DIRS:
            dx, dy = self.DIRS[code]
            self.pan += dx * 4 * speed * dt
            self.tilt += dy * 4 * speed * dt
        elif code in ("ZoomTele", "ZoomWide"):
            self.zoom = max(1.0, self.zoom + (0.5 if code == "ZoomTele" else -0.5) * dt)
        self.move = (code, speed, now)

    def command(self, method, p):
        with self.lock:
            now = time.monotonic()
            self._settle(now)
            code, a1, a2 = p.get("code"), p.get("arg1", 0), p.get("arg2", 0)
            if method == "ptz.start":
                if code in self.DIRS or code in ("ZoomTele", "ZoomWide", "FocusNear", "FocusFar", "IrisLarge",
                                                 "IrisSmall"):
                    self.move = (code, a2, now)
                elif code == "SetPreset":
                    self.presets[a2] = (self.pan, self.tilt, self.zoom)
                elif code == "GotoPreset" and a2 in self.presets:
                    self.pan, self.tilt, self.zoom = self.presets[a2]
                elif code == "ClearPreset":
                    self.presets.pop(a2, None)
            elif method == "ptz.stop" and self.move and self.move[0] == code:
                self.move = None
            return {"pan": round(self.pan, 2), "tilt": round(self.tilt, 2), "zoom": round(self.zoom, 2),
                    "moving": self.move[0] if self.move else None}


HEAD = Head()


class Conn:
    def __init__(self, sock, peer):
        self.s = sock
        self.peer = "%s:%d" % peer
        self.wlock = threading.Lock()
        self.alive = True
        with LOCK:
            CONNS.add(self)

    def send(self, h, body=b""):
        with self.wlock:
            self.s.sendall(bytes(h) + body)

    def recv_exact(self, n):
        buf = b""
        while len(buf) < n:
            c = self.s.recv(n - len(buf))
            if not c:
                raise ConnectionError("closed")
            buf += c
        return buf

    def close(self):
        self.alive = False
        try:
            self.s.shutdown(socket.SHUT_RDWR)
        except OSError:
            pass
        self.s.close()
        with LOCK:
            CONNS.discard(self)


class Data:
    """The stream connection: DHAV frames in bc packets while asked for."""
    def __init__(self, conn, session, channel):
        self.c, self.session, self.channel = conn, session, channel
        self.stream = None
        self.thread = None

    def start(self, stream):
        if self.stream is not None:
            return
        self.stream = stream
        log(what="monitor", state="start", session=self.session, channel=self.channel,
            stream="sub" if stream else "main")
        self.thread = threading.Thread(target=self.run, daemon=True)
        self.thread.start()

    def stop(self):
        if self.stream is not None:
            log(what="monitor", state="stop", session=self.session, channel=self.channel)
        self.stream = None

    def run(self):
        a = ARGS
        aus, h265 = (SUB if self.stream and SUB else MAIN)
        w, h = (a.sub_width, a.sub_height) if self.stream and SUB else (a.width, a.height)
        codec = 0x0C if h265 else 0x02
        audio = None
        if a.audio == "pcma":
            frames, samples, rate, _, _ = load_audio("pcma", 8000, None, None)
            audio = (frames, rate)
        seq, ai, t0, done = 0, 0, time.monotonic(), 0
        skip = len(aus) * 3 // 5 if a.mid_gop else 0
        since_key = 0 if a.mid_gop else None
        mine = (self.channel, 1 if self.stream else 0)
        had = FORCE_KEY.get(mine, 0)            # the calls this viewer's keyframes answered
        out = b""
        t_next = time.monotonic()
        try:
            while self.stream is not None and self.c.alive:
                for key, au in aus:
                    if self.stream is None or not self.c.alive:
                        return
                    if skip:
                        skip -= 1
                        continue
                    forced = FORCE_KEY.get(mine, 0) != had
                    if forced and not key:
                        continue                # on to the next keyframe, at once
                    if key and forced:
                        had = FORCE_KEY.get(mine, 0)
                    elif key and a.gop and since_key is not None and since_key < a.gop:
                        since_key += 1
                        continue
                    if since_key is not None or key:
                        since_key = 0 if key else since_key + 1
                    if key:
                        ext = bytes([0x80, 0, (w // 8) & 255, (h // 8) & 255, 0x81, 0, codec, a.fps])
                        out += dhav(0xFD, au, seq, ext)
                    else:
                        out += dhav(0xFC, au, seq)
                    seq += 1
                    if audio:
                        frames, rate = audio
                        while t0 + done / rate <= time.monotonic():
                            f = frames[ai % len(frames)]
                            out += dhav(0xF0, f, seq, bytes([0x83, 1, 0x0E, 2]))
                            done += len(f)
                            ai += 1
                            seq += 1
                    # Whole chunks go now; the rest waits for the next frame,
                    # so packets cut frames anywhere, and hold several small ones.
                    while len(out) >= a.chunk:
                        self.c.send(header(0xBC, a.chunk), out[:a.chunk])
                        out = out[a.chunk:]
                    if out and (key or seq % 3 == 0):
                        self.c.send(header(0xBC, len(out)), out)
                        out = b""
                    t_next += 1.0 / a.fps
                    time.sleep(max(0.0, t_next - time.monotonic()))
        except OSError:
            pass


def dhip_header(session, rid, length):
    """DHIP's 32-byte header: 0x20, "DHIP", session, id, package length, index,
    message length, data length (dahua_proto.h)."""
    return struct.pack("<IIIIIIII", 0x20, 0x50494844, session, rid, length, 0, length, 0)


class Settings:
    """A camera's configuration tables, as one answered them."""

    def __init__(self, key):
        path = os.path.join(os.path.dirname(os.path.abspath(__file__)), "data", "dahua_settings.json")
        with open(path) as f:
            self.cam = json.load(f)[key]
        self.tables = json.loads(json.dumps(self.cam["tables"]))
        for t in (self.cam["tables"], self.tables):
            for k, v in t.items():
                if isinstance(v, list):         # a recorder's: an entry per camera
                    t[k] = [json.loads(json.dumps(v[0])) for _ in range(ARGS.channels)]
        self.cam["getConfigCaps"]["caps"] = self.cam["getConfigCaps"]["caps"][:1] * ARGS.channels
        if ARGS.clock_ahead:                    # the night's profile now, by its own clock alone
            h = time.localtime(time.time() + ARGS.clock_ahead * 3600).tm_hour
            t = ["%02d:00:00-%02d:59:59 Night" % (x % 24, x % 24) for x in (h, h + 1)] + ["00:00:00-24:00:00 Day"]
            for m in self.tables["VideoInMode"]:
                m.update({"Mode": 3, "TimeSectionV2": [t] * 12})
        self.lock = threading.Lock()

    def caps(self, config):
        """encode.getConfigCaps: a smaller main picture takes less."""
        c = json.loads(json.dumps(self.cam["getConfigCaps"]))
        if config[0]["MainFormat"][0]["Video"]["Width"] <= 1280:
            c["caps"][0]["MainFormat"][0]["Video"].update({"BitRateOptions": [256, 2048]})
        return c

    def rpc(self, method, p):
        """The answer's result and params, None: no such method, an int: refused with that."""
        name = p.get("name")
        if method == "configManager.getConfig":
            return (True, {"table": self.tables[name]}) if name in self.tables else 268959743
        if method == "configManager.getDefault":
            return (True, {"table": self.cam["tables"][name]}) if name in self.cam["tables"] else 268959743
        if method == "configManager.setConfig":
            if name not in self.tables:
                return 268959743
            with self.lock:
                was, self.tables[name] = self.tables[name], p["table"]
                if name == "VideoWidget":       # taken, and forgotten at once
                    for a, b in zip(was, self.tables[name]):
                        if "CustomTitle" in a:
                            b["CustomTitle"] = a["CustomTitle"]
            log(what="set", name=name, changed=was != p["table"], table=p["table"])
            return True, {"options": None}
        if method == "devVideoInput.factory.instance":
            return 2, None
        if method == "devVideoInput.getCapsEx":
            return True, {"caps": self.cam["getCapsEx"]}
        if method == "devVideoInput.getCaps":
            return True, {"caps": {"CoverCount": self.cam["CoverCount"]}}
        if method == "devVideoInput.destroy":
            return True, None
        if method == "PrivacyMasking.listMethod":
            return (True, {"method": []}) if self.cam["PrivacyMasking"] else 268632064
        if method == "encode.getConfigCaps":
            return (True, self.caps(p["config"])) if isinstance(p.get("config"), list) else -1
        if method == "magicBox.getProductDefinition":
            return True, {"definition": {"SmartEncodeChangeNeedReboot": self.cam["SmartRestart"]}}
        if method == "magicBox.getSoftwareVersion":
            return True, {"version": {"Version": "3.120.0.0", "BuildDate": "2025-12-22"}}
        if method == "magicBox.getHardwareVersion":
            return True, {"version": "1.00"}
        if method == "netApp.getNetInterfaces":
            return True, {"netInterface": [{"Name": "eth0", "PhysicalAddress": ARGS.mac}]}
        if method == "magicBox.reboot":
            log(what="reboot")
            return True, None
        if method == "log.startFind":
            self.find = 0
            return True, {"token": 3}
        if method == "log.doFind":
            # 700 lines, the newest first
            i0, self.find = self.find, min(self.find + p["count"], 700)
            now = time.time()
            return True, {"items": [{"User": "admin", "Type": "Account.LogIn", "Detail": {"n": i},
                                     "Time": time.strftime("%Y-%m-%d %H:%M:%S", time.localtime(now - i))}
                                    for i in range(i0, self.find)]}
        if method == "log.stopFind":
            return True, None
        return None


class Main:
    """A logged-in connection: RPC, text commands, monitor, events. `dhip`: its
    RPC framed as DHIP (a login over DHIP), else DVRIP's f6."""
    def __init__(self, conn, session, dhip=False):
        self.c, self.session, self.dhip = conn, session, dhip
        self.data = {}              # channel -> Data (binary dialect)
        self.events = False

    def notify(self, events):
        body = json.dumps({"method": "client.notifyEventStream", "params": {"SID": 77, "eventList": events},
                           "session": self.session, "id": 0}).encode()
        if self.dhip:
            self.c.send(dhip_header(self.session, 0, len(body)), body)
        else:
            self.c.send(header(0xF6, len(body), at16=len(body), at24=self.session), body)

    def reply(self, rid, obj):
        body = json.dumps(obj).encode()
        if self.dhip:
            return self.c.send(dhip_header(self.session, rid, len(body)), body)
        n = ARGS.rpc_split if ARGS.rpc_split > 0 else len(body)
        for off in range(0, len(body), n):
            part = body[off:off + n]
            self.c.send(header(0xF6, len(part), at8=rid, at16=len(body), at24=self.session), part)

    def rpc(self, req):
        a = ARGS
        method, p, rid = req.get("method", ""), req.get("params") or {}, req.get("id", 0)
        log(what="rpc", method=method, params=p, object=req.get("object"), session=req.get("session"))
        ok = {"id": rid, "result": True, "session": self.session}
        err = {"id": rid, "result": False, "session": self.session,
               "error": {"code": 268894209, "message": "Method not found"}}
        if req.get("session") != self.session:
            err["error"] = {"code": 287637505, "message": "Invalid session in request data!"}
            return self.reply(rid, err)
        got = SETTINGS.rpc(method, p) if SETTINGS else None
        if isinstance(got, tuple):
            ok["result"], ok["params"] = got
        elif got is not None:
            err["error"] = {"code": got, "message": "Unknown error!"}
            return self.reply(rid, err)
        elif method in ("global.keepAlive",):
            ok["params"] = {"timeout": 60}
        elif method == "global.logout":
            pass
        elif method == "global.getCurrentTime":
            # as a live camera answers it: the time is the result, params null
            ok["result"] = time.strftime("%Y-%m-%d %H:%M:%S", time.localtime(time.time() + ARGS.clock_ahead * 3600))
            ok["params"] = None
        elif method == "global.setCurrentTime":
            log(what="time", time=p.get("time"))
        elif method == "magicBox.getDeviceType":
            ok["params"] = {"type": "FAKE-DH"}
        elif method == "magicBox.getSerialNo":
            ok["params"] = {"sn": "FAKE%s" % a.realm[-6:]}
        elif method == "configManager.getConfig" and p.get("name") == "ChannelTitle":
            ok["params"] = {"table": [{"Name": a.title if i == 0 else "CH%d" % (i + 1)} for i in range(a.channels)]}
        elif method == "eventManager.factory.instance":
            if a.no_factory:
                return self.reply(rid, err)
            ok["result"] = 1234
        elif method == "eventManager.attach":
            if a.no_events:
                err["error"] = {"code": 268894210, "message": "Not supported"}
                return self.reply(rid, err)
            self.events = True
            ok["params"] = {"SID": 77}
        elif method == "eventManager.detach":
            self.events = False
        elif method == "devVideoEncode.factory.instance":
            obj = 900 + len(ENC_OBJ)
            ENC_OBJ[obj] = (p.get("channel", 0), p.get("stream", 0))
            ok["result"] = obj
        elif method == "devVideoEncode.setIFrame":
            target = ENC_OBJ.get(req.get("object"))
            if a.no_iframe or target is None:
                return self.reply(rid, err)
            FORCE_KEY[target] = FORCE_KEY.get(target, 0) + 1
            log(what="iframe", channel=target[0], stream=target[1])
            if a.iframe_late:
                threading.Timer(a.iframe_late, self.reply, (rid, ok)).start()
                return
        elif method == "ptz.factory.instance":
            ok["result"] = 55
        elif method == "ptz.getCurrentProtocolCaps":
            if a.no_ptz:
                err["error"] = {"code": 268959743, "message": "No PTZ"}
                return self.reply(rid, err)
            ok["params"] = {"caps": {"Pan": True, "Tile": True, "Zoom": True, "Focus": True, "Iris": True,
                                     "Preset": True, "Tour": True}}
        elif method == "ptz.getPresets":
            with HEAD.lock:
                ok["params"] = {"presets": [{"Index": n, "Name": "Preset %d" % n} for n in sorted(HEAD.presets)]}
        elif method in ("ptz.start", "ptz.stop"):
            if a.no_ptz:
                return self.reply(rid, err)
            pos = HEAD.command(method, p)
            log(what="ptz", method=method, code=p.get("code"), channel=p.get("channel"), arg1=p.get("arg1"),
                arg2=p.get("arg2"), object=req.get("object"), **pos)
        else:
            return self.reply(rid, err)
        self.reply(rid, ok)

    def text(self, body):
        k = kv(body)
        tid, name = k.get("TransactionID", "0"), k.get("ParameterName", "")
        log(what="text", method=k.get("Method"), name=name)
        ans = "TransactionID:%s\r\nParameterName:%s\r\n" % (tid, name)
        if k.get("Method") == "AddObject" and name.endswith("ControlConnection.Passive"):
            with LOCK:
                NEXT["cid"] += 1
                cid = NEXT["cid"]
                PASSIVE[cid] = (self.session, None)
            ans += "ConnectionID:%d\r\nFaultCode:OK\r\n" % cid
        elif k.get("Method") == "DeleteObject":
            cid = int(k.get("ConnectionID", "0"))
            with LOCK:
                ent = PASSIVE.pop(cid, None)
            if ent and ent[1]:
                ent[1].stop()
            ans += "FaultCode:OK\r\n"
        elif name.endswith("Monitor.General"):
            cid = int(k.get("ConnectionID", "0"))
            with LOCK:
                ent = PASSIVE.get(cid)
            if not ent or ent[0] != self.session or not ent[1]:
                ans += "FaultCode:Error\r\n"
            elif int(k.get("channel", "0")) >= ARGS.channels:
                ans += "FaultCode:ChannelNotAdd\r\n"
            else:
                ent[1].channel = int(k.get("channel", "0"))
                if k.get("state") == "1":
                    ent[1].start(int(k.get("stream", "0")))
                else:
                    ent[1].stop()
                ans += "FaultCode:OK\r\n"
        else:
            ans += "FaultCode:Error\r\n"
        b = (ans + "\r\n").encode()
        self.c.send(header(0xF4, len(b)), b)

    def monitor(self, h, body):
        for ch in range(min(24, len(body))):
            d = self.data.get(ch)
            if not d:
                continue
            if h[8 + ch]:
                d.start(body[ch])
            else:
                d.stop()


def dhip_password(enc, user, password, realm, rnd):
    if enc == "Default":
        return md5u("%s:%s:%s" % (user, rnd, md5u("%s:%s:%s" % (user, realm, password))))
    if enc == "OldDigest":
        return gen1(password)
    if enc == "Plain":
        return password
    if enc == "Basic":
        import base64
        return base64.b64encode(("%s:%s" % (user, password)).encode()).decode()
    return None


def dhip_login(c, req, state):
    """global.login over DHIP: the challenge, then the password as --dhip-enc
    says. Returns the Main of a logged-in connection, or None."""
    a = ARGS
    p, rid = req.get("params") or {}, req.get("id", 0)
    user = p.get("userName", "")
    if not p.get("password") or "rnd" not in state:
        state["rnd"] = str(int(time.time() * 1000) % 100000000)
        with LOCK:
            NEXT["session"] += 1
            state["sid"] = NEXT["session"]
        ans = {"id": rid, "result": False, "session": state["sid"],
               "error": {"code": 268632079, "message": "Component error: login challenge!"},
               "params": {"realm": "Login to " + a.realm, "random": state["rnd"], "encryption": a.dhip_enc}}
        log(what="dhip-challenge", user=user, encryption=a.dhip_enc, peer=c.peer)
        c.send(dhip_header(state["sid"], rid, len(json.dumps(ans))), json.dumps(ans).encode())
        return None
    sid = state["sid"]
    if a.locked:
        code = 268632081
    elif user != a.user or p.get("password") != dhip_password(a.dhip_enc, user, a.password,
                                                                  "Login to " + a.realm, state["rnd"]):
        code = 268632085
    else:
        code = 0
    log(what="login", via="dhip", user=user, ok=code == 0, code=code, peer=c.peer,
        authorityType=p.get("authorityType"))
    if code:
        ans = {"id": rid, "result": False, "session": sid, "error": {"code": code, "message": "refused"}}
        c.send(dhip_header(sid, rid, len(json.dumps(ans))), json.dumps(ans).encode())
        state.pop("rnd", None)
        return None
    ans = {"id": rid, "result": True, "session": sid, "params": {"keepAliveInterval": 60}}
    c.send(dhip_header(sid, rid, len(json.dumps(ans))), json.dumps(ans).encode())
    m = Main(c, sid, dhip=True)
    with LOCK:
        SESSIONS[sid] = m
    return m


def serve(sock, peer, dhip_port=False):
    """One connection. `dhip_port`: the DHIP-only port (--dhip-port); on the
    main port DHIP is taken only with --dhip-main, else such a connection is
    closed as an old DVRIP-only device does."""
    a = ARGS
    c = Conn(sock, peer)
    main = None
    data = None
    rnd = None
    dstate = {}
    try:
        while c.alive:
            h = bytearray(c.recv_exact(32))
            if h[4:8] == b"DHIP":
                n = struct.unpack_from("<I", h, 16)[0]
                body = c.recv_exact(n) if n else b""
                if not (dhip_port or a.dhip_main):
                    log(what="dhip-refused", peer=c.peer)
                    break
                req = json.loads(body.decode())
                if req.get("method") == "global.login":
                    m = dhip_login(c, req, dstate)
                    if m:
                        main = m
                elif main:
                    main.rpc(req)
                else:
                    log(what="dhip-no-session", method=req.get("method"))
                    break
                continue
            if dhip_port:
                break                       # the DHIP port takes nothing else
            n = struct.unpack_from("<I", h, 4)[0]
            body = c.recv_exact(n) if n else b""
            cmd = h[0]
            if cmd == 0xA0 and h[1] == 0x01:
                rnd = str(int(time.time() * 1000) % 100000000)
                b = ("Realm:Login to %s\r\nRandom:%s\r\n\r\n" % (a.realm, rnd)).encode()
                c.send(header(0xB0, len(b)), b)
            elif cmd == 0xA0 and h[1] == 0x05:
                text = body.decode("latin-1")
                user, _, hashes = text.partition("&&")
                ha1 = md5u("%s:Login to %s:%s" % (user, a.realm, a.password))
                good = rnd is not None and hashes == md5u("%s:%s:%s" % (user, rnd, ha1)) + md5u(gen1(a.password))
                r = header(0xB0)
                if a.locked:
                    code = 0x0104
                elif user != a.user:
                    code = 0x0101
                elif not good:
                    code = 0x0100
                else:
                    code = 0x0008
                r[8], r[9] = code >> 8, code & 255
                r[10] = a.channels & 255
                r[2] = a.channels >> 8
                r[3] = (a.version & 15) << 4
                r[24:28] = b"\x06\x00\xf9\x00"
                if code == 0x0008:
                    with LOCK:
                        NEXT["session"] += 1
                        sid = NEXT["session"]
                    struct.pack_into("<I", r, 16, sid)
                    main = Main(c, sid)
                    with LOCK:
                        SESSIONS[sid] = main
                log(what="login", user=user, ok=code == 0x0008, code=code, peer=c.peer)
                c.send(r)
            elif cmd == 0xA1:
                c.send(header(0xB1))
            elif cmd == 0xF1:
                sid = struct.unpack_from("<I", h, 8)[0]
                ch = (h[13] | h[2] << 8) - 1
                with LOCK:
                    m = SESSIONS.get(sid)
                log(what="subconn", session=sid, channel=ch, ok=m is not None)
                if not m:
                    break
                data = Data(c, sid, ch)
                m.data[ch] = data
                c.send(header(0xF1))
            elif cmd == 0x11 and main:
                main.monitor(h, body)
            elif cmd == 0xF4:
                text = body.decode("latin-1")
                k = kv(text)
                if k.get("ParameterName", "").endswith("AckSubChannel"):
                    cid, sid = int(k.get("ConnectionID", "0")), int(k.get("SessionID", "0"))
                    with LOCK:
                        ent = PASSIVE.get(cid)
                        ok = ent is not None and ent[0] == sid
                        if ok:
                            data = Data(c, sid, 0)
                            PASSIVE[cid] = (sid, data)
                    log(what="ack", connection=cid, session=sid, ok=ok)
                    b = ("TransactionID:%s\r\nParameterName:Dahua.Device.Network.ControlConnection.AckSubChannel"
                         "\r\nFaultCode:%s\r\n\r\n" % (k.get("TransactionID", "0"), "OK" if ok else "Error")).encode()
                    c.send(header(0xF4, len(b)), b)
                elif main:
                    main.text(text)
            elif cmd == 0xF6 and main:
                main.rpc(json.loads(body.decode()))
    except (OSError, ConnectionError, ValueError):
        pass
    finally:
        if data:
            data.stop()
        if main:
            with LOCK:
                SESSIONS.pop(main.session, None)
            for d in main.data.values():
                d.stop()
            log(what="closed", session=main.session, peer=c.peer)
        c.close()


def ctl_loop(port):
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.bind(("127.0.0.1", port))
    while True:
        line = s.recv(4096).decode().split()
        if not line:
            continue
        if line[0] == "drop":
            log(what="drop")
            with LOCK:
                conns = list(CONNS)
            for c in conns:
                c.close()
            continue
        evs = []
        if line[0] == "event" and len(line) >= 3:
            evs = [(line[1], line[2], int(line[3]) if len(line) > 3 else 0)]
        elif line[0] == "events" and len(line) >= 2:
            for item in line[1].split(","):
                code, act, idx = item.split(":")
                evs.append((code, act, int(idx)))
        events = [{"Code": code, "Action": act, "Index": idx,
                   "Data": {"LocaleTime": time.strftime("%Y-%m-%d %H:%M:%S")}} for code, act, idx in evs]
        with LOCK:
            mains = [m for m in SESSIONS.values() if m.events]
        log(what="push", events=[e["Code"] + ":" + e["Action"] for e in events], to=len(mains))
        for m in mains:
            try:
                m.notify(events)
            except OSError:
                pass


def dhip_loop(port):
    a = ARGS
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    s.bind((a.host, port))
    while True:
        data, peer = s.recvfrom(65535)
        if data[4:8] != b"DHIP" or b"DHDiscover.search" not in data:
            continue
        info = {"mac": a.mac, "method": "client.notifyDevInfo", "params": {"deviceInfo": {
            "DeviceClass": "IPC", "DeviceType": "FAKE-DH", "HttpPort": 80, "Port": a.port,
            "IPv4Address": {"IPAddress": a.host, "SubnetMask": "255.0.0.0", "DefaultGateway": "127.0.0.1",
                            "DhcpEnable": False},
            "MachineName": a.title, "SerialNo": "DH" + a.mac[-5:].replace(":", ""), "Vendor": "Dahua",
            "Version": "2.800.fake", "VideoInputChannels": a.channels}}}
        raw = json.dumps(info).encode()
        log(what="search", peer="%s:%d" % peer)
        s.sendto(struct.pack("<IIIIIIII", 0x20, 0x50494844, 0, 0, len(raw), 0, len(raw), 0) + raw, peer)


def load_clip(path):
    h265 = path.endswith((".h265", ".hevc", ".265"))
    aus = access_units(open(path, "rb").read(), h265)
    if not aus:
        sys.exit("no frames in " + path)
    return aus, h265


MAIN = None
SUB = None


def main():
    global ARGS, MAIN, SUB, SETTINGS
    ap = argparse.ArgumentParser()
    ap.add_argument("file")
    ap.add_argument("--host", default="127.0.0.1")
    ap.add_argument("--port", type=int, default=37777)
    ap.add_argument("--user", default="admin")
    ap.add_argument("--password", default="")
    ap.add_argument("--fps", type=int, default=25)
    ap.add_argument("--width", type=int, default=640)
    ap.add_argument("--height", type=int, default=360)
    ap.add_argument("--sub-file", default="")
    ap.add_argument("--sub-width", type=int, default=640)
    ap.add_argument("--sub-height", type=int, default=360)
    ap.add_argument("--version", type=int, default=5)
    ap.add_argument("--channels", type=int, default=1)
    ap.add_argument("--title", default="Fake Dahua")
    ap.add_argument("--realm", default="FAKE0123456789")
    ap.add_argument("--audio", default="", choices=["", "pcma"])
    ap.add_argument("--chunk", type=int, default=7000)
    ap.add_argument("--ctl", type=int, default=0)
    ap.add_argument("--log", default="")
    ap.add_argument("--dhip-udp", type=int, default=0)
    ap.add_argument("--mac", default="02:00:00:00:00:31")
    ap.add_argument("--no-ptz", action="store_true")
    ap.add_argument("--no-events", action="store_true")
    ap.add_argument("--no-factory", action="store_true")
    ap.add_argument("--rpc-split", type=int, default=0)
    ap.add_argument("--gop", type=int, default=0)
    ap.add_argument("--mid-gop", action="store_true")
    ap.add_argument("--no-iframe", action="store_true")
    ap.add_argument("--iframe-late", type=float, default=0)
    ap.add_argument("--clock-ahead", type=int, default=0, metavar="HOURS", help="its clock, ahead of this one's")
    ap.add_argument("--settings", default="", help="answer as this camera of tests/data/dahua_settings.json")
    ap.add_argument("--dhip-port", type=int, default=0, help="also serve DHIP (login and RPC) on this TCP port")
    ap.add_argument("--dhip-main", action="store_true", help="take DHIP on the main port too")
    ap.add_argument("--dhip-enc", default="Default", choices=["Default", "OldDigest", "Plain", "Basic"])
    ap.add_argument("--locked", action="store_true", help="refuse every login as a locked account")
    ARGS = ap.parse_args()
    if ARGS.settings:
        SETTINGS = Settings(ARGS.settings)
    LOGF[0] = ARGS.log or None
    MAIN = load_clip(ARGS.file)
    SUB = load_clip(ARGS.sub_file) if ARGS.sub_file else None
    srv = socket.socket()
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind((ARGS.host, ARGS.port))
    srv.listen(16)
    if ARGS.ctl:
        threading.Thread(target=ctl_loop, args=(ARGS.ctl,), daemon=True).start()
    if ARGS.dhip_udp:
        threading.Thread(target=dhip_loop, args=(ARGS.dhip_udp,), daemon=True).start()
    if ARGS.dhip_port:
        dsrv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        dsrv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        dsrv.bind((ARGS.host, ARGS.dhip_port))
        dsrv.listen(16)

        def dhip_accept():
            while True:
                s2, peer2 = dsrv.accept()
                threading.Thread(target=serve, args=(s2, peer2, True), daemon=True).start()
        threading.Thread(target=dhip_accept, daemon=True).start()
    print("dahua_server: %d frames on %s:%d (version %d)" % (len(MAIN[0]), ARGS.host, ARGS.port, ARGS.version),
          flush=True)
    while True:
        s, peer = srv.accept()
        threading.Thread(target=serve, args=(s, peer), daemon=True).start()


if __name__ == "__main__":
    main()
