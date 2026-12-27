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
    cookie, this host's Origin) talks as its user;
  - with Chrome or Chromium installed, the page itself, its microphone a
    fake one playing a 1 kHz tone (--use-fake-device-for-media-stream,
    --use-file-for-fake-audio-capture): the tile's microphone button held
    for 2.5 s at http://127.0.0.1 (a secure context) reaches the NETIP
    camera's speaker as the tone, the level meter moves, a tap talks until
    the next, a camera without talk has no button, a busy camera says who
    talks; and the same page under a name that is not this host (no
    secure context) says the microphone needs https or localhost instead
    of asking for it.
Only the standard library (and the browser). --shots DIR keeps screenshots.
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
from webui_test import Chrome, Web, find_chrome         # noqa: E402


def tone_hz(d, rate):
    """The pitch of a tone by zero crossings, where there is sound: the
    silence padding at the ends, or a dropout on the way (35 ms once, on a
    busy host), is not a wrong pitch. 0 when most of it is silent."""
    win = rate // 200                       # 5 ms
    loud = [max(abs(x) for x in d[i:i + win]) > 500 for i in range(0, len(d), win)]
    cross = sum(1 for i in range(1, len(d)) if loud[i // win] and loud[(i - 1) // win] and
                (d[i - 1] < 0) != (d[i] < 0))
    n = sum(min(win, len(d) - i * win) for i, x in enumerate(loud) if x)
    return cross / 2 / (n / rate) if n > len(d) // 2 else 0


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
    return n / rate, tone_hz(d, rate), max(abs(x) for x in d)


def log_lines(path):
    try:
        with open(path) as f:
            return [json.loads(l) for l in f if l.endswith("\n") and l.strip()]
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
                    # Answered and closed, as a browser does: vigild holds a
                    # talk WebSocket (4 at most) until then, and a later
                    # one was refused with 503 while refused ones lingered.
                    self.ws.close()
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


def tone_wav(path, secs=30, hz=1000, rate=48000):
    w = wave.open(path, "wb")
    w.setnchannels(1)
    w.setsampwidth(2)
    w.setframerate(rate)
    w.writeframes(struct.pack("<%dh" % (secs * rate), *[int(12000 * math.sin(2 * math.pi * hz * i / rate))
                                                         for i in range(secs * rate)]))
    w.close()


def center(c, sel):
    return c.js("(() => { const b = document.querySelector(%s); if (!b) return null; const r = b.getBoundingClientRect();"
                " return [r.left + r.width / 2, r.top + r.height / 2]; })()" % json.dumps(sel))


# Headless Chrome now and then takes no mouse input at all in a page (one
# run in 20 to 40, here and in CI): no event of any kind reaches the
# document. Chrome.mouse_ready() opens such a page again after the login;
# should a press still be lost, the page is what is under test: it is
# given to the button as the pointer events a press makes, and said.
PRESS_JS = """(() => { const b = document.querySelector(%s); if (!b) return false;
  const r = b.getBoundingClientRect(), o = {bubbles: true, cancelable: true, composed: true, button: 0, buttons: %d,
    pointerId: 1, pointerType: 'mouse', isPrimary: true, clientX: r.left + r.width / 2, clientY: r.top + r.height / 2};
  b.dispatchEvent(new PointerEvent('%s', o)); return true; })()"""


def press(c, sel):
    """Press `sel` with the mouse: True through Chrome's input, "js" when
    Chrome dropped it and the pointer events were sent, False if no button."""
    r = center(c, sel)
    if not r:
        return False
    x, y = r
    c.js("window.__down = 0; document.addEventListener('pointerdown', () => ++__down, {capture: true, once: true})")
    c.call("Input.dispatchMouseEvent", type="mouseMoved", x=x, y=y)
    c.call("Input.dispatchMouseEvent", type="mousePressed", x=x, y=y, button="left", clickCount=1)
    if c.wait("window.__down > 0", 2):
        return True
    print("     (Chrome dropped the mouse press: the button gets the pointer events)")
    c.call("Input.dispatchMouseEvent", type="mouseReleased", x=x, y=y, button="left", clickCount=1)
    c.js(PRESS_JS % (json.dumps(sel), 1, "pointerdown"))
    return "js"


def release(c, sel, how):
    if how == "js":
        c.js(PRESS_JS % (json.dumps(sel), 0, "pointerup"))
    elif how:
        x, y = center(c, sel)
        c.call("Input.dispatchMouseEvent", type="mouseReleased", x=x, y=y, button="left", clickCount=1)


def hold(c, sel, ms):
    """Press `sel` with the mouse for `ms`, as a user would."""
    how = press(c, sel)
    time.sleep(ms / 1000)
    release(c, sel, how)
    return bool(how)


def stops(tlog):
    return [l for l in log_lines(tlog) if l["event"] == "stop"]


def browser(web_port, tmp, api, wav, tlog, shots):
    exe = find_chrome()
    if not exe:
        print("skip: no Chrome or Chromium for the page itself")
        return
    tone = os.path.join(tmp, "mic.wav")
    tone_wav(tone)
    c = Chrome(exe, tmp, 1280, 800, ["--use-fake-device-for-media-stream", "--use-fake-ui-for-media-stream",
                                     "--use-file-for-fake-audio-capture=" + tone,
                                     "--host-resolver-rules=MAP vigil-nvr.test 127.0.0.1"])
    try:
        def login(base):
            c.go(base + "/login")
            c.wait("!!document.querySelector('#password')")
            c.js("document.querySelector('#user').value='root'; document.querySelector('#password').value='secret';"
                 "document.querySelector('form').submit()")
            home = "location.pathname === '/' && window.VG && VG.me && VG.me.user === 'root'"
            return c.wait(home) and c.mouse_ready(home)
        check(login("http://127.0.0.1:%d" % web_port), "browser: logged in")
        check(c.js("window.isSecureContext") is True, "browser: http://127.0.0.1 is a secure context")
        # What the page said, kept: a toast is gone after 6 s.
        c.js("window.__toasts = []; { const t = VG.toast; VG.toast = (x, k) => { __toasts.push(x); t(x, k); }; }")
        # Each tile asks whether its camera takes talk; the buttons are
        # counted once all seven cameras have answered, not at the first
        # (a loaded machine: CAM1 alone, "1").
        c.js("window.__probed = new Set(); { const a = VG.api; VG.api = (m, p, b) => a(m, p, b).then((r) => {"
             " const x = /^\\/channels\\/(\\d+)\\/talk\\?/.exec(p); if (x) __probed.add(+x[1]); return r; }); }")
        c.js("VG.store('layout', 9); VG.go('#/live')")
        shown = c.wait("(() => { const b = [...document.querySelectorAll('.tile .btns button.mic')];"
                       " return b.length >= 8 && [1, 2, 3, 4, 5, 6, 7].every((n) => __probed.has(n)) &&"
                       " b.filter(x => !x.classList.contains('hidden'))"
                       ".map(x => x.closest('.tile').dataset.cam).join(','); })()", 20)
        check(shown == "1,2,6", "browser: the microphone on the cameras that take talk (%s)" % shown)
        if shots:
            c.wait("(() => { const v = document.querySelector('.tile[data-cam=\"1\"] video'); return v && v.readyState >= 2; })()", 15)
            c.js("document.querySelectorAll('.tile .btns').forEach(b => b.style.opacity = 1)")
            c.shot(os.path.join(shots, "web-talk-grid-1280x800.png"))
        before = len(stops(tlog))
        c.js("document.querySelector('.tile[data-cam=\"1\"]').dispatchEvent(new MouseEvent('dblclick', {bubbles: true}))")
        c.wait("document.querySelectorAll('.tile').length === 1", 10)
        sel = ".tile[data-cam=\"1\"] button.mic"
        c.wait("!!document.querySelector(%s) && !document.querySelector(%s).classList.contains('hidden')"
               % (json.dumps(sel), json.dumps(sel)), 10)
        if shots:
            c.wait("(() => { const v = document.querySelector('.tile[data-cam=\"1\"] video'); return v && v.readyState >= 2; })()", 15)
        how = press(c, sel)
        t0 = time.time()
        talking = c.wait("(() => { const b = document.querySelector('.tile .talkbar'); return b && !b.classList.contains('hidden')"
                         " && /Talking to CAM1/.test(b.textContent) && b.textContent; })()", 10)
        if not check(talking, "browser: held: %s" % talking):
            print("     toasts: %s; errors: %s" % (c.js("window.__toasts"), c.errors[:3]))
            with open(os.path.join(tmp, "vigild.log")) as f:
                print("".join("     | " + l for l in f.readlines()[-15:]), end="")
        lvl = c.wait("(() => { const i = document.querySelector('.tile .talkbar .meter i'); const w = parseFloat(i.style.width);"
                     " return w > 20 ? w : 0; })()", 10)
        check(lvl, "browser: the level meter moves (%s%%)" % lvl)
        busy = api.json("GET", "/api/v1/channels/1/talk")[2]
        check(busy["busy"] and busy["owner"].startswith("root (web "), "browser: the channel busy, root (web): %s" %
              busy["owner"])
        if shots:
            c.shot(os.path.join(shots, "web-talk-enlarged-1280x800.png"))
        time.sleep(max(0, 2.5 - (time.time() - t0)))
        release(c, sel, how)
        held = time.time() - t0             # 2.5 s, or longer where the waits above were slow
        ok = wait_for(lambda: len(stops(tlog)) > before, 10)
        check(ok, "browser: let go: the camera was told to stop")
        if ok:
            tail = stops(tlog)[-1]["bytes"]
            w = wave.open(wav)
            n = w.getnframes()
            w.setpos(max(0, n - tail))
            d = struct.unpack("<%dh" % tail, w.readframes(tail))
            hz = tone_hz(d[len(d) // 4: len(d) * 3 // 4], 8000)
            check(held - 1 <= tail / 8000 <= held + 1, "browser: %.2f s of the microphone at the camera (held %.1f s)"
                  % (tail / 8000, held))
            check(abs(hz - 1000) < 30, "browser: the fake microphone's 1 kHz tone at the camera: %.1f Hz" % hz)
        check(c.wait("document.querySelector('.tile .talkbar').classList.contains('hidden')", 10), "browser: the bar goes")
        # A tap talks until the next tap.
        hold(c, sel, 100)
        check(c.wait("document.querySelector('.tile').classList.contains('talking')", 10), "browser: a tap keeps talking")
        time.sleep(1)
        check(c.js("document.querySelector('.tile').classList.contains('talking')"), "browser: ... a second after it")
        hold(c, sel, 100)
        check(c.wait("!document.querySelector('.tile').classList.contains('talking')", 10), "browser: a second tap stops")
        wait_for(lambda: not api.json("GET", "/api/v1/channels/1/talk")[2]["busy"], 5)
        # Busy: someone else has CAM1.
        t = Talker(int(api.base.rsplit(":", 1)[1]), 1, auth=api.auth)
        # Long enough to outlast the waits below on a slow machine: closed
        # when done with.
        threading.Thread(target=t.tone, args=(30.0, 8000), daemon=True).start()
        wait_for(lambda: "talking" in t.states(), 10)
        c.js("document.querySelectorAll('#toast div').forEach(d => d.remove())")
        hold(c, sel, 600)
        msg = c.wait("(() => { const d = [...document.querySelectorAll('#toast div')].find(x => /is talking/.test(x.textContent));"
                     " return d && d.textContent; })()", 10)
        check(msg and "root (api" in msg, "browser: busy: %s" % msg)
        n = c.js("[...document.querySelectorAll('#toast div')].filter(x => /is talking/.test(x.textContent)).length")
        check(n == 1, "browser: ... said once (%s)" % n)
        if shots:
            c.shot(os.path.join(shots, "web-talk-busy-1280x800.png"))
        t.close()
        wait_for(lambda: not api.json("GET", "/api/v1/channels/1/talk")[2]["busy"], 5)
        # Not a secure context: a name that is not this host's loopback.
        check(login("http://vigil-nvr.test:%d" % web_port), "browser: logged in as http://vigil-nvr.test")
        check(c.js("window.isSecureContext") is False and c.js("!navigator.mediaDevices"),
              "browser: http://vigil-nvr.test is no secure context, no navigator.mediaDevices")
        c.js("VG.store('layout', 1); VG.go('#/live')")
        sel1 = ".tile[data-cam=\"1\"] button.mic:not(.hidden)"
        c.wait("!!document.querySelector(%s)" % json.dumps(sel1), 10)
        c.js("document.querySelectorAll('#toast div').forEach(d => d.remove())")
        hold(c, sel1, 300)
        msg = c.wait("(() => { const d = [...document.querySelectorAll('#toast div')].find(x => /secure page/.test(x.textContent));"
                     " return d && d.textContent; })()", 5)
        check(msg and "localhost" in msg and "https" in msg, "browser: it says why: %s" % msg)
        if shots:
            c.shot(os.path.join(shots, "web-talk-insecure-1280x800.png"))
        check(not api.json("GET", "/api/v1/channels/1/talk")[2]["busy"], "browser: ... and opened no talk")
        check(not c.errors, "browser: no script errors (%s)" % c.errors[:3])
    finally:
        c.close()


def main():
    vigild, clip = sys.argv[1], sys.argv[2]
    shots = sys.argv[sys.argv.index("--shots") + 1] if "--shots" in sys.argv else None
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
        if not check(wait_for(answers, 30), "vigild answers"):
            sys.exit(1)                 # a plain return would count as passed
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
            ok = wait_for(lambda: any(l["event"] == "stop" for l in log_lines(tlog[name])), 10)
            secs, hz, peak = wav_info(wav[name])
            check(ok and 1.85 <= secs <= 2.25, "CAM%d: %.2f s of sound at the camera (2 s sent)" % (ch, secs))
            check(abs(hz - 1000) < 20 and peak > 6000, "CAM%d: the tone is %.1f Hz at the camera, peak %d" %
                  (ch, hz, peak))
            stop = [l for l in log_lines(tlog[name]) if l["event"] == "stop"][-1]
            check(stop["why"] == "stop", "CAM%d: the camera was told to stop (%s)" % (ch, stop["why"]))
            check(wait_for(lambda: not api.json("GET", "/api/v1/channels/%d/talk" % ch)[2]["busy"], 10),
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
        threading.Thread(target=a.tone, args=(30.0, 8000), daemon=True).start()     # until closed
        wait_for(lambda: "talking" in a.states(), 10)
        b = Talker(api_port, 1, auth=auth)
        wait_for(lambda: b.closed, 10)
        m = b.last()
        check(m.get("state") == "refused" and m.get("owner", "").startswith("root (api ") and "someone else" in
              m.get("error", ""), "a second talker is refused, told who talks: %s" % m)
        check(b.closed, "... and closed")
        a.close()
        check(wait_for(lambda: not api.json("GET", "/api/v1/channels/1/talk")[2]["busy"], 10), "free after the first")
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
            wait_for(lambda: t.closed, 10)
            check(t.last().get("state") == "refused", "CAM%d: refused (%s %s)" % (ch, t.status, t.last().get("error")))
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
        said = "talk: root (api 127.0.0.1) talks to CAM1 (netip, G.711A)"
        wait_for(lambda: said in open(vlog).read(), 10)
        with open(vlog) as f:
            text = f.read()
        check(said in text, "the log says who talked")
        check("cam@" not in text, "no camera password in the log")
        browser(web_port, tmp, api, wav["netip"], tlog["netip"], shots)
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
