#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""End-to-end test of vigild's HTTP/WebSocket API (docs/api.md).

    api_test.py VIGILD CLIP

Starts the NETIP camera emulator with CLIP and vigild (generic platform)
with a temporary configuration file, shadow file and free port, then
drives the API: authentication, status / config / schema, a camera added
with PUT that comes up live, invalid configurations refused with their
errors, password redaction, and the WebSocket's status, event and config
messages. Only the standard library: a minimal WebSocket client is below.
"""
import base64
import http.client
import json
import os
import re
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
import urllib.error
import urllib.parse
import urllib.request

import vigil_secret
from test_ports import free_port                  # noqa: E402  one registry for parallel ctest
import diag                                       # noqa: E402  what vigild does when it hangs

HERE = os.path.dirname(os.path.abspath(__file__))
# openssl passwd -6 -salt vigiltestsalt secret
HASH = ("$6$vigiltestsalt$YNf0cVVTPqcmB27N7LaoJSiqJTsS7DvT6GejoILXrgfuBwdj8rCp9"
        "lnFrtSM5TO4kEOwYmcBLCsL4TzvT5U4b1")
# Every character a camera URL could not carry: the login goes into the
# protocol's own message, never a URL.
CAM_PASS = 'p@ss:w/o?r#d "x" \\y %41 z'
CAM_USER = 'ad"m:i@n\\'
# A recording pool of a few small chunks: a test fills no disk.
SMALL_POOL = {"chunk_mb": 4, "pool_mb": 16}

failures = []


def check(cond, what):
    print(("ok   " if cond else "FAIL ") + what, flush=True)
    if not cond:
        failures.append(what)
    return cond


def wait_for(pred, secs, step=0.2):
    end = time.time() + secs
    while time.time() < end:
        v = pred()
        if v:
            return v
        time.sleep(step)
    return None


class Api:
    def __init__(self, port, user="root", password="secret"):
        self.base = "http://127.0.0.1:%d" % port
        self.auth = None
        if user is not None:
            tok = base64.b64encode(("%s:%s" % (user, password)).encode()).decode()
            self.auth = "Basic " + tok

    def call(self, method, path, body=None):
        data = None if body is None else (body if isinstance(body, bytes) else json.dumps(body).encode())
        req = urllib.request.Request(self.base + path, data=data, method=method)
        if self.auth:
            req.add_header("Authorization", self.auth)
        if data is not None:
            req.add_header("Content-Type", "application/json")
        try:
            with urllib.request.urlopen(req, timeout=10) as r:
                return r.status, dict(r.headers), r.read()
        except urllib.error.HTTPError as e:
            return e.code, dict(e.headers), e.read()

    def json(self, method, path, body=None):
        st, hdr, raw = self.call(method, path, body)
        try:
            doc = json.loads(raw) if raw else None
        except ValueError:
            doc = None
        return st, hdr, doc


class WebSocket:
    """Just enough RFC 6455 for a client: handshake, unmasked text frames
    from the server, pings answered, a reader thread collecting JSON."""

    def __init__(self, port, auth, origin=None, stalled=False):
        if stalled:
            # A client that never reads, with a tiny receive window: the
            # server's writes to it block once a few KiB are in flight.
            self.sock = socket.socket()
            self.sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 1024)
            self.sock.settimeout(10)
            self.sock.connect(("127.0.0.1", port))
        else:
            self.sock = socket.create_connection(("127.0.0.1", port), timeout=10)
        key = base64.b64encode(os.urandom(16)).decode()
        req = ("GET /api/v1/ws HTTP/1.1\r\nHost: 127.0.0.1:%d\r\nUpgrade: websocket\r\n"
               "Connection: Upgrade\r\nSec-WebSocket-Key: %s\r\nSec-WebSocket-Version: 13\r\n"
               "Authorization: %s\r\n%s\r\n" % (port, key, auth,
                                                  "Origin: %s\r\n" % origin if origin else ""))
        self.sock.sendall(req.encode())
        head = b""
        while b"\r\n\r\n" not in head:
            chunk = self.sock.recv(1)
            if not chunk:
                break
            head += chunk
        self.status = int(head.split(b" ", 2)[1]) if head.startswith(b"HTTP/1.1 ") else 0
        self.messages = []
        self.lock = threading.Lock()
        self.closed = False
        if self.status == 101 and not stalled:
            self.thread = threading.Thread(target=self._reader, daemon=True)
            self.thread.start()

    def _recv(self, n):
        buf = b""
        while len(buf) < n:
            chunk = self.sock.recv(n - len(buf))
            if not chunk:
                raise EOFError
            buf += chunk
        return buf

    def _send(self, opcode, payload=b""):
        mask = os.urandom(4)
        hdr = bytes([0x80 | opcode, 0x80 | len(payload)]) + mask
        self.sock.sendall(hdr + bytes(b ^ mask[i % 4] for i, b in enumerate(payload)))

    def _reader(self):
        self.sock.settimeout(None)
        try:
            while True:
                b0, b1 = self._recv(2)
                n = b1 & 0x7F
                if n == 126:
                    n = struct.unpack(">H", self._recv(2))[0]
                elif n == 127:
                    n = struct.unpack(">Q", self._recv(8))[0]
                payload = self._recv(n)
                op = b0 & 0x0F
                if op == 9:
                    self._send(10, payload)
                elif op == 8:
                    break
                elif op == 1:
                    with self.lock:
                        self.messages.append(json.loads(payload))
        except (EOFError, OSError):
            pass
        self.closed = True

    def find(self, pred):
        with self.lock:
            return [m for m in self.messages if pred(m)]

    def close(self):
        try:
            self._send(8, struct.pack(">H", 1000))
        except OSError:
            pass
        self.sock.close()


def dvr_mode(vigild):
    """The Mode on a made-up 4-input hybrid DVR (VIGIL_GENERIC_ANALOG=4):
    the table, a mode applied, the analog inputs first and capabilities."""
    tmp = tempfile.mkdtemp(prefix="vigil-mode-", dir=os.getcwd())
    port = free_port()
    shadow = os.path.join(tmp, "shadow")
    with open(shadow, "w") as f:
        f.write("root:%s:19000:0:99999:7:::\n" % HASH)
    cfg = os.path.join(tmp, "vigil.yaml")
    with open(cfg, "w") as f:
        f.write("cameras:\n"
                "  - {protocol: rtsp, host: 127.0.0.1, port: 9, path: /a, name: A, enabled: false}\n"
                "  - {protocol: rtsp, host: 127.0.0.1, port: 9, path: /b, name: B, enabled: false}\n"
                "api:\n  listen: 127.0.0.1:%d\n  auth: on\n  user: root\n  shadow: %s\n  users: %s\n"
                % (port, json.dumps(shadow), json.dumps(os.path.join(tmp, "users.yaml"))))
    log_path = os.path.join(tmp, "vigild.log")
    log = open(log_path, "w")
    analog_log = os.path.join(tmp, "analog.log")
    env = dict(os.environ, VIGIL_GENERIC_ANALOG="4", VIGIL_GENERIC_ANALOG_LOG=analog_log)
    vd = subprocess.Popen([vigild, "-f", cfg, "-t", "60"], stdout=log, stderr=subprocess.STDOUT, env=env)
    try:
        if not check(wait_for(lambda: "api: listening" in open(log_path).read(), 10), "DVR: vigild serves the API"):
            return
        api = Api(port)
        st, _, md = api.json("GET", "/api/v1/system/mode")
        ids = [m["id"] for m in md["modes"]] if st == 200 else []
        # Every input or none (and then at least four IP cameras), 1080P
        # past the encoder capped; IP cameras costed at their sub-streams.
        check(st == 200 and md["platform"]["analog_inputs"] == 4 and "4x1080n" in ids and
              any(m["analog"] == 4 and m["ip"] >= 8 and m.get("ip_format") == "1080p" for m in md["modes"]) and
              "16xip1080p" in ids and "4x1080p" in ids and md["platform"]["analog_formats"] == ["960h", "720p", "1080n", "1080p"] and
              all(m["analog"] in (0, 4) and m["analog"] + m["ip"] >= 4 for m in md["modes"]),
              "DVR: its table (%s)" % ids)
        capped = [m for m in md["modes"] if m["id"] == "4x1080p"]
        check(capped and capped[0]["fps"] == 12 and capped[0]["name"] == "4x1080P at 12 fps" and
              all(m["fps"] == 25 for m in md["modes"] if m["id"] == "4x720p"),
              "DVR: 4x1080P capped to 12 fps, 4x720P at 25 (%s)" % capped)
        st, _, dry = api.json("PUT", "/api/v1/system/mode", {"id": "4x720p+8xip1080p", "dry_run": True})
        check(st == 200 and [(m["from"], m["to"]) for m in dry["moved"]] == [(1, 5), (2, 6)] and dry["dropped"] == [],
              "DVR: A and B would move to CAM5 and CAM6 (%s)" % dry)
        st, _, res = api.json("PUT", "/api/v1/system/mode", {"id": "4x720p+8xip1080p"})
        check(st == 200, "DVR: applied (%s %s)" % (st, res))
        st, _, cams = api.json("GET", "/api/v1/config/cameras")
        check([c["protocol"] for c in cams[:6]] == ["capture"] * 4 + ["rtsp"] * 2 and cams[4]["name"] == "A" and
              cams[4]["rec_id"] == 1 and cams[5]["rec_id"] == 2, "DVR: CAM1-4 analog, A and B after them with their recordings")
        status = wait_for(lambda: (lambda s: s if len(s["channels"]) >= 6 else None)(api.json("GET", "/api/v1/status")[2]), 5)
        check(re.fullmatch(r"\d\d\.\d\d\.\d\d", status["version"]) and re.fullmatch(r"[0-9a-f]*", status["hash"]),
              "the version is a date, with the commit's hash: %s (%s)" % (status["version"], status["hash"]))
        chans = status["channels"] if status else []
        check(len(chans) >= 6 and chans[1]["kind"] == "analog" and chans[1]["caps"] == ["coax", "picture", "signal"] and
              chans[4]["kind"] == "ip" and "analytics" in chans[4]["caps"] and "coax" not in chans[4]["caps"],
              "DVR: status says which channels are analog and what each can do")
        # UTC control: the fake chip's commands, one queued and sent.
        st, _, cx = api.json("GET", "/api/v1/channels/2/coax")
        check(st == 200 and cx["input"] == 2 and "menu" in cx["commands"] and "menu_close" not in cx["commands"] and
              cx["protocol"] == "auto" and cx["last"]["state"] == "none", "DVR: CAM2's coax (%s)" % cx)
        st, _, cx = api.json("POST", "/api/v1/channels/2/coax", {"cmd": "menu"})
        check(st == 202 and cx["last"]["cmd"] == "menu", "DVR: menu queued (%s %s)" % (st, cx))
        cx = wait_for(lambda: (lambda d: d if d["last"]["state"] == "sent" else None)(
            api.json("GET", "/api/v1/channels/2/coax")[2]), 5)
        check(cx and cx["last"]["protocol"] == "acp16", "DVR: menu sent (%s)" % cx)
        st, _, _ = api.json("POST", "/api/v1/channels/2/coax", {"cmd": "menu_close"})
        check(st == 409, "DVR: a command the protocol lacks refused (%s)" % st)
        st, _, _ = api.json("POST", "/api/v1/channels/2/coax", {"cmd": "dance"})
        check(st == 400, "DVR: an unknown command: 400 (%s)" % st)
        st, _, _ = api.json("GET", "/api/v1/channels/5/coax")
        check(st == 404, "DVR: an IP camera has no UTC control (%s)" % st)
        # The picture: saved, then applied by the main thread through the worker.
        st, _, pic = api.json("GET", "/api/v1/channels/1/picture")
        check(st == 200 and pic["brightness"] == 50 and pic["default"] == 50, "DVR: CAM1's picture (%s)" % pic)
        st, _, pic = api.json("PUT", "/api/v1/channels/1/picture", {"brightness": 70, "saturation": 20})
        check(st == 200 and pic["brightness"] == 70 and pic["saturation"] == 20 and pic["hue"] == 50,
              "DVR: CAM1's picture saved (%s %s)" % (st, pic))
        st, _, _ = api.json("PUT", "/api/v1/channels/1/picture", {"brightness": 101})
        check(st == 400, "DVR: 101 refused (%s)" % st)
        # The signal kind: auto, the chip's AHD; CVI chosen, saved and given to the chip; CVBS in the
        # same (HD) Mode, as a board that takes each camera at its own picture does.
        st, _, sg = api.json("GET", "/api/v1/channels/3/signal")
        check(st == 200 and sg["signal"] == "auto" and sg["now"] == "ahd" and
              sorted(sg["offered"]) == ["ahd", "cvbs", "cvi", "tvi"], "DVR: CAM3's signal (%s)" % sg)
        st, _, sg = api.json("PUT", "/api/v1/channels/3/signal", {"signal": "cvi"})
        check(st == 200 and sg["signal"] == "cvi", "DVR: CVI saved (%s %s)" % (st, sg))
        sg = wait_for(lambda: (lambda d: d if d["now"] == "cvi" else None)(api.json("GET", "/api/v1/channels/3/signal")[2]), 5)
        check(sg and "signal 2 cvi" in open(analog_log).read(), "DVR: the chip set to CVI (%s)" % sg)
        st, _, sg = api.json("PUT", "/api/v1/channels/3/signal", {"signal": "cvbs"})
        sg = wait_for(lambda: (lambda d: d if d["now"] == "cvbs" else None)(api.json("GET", "/api/v1/channels/3/signal")[2]), 5)
        check(st == 200 and sg and sg["signal"] == "cvbs" and "signal 2 cvbs" in open(analog_log).read(),
              "DVR: CVBS in the HD Mode, the chip set to it (%s %s)" % (st, sg))
        st2, _, _ = api.json("PUT", "/api/v1/channels/3/signal", {"signal": "hdcvi"})
        st3, _, _ = api.json("GET", "/api/v1/channels/5/signal")
        check(st2 == 400 and st3 == 404, "DVR: an unknown kind, an IP camera: refused (%s %s)" % (st2, st3))
        # Reorder: A and B trade channels 5 and 6 in one call, their
        # recordings with them; an analog input moved, or a channel twice: refused.
        st, _, od = api.json("POST", "/api/v1/channels/order", {"order": [1, 2, 3, 4, 6, 5]})
        st2, _, cams = api.json("GET", "/api/v1/config/cameras")
        check(st == 200 and od["order"] == [1, 2, 3, 4, 6, 5] and cams[4]["name"] == "B" and cams[5]["name"] == "A" and
              cams[4]["rec_id"] == 2 and cams[5]["rec_id"] == 1,
              "DVR: order: B on 5, A on 6, their recordings with them (%s %s)" % (st, od))
        bad = [api.json("POST", "/api/v1/channels/order", {"order": o})[0]
               for o in ([2, 1, 3, 4, 5, 6], [1, 2, 3, 4, 5, 5], [1, 2, 3, 4, 5, 7], [], [1, 2, 3, 4, 6, 5.5])]
        check(bad == [409, 400, 400, 400, 400],
              "DVR: order: an analog input moved 409, a bad list (one not a whole number too) 400 (%s)" % bad)
        api.json("POST", "/api/v1/channels/order", {"order": [1, 2, 3, 4, 6, 5]})
        # A channel number below 1 (the URI's %d takes a sign) indexes no camera.
        bad = [api.json("GET", "/api/v1/channels/%s/%s" % (n, w))[0]
               for n in ("0", "-1", "-100000000") for w in ("picture", "coax", "signal")]
        check(bad == [404] * 9 and api.json("GET", "/api/v1/status")[0] == 200,
              "DVR: channels 0 and below: 404, vigild still up (%s)" % bad)
        st, _, cams = api.json("GET", "/api/v1/config/cameras")
        check(st == 200 and cams[0]["brightness"] == 70 and cams[0]["saturation"] == 20, "DVR: in cameras[0]")
        got = wait_for(lambda: (lambda t: t if "pic 0 0 70" in t and "pic 0 2 20" in t else None)(
            open(analog_log).read() if os.path.exists(analog_log) else ""), 5)
        check(got and "coax 1 1" in got, "DVR: the chip was asked (%s)" % got)
    finally:
        vd.send_signal(signal.SIGTERM)
        try:
            vd.wait(10)
        except subprocess.TimeoutExpired:
            vd.kill()
        log.close()
        print("---- vigild log (DVR)\n" + open(log_path).read(), end="")
        subprocess.call(["rm", "-rf", tmp])


def models_api(vigild):
    """The models directory and the plate model sets (docs/api.md, Models)
    against a stand-in for GitHub's releases (models_fake.py): the
    catalogue, a download (one broken half way and continued), sizes and
    hashes checked, the room checked, the set in use, a removal."""
    import models_fake
    fake = models_fake.start()
    tmp = tempfile.mkdtemp(prefix="vigil-models-", dir=os.getcwd())
    port = free_port()
    shadow = os.path.join(tmp, "shadow")
    with open(shadow, "w") as f:
        f.write("root:%s:19000:0:99999:7:::\n" % HASH)
    models = os.path.join(tmp, "nfs")
    os.mkdir(models)
    cfg = os.path.join(tmp, "vigil.yaml")
    with open(cfg, "w") as f:
        f.write("cameras: []\nrecord:\n  path: %s\n  allow_rootfs: yes\n  chunk_mb: 4\n  pool_mb: 16\n"
                "api:\n  listen: 127.0.0.1:%d\n  auth: on\n  user: root\n  shadow: %s\n  users: %s\n"
                % (json.dumps(os.path.join(tmp, "rec")), port, json.dumps(shadow),
                   json.dumps(os.path.join(tmp, "users.yaml"))))
    log_path = os.path.join(tmp, "vigild.log")
    log = open(log_path, "w")
    env = dict(os.environ, VIGIL_MODELS_API=fake.base, VIGIL_MODELS=os.path.join(tmp, "firmware"))
    vd = subprocess.Popen([vigild, "-f", cfg, "-t", "60"], stdout=log, stderr=subprocess.STDOUT, env=env)
    try:
        if not check(wait_for(lambda: "api: listening" in open(log_path).read(), 10), "models: vigild serves the API"):
            return
        api = Api(port)
        get = lambda: api.json("GET", "/api/v1/ai/models")[2]  # noqa: E731
        st, _, m = api.json("GET", "/api/v1/ai/models")
        kinds = [d["kind"] for d in m.get("dirs", [])]
        check(st == 200 and kinds == ["disk", "firmware"] and m["install_kind"] == "disk" and
              m["install_dir"].endswith("/vigil-models") and m["installed"] == [] and m["plates"] == "" and
              m["catalog"]["checked"] == 0 and m["download"]["state"] == "idle",
              "models: the recording disk's vigil-models by default, then the firmware's (%s %s)" % (st, kinds))
        check(not os.path.exists(m.get("install_dir") or "/"),
              "models: looking at the page makes no directory on the recording disk (%s)" % m.get("install_dir"))
        # a directory of the user's (an NFS mount) comes first, downloads go there
        st, _, _ = api.json("PUT", "/api/v1/config/models", {"path": models, "plates": ""})
        m = wait_for(lambda: (lambda d: d if d.get("install_dir") == models else None)(get()), 5) or get()
        check(st == 200 and [d["kind"] for d in m["dirs"]] == ["custom", "disk", "firmware"] and
              m["install_dir"] == models and m["install_kind"] == "custom",
              "models: models.path first, and where downloads go (%s)" % m.get("install_dir"))
        st, _, bad = api.json("PUT", "/api/v1/config/models", {"path": "relative/dir", "plates": ""})
        check(st == 400, "models: a relative models.path refused (%s)" % st)
        st, _, bad = api.json("PUT", "/api/v1/config/models", {"path": models, "plates": "../x"})
        check(st == 400, "models: a set name with a path in it refused (%s)" % st)
        st, _, dl = api.json("POST", "/api/v1/ai/models/download", {"id": "v3/lpr-test"})
        check(st == 409 and "catalogue" in dl.get("error", ""), "models: no download before the catalogue (%s %s)" % (st, dl))
        # the catalogue
        st, _, _ = api.json("POST", "/api/v1/ai/models/check", {})
        m = wait_for(lambda: (lambda d: d if d["catalog"]["checked"] and not d["catalog"]["checking"] else None)(get()), 15)
        sets = {s["id"]: s for s in m["catalog"]["sets"]} if m else {}
        check(st == 202 and set(sets) == {"v3/lpr-test", "v2/lpr", "v1/lpr-huge"} and
              sets["v3/lpr-test"]["countries"] == ["ru", "nl"] and sets["v2/lpr"]["fixed_names"] and
              [f["name"] for f in sets["v3/lpr-test"]["files"]][-1] == "lpr-test.json" and
              "lpr-test-spotter.json" in [f["name"] for f in sets["v3/lpr-test"]["files"]] and
              "yolov8n.nvtm" not in [f["name"] for f in sets["v3/lpr-test"]["files"]] and
              all(len(f["sha256"]) == 64 for f in sets["v3/lpr-test"]["files"]) and
              all(s["installed"] == "no" for s in sets.values()),
              "models: the catalogue: two plate sets and their files, the manifest last (%s)" % list(sets))
        # the face networks: in no release, offered from master's files
        faces = {s["id"]: s for s in m["catalog"].get("faces", [])} if m else {}
        y, sf = faces.get("master/yunet-160x160", {}), faces.get("master/sface-112", {})
        check(set(faces) == {"master/yunet-160x160", "master/sface-112"} and y["unreleased"] and y["kind"] == "face" and
              [f["name"] for f in y["files"]] == ["yunet-160x160.nvtm", "yunet-160x160.json"] and
              sf["kind"] == "face_embed" and [f["name"] for f in sf["files"]] == ["sface-112.nvtm"] and
              all(not s.get("unreleased") for s in sets.values()) and m["faces"] == [] and
              any(r.startswith("/repos/OpenIPC/nvtnpu-models/git/trees/master") for r in fake.requests) and
              not any("check.yml" in r for r in fake.requests),
              "models: the face networks from master, unreleased; sface-112's hash from its manifest (%s)" % list(faces))
        # too big for the disk: refused before anything is fetched
        n_req = len(fake.requests)
        st, _, dl = api.json("POST", "/api/v1/ai/models/download", {"id": "v1/lpr-huge"})
        check(st == 409 and "MB free" in dl.get("error", "") and len(fake.requests) == n_req,
              "models: a set the disk has no room for refused, nothing fetched (%s %s)" % (st, dl.get("error")))
        # links another writer of the share left where vigild writes: not followed
        victims = [os.path.join(tmp, "victim%d" % i) for i in range(2)]
        for v, name in zip(victims, (".lpr-test-spotter.nvtm.part", ".vigil-models.json.tmp")):
            with open(v, "w") as f:
                f.write("keep")
            os.symlink(v, os.path.join(models, name))
        # a download whose link drops half way through the recognizer: failed, then continued
        fake.cut_once = "lpr-test-rec.nvtm"
        st, _, _ = api.json("POST", "/api/v1/ai/models/download", {"id": "v3/lpr-test", "use": True})
        m = wait_for(lambda: (lambda d: d if d["download"]["state"] != "downloading" else None)(get()), 20)
        part = os.path.join(models, ".lpr-test-rec.nvtm.part")
        check(st == 202 and m and m["download"]["state"] == "failed" and "lpr-test-rec.nvtm" in m["download"]["message"] and
              os.path.exists(part) and 0 < os.path.getsize(part) < 600000 and
              not os.path.exists(os.path.join(models, "lpr-test.json")) and
              not os.path.exists(os.path.join(models, "lpr-test-spotter.nvtm")) and m["installed"] == [],
              "models: a broken link fails the download, the part kept, nothing in place (%s)" %
              (m and m["download"]))
        st, _, _ = api.json("POST", "/api/v1/ai/models/download", {"id": "v3/lpr-test", "use": True})
        m = wait_for(lambda: (lambda d: d if d["download"]["state"] != "downloading" else None)(get()), 20)
        ranged = [r for r in fake.requests if r.endswith("/lpr-test-rec.nvtm")]
        # models.plates written, then in force on the main thread
        m = wait_for(lambda: (lambda d: d if d["plates"] == "lpr-test" else None)(get()), 5) or m
        inst = m["installed"] if m else []
        check(m and m["download"]["state"] == "done" and m["download"]["percent"] == 100 and len(ranged) == 2 and
              not os.path.exists(part) and [i["name"] for i in inst] == ["lpr-test"] and inst[0]["complete"] and
              inst[0]["release"] == "v3" and inst[0]["selected"] and inst[0]["dir_kind"] == "custom" and
              m["plates"] == "lpr-test" and m["plates_installed"] and
              {s["id"]: s["installed"] for s in m["catalog"]["sets"]}["v3/lpr-test"] == "same",
              "models: downloaded again, it continues where it broke; in use (%s %s %s)" % (m and m["download"], ranged, inst))
        with open(os.path.join(models, "lpr-test-rec.nvtm"), "rb") as f:
            check(f.read() == fake.files["lpr-test-rec.nvtm"], "models: the file is the release's, byte for byte")
        check(all(open(v).read() == "keep" for v in victims) and
              open(os.path.join(models, "lpr-test-spotter.nvtm"), "rb").read() == fake.files["lpr-test-spotter.nvtm"] and
              not os.path.islink(os.path.join(models, "lpr-test-spotter.nvtm")),
              "models: links left at a .part's or the index's name not followed (%s)" % [open(v).read()[:8] for v in victims])
        # downloaded again after one file was damaged (its size kept) and another lost: both fetched again,
        # the manifest (the release's already) kept
        with open(os.path.join(models, "lpr-test-dec.bin"), "r+b") as f:
            f.write(b"\0" * 16)
        os.unlink(os.path.join(models, "lpr-test-region.bin"))
        st, _, _ = api.json("POST", "/api/v1/ai/models/download", {"id": "v3/lpr-test"})
        m = wait_for(lambda: (lambda d: d if d["download"]["state"] != "downloading" else None)(get()), 20)
        same = all(open(os.path.join(models, n), "rb").read() == fake.files[n]
                   for n in ("lpr-test-dec.bin", "lpr-test-region.bin", "lpr-test.json"))
        check(st == 202 and m and m["download"]["state"] == "done" and same and
              [(i["name"], i["complete"]) for i in m["installed"]] == [("lpr-test", True)],
              "models: Again repairs a damaged and a lost file and keeps the manifest (%s %s)" %
              (m and m["download"], m and m["installed"]))
        # Cancel stops the download only: Check GitHub works after it
        os.unlink(os.path.join(models, "lpr-test-rec.nvtm"))
        fake.slow.add("lpr-test-rec.nvtm")
        st, _, _ = api.json("POST", "/api/v1/ai/models/download", {"id": "v3/lpr-test"})
        wait_for(lambda: get()["download"].get("file") == "lpr-test-rec.nvtm", 10)
        api.json("POST", "/api/v1/ai/models/cancel", {})
        m = wait_for(lambda: (lambda d: d if d["download"]["state"] != "downloading" else None)(get()), 20)
        fake.slow.clear()
        st2, _, _ = api.json("POST", "/api/v1/ai/models/check", {})
        c2 = wait_for(lambda: (lambda d: d if not d["catalog"]["checking"] else None)(get()), 15)
        check(m and m["download"]["state"] == "cancelled" and st2 == 202 and c2 and not c2["catalog"].get("error") and
              len(c2["catalog"]["sets"]) == 3,
              "models: a download cancelled; the catalogue checked after it (%s %s)" %
              (m and m["download"]["state"], c2 and c2["catalog"].get("error")))
        st, _, _ = api.json("POST", "/api/v1/ai/models/download", {"id": "v3/lpr-test"})
        m = wait_for(lambda: (lambda d: d if d["download"]["state"] != "downloading" else None)(get()), 20)
        check(m and m["download"]["state"] == "done", "models: and continued (%s)" % (m and m["download"]))
        # one the server sends wrong: its hash refuses it, nothing of it in place
        st, _, _ = api.json("POST", "/api/v1/ai/models/download", {"id": "v2/lpr"})
        m = wait_for(lambda: (lambda d: d if d["download"]["state"] != "downloading" else None)(get()), 20)
        check(m and m["download"]["state"] == "failed" and "sha256" in m["download"]["message"] and
              not os.path.exists(os.path.join(models, "lpr_rec.nvtm")) and m["plates"] == "lpr-test",
              "models: a file whose sha256 is not the release's refused, the set not installed (%s)" %
              (m and m["download"]["message"]))
        # a face network from master: downloaded with its manifest, not made the plate set in use; removed
        st, _, _ = api.json("POST", "/api/v1/ai/models/download", {"id": "master/yunet-160x160", "use": True})
        m = wait_for(lambda: (lambda d: d if d["download"]["state"] != "downloading" else None)(get()), 20)
        fl = m["faces"] if m else []
        check(st == 202 and m and m["download"]["state"] == "done" and "unreleased" in m["download"]["message"] and
              [(f["name"], f["kind"], f["dir_kind"], f["release"]) for f in fl] == [("yunet-160x160", "face", "custom", "master")] and
              open(os.path.join(models, "yunet-160x160.nvtm"), "rb").read() == fake.files["yunet-160x160.nvtm"] and
              os.path.exists(os.path.join(models, "yunet-160x160.json")) and m["plates"] == "lpr-test" and
              {s["id"]: s["installed"] for s in m["catalog"]["faces"]}["master/yunet-160x160"] == "same",
              "models: yunet-160x160 downloaded from master; the plate set in use kept (%s %s)" % (m and m["download"], fl))
        st, _, m = api.json("DELETE", "/api/v1/ai/models/sets/yunet-160x160?dir=" + urllib.parse.quote(models))
        check(st == 200 and m["faces"] == [] and not os.path.exists(os.path.join(models, "yunet-160x160.nvtm")) and
              not os.path.exists(os.path.join(models, "yunet-160x160.json")),
              "models: the face network removed with its manifest (%s %s)" % (st, m and m.get("faces")))
        # a set copied by hand into the firmware's directory is found too, after the user's
        fw = os.path.join(tmp, "firmware")
        os.mkdir(fw)
        for n in ("lpr-test.json", "lpr-test-spotter.nvtm", "lpr-test-stn.nvtm", "lpr-test-stn_head.bin",
                  "lpr-test-rec.nvtm", "lpr-test-dec.bin"):
            with open(os.path.join(fw, n), "wb") as f:
                f.write(fake.files[n])
        m = get()
        check([(i["name"], i["dir_kind"]) for i in m["installed"]] == [("lpr-test", "custom")],
              "models: the user's directory hides the firmware's set of the same name (%s)" % m["installed"])
        # a removal asked about another directory than downloads go to now: refused
        st, _, m = api.json("DELETE", "/api/v1/ai/models/sets/lpr-test?dir=" + urllib.parse.quote(fw))
        check(st == 409 and os.path.exists(os.path.join(models, "lpr-test.json")),
              "models: a removal for a directory downloads no longer go to refused (%s %s)" % (st, m))
        # removed: the manifest and its files, the index's entries
        st, _, m = api.json("DELETE", "/api/v1/ai/models/sets/lpr-test?dir=" + urllib.parse.quote(models))
        left = sorted(x for x in os.listdir(models) if not x.startswith("."))
        check(st == 200 and [(i["name"], i["dir_kind"], i["removable"]) for i in m["installed"]] ==
              [("lpr-test", "firmware", False)] and "lpr-test.json" not in left and "lpr-test-rec.nvtm" not in left,
              "models: removed from the user's directory; the firmware's is in use now (%s %s)" % (st, left))
        st, _, m = api.json("DELETE", "/api/v1/ai/models/sets/lpr-test")
        check(st == 404, "models: the firmware's own cannot be removed (%s)" % st)
        st, _, _ = api.json("GET", "/api/v1/ai/models/nothing")
        check(st == 404, "models: an unknown path 404 (%s)" % st)
        st, _, _ = Api(port, user="nobody").call("POST", "/api/v1/ai/models/check", b"{}")
        check(st == 401, "models: a stranger is refused (%s)" % st)
    finally:
        vd.send_signal(signal.SIGTERM)
        try:
            vd.wait(10)
        except subprocess.TimeoutExpired:
            vd.kill()
        log.close()
        print("---- vigild log (models)\n" + open(log_path).read(), end="")
        fake.stop()
        subprocess.call(["rm", "-rf", tmp])


def main():
    vigild, clip = sys.argv[1], sys.argv[2]
    # In the build tree, not /tmp: recordings need a disk (tmpfs is refused),
    # and allow_rootfs lets the build tree be on the root filesystem.
    tmp = tempfile.mkdtemp(prefix="vigil-api-", dir=os.getcwd())
    api_port, cam_port = free_port(), free_port()
    shadow = os.path.join(tmp, "shadow")
    with open(shadow, "w") as f:
        f.write("root:%s:19000:0:99999:7:::\n" % HASH)
    cfg_path = os.path.join(tmp, "vigil.yaml")
    users_path = os.path.join(tmp, "vigil.users.yaml")
    rec = os.path.join(tmp, "rec")
    # Written as a person would (a JSON string is a double-quoted YAML one).
    with open(cfg_path, "w") as f:
        f.write("# a comment of my own\n"
                "cameras: []\n"
                "record:\n"
                "  path: %s\n"
                "  segment: 60\n"
                "  keep: 3\n"
                "  allow_rootfs: yes\n"
                "  chunk_mb: 4\n"
                "  pool_mb: 16\n"
                "api:\n"
                "  listen: 127.0.0.1:%d\n"
                "  auth: on\n"
                "  user: root\n"
                "  shadow: %s\n"
                "  users: %s\n" % (json.dumps(rec), api_port, json.dumps(shadow), json.dumps(users_path)))

    def file_config():
        """The file as vigild reads it, through vigild -w into JSON."""
        out = os.path.join(tmp, "check.json")
        subprocess.run([vigild, "-f", cfg_path, "-w", out], check=True,
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        with open(out) as f:
            return json.load(f)

    srv = subprocess.Popen([sys.executable, os.path.join(HERE, "netip_server.py"), clip,
                            "--port", str(cam_port), "--user", CAM_USER, "--password", CAM_PASS],
                           stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    log_path = os.path.join(tmp, "vigild.log")
    log = open(log_path, "w")
    # an NVR whose decoders and analytics share 300 MB of video memory
    # (hal_generic.c: an NT98332's decoder figures)
    vd = subprocess.Popen([vigild, "-f", cfg_path, "-t", "90"], stdout=log, stderr=subprocess.STDOUT,
                          env=dict(os.environ, VIGIL_NVR_BUDGET="300", VIGIL_GENERIC_OUTPUTS="1920x1080@60,1280x720@60"))
    ws = None
    try:
        ok = wait_for(lambda: "api: listening" in open(log_path).read(), 30)
        if not check(ok, "vigild serves the API"):
            sys.exit(1)                 # a plain return would count as passed

        api = Api(api_port)
        # ---- authentication
        st, hdr, _ = Api(api_port, user=None).call("GET", "/api/v1/status")
        check(st == 401 and hdr.get("WWW-Authenticate", "").startswith("Basic"),
              "no credentials: 401 with WWW-Authenticate (%s)" % st)
        t0 = time.time()
        st, _, _ = Api(api_port, password="wrong").call("GET", "/api/v1/status")
        check(st == 401 and time.time() - t0 >= 0.9, "wrong password: 401, answered late (%s)" % st)
        st, _, _ = Api(api_port, user="nobody").call("GET", "/api/v1/status")
        check(st == 401, "other account: 401 (%s)" % st)
        st, _, me = Api(api_port, user="admin").json("GET", "/api/v1/me")
        check(st == 200 and me["user"] == "admin" and len(me["permissions"]) == 11,
              "admin is root's other name while no user admin exists (%s)" % st)

        # ---- the three documents
        st, hdr, status = api.json("GET", "/api/v1/status")
        check(st == 200 and hdr.get("Content-Type") == "application/json", "status: 200 JSON")
        check(status and status["platform"]["name"] == "generic" and status["channels"] == [],
              "status: generic platform, no channels")
        st, _, al = api.json("GET", "/api/v1/alarms?recent=0")
        check(st == 200 and {"key": "disk_full", "label": "Disk full"} in al.get("sources", []),
              "alarms: every source with its name (%s)" % len(al.get("sources", [])))
        st, _, bz = api.json("POST", "/api/v1/alarms/buzzer_test", {})
        check(st in (200, 409), "alarms/buzzer_test: sounded, or no buzzer here (%s %s)" % (st, bz))
        check(al.get("outputs") == 0, "alarms: the recorder's alarm outputs (none on generic: %s)" % al.get("outputs"))
        st, _, cp = api.json("GET", "/api/v1/alarms/caps")
        check(st == 200 and cp == {"channels": []}, "alarms/caps: no camera, nothing known (%s %s)" % (st, cp))
        st, _, cp = api.json("GET", "/api/v1/alarms/caps?channel=1")
        check(st == 200 and len(cp["channels"]) == 1 and cp["channels"][0]["state"] == "none" and
              cp["channels"][0]["channel"] == 1 and cp["channels"][0]["outputs"] == -1,
              "alarms/caps?channel=1: nothing to ask (%s)" % (cp,))
        st, _, _ = api.json("GET", "/api/v1/alarms/caps?channel=0")
        check(st == 400, "alarms/caps: channel 0 refused (%s)" % st)
        st, _, cp = api.json("POST", "/api/v1/alarms/caps", {"channel": 1})
        check(st == 202 and cp == {"asked": True}, "alarms/caps: ask again (%s %s)" % (st, cp))
        st, _, _ = api.json("POST", "/api/v1/alarms/caps", {"channel": "x"})
        check(st == 400, "alarms/caps: a bad channel refused (%s)" % st)
        st, _, ps = api.json("GET", "/api/v1/network/ports")
        check(st == 200 and set(ps) == {"web", "api", "onvif", "rtsp", "netip"} and ps["api"]["listening"] is True and ps["api"]["listen"],
              "network/ports: each server's listening, the API's on (%s)" % (ps.get("api") if st == 200 else st))
        st, _, dk = api.json("GET", "/api/v1/disks")
        check(st == 200 and all("health" in x for x in dk.get("disks", []) if not x.get("partition")),
              "disks: each whole disk's cached SMART verdict, or null (%s)" % [x.get("health") for x in dk.get("disks", [])][:4])
        # Channels' Preview and Diag (cam_tools.c)
        st, _, pv = api.json("GET", "/api/v1/discovery/preview")
        check(st == 200 and pv.get("state") == "off", "discovery/preview: off (%s %s)" % (st, pv))
        st, _, _ = api.json("POST", "/api/v1/discovery/preview", {})
        check(st == 400, "discovery/preview: no device, 400 (%s)" % st)
        st, _, pv = api.json("POST", "/api/v1/discovery/preview", {"device": "00:11:22:33:44:55", "password": "x"})
        check(st == 409 and "no longer" in pv.get("error", ""), "discovery/preview: a device not found, 409 (%s %s)" % (st, pv))
        st, _, _ = api.call("GET", "/api/v1/discovery/preview.jpg")
        check(st == 404, "discovery/preview.jpg: none yet, 404 (%s)" % st)
        st, _, dg = api.json("POST", "/api/v1/channels/1/diag", {})
        check(st == 409 and "no camera" in dg.get("error", ""), "channels/1/diag: no camera, 409 (%s %s)" % (st, dg))
        st, _, dg = api.json("GET", "/api/v1/channels/1/diag")
        check(st == 200 and dg.get("running") is False and isinstance(dg.get("rtt_ms"), list), "channels/1/diag: not probing (%s)" % dg)
        # Operation -> Status's samples (status_json.c), headless too
        stats = wait_for(lambda: (lambda r: r[2] if r[0] == 200 else None)(api.json("GET", "/api/v1/system/stats")), 8)
        check(stats and stats["interval_ms"] == 2000 and stats["memory"]["total"] > 0 and
              isinstance(stats["cpu"]["load_hist"], list) and isinstance(stats["disks"], list),
              "system/stats: the Status page's samples (%s)" % (sorted(stats) if stats else None))
        st, _, cfg = api.json("GET", "/api/v1/config")
        check(st == 200 and cfg["version"] == 2 and cfg["record"]["path"] == rec and
              cfg["record"]["allow_rootfs"] is True and cfg["api"]["auth"] is True,
              "config: as in the YAML file")
        st, _, schema = api.json("GET", "/api/v1/schema")
        secs = {s["key"]: s for s in schema["sections"]} if st == 200 else {}
        seg = [f for f in secs.get("record", {}).get("fields", []) if f["key"] == "segment"]
        check(set(secs) == {"mode", "cameras", "record", "record_targets", "record_groups", "snapshot", "schedule", "quota",
                              "nas", "ddns", "upnp", "smtp", "telegram", "hooks", "samples",
                              "alarm", "alarm_rules", "alarm_actions", "time", "reboot", "watchdog", "ui", "display", "live", "ai_feed", "views", "api", "web", "zero_channel",
                              "discovery", "onvif_server",
                              "qos", "lldp", "rtsp_server", "netip_server", "network", "ip_aliases", "p2p", "plugins", "rtmp_push", "models"} and seg and seg[0]["min"] == 10 and
              seg[0]["max"] == 3600 and seg[0]["live"], "schema: sections and limits")
        uif = [f for f in secs.get("display", {}).get("fields", []) if f["key"] == "ui_format"]
        check(uif and uif[0]["default"] == "argb8888" and uif[0].get("values") == ["argb8888", "argb1555"] and
              uif[0]["live"] is False, "schema: display.ui_format (%s)" % uif)
        imp = [f for f in secs.get("record", {}).get("fields", []) if f["key"] == "images_pct"]
        aip = [f for f in secs.get("cameras", {}).get("fields", []) if f["key"] == "ai_push"]
        check(imp and imp[0]["default"] == 1 and imp[0]["max"] == 20 and aip and aip[0]["default"] == "auto",
              "schema: record.images_pct and cameras[].ai_push")
        # The event images (no camera here sends any): the share is there,
        # empty; a detection that is not there is 404.
        ok = wait_for(lambda: api.json("GET", "/api/v1/record/status")[2].get("images", {}).get("ready"), 10)
        st, _, rs = api.json("GET", "/api/v1/record/status")
        im = rs.get("images", {}) if st == 200 else {}
        check(ok and im.get("percent") == 1 and im.get("detections") == 0 and im.get("path", "").endswith("vigil-images"),
              "record/status: the images share, empty: %s" % im)
        # The estimated depth: the recorded channels, the groups.
        st, _, dp = api.json("GET", "/api/v1/record/depth")
        check(st == 200 and "block" not in dp and isinstance(dp.get("cameras"), list) and
              isinstance(dp.get("groups"), list) and len(dp["groups"]) >= 1 and "gb_per_day" in dp,
              "record/depth: %s %s" % (st, dp))
        # The segments (record.block): the 60-minute default, the query's answer.
        blk = [f for f in secs.get("record", {}).get("fields", []) if f["key"] in ("block", "block_min", "block_mb")]
        check(len(blk) == 3 and blk[0]["default"] == "time" and blk[1]["default"] == 60 and blk[1]["max"] == 120 and
              blk[2]["default"] == 1024, "schema: record.block, block_min, block_mb (%s)" % blk)
        st, _, sg = api.json("GET", "/api/v1/record/segments?camera=1&from=%d&to=%d" % (time.time() - 3600, time.time()))
        check(st == 200 and isinstance(sg.get("segments"), list) and sg.get("camera") == 1 and
              all(set(x) >= {"from", "to", "bytes", "kind", "events"} for x in sg["segments"]),
              "record/segments: %s %s" % (st, sg))
        st, _, _ = api.json("GET", "/api/v1/record/segments?camera=1")
        check(st == 400, "record/segments without a range: 400 (%s)" % st)
        st, _, doc = api.json("GET", "/api/v1/ai/images?from=%d&to=%d" % (time.time() - 60, time.time() + 5))
        check(st == 200 and doc == {"images": [], "total": 0}, "ai/images: none (%s %s)" % (st, doc))
        st, _, _ = api.json("GET", "/api/v1/ai/images/20261129000001/image")
        check(st == 404, "ai/images/<id>/image: 404 for none (%s)" % st)
        # the heatmap: kind left out is "all" (the documented default), a wrong one 400
        hm_q = "/api/v1/ai/heatmap?camera=1&from=%d&to=%d" % (time.time() - 3600, time.time())
        st, _, hm = api.json("GET", hm_q)
        check(st == 200 and hm.get("kind") == "all" and len(hm.get("cells", [])) == hm.get("w", 0) * hm.get("h", 0),
              "ai/heatmap without kind: all (%s %s)" % (st, hm.get("kind") if isinstance(hm, dict) else hm))
        st, _, hm = api.json("GET", hm_q + "&kind=")
        check(st == 200 and hm.get("kind") == "all", "ai/heatmap with an empty kind: all (%s)" % st)
        st, _, _ = api.json("GET", hm_q + "&kind=cats")
        check(st == 400, "ai/heatmap with an unknown kind: 400 (%s)" % st)
        # the recorder's own detection: none on this platform (no engine), its figures still there
        st, _, rd = api.json("GET", "/api/v1/ai/recorder")
        check(st == 200 and rd.get("kinds") == [] and rd.get("classes") == [] and rd.get("channels") == [] and "actual_pct" in rd and
              "room_normal" in rd, "ai/recorder: no engine here (%s %s)" % (st, rd))
        st, _, _ = api.json("POST", "/api/v1/ai/recorder", {})
        check(st == 405, "ai/recorder: GET only (%s)" % st)
        st, _, _ = api.json("GET", "/api/v1/nothing")
        check(st == 404, "unknown endpoint: 404")
        st, hdr, _ = api.json("DELETE", "/api/v1/config")
        check(st == 405 and "PUT" in hdr.get("Allow", ""), "DELETE config: 405 with Allow")
        st, _, _ = api.json("PUT", "/api/v1/config/nope", {})
        check(st == 404, "unknown section: 404")

        # ---- QoS: a section like the others, 0..63
        st, _, q = api.json("GET", "/api/v1/config/qos")
        check(st == 200 and q == {"type": "off", "video": 34, "management": 16, "camera": 34, "alarm": 18},
              "qos: off by default (%s %s)" % (st, q))
        st, _, err = api.json("PUT", "/api/v1/config/qos", {"type": "custom", "video": 64})
        check(st == 400 and err["errors"][0]["path"] == "qos.video", "qos: DSCP 64 refused (%s)" % st)
        st, _, _ = api.json("PUT", "/api/v1/config/qos", {"type": "custom", "video": 46, "camera": 26})
        st2, _, q = api.json("GET", "/api/v1/config/qos")
        check(st == 200 and q["type"] == "custom" and q["video"] == 46 and q["camera"] == 26 and q["alarm"] == 18,
              "qos: custom saved (%s %s)" % (st, q))
        st, _, _ = api.json("PUT", "/api/v1/config/qos", {"type": "off"})
        check(st == 200, "qos: back off (%s)" % st)

        # ---- management: on a host vigild does not manage, it shows and refuses
        st, _, eth = api.json("GET", "/api/v1/network/ethernet")
        check(st == 200 and eth["managed"] is False and "config" in eth and "status" in eth and
              eth["pending"] is None, "ethernet: shown, not managed (%s)" % st)
        st, _, err = api.json("PUT", "/api/v1/network/ethernet", {"dhcp": False, "address": "10.0.0.2",
                                                                  "netmask": "255.255.255.0"})
        check(st == 409 and "does not manage" in err["error"], "ethernet: PUT refused here (%s)" % st)
        st, _, _ = api.json("POST", "/api/v1/network/ethernet/confirm")
        check(st == 409, "confirm without a change: 409 (%s)" % st)
        check(isinstance(eth["speeds"], list) and "speed" in eth["config"], "ethernet: the speeds the port has (%s)" % eth["speeds"])
        st, _, vl = api.json("GET", "/api/v1/network/interfaces")
        check(st == 200 and vl["managed"] is False and isinstance(vl["vlans_supported"], bool) and vl["vlans_max"] == 8 and
              vl["pending"] is None and vl["interfaces"][0]["interface"] == "eth0" and vl["interfaces"][0]["kind"] == "ethernet" and
              "config" in vl["interfaces"][0] and "status" in vl["interfaces"][0], "interfaces: eth0 first (%s %s)" % (st, vl))
        st, _, err = api.json("PUT", "/api/v1/network/interfaces/eth0.10", {"address": "10.0.10.2"})
        check(st == 409, "vlans: PUT refused here (%s)" % st)
        st, _, _ = api.json("PUT", "/api/v1/network/interfaces/eth0.ten", {"dhcp": True})
        st2, _, _ = api.json("DELETE", "/api/v1/network/interfaces/eth0")
        check(st == 404 and st2 == 409, "interfaces: not a number 404, a port not removed 409 (%s %s)" % (st, st2))
        check(eth["status"].get("addresses", "missing") is None, "ethernet: no addresses read here")
        # aliases and VNIC: settings of vigil.yaml, applied only where vigild manages the network
        st, _, al = api.json("GET", "/api/v1/network/aliases")
        check(st == 200 and al["managed"] is False and al["vnic"] is False and al["aliases"] == [] and
              al["addresses"] is None, "aliases: none, VNIC off, nothing read here (%s %s)" % (st, al))
        st, _, err = api.json("PUT", "/api/v1/network/aliases", {"vnic": True,
                                                                 "aliases": [{"address": "192.168.1.250/24"}]})
        check(st == 409 and "does not manage" in err["error"], "aliases: PUT refused here (%s)" % st)
        st, _, err = api.json("PUT", "/api/v1/network/aliases", {"aliases": {"address": "192.168.1.250/24"}})
        check(st == 400 and err["errors"][0]["path"] == "aliases", "aliases: not a list, 400 (%s)" % st)
        st, _, err = api.json("PUT", "/api/v1/config/ip_aliases", [{"address": "192.168.1.250/24"},
                                                                    {"interface": "wlan0",
                                                                     "address": "192.168.1.250/16"}])
        check(st == 400 and err["errors"][0]["path"] == "ip_aliases[1].address" and
              "listed already" in err["errors"][0]["message"], "ip_aliases: a duplicate refused (%s)" % err)
        st, _, err = api.json("PUT", "/api/v1/config/ip_aliases", [{"address": "192.168.1.0/24"}])
        check(st == 400 and "subnet's own" in err["errors"][0]["message"], "ip_aliases: the subnet's own address")
        st, _, _ = api.json("PUT", "/api/v1/config/ip_aliases", [{"address": "192.168.1.250/24"}])
        st2, _, al = api.json("GET", "/api/v1/network/aliases")
        check(st == 200 and al["aliases"] == [{"interface": "eth0", "address": "192.168.1.250/24", "auto": False,
                                               "applied": False}], "ip_aliases saved, not applied here (%s)" % al)
        st, _, _ = api.json("PUT", "/api/v1/config/ip_aliases", [])
        check(st == 200 and file_config()["ip_aliases"] == [], "ip_aliases: emptied again")
        st, _, z = api.json("GET", "/api/v1/system/zones")
        check(st == 200 and {"name": "Europe/Berlin", "tz": "CET-1CEST,M3.5.0,M10.5.0/3"} in z, "zones")
        st, _, t = api.json("GET", "/api/v1/system/time")
        check(st == 200 and "ntp" in t and t["ntp"]["enabled"] is True and isinstance(t["time"], (int, float)),
              "time (%s)" % st)
        st, _, _ = api.json("PUT", "/api/v1/system/time", {"zone": "Europe/Berlin"})
        check(st == 409, "time zone: refused here (%s)" % st)
        # not a system vigild manages (the host): no reboot, and only POST
        st, _, _ = api.json("POST", "/api/v1/system/reboot", {})
        check(st == 409, "reboot: refused on a system vigild does not manage (%s)" % st)
        st, _, _ = api.json("GET", "/api/v1/system/shutdown")
        check(st == 405, "shutdown: POST only (%s)" % st)
        st, _, h = api.json("GET", "/api/v1/system/hostname")
        st2, _, status2 = api.json("GET", "/api/v1/status")
        check(st == 200 and h["hostname"] and status2["hostname"] == h["hostname"], "hostname, also in status")
        st, _, d = api.json("GET", "/api/v1/disks")
        check(st == 200 and isinstance(d["disks"], list) and isinstance(d["formats"], list), "disks (%s)" % st)
        st, _, _ = api.json("POST", "/api/v1/disks/sda/format", {"fs": "vfat", "confirm": "sda"})
        check(st == 409, "format: refused here (%s)" % st)
        # Disk maintenance: nothing is read from or written to this host's disks.
        st, _, _ = api.json("GET", "/api/v1/disks/sda/smart")
        check(st == 409, "SMART: refused here (%s)" % st)
        st, _, _ = api.json("POST", "/api/v1/disks/sda/selftest", {"type": "short"})
        check(st == 409, "self-test: refused here (%s)" % st)
        st, _, err = api.json("POST", "/api/v1/disks/sda/selftest", {"type": "long"})
        check(st == 400 and err["errors"][0]["path"] == "type", "self-test: an unknown type (%s)" % st)
        st, _, sc = api.json("GET", "/api/v1/storage/scan")
        check(st == 200 and sc == {"state": "idle"}, "scan: idle (%s)" % sc)
        st, _, _ = api.json("POST", "/api/v1/storage/scan", {"disk": "sda", "mode": "read"})
        check(st == 409, "scan: refused here (%s)" % st)
        st, _, err = api.json("POST", "/api/v1/storage/scan", {"disk": "sda", "mode": "erase"})
        check(st == 400 and err["errors"][0]["path"] == "mode", "scan: an unknown mode (%s)" % st)
        st, _, _ = api.json("POST", "/api/v1/storage/scan/stop", {})
        check(st == 409, "scan: nothing to stop (%s)" % st)
        st, _, err = api.json("GET", "/api/v1/storage/scan/impact?disk=nosuchdisk")
        check(st == 400 and err["errors"][0]["path"] == "disk", "scan impact: no such disk (%s)" % st)
        # ---- backup: the requests checked; the jobs themselves need recordings
        st, _, d = api.json("GET", "/api/v1/backup/destinations")
        check(st == 200 and isinstance(d["destinations"], list), "backup: destinations (%s)" % st)
        st, _, d = api.json("GET", "/api/v1/backup/jobs")
        check(st == 200 and d == {"jobs": []}, "backup: no jobs (%s %s)" % (st, d))
        usb = os.path.join(tmp, "usb")
        os.mkdir(usb)
        st, _, err = api.json("POST", "/api/v1/backup/jobs", {"cameras": [1], "from": 1795874400, "to": 1795874700})
        check(st == 400 and err["errors"][0]["path"] == "dest", "backup: a destination needed (%s)" % st)
        st, _, err = api.json("POST", "/api/v1/backup/jobs", {"cameras": [37], "from": 1, "to": 2, "dest": usb})
        check(st == 400 and err["errors"][0]["path"] == "cameras", "backup: camera 37 (%s)" % st)
        st, _, err = api.json("POST", "/api/v1/backup/jobs",
                              {"cameras": "all", "from": 2, "to": 2, "dest": usb, "gaps": "keep"})
        check(st == 400 and err["errors"][0]["path"] == "to", "backup: an empty range (%s)" % st)
        st, _, err = api.json("POST", "/api/v1/backup/jobs",
                              {"spans": [{"camera": 1, "from": 1, "to": 2}], "dest": usb, "gaps": "glue"})
        check(st == 400 and err["errors"][0]["path"] == "gaps", "backup: gaps keep/remove/split (%s)" % st)
        st, _, err = api.json("POST", "/api/v1/backup/jobs",
                              {"cameras": [1], "from": 1, "to": 2, "dest": usb, "events": ["meteor"]})
        check(st == 400 and err["errors"][0]["path"] == "events", "backup: an unknown event type (%s)" % st)
        for tl in ({}, {"speed": 0.5}, {"length": 0}, {"speed": 60, "hours": "9-10"}):
            st, _, err = api.json("POST", "/api/v1/backup/jobs", {"cameras": [1], "from": 1, "to": 2, "dest": usb, "timelapse": tl})
            check(st == 400 and err["errors"][0]["path"] == "timelapse", "backup: a bad time-lapse %s (%s)" % (tl, st))
        st, _, err = api.json("POST", "/api/v1/backup/jobs", {"cameras": [1], "from": 1, "to": 2, "dest": "/nope"})
        check(st == 400 and "no such directory" in err["error"], "backup: no such directory (%s)" % st)
        st, _, _ = api.json("GET", "/api/v1/backup/jobs/99")
        check(st == 404, "backup: no such job (%s)" % st)
        st, _, _ = api.json("PUT", "/api/v1/backup/jobs")
        check(st == 405, "backup: PUT jobs 405 (%s)" % st)
        st, _, _ = api.json("POST", "/api/v1/backup/destinations/nas/eject", {})
        check(st == 400, "backup: a share is not ejected (%s)" % st)
        st, _, sv = api.json("GET", "/api/v1/network/services")
        check(st == 200 and sv["upnp"]["active"] is False and sv["p2p"]["available"] is False,
              "services: UPnP not active, no P2P")
        st, _, n = api.json("GET", "/api/v1/storage/nas")
        check(st == 200 and n["mount"] == "/mnt/nas" and set(n["support"]) == {"smb", "nfs3", "nfs4", "ftp"} and
              n["support"]["ftp"]["ok"] is True and
              n["shares"] == [] and n["max"] == 8, "network storage: none yet (%s)" % st)
        # ---- network storage: the shares, one at a time
        st, _, o = api.json("POST", "/api/v1/storage/nas",
                            {"name": "office", "type": "cifs", "server": "10.0.0.5", "share": "video", "guest": True})
        check(st == 201 and o["name"] == "office" and o["type"] == "smb" and o["guest"] is True and
              o["mount"] == "/mnt/nas/office" and o["mounted"] is False and o["password"] == "",
              "nas: an SMB guest share added, cifs read as smb (%s)" % st)
        st, _, _ = api.json("POST", "/api/v1/storage/nas", {"name": "office", "server": "x", "share": "y", "guest": True})
        check(st == 409, "nas: the name is taken (%s)" % st)
        st, _, err = api.json("POST", "/api/v1/storage/nas", {"name": "Bad Name", "server": "x", "share": "y"})
        check(st == 400 and err["errors"][0]["path"] == "name", "nas: a bad name, at its field (%s)" % st)
        st, _, err = api.json("POST", "/api/v1/storage/nas", {"name": "nouser", "server": "x", "share": "y"})
        check(st == 400 and err["errors"][0]["path"] == "user", "nas: SMB needs a user or guest (%s)" % st)
        st, _, o = api.json("POST", "/api/v1/storage/nas",
                            {"name": "lab", "type": "nfs", "server": "10.0.0.6", "share": "/export/nvr"})
        check(st == 201 and o["nfs_version"] == 4 and o["status"]["last"] is None, "nas: an NFS share, version 4 (%s)" % st)
        st, _, o = api.json("PUT", "/api/v1/storage/nas/office", {"guest": False, "user": "nvr", "password": "NasPa55"})
        check(st == 200 and o["user"] == "nvr" and o["password"] == "***" and o["share"] == "video",
              "nas: office updated, its password shown as *** (%s)" % st)
        st, _, o = api.json("PUT", "/api/v1/storage/nas/office", {"name": "office2", "password": "***"})
        check(st == 200 and o["name"] == "office2" and o["mount"] == "/mnt/nas/office2", "nas: renamed (%s)" % st)
        st, _, _ = api.json("GET", "/api/v1/storage/nas/office")
        check(st == 404, "nas: the old name is gone (%s)" % st)
        st, _, o = api.json("GET", "/api/v1/storage/nas/office2")
        check(st == 200 and o["password"] == "***", "nas: one share (%s)" % st)
        if vigil_secret.HAVE:
            fc = file_config()
            key = vigil_secret.read_key(os.path.join(tmp, "vigil.key"))
            check([x["name"] for x in fc["nas"]] == ["office2", "lab"] and
                  vigil_secret.open_value(key, "config:nas[0].password", fc["nas"][0]["password"]) == "NasPa55",
                  "nas: the password kept through the rename, sealed")
        st, _, _ = api.json("DELETE", "/api/v1/storage/nas/office2")
        st2, _, n = api.json("GET", "/api/v1/storage/nas")
        check(st == 200 and [x["name"] for x in n["shares"]] == ["lab"], "nas: office2 removed (%s)" % st)
        st, _, _ = api.json("DELETE", "/api/v1/storage/nas/office2")
        check(st == 404, "nas: no such share (%s)" % st)
        st, _, _ = api.json("POST", "/api/v1/storage/nas/test", {"name": "x", "type": "nfs", "server": "10.0.0.7",
                                                                  "share": "/e"})
        check(st == 409, "nas: a test of a share not saved, not on a system vigild manages (%s)" % st)
        st, _, err = api.json("POST", "/api/v1/storage/nas/test", {"name": "x", "type": "afp"})
        check(st == 400 and err["errors"][0]["path"] == "type", "nas: a test of an invalid share (%s)" % st)
        # An FTP share: not mounted, its uploads' state instead; what it
        # takes per channel and kind of event, video and snapshots apart.
        st, _, o = api.json("POST", "/api/v1/storage/nas",
                            {"name": "cloud", "type": "ftp", "server": "10.0.0.8", "path": "/nvr", "user": "up",
                             "password": "FtpPa55", "video_cameras": "1,3", "video_events": "continuous,motion"})
        check(st == 201 and o["type"] == "ftp" and o["port"] == 21 and o["password"] == "***" and
              o["video_cameras"] == "1,3" and o["video_events"] == "continuous,motion" and
              o["snapshot_cameras"] == "all" and o["snapshot_events"] == "continuous,motion,alarm,ai,pos" and
              "upload_events" not in o and "mount" not in o and
              o["upload"]["done"] == 0 and o["upload"]["queued"] == 0 and o["upload"]["connected"] is False,
              "nas: an FTP share, port 21, its uploads' state (%s %s)" % (st, o))
        # The older upload_events (deprecated): off is no channel's video.
        st, _, o = api.json("PUT", "/api/v1/storage/nas/cloud", {"upload_events": False})
        check(st == 200 and o["video_cameras"] == "" and o["video_events"] == "motion,ai" and
              o["snapshot_cameras"] == "all" and "upload_events" not in o,
              "nas: upload_events false read as no channel's video (%s %s)" % (st, o))
        st, _, err = api.json("PUT", "/api/v1/storage/nas/cloud", {"snapshot_events": "motion,people"})
        check(st == 400 and err["errors"][0]["path"] == "snapshot_events",
              "nas: a kind of event that is none refused (%s)" % st)
        st, _, err = api.json("POST", "/api/v1/storage/nas", {"name": "anon", "type": "ftp", "server": "x"})
        check(st == 400 and err["errors"][0]["path"] == "user", "nas: FTP needs a user or anonymous (%s)" % st)
        st, _, o = api.json("POST", "/api/v1/storage/nas", {"name": "anon", "type": "ftp", "server": "x",
                                                            "anonymous": True})
        check(st == 201, "nas: an anonymous FTP share, no share needed (%s)" % st)
        for name in ("cloud", "anon"):
            api.json("DELETE", "/api/v1/storage/nas/" + name)
        st, _, _ = api.json("DELETE", "/api/v1/storage/nas/lab")
        st, _, _ = api.json("GET", "/api/v1/jobs/999")
        check(st == 404, "unknown job: 404")
        # vigild runs on this machine as it is: with no Wi-Fi interface (a CI
        # runner) the scan is refused; with one (a laptop) it is tried, and
        # an unprivileged iw fails, said (vigil's own test: sys_net.c).
        # (A container may have no /sys/class/net at all: no interface, then.)
        nets = os.listdir("/sys/class/net") if os.path.isdir("/sys/class/net") else []
        wifi = sorted(i for i in nets
                      if os.path.exists("/sys/class/net/%s/wireless" % i) or
                      os.path.exists("/sys/class/net/%s/phy80211" % i))
        st, _, err = api.json("GET", "/api/v1/network/wifi/scan")
        if not wifi:
            check(st == 409, "Wi-Fi scan without an adapter: 409 (%s)" % st)
        else:
            check(st == 200 or (st == 501 and (err or {}).get("error")),
                  "Wi-Fi scan on this machine's %s: the networks or why not (%s %s)" % (wifi[0], st, err))
        st, _, j = api.json("POST", "/api/v1/network/smtp/test")
        check(st == 202 and j["job"] > 0, "test mail: a job (%s)" % st)
        st, _, job = api.json("GET", "/api/v1/jobs/%d" % j["job"])
        check(st == 200 and job["kind"] == "smtp-test" and job["state"] in ("queued", "running", "failed", "done"),
              "the job (%s)" % job)

        # ---- P2P: the Camex networks, one at a time
        st, _, pp = api.json("GET", "/api/v1/network/p2p")
        check(st == 200 and pp["networks"] == [] and pp["max"] == 8 and isinstance(pp["available"], bool) and
              pp["managed"] is False, "p2p: none yet (%s)" % st)
        st, _, o = api.json("POST", "/api/v1/network/p2p",
                            {"name": "office", "server": "vpn.example.org", "network": "north site cameras 42"})
        check(st == 201 and o["name"] == "office" and o["network"] == "***" and o["port"] == 5800 and
              o["enabled"] is True and o["status"]["state"] in ("unavailable", "connecting") and
              o["status"]["peers"] == [], "p2p: added, the network shown as *** (%s %s)" % (st, o))
        st, _, _ = api.json("POST", "/api/v1/network/p2p", {"name": "office", "server": "x", "network": "y"})
        check(st == 409, "p2p: the name is taken (%s)" % st)
        st, _, err = api.json("POST", "/api/v1/network/p2p", {"name": "lab", "server": "vpn.example.org"})
        check(st == 400 and err["errors"][0]["path"] == "network", "p2p: a network is needed, at its field (%s)" % st)
        st, _, err = api.json("POST", "/api/v1/network/p2p",
                              {"name": "lab", "server": "h", "network": "n", "options": "--mode=server"})
        check(st == 400 and err["errors"][0]["path"] == "options", "p2p: an option not passed on (%s)" % st)
        st, _, err = api.json("POST", "/api/v1/network/p2p", {"name": "lab", "server": "h", "network": "***"})
        check(st == 400 and err["errors"][0]["path"] == "network", "p2p: *** for a new one (%s)" % st)
        st, _, o = api.json("PUT", "/api/v1/network/p2p/office",
                            {"name": "head office", "network": "***", "port": 5801, "client_id": "nvr-hall",
                             "options": "--mtu 1280", "status": {"state": "ignored"}})
        check(st == 200 and o["name"] == "head office" and o["port"] == 5801 and o["client_id"] == "nvr-hall" and
              o["network"] == "***" and o["options"] == "--mtu 1280", "p2p: renamed and changed (%s %s)" % (st, o))
        st, _, _ = api.json("GET", "/api/v1/network/p2p/office")
        check(st == 404, "p2p: the old name is gone (%s)" % st)
        st, _, o = api.json("GET", "/api/v1/network/p2p/head%20office")
        check(st == 200 and o["status"]["state"] in ("unavailable", "connecting"), "p2p: one, by its name (%s)" % st)
        st, _, o = api.json("POST", "/api/v1/network/p2p",
                            {"name": "lab", "server": "10.0.0.9", "network": "lab network", "enabled": False})
        check(st == 201 and o["status"]["state"] == "off", "p2p: a disabled one is off (%s)" % st)
        if vigil_secret.HAVE:
            fc = file_config()
            key = vigil_secret.read_key(os.path.join(tmp, "vigil.key"))
            check([x["name"] for x in fc["p2p"]] == ["head office", "lab"] and
                  vigil_secret.open_value(key, "config:p2p[0].network", fc["p2p"][0]["network"]) ==
                  "north site cameras 42" and "north site" not in open(cfg_path).read(),
                  "p2p: the network's name kept through the rename, sealed in the file")
        st, _, _ = api.json("DELETE", "/api/v1/network/p2p/head%20office")
        st2, _, pp = api.json("GET", "/api/v1/network/p2p")
        check(st == 200 and [x["name"] for x in pp["networks"]] == ["lab"], "p2p: removed (%s)" % st)
        st, _, _ = api.json("DELETE", "/api/v1/network/p2p/head%20office")
        check(st == 404, "p2p: no such network (%s)" % st)
        st, _, _ = api.json("DELETE", "/api/v1/network/p2p/lab")

        # ---- WebSocket
        bad = WebSocket(api_port, "Basic " + base64.b64encode(b"root:nope").decode())
        check(bad.status == 401, "WebSocket with a wrong password: 401 (%s)" % bad.status)
        bad.sock.close()
        cross = WebSocket(api_port, api.auth, origin="http://evil.example")
        check(cross.status != 101, "WebSocket from a page elsewhere (Origin): refused (%s)" % cross.status)
        cross.sock.close()
        ws = WebSocket(api_port, api.auth, origin="http://127.0.0.1:%d" % api_port)
        check(ws.status == 101, "WebSocket (same Origin): 101 Switching Protocols")
        check(wait_for(lambda: ws.find(lambda m: m["type"] == "status"), 3),
              "WebSocket: a status right away")

        # ---- add a camera: its fields, the password any characters
        cam = {"protocol": "netip", "host": "127.0.0.1", "port": cam_port, "user": CAM_USER, "password": CAM_PASS,
               "name": "Emulator"}
        st, _, body = api.json("PUT", "/api/v1/config/cameras", [cam])
        check(st == 200 and body[0]["password"] == "***" and body[0]["host"] == "127.0.0.1" and
              body[0]["port"] == cam_port and body[0]["protocol"] == "netip" and "url" not in body[0],
              "PUT a camera: 200, its fields, password redacted in the answer (%s)" % body)
        # Channels' Edit window: the name only, everything else kept (disc_edit_camera)
        st, _, ej = api.json("POST", "/api/v1/channels/1/edit", {"manual": None, "name": "Edited"})
        rs = (ej or {}).get("results") or [{}]
        cam1 = (api.json("GET", "/api/v1/config/cameras")[2] or [{}])[0]
        check(st in (200, 202) and rs[0].get("ok") is not False and cam1.get("name") == "Edited" and cam1.get("password") == "***" and
              cam1.get("protocol") == "netip", "channels/1/edit: renamed, the rest kept (%s %s %s)" % (st, rs, cam1.get("name")))
        api.json("POST", "/api/v1/channels/1/edit", {"manual": None, "name": "Emulator"})
        # A new address, the password "***": the channel's camera keeps its
        # stored password there (the emulator logs in only with it).
        st, _, ej = api.json("POST", "/api/v1/channels/1/edit",
                             {"manual": {"protocol": "netip", "address": "localhost", "port": cam_port, "user": CAM_USER,
                                         "password": "***", "stored": 1}, "name": "Emulator"})
        rs = (ej or {}).get("results") or [{}]

        def live_at(host):
            s, _, d = api.json("GET", "/api/v1/status")
            return s == 200 and d["channels"] and d["channels"][0]["host"] == host and d["channels"][0]["live"]
        check(st in (200, 202) and rs[0].get("ok") is not False and
              (api.json("GET", "/api/v1/config/cameras")[2] or [{}])[0].get("host") == "localhost" and
              wait_for(lambda: live_at("localhost"), 20, 0.5),
              "channels/1/edit: a new address with ***, live there with the stored password (%s %s)" % (st, rs))
        # And through PUT /config/cameras: another address, "***" kept.
        c1 = (api.json("GET", "/api/v1/config/cameras")[2] or [{}])[0]
        c1["host"] = "127.0.0.1"
        st, _, body = api.json("PUT", "/api/v1/config/cameras", [c1])
        check(st == 200 and body[0]["host"] == "127.0.0.1" and body[0]["password"] == "***" and
              wait_for(lambda: live_at("127.0.0.1"), 20, 0.5),
              "PUT /config/cameras: a new host with ***, live there with the stored password (%s)" % st)
        # The edit's password left out: kept too.
        st, _, ej = api.json("POST", "/api/v1/channels/1/edit",
                             {"manual": {"protocol": "netip", "address": "127.0.0.1", "port": cam_port, "user": CAM_USER},
                              "name": "Emulator"})
        rs = (ej or {}).get("results") or [{}]
        check(st in (200, 202) and rs[0].get("ok") is not False and
              (api.json("GET", "/api/v1/config/cameras")[2] or [{}])[0].get("password") == "***",
              "channels/1/edit without a password: kept (%s %s)" % (st, rs))
        # An Edit window's Test of a new address uses the stored password,
        # as its Save does: a simple edit never asks for it again.
        st, _, tj = api.json("POST", "/api/v1/devices/test",
                             {"protocol": "netip", "address": "localhost", "port": cam_port, "user": CAM_USER,
                              "stored": 1})
        tr = (tj or {}).get("results") or [{}]
        check(st in (200, 202) and tr[0].get("ok") is not False and "type the password" not in (tr[0].get("message") or ""),
              "devices/test at a new address with the stored password: tested with it (%s %s)" % (st, tr))

        def live():
            s, _, d = api.json("GET", "/api/v1/status")
            ch = d["channels"] if s == 200 else []
            # applied: until the edit above is, the camera from before it is live
            return ch and ch[0]["live"] and ch[0]["recording"] and d["config"]["applied"] == d["config"]["generation"] and d
        status = wait_for(live, 20, 0.5)
        if check(status, "the camera comes up live and recording, the edit applied"):
            ch = status["channels"][0]
            check(ch["name"] == "Emulator" and ch["host"] == "127.0.0.1" and ch["codec"] == "H.264" and
                  ch["width"] == 640 and CAM_PASS not in json.dumps(status),
                  "status: name, host, codec, size; no password")
            check(status["platform"]["max_in_kbps"] == 0 and "sub_kbps" in ch, "status: no rated bandwidth here; sub_kbps")
            # the camera's shape from its main stream, here where nothing is
            # decoded too (the web's Live fits a sub-stream at it)
            ar = ch.get("aspect")
            check(status.get("video_aspect") == "stretch" and isinstance(ar, list) and len(ar) == 2 and
                  ar[0] > 0 and ar[0] * ch.get("height", 0) == ar[1] * ch["width"],
                  "status: video_aspect stretch, the camera's shape %s (%sx%s)" % (ar, ch["width"], ch.get("height")))

        def bitrate():
            s, _, d = api.json("GET", "/api/v1/status")
            return s == 200 and d["channels"] and d["channels"][0]["main_kbps"] > 0 and d["channels"][0]["main_kbps"]
        kbps = wait_for(bitrate, 6, 0.5)
        check(kbps, "status: the main stream's bitrate (%s kbit/s)" % kbps)
        check(wait_for(lambda: ws.find(lambda m: m["type"] == "event" and m["data"]["camera"] == 1 and
                                       m["data"]["text"] == "online"), 5),
              "WebSocket: event CAM1 online")
        check(ws.find(lambda m: m["type"] == "event" and m["data"]["camera"] == 0 and
                      m["data"]["text"] == "config applied"), "WebSocket: event config applied")
        check(ws.find(lambda m: m["type"] == "config" and m["data"]["generation"] >= 1),
              "WebSocket: config generation message")
        check(wait_for(lambda: ws.find(lambda m: m["type"] == "status" and m["data"]["channels"] and
                                       m["data"]["channels"][0]["live"]), 3),
              "WebSocket: status with the channel live")

        # ---- redaction and the stored file
        st, _, cfg = api.json("GET", "/api/v1/config")
        check(cfg["cameras"][0]["password"] == "***" and CAM_PASS not in json.dumps(cfg), "GET config: password redacted")
        disk = open(cfg_path).read()
        key_path = os.path.join(tmp, "vigil.key")
        check(CAM_PASS not in disk and '\n    password: "enc:v1:' in disk and (os.stat(cfg_path).st_mode & 0o777) == 0o600
              and (os.stat(key_path).st_mode & 0o777) == 0o600,
              "the file keeps the password sealed, mode 0600; the key beside it, 0600")
        check(disk.startswith("# vigild configuration") and "\ncameras:\n  - protocol: netip\n" in disk and
              "    name: Emulator\n" in disk and "\n  # Segment length (s): " in disk and
              "a comment of my own" not in disk,
              "the file is saved as YAML, with the settings' help as comments")
        if vigil_secret.HAVE:
            key = vigil_secret.read_key(key_path)
            check(vigil_secret.open_value(key, "config:cameras[0].password",
                                          file_config()["cameras"][0]["password"]) == CAM_PASS,
                  "and reads back as saved")
        else:
            print("skip and reads back as saved (no python3-cryptography)")
        gen = status["config"]["generation"] if status else 0
        events_before = len(ws.find(lambda m: m["type"] == "event"))
        restarts_before = len(ws.find(lambda m: m["type"] == "event" and m["data"]["text"] == "restarted"))
        cfg["cameras"][0]["name"] = "Gate"
        st, _, _ = api.json("PUT", "/api/v1/config", cfg)
        check(st == 200, "PUT the redacted config back with a new name: 200")
        disk = open(cfg_path).read()
        check('password: "***"' not in disk and CAM_PASS not in disk and (not vigil_secret.HAVE or vigil_secret.open_value(
              key, "config:cameras[0].password", file_config()["cameras"][0]["password"]) == CAM_PASS),
              "*** kept the stored password")
        renamed = wait_for(lambda: api.json("GET", "/api/v1/status")[2]["channels"][0]["name"] == "Gate", 5)
        check(renamed, "the new name shows in the status")
        time.sleep(1)
        check(len(ws.find(lambda m: m["type"] == "event" and m["data"]["text"] == "restarted")) == restarts_before,
              "a rename does not restart the camera")
        check(len(ws.find(lambda m: m["type"] == "event")) > events_before, "rename applied (event)")
        # The cameras as URLs, as clients sent them before (deprecated):
        # taken, as fields; a URL's "***" is the stored password.
        st, _, cams = api.json("GET", "/api/v1/config/cameras")
        st, _, body = api.json("PUT", "/api/v1/config/cameras",
                               [cams[0], {"url": "netip://admin:***@127.0.0.1:%d/" % cam_port, "name": "Old"}])
        check(st == 400 and any(e["path"] == "cameras[1].password" for e in body.get("errors", [])),
              "a deprecated url with *** of another login: refused (%s)" % body)
        st, _, body = api.json("PUT", "/api/v1/config/cameras",
                               [cams[0], {"url": "netip://op:o!d$pw@127.0.0.9:3456/?ch=2&stream=extra", "name": "Old",
                                          "enabled": False}])
        check(st == 200 and body[1]["protocol"] == "netip" and body[1]["host"] == "127.0.0.9" and
              body[1]["port"] == 3456 and body[1]["user"] == "op" and body[1]["password"] == "***" and
              body[1]["channel"] == 2 and body[1]["stream"] == "sub" and "url" not in body[1] and
              body[0]["password"] == "***", "PUT a deprecated url: as fields (%s)" % body)
        check(not vigil_secret.HAVE or (vigil_secret.open_value(
              key, "config:cameras[1].password", file_config()["cameras"][1]["password"]) == "o!d$pw" and
              vigil_secret.open_value(key, "config:cameras[0].password",
                                      file_config()["cameras"][0]["password"]) == CAM_PASS),
              "the url's password stored as it was written; CAM1's *** kept")
        st, _, _ = api.json("PUT", "/api/v1/config/cameras", [cams[0]])
        check(st == 200, "back to the one camera")
        # Recorder events' switches choose what the recorder looks for, and
        # rec_detect follows them on every write (recdet_sync)
        st, _, rules0 = api.json("GET", "/api/v1/config/alarm_rules")
        st, _, _ = api.json("PUT", "/api/v1/config/alarm_rules", rules0 + [{"source": "rec_vehicle", "camera": 1}])
        cam0 = (api.json("GET", "/api/v1/config/cameras")[2] or [{}])[0]
        check(st == 200 and cam0.get("rec_detect") == "normal", "a kind switched on for CAM1: it looks, normal (%s)"
              % cam0.get("rec_detect"))
        st, _, body = api.json("PUT", "/api/v1/config/cameras", [dict(cam0, rec_ignore="cat,dog")])
        check(st == 400 and any(e["path"] == "cameras[0].rec_ignore" for e in body.get("errors", [])),
              "rec_ignore: never every class of a kind (%s)" % body)
        st, _, body = api.json("PUT", "/api/v1/config/cameras", [dict(cam0, rec_ignore="bus,truck")])
        check(st == 200 and body[0]["rec_ignore"] == "bus,truck", "rec_ignore: buses and trucks left out (%s)" % st)
        st, _, _ = api.json("PUT", "/api/v1/config/alarm_rules", rules0)
        cam0 = (api.json("GET", "/api/v1/config/cameras")[2] or [{}])[0]
        check(st == 200 and cam0.get("rec_detect") == "off", "its last kind off: not looked at (%s)" % cam0.get("rec_detect"))
        # Face, a kind like the others (a second stage on the people found):
        # switched on alone, the camera looks; a rate written alone switches
        # person, vehicle and animal on, not Face
        st, _, _ = api.json("PUT", "/api/v1/config/alarm_rules", rules0 + [{"source": "rec_face", "camera": 1}])
        cam0 = (api.json("GET", "/api/v1/config/cameras")[2] or [{}])[0]
        check(st == 200 and cam0.get("rec_detect") == "normal", "Face switched on for CAM1: it looks, normal (%s %s)"
              % (st, cam0.get("rec_detect")))
        st, _, _ = api.json("PUT", "/api/v1/config/alarm_rules", rules0)
        st, _, _ = api.json("PUT", "/api/v1/config/cameras", [dict(cam0, rec_detect="low")])
        srcs = sorted(r["source"] for r in api.json("GET", "/api/v1/config/alarm_rules")[2]
                      if r["camera"] == 1 and r["enabled"] and r["source"].startswith("rec_"))
        check(st == 200 and srcs == ["rec_animal", "rec_human", "rec_vehicle"],
              "a rate alone: person, vehicle and animal, not Face (%s)" % srcs)
        st, _, _ = api.json("PUT", "/api/v1/config/alarm_rules", rules0)
        cam0 = (api.json("GET", "/api/v1/config/cameras")[2] or [{}])[0]
        st, _, _ = api.json("PUT", "/api/v1/config/cameras", [dict(cam0, rec_detect="off")])
        # Events: a rule of its own for every camera and every kind its
        # pages set (Camera events' 12, Recorder events' 6), sent as the web
        # sends them (only what is not a default): taken whole and read back
        # whole; the file keeps of each only what is not a default
        kinds = ["motion", "human", "face", "vehicle", "line_crossing", "intrusion", "video_loss", "tamper",
                 "alarm_input", "other", "animal", "plate_read", "plate", "rec_human", "rec_vehicle", "rec_animal", "rec_face",
                 "rec_plate", "rec_loiter"]
        many = [{"source": "motion", "camera": 0, "mail": True}]
        for cam in range(1, 17):
            for k in kinds:
                many.append({"source": k, "camera": cam, "enabled": cam % 2 == 0, "record_cameras": "3, 1",
                             "sun": "-" * 48, "hook": "" if cam % 3 else "all", "alarm_out": "2,1" if cam == 5 else "",
                             "camera_out": "1" if cam == 5 else "", "ftp": cam == 5, "tour": "4,2" if cam == 5 else ""})
        st, _, body = api.json("PUT", "/api/v1/config/alarm_rules", many)
        check(st == 200 and len(body) == len(many), "16 cameras' kinds, each its own rule: saved (%s, %d)"
              % (st, len(body) if isinstance(body, list) else -1))
        st, _, got = api.json("GET", "/api/v1/config/alarm_rules")
        r5 = [r for r in got if r["camera"] == 5 and r["source"] == "rec_plate"]
        check(st == 200 and len(got) == len(many) and len(r5) == 1 and r5[0]["record_cameras"] == "1,3" and
              r5[0]["sun"] == "-" * 48 and r5[0]["mon"] == "A" * 48 and not r5[0]["enabled"] and r5[0]["toast"] and
              r5[0]["cooldown"] == 30 and got[0]["mail"] and got[0]["camera"] == 0 and r5[0]["alarm_out"] == "1,2" and
              r5[0]["camera_out"] == "1" and r5[0]["ftp"] is True and r5[0]["tour"] == "2,4" and got[0]["alarm_out"] == "",
              "read back whole: the defaults filled in, the cameras in order, the week as letters (%s)" % (r5[:1],))
        with open(cfg_path) as f:
            text = f.read()
        check(text.count("    sun: ") == 16 * len(kinds) and text.count("    mon: ") == 0 and text.count("    toast: ") == 0,
              "the file keeps only what differs from the defaults (%d sun, %d mon)"
              % (text.count("    sun: "), text.count("    mon: ")))
        check(file_config()["alarm_rules"] == got, "the file reads back as the API answered")
        st, _, body = api.json("PUT", "/api/v1/config/alarm_rules", many + [{"source": "motion", "camera": 1}] * 400)
        check(st == 400, "past the table's room: refused (%s)" % st)
        st, _, _ = api.json("PUT", "/api/v1/config/alarm_rules", rules0)
        check(st == 200, "the rules back as they were")
        st, _, d = api.json("GET", "/api/v1/status")
        check(d["config"]["generation"] > gen and d["channels"][0]["live"], "generation moved, still live")

        # ---- events from outside: held a few seconds, in the status
        st, _, d = api.json("POST", "/api/v1/channels/1/events", {"events": ["motion", "human"]})
        check(st == 200 and d == {"channel": 1, "events": ["motion", "human"]},
              "POST events: motion and human held (%s %s)" % (st, d))
        check(api.json("GET", "/api/v1/status")[2]["channels"][0]["events"] == ["motion", "human"],
              "and in the status")
        st, _, _ = api.json("POST", "/api/v1/channels/1/events", {"events": ["smoke"]})
        check(st == 400, "an unknown event: 400 (%s)" % st)
        st, _, _ = api.json("POST", "/api/v1/channels/9/events", {"events": ["motion"]})
        check(st == 404, "no such channel: 404 (%s)" % st)
        check(wait_for(lambda: api.json("GET", "/api/v1/status")[2]["channels"][0]["events"] == [], 8),
              "gone a few seconds later")

        # ---- a recording setting restarts the camera, which comes back
        st, _, _ = api.json("PUT", "/api/v1/config/record", {**SMALL_POOL,
                                                             "path": rec, "segment": 120, "allow_rootfs": True})
        check(st == 200 and wait_for(lambda: ws.find(lambda m: m["type"] == "event" and
                                                     m["data"]["text"] == "restarted"), 5),
              "record changed: CAM1 restarted")
        check(wait_for(live, 20, 0.5), "and live again")

        # ---- a recording directory that cannot be made yet is tried again
        blocker = os.path.join(tmp, "blocker")
        open(blocker, "w").close()                  # a file where a directory must go
        st, _, _ = api.json("PUT", "/api/v1/config/record", {**SMALL_POOL, "path": os.path.join(blocker, "rec"),
                                                             "allow_rootfs": True})

        def recording(want):
            def f():
                d = api.json("GET", "/api/v1/status")[2]
                ch = d["channels"]
                return ch and ch[0]["live"] and ch[0]["recording"] == want
            return f
        check(st == 200 and wait_for(recording(False), 10), "recording directory missing: live, not recording")
        os.unlink(blocker)
        check(wait_for(recording(True), 20, 0.5), "the directory can be made now: recording starts by itself")
        check(wait_for(lambda: ws.find(lambda m: m["type"] == "event" and m["data"]["text"] == "REC on"), 3),
              "WebSocket: event REC on")

        # ---- no disk where the path leads: nothing is written, the state says why
        def rec_state(want):
            def f():
                ch = api.json("GET", "/api/v1/status")[2]["channels"]
                return ch and ch[0]["live"] and not ch[0]["recording"] and ch[0]["rec_state"] == want
            return f
        onroot = "/vigil-test-%d-%d" % (os.getpid(), api_port)   # its parent is "/": the root filesystem
        st, _, body = api.json("PUT", "/api/v1/config/record", {**SMALL_POOL, "path": onroot + "/rec"})
        check(st == 200 and body["path"] == onroot + "/rec" and not body["allow_rootfs"],
              "record.path on the root filesystem: accepted, allow_rootfs off by default")
        check(wait_for(rec_state("waiting for disk"), 10), "status: live, not recording, rec_state waiting for disk")
        check(not os.path.exists(onroot), "nothing created on the root filesystem")
        check(wait_for(lambda: ws.find(lambda m: m["type"] == "event" and
                                       m["data"]["text"] == "REC waiting for disk"), 3),
              "WebSocket: event REC waiting for disk")
        check(api.json("GET", "/api/v1/config/record")[2]["path"] == onroot + "/rec" and
              file_config()["record"]["path"] == onroot + "/rec",
              "the configured path is kept, in force and in the file")
        if os.path.isdir("/dev/shm") and os.path.exists("/proc/self/mountinfo"):
            shm = "/dev/shm/vigil-test-%d-%d" % (os.getpid(), api_port)
            st, _, _ = api.json("PUT", "/api/v1/config/record", {**SMALL_POOL,
                                                                 "path": shm + "/rec", "allow_rootfs": True})
            check(st == 200 and wait_for(rec_state("not a disk"), 10) and not os.path.exists(shm),
                  "record.path in RAM (/dev/shm): not a disk, nothing created")
        st, _, err = api.json("PUT", "/api/v1/config/record", {**SMALL_POOL, "path": rec + "/../../escape"})
        check(st == 400 and err["errors"][0]["path"] == "record.path", "record.path with \"..\": 400")
        api.json("PUT", "/api/v1/config/record", {**SMALL_POOL, "path": rec, "segment": 120, "allow_rootfs": True})
        check(wait_for(recording(True), 20, 0.5) and
              api.json("GET", "/api/v1/status")[2]["channels"][0]["rec_state"] == "recording",
              "back on the build tree: recording, rec_state recording")

        # ---- a client that does not read: the others go on, shutdown does
        # not wait for it. (Smoke test: what the API sends in a test's time
        # fits in the kernel's socket buffers, so no write actually blocks.)
        stalled = WebSocket(api_port, api.auth, stalled=True)
        check(stalled.status == 101, "a second WebSocket client (it will not read)")
        st, _, cams = api.json("GET", "/api/v1/config/cameras")
        for i in range(100):
            cams[0]["name"] = "Gate %d" % i
            api.json("PUT", "/api/v1/config/cameras", cams)
        t0 = time.time()
        before = len(ws.find(lambda m: m["type"] == "status"))
        got = wait_for(lambda: len(ws.find(lambda m: m["type"] == "status")) >= before + 3, 8)
        check(got, "statuses keep coming to the other client (3 in %.1f s)" % (time.time() - t0))
        check(wait_for(lambda: ws.find(lambda m: m["type"] == "event" and m["data"]["text"] == "config applied"
                                       and m["data"]["seq"] > 0), 3) and
              wait_for(lambda: api.json("GET", "/api/v1/status")[2]["channels"][0]["name"] == "Gate 99", 5),
              "the configuration is applied meanwhile")

        # ---- invalid configurations change nothing
        before = open(cfg_path).read()
        st, _, err = api.json("PUT", "/api/v1/config",
                              {"record": {"segment": 5}, "cameras": [{"url": "http://x/"}], "bogus": 1})
        paths = sorted(e["path"] for e in (err or {}).get("errors", []))
        check(st == 400 and paths == ["bogus", "cameras[0].url", "record.segment"],
              "invalid config: 400 with every error (%s)" % paths)
        st, _, err = api.json("PUT", "/api/v1/config/record", b"{\"segment\": ")
        check(st == 400 and "JSON" in err["errors"][0]["message"], "bad JSON: 400")
        st, _, err = api.json("PUT", "/api/v1/config/cameras",
                              [cams[0], {"protocol": ""}, {"url": "rtsp://admin:***@10.9.9.9/x"}])
        check(st == 400 and "does not match" in err["errors"][0]["message"] and err["errors"][0]["path"] == "cameras[2].password",
              "*** for a camera never stored, on an empty channel: 400")
        st, _, _ = api.json("PUT", "/api/v1/config", b"x" * (520 * 1024))
        check(st == 413, "body over 512 KiB: 413 (%s)" % st)
        check(open(cfg_path).read() == before, "the file is unchanged after the errors")

        # ---- remove the camera
        st, _, _ = api.json("PUT", "/api/v1/config/cameras", [])
        check(st == 200 and wait_for(lambda: api.json("GET", "/api/v1/status")[2]["channels"] == [], 5),
              "cameras removed")
        check(wait_for(lambda: ws.find(lambda m: m["type"] == "event" and m["data"]["text"] == "removed"), 3),
              "WebSocket: event removed")

        # ---- the output (Display > Output): what is in use, a mode tried
        # and kept or not, as the screen's (a made-up output of two modes,
        # VIGIL_GENERIC_OUTPUTS; it shows nothing)
        st, _, sd = api.json("GET", "/api/v1/status")
        pf = sd.get("platform", {}) if st == 200 else {}
        check(pf.get("display_modes") == ["1920x1080@60", "1280x720@60"] and
              pf.get("display_features") == {"picture": False, "margins": False, "tv_out": False, "volume": False},
              "status: the output's modes and what else it has (%s)" % pf.get("display_features"))
        st, _, dd = api.json("GET", "/api/v1/system/display")
        check(st == 200 and dd["in_use"] == "1920x1080@60" and dd["auto"] == "1920x1080@60" and dd["monitor"] is True and
              dd["trying"] is None, "display: in use, Auto the monitor's (%s %s)" % (st, dd))
        out0 = api.json("GET", "/api/v1/config/display")[2]["output"]
        st, _, err = api.json("POST", "/api/v1/system/display/try", {"output": "800x600@60"})
        check(st == 400, "display: a mode the output has not: refused (%s %s)" % (st, err))
        st, _, err = api.json("POST", "/api/v1/system/display/keep", {})
        check(st == 409, "display: Keep with nothing tried: 409 (%s)" % st)
        st, _, dd = api.json("POST", "/api/v1/system/display/try", {"output": "1280x720@60"})
        check(st == 200 and dd["state"] == "trying" and dd["in_use"] == "1280x720@60" and
              dd["trying"]["output"] == "1280x720@60" and dd["trying"]["back_to"] == "1920x1080@60" and
              0 < dd["trying"]["left_s"] <= 15 and api.json("GET", "/api/v1/config/display")[2]["output"] == out0,
              "display: 1280x720 tried, in use, not saved (%s)" % dd)
        st, _, err = api.json("POST", "/api/v1/system/display/try", {"output": "1920x1080@60"})
        check(st == 409, "display: another try while one is under way: 409 (%s)" % st)
        st, _, dd = api.json("POST", "/api/v1/system/display/undo", {})
        check(st == 200 and dd["in_use"] == "1920x1080@60" and dd["trying"] is None and
              api.json("GET", "/api/v1/config/display")[2]["output"] == out0, "display: Undo, back, nothing saved (%s)" % dd)
        api.json("POST", "/api/v1/system/display/try", {"output": "1280x720@60"})
        st, _, dd = api.json("POST", "/api/v1/system/display/keep", {})
        check(st == 200 and dd["in_use"] == "1280x720@60" and dd["trying"] is None and
              api.json("GET", "/api/v1/config/display")[2]["output"] == "1280x720@60", "display: Keep saves it (%s)" % dd)
        st, _, dd = api.json("POST", "/api/v1/system/display/try", {"output": "1280x720@60"})
        check(st == 200 and dd["state"] == "saved", "display: the mode in use again: saved at once (%s)" % dd)
        # not kept: vigild goes back by itself, whatever the client does
        st, _, dd = api.json("POST", "/api/v1/system/display/try", {"output": "auto"})
        check(st == 200 and dd["state"] == "trying" and dd["in_use"] == "1920x1080@60", "display: Auto tried (%s)" % dd)
        back = wait_for(lambda: (lambda d: d if d["trying"] is None else None)(api.json("GET", "/api/v1/system/display")[2]), 20, 0.5)
        check(back and back["in_use"] == "1280x720@60" and api.json("GET", "/api/v1/config/display")[2]["output"] == "1280x720@60",
              "display: not kept within 15 s: back to 1280x720 by itself, nothing saved (%s)" % back)
        # ---- the recorder's Mode: an NVR's channel counts, chosen with a PUT
        st, _, md = api.json("GET", "/api/v1/system/mode")
        ids = [m["id"] for m in md["modes"]] if st == 200 else []
        check(st == 200 and md["platform"]["analog_inputs"] == 0 and ids == ["1xip", "4xip", "8xip", "9xip", "10xip", "16xip", "25xip", "32xip", "36xip"] and
              md["current"]["id"] == "36xip" and md["current"]["chosen"] is False and not md["platform"]["reboots"],
              "mode: a generic NVR's channel counts, 36 in force, none chosen (%s %s)" % (st, ids))
        # its trade: the picture sizes, the displays, a row per channel count with the analytics
        nv = md.get("nvr", {}) if st == 200 else {}
        rows = {r["channels"]: r for r in nv.get("rows", [])}
        check([x["key"] for x in nv.get("resolutions", [])] == ["2mp", "4mp", "5mp", "8mp", "12mp"] and
              [x["key"] for x in nv.get("displays", [])] == ["live", "menus", "none"] and
              sorted(rows) == [4, 9, 10, 16, 32, 36] and nv.get("table_max_res") == "12mp" and nv.get("max_res") == "" and
              nv.get("pending") is False,
              "mode: an NVR's trade, 4/9/10/16/32/36 channels, 5MP offered, at 12MP none chosen (%s)" % nv)
        check(rows.get(36, {}).get("fits") is False and "MB of video memory, it has" in rows.get(36, {}).get("why", ""),
              "36 channels at 12MP in 300 MB: the decoders do not fit (%s)" % rows.get(36))
        st, _, md2 = api.json("GET", "/api/v1/system/mode?max_res=2mp&display=menus")
        r2 = {r["channels"]: r for r in md2.get("nvr", {}).get("rows", [])} if st == 200 else {}
        check(st == 200 and r2.get(36, {}).get("fits") and r2[36]["kinds"]["face_search"]["fits"] and
              r2[36]["analytics_mb"] > 200, "2MP, menus only: 36 channels and every kind fit (%s)" % r2.get(36))
        st, _, md3 = api.json("GET", "/api/v1/system/mode?max_res=8mp&display=live")
        r3 = {r["channels"]: r for r in md3.get("nvr", {}).get("rows", [])} if st == 200 else {}
        k16 = r3.get(16, {}).get("kinds", {})
        check(r3.get(16, {}).get("fits") and k16.get("detection", {}).get("fits") and not k16.get("plates", {}).get("fits")
              and "MB of video memory" in k16.get("plates", {}).get("why", ""),
              "8MP live, 16 channels: detection fits, plates greyed with what they need (%s)" % k16)
        # Playback: the main streams at once (numbers), each row's sub-streams beside
        pbs = md3.get("nvr", {}).get("playbacks", []) if st == 200 else []
        check(pbs and pbs[0] == 1 and all(isinstance(x, int) for x in pbs) and md3["nvr"].get("table_playback") == 1 and
              isinstance(r3.get(16, {}).get("sub_playback"), int) and r3[16]["sub_playback"] >= 1,
              "playback: counts offered, the rows' sub-streams (%s, %s)" % (pbs, r3.get(16, {}).get("sub_playback")))
        st, _, md4 = api.json("GET", "/api/v1/system/mode?max_res=2mp&display=live&playback=4")
        check(st == 200 and md4["nvr"].get("table_playback") == 4, "?playback=4: the table's (%s)" % md4.get("nvr", {}).get("table_playback"))
        st, _, err = api.json("PUT", "/api/v1/system/mode", {"id": "4xip", "playback": "4main", "dry_run": True})
        check(st == 400 and err["errors"][0]["path"] == "playback", "playback \"4main\": refused, a number (%s)" % err)
        st, _, rs = api.json("GET", "/api/v1/record/status")
        check(st == 200 and rs.get("playback", {}).get("main", 0) >= 1 and rs["playback"]["sub"] >= rs["playback"]["main"],
              "record status: what Playback plays at once (%s)" % rs.get("playback"))
        st, _, err = api.json("PUT", "/api/v1/system/mode", {"id": "4xip", "max_res": "6mp", "dry_run": True})
        check(st == 400 and err["errors"][0]["path"] == "max_res", "max_res 6mp: refused (%s)" % err)
        st, _, ok5 = api.json("PUT", "/api/v1/system/mode", {"id": "4xip", "max_res": "5mp", "dry_run": True})
        check(st == 200 and ok5["mode"]["max_res"] == "5mp", "max_res 5mp: taken (%s)" % ok5)
        st, _, err = api.json("PUT", "/api/v1/system/mode", {"id": "4xip", "display": "tv", "dry_run": True})
        check(st == 400 and err["errors"][0]["path"] == "display", "display tv: refused (%s)" % err)
        st, _, err = api.json("PUT", "/api/v1/system/mode", {"id": "36xip", "max_res": "12mp", "dry_run": True})
        check(st == 400 and "MB of video memory, it has" in json.dumps(err), "36 x 12MP dry run: refused, the decoders' (%s)" % err)
        st, _, dry = api.json("PUT", "/api/v1/system/mode", {"id": "16xip", "max_res": "4mp", "display": "menus",
                                                             "dry_run": True})
        check(st == 200 and dry["mode"]["max_res"] == "4mp" and dry["mode"]["display"] == "menus" and
              dry["analytics_mb"] > dry["decoders_mb"], "16 x 4MP, menus: its split (%s)" % dry)
        rid = [f for f in secs.get("cameras", {}).get("fields", []) if f["key"] == "rec_id"]
        check(rid and rid[0].get("internal") is True, "schema: cameras[].rec_id is vigild's own")
        st, _, err = api.json("PUT", "/api/v1/config/mode", {"analog": 0, "analog_format": "", "ip": 4, "ip_format": ""})
        check(st == 400 and err["errors"][0]["path"] == "mode", "PUT config/mode: refused, through /system/mode (%s)" % st)
        st, _, err = api.json("PUT", "/api/v1/system/mode", {"id": "12xip"})
        check(st == 400, "12 channels: refused (%s %s)" % (st, err))
        st, _, err = api.json("PUT", "/api/v1/system/mode", {"id": "4x720p"})
        check(st == 400 and "analog" in json.dumps(err), "analog on an NVR: refused (%s)" % st)
        # Malformed requests are refused, never read as defaults: a dry_run
        # that is no boolean would otherwise apply (and reboot).
        for body, path in (({"id": "4xip", "dry_run": "yes"}, "dry_run"), ({"id": 4}, "id"),
                           ({"analog": "x", "ip": 4}, "analog"), ({"ip": 4.5}, "ip"), ({"ip": -1}, "ip"),
                           ({"ip": 4, "ip_format": 1080}, "ip_format"), ({"ip": 4, "ip_format": "8k"}, "ip_format"),
                           ({"dry_run": False}, "id")):
            st, _, err = api.json("PUT", "/api/v1/system/mode", body)
            check(st == 400 and err["errors"][0]["path"] == path, "mode %s: refused at %s (%s %s)" % (body, path, st, err))
        check(api.json("GET", "/api/v1/config/mode")[2]["ip"] == -1, "malformed requests: nothing changed")
        st, _, dry = api.json("PUT", "/api/v1/system/mode", {"ip": 4, "dry_run": True})
        check(st == 200 and dry["mode"]["ip"] == 4, "fields instead of an id (%s %s)" % (st, dry))
        st, _, dry = api.json("PUT", "/api/v1/system/mode", {"id": "4xip", "dry_run": True})
        check(st == 200 and dry["mode"]["ip"] == 4 and dry["moved"] == [] and dry["dropped"] == [],
              "dry run: 4 channels, nothing moves (%s %s)" % (st, dry))
        check(api.json("GET", "/api/v1/config/mode")[2]["ip"] == -1, "dry run: nothing changed")
        st, _, res = api.json("PUT", "/api/v1/system/mode", {"id": "4xip"})
        check(st == 200 and res["rebooting"] is False and "restart vigild" in res.get("message", ""),
              "applied: saved, no reboot on a system vigild does not manage (%s %s)" % (st, res))
        st, _, md = api.json("GET", "/api/v1/system/mode")
        check(md["current"]["id"] == "4xip" and md["current"]["chosen"] is True and
              [m["id"] for m in md["modes"] if m["current"]] == ["4xip"], "in force: 4 channels, chosen")
        # any case, saved as the file's own words
        st, _, res = api.json("PUT", "/api/v1/system/mode", {"id": "4xip", "max_res": "8MP", "display": "Menus"})
        st2, _, cm = api.json("GET", "/api/v1/config/mode")
        check(st == 200 and cm["max_res"] == "8mp" and cm["display"] == "menus" and cm["ip"] == 4,
              "applied with its trade: saved (%s %s)" % (st, cm))
        st, _, md = api.json("GET", "/api/v1/system/mode")
        check(md["nvr"]["max_res"] == "8mp" and md["nvr"]["display"] == "menus" and
              [r["channels"] for r in md["nvr"]["rows"] if r["current"]] == [4], "in force: 4 at 8MP, menus only")
        check(md["nvr"]["pending"] is True, "saved, not laid out by this start: pending (%s)" % md["nvr"].get("pending"))
        st, _, res = api.json("PUT", "/api/v1/system/mode", {"id": "4xip", "max_res": "", "display": "live"})
        check(st == 200 and api.json("GET", "/api/v1/config/mode")[2]["max_res"] == "", "back to none chosen")
        st, _, _ = api.json("PUT", "/api/v1/config/cameras", [{"protocol": "rtsp", "host": "127.0.0.1", "port": 9,
                                                               "path": "/x", "enabled": False}])
        st2, _, status = api.json("GET", "/api/v1/status")
        ch = status["channels"][0] if st2 == 200 and status["channels"] else {}
        check(st == 200 and status["mode"]["id"] == "4xip" and ch.get("kind") == "ip" and
              set(ch.get("caps", [])) == {"analytics", "camset", "ptz", "talk", "camera_events"},
              "status: the mode, an IP channel and what it can do (%s)" % ch.get("caps"))
        st, _, err = api.json("PUT", "/api/v1/config/cameras", [{"protocol": "capture", "channel": 0}])
        check(st == 400 and "analog" in json.dumps(err), "a capture camera on an NVR mode: refused (%s)" % st)
        st, _, _ = api.json("PUT", "/api/v1/config/cameras", [])

        # ---- a second vigild cannot have the port: it runs on without the API
        busy = subprocess.run([vigild, "-f", cfg_path, "-o", "none", "-t", "2"],
                              stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, timeout=20)
        check(busy.returncode == 0 and "running without the API" in busy.stdout,
              "port taken: logged, vigild runs on without the API (rc %s)" % busy.returncode)

        # ---- accounts and permissions
        st, _, me = api.json("GET", "/api/v1/me")
        check(st == 200 and me["user"] == "root" and "users" in me["permissions"], "me: root, every permission")
        st, _, groups = api.json("GET", "/api/v1/groups")
        check(st == 200 and [g["name"] for g in groups] == ["admin", "user"] and not groups[0]["editable"],
              "groups: the two built in")
        st, _, g = api.json("POST", "/api/v1/groups", {"name": "viewer", "permissions": {"live": True}})
        check(st == 201 and g["permissions"]["live"] and not g["permissions"]["storage"], "viewer group (%s)" % st)
        st, _, _ = api.json("POST", "/api/v1/groups", {"name": "keeper", "permissions": {"storage": True}})
        check(st == 201, "storage-only group (%s)" % st)
        st, _, err = api.json("POST", "/api/v1/groups", {"name": "x", "permissions": {"fly": True}})
        check(st == 400 and err["errors"][0]["path"] == "group.permissions.fly", "unknown permission: 400")
        st, _, _ = api.json("PUT", "/api/v1/groups/admin", {"permissions": {"users": False}})
        check(st == 409, "admin cannot be changed (%s)" % st)
        st, _, _ = api.json("DELETE", "/api/v1/groups/user")
        check(st == 409, "the user group cannot be deleted (%s)" % st)
        st, _, u = api.json("POST", "/api/v1/users", {"name": "vera", "group": "viewer", "password": "verapw"})
        check(st == 201 and u == {"name": "vera", "group": "viewer", "enabled": True, "password_set": True},
              "user vera (%s %s)" % (st, u))
        st, _, _ = api.json("POST", "/api/v1/users", {"name": "kim", "group": "keeper", "password": "kimpw1"})
        check(st == 201, "user kim (%s)" % st)
        st, _, err = api.json("POST", "/api/v1/users", {"name": "root", "password": "rootpw"})
        check(st == 400 and err["errors"][0]["path"] == "user.name", "root is reserved")
        st, _, err = api.json("POST", "/api/v1/users", {"name": "zed", "password": "x"})
        check(st == 400 and err["errors"][0]["path"] == "user.password", "short password: 400")
        st, _, _ = api.json("POST", "/api/v1/users", {"name": "vera", "password": "verapw"})
        check(st == 409, "a name twice: 409 (%s)" % st)
        st, _, _ = api.json("DELETE", "/api/v1/groups/viewer")
        check(st == 409, "a group with users stays (%s)" % st)
        st, _, raw = api.call("GET", "/api/v1/users")
        check(st == 200 and b"$6$" not in raw and b"verapw" not in raw and b"password_set" in raw,
              "the user list has no hashes")
        text = open(users_path).read()
        check(oct(os.stat(users_path).st_mode & 0o777) == "0o600" and "name: vera" in text and "verapw" not in text,
              "the users file: 0600, hashes only")

        vera = Api(api_port, user="vera", password="verapw")
        st, _, _ = vera.call("GET", "/api/v1/status")
        check(st == 200, "viewer: status 200 (%s)" % st)
        st, _, err = vera.json("GET", "/api/v1/config")
        check(st == 403 and err["needs"] == "system", "viewer: config 403 (%s)" % st)
        st, _, vr = vera.json("GET", "/api/v1/config/alarm_rules")
        check(st == 200 and isinstance(vr, list), "viewer: the event rules seen, as on the screen (%s)" % st)
        st, _, err = vera.json("PUT", "/api/v1/config/alarm_rules", [])
        check(st == 403 and err["needs"] == "system", "viewer: the event rules not written (%s)" % st)
        st, _, err = vera.json("GET", "/api/v1/config/alarm_actions")
        check(st == 403 and err["needs"] == "system", "viewer: alarm_actions 403 (%s)" % st)
        st, _, _ = vera.json("GET", "/api/v1/alarms/caps")
        check(st == 200, "viewer: what the cameras report (%s)" % st)
        st, _, err = vera.json("PUT", "/api/v1/config/record", {**SMALL_POOL, "path": rec, "allow_rootfs": True})
        check(st == 403 and err["needs"] == "storage", "viewer: PUT record 403 (%s)" % st)
        st, _, err = vera.json("POST", "/api/v1/channels/1/events", {"events": ["motion"]})
        check(st == 403 and err["needs"] == "cameras", "viewer: POST events 403 (%s)" % st)
        st, _, _ = vera.json("GET", "/api/v1/users")
        check(st == 403, "viewer: users 403 (%s)" % st)
        st, _, me = vera.json("GET", "/api/v1/me")
        check(st == 200 and me == {"user": "vera", "permissions": ["live"]}, "viewer: me (%s)" % me)
        vws = WebSocket(api_port, vera.auth)
        check(wait_for(lambda: vws.find(lambda m: m["type"] == "status"), 5), "viewer: WebSocket status")
        vws.close()
        kim = Api(api_port, user="kim", password="kimpw1")
        st, _, _ = kim.json("PUT", "/api/v1/config/record", {**SMALL_POOL,
                                                             "path": rec, "segment": 90, "allow_rootfs": True})
        check(st == 200, "storage user: PUT record 200 (%s)" % st)
        st, _, _ = kim.json("PUT", "/api/v1/config/api", {"listen": "127.0.0.1:%d" % api_port})
        check(st == 403, "storage user: PUT api 403 (%s)" % st)
        st, _, _ = kim.json("PUT", "/api/v1/config", {})
        check(st == 403, "storage user: PUT whole config 403 (%s)" % st)
        st, _, _ = kim.json("GET", "/api/v1/disks")
        check(st == 200, "storage user: disks 200 (%s)" % st)
        st, _, _ = kim.json("GET", "/api/v1/storage/scan")
        check(st == 200, "storage user: scan status 200 (%s)" % st)
        st, _, err = vera.json("GET", "/api/v1/backup/jobs")
        check(st == 403 and err["needs"] == "backup", "viewer: backup 403 (%s)" % st)
        st, _, err = kim.json("POST", "/api/v1/backup/jobs", {})
        check(st == 403 and err["needs"] == "backup", "storage user: backup 403 (%s)" % st)
        st, _, err = vera.json("GET", "/api/v1/storage/scan")
        check(st == 403 and err["needs"] == "storage", "viewer: scan status 403 (%s)" % st)
        st, _, err = vera.json("GET", "/api/v1/disks/sda/smart")
        check(st == 403 and err["needs"] == "storage", "viewer: SMART 403 (%s)" % st)
        st, _, _ = kim.json("GET", "/api/v1/network/ethernet")
        check(st == 403, "storage user: network 403 (%s)" % st)
        st, _, _ = vera.json("GET", "/api/v1/system/time")
        check(st == 403, "viewer: system time 403 (%s)" % st)
        st, _, err = vera.json("POST", "/api/v1/system/reboot", {})
        check(st == 403 and err["needs"] == "system", "viewer: reboot 403 (%s)" % st)
        try:
            kws = WebSocket(api_port, kim.auth)
            got = wait_for(lambda: kws.find(lambda m: True), 2)
            kws.close()
        except (OSError, EOFError, ValueError):
            got = None
        check(not got, "no live permission: no WebSocket")
        st, _, _ = Api(api_port, user="vera", password="wrong").call("GET", "/api/v1/status")
        check(st == 401, "user, wrong password: 401 (%s)" % st)
        st, _, u = api.json("PUT", "/api/v1/users/vera", {"enabled": False})
        check(st == 200 and u["enabled"] is False, "vera disabled")
        st, _, _ = vera.call("GET", "/api/v1/status")
        check(st == 401, "a disabled user: 401 (%s)" % st)
        st, _, _ = api.json("PUT", "/api/v1/users/vera", {"enabled": True, "password": "verapw2"})
        st2, _, _ = Api(api_port, user="vera", password="verapw2").call("GET", "/api/v1/status")
        check(st == 200 and st2 == 200, "enabled again, new password (%s %s)" % (st, st2))
        st, _, _ = api.call("GET", "/api/v1/status")
        check(st == 200, "root still gets in")
        st, _, _ = api.json("DELETE", "/api/v1/users/kim")
        st2, _, _ = kim.call("GET", "/api/v1/config/record")
        check(st == 200 and st2 == 401, "kim deleted: 401 (%s %s)" % (st, st2))

        # ---- guessing: after 5 failures in a row an address is locked out,
        # and only that address: the owner elsewhere still gets in
        def from_addr(src, password):
            conn = http.client.HTTPConnection("127.0.0.1", api_port, timeout=10,
                                              source_address=(src, 0))
            tok = base64.b64encode(("root:%s" % password).encode()).decode()
            conn.request("GET", "/api/v1/status", headers={"Authorization": "Basic " + tok})
            r = conn.getresponse()
            r.read()
            conn.close()
            return r.status, r.getheader("Retry-After")
        threads = [threading.Thread(target=from_addr, args=("127.0.0.3", "guess")) for _ in range(6)]
        for t in threads:
            t.start()
        for t in threads:
            t.join()
        st, ra = from_addr("127.0.0.3", "secret")
        check(st == 429 and int(ra or "0") >= 1,
              "6 failed logins from one address: even the right password from it gets 429 (%s)" % st)
        st, _ = from_addr("127.0.0.2", "secret")
        check(st == 200, "the owner on another address still gets in (%s)" % st)
        st, _, _ = api.call("GET", "/api/v1/status")
        check(st == 200, "and so does the already logged-in client (%s)" % st)

        # ---- Ports: no two of vigild's servers on one port; the API moves at once
        st, _, srvs = api.json("GET", "/api/v1/config")
        check(st == 200 and srvs["rtsp_server"]["port"] == 554 and srvs["onvif_server"]["port"] == 8899 and
              srvs["netip_server"] == {"enabled": True, "port": 34567, "changes": True, "encryption": "enable"},
              "ports: the defaults (%s)" % st)
        st, _, err = api.json("PUT", "/api/v1/config/onvif_server", {"port": 80})
        check(st == 400 and err["errors"][0]["path"] == "onvif_server.port" and
              "web.listen" in err["errors"][0]["message"], "ONVIF on the web server's port 80: refused (%s %s)" %
              (st, err))
        st, _, err = api.json("PUT", "/api/v1/config/rtsp_server", {"port": api_port})
        check(st == 400 and "api.listen" in err["errors"][0]["message"], "RTSP on the API's port: refused (%s)" % st)
        st, _, err = api.json("PUT", "/api/v1/config/netip_server", {"port": 0})
        check(st == 400, "port 0: refused (%s)" % st)
        st, _, _ = api.json("PUT", "/api/v1/config/rtsp_server", {"port": 8554})
        check(st == 200, "RTSP on 8554: saved (%s)" % st)
        api_cfg = {"auth": True, "user": "root", "shadow": shadow, "users": users_path}
        busy = socket.socket()
        busy.bind(("127.0.0.1", 0))
        busy.listen(1)
        st, _, err = api.json("PUT", "/api/v1/config/api",
                              dict(api_cfg, listen="127.0.0.1:%d" % busy.getsockname()[1]))
        busy.close()
        check(st == 400 and err["errors"][0]["path"] == "api.listen" and "in use" in err["errors"][0]["message"],
              "the API onto a port in use: refused, said why (%s %s)" % (st, err))
        new_port = free_port()
        st, _, _ = api.json("PUT", "/api/v1/config/api", dict(api_cfg, listen="127.0.0.1:%d" % new_port))

        def answers(port):
            try:
                return Api(port).call("GET", "/api/v1/status")[0] == 200
            except OSError:
                return False
        check(st == 200 and wait_for(lambda: answers(new_port), 10) and not answers(api_port),
              "api.listen changed: the API moved to %d at once" % new_port)
        api_port = new_port
        api = Api(api_port)
    except (TimeoutError, socket.timeout, urllib.error.URLError) as e:
        # a request not answered: what vigild was doing (diag.py)
        if vd.poll() is None:
            diag.dump(vd.pid, "a request not answered (%s)" % e)
        raise
    finally:
        if ws:
            ws.close()
        # the stalled client stays connected: shutdown must not wait on it
        t_stop = time.time()
        vd.send_signal(signal.SIGTERM)
        try:
            rc = vd.wait(10)
            print("vigild stopped %.1f s after SIGTERM" % (time.time() - t_stop))
        except subprocess.TimeoutExpired:
            vd.kill()
            rc = None
        srv.terminate()
        srv.wait()
        log.close()
        text = open(log_path).read()
        print("---- vigild log\n" + text, end="")
        check(rc == 0, "vigild stops cleanly on SIGTERM (rc %s)" % rc)
        check(CAM_PASS not in text, "no camera password in the log")
        subprocess.call(["rm", "-rf", tmp])

    dvr_mode(vigild)
    models_api(vigild)
    if failures:
        print("FAIL: %d check(s)" % len(failures))
        sys.exit(1)
    print("PASS")


if __name__ == "__main__":
    main()
