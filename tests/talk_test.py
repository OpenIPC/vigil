#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""End to end: talking to the cameras' speakers through vigild (talk.h,
docs/api.md, Talk).

    talk_test.py VIGILD CLIP

Fake cameras with a speaker: a NETIP one (netip_server.py --talk-wav, XM's
OPTalk), an RTSP one with an ONVIF back channel in PCMU (fake_rtsp.py
--backchannel), a NETIP one taking u-law; and without: an RTSP camera
answering the back channel's Require with 551, a NETIP one refusing
OPTalk (Ret 607), an RTSP one whose back channel is AAC, a channel with
talk off and an empty one. vigild with the API on one port and the web
interface on another; then:
  - GET /api/v1/channels/N/talk says which take talk, in what codec, and
    why the others do not;
  - a synthetic 1 kHz tone sent through the talk WebSocket (at 16 kHz, 48
    kHz, 8 kHz) arrives at each speaker as a 1 kHz tone of the same length
    (the fake camera's WAV), and the messages say connecting, then talking
    with the codec;
  - the camera's own picture goes on meanwhile (the channel stays live);
  - one talker at a time: a second WebSocket on the same channel is
    refused with the first one's name; free again once it closes;
  - a talker that goes quiet is ended after 5 s, the channel freed;
  - the talk permission: a viewer is refused (403, the GET too), and a
    WebSocket from another site's page; the web interface's session (its
    cookie, this host's Origin) talks as its user.
Only the standard library.
"""
import base64
import json
import math
import os
import struct
import subprocess
import sys
import tempfile
import threading
import time
import wave

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import web_test as W                                    # noqa: E402  the WebSocket client
from api_test import HASH, Api, check, failures, free_port, wait_for  # noqa: E402
from webui_test import Web                              # noqa: E402


def wav_info(path):
    """(seconds, tone Hz by zero crossings, peak) of a mono 16-bit WAV."""
    try:
        w = wave.open(path)
    except (OSError, EOFError, wave.Error):
        return 0, 0, 0
    n, rate = w.getnframes(), w.getframerate()
    d = struct.unpack("<%dh" % n, w.readframes(n))
    if not d:
        return 0, 0, 0
    cross = sum(1 for i in range(1, len(d)) if (d[i - 1] < 0) != (d[i] < 0))
    # The middle: the first and last frames may be the silence padding.
    return n / rate, cross / 2 / (n / rate), max(abs(x) for x in d)


def log_lines(path):
    try:
        with open(path) as f:
            return [json.loads(l) for l in f if l.strip()]
    except OSError:
        return []


class Talker:
    """The talk WebSocket: tone out in real time, the server's messages in."""

    def __init__(self, port, ch, auth=None, cookie=None, origin=None):
        hdr = ["Authorization: " + auth] if auth else []
        self.ws = W.Ws("127.0.0.1", port, path="/api/v1/channels/%d/talk" % ch, cookie=cookie, origin=origin,
                       headers=hdr)
        self.status = self.ws.status
        self.msgs, self.closed = [], False
        self.lock = threading.Lock()
        if self.status == 101:
            threading.Thread(target=self._read, daemon=True).start()

    def _read(self):
        try:
            while True:
                op, data = self.ws.recv()
                if op == 8:
                    break
                if op == 1:
                    with self.lock:
                        self.msgs.append(json.loads(data))
        except (W.WsError, OSError, ValueError):
            pass
        self.closed = True

    def states(self):
        with self.lock:
            return [m.get("state") for m in self.msgs]

    def last(self):
        with self.lock:
            return self.msgs[-1] if self.msgs else {}

    def tone(self, secs, rate, hz=1000, ms=40, amp=12000):
        per = rate * ms // 1000
        t0, k = time.monotonic(), 0
        while k * ms < secs * 1000 and not self.closed:
            pcm = [int(amp * math.sin(2 * math.pi * hz * (k * per + j) / rate)) for j in range(per)]
            try:
                self.ws.send(struct.pack("<HH", rate, 0) + struct.pack("<%dh" % per, *pcm))
            except OSError:
                break
            k += 1
            time.sleep(max(0.0, t0 + k * ms / 1000 - time.monotonic()))

    def close(self):
        self.ws.close()


def main():
    vigild, clip = sys.argv[1], sys.argv[2]
    tmp = tempfile.mkdtemp(prefix="vigil-talk-", dir=os.getcwd())
    procs = []
    api_port, web_port = free_port(), free_port()
    p = {k: free_port() for k in ("netip", "rtsp", "r551", "n607", "raac", "nulaw")}
    wav = {k: os.path.join(tmp, k + ".wav") for k in ("netip", "rtsp", "nulaw")}
    tlog = {k: os.path.join(tmp, k + ".talk.log") for k in ("netip", "rtsp", "nulaw")}

    def fake(name, script, args):
        procs.append(subprocess.Popen([sys.executable, os.path.join(HERE, script), clip, "--port", str(p[name]),
                                       "--fps", "10"] + args,
                                      stdout=open(os.path.join(tmp, name + ".log"), "w"), stderr=subprocess.STDOUT))

    fake("netip", "netip_server.py", ["--password", "cam", "--talk-wav", wav["netip"], "--talk-log", tlog["netip"]])
    fake("rtsp", "fake_rtsp.py", ["--audio", "pcma", "--backchannel", "pcmu", "--talk-wav", wav["rtsp"],
                                  "--talk-log", tlog["rtsp"]])
    fake("r551", "fake_rtsp.py", ["--bc-551"])
    fake("n607", "netip_server.py", ["--password", "cam", "--no-talk"])
    fake("raac", "fake_rtsp.py", ["--backchannel", "aac"])
    fake("nulaw", "netip_server.py", ["--password", "cam", "--talk-codec", "ulaw", "--talk-wav", wav["nulaw"],
                                      "--talk-log", tlog["nulaw"]])
    shadow = os.path.join(tmp, "shadow")
    with open(shadow, "w") as f:
        f.write("root:%s:19000:0:99999:7:::\n" % HASH)
    cfg = os.path.join(tmp, "vigil.yaml")
    cams = [("netip://admin:cam@127.0.0.1:%d/?ch=0" % p["netip"], "auto"),
            ("rtsp://127.0.0.1:%d/live" % p["rtsp"], "auto"),
            ("rtsp://127.0.0.1:%d/live" % p["r551"], "auto"),
            ("netip://admin:cam@127.0.0.1:%d/" % p["n607"], "auto"),
            ("rtsp://127.0.0.1:%d/live" % p["raac"], "auto"),
            ("netip://admin:cam@127.0.0.1:%d/" % p["nulaw"], "auto"),
            ("rtsp://127.0.0.1:%d/live" % p["rtsp"], "off"),
            ("", "auto")]
    with open(cfg, "w") as f:
        f.write("cameras:\n")
        for url, talk in cams:
            f.write("  - url: %s\n    talk: %s\n" % (json.dumps(url), talk) if url else "  - url: \"\"\n")
        f.write("api:\n  listen: 127.0.0.1:%d\n  shadow: %s\n  users: %s\n"
                "web:\n  listen: 127.0.0.1:%d\n"
                "onvif_server:\n  enabled: false\nrtsp_server:\n  enabled: false\nnetip_server:\n  enabled: false\n"
                % (api_port, json.dumps(shadow), json.dumps(os.path.join(tmp, "users.yaml")), web_port))
    vlog = os.path.join(tmp, "vigild.log")
    vd = subprocess.Popen([vigild, "-f", cfg, "-o", "none", "-t", "180"], stdout=open(vlog, "w"),
                          stderr=subprocess.STDOUT)
    api = Api(api_port)
    auth = api.auth
    try:
        def answers():
            try:
                return api.json("GET", "/api/v1/status")[0] == 200
            except OSError:
                return False
        if not check(wait_for(answers, 15), "vigild answers"):
            return
        def live(i):
            st, _, s = api.json("GET", "/api/v1/status")
            return st == 200 and s["channels"][i]["state"] == "live"
        check(wait_for(lambda: live(0) and live(1), 20), "the NETIP and the RTSP camera are live")

        # ---- what each says --------------------------------------------------------------
        want = [("ready", True, "netip", "G.711A"), ("ready", True, "onvif", "G.711U"),
                ("none", False, "onvif", ""), ("none", False, "netip", ""), ("none", False, "onvif", ""),
                ("ready", True, "netip", "G.711U"), ("off", False, "", ""), ("off", False, "", "")]
        for i, (state, sup, backend, codec) in enumerate(want):
            st, _, t = api.json("GET", "/api/v1/channels/%d/talk?wait=5000" % (i + 1))
            check(st == 200 and t["state"] == state and t["supported"] is sup and t["backend"] == backend and
                  (not codec or t["codec"] == codec) and not t["busy"],
                  "CAM%d: %s %s %s (%s)" % (i + 1, state, backend, codec, json.dumps(t)))
            if state == "none":
                check(t["error"] != "", "CAM%d says why: %s" % (i + 1, t["error"]))
        st, _, t = api.json("GET", "/api/v1/channels/5/talk")
        check("MPEG4-GENERIC" in t["error"], "the AAC back channel named: %s" % t["error"])
        st, _, _ = api.json("GET", "/api/v1/channels/99/talk")
        check(st == 404, "no channel 99: 404 (%s)" % st)

        # ---- a tone to each speaker ----------------------------------------------------------
        for ch, name, rate, codec in ((1, "netip", 16000, "G.711A"), (2, "rtsp", 48000, "G.711U"),
                                      (6, "nulaw", 8000, "G.711U")):
            t = Talker(api_port, ch, auth=auth)
            check(t.status == 101, "CAM%d: the talk WebSocket opens (%s)" % (ch, t.status))
            t0 = time.monotonic()
            t.tone(2.0, rate)
            busy = api.json("GET", "/api/v1/channels/%d/talk" % ch)[2]
            check(busy["busy"] and busy["talking"] and busy["owner"].startswith("root (api "),
                  "CAM%d: busy while talking, its owner: %s" % (ch, busy["owner"]))
            check(live(ch - 1), "CAM%d: its picture goes on while it is talked to" % ch)
            t.close()
            check(t.states()[:2] == ["connecting", "talking"] and t.msgs[1].get("codec") == codec,
                  "CAM%d: connecting, then talking in %s (%s)" % (ch, codec, t.msgs))
            ok = wait_for(lambda: any(l["event"] == "stop" for l in log_lines(tlog[name])), 5)
            secs, hz, peak = wav_info(wav[name])
            check(ok and 1.85 <= secs <= 2.25, "CAM%d: %.2f s of sound at the camera (2 s sent)" % (ch, secs))
            check(abs(hz - 1000) < 20 and peak > 6000, "CAM%d: the tone is %.1f Hz at the camera, peak %d" %
                  (ch, hz, peak))
            stop = [l for l in log_lines(tlog[name]) if l["event"] == "stop"][-1]
            check(stop["why"] == "stop", "CAM%d: the camera was told to stop (%s)" % (ch, stop["why"]))
            check(wait_for(lambda: not api.json("GET", "/api/v1/channels/%d/talk" % ch)[2]["busy"], 3),
                  "CAM%d: free again" % ch)
            print("     (CAM%d: %.1f s from open to close)" % (ch, time.monotonic() - t0))
        codes = [c for l in log_lines(tlog["netip"]) if l["event"] == "stop" for c in l["codecs"]]
        check(codes == [14], "NETIP: 0x1FA frames with codec 14 (G.711A): %s" % codes)
        codes = [c for l in log_lines(tlog["nulaw"]) if l["event"] == "stop" for c in l["codecs"]]
        check(codes == [10], "NETIP u-law: codec 10: %s" % codes)
        frames = [l["frames"] for l in log_lines(tlog["netip"]) if l["event"] == "stop"]
        check(frames and 45 <= frames[0] <= 56, "NETIP: 40 ms messages (%s for 2 s)" % frames)

        # ---- one talker ---------------------------------------------------------------------
        a = Talker(api_port, 1, auth=auth)
        threading.Thread(target=a.tone, args=(3.0, 8000), daemon=True).start()
        wait_for(lambda: "talking" in a.states(), 3)
        b = Talker(api_port, 1, auth=auth)
        wait_for(lambda: b.closed, 3)
        m = b.last()
        check(m.get("state") == "refused" and m.get("owner", "").startswith("root (api ") and "someone else" in
              m.get("error", ""), "a second talker is refused, told who talks: %s" % m)
        check(b.closed, "... and closed")
        a.close()
        check(wait_for(lambda: not api.json("GET", "/api/v1/channels/1/talk")[2]["busy"], 3), "free after the first")
        c = Talker(api_port, 1, auth=auth)
        c.tone(0.5, 8000)
        check("talking" in c.states(), "the next one talks (%s)" % c.states())
        c.close()

        # ---- a talker that goes quiet ------------------------------------------------------------
        q = Talker(api_port, 2, auth=auth)
        q.tone(0.3, 8000)
        t0 = time.time()
        freed = wait_for(lambda: not api.json("GET", "/api/v1/channels/2/talk")[2]["busy"], 9, 0.25)
        check(freed and 4.5 <= time.time() - t0 <= 7.5, "quiet for 5 s: ended, the channel free (%.1f s)" %
              (time.time() - t0))
        q.close()

        # ---- cameras without talk, permissions, origins ----------------------------------------------
        for ch in (3, 4, 7, 8):
            t = Talker(api_port, ch, auth=auth)
            wait_for(lambda: t.closed, 3)
            check(t.last().get("state") == "refused", "CAM%d: refused (%s)" % (ch, t.last().get("error")))
        st, _, g = api.json("POST", "/api/v1/groups", {"name": "viewer", "permissions": {"live": True}})
        st2, _, _ = api.json("POST", "/api/v1/users", {"name": "vera", "group": "viewer", "password": "verapw"})
        check(st == 201 and st2 == 201 and not g["permissions"]["talk"], "a viewer without talk (%s %s)" % (st, st2))
        vera = "Basic " + base64.b64encode(b"vera:verapw").decode()
        t = Talker(api_port, 1, auth=vera)
        check(t.status == 403, "the viewer's WebSocket: 403 (%s)" % t.status)
        st, _, e = Api(api_port, "vera", "verapw").json("GET", "/api/v1/channels/1/talk")
        check(st == 403 and e and e.get("needs") == "talk", "the viewer's GET: 403, needs talk (%s)" % st)
        st, _, gs = api.json("GET", "/api/v1/groups")
        adm = [x for x in gs if x["name"] == "admin"] if isinstance(gs, list) else []
        check(adm and adm[0]["permissions"]["talk"], "admin has talk")
        t = Talker(api_port, 1, auth=auth, origin="http://elsewhere.example")
        check(t.status == 403, "another site's page: 403 (%s)" % t.status)

        web = Web(web_port)
        check(web.login("root", "secret") == 303, "web: logged in")
        t = Talker(web_port, 1, cookie=web.cookie, origin=web.origin)
        check(t.status == 101, "web: the talk WebSocket with the session (%s)" % t.status)
        t.tone(1.0, 16000)
        busy = api.json("GET", "/api/v1/channels/1/talk")[2]
        check(busy["owner"].startswith("root (web "), "web: talks as its user: %s" % busy["owner"])
        t.close()
        check("talking" in t.states(), "web: talking (%s)" % t.states())
        t = Talker(web_port, 1, cookie=web.cookie, origin="http://elsewhere.example")
        check(t.status == 403, "web: another site's page: 403 (%s)" % t.status)
        t = Talker(web_port, 1)
        check(t.status == 401, "web: no session: 401 (%s)" % t.status)
        time.sleep(1)
        with open(vlog) as f:
            text = f.read()
        check("talk: root (api 127.0.0.1) talks to CAM1 (netip, G.711A)" in text, "the log says who talked")
        check("cam@" not in text, "no camera password in the log")
    finally:
        vd.terminate()
        try:
            vd.wait(15)
        except subprocess.TimeoutExpired:
            vd.kill()
            failures.append("vigild did not stop")
        for pr in procs:
            pr.terminate()
    print("%d failure(s)" % len(failures))
    if failures:
        print("logs in", tmp)
    sys.exit(1 if failures else 0)


if __name__ == "__main__":
    main()
