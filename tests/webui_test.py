#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""The web interface end to end (src/api/web.c, web_live.c, src/api/web/,
docs/web.md).

    webui_test.py VIGILD DATA_DIR [--shots DIR]

Runs vigild (generic platform: no screen, so no zero channel, which
web_test.py covers) with the web server alone (api.listen empty) and two
fake NETIP cameras, an H.264 one and an H.265 one, and checks:

  - the built-in files: gzip-compressed, an ETag and 304, 406 for a client
    that takes no gzip, 404s, the pages behind the login;
  - the API on port 80 as the session's user: 401 without one, a user's
    permissions enforced by the API (a viewer cannot save settings), a
    change refused without X-Vigil-Request or from another site's page,
    validation errors with their fields, the status WebSocket, closed
    when the session ends;
  - the live video (/live): the track message, an init segment and one
    fragment per frame, put together into a file that ffprobe and ffmpeg
    read as H.264 (and H.265); H.265 refused to a browser that cannot play
    it; the browsers limit; a client that stops reading gets keyframes
    only and is told so;
  - with Chrome or Chromium installed, the pages themselves over the
    DevTools protocol: the login form, the live view playing the H.264
    camera through Media Source Extensions (pixels checked) and saying why
    the H.265 one does not play where the browser cannot, a setting saved
    through its form into vigil.yaml and a validation error shown at its
    field; PTZ from the enlarged tile's panel (the fake camera told to pan),
    a snapshot from a tile, the operation log, and playback of what was
    recorded meanwhile through MSE. Through port 80 also: snapshots, PTZ
    and the logs with their permissions, a configuration export checked as
    an import. With --shots, screenshots at desktop and phone widths.
"""
import base64
import gzip
import http.client as httpc
import json
import os
import re
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import time
import urllib.request

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import web_test as W                     # noqa: E402  the WebSocket client
from test_ports import free_port                  # noqa: E402  one registry for parallel ctest

FAILS = []


def check(cond, what):
    print(("ok   " if cond else "FAIL ") + what, flush=True)
    if not cond:
        FAILS.append(what)
    return cond


def wait_for(pred, secs, step=0.2):
    end = time.time() + secs
    while time.time() < end:
        v = pred()
        if v:
            return v
        time.sleep(step)
    return None


class Web:
    def __init__(self, port):
        self.port, self.cookie = port, None
        self.origin = "http://127.0.0.1:%d" % port

    def req(self, method, path, body=None, headers=None, raw=False):
        c = httpc.HTTPConnection("127.0.0.1", self.port, timeout=20)
        h = {"Host": "127.0.0.1:%d" % self.port}
        if self.cookie:
            h["Cookie"] = self.cookie
        h.update(headers or {})
        if body is not None and not isinstance(body, (bytes, str)):
            body = json.dumps(body)
            h.setdefault("Content-Type", "application/json")
        c.request(method, path, body=body, headers=h)
        r = c.getresponse()
        data = r.read()
        c.close()
        return r.status, {k.lower(): v for k, v in r.getheaders()}, data

    def login(self, user, password):
        from urllib.parse import urlencode
        st, hdr, _ = self.req("POST", "/login", urlencode({"user": user, "password": password}),
                              {"Content-Type": "application/x-www-form-urlencoded", "Origin": self.origin})
        if st == 303:
            self.cookie = hdr.get("set-cookie", "").split(";")[0]
        return st

    def api(self, method, path, body=None, csrf=True, origin=True):
        h = {}
        if csrf:
            h["X-Vigil-Request"] = "1"
        if origin:
            h["Origin"] = self.origin if origin is True else origin
        st, hdr, data = self.req(method, "/api/v1" + path, body, h)
        try:
            doc = json.loads(data) if data else None
        except ValueError:
            doc = None
        return st, doc

    def ws(self, path, origin=True, rcvbuf=0):
        if rcvbuf:
            # A client that stops reading, with a small window: the server's
            # writes to it block once a little is in flight.
            real = socket.create_connection
            def small(addr, timeout=None):
                s = socket.socket()
                s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, rcvbuf)
                s.settimeout(timeout)
                s.connect(addr)
                return s
            socket.create_connection = small
            try:
                return W.Ws("127.0.0.1", self.port, path=path, cookie=self.cookie,
                            origin=self.origin if origin is True else origin)
            finally:
                socket.create_connection = real
        return W.Ws("127.0.0.1", self.port, path=path, cookie=self.cookie,
                    origin=self.origin if origin is True else origin)


class Live:
    """A /live client: collects each tile's track, init and fragments."""

    def __init__(self, ws):
        self.ws = ws
        self.texts, self.tiles = [], {}

    def play(self, tiles, codecs=("h264",)):
        self.ws.send(json.dumps({"t": "play", "codecs": list(codecs), "tiles": tiles}))

    def run(self, secs, until=None):
        end = time.time() + secs
        self.ws.s.settimeout(0.5)
        while time.time() < end:
            try:
                op, data = self.ws.recv()
            except socket.timeout:
                continue
            except (W.WsError, OSError):
                break
            if op == 8:
                break
            if op == 1:
                m = json.loads(data)
                self.texts.append(m)
                if m.get("id") is not None:
                    t = self.tiles.setdefault(m["id"], {"init": None, "frags": [], "msgs": []})
                    t["msgs"].append(m)
            else:
                kind, tid, flags = data[0], data[1], data[2]
                t = self.tiles.setdefault(tid, {"init": None, "frags": [], "msgs": []})
                if kind == ord("I"):
                    t["init"], t["frags"] = data[8:], []
                else:
                    t["frags"].append((flags & 1, data[8:]))
            if until and until(self):
                return True
        return False

    def last(self, type_):
        for m in reversed(self.texts):
            if m.get("type") == type_:
                return m
        return None


class Throttled:
    """A socket read at most `rate` bytes a second."""

    def __init__(self, s, rate):
        self.s, self.rate = s, rate

    def recv(self, n):
        d = self.s.recv(min(n, 2048))
        time.sleep(len(d) / self.rate)
        return d

    def __getattr__(self, name):
        return getattr(self.s, name)


def boxes(b):
    out, off = [], 0
    while off + 8 <= len(b):
        n = struct.unpack(">I", b[off:off + 4])[0]
        out.append(b[off + 4:off + 8].decode("latin1"))
        if n < 8:
            break
        off += n
    return out


def probe(path):
    out = subprocess.run(["ffprobe", "-v", "error", "-select_streams", "v:0", "-count_frames", "-show_entries",
                          "stream=codec_name,width,height,nb_read_frames", "-of", "json", path],
                         capture_output=True, text=True)
    try:
        return json.loads(out.stdout)["streams"][0], out.stderr
    except (ValueError, KeyError, IndexError):
        return {}, out.stderr


def decode_errors(path):
    # the stream's own timebase (90 kHz) for the output: at the frame
    # rate's, two pictures a few ms apart round onto one tick and ffmpeg
    # calls their times non-monotonic, which is its muxer, not the stream
    # (passthrough alone does not change the timebase)
    out = subprocess.run(["ffmpeg", "-v", "error", "-i", path, "-fps_mode", "passthrough", "-enc_time_base", "-1",
                          "-f", "null", "-"], capture_output=True, text=True)
    return out.stderr.strip()


# the digital zoom at 1x (app.js, VG.zoomable): an identity, which Live's
# camera-shape transform follows (app.css), or nothing set yet
DZ_NONE = ("none", "translate(0px, 0px)")

# Playback's timeline pressed and let go at x (page pixels), as a click is
PB_PRESS = ("((x) => { const t = document.querySelector('.pb .tl'), r = document.querySelector('.pb-bar').getBoundingClientRect();"
            " for (const n of ['pointerdown', 'pointerup']) t.dispatchEvent(new PointerEvent(n, {bubbles: true, button: 0, pointerId: 1, pointerType: 'mouse',"
            " clientX: x, clientY: r.top + 5})); })")
# the playhead and the clock written down as they change
PB_TRACE = ("(() => { window.pbt = []; clearInterval(window.pbi); window.pbi = setInterval(() => { const k = document.querySelector('.pb .clock'),"
            " c = document.querySelector('.pb .cursor'), a = document.querySelector('.pb .hours span'); if (!k || !c || !a) return;"
            " const v = [k.textContent.split(' ').pop(), c.style.display, a.textContent].join(' ');"
            " if (v !== pbt[pbt.length - 1]) pbt.push(v); }, 15); })()")

# ---- Chrome over the DevTools protocol ------------------------------------------------------

def find_chrome():
    for n in ("google-chrome", "google-chrome-stable", "chromium", "chromium-browser"):
        p = shutil.which(n)
        if p:
            return p
    return None


class Chrome:
    def __init__(self, exe, tmp, w, h, extra=()):
        self.prof = tempfile.mkdtemp(prefix="chrome-", dir=tmp)
        port = free_port()
        # Only local servers, as the machine is: no proxy (one set for the
        # desktop sent http://vigil-nvr.test, mapped here, to it), and a fake
        # sound output (with a desktop's sound server Chromium could not
        # open, an AudioContext stood still, and talk never got a sample).
        self.p = subprocess.Popen([exe, "--headless=new", "--no-sandbox", "--disable-gpu", "--no-first-run",
                                   "--no-proxy-server", "--disable-audio-output",
                                   "--autoplay-policy=no-user-gesture-required", "--remote-debugging-port=%d" % port,
                                   "--user-data-dir=" + self.prof, "--window-size=%d,%d" % (w, h),
                                   "--hide-scrollbars"] + list(extra) + ["about:blank"],
                                  stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        pages = []
        for _ in range(150):
            try:
                tabs = json.load(urllib.request.urlopen("http://127.0.0.1:%d/json" % port, timeout=1))
                pages = [t for t in tabs if t["type"] == "page"]
                if pages:
                    break
            except OSError:
                pass
            time.sleep(0.2)
        hostport, path = pages[0]["webSocketDebuggerUrl"][len("ws://"):].split("/", 1)
        self.ws = W.Ws(hostport.split(":")[0], int(hostport.split(":")[1]), path="/" + path)
        self.id, self.errors = 0, []
        self.call("Page.enable")
        self.call("Runtime.enable")
        self.size(w, h)

    def size(self, w, h):
        self.call("Emulation.setDeviceMetricsOverride", width=w, height=h, deviceScaleFactor=1, mobile=w < 700)

    def call(self, method, **params):
        self.id += 1
        self.ws.send(json.dumps({"id": self.id, "method": method, "params": params}))
        while True:
            _, data = self.ws.recv()
            m = json.loads(data)
            if m.get("id") == self.id:
                if "error" in m:
                    raise RuntimeError(m["error"])
                return m.get("result", {})
            if m.get("method") == "Runtime.exceptionThrown":
                d = m["params"]["exceptionDetails"]
                self.errors.append((d.get("exception") or {}).get("description") or d.get("text"))

    def js(self, expr):
        r = self.call("Runtime.evaluate", expression=expr, returnByValue=True, awaitPromise=True)
        if "exceptionDetails" in r:
            raise RuntimeError(str(r["exceptionDetails"])[:300])
        return r.get("result", {}).get("value")

    def wait(self, expr, secs=10):
        def f():
            try:
                return self.js(expr)
            except RuntimeError:
                return None
        return wait_for(f, secs)

    def go(self, url):
        self.call("Page.navigate", url=url)

    def mouse_ready(self, ready, secs=20):
        """The page open takes the mouse: call it before the first
        Input.dispatchMouseEvent, with the expression true once the page is
        loaded. On a busy machine headless Chrome now and then opens a page
        that never gets a mouse event, though Chrome answers each as done
        and the page is visible, focused and drawn; a reload keeps it so, a
        blank page and back does not. The pointer is left in the corner."""
        for again in range(4):
            if again:
                print("     (Chrome gives the page no mouse: opened again)")
                url = self.js("location.href")
                self.go("about:blank")
                self.wait("location.href === 'about:blank'", secs)
                self.go(url)
                self.wait("location.href !== 'about:blank' && document.readyState === 'complete' && (%s)" % ready, secs)
            self.js("window.__mouse = 0; document.addEventListener('mousemove', () => ++window.__mouse, {capture: true, once: true})")
            for x in (2, 1):
                self.call("Input.dispatchMouseEvent", type="mouseMoved", x=x, y=1)
            if self.wait("window.__mouse > 0", 3):
                return True
        return False

    def shot(self, path):
        with open(path, "wb") as f:
            f.write(base64.b64decode(self.call("Page.captureScreenshot", format="png")["data"]))

    def close(self):
        try:
            self.ws.close()
        except OSError:
            pass
        self.p.terminate()
        try:
            self.p.wait(5)
        except subprocess.TimeoutExpired:
            self.p.kill()
        shutil.rmtree(self.prof, ignore_errors=True)


# A tile's video, drawn into a canvas: how much of it is not black.
VIDEO_LIT = """(() => { const v = document.querySelector('.tile[data-cam="%d"] video');
  if (!v || v.readyState < 2 || !v.videoWidth) return -1;
  const c = document.createElement('canvas'); c.width = 64; c.height = 36;
  const x = c.getContext('2d'); x.drawImage(v, 0, 0, 64, 36);
  const d = x.getImageData(0, 0, 64, 36).data; let lit = 0;
  for (let i = 0; i < d.length; i += 4) if (d[i] + d[i + 1] + d[i + 2] > 60) ++lit;
  return lit / (64 * 36); })()"""


def browser(port, tmp, cfg_path, file_config, shots):
    exe = find_chrome()
    if not exe:
        print("skip: no Chrome or Chromium for the pages themselves")
        return
    base = "http://127.0.0.1:%d" % port
    c = Chrome(exe, tmp, 1280, 800)
    try:
        c.go(base + "/")
        check(c.wait("location.pathname === '/login' && !!document.querySelector('#password')"), "browser: / goes to the login form")
        # Its languages: a script of its own, as the page's policy runs none inside it.
        langs = c.wait("(() => { const s = document.querySelector('.langs select');"
                       " return s && s.options.length ? [...s.options].map((o) => o.textContent).join() + ':' + s.value : ''; })()")
        check(langs == "English,Español,Português,Русский,简体中文:en", "browser: the login form offers the languages (%s)" % langs)
        c.js("(() => { const s = document.querySelector('.langs select'); s.value = 'ru'; s.dispatchEvent(new Event('change')); })()")
        check(c.wait("document.querySelector('button').textContent === 'Вход' && /Пароль/.test(document.body.textContent)"),
              "browser: the login form in the language chosen on it")
        check(c.js("document.querySelector('.langs select').value") == "ru", "browser: ... and its drop-down says so")
        c.js("document.cookie = 'vigil_lang=; Path=/; Max-Age=0'")
        c.go(base + "/login")
        check(c.wait("document.querySelector('button').textContent === 'Sign in'"), "browser: ... and in the recorder's again")
        # The name and "stay signed in" are there again after a failed try, the password is not
        c.js("document.querySelector('#user').value='root'; document.querySelector('#password').value='mistyped';"
             "document.querySelector('#remember').checked = true; document.querySelector('button').click()")
        check(c.wait("!!document.querySelector('.err') && document.querySelector('#user').value === 'root' && "
                     "document.querySelector('#remember').checked && document.activeElement.id === 'password'") and
              c.js("document.querySelector('#password').value + '|' + JSON.stringify({...localStorage})").count("mistyped") == 0,
              "browser: after a wrong password the name and the choice stay, the password is not kept")
        c.js("document.querySelector('#password').value='testpw'; document.querySelector('button').click()")
        check(c.wait("location.pathname === '/' && window.VG && VG.me && VG.me.user === 'root'"), "browser: logged in")
        check(c.wait("location.hash === '#/live'", 10), "browser: a login lands on Live (%s)" % c.js("location.hash"))
        codecs = c.js("VG.playable()")
        check("h264" in codecs, "browser: Media Source Extensions play H.264 (%s)" % codecs)
        c.js("VG.store('layout', 4); location.hash = '#/live'")
        lit = c.wait("(() => { const v = %s; return v > 0.3 ? v : 0; })()" % (VIDEO_LIT % 1), 20)
        check(lit, "browser: CAM1 (H.264) plays through MSE, its picture not black (%s lit)" % lit)
        t0 = c.js("document.querySelector('.tile[data-cam=\"1\"] video').currentTime")
        time.sleep(2)
        t1 = c.js("document.querySelector('.tile[data-cam=\"1\"] video').currentTime")
        check(t1 - t0 > 1.0, "browser: ... and keeps playing (%.2f s in 2 s)" % (t1 - t0))
        lag = c.js("(() => { const v = document.querySelector('.tile[data-cam=\"1\"] video'); const b = v.buffered;"
                   " return b.end(b.length - 1) - v.currentTime; })()")
        check(lag is not None and lag < 1.5, "browser: close to live (%.2f s behind the newest picture)" % (lag or -1))
        if "h265" in codecs:
            lit2 = c.wait("(() => { const v = %s; return v > 0.3 ? v : 0; })()" % (VIDEO_LIT % 2), 20)
            check(lit2, "browser: CAM2 (H.265) plays where the browser decodes H.265 (%s)" % lit2)
        elif c.js("VG.hevcAvailable()"):
            # no H.265 in the browser: OpenIPC's hevc-wasm, served by vigild, paints a canvas
            soft = c.wait("(() => { const t = document.querySelector('.tile[data-cam=\"2\"]');"
                          " const m = t && t.querySelector('.msg'); return !!(t && t.querySelector('canvas.soft') &&"
                          " m && m.classList.contains('hidden') && t.querySelector('video').classList.contains('hidden')); })()", 25)
            check(soft, "browser: CAM2 (H.265) plays through the software decoder (its canvas shown, a picture painted)")
            fr = c.wait("(() => { const v = document.querySelector('.tile[data-cam=\"2\"] canvas.soft');"
                        " return v && +v.dataset.frames > 25 ? +v.dataset.frames : 0; })()", 15)
            check(fr, "browser: ... and goes on decoding (%s pictures)" % fr)
            note = c.js("document.querySelector('.live .tools').textContent")
            check("H.265 SW" in (note or ""), "browser: ... and the bar says so (H.265 SW)")
        else:
            msg = c.wait("(() => { const m = document.querySelector('.tile[data-cam=\"2\"] .msg');"
                         " return m && /H\\.265/.test(m.textContent) ? m.textContent : ''; })()", 15)
            check(msg and "Console" in msg, "browser: CAM2 (H.265) says why it does not play here (%s)" % msg)
        names = c.js("[...document.querySelectorAll('.tile .name')].map(e => e.textContent).join(',')")
        check(names.startswith("Front,Back"), "browser: the tiles' names (%s)" % names)
        # Auto: a camera that draws a name itself (the status' own_name)
        own = c.js("""(() => { const n = [...document.querySelectorAll('.tile .name')].slice(0, 2), ch = VG.status.channels;
          const was = ch.slice(0, 2).map((x) => x.own_name);
          const say = (a, b) => { ch[0].own_name = a; ch[1].own_name = b; VG.emit('status', VG.status);
            return n.map((e) => (e.offsetParent ? e.textContent : '-')).join(','); };
          const s = say(true, false) + ' ' + say(false, false); say(was[0], was[1]); return s; })()""")
        check(own == "-,Back Front,Back", "browser: no name of ours over the camera's own (%s)" % own)
        if shots:
            c.shot(os.path.join(shots, "webui-live-1280x800.png"))
        # enlarged: one tile, the main stream
        c.js("document.querySelector('.tile[data-cam=\"1\"]').dispatchEvent(new MouseEvent('dblclick', {bubbles: true}))")
        info = c.wait("(() => { const t = document.querySelectorAll('.tile'); return t.length === 1 && "
                      "/640/.test(t[0].querySelector('.info').textContent) && !/sub/.test(t[0].querySelector('.info').textContent)"
                      " && t[0].querySelector('.info').textContent; })()", 15)
        check(info, "browser: enlarged, one tile with the main stream (%s)" % info)
        lit = c.wait("(() => { const v = %s; return v > 0.3 ? v : 0; })()" % (VIDEO_LIT % 1), 20)
        check(lit, "browser: ... playing")
        if shots:
            c.shot(os.path.join(shots, "webui-enlarged-1280x800.png"))

        # PTZ on the enlarged tile: a button held moves the camera
        c.js("VG.go('#/live')")              # the same hash: the page again, the grid
        c.wait("document.querySelectorAll('.tile').length === 4", 10)
        c.js("document.querySelector('.tile[data-cam=\"1\"]').dispatchEvent(new MouseEvent('dblclick', {bubbles: true}))")
        # no pad until asked: the tile's PTZ button opens it
        c.wait("!!document.querySelector('.tile button[title^=\"PTZ\"]')", 10)
        check(not c.js("!!document.querySelector('.ptz')"), "browser: no PTZ pad on the enlarged tile until asked")
        c.js("document.querySelector('.tile button[title^=\"PTZ\"]').click()")
        ok = c.wait("!!document.querySelector('.ptz button[title=\"Pan and tilt\"]')", 15)
        check(ok, "browser: the PTZ panel on the enlarged PTZ camera (%s)" % (
            "" if ok else json.dumps(c.js("VG.api('GET', '/channels/1/ptz').then(r => r.data)"))))
        if ok:
            c.js("(() => { const b = [...document.querySelectorAll('.ptz button')].find(x => x.textContent === '\u2192');"
                 " b.dispatchEvent(new PointerEvent('pointerdown', {bubbles: true}));"
                 " setTimeout(() => b.dispatchEvent(new PointerEvent('pointerup', {bubbles: true})), 900); })()")
            moved = wait_for(lambda: os.path.exists(tmp + "/ptz.log") and "Right" in open(tmp + "/ptz.log").read(), 8)
            check(moved, "browser: held right: the camera was told to pan right")
            if shots:
                c.shot(os.path.join(shots, "webui-ptz-1280x800.png"))
        # a snapshot from a tile's button
        c.js("document.querySelector('.tile .btns button[title^=\"Snapshot\"]').click()")
        check(c.wait("[...document.querySelectorAll('#toast div')].some(d => /snapshot \\(camera/.test(d.textContent))", 10),
              "browser: the snapshot button gets the camera's JPEG")
        # the logs
        c.js("location.hash = '#/logs/operations'")
        n = c.wait("(() => { const r = document.querySelectorAll('table.t tbody tr'); return r.length; })()", 10)
        check(n and n > 0, "browser: the operation log (%s rows)" % n)
        if shots:
            c.shot(os.path.join(shots, "webui-logs-1280x800.png"))
        # playback: what was recorded since vigild started
        c.js("location.hash = '#/playback'")
        c.wait("(() => { const b = document.querySelector('.pb-bar'); return b && b.querySelector('.sp-rec'); })()", 15)
        c.js("(() => { const b = document.querySelector('.pb-bar');"
             " const s = [...b.querySelectorAll('.sp-rec')].pop();"
             " const r = s.getBoundingClientRect(); " + PB_PRESS + "(r.left + r.width / 2); })()")
        pt = c.wait("(() => { const v = document.querySelector('.pb video'); return v && v.readyState >= 2 && v.currentTime > 0 && v.currentTime; })()", 20)
        check(pt, "browser: playback plays a recorded span through MSE (at %s s; %s)" % (
            pt, "" if pt else c.js("[...document.querySelectorAll('.pb .muted')].map(x => x.textContent).join(' | ')")))
        lit = c.js("(() => { const v = document.querySelector('.pb video'); const x = document.createElement('canvas'); x.width = 32; x.height = 18;"
                   " const g = x.getContext('2d'); g.drawImage(v, 0, 0, 32, 18); const d = g.getImageData(0, 0, 32, 18).data; let n = 0;"
                   " for (let i = 0; i < d.length; i += 4) if (d[i] + d[i+1] + d[i+2] > 60) ++n; return n / 576; })()")
        check(lit and lit > 0.3, "browser: ... its picture not black (%s)" % lit)
        # 32x through MSE: re-timed past the browser's playbackRate, keyframes (the test camera's GOP is short)
        clk = lambda: c.js("document.querySelector('.pb .clock').textContent")
        secs = lambda c_: sum(int(x) * m for x, m in zip(c_.split()[-1].split(":"), (3600, 60, 1)))
        for _ in range(5):
            c.js("document.querySelector('.ctl button[title=\"Faster\"]').click()")
        c.js("(() => { const b = document.querySelector('.pb-bar'); const s = b.querySelector('.sp-rec');"
             " const r = s.getBoundingClientRect(); " + PB_PRESS + "(r.left + 1); })()")
        st32 = c.wait("(() => { const v = document.querySelector('.pb video'); return v && v.readyState >= 2 && v.playbackRate > 1 ?"
                      " JSON.stringify({rate: v.playbackRate, mode: document.querySelector('.ctl .speed').textContent}) : ''; })()", 15)
        a32 = clk()
        time.sleep(1)
        b32 = clk()
        check(st32 and json.loads(st32)["rate"] <= 16 and a32 and b32 and secs(b32) - secs(a32) >= 8,
              "browser: 32x through MSE: playbackRate within the browser's, re-timed, fast (%s; %s -> %s in 1 s)" % (st32, a32, b32))
        for _ in range(5):
            c.js("document.querySelector('.ctl button[title=\"Slower\"]').click()")
        if shots:
            c.shot(os.path.join(shots, "webui-playback-playing-1280x800.png"))
        # CAM2's H.265 recording, where the browser has no H.265: the software decoder, paced
        if "h265" not in codecs and c.js("VG.hevcAvailable()"):
            # the buttons add and take out cameras (up to four, as the screen's): CAM2 alone
            c.js("document.querySelector('.chpick button[title^=\"D02\"]').click()")
            c.js("document.querySelector('.chpick button[title^=\"D01\"]').click()")
            c.wait("(() => { const b = document.querySelector('.pb-bar'); return b && b.querySelector('.sp-rec'); })()", 15)
            c.js("(() => { const b = document.querySelector('.pb-bar');"
                 " const s = [...b.querySelectorAll('.sp-rec')].pop();"
                 " const r = s.getBoundingClientRect(); " + PB_PRESS + "(r.left + r.width / 2); })()")
            frames = "(() => { const v = document.querySelector('.pb canvas.soft'); return v ? +(v.dataset.frames || 0) : -1; })()"
            f0 = c.wait("(() => { const n = %s; return n > 5 ? n : 0; })()" % frames, 20)
            clk0 = c.js("document.querySelector('.pb .clock').textContent")
            time.sleep(3)
            f1, clk1 = c.js(frames), c.js("document.querySelector('.pb .clock').textContent")
            secs = lambda c_: sum(int(x) * m for x, m in zip(c_.split()[-1].split(":"), (3600, 60, 1)))
            check(f0 and f1 > f0 and 2 <= secs(clk1) - secs(clk0) <= 4,
                  "browser: CAM2's H.265 recording plays through the software decoder, at its pace (%s more pictures; %s -> %s)" % (
                      (f1 - f0) if f0 else f0, clk0, clk1))
            vis = c.js("document.querySelector('.pb video').classList.contains('hidden')")
            check(vis, "browser: ... its canvas shown in the video's place")
            if shots:
                c.shot(os.path.join(shots, "webui-playback-h265-1280x800.png"))
            c.js("document.querySelector('.ctl button[title=\"Play or pause\"]').click()")
            time.sleep(2.5)                 # the decoder tells its count every 2 s
            p0 = c.js(frames)
            time.sleep(3)
            check(c.js(frames) - p0 <= 2, "browser: ... and pauses (%s pictures in 3 s paused)" % (c.js(frames) - p0))
            # fast: 8x is keyframes only (fragments keys=1), from the start of the recording
            c.js("document.querySelector('.ctl button[title=\"Play or pause\"]').click(); performance.clearResourceTimings()")
            for _ in range(3):
                c.js("document.querySelector('.ctl button[title=\"Faster\"]').click()")
            c.js("(() => { const b = document.querySelector('.pb-bar'); const s = b.querySelector('.sp-rec');"
                 " const r = s.getBoundingClientRect(); " + PB_PRESS + "(r.left + 1); })()")
            k0 = c.wait("(() => { const t = document.querySelector('.pb .clock').textContent;"
                        " return document.querySelector('.pb canvas.soft') && t ? t : ''; })()", 15)
            time.sleep(2)
            k1 = c.js("document.querySelector('.pb .clock').textContent")
            mode8 = c.js("document.querySelector('.ctl .speed').textContent")
            check(k0 and secs(k1) - secs(k0) >= 6 and mode8,
                  "browser: 8x in software, fast (%s: %s -> %s in 2 s)" % (mode8, k0, k1))
            c.js("document.querySelector('.ctl button[title=\"Slower\"]').click();"
                 " document.querySelector('.ctl button[title=\"Slower\"]').click();"
                 " document.querySelector('.ctl button[title=\"Slower\"]').click()")

        # a setting through its form
        c.js("location.hash = '#/settings/storage/basic'")
        check(c.wait("!!document.querySelector('.row[data-path=\"record.images_pct\"] input')"), "browser: Recording's form")
        c.js("(() => { const i = document.querySelector('.row[data-path=\"record.images_pct\"] input'); i.value = '50';"
             " [...document.querySelectorAll('button')].find(b => b.textContent === 'Save').click(); })()")
        err = c.wait("(() => { const e = document.querySelector('.row[data-path=\"record.images_pct\"] .err');"
                     " return e && e.textContent; })()", 10)
        check(err and "out of range" in err, "browser: a bad value: the API's error at its field (%s)" % err)
        c.js("(() => { const i = document.querySelector('.row[data-path=\"record.images_pct\"] input'); i.value = '2';"
             " [...document.querySelectorAll('button')].find(b => b.textContent === 'Save').click(); })()")
        ok = c.wait("[...document.querySelectorAll('#toast div')].some(d => d.textContent === 'Saved')", 10)
        check(ok and wait_for(lambda: file_config().get("record", {}).get("images_pct") == 2, 5),
              "browser: saved through the form: vigil.yaml has record.images_pct 2")
        check(not c.js("['segment', 'keep', 'chunk_mb', 'pool_mb'].some(k => document.querySelector('.row[data-path=\"record.' + k + '\"]'))"),
              "browser: Storage > Basic shows what the screen's does, no Advanced part")
        hidden = c.js("['path', 'allow_rootfs', 'sub_share'].filter(k => document.querySelector("
                      "'.row[data-path=\"record.' + k + '\"]')).join(',')")
        rp = file_config().get("record", {}).get("path")
        check(hidden == "" and rp, "browser: no recording directory, root filesystem or sub-streams' share on "
              "Recording (%r), record.path kept as it was (%s)" % (hidden, rp))
        # Record mode: CAM1's sub stream Auto, then Stop again
        c.js("location.hash = '#/settings/storage/recmode'")
        check(c.wait("!!document.querySelector('.pane input[name=\"record_sub-0\"][value=auto]')"),
              "browser: Record mode's table")
        pick = ("(() => { const b = document.querySelector('.pane input[name=\"record_sub-%s\"][value=%s]'); b.checked = true;"
                " b.dispatchEvent(new Event('change')); [...document.querySelectorAll('button')].find(x => x.textContent === 'Save').click(); })()")
        c.js(pick % ("0", "auto"))
        check(wait_for(lambda: (file_config().get("cameras") or [{}])[0].get("record_sub") == "auto", 5),
              "browser: CAM1's sub stream Auto: vigil.yaml has cameras[0].record_sub auto")
        c.js(pick % ("all", "stop"))
        check(wait_for(lambda: (file_config().get("cameras") or [{}])[0].get("record_sub") == "stop", 5),
              "browser: All, Stop: and stop again")
        # two Saves at once (Auto, then Stop before the first is back): the second is not lost
        c.js("(%s, %s)" % (pick % ("all", "auto"), pick % ("all", "stop")))
        time.sleep(1.5)
        check(wait_for(lambda: (file_config().get("cameras") or [{}])[0].get("record_sub") == "stop", 5),
              "browser: two quick Saves, Auto then Stop: Stop kept (%s)" % (file_config().get("cameras") or [{}])[0].get("record_sub"))
        # the Channels' order: CAM1 down to channel 2 and back, its camera and settings with it
        cam0 = lambda: (file_config().get("cameras") or [{}])[0]
        port1 = cam0().get("port")
        c.js("location.hash = '#/settings/camera/channels'")
        check(c.wait("!!document.querySelector('button[title=\"Move CAM1 down\"]')", 10) and
              c.js("document.querySelector('button[title=\"Move CAM1 up\"]').disabled") is True,
              "browser: Channels has the order arrows, CAM1 cannot go up")
        c.js("document.querySelector('button[title=\"Move CAM1 down\"]').click()")
        check(wait_for(lambda: cam0().get("port") not in (None, port1) and
                       (file_config().get("cameras") or [{}, {}])[1].get("port") == port1, 5),
              "browser: CAM1 moved down: vigil.yaml has its camera second")
        c.wait("!!document.querySelector('button[title=\"Move CAM2 up\"]')", 5)
        c.js("document.querySelector('button[title=\"Move CAM2 up\"]').click()")
        check(wait_for(lambda: cam0().get("port") == port1 and cam0().get("record_sub") == "stop", 5),
              "browser: and back up, its settings with it")
        # the Schedule: CAM1's Saturday erased from its Record week's continuous row
        c.js("location.hash = '#/settings/storage/schedule'")
        check(c.wait("!!document.querySelector('.pane table.sched td[title=\"Sat Continuous 00:00\"]')"),
              "browser: Schedule's grid, a row per kind of event")
        c.js("(() => { [...document.querySelectorAll('.pane button')].find(x => x.textContent === 'Erase').click();"
             " const td = document.querySelector('.pane table.sched td[title=\"Sat Continuous 00:00\"]');"
             " td.dispatchEvent(new PointerEvent('pointerdown', { bubbles: true })); window.dispatchEvent(new PointerEvent('pointerup'));"
             " [...document.querySelectorAll('button')].find(x => x.textContent === 'Save').click(); })()")
        sched_ok = lambda: any(e.get("camera") == 1 and e.get("event") == "continuous" and (e.get("sat") or "").startswith("-C")
                               for e in (file_config().get("schedule") or []))
        check(wait_for(sched_ok, 5), "browser: saved: CAM1's Record week, Saturday 00:00 not continuous")
        c.js("(() => { [...document.querySelectorAll('.pane button')].find(x => x.textContent === 'Always').click();"
             " [...document.querySelectorAll('button')].find(x => x.textContent === 'Save').click(); })()")
        check(wait_for(lambda: not (file_config().get("schedule") or []), 5), "browser: Always: no entry again")
        # a page of several parts of one section (OSD: four parts of display)
        c.js("location.hash = '#/settings/display/osd'")
        c.wait("!!document.querySelector('.row[data-path=\"display.clock_position\"] select')")
        c.js("(() => { const s = document.querySelector('.row[data-path=\"display.clock_position\"] select'); s.value = 'top-left';"
             " [...document.querySelectorAll('button')].find(b => b.textContent === 'Save').click(); })()")
        check(wait_for(lambda: file_config().get("display", {}).get("clock_position") == "top-left", 8),
              "browser: OSD's first part saved with the others (display.clock_position top-left)")
        # Display mirrors the screen (ui_set_display.c): its sections, rows, helps and option names
        heads = "[...document.querySelectorAll('.pane h4')].map(x => x.textContent).join()"
        labels = "[...document.querySelectorAll('.pane .row label')].map(x => x.textContent).join()"
        opts = lambda p: ("[...document.querySelectorAll('.row[data-path=\"%s\"] option')].map(o => o.textContent).join()" % p)
        check(c.js(heads) == "Clock,Camera names,Status icons,Video,Tiles", "browser: OSD's sections as the screen's (%s)" % c.js(heads))
        check(c.js(labels) == "Position,Size,Background,Date,Time,Position,Size,Background,REC,Alarms,Position,Background,"
              "Video aspect,Lines between tiles,Alarm frame", "browser: OSD's rows as the screen's (%s)" % c.js(labels))
        check(c.js(opts("display.clock_position")).split(",")[3] == "Top right" and
              c.js(opts("ui.time_format")) == "24-hour,12-hour (AM/PM)" and
              c.js(opts("display.video_aspect")) == "Fit (keep its shape),Stretch to the tile,Fill (crop to the tile)",
              "browser: OSD's option names as the screen's (%s)" % c.js(opts("ui.time_format")))
        c.js("(() => { const s = document.querySelector('.row[data-path=\"ui.time_format\"] select'); s.value = '12h';"
             " const d = document.querySelector('.row[data-path=\"ui.date_format\"] select'); d.value = 'DD.MM.YYYY';"
             " [...document.querySelectorAll('button')].find(b => b.textContent === 'Save').click(); })()")
        check(wait_for(lambda: file_config().get("ui", {}).get("time_format") == "12h" and
                       file_config().get("ui", {}).get("date_format") == "DD.MM.YYYY", 8),
              "browser: OSD's Date and Time saved to ui (12h, DD.MM.YYYY)")
        # ... and every page in them at once: the bar's clock, the fields of
        # General (a date typed as chosen, or as ISO's; its value ISO), a
        # time typed either way; saved back there, the page drawn again
        check(c.wait("/^\\d\\d\\.\\d\\d\\.\\d{4}\\s+\\d{1,2}:\\d\\d:\\d\\d\\s[AP]M$/.test(document.getElementById('clock').textContent)", 5),
              "browser: the clock as 25.12.2026 2:32:05 PM (%s)" % c.js("document.getElementById('clock').textContent"))
        c.js("location.hash = '#/settings/system/general'")
        check(c.wait("!!document.querySelector('.dfield input[type=text]')", 8), "browser: General's date field")
        typed = lambda v: c.js("(() => { const f = document.querySelector('.dfield'), i = f.querySelector('input[type=text]'); i.value = '%s';"
                               " i.dispatchEvent(new Event('change', {bubbles: true})); return f.value + ' ' + i.value; })()" % v)
        got = [typed("05.03.2026"), typed("2026-04-06"), typed("31.02.2026")]
        check(got == ["2026-03-05 05.03.2026", "2026-04-06 06.04.2026", "2026-04-06 31.02.2026"], "browser: ... a date typed, one that is none refused (%s)" % got)
        times = c.js("['2:30 PM', '14:30', '1430', '12:00 am', '12:00 pm', '24:00', '13:00 PM', 'x'].map((t) => String(VG.fmt.readTime(t))).join()")
        check(times == "52200,52200,52200,0,43200,null,null,null", "browser: ... times typed (%s)" % times)
        c.js("(() => { const s = document.querySelector('.row[data-path=\"ui.time_format\"] select'); s.value = '24h';"
             " const d = document.querySelector('.row[data-path=\"ui.date_format\"] select'); d.value = 'YYYY-MM-DD';"
             " [...document.querySelectorAll('button')].find(b => b.textContent === 'Save').click(); })()")
        check(c.wait("/^\\d{4}-\\d\\d-\\d\\d$/.test((document.querySelector('.dfield input[type=text]') || {}).value)", 8),
              "browser: ... back to 24h and YYYY-MM-DD: the page in them")
        # Output on the generic board: a made-up output of two modes
        # (VIGIL_GENERIC_OUTPUTS) and nothing else, so only Output and Menus,
        # as the screen shows them for it
        c.js("location.hash = '#/settings/display/output'")
        c.wait("document.querySelector('.set .pane').dataset.rendered === 'ok'")
        check(c.wait("%s === 'Output,Menus'" % heads, 8), "browser: Output's sections, those the board has (%s)" % c.js(heads))
        shown = ("[...document.querySelectorAll('.pane .row:not(.hidden) label')].map(x => x.textContent).join()")
        check(c.wait("%s === 'In use,Resolution,UI size'" % shown, 5) and
              not c.js("!!document.querySelector('.row[data-path=\"display.hdmi_mute\"]')"),
              "browser: Output's rows as the screen's: In use, Resolution, UI size (%s)" % c.js(shown))
        check(c.js(opts("display.ui_scale")) == "100 %,90 %,80 %,70 %", "browser: UI size 100/90/80/70 %% (%s)" % c.js(opts("display.ui_scale")))
        inuse = "(document.querySelector('.pane .inuse') || {}).textContent"
        check(c.js(opts("display.output")) == "Auto (1920 x 1080, 60 Hz),1920 x 1080, 60 Hz,1280 x 720, 60 Hz" and
              c.js(inuse) == "1920 x 1080, 60 Hz" and
              c.js("[...document.querySelectorAll('.pane p.note')].some(p => /^The menus keep their layout/.test(p.textContent))"),
              "browser: Resolution's modes and Auto as the screen names them, In use, the note (%s | %s)" % (c.js(opts("display.output")), c.js(inuse)))
        out0 = file_config().get("display", {}).get("output")
        save_out = ("(() => { const s = document.querySelector('.row[data-path=\"display.output\"] select'); s.value = '1280x720@60';"
                    " [...document.querySelectorAll('button')].find(b => b.textContent === 'Save').click(); })()")
        c.js(save_out)
        check(c.wait("[...document.querySelectorAll('.ask h3')].some(x => x.textContent === 'Keep this resolution (1280 x 720, 60 Hz)?')", 8) and
              c.wait("%s === '1280 x 720, 60 Hz'" % inuse, 5) and file_config().get("display", {}).get("output") == out0,
              "browser: a new resolution tried, in use, not saved, then Keep this resolution?")
        c.js("[...document.querySelectorAll('.ask button')].find(b => b.textContent === 'Undo').click()")
        check(c.wait("!document.querySelector('.ask') && %s === '1920 x 1080, 60 Hz'" % inuse, 8) and
              file_config().get("display", {}).get("output") == out0, "browser: Undo: the old one back, nothing saved")
        c.js(save_out)
        c.wait("[...document.querySelectorAll('.ask button')].some(b => b.textContent === 'Keep')", 8)
        c.js("[...document.querySelectorAll('.ask button')].find(b => b.textContent === 'Keep').click()")
        check(wait_for(lambda: file_config().get("display", {}).get("output") == "1280x720@60", 8) and
              c.wait("%s === '1280 x 720, 60 Hz'" % inuse, 5), "browser: Keep: saved, in use")
        # P2P: a network added through its form, listed with its client's state
        c.js("location.hash = '#/settings/network/p2p'")
        check(c.wait("[...document.querySelectorAll('.pane p')].some(p => p.textContent === 'No networks yet.')", 10),
              "browser: P2P, no networks yet")
        c.js("[...document.querySelectorAll('.pane button')].find(b => b.textContent.trim() === 'Add').click()")
        c.wait("!!document.querySelector('.row[data-path=\"network\"] input')")
        c.js("(() => { const set = (k, v) => { document.querySelector('.row[data-path=\"' + k + '\"] input').value = v; };"
             " set('name', 'office'); set('server', 'vpn.example.org'); set('network', 'north site cameras 42');"
             " [...document.querySelectorAll('.pane button')].find(b => b.textContent === 'Save').click(); })()")
        listed = c.wait("[...document.querySelectorAll('.pane td')].some(t => t.textContent === 'office')", 10)
        fc = file_config() if listed else {}
        check(listed and [x.get("name") for x in fc.get("p2p", [])] == ["office"] and
              "north site" not in open(cfg_path).read(), "browser: P2P network added, listed, its name sealed")
        if shots:
            c.shot(os.path.join(shots, "webui-p2p-1280x800.png"))
        c.js("(() => { window.confirm = () => true;"
             " [...document.querySelectorAll('.pane button')].find(b => b.textContent === 'Remove').click(); })()")
        check(wait_for(lambda: file_config().get("p2p") == [], 8), "browser: P2P network removed")
        # RTMP: a push added through its form (every channel in its list),
        # listed with its state; its key sealed; removed after the question
        c.js("location.hash = '#/settings/network/rtmp'")
        check(c.wait("[...document.querySelectorAll('.pane p')].some(p => p.textContent === 'No pushes yet.')", 10),
              "browser: RTMP, no pushes yet")
        c.js("[...document.querySelectorAll('.pane button')].find(b => b.textContent.trim() === 'Add').click()")
        c.wait("!!document.querySelector('.row[data-path=\"rtmp_push.url\"] input')")
        n_opts = c.js("document.querySelector('.row[data-path=\"rtmp_push.channel\"] select').options.length")
        c.js("(() => { const set = (k, v) => { document.querySelector('.row[data-path=\"rtmp_push.' + k + '\"] input').value = v; };"
             " set('name', 'youtube'); set('url', 'rtmp://a.rtmp.youtube.com/live2'); set('key', 'abcd-efgh-ijkl');"
             " document.querySelector('.row[data-path=\"rtmp_push.channel\"] select').value = '2';"
             " [...document.querySelectorAll('.pane button')].find(b => b.textContent === 'Save').click(); })()")
        listed = c.wait("[...document.querySelectorAll('.pane td')].some(t => t.textContent === 'youtube')", 10)
        fc = file_config() if listed else {}
        pushes = fc.get("rtmp_push", [])
        check(listed and [x.get("name") for x in pushes] == ["youtube"] and pushes[0].get("channel") == 2 and
              int(n_opts or 0) >= 2 and "abcd-efgh" not in open(cfg_path).read(),
              "browser: RTMP push added (channel 2 of %s), listed, its key sealed" % n_opts)
        if shots:
            c.shot(os.path.join(shots, "webui-rtmp-1280x800.png"))
        c.js("(() => { window.confirm = () => true;"
             " [...document.querySelectorAll('.pane button')].find(b => b.textContent === 'Remove').click(); })()")
        check(wait_for(lambda: file_config().get("rtmp_push") == [], 8), "browser: RTMP push removed")
        # Webhooks: one added through its form, listed; its token sealed; removed after the question
        c.js("location.hash = '#/settings/network/hooks'")
        check(c.wait("[...document.querySelectorAll('.pane p')].some(p => /^No webhook yet/.test(p.textContent))", 10),
              "browser: Webhooks, none yet")
        c.js("[...document.querySelectorAll('.pane button')].find(b => b.textContent.trim() === 'Add webhook').click()")
        c.wait("!!document.querySelector('.row[data-path=\"hooks[].url\"] input, .row[data-path=\"url\"] input')")
        c.js("(() => { const q = (k) => document.querySelector('.row[data-path=\"hooks[].' + k + '\"] input, .row[data-path=\"' + k + '\"] input');"
             " const set = (k, v) => { q(k).value = v; q(k).dispatchEvent(new Event('input')); };"
             " set('name', 'ha'); set('url', 'http://127.0.0.1:9/api/webhook/{event}'); set('token', 'HaT0kenXyz');"
             " const a = document.querySelector('.row[data-path=\"hooks[].auth\"] select, .row[data-path=\"auth\"] select');"
             " a.value = 'bearer'; a.dispatchEvent(new Event('change'));"
             " [...document.querySelectorAll('.pane button')].find(b => b.textContent === 'Save').click(); })()")
        listed = c.wait("!!document.querySelector('.pane tr[data-hook=\"ha\"]')", 10)
        fc = file_config() if listed else {}
        hk = (fc.get("hooks") or [{}])[0]
        check(listed and hk.get("name") == "ha" and hk.get("auth") == "bearer" and "HaT0kenXyz" not in open(cfg_path).read(),
              "browser: a webhook added, listed, its token sealed (%s)" % hk)
        if shots:
            c.shot(os.path.join(shots, "webui-webhooks-1280x800.png"))
        c.js("[...document.querySelectorAll('.pane tr[data-hook=\"ha\"] button')].find(b => b.textContent === 'Remove').click()")
        c.wait("!!document.querySelector('.ask button.danger')")
        c.js("document.querySelector('.ask button.danger').click()")
        check(wait_for(lambda: not file_config().get("hooks"), 8), "browser: the webhook removed after the question")
        # Ethernet's IP aliases: Add alias opens the form; the save refused on a host vigild does not manage
        c.js("location.hash = '#/settings/network/ethernet'")
        check(c.wait("!!document.querySelector('.iflist tr.on') && [...document.querySelectorAll('.iflist button')].some(b => b.textContent.trim() === 'Add alias')", 10),
              "browser: Ethernet's tree with Add alias")
        body = c.js("(async () => { const r = await VG.api('PUT', '/network/aliases', { vnic: false, aliases: [{ interface: 'eth0', address: '10.9.9.9/24' }] });"
                    " return r.ok + ' ' + VG.why(r); })()")
        check(body.startswith("false") and not file_config().get("ip_aliases"), "browser: saving aliases refused here, nothing saved (%s)" % body)
        # Storage > Disk groups: a second target in a group of its own; CAM2's
        # main stream put there takes its sub-stream and snapshots along
        rec = file_config()["record"]["path"]
        c.js("VG.api('PUT', '/config/record_targets', [{id: 'main', path: %s, role: 'record'},"
             " {id: 'second', path: %s, role: 'record', group: 'other'}])" % (json.dumps(rec), json.dumps(rec + "2")))
        check(wait_for(lambda: len(file_config().get("record_targets") or []) == 2, 5), "browser: two record targets")
        c.js("location.hash = '#/settings/storage/groups'")
        check(c.wait("document.querySelectorAll('select[data-col=\"main\"]').length >= 2 &&"
                     " !document.querySelector('select[data-col=\"copy\"]')", 10),
              "browser: Disk groups, a row per channel, no Copy column without a copy group")
        # snapshots in no group show Default ('') and stay so; CAM2's set to
        # its main stream's group by hand go along with it
        dflt = c.js("document.querySelector('select[data-ch=\"1\"][data-col=\"snap\"]').value")
        check(dflt == "", "browser: snapshots in no group: Default (%r)" % dflt)
        c.js("(() => { const s = document.querySelector('select[data-ch=\"2\"][data-col=\"snap\"]'); s.value = '0';"
             " s.dispatchEvent(new Event('change')); })()")
        c.js("(() => { const s = document.querySelector('select[data-ch=\"2\"][data-col=\"main\"]'); s.value = '1';"
             " s.dispatchEvent(new Event('change')); })()")
        moved = c.js("['sub', 'snap'].map(k => document.querySelector('select[data-ch=\"2\"][data-col=\"' + k + '\"]').value).join(',')")
        check(moved == "1,1", "browser: CAM2's sub-stream and snapshots go along with its main stream (%s)" % moved)
        if shots:
            c.shot(os.path.join(shots, "webui-disk-groups-1280x800.png"))
        c.js("[...document.querySelectorAll('button')].find(b => b.textContent === 'Save').click()")
        def size_of(tid):
            t = [x for x in (file_config().get("record_targets") or []) if x.get("id") == tid]
            return t[0].get("size_gb", 0) if t else None
        def other():
            g = [x for x in (file_config().get("record_groups") or []) if x.get("name") == "other"]
            return g and g[0]
        check(wait_for(lambda: other() and other().get("cameras") == "2" and other().get("sub") == "2" and
                       other().get("snap") == "2", 5), "browser: saved, CAM2's streams and snapshots in other (%s)" % other())
        # a target's size limit: Disk Manager's Capacity link, as on the screen
        c.js("location.hash = '#/settings/storage/disks'")
        c.wait("[...document.querySelectorAll('.pane tbody tr')].some(r => r.firstChild && /^second/.test(r.firstChild.textContent) && r.querySelector('a'))", 10)
        c.js("[...document.querySelectorAll('.pane tbody tr')].find(r => r.firstChild && /^second/.test(r.firstChild.textContent)).querySelector('td:nth-child(2) a').click()")
        c.wait("[...document.querySelectorAll('.pane h4')].some(x => /Size limit: second/.test(x.textContent))", 5)
        c.js("(() => { const i = [...document.querySelectorAll('.pane .row')].find(r => /Size limit \\(GB\\)/.test(r.textContent)).querySelector('input');"
             " i.value = '25'; [...document.querySelectorAll('.pane button')].find(b => b.textContent === 'Save').click(); })()")
        check(wait_for(lambda: size_of("second") == 25, 5) and not size_of("main"),
              "browser: Disk Manager, second's size limit saved, 25 GB; main none (%s, %s)" % (size_of("second"), size_of("main")))
        mg = [x for x in (file_config().get("record_groups") or []) if x.get("name") != "other"]
        check(mg and mg[0].get("snap") == "", "browser: the other channels' snapshots left at Default (%s)" % mg)
        c.js("VG.api('PUT', '/config/record_groups', []).then(() => VG.api('PUT', '/config/record_targets', []))")
        check(wait_for(lambda: not file_config().get("record_targets") and not file_config().get("record_groups"), 5),
              "browser: the groups and targets taken back off")
        # System > Mode: an NVR's trade (300 MB of video memory, hal_generic.c):
        # the picture size and the display, a row per channel count with
        # its analytics; a change computes the table again; a row chosen
        # says what applying it does
        c.js("location.hash = '#/settings/operation/mode'")
        check(c.wait("document.querySelectorAll('table.modes input[type=radio]').length === 6 &&"
                     " document.querySelector('tr[data-mode=\"36xip\"] input').checked &&"
                     " document.querySelector('select[name=max_res]').value === '12mp'", 10),
              "browser: Mode, 4/9/10/16/32/36 channels, 36 in force, at 12MP")
        check(c.js("![...document.querySelectorAll('.pane h4')].some(x => x.textContent === 'Now') &&"
                   " ![...document.querySelectorAll('table.modes th')].some(x => x.textContent === 'Analysed') &&"
                   " ![...document.querySelectorAll('.pane p.warn')].some(p => /takes effect after/.test(p.textContent))"),
              "browser: Mode as the screen's: no Now section, no Analysed column, nothing pending")
        check(c.wait("[...document.querySelectorAll('.pane p.bad')].some(p => /MB of video memory, it has/.test(p.textContent))", 5),
              "browser: 36 x 12MP does not fit, and says why")
        c.js("(() => { const s = document.querySelector('select[name=max_res]'); s.value = '2mp';"
             " s.dispatchEvent(new Event('change')); })()")
        check(c.wait("document.querySelector('select[name=max_res]') && document.querySelector('select[name=max_res]').value === '2mp' &&"
                     " document.querySelectorAll('tr[data-mode=\"36xip\"] td.ok').length === 5", 10),
              "browser: at 2MP every kind fits beside 36 channels")
        c.js("(() => { const r = document.querySelector('tr[data-mode=\"16xip\"] input'); r.checked = true;"
             " r.dispatchEvent(new Event('change')); })()")
        check(c.wait("[...document.querySelectorAll('.pane p.warn')].some(p => /16 channels at 2MP, live view: the recorder reboots/.test(p.textContent)) &&"
                     " [...document.querySelectorAll('.pane button.danger')].some(b => b.textContent === 'Apply')", 10),
              "browser: 16 channels chosen: the warning and a red Apply")
        if shots:
            c.shot(os.path.join(shots, "webui-mode-1280x800.png"))
        # The menus as the screen's (docs/web.md): the pages it has, merged
        # as it merges them; the ones it does not have send to where it went.
        c.js("location.hash = '#/settings/operation/status'")
        check(c.wait("document.querySelectorAll('.stiles .stile').length >= 9 &&"
                     " [...document.querySelectorAll('.stile .shead')].some(e => e.textContent === 'CPU')", 10),
              "browser: Operation > Status, the screen's tiles from /system/stats")
        c.js("location.hash = '#/settings/operation/bitrate'")
        check(c.wait("[...document.querySelectorAll('.pane th')].some(e => e.textContent === 'Sub res') &&"
                     " [...document.querySelectorAll('.pane p')].some(e => /^Total: /.test(e.textContent))", 10),
              "browser: Operation > Bitrate, every channel and the total")
        c.js("[...document.querySelectorAll('.pane button')].find(b => /Channel info/.test(b.textContent)).click()")
        check(c.wait("[...document.querySelectorAll('.pane th')].some(e => e.textContent === 'Events')", 10),
              "browser: ... Channel info's table")
        # An analog input there, as the screen says it (ui_chan_signal_status):
        # never "Connecting"; its signal says Live, with the format the chip
        # detects as its resolution, or No video. CAM1 made one in /status.
        c.js("(() => { const api = VG.api; VG.apiReal = api; window.sigFake = true;"
             " VG.api = async (m, p, b) => { const r = await api(m, p, b);"
             " if (p === '/status' && r.ok && (r.data.channels || [])[0]) Object.assign(r.data.channels[0], { kind: 'analog',"
             " running: true, status: 'connecting', state: 'waiting for video', live: false,"
             " main: { status: 'connecting', state: 'waiting for video' }, signal: window.sigFake,"
             " signal_label: window.sigFake ? '1080P (AHD)' : '' }); return r; }; })()")
        ci_row = ("(() => { const t = [...document.querySelectorAll('.pane table')].pop();"
                  " const r = t && t.querySelector('tbody tr'); return r ? [...r.children].map(e => e.textContent) : []; })()")
        check(c.wait("(() => { const v = %s; return v[2] === 'Live' && v[5] === '1080P (AHD)' && v[7] === 'Live'; })()" % ci_row, 10),
              "browser: Channel info, an analog input with a signal: Live, its format (%s)" % c.js(ci_row))
        c.js("window.sigFake = false")
        check(c.wait("(() => { const v = %s; return v[2] === 'No video' && v[5] === '-' && v[7] === 'No video'; })()" % ci_row, 10),
              "browser: ... without a signal: No video, never Connecting (%s)" % c.js(ci_row))
        c.js("VG.api = VG.apiReal")
        c.js("location.hash = '#/settings/system/zero'")
        check(c.wait("[...document.querySelectorAll('.pane h4')].map(e => e.textContent).join() === 'Web interface,Video stream' &&"
                     " !document.querySelector('.row[data-path=\"web.listen\"]')", 10),
              "browser: System > Zero channel: the web's pictures and the stream, the port left to Ports")
        c.js("location.hash = '#/settings/account/users'")
        check(c.wait("[...document.querySelectorAll('.pane button')].some(b => b.textContent === 'System account password')", 10),
              "browser: Account > Users has the system account's password")
        c.js("location.hash = '#/settings/operation/firmware'")
        check(c.wait("[...document.querySelectorAll('.pane h4')].some(e => e.textContent === 'After the upgrade') &&"
                     " /does not manage this system/.test(document.querySelector('.pane').textContent)", 10),
              "browser: Operation > Upgrade, the screen's sections, not managed here")
        c.js("location.hash = '#/settings/storage/raid'")
        check(c.wait("/record onto it in Disk Manager/.test(document.querySelector('.pane').textContent)", 10),
              "browser: Storage > RAID")
        c.js("location.hash = '#/settings/network/lte'")
        check(c.wait("[...document.querySelectorAll('.pane h4')].some(e => e.textContent === 'No modem found')", 10),
              "browser: Network > LTE, no modem")
        c.js("location.hash = '#/settings/system/general'")
        check(c.wait("[...document.querySelectorAll('.pane')].some(e => /Synchronise with NTP/.test(e.textContent))", 10),
              "browser: System > General has NTP, as the screen's")
        for old, new in (("display/live", "display/osd"), ("system/web", "system/zero"), ("network/rtsp", "network/ports"),
                         ("account/password", "account/users"), ("operation/power", "operation/status")):
            c.js("location.hash = %s" % json.dumps("#/settings/" + old))
            check(c.wait("location.hash === %s" % json.dumps("#/settings/" + new), 5),
                  "browser: %s, gone from the screen's menus, opens %s" % (old, new))
        # Alarm, the screen's five pages (alarm.js)
        c.js("location.hash = '#/alarm'")
        check(c.wait("location.hash === '#/settings/alarm/live' &&"
                     " [...document.querySelectorAll('.pane button')].some(b => /Acknowledge all/.test(b.textContent))", 10),
              "browser: #/alarm opens Events > Live alarms, Acknowledge all")
        # Camera events: the camera picked at the top, a row per event its
        # switch, Schedule and Actions; Motion armed for CAM1 with a mail,
        # then copied to every camera; its schedule at night
        ev_row = "document.querySelector('.pane .evrow[data-src=\"%s\"]')"
        click = "(() => { const b = [...document.querySelectorAll('%s')].find(b => %s); b.click(); })()"
        save = "[...document.querySelectorAll('button')].find(b => b.textContent === 'Save').click()"
        c.js("location.hash = '#/settings/alarm/camera'")
        check(c.wait("document.querySelectorAll('.pane .evrow').length === 13 && !!%s && !!%s && !!%s &&"
                     " document.querySelector('.pane select.evcam').value === '0'"
                     % (ev_row % "motion", ev_row % "plate", ev_row % "plate_read"), 10),
              "browser: Camera events, CAM1 picked, a row per event, Plate and Listed plate among them")
        check(c.wait("/camera (could not be asked|says over)|Asking the camera/.test(document.querySelector('.pane .evcaps').textContent) &&"
                     " [...document.querySelectorAll('.pane .evcaps button')].some(b => b.textContent === 'Ask again')", 10),
              "browser: what CAM1 says it reports, over the rows, Ask again")
        check(c.wait("['motion', 'line_crossing', 'intrusion'].every(k => { const a = %s.querySelector('a.ev-area'); return a &&"
                     " a.getAttribute('href') === '#/camset/1/detection'; }) && !%s.querySelector('a.ev-area')"
                     % (ev_row.replace("%s", "' + k + '"), ev_row % "human"), 5),
              "browser: Motion, Line crossing and Intrusion: Area >, CAM1's Detection; the others none")
        c.js("(() => { const i = %s.querySelector('input'); i.checked = true; i.dispatchEvent(new Event('change')); })()" % (ev_row % "motion"))
        check(c.wait("%s.querySelectorAll('button.evfield').length === 2 && /Always/.test(%s.textContent)" % (ev_row % "motion", ev_row % "motion"), 5),
              "browser: Motion switched on: its Schedule (Always) and Actions")
        c.js("%s.querySelectorAll('button.evfield')[1].click()" % (ev_row % "motion"))
        check(c.wait("!!document.querySelector('.row[data-path=\"alarm_rules.mail\"] input') && !document.querySelector('table.wk')", 10),
              "browser: Motion's actions, without the schedule")
        check(c.js("(() => { const n = document.querySelector('.pane .evnotes'); return !!n && n.style.display !== 'none' && n.textContent.length > 0; })()"),
              "browser: an editor open: the page's note stays, as on the screen")
        c.js("(() => { const m = document.querySelector('.row[data-path=\"alarm_rules.mail\"] input'); m.checked = true;"
             " m.dispatchEvent(new Event('change')); })()")
        check(all(c.js("!!document.querySelector('.row[data-path=\"alarm_rules.%s\"] input')" % k) is True
                  for k in ("alarm_out", "camera_out", "ftp", "tour")),
              "browser: the new actions: Alarm output, Camera's alarm output, FTP upload, Tour cameras")
        c.js("(() => { const t = document.querySelector('.row[data-path=\"alarm_rules.alarm_out\"] input'); t.value = '1';"
             " t.dispatchEvent(new Event('input')); })()")
        c.js(click % (".pane button", "b.textContent === 'OK'"))
        check(c.wait("/Alarm out 1/.test(%s.textContent)" % (ev_row % "motion"), 5), "browser: Motion's row says Alarm out 1")
        # This Save's answer is held back, a slow recorder's: what is changed
        # meanwhile (the copy to every camera) is the next Save's to send,
        # not lost when this one's answer comes.
        c.js("(() => { const api = VG.api; window.held = 0; window.hold = true; VG.apiHeld = api;"
             " VG.api = async (m, p, b) => { const r = await api(m, p, b);"
             " if (m === 'PUT' && p === '/config/alarm_rules') { ++window.held;"
             " while (window.hold) await new Promise(res => setTimeout(res, 20)); }"
             " return r; }; })()")
        c.js(save)
        check(wait_for(lambda: any(r.get("source") == "motion" and r.get("camera") == 1 and r.get("mail") and
                                   r.get("alarm_out") == "1" for r in (file_config().get("alarm_rules") or [])), 8),
              "browser: OK, Save: CAM1's Motion mails, alarm output 1 (alarm_rules)")
        c.js(click % (".pane button", "b.textContent === 'Copy to...'"))
        check(c.wait("!!document.querySelector('.ask.win')", 5), "browser: Copy to..., a window")
        check(c.wait("[...document.querySelectorAll('.ask.win label')].some(l => l.textContent.trim() === 'All') &&"
                     " document.querySelectorAll('.ask.win .evcopy input').length >= 1", 5),
              "browser: Copy to..., All at the top, a box per channel")
        c.js("(() => { const a = [...document.querySelectorAll('.ask.win label')].find(l => l.textContent.trim() === 'All').querySelector('input');"
             " a.checked = true; a.dispatchEvent(new Event('change')); })()")
        check(c.js("[...document.querySelectorAll('.ask.win .evcopy input')].every(i => i.checked)") is True,
              "browser: All ticks every channel's box")
        c.js(click % (".ask.win button", "b.textContent === 'Copy'"))
        c.js(save)
        check(c.js("window.held === 1 && !!document.querySelector('button.primary.busy')") is True,
              "browser: copied and Save clicked while the Save before is still being sent")
        c.js("window.hold = false")
        check(c.wait("window.held === 2", 8), "browser: ... the second Save sends the copy")
        check(wait_for(lambda: [(r.get("source"), r.get("camera"), r.get("mail"), r.get("alarm_out"))
                                for r in (file_config().get("alarm_rules") or [])] == [("motion", 0, True, "1")], 8),
              "browser: copied to every camera: every camera's Motion mails, no camera's own left (%s)"
              % [(r.get("source"), r.get("camera"), r.get("mail"), r.get("alarm_out")) for r in (file_config().get("alarm_rules") or [])])
        # An editor opened while a Save is on its way stays open, its rule the page's
        c.wait("!document.querySelector('button.primary.busy')", 5)
        c.js("window.hold = true")
        c.js("(() => { const i = %s.querySelector('input'); i.checked = true; i.dispatchEvent(new Event('change')); })()" % (ev_row % "human"))
        c.js(save)
        check(c.wait("window.held === 3", 8), "browser: Person switched on, its Save on its way")
        c.js("%s.querySelectorAll('button.evfield')[0].click()" % (ev_row % "motion"))
        check(c.wait("!!document.querySelector('table.wk.ev')", 5), "browser: Motion's schedule, its week")
        c.js("window.hold = false")
        c.wait("!document.querySelector('button.primary.busy')", 5)
        check(c.js("!!document.querySelector('table.wk.ev')") is True, "browser: the Save done, the schedule still open")
        c.js("VG.api = VG.apiHeld")
        c.js(click % (".pane button", "b.textContent === 'Night 22\u201306'"))
        c.js(click % (".pane button", "b.textContent === 'OK'"))
        check(c.wait("/22:00\u201306:00/.test(%s.textContent)" % (ev_row % "motion"), 5), "browser: Motion at night, in its row")
        c.js(save)
        check(wait_for(lambda: any(r.get("source") == "motion" and r.get("camera") == 1 and r.get("mail") and
                                   r.get("mon") == "A" * 12 + "-" * 32 + "A" * 4 for r in (file_config().get("alarm_rules") or [])), 8),
              "browser: saved, CAM1's Motion armed 22:00-06:00, a rule of its own")
        # Recorder events, on the generic platform's fake engine
        # (VIGIL_FAKE_DETECT, set for this vigild): the engine's figures; the
        # camera picked, its rate and sensitivity under the rows; a switch
        # turns the camera's looking on (cameras[].rec_detect, the kinds it
        # looks for, the engine's load follow), the last one off again; a
        # kind's classes (cameras[].rec_ignore).
        c.js("location.hash = '#/settings/alarm/recorder'")
        check(c.wait("document.querySelector('.set .pane').dataset.rendered === 'ok' &&"
                     " /Engine: \\d+ %% used now/.test(document.querySelector('.pane').textContent) && !!%s" % (ev_row % "rec_human"), 10),
              "browser: Recorder events opens, the engine's figures and the recorder's events (%s)"
              % c.js("(document.querySelector('.set .pane') || document.body).textContent.slice(0, 160)"))
        looks = "document.querySelector('.pane .row[data-path=\"cameras.rec_detect\"]')"
        check(c.wait("/Off: no kind switched on/.test(%s.textContent) &&"
                     " !!document.querySelector('.pane .row[data-path=\"cameras.rec_sensitivity\"] select')" % looks, 5),
              "browser: Recorder events, CAM1: no kind on, Looks Off, its Sensitivity")
        sw = "(() => { const i = %s.querySelector('input'); i.checked = %s; i.dispatchEvent(new Event('change')); })()"
        c.js(sw % (ev_row % "rec_human", "true"))
        check(c.wait("(() => { const s = %s.querySelector('select'); return !!s && s.value === 'normal'; })()" % looks, 5),
              "browser: CAM1's Person switched on: it looks, Normal")
        c.js(save)
        check(c.wait("VG.get('/config/cameras').then(l => l.map(x => x.rec_detect).join() === 'normal,off')", 8),
              "browser: saved, CAM1 looks (cameras[].rec_detect normal)")
        check(c.wait("VG.api('GET', '/ai/recorder').then(r => r.ok && r.data.planned_pct > 0 &&"
                     " JSON.stringify(r.data.channels[0].kinds) === '[\"person\"]' && r.data.channels[0].rate === 'normal' &&"
                     " !r.data.channels[1].kinds.length && r.data.classes.some(x => x.name === 'truck' && x.kind === 'vehicle'))", 8),
              "browser: the engine plans for CAM1, for people only (%s)"
              % c.js("VG.api('GET', '/ai/recorder').then(r => JSON.stringify(r.data).slice(0, 300))"))
        check(c.wait("VG.api('GET', '/system/stats').then(r => r.ok && r.data.decoders.detection_pct > 0)", 15),
              "browser: the detection engine works for it (Status: Detection engine %s %%)"
              % c.js("VG.api('GET', '/system/stats').then(r => String(r.data.decoders.detection_pct))"))
        check(c.wait("[...document.querySelectorAll('.pane .row')].some(r => r.firstChild.textContent === 'Now' &&"
                     " /looks a second|Not looking/.test(r.textContent))", 8),
              "browser: Recorder events, how CAM1 is looked at now")
        # its rate chosen under the rows
        c.js("(() => { const s = %s.querySelector('select'); s.value = 'high'; s.dispatchEvent(new Event('change')); })()" % looks)
        c.js(save)
        check(c.wait("VG.get('/config/cameras').then(l => l.map(x => x.rec_detect).join() === 'high,off')", 8),
              "browser: CAM1's Looks High saved")
        # its last kind off and on again before Save: High again, not Normal
        c.js(sw % (ev_row % "rec_human", "false"))
        c.js(sw % (ev_row % "rec_human", "true"))
        check(c.wait("(() => { const s = %s.querySelector('select'); return !!s && s.value === 'high'; })()" % looks, 5),
              "browser: CAM1's Person off and on: Looks High again")
        # Vehicle's classes, CAM1's: no buses
        c.js(sw % (ev_row % "rec_vehicle", "true"))
        c.js("%s.querySelectorAll('button.evfield')[1].click()" % (ev_row % "rec_vehicle"))
        check(c.wait("[...document.querySelectorAll('.pane .panel .acts label')].map(l => l.textContent.trim()).join() === 'bicycle,car,motorcycle,bus,truck'", 5),
              "browser: the Vehicle editor, its classes (%s)"
              % c.js("[...document.querySelectorAll('.pane .panel .acts label')].map(l => l.textContent.trim()).join()"))
        c.js("(() => { const l = [...document.querySelectorAll('.pane .panel .acts label')].find(l => l.textContent.trim() === 'bus');"
             " const i = l.querySelector('input'); i.checked = false; i.dispatchEvent(new Event('change')); })()")
        c.js(click % (".pane button", "b.textContent === 'OK'"))
        c.js(save)
        check(c.wait("VG.get('/config/cameras').then(l => l.map(x => x.rec_ignore).join() === 'bus,')", 8),
              "browser: CAM1 leaves out buses (cameras[].rec_ignore)")
        check(c.wait("/Vehicle: bicycle, car, motorcycle, truck/.test(%s.textContent)" % (ev_row % "rec_vehicle"), 5),
              "browser: the row says the vehicles reported")
        # the last kinds off: not looked at, the engine's plan back to nothing
        c.js(sw % (ev_row % "rec_human", "false"))
        c.js(sw % (ev_row % "rec_vehicle", "false"))
        c.js(save)
        check(c.wait("VG.get('/config/cameras').then(l => l.map(x => x.rec_detect).join() === 'off,off')", 8),
              "browser: CAM1's kinds off: not looked at again")
        check(c.wait("VG.api('GET', '/ai/recorder').then(r => r.ok && r.data.planned_pct === 0 && !r.data.channels[0].kinds.length)", 8),
              "browser: the engine plans for nothing")
        # Face: CAM1 looked at for faces alone (people looked for, not
        # reported), the fake engine's face found
        check(c.wait("!!%s && !%s.querySelector('input').disabled" % (ev_row % "rec_face", ev_row % "rec_face"), 5),
              "browser: Recorder events, a Face row to switch on")
        c.js(sw % (ev_row % "rec_face", "true"))
        c.js(save)
        check(c.wait("Promise.all([VG.get('/config/alarm_rules'), VG.get('/config/cameras')]).then(([r, l]) =>"
                     " r.some(x => x.source === 'rec_face' && x.camera === 1 && x.enabled) && l[0].rec_detect === 'normal')", 8),
              "browser: CAM1's Face saved (rec_face), it looks, Normal")
        check(c.wait("VG.api('GET', '/ai/recorder').then(r => r.ok && JSON.stringify(r.data.channels[0].kinds) === '[\"face\"]' &&"
                     " r.data.channels[0].faces > 0 && r.data.face_us > 0)", 15),
              "browser: the engine looks at CAM1 for faces and finds the fake one (%s)"
              % c.js("VG.api('GET', '/ai/recorder').then(r => JSON.stringify(r.data.channels[0]))"))
        c.js(sw % (ev_row % "rec_face", "false"))
        c.js(save)
        check(c.wait("VG.get('/config/cameras').then(l => l[0].rec_detect === 'off')", 8),
              "browser: CAM1's Face off: not looked at again")
        # Recorder events' Plate models (models.js, the screen's section):
        # a directory of the user's, GitHub's sets (a stand-in), one
        # downloaded and in use
        nfs = tmp + "/nfs"
        os.makedirs(nfs, exist_ok=True)
        check(c.wait("[...document.querySelectorAll('.pane h4')].some(e => e.textContent === 'Plate models') &&"
                     " /No plate model set installed/.test(document.querySelector('.pane').textContent)", 10),
              "browser: Recorder events, Plate models: none installed")
        c.js("(() => { const i = [...document.querySelectorAll('.pane input[type=text]')].find(x => /vigil-models/.test(x.placeholder));"
             " i.value = %s; [...document.querySelectorAll('.pane button')].find(b => /Apply/.test(b.textContent)).click(); })()"
             % json.dumps(nfs))
        check(c.wait("/Downloads go to .*nfs \\(your directory\\)/.test(document.querySelector('.pane').textContent)", 10),
              "browser: Plate models, models.path applied: downloads go to the user's directory")
        c.js("[...document.querySelectorAll('.pane button')].find(b => /Check GitHub/.test(b.textContent)).click()")
        check(c.wait("[...document.querySelectorAll('.pane td')].some(e => e.textContent === 'lpr-test') &&"
                     " [...document.querySelectorAll('.pane td')].some(e => e.textContent === 'RU NL')", 15),
              "browser: Plate models, GitHub's sets listed with their countries")
        c.js("(() => { const r = [...document.querySelectorAll('.pane tr')].find(t => t.cells[0] && t.cells[0].textContent === 'lpr-test'"
             " && /Download/.test(t.textContent)); r.querySelector('button').click(); })()")
        check(c.wait("/lpr-test is the plate model set in use/.test(document.querySelector('.pane').textContent) &&"
                     " [...document.querySelectorAll('.pane td')].some(e => e.textContent === '✓ lpr-test')", 20),
              "browser: Plate models, lpr-test downloaded and in use")
        check(os.path.exists(nfs + "/lpr-test.json") and (file_config().get("models") or {}).get("plates") == "lpr-test",
              "browser: Plate models, the set in the user's directory, models.plates saved")
        # the face models: offered from master's files, as on the screen
        check(c.wait("(() => { const r = [...document.querySelectorAll('.pane tr')].find(t => t.cells[1] &&"
                     " t.cells[1].textContent === 'Face detection'); return r && /master \\(unreleased\\)/.test(r.textContent); })()", 10),
              "browser: Plate models, the face detector offered from master (unreleased)")
        c.js("(() => { const r = [...document.querySelectorAll('.pane tr')].find(t => t.cells[1] && t.cells[1].textContent === 'Face detection');"
             " [...r.querySelectorAll('button')].find(b => /Download/.test(b.textContent)).click(); })()")
        check(c.wait("(() => { const r = [...document.querySelectorAll('.pane tr')].find(t => t.cells[1] &&"
                     " t.cells[1].textContent === 'Face detection'); return r && /your directory/.test(r.textContent); })()", 20),
              "browser: Plate models, the face detector downloaded into the user's directory")
        check(os.path.exists(nfs + "/yunet-160x160.nvtm") and (file_config().get("models") or {}).get("plates") == "lpr-test",
              "browser: Plate models, yunet-160x160 there, the plate set in use kept")
        if shots:
            c.js("[...document.querySelectorAll('.pane h4')].find(e => e.textContent === 'Plate models').scrollIntoView()")
            time.sleep(0.5)
            c.shot(os.path.join(shots, "webui-recorder-models-1280x800.png"))
        c.js("location.hash = '#/settings/alarm/system'")
        check(c.wait("!!document.querySelector('.pane .evrow[data-src=\"disk_full\"]') &&"
                     " !document.querySelector('.pane select.evcam')", 10),
              "browser: System alarms, the recorder's own, no camera picker")
        c.js("location.hash = '#/settings/alarm/actions'")
        check(c.wait("[...document.querySelectorAll('.pane button')].some(b => /Test the buzzer/.test(b.textContent)) &&"
                     " !!document.querySelector('.row[data-path=\"alarm_actions.buzzer_secs\"]')", 10),
              "browser: Actions, the buzzer's test and alarm_actions")
        check(c.wait("[...document.querySelectorAll('.pane h4')].some(e => e.textContent === 'Snapshots') !== [...document.querySelectorAll('.pane p.muted')].some(p => /Snapshots on an alarm come with vigild's snapshots/.test(p.textContent))", 5),
              "browser: Actions, the snapshots' settings or the screen's note that there are none")
        check(c.wait("[...document.querySelectorAll('.pane p.muted')].some(p => /^FTP upload to: (no FTP share in Storage > Network shares yet\\.|one of the FTP shares of Storage > Network shares: )/.test(p.textContent))", 5),
              "browser: Actions, where FTP upload sends, as the screen's note")
        # The devices found, in the screen's columns: a canned /discovery
        # answer (an XM camera with no model and a long host name, one on
        # channel 3), so the table shows without devices on the network.
        c.js("location.hash = '#/settings/storage/schedule'")
        c.js("(() => { VG._api = VG.api; VG.api = (m, p, b) => m === 'GET' && p === '/discovery' ? Promise.resolve({ ok: true, status: 200,"
             " data: { running: false, count: 2, generation: 4242, devices: ["
             " { device: '00:12:31:00:00:22', ip: '192.0.2.22', mac: '00:12:31:00:00:22', protocols: ['netip', 'sadp'],"
             " vendor: 'Xiongmai', model: '', name: 'warehouse-nvr-8-backup-east-wing-rack-2', ports: { netip: 34567 }, answered: true },"
             " { device: '3c:ef:8c:12:34:56', ip: '192.0.2.108', mac: '3c:ef:8c:12:34:56', protocols: ['dhip'], vendor: 'Dahua',"
             " model: 'IPC-HFW1230S', name: 'Gate', ports: { http: 80 }, answered: true, channel: 3 } ] } }) : VG._api(m, p, b); })()")
        c.js("location.hash = '#/settings/camera/channels'")
        check(c.wait("!!document.querySelector('table.devs tbody tr')", 10), "browser: Channels shows the devices found")
        heads = c.js("JSON.stringify([...document.querySelectorAll('table.devs th')].map(t => t.textContent.replace(/ [\u25b2\u25bc]$/, '')))")
        check(json.loads(heads or "null") == (["#", "", "IP address", "Port", "MAC", "Vendor", "Model", "Hostname", "Protocols", "Status",
                                   "Play", ""]), "browser: the devices' columns are the screen's (%s)" % heads)
        rows = c.js("JSON.stringify([...document.querySelectorAll('table.devs tbody tr')].map(r => [...r.cells].slice(5, 10).map(t => t.textContent)))")
        check(json.loads(rows or "null") == ([["Xiongmai", "-", "warehouse-nvr-8-backup-east-wing-rack-2", "NETIP, SADP", "New"],
                                  ["Dahua", "IPC-HFW1230S", "Gate", "DHIP", "CH03"]]),
              "browser: vendor, model, host name each its own; the channel as CH03 (%s)" % rows)
        add_to = c.js("[...document.querySelectorAll('table.devs tbody tr select option')].map(o => o.textContent).join('|')")
        check(c.js("[...document.querySelectorAll('table.devs tbody tr select option')].filter(o => o.value).every(o => /^Add to channel \\d+$/.test(o.textContent))"),
              "browser: Add to..., the empty channels as the screen says them (%s)" % add_to)
        # Change IP: a window with the device's addresses, the new one sent
        # as typed (one a channel has too), what came of it said in it.
        c.js("(() => { const g = VG.api; window.__ip = null; VG.api = (m, p, b) => { if (p !== '/discovery/ip') return g(m, p, b); window.__ip = b;"
             " return Promise.resolve({ ok: true, status: 200, data: { id: 1, kind: 'ip', running: false, message: '1 changed, 0 failed',"
             " results: [{ device: b.device, ip: '192.0.2.108', new_ip: b.ip, done: true, ok: true, message: 'changed' }] } }); }; })()")
        c.js("document.querySelectorAll('table.devs tbody tr')[1].querySelector('input[type=checkbox]').click()")
        c.js("[...document.querySelectorAll('.pane button')].find(b => b.textContent.trim() === 'Change IP...').click()")
        check(c.wait("(document.querySelector('.ask.wform h3') || {}).textContent === 'Change IP: 192.0.2.108' &&"
                     " document.querySelector('.ask.win').getBoundingClientRect().width <= 502", 5), "browser: Change IP, a small window")
        c.js("(() => { document.querySelector('.ask.win input').value = '192.0.2.22';"
             " [...document.querySelectorAll('.ask.win button')].find(b => b.textContent === 'Change').click(); })()")
        check(c.wait("window.__ip && window.__ip.ip === '192.0.2.22' && (document.querySelector('.ask.win .wres') || {}).textContent === 'changed'", 5),
              "browser: ... another device's address sent, the outcome said in it")
        c.js("[...document.querySelectorAll('.ask.win button')].find(b => b.textContent === 'Close').click()")
        c.js("VG.api = VG._api")
        # Channels' tools, as the screen's (channels.js)
        c.js("location.hash = '#/settings/camera/channels'")
        check(c.wait("['Change IP...', 'Auto add all', 'Set password', 'Select all', 'Title', 'Reorder', 'Clear', 'Delete']"
                     ".every(t => [...document.querySelectorAll('.pane button')].some(b => b.textContent.trim() === t)) &&"
                     " /Bandwidth/.test(document.querySelector('.pane').textContent)", 10),
              "browser: Channels, the screen's toolbars and the bandwidth")
        c.js("[...document.querySelectorAll('.pane button')].find(b => b.textContent.trim() === 'Title').click()")
        check(c.wait("document.querySelectorAll('.ask.win .ttl input').length >= 2", 10), "browser: Title, a field per channel")
        c.js("[...document.querySelectorAll('.ask.win button')].find(b => b.textContent === 'Cancel').click()")
        c.js("document.querySelector('button[title=\"Diag CAM1\"]').click()")
        check(c.wait("/link diagnostics/.test((document.querySelector('.ask.win h3') || {}).textContent || '') &&"
                     " /TCP connect|ICMP/.test(document.querySelector('.ask.win').textContent)", 15),
              "browser: Diag on CAM1, its link probed")
        c.js("[...document.querySelectorAll('.ask.win button')].find(b => b.textContent === 'Close').click()")
        c.js("document.querySelector('button[title=\"Edit CAM1\"]').click()")
        check(c.wait("((document.querySelector('.ask.win h3') || {}).textContent || '') === 'Edit CAM1' &&"
                     " document.querySelector('.ask.win select').value === 'netip'", 10),
              "browser: Edit CAM1, the Manual add window filled (NETIP)")
        check(c.wait("(() => { const w = document.querySelector('.ask.win'), t = [...w.querySelectorAll('.row label')].map(l => l.textContent).join(),"
                     " d = w.querySelector('input[type=number][max=\"256\"]'), r = w.getBoundingClientRect();"
                     " return /Time sync,Events from,Snapshot source/.test(t) && !/Channel,/.test(t) &&"
                     " w.querySelector('[data-path=\"cameras.snapshot_port\"]').classList.contains('hidden') && d.placeholder === 'All' && !w.querySelector('.help:not(:empty)') &&"
                     " r.width <= 502 && w.scrollHeight <= w.clientHeight; })()", 5),
              "browser: ... a small window, no hints; Time sync, Events from and Snapshot source in it")
        src = [open(os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "src", f)).read()
               for f in ("ui/ui_cam_url.c", "api/web/channels.js")]
        tpls = [re.findall(r"""[{\[] ?["']([^"']+)["'], ["'](/[^"']+)["'], ["'](/[^"']+)["'] ?[}\]]""", s) for s in src]
        check(len(tpls[0]) > 5 and tpls[0] == tpls[1], "RTSP templates: the web's are the screen's")
        check(c.js("(() => { const w = document.querySelector('.ask.win'), q = (t) => [...w.querySelectorAll('.row')].find(r => r.querySelector('label').textContent === t),"
                   " f = (t) => q(t).querySelector('input,select'), put = (t, v, e) => { f(t).value = v; f(t).dispatchEvent(new Event(e)); };"
                   " const was = f('Protocol').value, port = f('Port').value, dev = f('Device channel').value;"
                   " put('Protocol', 'rtsp', 'change'); const hid = q('Device channel').classList.contains('hidden') + ',' + f('Time sync').disabled + ',' + f('Time sync').checked;"
                   " put('Template', 'Dahua', 'change'); put('Device channel', '3', 'input'); const a = f('Main stream').value + ' ' + f('Sub-stream').value;"
                   " put('Main stream', '/x', 'input'); const t = f('Template').value;"
                   " put('Main stream', '', 'input'); put('Sub-stream', '', 'input'); f('Device channel').value = dev; put('Protocol', was, 'change'); f('Port').value = port;"
                   " return [hid, a, t].join('|'); })()") ==
              "true,true,false|/cam/realmonitor?channel=3&subtype=0 /cam/realmonitor?channel=3&subtype=1|",
              "browser: ... RTSP's Template fills the paths by the device channel; a path typed: Custom")
        c.js("[...document.querySelectorAll('.ask.win button')].find(b => b.textContent === 'Test').click()")
        check(c.wait("/H\\.26[45]/.test(document.querySelector('.ask.win').textContent)", 20),
              "browser: ... Test with the stored password connects")
        # Only the address changed, the password left as the stored one
        # (the camera's emulator takes no other): saved, live there.
        for host in ("localhost", "127.0.0.1"):
            if host == "127.0.0.1":
                c.js("document.querySelector('button[title=\"Edit CAM1\"]').click()")
                c.wait("((document.querySelector('.ask.win h3') || {}).textContent || '') === 'Edit CAM1'", 10)
            c.js("(() => { const a = document.querySelector('.ask.win input[placeholder^=\"192.168.1.10\"]'); a.value = '%s';"
                 " a.dispatchEvent(new Event('input')); })()" % host)
            c.js("[...document.querySelectorAll('.ask.win button')].find(b => b.textContent === 'Save').click()")
            check(c.wait("!document.querySelector('.ask.win')", 15) and
                  c.wait("VG.get('/config/cameras').then(l => l[0].host === '%s' && l[0].password === '***')" % host, 8) and
                  c.wait("VG.get('/status').then(d => d.channels[0].host === '%s' && d.channels[0].live)" % host, 25),
                  "browser: Edit CAM1, only the address changed (%s): saved, live with the stored password" % host)
        # its clock set to the recorder's, or not
        for v in ("on", "off"):
            c.js("document.querySelector('button[title=\"Edit CAM1\"]').click()")
            c.wait("((document.querySelector('.ask.win h3') || {}).textContent || '') === 'Edit CAM1'", 10)
            c.js("(() => { document.querySelector('.ask.win .row[data-path=\"cameras.time_sync\"] input').click();"
                 " [...document.querySelectorAll('.ask.win button')].find(b => b.textContent === 'Save').click(); })()")
            check(c.wait("!document.querySelector('.ask.win')", 15) and
                  c.wait("VG.get('/config/cameras').then(l => l[0].time_sync === '%s' && l[0].enabled !== false && l[0].password === '***')" % v, 8),
                  "browser: Edit CAM1, Time sync %s saved" % v)
        c.js("[...document.querySelectorAll('.pane button')].find(b => b.textContent.trim() === 'Reorder').click()")
        check(c.wait("document.querySelectorAll('.ask.win ol.reo li').length >= 2 && (document.querySelector('.ask.win p') || {}).textContent ==="
                     " 'Drag a channel onto another to trade places, or click one and then the other.'", 10),
              "browser: Reorder, every channel, the screen's hint")
        # click one and then the other: they trade places, as the screen's tiles
        c.js("document.querySelectorAll('.ask.win ol.reo li')[0].click()")
        c.js("document.querySelectorAll('.ask.win ol.reo li')[1].click()")
        check(c.wait("/^2 channels in a new place: Apply saves the order\\. Clients that ask for a channel by number/"
                     ".test(document.querySelector('.ask.win p').textContent) &&"
                     " /was 1/.test(document.querySelectorAll('.ask.win ol.reo li')[1].textContent)", 5),
              "browser: ... a click on channel 1 and then on 2 trades them, the hint says so")
        c.js("[...document.querySelectorAll('.ask.win button')].find(b => b.textContent === 'Cancel').click()")
        # Delete asks in the screen's words
        c.js("document.querySelector('button[title=\"Delete CAM1\"]').click()")
        check(c.wait("((document.querySelector('.ask h3') || {}).textContent || '') === 'Delete the camera of channel 1? It is removed at once.'", 5),
              "browser: Delete CAM1 asks as the screen does")
        c.js("[...document.querySelectorAll('.ask button')].find(b => b.textContent === 'Cancel').click()")
        ipc_settings(c)
        c.js("location.hash = '#/camset/1/detection'")
        check(c.wait("/Detects|no detection settings|could not be read/.test((document.querySelector('.ipc .pane') || {}).textContent) &&"
                     " !document.querySelector('.ipc .pane select')", 20),
              "browser: CAM1's Detection in its camera form, no camera picker")
        c.js("location.hash = '#/settings/ai/detection'")
        check(c.wait("location.hash === '#/settings/camera/channels/ipc/1/detection' && document.querySelectorAll('.ipc').length === 1", 10),
              "browser: the old AI > Detection lands on the camera's")
        c.js("document.querySelector('.ipc .x').click()")
        check(c.wait("!document.querySelector('.ipc') && location.hash === '#/settings/camera/channels'", 5), "browser: ... closed: the Channels page")
        # Backup, the screen's Search and Jobs (backup.js)
        c.js("location.hash = '#/backup'")
        check(c.wait("location.hash === '#/settings/backup/search' && document.querySelectorAll('.bk .cal .days button').length >= 28", 10),
              "browser: #/backup opens Backup > Search, its calendar")
        c.js("[...document.querySelectorAll('.bk button')].find(b => b.textContent.trim() === 'Search').click()")
        check(c.wait("document.querySelectorAll('.bk-list tbody tr').length >= 1 && /chosen/.test(document.querySelector('.bk-right').textContent)", 15),
              "browser: ... Search finds today's recordings, every span chosen")
        check(c.js("(() => { const b = document.querySelector('.bk-right > button.primary'), s = [...document.querySelectorAll('.bk-right select')].map(x => x.value);"
                   " return b.textContent.trim() === 'Download' && !b.disabled && s[0] === 'pc'; })()"),
              "browser: ... to this computer unless told otherwise")
        head = "document.querySelector('.bk-list thead input')"
        rows = "[...document.querySelectorAll('.bk-list tbody input')].filter(x => x.checked).length"
        n = c.js(rows)
        c.js(head + ".click()")
        none = c.js(rows)
        c.js("document.querySelector('.bk-list tbody input').click()")
        some = c.js("[" + rows + ", " + head + ".checked, " + head + ".indeterminate].join()")
        c.js(head + ".click()")
        check(n and none == 0 and c.js(rows) == n and (n == 1 or some == "1,false,true"),
              "browser: ... the header's box ticks all or none (%s, %s, %s)" % (n, none, some))
        links = ("new Promise(done => { const got = [], was = HTMLAnchorElement.prototype.click;"
                 " HTMLAnchorElement.prototype.click = function () { got.push(this.getAttribute('href')); };"
                 " document.querySelector('.bk-right > button.primary').click();"
                 " setTimeout(() => { HTMLAnchorElement.prototype.click = was; done(got.map(u => u.replace(/=.*/, '')).join(' ')); }, 4000); })")
        got = c.js(links)
        check(got and set(got.split()) == {"/api/v1/record/export.mp4?camera"}, "browser: ... Download: an MP4 per camera (%s)" % got)
        c.js("(() => { const p = [...document.querySelectorAll('.bk-right select')].find(s => [...s.options].some(o => o.value === 'zip'));"
             " p.value = 'zip'; p.onchange(); })()")
        got = c.js(links)
        check(got == "/api/v1/record/export.zip?spans", "browser: ... or one ZIP (%s)" % got)
        # a camera whose video changes format in the second of three ranges: two files, nothing left out
        got = c.js("(async () => { const raw = VG.raw, was = HTMLAnchorElement.prototype.click, got = [];"
                   " VG.raw = async (m, u) => ({ ok: true, status: 200, headers: new Headers(/ranges=100-/.test(u) ? { 'X-Vigil-Format-Change': '250.123' } : {}) });"
                   " HTMLAnchorElement.prototype.click = function () { got.push(this.getAttribute('href').replace(/.*ranges=/, '')); };"
                   " await VG.download([{ camera: 1, stream: 'main', from: 100, to: 150 }, { camera: 1, stream: 'main', from: 200, to: 300 }, { camera: 1, stream: 'main', from: 400, to: 450 }]);"
                   " VG.raw = raw; HTMLAnchorElement.prototype.click = was; return got.join(' '); })()")
        check(got == "100-150,200-300,400-450 250.123-300,400-450&cont=1", "browser: ... a format change: the rest in a second file (%s)" % got)
        # events searched for: the rows say which, not how they were recorded
        c.js("(() => { const was = VG.api; VG.api = async (m, p, b) => p.startsWith('/backup/search') ? (window.__q = p, { ok: true, status: 200, data: { spans: ["
             " { camera: 2, stream: 'main', from: 1000, to: 1050, bytes: 1e6, kind: 'continuous', events: ['human', 'plate'] }] } }) : was(m, p, b);"
             " const e = [...document.querySelectorAll('.bk-left select')][1]; e.value = 'any'; e.onchange();"
             " [...document.querySelectorAll('.bk button')].find(b => b.textContent.trim() === 'Search').click(); setTimeout(() => { VG.api = was; }, 500); })()")
        check(c.wait("/&events=any/.test(window.__q || '') && /Human, Plate/.test(document.querySelector('.bk-list tbody').textContent) &&"
                     " !/Continuous/.test(document.querySelector('.bk-list tbody').textContent)", 5),
              "browser: ... Events: a row says which events, not Continuous")
        c.js("(() => { const e = [...document.querySelectorAll('.bk-left select')][1]; e.value = ''; e.onchange(); })()")
        # Timelapse: the main stream, a length and a speed that follow each other
        time.sleep(0.6)     # the check above gives VG.api back after half a second
        c.js("location.hash = '#/settings/backup/timelapse'")
        nums = "[...document.querySelectorAll('.pane input[type=number]')]"
        check(c.wait(nums + ".length === 2 && [...document.querySelectorAll('.pane select')].map(x => x.value).slice(1).join() === 'main,pc'", 10),
              "browser: Backup > Timelapse: the main stream, to this computer")
        c.js("(() => { window.__was = VG.api; window.__q = ''; VG.api = async (m, p, b) => { if (!p.startsWith('/backup/timelapse')) return window.__was(m, p, b); window.__q = p;"
             " const q = new URLSearchParams(p.split('?')[1]), sp = +q.get('speed') || 28800 / +q.get('length'), s = Math.max(sp, 20);"
             " return { ok: true, status: 200, data: { recorded: 28800, speed: s, slowest: 20, fps: 25, frames: 28800 / s * 25, length: 28800 / s, bytes: 5e8,"
             " files: [{ from: 1000, to: 2000.5 }, { from: 2000.5, to: 3000 }] } }; };"
             " const l = " + nums + "[0]; l.value = 60; l.oninput(); })()")
        check(c.wait(nums + "[1].value === '480' && /length=60/.test(window.__q)", 5), "browser: ... 60 s of 8 h: 480x")
        c.js("(() => { const s = " + nums + "[1]; s.value = 240; s.oninput(); })()")
        check(c.wait(nums + "[0].value === '120' && /speed=240/.test(window.__q) && !/hours/.test(window.__q)", 5), "browser: ... 240x: 120 s")
        c.js("document.querySelector('.pane input.switch').click()")
        check(c.wait("/hours=08:00-18:00/.test(window.__q)", 5) and
              c.wait("!document.querySelector('.pane button.primary').disabled && /2 files/.test(document.querySelector('.pane').textContent)", 5),
              "browser: ... only 08:00-18:00 of each day; the format changes: 2 files")
        got = c.js("new Promise(done => { const got = [], was = HTMLAnchorElement.prototype.click;"
                   " HTMLAnchorElement.prototype.click = function () { got.push(this.getAttribute('href').replace(/.*from=/, '')); };"
                   " document.querySelector('.pane button.primary').click();"
                   " setTimeout(() => { HTMLAnchorElement.prototype.click = was; done(got.join(' ')); }, 1500); })")
        check(got == "1000&to=2000.5&hours=08:00-18:00&speed=240&fps=25 2000.5&to=3000&hours=08:00-18:00&speed=240&fps=25", "browser: ... Download: both (%s)" % got)
        c.js("(() => { const s = " + nums + "[1]; s.value = 300; s.oninput(); })()")
        check(c.js("document.querySelector('.pane button.primary').disabled") is True, "browser: ... another speed typed: nothing to start from until it is told")
        # Playback's clip of 20 s within a minute, of a camera not in the list
        c.js("location.hash = '#/settings/backup/jobs'")
        c.wait("document.querySelector('.pane') && !document.querySelector('.pane input[type=number]')", 5)
        c.js("window.__q = ''; VG.lapse = { camera: 31, stream: 'main', from: 1700000005, to: 1700000025 }; location.hash = '#/settings/backup/timelapse'")
        check(c.wait("/camera=31&.*from=1700000005&to=1700000025/.test(window.__q)", 10), "browser: ... Playback's clip, to the second")
        c.js("VG.api = window.__was")
        c.js("location.hash = '#/settings/backup/jobs'")
        check(c.wait("/No backups yet|Backup \\d+/.test(document.querySelector('.pane').textContent)", 10), "browser: Backup > Jobs")
        # AI, the screen's seven pages (ai.js)
        c.js("location.hash = '#/ai'")
        check(c.wait("location.hash === '#/settings/ai/events' && [...document.querySelectorAll('aside a')].map(a => a.textContent).join() ==="
                     " 'Event search,Day summary,Licence plates,Heatmap,Activity,Face search,Lost things'", 10),
              "browser: #/ai opens AI > Event search, the screen's seven pages")
        # Lost things: the picture to draw on, its day, the searches (no box yet: off)
        c.js("location.hash = '#/settings/ai/lost/1/' + (Math.floor(Date.now() / 1000) - 60)")
        check(c.wait("document.querySelectorAll('.ai-lost canvas').length === 2 && [...document.querySelectorAll('.ai-lost button')]"
                     ".some(b => b.textContent === 'Search' && b.disabled)", 10),
              "browser: AI > Lost things: the picture, the day, Search waiting for a box")
        # A box drawn to the picture's very corner is searched, in 255ths
        # still inside. The picture is made up here: this platform decodes none.
        c.js("""(async () => { const cv = document.createElement('canvas'); cv.width = 64; cv.height = 36; cv.getContext('2d').fillRect(0, 0, 9, 9);
                const pic = await new Promise((r) => cv.toBlob(r)), f = window.fetchReal = window.fetch;
                window.lostBox = '';
                window.fetch = (u, o) => { u = String(u.url || u); const m = u.match(/record.lost.*box=([0-9a-f]+)/); if (m) window.lostBox = m[1];
                  return u.includes('/ai/frame') ? Promise.resolve(new Response(pic, { status: 200 })) : f(u, o); };
                [...document.querySelectorAll('.ai-lost button')].find((b) => b.textContent === '-1m').click(); })()""")
        c.wait("document.querySelector('.ai-lost canvas').width === 64", 10)
        c.js("""(() => { const v = document.querySelector('.ai-lost canvas'), b = v.getBoundingClientRect();
                const e = (n, x, y, o) => o.dispatchEvent(new PointerEvent(n, { clientX: b.left + b.width * x, clientY: b.top + b.height * y, bubbles: true }));
                e('pointerdown', .5, .5, v); e('pointermove', 1, 1, v); e('pointerup', 1, 1, document);
                [...document.querySelectorAll('.ai-lost button')].find((x) => x.textContent === 'Search').click(); })()""")
        check(c.wait("/^[0-9a-f]{8}$/.test(window.lostBox)", 5) and
              (lambda b: b[0] + b[2] <= 255 and b[1] + b[3] <= 255 and b[2] > 100)(bytes.fromhex(c.js("window.lostBox"))),
              "browser: ... a box to the corner is searched, inside the picture (%s)" % c.js("window.lostBox"))
        c.js("window.fetch = window.fetchReal")
        c.js("location.hash = '#/settings/ai/events'")
        c.wait("location.hash === '#/settings/ai/events' && document.querySelector('.pane') && !document.querySelector('.ai-lost')", 10)
        # the screen's chips (ui_ai.c KIND_CHIPS), none chosen being All; its When
        check(c.wait("(() => { const r = [...document.querySelectorAll('.pane .chpick')]; return r.length === 2 &&"
                     " [...r[1].children].map(b => b.textContent).join() === 'All,Motion,People,Vehicles,Lines,Intrusion,Loitering,Other' &&"
                     " r[1].querySelector('button.on').textContent === 'All' && r[1].querySelectorAll('button.on').length === 1 &&"
                     " r[0].children[0].textContent === 'All' && r[0].children[0].classList.contains('on'); })() &&"
                     " [...document.querySelector('.pane select').options].map(o => o.textContent).join() ==="
                     " 'Last hour,Today,Yesterday,Last 24 hours,Last 7 days,Last 30 days,Chosen days' &&"
                     " document.querySelector('.pane select').value === 'today' &&"
                     " /Choose cameras, kinds and a time, then Search\\./.test(document.querySelector('.pane').textContent)", 10),
              "browser: Event search: the screen's kind chips and times, All lit with none chosen")
        c.js("[...document.querySelectorAll('.pane .chpick')][1].children[2].click()")
        check(c.wait("[...document.querySelectorAll('.pane .chpick')[1].querySelectorAll('button.on')].map(b => b.textContent).join() === 'People'", 5),
              "browser: ... People alone (persons and faces)")
        c.js("[...document.querySelectorAll('.pane .chpick')][1].children[0].click()")
        c.js("[...document.querySelectorAll('.pane button')].find(b => b.textContent.trim() === 'Search').click()")
        check(c.wait("(document.querySelectorAll('.pane table.ai-res tbody tr').length > 0 && [...document.querySelectorAll('.pane span')].some(x =>"
                     " /^\\d+ events?(, the newest \\d+ shown)?$/.test(x.textContent)) && [...document.querySelectorAll('.pane table.ai-res tbody tr')].every(r =>"
                     " /(not recorded|recorded|alarm log only)$/.test(r.cells[3].textContent) && !/box/.test(r.cells[3].textContent))) ||"
                     " /Nothing in that time/.test(document.querySelector('.pane').textContent)", 15),
              "browser: ... a search answers, the screen's count and rows (recorded or not, no boxes)")
        check(not c.js("[...document.querySelectorAll('.pane button')].some(b => /Download/.test(b.textContent) && !b.closest('table'))") and
              c.js("[...document.querySelectorAll('.pane table.ai-res tbody tr')].every(r => { const b = [...r.querySelectorAll('button')].find(x => /Download/.test(x.textContent)),"
                   " t = r.cells[3].textContent; return b && (/alarm log only$/.test(t) || b.disabled === /not recorded$/.test(t)); })"),
              "browser: ... no Download of every result; a row's Download greyed when not recorded")
        check(c.js("[...document.querySelectorAll('.pane table.ai-res tbody tr')].every(r => { const p = r.querySelector('.ai-th'), t = r.cells[3].textContent,"
                   " s = p && p.tagName === 'IMG' ? p.getAttribute('src') : ''; return p && (/ recorded$/.test(t) && !/not recorded$/.test(t) ? s !== '' :"
                   " !/ai\\/thumb/.test(s)); })"),
              "browser: ... a recorded event has a picture, the recording's when no other")
        check(c.wait("[...document.querySelectorAll('.pane button')].find(b => /Draw on the picture/.test(b.textContent)).disabled &&"
                     " /Anywhere \\(one camera to draw\\)/.test(document.querySelector('.pane').textContent)", 5),
              "browser: Area: anywhere, drawn only for one camera")
        # Day summary: a camera and a day, its tiles (or none); Face search: no model here, why
        c.js("location.hash = '#/settings/ai/summary'")
        check(c.wait("/seen, from \\d+ event|cannot be read/.test(document.querySelector('.pane').textContent) &&"
                     " !!document.querySelector('.pane .ai-sum')", 15), "browser: AI > Day summary answers")
        sm = c.js("VG.api('GET', '/ai/summary?camera=1&from=' + (Math.floor(Date.now() / 1000) - 86400) + '&to=' + Math.floor(Date.now() / 1000))"
                  ".then(r => r.status + ' ' + Array.isArray(r.data.tiles))")
        check(sm == "200 true", "/ai/summary: tiles (%s)" % sm)
        c.js("location.hash = '#/settings/ai/faces'")
        check(c.wait("/neural-network engine|No face embedding model/.test(document.querySelector('.pane').textContent)", 10),
              "browser: AI > Face search says why there is none")
        # Licence plates: the screen's Plate field and hint, cameras as chips, Today first
        c.js("location.hash = '#/settings/ai/plates'")
        check(c.wait("(() => { const p = document.querySelector('.pane'); return /any part; Latin or Cyrillic letters; \\? one character, \\* any number/.test(p.textContent) &&"
                     " p.querySelector('.chpick button').textContent === 'All' && p.querySelector('select').value === 'today' &&"
                     " /Type a plate or part of it \\(or nothing for all\\), then Search\\./.test(p.textContent); })()", 10),
              "browser: AI > Licence plates as the screen's: Plate with its hint, camera chips, Today")
        c.js("[...document.querySelectorAll('.pane button')].find(b => b.textContent.trim() === 'Search').click()")
        check(c.wait("[...document.querySelectorAll('.pane span')].some(x => /^\\d+ plates?(, the newest \\d+ shown)?$|cannot be read/.test(x.textContent))", 15),
              "browser: ... a search answers with the screen's count")
        # Heatmap: a box seen by CAM1 (the API's area answers), painted; its
        # hot spot's click is Event search there
        c.js("location.hash = '#/settings/ai/heatmap'")
        check(c.wait("[...document.querySelectorAll('.pane .ai-under > span')].some(x => x.style.display !== 'none' && x.textContent) &&"
                     " !!document.querySelector('.pane canvas.ai-heat') && !!document.querySelector('.ai-legend .ai-ramp')", 15),
              "browser: AI > Heatmap, the picture and its legend")
        hm = c.js("VG.api('GET', '/ai/heatmap?camera=1&from=' + (Math.floor(Date.now() / 1000) - 86400) + '&to=' + Math.floor(Date.now() / 1000) + '&kind=all')"
                  ".then(r => r.status + ' ' + r.data.w + 'x' + r.data.h + ' ' + r.data.cells.length)")
        check(hm == "200 32x18 576", "/ai/heatmap: a 32 x 18 grid (%s)" % hm)
        # a grid with a hot spot, given to the page as the API's answer
        c.js("(() => { const o = VG.api; VG.api = (m, u, b) => /\\/ai\\/heatmap/.test(u) ? Promise.resolve({ ok: true, status: 200, data: { w: 32, h: 18,"
             " kept: true, max: 40, cells: Array.from({ length: 576 }, (_, i) => i === 9 * 32 + 16 ? 40 : 0) } }) : o(m, u, b);"
             " window.__apiOrig = o; })()")
        check(c.js("[...document.querySelectorAll('.pane select')].pop().value === 'all' && [...[...document.querySelectorAll('.pane select')].pop().options]"
                   ".map(o => o.textContent).join() === 'Motion,People,Vehicles,All'"),
              "browser: Heatmap: the screen's kinds (Motion, People, Vehicles, All; All first chosen)")
        c.js("(() => { const s = [...document.querySelectorAll('.pane select')];"
             " s[1].value = 'yesterday'; s[s.length - 1].value = 'people'; s[s.length - 1].dispatchEvent(new Event('change')); })()")
        check(c.wait("document.querySelector('.ai-legend').textContent === '040 s' && (() => { const cv = document.querySelector('canvas.ai-heat');"
                     " const x = cv.getContext('2d'), p = x.getImageData(16.5 * cv.width / 32, 9.5 * cv.height / 18, 1, 1).data,"
                     " q = x.getImageData(1.5 * cv.width / 32, 16.5 * cv.height / 18, 1, 1).data; return p[0] > p[2] + 60 && q[2] > q[0] + 30; })()", 10),
              "browser: thermal: the hot cell orange, a quiet corner blue, the scale 0 to 40 s")
        # as large as the page allows: its width or its height is used up, nothing scrolls
        fits = c.js("(() => { const p = document.querySelector('.pane'), a = p.getBoundingClientRect(), b = document.querySelector('canvas.ai-heat').getBoundingClientRect(),"
                    " u = document.querySelector('.ai-under').getBoundingClientRect(); return JSON.stringify([p.scrollHeight - p.clientHeight,"
                    " Math.round(Math.min(a.right - b.right, a.bottom - u.bottom)), Math.round(b.width)]); })()")
        check(json.loads(fits)[0] <= 0 and json.loads(fits)[1] <= 30, "browser: Heatmap's picture fills the page (%s)" % fits)
        c.js("(() => { const cv = document.querySelector('canvas.ai-heat'); const b = cv.getBoundingClientRect();"
             " cv.dispatchEvent(new MouseEvent('click', { bubbles: true, clientX: b.left + b.width * 16.5 / 32, clientY: b.top + b.height * 9.5 / 18 })); })()")
        check(c.wait("location.hash === '#/settings/ai/events' && /Area set/.test(document.querySelector('.pane').textContent) &&"
                     " (() => { const on = [...document.querySelectorAll('.pane .chpick button.on')].map(b => b.textContent); return on.includes('1') &&"
                     " on.includes('People') && !on.includes('Motion'); })() && document.querySelector('.pane select').value === 'yesterday' &&"
                     " (document.querySelectorAll('.pane table.ai-res tbody tr').length > 0 || /Nothing in that time/.test(document.querySelector('.pane').textContent))", 15),
              "browser: a hot spot's click: Event search of CAM1, People, Yesterday, in that area, run at once (%s)"
              % c.js("[...document.querySelectorAll('.pane .chpick button.on')].map(b => b.textContent).join()"))
        c.js("VG.api = window.__apiOrig")
        ar = c.js("Promise.all([VG.api('GET', '/ai/events?from=' + (Math.floor(Date.now() / 1000) - 86400) + '&to=' + Math.floor(Date.now() / 1000)"
                  " + '&camera=1&area=0.4,0.4,0.2,0.2'), VG.api('GET', '/ai/events?from=1&to=2&area=0.9,0,0.5,1'),"
                  " VG.api('GET', '/ai/events?from=1&to=2&camera=1&area=0.938,0.944,0.063,0.056')]).then((r) => r.map((x) => x.status).join(' '))")
        check(ar == "200 400 200", "/ai/events: an area taken, one past the picture refused, the last cell's as the web rounds it taken (%s)" % ar)
        c.js("location.hash = '#/settings/ai/stats'")
        check(c.wait("location.hash === '#/settings/ai/activity' && /Events|cannot be counted/.test(document.querySelector('.pane').textContent)", 15),
              "browser: AI > Activity (the old Statistics' link lands there)")
        # the screen's: Last 7 days first, Camera All or one, the four totals,
        # the five series, the table's columns (or none), the line crossings
        check(c.wait("(() => { const p = document.querySelector('.pane'), t = p.textContent, th = [...p.querySelectorAll('table th')].map(x => x.textContent).join();"
                     " return p.querySelector('select').value === 'week' && p.querySelector('.chpick button.on').textContent === 'All' &&"
                     " /Events.*People.*Vehicles.*Motion/.test(t) && /Motion People Vehicles Lines and fields Other/.test(t.replace(/\\s+/g, ' ')) &&"
                     " (th === 'Camera,Motion,People,Vehicles,Lines and fields,Other,All' || /No events in that time\\./.test(t)) &&"
                     " /Line crossings by the hour of the day/.test(t) && /No line crossings in this time\\.|\\d+ line crossings? in that time, by the hour of the day/.test(t); })()", 10),
              "browser: ... Activity as the screen's: Last 7 days, All, Events People Vehicles Motion, five series, its table, line crossings")
        c.js("location.hash = '#/playback/1/' + (Math.floor(Date.now() / 1000) - 60)")
        check(c.wait("(() => { const v = document.querySelector('.pb video'); return v && v.currentTime > 0; })() ||"
                     " !!document.querySelector('.pb canvas')", 20), "browser: #/playback/1/<time> plays from then")
        search_back(c, shots)
        # Live's context menu and tools, Playback's controls (live.js, playback.js)
        c.js("location.hash = '#/live'")
        c.wait("!!document.querySelector('.grid .tile[data-cam=\"1\"]')", 10)
        c.js("(() => { const t = document.querySelector('.grid .tile[data-cam=\"1\"]'); const r = t.getBoundingClientRect();"
             " t.dispatchEvent(new MouseEvent('contextmenu', {bubbles: true, cancelable: true, clientX: r.left + 20, clientY: r.top + 20})); })()")
        check(c.wait("['Main menu', 'Channels', 'Playback', 'Record', 'Display', 'Split ▸', 'Exit'].every(w =>"
                     " [...document.querySelectorAll('.ctxmenu button')].some(b => b.textContent.trim() === w))", 10),
              "browser: Live, a tile's right button: the screen's context menu")
        # AI events: the bar beside the tiles, its rows, an event as it comes
        c.js(r"""(() => {
          const now = Math.floor(Date.now() / 1000), orig = VG.api;
          window.__apiOrig = orig;
          window.__feed = [{ time: now - 300, camera: 1, type: 'human', recorded: true, source: 'store', duration: 3 }];
          window.__feedAsked = [];
          window.__feedConf = { cameras: 'all', kinds: 'human,plate,face', repeat_s: 30 };
          VG.api = (m, p, b) => {
            if (!p.startsWith('/ai/events')) return orig(m, p, b);
            const q = new URLSearchParams(p.split('?')[1]), from = Number(q.get('from'));
            window.__feedAsked.push([Math.round(Date.now() / 1000 - from), q.get('type')]);
            const l = window.__feed.filter((e) => e.time >= from && q.get('type').split(',').includes(e.type));
            return Promise.resolve({ ok: true, status: 200, data: { total: l.length, events: l, feed: window.__feedConf } });
          };
          [...document.querySelectorAll('.ctxmenu button')].find((b) => b.textContent.trim() === 'AI Events').click();
        })()""")
        check(c.wait("/Person/.test((document.querySelector('.lbody .ai-feed .ai-feed-row') || {}).textContent) &&"
                     " window.__feedAsked.length >= 2 && !/motion/.test(window.__feedAsked[0][1])", 15),
              "browser: AI events: a bar beside the tiles, the person in it; the last hour asked for, then the day (%s)"
              % c.js("JSON.stringify(window.__feedAsked)"))
        check(c.js("(() => { const g = document.querySelector('.grid').getBoundingClientRect(), f = document.querySelector('.ai-feed').getBoundingClientRect();"
                   " return g.right <= f.left + 1 && g.width > 300 && Math.abs(f.height - g.height) < 2; })()"),
              "browser: ... the tiles make room for it")
        c.js("window.__feed.unshift({ time: Math.floor(Date.now() / 1000), camera: 1, type: 'plate', plate: 'A123BC77', recorded: false, source: 'alarm_log',"
             " snapshot: 'ch01_20261126-143204-001_plate.jpg' });"
             " window.__feedAsked.length = 0; performance.clearResourceTimings(); VG.emit('event', { camera: 1, plate: 'A123BC77', event: 'plate' })")
        check(c.wait("(() => { const r = [...document.querySelectorAll('.ai-feed-row')]; return r.length === 2 && /Plate/.test(r[0].textContent) &&"
                     " /A123BC77/.test(r[0].textContent) && performance.getEntriesByType('resource').some((x) => x.name.endsWith('/snapshots/ch01_20261126-143204-001_plate.jpg?small=1')) && window.__feedAsked[0][0] < 200; })()", 10),
              "browser: ... a plate as it is read: its text and picture, only the last minutes asked for")
        if shots:
            time.sleep(2)
            c.shot(os.path.join(shots, "web-ai-events.png"))
        # the same again: one entry with how many; the list in its title; what may show changed meanwhile
        c.js("(() => { const t = Math.floor(Date.now() / 1000); window.__feed.unshift({ time: t, camera: 2, type: 'human', recorded: false, source: 'store' },"
             " { time: t - 9, camera: 2, type: 'human', recorded: false, source: 'store' }); VG.emit('event', { camera: 2, state: 'start', event: 'human' }); })()")
        check(c.wait("(() => { const r = [...document.querySelectorAll('.ai-feed-row')]; return r.length === 3 && /Person ×2/.test(r[0].textContent); })()", 10),
              "browser: ... two people within the repeat time are one entry, ×2")
        c.js("document.querySelector('.ai-feed .what').click()")
        names = "[...document.querySelectorAll('.ctxmenu button')].map((b) => b.textContent).join()"
        check(c.js(names) == "All,Person,Face,Plate", "browser: ... its list: the kinds that may show (%s)" % c.js(names))
        c.js("[...document.querySelectorAll('.ctxmenu button')].find((b) => b.textContent === 'Plate').click()")
        check(c.wait("(() => { const r = [...document.querySelectorAll('.ai-feed-row')]; return r.length === 1 && /A123BC77/.test(r[0].textContent) &&"
                     " window.__feedAsked[window.__feedAsked.length - 1][1] === 'plate' && VG.load('ai_show', []).join() === 'plate'; })()", 10),
              "browser: ... Plate alone: only plates asked for and shown, kept in this browser")
        if shots:
            c.shot(os.path.join(shots, "web-ai-events-list.png"))
        c.js("window.__feedConf = { cameras: 'all', kinds: 'human', repeat_s: 0 }; VG.emit('ws-open')")
        check(c.wait("(() => { const r = [...document.querySelectorAll('.ai-feed-row')]; return !document.querySelector('.ctxmenu') && r.length === 3 &&"
                     " r.every((x) => /Person/.test(x.textContent) && !/×/.test(x.textContent)); })()", 15),
              "browser: ... people alone allowed now, repeats apart: the bar follows")
        c.js("VG.store('ai_show', [])")
        c.js("window.__feed.length = 0; window.__feedAsked.length = 0; VG.emit('ws-open')")
        check(c.wait("window.__feedAsked.length > 0", 10), "browser: ... the connection back: asked for what was missed")
        c.js("VG.api = window.__apiOrig; document.querySelector('.ai-feed-h button:last-child').click()")
        check(c.js("!document.querySelector('.ai-feed') && VG.load('ai_events', true) === false"), "browser: ... its cross puts it away, kept so")
        c.js("(() => { const t = document.querySelector('.grid .tile[data-cam=\"1\"]'); const r = t.getBoundingClientRect();"
             " t.dispatchEvent(new MouseEvent('contextmenu', {bubbles: true, cancelable: true, clientX: r.left + 20, clientY: r.top + 20})); })()")
        c.js("[...document.querySelectorAll('.ctxmenu button')].find(b => b.textContent.trim() === 'Channels').click()")
        check(c.wait("location.hash === '#/settings/camera/channels'", 10), "browser: ... Channels opens the Channels page")
        c.js("location.hash = '#/settings/camera/channels/add/2'")
        check(c.wait("((document.querySelector('.ask.win h3') || {}).textContent || '') === 'Add channel 2'", 10),
              "browser: an empty tile's Add camera opens Manual add for its channel")
        c.js("[...document.querySelectorAll('.ask.win button')].find(b => b.textContent === 'Cancel').click()")
        c.js("location.hash = '#/playback/1/' + (Math.floor(Date.now() / 1000) - 60)")
        check(c.wait("(() => { const v = document.querySelector('.pb video'); return (v && v.currentTime > 0) || !!document.querySelector('.pb canvas'); })()", 20),
              "browser: Playback plays (for its controls)")
        # the screen's controls, in its order; its wheel, drag, drop-downs
        titles = c.js("[...document.querySelectorAll('.pb .ctl > button, .pb .ctl > input')].map(b => b.title.split(/[ :]/)[0]).join()")
        check(titles == "Play,Stop,Backwards,Previous,Next,Slower,Faster,Sound,Volume,Clip,Timelapse,Stream,Files,What,Snapshot,The",
              "browser: ... the screen's controls in its order (%s)" % titles)
        span = lambda: c.js("[...document.querySelectorAll('.pb .ctl .dd')].pop().textContent")
        axis = lambda: c.js("(document.querySelector('.pb .hours span') || {}).textContent")
        c.js("VG.store('pb-zoom', 0)")
        notch = ("((dy) => { const t = document.querySelector('.pb .tl'), r = document.querySelector('.pb .cursor').getBoundingClientRect();"
                 " t.dispatchEvent(new WheelEvent('wheel', {bubbles: true, cancelable: true, deltaY: dy, clientX: r.left, clientY: r.top + 12})); })")
        spans = [span()]
        for dy in (-100, -100, -100, -100):
            c.js(notch + "(%d)" % dy)
            spans.append(span())
        check(spans == ["24h", "6h", "1h", "10m", "10m"], "browser: ... the wheel over the timeline: its span, 24h to 10m (%s)" % spans)
        check(c.js("document.querySelector('.pb .cursor').style.display") == "block" and axis().count(":") == 2,
              "browser: ... about the pointer (the playhead still in view), seconds on the axis at 10m")
        # a zoomed timeline dragged goes along, and plays nothing
        clk0, ax0 = c.js("document.querySelector('.pb .clock').textContent"), axis()
        drag = ("((d) => { const t = document.querySelector('.pb .tl'), r = document.querySelector('.pb-bar').getBoundingClientRect(), y = r.top + 5, m = r.left + r.width / 2;"
                " const f = (n, x) => t.dispatchEvent(new PointerEvent(n, {bubbles: true, button: 0, pointerId: 1, pointerType: 'mouse', clientX: x, clientY: y}));"
                " f('pointerdown', m); f('pointermove', m + d * 100); f('pointermove', m + d * r.width / 3); f('pointerup', m + d * r.width / 3); })")
        c.js(drag + "(1)")
        clk1, ax1 = c.js("document.querySelector('.pb .clock').textContent"), axis()
        dt = [sum(int(x) * m for x, m in zip(t.split()[-1].split(":"), (3600, 60, 1))) for t in (clk0, clk1)]
        check(ax0 != ax1 and abs(dt[1] - dt[0]) <= 2, "browser: ... dragged, it goes along (from %s to %s; the clock %s to %s)" % (ax0, ax1, clk0, clk1))
        # and back: the zoom keeps the playhead's place in the day, late in it
        # the drag took the recording out of view
        c.js(drag + "(-1)")
        check(axis() == ax0, "browser: ... and back (%s)" % axis())
        # a click never takes the playhead to 00:00 and back (it stood at the
        # recorder's midnight while the video loaded)
        c.js(PB_TRACE)
        c.js("(() => { const r = [...document.querySelectorAll('.pb-bar .sp-rec')].pop().getBoundingClientRect(); " + PB_PRESS + "(r.left + r.width / 2); pbt.length = 0; })()")
        c.wait("(() => { const t = document.querySelector('.pbgrid .ptile'); return t && t.dataset.t; })()", 15)
        time.sleep(2.5)
        tr = json.loads(c.js("clearInterval(pbi); JSON.stringify(pbt)"))
        ts = [sum(int(x) * m for x, m in zip(t.split()[0].split(":"), (3600, 60, 1))) for t in tr]
        check(len(ts) >= 2 and max(ts) - min(ts) <= 10 and all(" block " in t for t in tr),
              "browser: ... a click: the playhead there at once and on from there (%s)" % tr[:8])
        # backwards, keyframes; then stopped: paused at the day's first video
        at = "+(document.querySelector('.pbgrid .ptile').dataset.t || 0)"
        c.js("[...document.querySelectorAll('.pb button')].find(b => b.title === 'Backwards').click()")
        c.wait("document.querySelector('.pb .speed').textContent === '-1x keyframes' && " + at + " > 0", 15)
        r0 = c.js(at)
        back = wait_for(lambda: (lambda v: v and v < r0 - 1.5 and v)(c.js(at)), 10)
        check(r0 and back, "browser: ... Backwards plays backwards (%s -> %s)" % (r0, back))
        c.js("[...document.querySelectorAll('.pb button')].find(b => b.title === 'Backwards').click()")
        c.js("[...document.querySelectorAll('.pb button')].find(b => b.title === 'Stop').click();"
             " document.querySelector('.pbgrid .ptile').dataset.t = ''")
        c.wait(at + " > 0", 15)
        s0 = c.js(at)
        time.sleep(1.2)
        check(s0 and s0 < back and c.js(at) == s0, "browser: ... Stop: paused at the day's first video (%s)" % s0)
        c.js("[...document.querySelectorAll('.pb button')].find(b => b.title.startsWith('Play')).click()")
        # the drop-downs, the clip
        drop = ("((t) => { [...document.querySelectorAll('.pb .ctl .dd')].find(b => b.title.startsWith(t)).click();"
                " return document.querySelector('.pbdrop').innerText.replace(/\\s+/g, ' ').trim(); })")
        kinds = c.js(drop + "('What')")
        c.js("[...document.querySelectorAll('.pbdrop input')][3].click()")
        check(kinds == "All Recording Alarm Motion Vehicle Human Animal" and
              "5 of 6" in c.js("[...document.querySelectorAll('.pb .ctl .dd')].find(b => b.title.startsWith('What')).textContent"),
              "browser: ... the kinds shown, a box each (%s)" % kinds)
        c.js("[...document.querySelectorAll('.pbdrop input')][3].click()")
        c.js(drop + "('Files')")
        check(c.wait("/^CAM1: \\d+ files?$/.test(document.querySelector('.pbdrop .dt').textContent) && !!document.querySelector('.pbdrop .frow a[href*=\"export.mp4\"]')", 10),
              "browser: ... Files: the day's, to play or download")
        c.js("document.body.dispatchEvent(new KeyboardEvent('keydown', {key: 'Escape', bubbles: true}))")
        c.js("[...document.querySelectorAll('.pb button')].find(b => b.title.startsWith('Clip')).click(); document.querySelectorAll('.pb input.tf')[0].click()")
        time.sleep(2.5)
        c.js("document.querySelectorAll('.pb input.tf')[1].click()")
        check(c.wait("!!document.querySelector('.pb-bar .sp-clip') && !document.querySelector('.pbdrop') &&"
                     " !![...document.querySelectorAll('.pb .scis button')].find(b => b.title === 'Save the clip')", 5),
              "browser: ... a clip marked, Save offered")
        # Storage and Network details, as the screen's
        c.js("location.hash = '#/settings/network/qos'")
        check(c.wait("(() => { const t = [...document.querySelectorAll('.pane select')][0]; return t && t.value === 'off' &&"
                     " [...document.querySelectorAll('.pane h4')].find(x => x.textContent === 'DSCP per traffic class').hidden; })()", 10),
              "browser: QoS Off: no classes shown, as the screen's")
        c.js("location.hash = '#/settings/storage/quota'")
        c.wait("[...document.querySelectorAll('.pane button')].some(b => /Add quota/.test(b.textContent))", 10)
        c.js("[...document.querySelectorAll('.pane button')].find(b => /Add quota/.test(b.textContent)).click()")
        c.js("(() => { [...document.querySelectorAll('.pane .chpick button')][0].click();"
             " [...document.querySelectorAll('.pane button')].find(b => b.textContent === 'Done').click();"
             " [...document.querySelectorAll('button')].find(b => b.textContent === 'Save').click(); })()")
        check(wait_for(lambda: any(q.get("cameras") == "1" for q in (file_config().get("quota") or [])), 8),
              "browser: Disk Quota, a quota added in its editor (channel 1), Done, Save (%s)" % file_config().get("quota"))
        c.js("location.hash = '#/settings/storage/disks'")
        check(c.wait("[...document.querySelectorAll('.pane th')].map(x => x.textContent).slice(0, 7).join() === 'Disk,Capacity,Used,Mode,Group,State,Health'", 10),
              "browser: Disk Manager's columns, as the screen's")
        c.js("location.hash = '#/settings/storage/maintenance'")
        check(c.wait("['SMART', 'Surface scan'].every(t => [...document.querySelectorAll('.pane button')].some(b => b.textContent === t)) ||"
                     " /No disk/.test(document.querySelector('.pane').textContent)", 10), "browser: Disk Maintenance, SMART and Surface scan")
        # The interface with its link speed, as the API words it; no speed, or a USB bridge: the name alone
        c.js("(() => { window.__sm = VG.api; window.__link = ['SATA', '3.0 Gb/s']; VG.api = (m, p, b) => {"
             " const ok = (data) => Promise.resolve({ ok: true, status: 200, data });"
             " if (m === 'GET' && p === '/disks/sdz/smart') return ok({ disk: 'sdz', available: true, transport: __link[0], model: 'M', capacity: 1e12,"
             "   smart_enabled: true, health: 'passed', verdict: 'good', reason: '', sata: { max: '6.0 Gb/s', current: __link[1] }, attributes: [] });"
             " if (m === 'GET' && p === '/disks') return ok({ managed: true, disks: [{ name: 'sdz', size: 1e12, model: 'M' }], volumes: [], targets: [] });"
             " return __sm(m, p, b); }; })()")
        for link, want in ((["SATA", "3.0 Gb/s"], "SATA 3.0 Gb/s"), (["SATA", None], "SATA"), (["USB", "6.0 Gb/s"], "USB")):
            c.js("window.__link = %s; location.hash = '#/settings/storage/basic'" % json.dumps(link))
            c.wait("!/Surface scan/.test(document.querySelector('.pane').textContent)")
            c.js("location.hash = '#/settings/storage/maintenance'")
            check(c.wait("document.querySelector('.pane').innerText.split(/[\\n\\t]+/).some((t, i, a) => a[i - 1] === 'Interface' && t === %s)"
                         % json.dumps(want), 10), "browser: Disk Maintenance, the interface reads %s" % want)
        c.js("VG.api = window.__sm")
        c.js("location.hash = '#/settings/network/ports'")
        check(c.wait("document.querySelectorAll('.pane input[type=number]').length === 5", 10) and
              not c.wait("/Listening on/.test(document.querySelector('.pane').textContent)", 3),
              "browser: Ports, the five servers' fields, no line for those that listen")
        enc = "document.querySelector('.pane [data-path=\"netip_server.encryption\"] select')"
        check(c.wait("(%s || {}).value === 'enable'" % enc, 5) and
              c.js("[...%s.options].map(o => o.textContent).join()" % enc) == "Disable,Enable,Force",
              "browser: Ports, NETIP's encryption")
        c.js("location.hash = '#/settings/network/ethernet'")
        check(c.wait("!!document.querySelector('.iflist tr[data-if=eth0].on') &&"
                     " [...document.querySelectorAll('.pane h4')].some(x => x.textContent === 'eth0')", 10),
              "browser: Ethernet's list, eth0 selected, its settings")
        # The same page on a board (the answers made up here: a test must
        # not touch the host's network): DHCP off keeps what the lease gave,
        # the change is sent as it is, the way to the new address shown.
        c.js(ETH_BOARD)
        c.js("VG.route()")
        inp = "document.querySelector('.pane [data-path=\"%s\"] input')"
        check(c.wait("(%s || {}).disabled === true" % (inp % "address"), 10) and c.js(inp % "netmask" + ".value") == "255.255.254.0",
              "browser: DHCP's lease shown, greyed")
        c.js(inp % "dhcp" + ".click()")
        got = c.js("['address', 'netmask', 'gateway', 'dns1'].map(k => { const i = document.querySelector('.pane [data-path=\"' + k + '\"] input');"
                   " return i.disabled ? 'off' : i.value; }).join()")
        check(got == "192.0.2.50,255.255.254.0,192.0.2.1,192.0.2.1", "browser: DHCP off: the lease's values stay to be changed (%s)" % got)
        check(c.js("[...document.querySelector('.row[data-path=speed] select').options].map(o => o.textContent).join()") ==
              "Auto,10 Mbit/s,100 Mbit/s", "browser: the speeds the port has")
        check(c.js("!document.querySelector('.pane details, .pane [data-path=undo], .pane [data-path=aliases]') &&"
                   " ['speed', 'mtu', 'vnic'].every(k => !!document.querySelector('.pane [data-path=' + k + ']'))"),
              "browser: speed, MTU and VNIC in the form, nothing folded away")
        c.js(inp % "address" + ".value = '192.0.2.60'")
        c.js(SAVE_CLICK)
        asked = c.wait("document.querySelector('.netapply') && [...document.querySelectorAll('.netapply button')].map(b => b.textContent).join()", 5)
        check(asked == "Cancel,Apply without checking,Apply" and not c.js("window.__sent"), "browser: Save asks how, nothing sent yet (%s)" % asked)
        if shots:
            c.shot(os.path.join(shots, "webui-ethernet-apply-1280x800.png"))
        c.js(APPLY % "Cancel")
        time.sleep(0.5)
        check(c.js("!window.__sent && !document.querySelector('.netapply') && %s.value === '192.0.2.60'" % (inp % "address")),
              "browser: Cancel: nothing sent, what was typed is still there")
        c.js(SAVE_CLICK)
        c.wait("!!document.querySelector('.netapply')", 5)
        c.js(APPLY % "Apply")
        link = c.wait("(document.querySelector('.netmove a') || {}).href", 8)
        sent = c.js("window.__sent")
        check(link and link.startswith("http://192.0.2.60") and link.endswith("/?net=" + "ab" * 16) and sent["confirm"] is True and
              sent["address"] == "192.0.2.60" and sent["netmask"] == "255.255.254.0" and sent["speed"] == 0 and
              c.js("/Undone in 1?\\d+ s/.test(document.querySelector('.netmove').textContent)"),
              "browser: saved: a link to the new address, undone unless opened (%s %s)" % (link, sent))
        if shots:
            c.shot(os.path.join(shots, "webui-ethernet-move-1280x800.png"))
        c.js("window.__pending = null; window.__cfg = window.__sent")
        check(c.wait("!document.querySelector('.netmove') && /Network settings changed/.test(document.querySelector('#toast').textContent)", 8),
              "browser: reached there: said so, nothing asked")
        c.wait("%s && !%s.disabled" % (inp % "address", inp % "address"), 8)
        c.js("%s.value = '192.0.2.61'" % (inp % "address"))
        c.js(SAVE_CLICK)
        c.wait("!!document.querySelector('.netapply')", 5)
        c.js(APPLY % "Apply without checking")
        check(c.wait("window.__sent.address === '192.0.2.61' && window.__sent.confirm === false", 8) and
              c.wait("!document.querySelector('.netmove')", 8) and
              not c.js("/Not reached/.test(document.querySelector('#toast').textContent)"), "browser: Apply without checking: forced, no word of an undo")
        c.js("document.querySelectorAll('.veil').forEach(x => x.remove())")
        # A VLAN: its row opens its settings; one added with the netmask filled in
        c.js("VG.route()")
        check(c.wait("!!document.querySelector('.iflist tr[data-if=\"eth0.10\"]')", 8), "browser: VLAN 10 listed")
        c.js("document.querySelector('.iflist tr[data-if=\"eth0.10\"]').click()")
        check(c.wait(inp % "address" + ".value === '10.0.10.2'", 8) and not c.js("!!document.querySelector('.pane [data-path=dns1], .pane [data-path=speed]')"),
              "browser: VLAN 10's settings, no DNS, no speed")
        c.js("[...document.querySelectorAll('.pane button')].find(b => b.textContent.trim() === 'Add VLAN').click()")
        check(c.wait("[...document.querySelectorAll('.pane h4')].some(x => x.textContent === 'New VLAN on eth0')", 8), "browser: Add VLAN: the form, empty")
        c.js("%s.value = 10" % (inp % "vlan"))
        c.js(SAVE_CLICK)
        check(c.wait("document.querySelector('.row[data-path=vlan] .err').textContent === 'Listed already'", 8), "browser: VLAN 10 again: refused")
        c.js("%s.value = 20; %s.value = '10.0.20.2'" % (inp % "vlan", inp % "address"))
        c.js(NOW % "Add")
        check(c.wait("window.__vlan && window.__vlan.join() === '/network/interfaces/eth0.20,10.0.20.2,255.255.255.0'", 8),
              "browser: VLAN 20 sent, nothing asked (%s)" % c.js("window.__vlan"))
        # Aliases: rows of the tree
        c.js("VG.route()")
        al = ".iflist tr[data-if=\"eth0 10.10.0.250/24\"]"
        check(c.wait("!!document.querySelector('%s')" % al, 8) and
              c.js("[...document.querySelectorAll('.iflist tbody tr')].map(t => t.dataset.if).join()") ==
              "eth0,eth0 10.10.0.250/24,eth0 192.168.0.250/24,eth0.10,eth1,wlan0", "browser: the aliases under their interface")
        c.js("document.querySelector('.iflist tr[data-if=\"eth0 192.168.0.250/24\"]').click()")
        check(c.wait(inp % "address" + ".disabled", 5) and c.js(IFBTN % "Remove" + ".disabled"), "browser: VNIC's alias: shown, not to be changed")
        c.js("document.querySelector('%s').click()" % al)
        check(c.wait(inp % "address" + ".value === '10.10.0.250'", 5) and c.js(inp % "netmask" + ".value") == "255.255.255.0" and
              c.js("[...document.querySelectorAll('.acts.now button')].map(b => b.textContent).join()") == "Apply,Cancel" and
              not c.js(IFBTN % "Remove" + ".disabled") and not c.js("!!document.querySelector('.pane [data-path=dhcp], .pane [data-path=mtu]')"),
              "browser: an alias: its address and netmask, nothing else")
        if shots:
            c.shot(os.path.join(shots, "webui-ethernet-alias-1280x800.png"))
        c.js(IFBTN % "Add alias" + ".click()")
        c.wait("[...document.querySelectorAll('.pane h4')].some(x => x.textContent === 'New alias on eth0')", 5)
        if shots:
            c.shot(os.path.join(shots, "webui-ethernet-alias-new-1280x800.png"))
        c.js("%s.value = '172.16.0.9'; %s.value = '255.0.255.0'" % (inp % "address", inp % "netmask"))
        c.js(NOW % "Add")
        check(c.wait("/not a netmask/.test(document.querySelector('#toast').textContent)", 5) and not c.js("window.__al"), "browser: a bad netmask: refused")
        c.js("%s.value = '255.255.0.0'" % (inp % "netmask"))
        c.js(NOW % "Add")
        check(c.wait("window.__al && JSON.stringify(window.__al)", 5) ==
              '{"vnic":true,"aliases":[{"interface":"eth0","address":"10.10.0.250/24"},{"interface":"eth0","address":"172.16.0.9/16"}]}',
              "browser: an alias added beside the user's others (%s)" % c.js("JSON.stringify(window.__al)"))
        c.wait("!!document.querySelector('%s')" % al, 8)
        c.js("window.__al = null; document.querySelector('%s').click()" % al)
        c.js(IFBTN % "Remove" + ".click()")
        c.wait("!!document.querySelector('.ask button.danger')", 5)
        c.js("document.querySelector('.ask button.danger').click()")
        check(c.wait("window.__al && window.__al.aliases.length === 0", 5), "browser: an alias removed after the question")
        c.js("VG.route()")
        c.wait("!!document.querySelector('.iflist tr[data-if=\"eth0.10\"]')", 8)
        c.js("document.querySelector('.iflist tr[data-if=\"eth0.10\"]').click()")
        if shots:
            c.shot(os.path.join(shots, "webui-ethernet-vlan-1280x800.png"))
        c.js("VG.api = window.__api; location.hash = '#/settings/network/ports'")
        # Playback of two cameras at once, the screen's 2x2 (up to four)
        c.js("location.hash = '#/playback'")
        c.wait("!!document.querySelector('.chpick button[title^=\"D01\"]')", 10)
        c.js("(() => { const on = (n) => document.querySelector('.chpick button[title^=\"D0' + n + '\"]').classList.contains('on');"
             " for (const n of [1, 2]) if (!on(n)) document.querySelector('.chpick button[title^=\"D0' + n + '\"]').click(); })()")
        check(c.wait("document.querySelectorAll('.pbgrid .ptile').length === 2 && document.querySelectorAll('.pb-bar .track[data-cam]').length === 2", 10),
              "browser: Playback, two cameras: two tiles, a track each")
        # The clock on Auto, with a short sub-stream span of CAM1 that day
        # and its main stream recorded at the time played: Record Mode's
        # Auto above records a keyframe of CAM1's sub-stream (a 40 ms span)
        # or none, by the timing; with none, its sub-stream is recorded
        # until a span shows and stopped again. Auto plays the sub-stream
        # only where it has video at the time, the main stream elsewhere
        # (docs/web.md): a picture, never "No recording from here".
        subs = ("(() => { const d = new Date(); d.setHours(0, 0, 0, 0); const a = d.getTime() / 1000;"
                " return VG.api('GET', '/record/spans?camera=1&stream=sub&from=' + a + '&to=' + (a + 86400))"
                ".then(r => JSON.stringify(r.ok ? r.data.spans.map(x => [x.from, x.to]) : null)); })()")
        sub_mode = ("VG.get('/config/cameras').then(l => { l[0].record_sub = '%s';"
                    " return VG.api('PUT', '/config/cameras', l).then(r => r.ok); })")
        stray = json.loads(c.js(subs) or "null") or []
        made = None
        if not stray:
            c.js(sub_mode % "manual")
            made = wait_for(lambda: json.loads(c.js(subs) or "null"), 30, 0.1)
            c.js(sub_mode % "stop")
        sp = json.loads(c.js(subs) or "null") or []
        check(sp and c.wait("VG.get('/config/cameras').then(l => l[0].record_sub === 'stop')", 5),
              "browser: CAM1's sub-stream recorded a moment that day, then stopped (%s; %s)" %
              ("from Record Mode's Auto" if stray else "made", ", ".join("%.3f s" % (b - a) for a, b in sp)))
        c.js("VG.store('pb-cams', [{cam: 1, pref: 'auto'}, {cam: 2, pref: 'auto'}]); location.hash = '#/live'")
        c.wait("!!document.querySelector('.grid .tile')", 10)
        c.js("location.hash = '#/playback'")
        check(c.wait("document.querySelectorAll('.pbgrid .ptile').length === 2 && document.querySelectorAll('.pb-bar .track[data-cam]').length === 2 &&"
                     " /^Auto/.test([...document.querySelectorAll('.pb button')].find(b => b.title.startsWith('Stream')).textContent)", 10),
              "browser: ... opened again: the two cameras kept, each on Auto")
        c.wait("document.querySelectorAll('.pb-bar .sp-rec').length > 0", 15)
        # a time both cameras recorded: the middle of where their last spans overlap
        # (one whose video starts later would wait for it, rightly, with no time yet)
        c.wait("[...document.querySelectorAll('.pb-bar .track[data-cam]')].every(t => t.querySelector('.sp-rec'))", 15)
        c.js("(() => { const b = document.querySelector('.pb-bar');"
             " const last = [...b.querySelectorAll('.track[data-cam]')].map(t => [...t.querySelectorAll('.sp-rec')].pop().getBoundingClientRect());"
             " const l = Math.max(...last.map(r => r.left)), rr = Math.min(...last.map(r => r.right));"
             " const x = rr > l ? (l + rr) / 2 : last[0].left + last[0].width / 2;"
             " " + PB_PRESS + "(x); })()")
        # each tile's recording time (data-t, the page's tick): both there,
        # within 2 s of each other, both moving on
        tt = "JSON.stringify([...document.querySelectorAll('.pbgrid .ptile')].map(t => t.dataset.t === undefined || t.dataset.t === '' ? null : +t.dataset.t))"
        both = lambda: (lambda v: v and len(v) == 2 and None not in v and abs(v[0] - v[1]) <= 2)(json.loads(c.js(tt) or "null"))
        t0 = json.loads(c.js(tt) or "null") if wait_for(both, 40) else None
        time.sleep(3)
        # a tile going over to its other stream (Auto) takes a new init: a
        # moment without a time
        wait_for(both, 5)
        t1 = json.loads(c.js(tt) or "null")
        check(t0 and t1 and both() and all(y > x + 0.5 for x, y in zip(t0, t1)),
              "browser: ... both play from the same time, on one clock (%s -> %s; tiles: %s)" % (t0, t1,
              c.js("JSON.stringify([...document.querySelectorAll('.pbgrid .ptile')].map(t => [t.dataset.cam, t.dataset.t, (t.querySelector('.msg') || {}).textContent, !!t.querySelector('canvas.soft'), (t.querySelector('video') || {}).currentTime]))")))
        msgs = c.js("JSON.stringify([...document.querySelectorAll('.pbgrid .ptile .msg')].map(m => m.textContent))")
        check("No recording" not in (msgs or ""), "browser: ... on Auto, CAM1's short sub-stream span that day: both show a picture (%s)" % msgs)
        # the recorder's Auto: the main stream at the time played, the
        # sub-stream inside its span
        sp = json.loads(c.js(subs) or "null") or sp         # as recorded by now
        at = (t0 or [0])[0]
        ask = ("VG.raw('GET', '/record/init?camera=1&stream=auto&at=%s').then(r => r.ok ? r.headers.get('X-Vigil-Stream') : 'HTTP ' + r.status)")
        on_main = c.js(ask % at) if at else None
        on_sub = c.js(ask % ("%.3f" % ((sp[-1][0] + sp[-1][1]) / 2))) if sp else None     # its middle: the times are to the ms
        check(on_main == "main" or (sp and any(a <= at < b for a, b in sp) and on_main == "sub"),
              "browser: record/init stream=auto at the time played: CAM1's main stream (%s)" % on_main)
        check(on_sub == "sub", "browser: ... at its sub-stream's span: the sub-stream (%s)" % on_sub)
        # played on into it: the main stream's fragments end where the
        # sub-stream's video starts (a new init there), and from there on
        # the sub-stream's, and after it the main stream's again
        frag = ("VG.raw('GET', '/record/fragments?camera=1&stream=auto&count=64&from=%s%s').then(r => JSON.stringify(r.ok ?"
                " [r.headers.get('X-Vigil-Stream'), +r.headers.get('X-Vigil-Next'), r.headers.get('X-Vigil-Format-Change')] : r.status))")
        walk, nx = [], ("%.3f" % (sp[-1][0] - 5)) if sp else None
        for i in range(12 if nx else 0):
            # on (cont=1), or from a new init (a player's play there): from the fragment holding it
            v = json.loads(c.js(frag % (nx, "&cont=1" if i and walk[-1][2] != "1" else "")) or "null")
            walk.append(v)
            if not isinstance(v, list) or not v[1]:
                break
            if v[2] == "1" and len([w for w in walk if isinstance(w, list) and w[2] == "1"]) >= 2:
                break
            nx = "%.3f" % v[1]
        kinds = [w[0] for w in walk if isinstance(w, list)]
        check(sp and "sub" in kinds and kinds[0] == "main" and kinds.index("sub") > 0 and
              all(isinstance(w, list) for w in walk) and walk[kinds.index("sub") - 1][2] == "1" and
              sp[-1][0] - 0.001 <= walk[kinds.index("sub") - 1][1] <= sp[-1][0] + 0.002,
              "browser: record/fragments stream=auto played on: main, a new init where the sub-stream starts, then it (%s)" % walk)
        c.js("[...document.querySelectorAll('.pbgrid .ptile')][1].click()")
        check(c.wait("[...document.querySelectorAll('.pbgrid .ptile')][1].classList.contains('cur')", 5), "browser: ... a click chooses a tile")
        # Paused, a camera taken out: the one left stays paused (Pause is the page's)
        c.js("document.querySelector('.pb .ctl button[title=\"Play or pause\"]').click()")
        time.sleep(1)
        c.js("document.querySelector('.chpick button[title^=\"D01\"]').click()")
        one = lambda: (lambda v: v and len(v) == 1 and v[0] is not None)(json.loads(c.js(tt) or "null"))
        p0 = json.loads(c.js(tt) or "null") if wait_for(one, 15) else None
        time.sleep(3)
        p1 = json.loads(c.js(tt) or "null")
        check(p0 and p1 and abs(p1[0] - p0[0]) < 0.3, "browser: ... paused, a camera taken out: the other stays paused (%s -> %s)" % (p0, p1))
        c.js("document.querySelector('.pb .ctl button[title=\"Play or pause\"]').click()")
        # Digital zoom, as the screen's: the wheel over a tile zooms about the
        # point under the pointer (3 notches double), a drag moves the
        # picture, the chip shows it and a click on it is the whole picture
        c.js("location.hash = '#/live'")
        c.wait("!!document.querySelector('.grid .tile:not(.empty)')", 10)
        tile = "document.querySelector('.grid .tile:not(.empty)')"
        # display.video_aspect in a 320x180 box (app.js, VG.aspectFix): the
        # picture stretched over it, then scaled to the camera's shape (4:3)
        # about its middle; fill cuts nothing before the box does; with the
        # shape not known the browser fits or covers the picture itself
        ar = json.loads(c.js(
            "(() => { const b = document.createElement('div'); b.style.cssText = 'position:fixed;width:320px;height:180px';"
            " document.body.appendChild(b); const o = [];"
            " for (const [m, r] of [['fit', 4 / 3], ['fill', 4 / 3], ['stretch', 4 / 3], ['fill', 0]]) {"
            "   VG.aspectFix(b, m, r); o.push([b.className, b.style.getPropertyValue('--arfix')]); }"
            " VG.aspectForget(b); b.remove(); return JSON.stringify(o); })()") or "[]")
        check(ar == [["fill", "translate(12.5%, 0%) scale(0.75, 1)"],
                     ["fill", "translate(0%, -16.666666666666664%) scale(1, 1.3333333333333333)"],
                     ["fill", "translate(0px, 0px)"], ["cover", "translate(0px, 0px)"]],
              "browser: video_aspect: fit, fill, stretch at the camera's shape; fill not known: covered (%s)" % ar)
        c.js("(() => { const t = %s, r = t.getBoundingClientRect();"
             " for (let i = 0; i < 3; ++i) t.dispatchEvent(new WheelEvent('wheel', {bubbles: true, cancelable: true, deltaY: -100,"
             " clientX: r.left + r.width / 4, clientY: r.top + r.height / 4})); })()" % tile)
        # the matrix: 2x, and the quarter point (under the pointer) still there: moved by -1/4 of the tile
        mx = "(() => { const t = %s, v = t.querySelector('video'), m = new DOMMatrix(getComputedStyle(v).transform);" \
             " return JSON.stringify([m.a, m.e / v.offsetWidth, m.f / v.offsetHeight, t.querySelector('.dzchip').textContent]); })()" % tile
        zm = json.loads(c.js(mx) or "[0,0,0,\"\"]")
        check(abs(zm[0] - 2) < 0.01 and abs(zm[1] + 0.25) < 0.01 and abs(zm[2] + 0.25) < 0.01 and zm[3] == "2.0x",
              "browser: zoom: three notches of the wheel over a tile's quarter point, 2x with that point still under the pointer (%s)" % zm)
        before = c.js("%s.style.getPropertyValue('--dz')" % tile)
        c.js("(() => { const t = %s, r = t.getBoundingClientRect(), o = (x, y, b) => ({bubbles: true, pointerId: 7, pointerType: 'mouse', button: 0, buttons: b,"
             " clientX: r.left + x, clientY: r.top + y}); t.dispatchEvent(new PointerEvent('pointerdown', o(60, 60, 1)));"
             " t.dispatchEvent(new PointerEvent('pointermove', o(80, 70, 1))); t.dispatchEvent(new PointerEvent('pointerup', o(80, 70, 0))); })()" % tile)
        after = c.js("%s.style.getPropertyValue('--dz')" % tile)
        check(before != after and "scale(2)" in (after or ""), "browser: zoom: dragged, the picture moves (%s -> %s)" % (before, after))
        c.js("%s.querySelector('.dzchip').click()" % tile)
        check(c.js("%s.style.getPropertyValue('--dz')" % tile) in DZ_NONE and c.js("%s.querySelector('.dzchip').classList.contains('hidden')" % tile),
              "browser: zoom: the chip is the whole picture again")
        # a touchpad's small steps add up (none is lost to the snap back at 1x)
        c.js("(() => { const t = %s, r = t.getBoundingClientRect();"
             " for (let i = 0; i < 30; ++i) t.dispatchEvent(new WheelEvent('wheel', {bubbles: true, cancelable: true, deltaY: -4,"
             " clientX: r.left + r.width / 2, clientY: r.top + r.height / 2})); })()" % tile)
        small = json.loads(c.js(mx) or "[0,0,0,\"\"]")
        check(small[0] > 1.2, "browser: zoom: a touchpad's small wheel steps add up (%s)" % small)
        c.js("%s.querySelector('.dzchip').click()" % tile)
        # two fingers spreading off-centre: the picture point under their middle stays under it
        c.js("(() => { const t = %s, r = t.getBoundingClientRect(), ev = (k, id, x, y) => t.dispatchEvent(new PointerEvent(k,"
             " {bubbles: true, pointerId: id, pointerType: 'touch', isPrimary: id === 11, clientX: r.left + x, clientY: r.top + y}));"
             " ev('pointerdown', 11, 60, 50); ev('pointerdown', 12, 100, 50); ev('pointermove', 12, 101, 50); ev('pointermove', 12, 140, 50);"
             " ev('pointerup', 11, 60, 50); ev('pointerup', 12, 140, 50); })()" % tile)
        pz = json.loads(c.js("(() => { const t = %s, v = t.querySelector('video'), m = new DOMMatrix(getComputedStyle(v).transform);"
                             " return JSON.stringify([m.a, m.e, m.f]); })()" % tile) or "[0,0,0]")
        # spread from 41 to 80 px about 80.5 -> 100 px: s = 80/41; the point under 80.5 (and y 50) comes to 100 (and 50)
        sc = 80 / 41.0
        check(abs(pz[0] - sc) < 0.02 and abs((100 - pz[1]) / pz[0] - 80.5) < 1.5 and abs((50 - pz[2]) / pz[0] - 50) < 1.5,
              "browser: zoom: a pinch moving as it spreads keeps the picture under the fingers' middle (%s)" % pz)
        c.js("%s.querySelector('.dzchip').click()" % tile)
        # A touch screen: a tile's tools hidden in a split (taps on them do
        # nothing), shown for a few seconds after a tap on one camera
        c.call("Emulation.setTouchEmulationEnabled", enabled=True, maxTouchPoints=5)
        c.js("location.hash = '#/live'")
        c.wait("document.querySelectorAll('.grid .tile').length > 1 && !!document.querySelector('.grid .tile .btns')", 10)
        def tap_tile():
            r = json.loads(c.js("(() => { const r = document.querySelector('.grid .tile:not(.empty)').getBoundingClientRect();"
                                " return JSON.stringify([r.left + r.width / 2, r.top + r.height / 2]); })()"))
            pt = [{"x": r[0], "y": r[1]}]
            c.call("Input.dispatchTouchEvent", type="touchStart", touchPoints=pt)
            c.call("Input.dispatchTouchEvent", type="touchEnd", touchPoints=[])
        pe = "getComputedStyle(document.querySelector('.grid .tile:not(.empty) .btns')).pointerEvents"
        hov = c.js("matchMedia('(hover: none) and (pointer: coarse)').matches")
        tap_tile()
        time.sleep(0.5)
        split = c.js(pe)
        c.js("document.querySelector('.grid .tile:not(.empty)').dispatchEvent(new MouseEvent('dblclick', {bubbles: true}))")
        c.wait("document.querySelector('.grid').classList.contains('one')", 5)
        tap_tile()
        time.sleep(0.5)
        shown = c.js(pe)
        time.sleep(4.5)
        later = c.js(pe)
        check(hov is True and split == "none" and shown == "auto" and later == "none",
              "browser: touch: tools hidden in a split, shown after a tap on one camera, gone after 4 s (hover none %s; %s, %s, %s)" % (hov, split, shown, later))
        # ... two fingers on that one camera zoom its picture (not the page:
        # touch-action none there), in a split nothing
        def pinch(spread):
            r = json.loads(c.js("(() => { const r = document.querySelector('.grid .tile:not(.empty)').getBoundingClientRect();"
                                " return JSON.stringify([r.left + r.width / 2, r.top + r.height / 2]); })()"))
            pts = lambda d: [{"x": r[0] - d, "y": r[1], "id": 1}, {"x": r[0] + d, "y": r[1], "id": 2}]
            c.call("Input.dispatchTouchEvent", type="touchStart", touchPoints=pts(20))
            for d in (40, 60, 80, 20 + spread):
                c.call("Input.dispatchTouchEvent", type="touchMove", touchPoints=pts(d))
            c.call("Input.dispatchTouchEvent", type="touchEnd", touchPoints=[])
        ta = c.js("getComputedStyle(document.querySelector('.grid .tile:not(.empty)')).touchAction")
        pinch(80)
        one = c.js("document.querySelector('.grid .tile:not(.empty) .dzchip').textContent")
        vv = c.js("visualViewport.scale")
        check(ta == "none" and one and one != "1.0x" and float(one.rstrip("x")) > 1.5 and vv == 1,
              "browser: touch: a pinch on one camera zooms its picture, not the page (touch-action %s, %s, page %s)" % (ta, one, vv))
        c.js("document.querySelector('.grid .tile:not(.empty) .dzchip').click()")
        c.js("[...document.querySelectorAll('.live .tools button')].find(b => /All cameras/.test(b.textContent))?.click()")
        c.wait("!document.querySelector('.grid').classList.contains('one')", 5)
        pinch(80)
        split = c.js("JSON.stringify([getComputedStyle(document.querySelector('.grid .tile:not(.empty)')).touchAction,"
                     " document.querySelector('.grid .tile:not(.empty)').style.getPropertyValue('--dz') || 'none', visualViewport.scale])")
        check(split and json.loads(split)[1] in DZ_NONE and json.loads(split)[2] == 1,
              "browser: touch: in a split a pinch zooms neither the tile nor the page (%s)" % split)
        c.call("Emulation.setTouchEmulationEnabled", enabled=False)
        # Menu after a long page scrolled to its end: Menu's cards at the top
        c.js("location.hash = '#/settings/operation/logs/alarms'")
        time.sleep(1.5)
        c.js("(() => { document.getElementById('main').scrollTop = 1e6; for (const x of document.querySelectorAll('.pane')) x.scrollTop = 1e6;"
             " window.scrollTo(0, 1e6); })()")
        c.js("[...document.querySelectorAll('#nav a')].find(a => a.getAttribute('href') === '#/menu').click()")
        c.wait("!!document.querySelector('.menu .card')", 5)
        time.sleep(0.5)
        cards = c.js("JSON.stringify([...document.querySelectorAll('.menu .card .tx')].map(x => [x.firstChild.textContent, x.lastChild.textContent]))")
        check(json.loads(cards or "[]") == [["PLAYBACK", "View, search and play recorded video."],
                                            ["AI", "View, search and play back smart events."],
                                            ["EVENTS", "Live alarms, camera, recorder and system events."],
                                            ["OPERATION", "System information; update, configuration import and export."],
                                            ["BACKUP", "Search and back up video files."],
                                            ["DISPLAY", "Display settings and OSD."]],
              "browser: the menu's cards, titles and texts as the screen's (%s)" % cards)
        top = c.js("JSON.stringify([Math.round(document.querySelector('.menu .card').getBoundingClientRect().top),"
                   " document.getElementById('main').scrollTop, window.scrollY,"
                   " Math.round(document.getElementById('main').getBoundingClientRect().top)])")
        t = json.loads(top) if top else [9999, 0, 0, 0]
        check(t[0] < 300 and t[2] == 0, "browser: Menu after a page scrolled down: its cards at the top (card %s, main %s, window %s, main at %s)" % tuple(t))
        c.js("document.getElementById('exit').click()")
        check(c.wait("[...document.querySelectorAll('.ask.exit button')].map(b => b.textContent).join() === 'Logout,Reboot,Shutdown,Cancel'", 5),
              "browser: Exit asks Logout, Reboot, Shutdown, as the screen's")
        c.js("[...document.querySelectorAll('.ask.exit button')].find(b => b.textContent === 'Cancel').click()")
        caps = c.js("JSON.stringify([VG.lacks(1, 'talk'), VG.status.channels[0] && VG.status.channels[0].kind])")
        check(caps and json.loads(caps) == ["", "ip"], "browser: CAM1 is an IP camera, it may be talked to (%s)" % caps)
        if shots:
            c.shot(os.path.join(shots, "webui-settings-1280x800.png"))
            for hsh, name in (("#/settings/camera/channels", "cameras"), ("#/settings/account/groups", "groups"),
                              ("#/settings/display/osd", "osd"), ("#/playback", "playback"), ("#/menu", "menu"),
                              ("#/settings/storage/basic", "storage-basic"), ("#/settings/storage/schedule", "schedule"),
                              ("#/settings/storage/recmode", "recmode"), ("#/settings/operation/logs/alarms", "logs-alarms"),
                              ("#/settings/system/general", "system-general")):
                c.js("location.hash = %s" % json.dumps(hsh))
                time.sleep(1.5)
                c.shot(os.path.join(shots, "webui-%s-1280x800.png" % name))
            c.size(390, 844)
            for hsh, name in (("#/live", "live"), ("#/settings/storage/basic", "settings"), ("#/menu", "menu"),
                              ("#/playback", "playback"), ("#/settings/camera/channels", "channels"), ("#/settings/storage/disks", "disks"),
                              ("#/settings/alarm/live", "alarm"), ("#/settings/ai/events", "ai"), ("#/settings/operation/status", "status"),
                              ("#/settings/backup/search", "backup"), ("#/settings/network/ethernet", "ethernet")):
                c.js("location.hash = %s" % json.dumps(hsh))
                time.sleep(4 if name == "live" else 1.5)
                c.shot(os.path.join(shots, "webui-%s-phone-390x844.png" % name))
        # Every settings page of every screen opens, each the page asked for
        # (not its screen's first), its render finished without an error
        # (a helper a page's file does not import, say). The pages listed
        # here, not read from the sidebar: one that is no longer registered
        # is missed.
        pages = {
            "camera": [("channels", "Channels")],
            "network": [("ethernet", "Ethernet"), ("wifi", "Wi-Fi"), ("lte", "LTE"), ("ports", "Ports"), ("ddns", "DDNS"), ("upnp", "UPnP"),
                        ("smtp", "SMTP"), ("telegram", "Telegram"), ("hooks", "Webhooks"), ("alarm", "Alarm center"), ("qos", "QoS"),
                        ("lldp", "LLDP"), ("p2p", "P2P"), ("rtmp", "RTMP")],
            "storage": [("basic", "Basic"), ("schedule", "Schedule"), ("recmode", "Record Mode"), ("disks", "Disk Manager"), ("raid", "RAID"),
                        ("groups", "Disk Groups"), ("quota", "Disk Quota"), ("maintenance", "Disk Maintenance"), ("nas", "Network Storage")],
            "system": [("general", "General"), ("api", "HTTP API"), ("zero", "Zero channel")],
            "account": [("users", "Users"), ("groups", "Groups")],
            "operation": [("status", "Status"), ("bitrate", "Bitrate"), ("firmware", "Upgrade"), ("maintenance", "Maintenance"), ("mode", "Mode"),
                          ("export", "Export"), ("import", "Import"), ("reset", "Factory reset"), ("logs", "Logs")],
            "display": [("output", "Output"), ("osd", "OSD"), ("ai", "AI Events"), ("views", "Views")],
            "alarm": [("live", "Live alarms"), ("camera", "Camera events"), ("recorder", "Recorder events"),
                      ("system", "System alarms"), ("actions", "Actions")],
            "backup": [("search", "Search"), ("timelapse", "Timelapse"), ("jobs", "Jobs")],
            "ai": [("events", "Event search"), ("plates", "Licence plates"), ("heatmap", "Heatmap"), ("activity", "Activity")],
        }
        bad, n = [], 0
        for g, subs in pages.items():
            for sid, title in subs:
                n += 1
                c.js("location.hash = %s" % json.dumps("#/settings/%s/%s" % (g, sid)))
                st = c.wait("(() => { const p = document.querySelector('.set .pane');"
                            " return document.title.endsWith(%s) && p && p.dataset.rendered ? p.dataset.rendered : ''; })()"
                            % json.dumps(" - " + title + " - vigil"), 10)
                if st != "ok":
                    bad.append("%s/%s: %s (%s)" % (g, sid, st or "not shown", c.js("document.title")))
        check(n == 54 and not bad, "browser: all %d settings pages open, each the one asked for (%s)" % (n, bad[:3]))
        custom_views(c, file_config, shots)
        languages(c, base)
        check(not c.errors, "browser: no script errors (%s)" % c.errors[:3])
    finally:
        c.close()


# A camera with every light and parameter, its log, an update (the answers
# made up here): GET and PUT of /channels/<n>/camera; the last PUT in __put.
IPC = """(() => { if (window.__ipc) return; const num = (v, max, u) => ({ value: v, min: 0, max: max || 100, unit: u }), on = (v) => ({ value: v });
  const ch = (v, ...o) => ({ value: v, options: o }), us = [20000, 8333, 4000, 2000, 1000, 500, 250, 100];
  const st = (w, sub) => ({ enabled: sub ? on(true) : { value: true, fixed: true }, audio: on(!sub), codec: ch('h265+', 'h264', 'h264+', 'h265', 'h265+', 'h265++'),
    resolution: sub ? { value: w, options: [w, '704x576', '352x288'], names: ['HD1', 'D1', 'CIF'], with_main: { '2560x1440': [w, '352x288'] } } : { value: w, options: [w, '1920x1080'], names: ['4M', '1080P'] },
    fps: { value: sub ? 15 : 20, min: 1, max: 25 }, bitrate_mode: ch('vbr', 'cbr', 'vbr'),
    bitrate: num(sub ? 426 : 3316, 16384, 'kbit/s'), gop: num(2, 12, 's'), profile: ch('main', 'main'), quality: { value: 4, min: 1, max: 6 } });
  const cam = window.__cam = { channel: 1, state: 'ready', error: '', backend: { image: 'netip', encoding: 'netip', osd: 'netip', light: 'netip', params: 'netip' },
    image: { brightness: num(50), contrast: num(50), saturation: num(50), sharpness: num(50), hue: num(50), mirror: on(false), flip: on(false), wdr: on(false), wdr_level: num(50),
      day_night: ch('smart', 'auto', 'day', 'night', 'smart', 'white', 'ir', 'plate') },
    encoding: { main: st('2560x1440'), sub: st('800x448', true), power: 1920 * 1080 * 45, vbr: { fps: 25, h265_pct: 65, i_frame: 9,
      rates: { '2560x1440': [1536, 3072, 4096, 6144, 8192, 10240], '1920x1080': [1024, 2048, 3072, 4096, 6144, 8192], '800x448': [384, 512, 768, 1024, 1536, 2048], '704x576': [512, 768, 1024, 1536, 2048, 2560], '352x288': [64, 192, 384, 512, 768, 1024] } } },
    osd: { name: { value: 'Gate', max_length: 31 }, name_shown: on(true), name_position: ch('top_left', 'top_left', 'top_right'), time_shown: on(true), time_position: ch('top_right', 'top_left', 'top_right') },
    light: { white_light: ch('auto', 'auto', 'on', 'timer', 'off'), white_light_from: { value: '18:00' }, white_light_to: { value: '06:00' }, white_light_brightness: num(50),
      white_light_seconds: num(60, 600, 's'), white_light_sensitivity: num(3, 5), backlight: ch('off', 'off', 'on', 'auto'), over_exposure_guard: on(false), highlight: num(0),
      ir_cut: ch('with_light', 'with_light', 'auto'), ir_cut_swap: on(false), day_night_threshold: num(30), day_night_switch: ch('auto', 'auto', 'day', 'night', 'timer'),
      day_from: { value: '07:00' }, day_to: { value: '18:00' }, day_night_sensitivity: num(3, 5), special_night: on(false) },
    params: { exposure: { value: 0, options: [0, ...us], unit: 'us' }, exposure_min: { value: 100, options: us, unit: 'us' }, exposure_max: { value: 65536, options: [...us, 65536], unit: 'us' },
      exposure_level: num(50), exposure_sensitivity: num(5, 10), metering: ch('average', 'average', 'center'), auto_gain: on(true), gain: num(50), slow_shutter: ch('low', 'off', 'low', 'medium', 'high'),
      auto_iris: on(false), white_balance: ch('auto', 'auto', 'indoor', 'outdoor'), anti_flicker: on(false), noise_day: num(3, 5), noise_night: num(3, 5), defog: on(false), defog_level: num(50),
      stabilise: on(false), lens_correction: on(false), low_light: on(true), corridor: ch('off', 'off', 'corridor1', 'mirrored', 'corridor2'), speaker_volume: num(60), style: ch('style1', 'default', 'style1', 'style2') },
    texts: { max: 2, max_length: 31, positions: ['top_left', 'top_right', 'bottom_left', 'bottom_right'], lines: [{ text: 'Dock', position: 'bottom_left' }] },
    masks: { max: 4, areas: [{ x: 0.1, y: 0.1, width: 0.2, height: 0.2 }] },
    roi: { max: 3, level: { min: 0, max: 5 }, areas: [] } };
  const det = window.__det = { state: 'ready', backend: 'netip', supported: ['motion', 'human', 'vehicle', 'line_crossing', 'intrusion'],
    editable: { enabled: ['motion', 'human'], sensitivity: { motion: 20, human: 1 }, motion_region: { columns: 22, rows: 18 }, lines: 4, fields: 4, line_direction: true, field_points: 8,
      alarm: { siren: true, sounds: [{ id: 520, name: 'Please leave' }, { id: 529, name: 'Howl' }], repeat: 3600, light: true }, traces: true },
    settings: { enabled: ['motion', 'line_crossing'], sensitivity: { motion: 60, human: 50 }, motion_region: Array.from({ length: 18 }, (_, r) => (r < 9 ? '0' : '1').repeat(22)),
      lines: [{ a: [0.1, 0.6], b: [0.9, 0.66], direction: 'a_to_b' }], fields: [[[0.2, 0.2], [0.5, 0.2], [0.5, 0.45], [0.2, 0.45]]],
      alarm: { siren: false, sound: 520, repeat: 0, light: true }, traces: false } };
  const ok = (data) => Promise.resolve({ ok: true, status: 200, data }), real = window.__ipc = VG.api;
  VG.api = (m, p, b) => {
    if (/^[/]channels[/]\\d+[/]detection/.test(p)) {
      if (m === 'PUT') { window.__detput = b; det.settings = b.settings; }
      return ok(JSON.parse(JSON.stringify(Object.assign({ verified: true }, det))));
    }
    const q = /^[/]channels[/](\\d+)[/]camera(?:[/](\\w+))?/.exec(p);
    if (!q) return real(m, p, b);
    if (q[2] === 'info') return ok({ model: 'IPC-DM-G6S', hardware: 'GK7205V300', firmware: 'V5.00.R02', built: '2026-05-25 14:45:45', serial: '0123456789abcdef', ip: '192.0.2.10', mac: '02:00:5e:00:53:01', time: '2026-12-26 12:00:00', run_minutes: 9842 });
    if (q[2] === 'log') return ok({ lines: [...Array(120).keys()].map((i) => ({ time: '2026-12-26 11:' + String(59 - i % 60).padStart(2, '0') + ':00', type: i % 5 ? 'LogIn' : 'SaveConfig', user: 'admin', text: 'line ' + (120 - i) })) });
    if (q[2] === 'update') return ok({ newer: true, version: 'V5.00.R03', date: '2026-11-02', notes: 'Night picture improved.', size: 8388608 });
    if (q[2] === 'defaults') { window.__defaults = (window.__defaults || 0) + 1; return ok({ restored: true }); }
    if (q[2] === 'reboot') { window.__rebooted = (window.__rebooted || 0) + 1; return ok({ rebooting: true }); }
    if (m === 'PUT') {
      window.__put = b; (window.__puts = window.__puts || {})[q[1]] = b;
      const into = (o, w) => Object.keys(w).forEach((k) => { if (Array.isArray(w[k])) o[k] = w[k]; else if (o[k] && 'value' in o[k]) o[k].value = w[k]; else into(o[k], w[k]); });
      into(cam, b);
      const a = Object.assign(JSON.parse(JSON.stringify(cam)), { written: Object.keys(b), verified: true, refused: [] });
      return new Promise((done) => setTimeout(() => done({ ok: true, status: 200, data: a }), window.__slow || 0));
    }
    if (window.__bad === q[1]) return ok({ state: 'error', error: 'no answer from 192.0.2.7 on port 80' });
    return ok(JSON.parse(JSON.stringify(cam)));
  }; })()"""


def ipc_settings(c):
    """IPC Settings: the window over the Channels page, its tabs, a write, the log, a reboot."""
    row = ("[...document.querySelectorAll('.ipc .pane .row')].find(r => r.firstChild.textContent === '%s')"
           ".querySelector('select, input')")
    pick = "(() => { const s = " + row + "; s.value = '%s'; s.dispatchEvent(new Event('%s')); })()"
    tab = "[...document.querySelectorAll('.ipc aside a')].find(a => a.textContent === '%s').click()"
    btn = "[...document.querySelectorAll('%s button')].find(b => b.textContent.trim() === '%s').click()"
    text = "document.querySelector('.ipc .pane').textContent"
    c.js(IPC)
    c.js("window.__lives = []; window.__WS = WebSocket; window.WebSocket = class extends window.__WS {"
         " constructor(u) { super(u); if (/[/]live$/.test(u)) window.__lives.push(this); } }")
    c.js(btn % ("#main", "IPC Settings"))
    check(c.wait("document.querySelectorAll('.ipc .cols .panel').length === 2 && location.hash === '#/settings/camera/channels' &&"
                 " [...document.querySelectorAll('.ipc aside a')].map(a => a.textContent).join() ==="
                 " 'Encode,Light,Image,OSD,Privacy masks,ROI,Detection,Maintenance,Info'", 15),
          "browser: IPC Settings: a window over Channels, the screen's sub-pages")
    check(c.js("(() => { const [a, b] = [...document.querySelectorAll('.ipc .cols > div')].map(x => x.getBoundingClientRect());"
               " const w = document.querySelector('.ipc').getBoundingClientRect();"
               " return a.top === b.top && b.left >= a.right && w.width < innerWidth && w.height < innerHeight; })()") is True,
          "browser: ... the main and the sub-stream side by side, the page around the window")
    # All channels: a table of every camera, a choice in its first row to all of them.
    cell = "document.querySelectorAll('.ipcall tr.%s')[0].querySelectorAll('td')[%d].querySelector('select')"
    row1 = "document.querySelectorAll('.ipcall tbody tr')[%d].querySelectorAll('td')[%d].querySelector('select')"
    setto = "(() => { const s = %s; s.value = '%s'; s.dispatchEvent(new Event('change')); })()"
    # One that cannot be read: a dash in each column; one switched off in Channels: not there.
    c.js("window.__bad = '2'")
    c.js(btn % (".ipc", "All channels"))
    check(c.wait("[...document.querySelectorAll('.ipcall tbody tr')].map(r => r.querySelectorAll('select').length).join() === '8,0'"
                 " && [...document.querySelectorAll('.ipcall tbody tr')[1].querySelectorAll('td:not(.mark)')].map(t => t.textContent).join('') === '--------'", 5) and
          c.js("!/no answer/.test(document.querySelector('.ipcall').textContent) && /no answer/.test(document.querySelectorAll('.ipcall tbody th')[1].title)") is True,
          "browser: ... All channels: one that cannot be read has dashes")
    c.js(btn % (".ipcall", "Cancel"))
    c.js("delete window.__bad")
    c.js("window.__get = VG.get; VG.get = (p) => window.__get(p).then((l) => { if (p === '/config/cameras') l[1].enabled = false; return l; })")
    c.js("document.querySelectorAll('.ipc .shead button').forEach((b, i, l) => { if (i === l.length - 1) b.click(); }); VG.camset(1, 'encode')")
    c.wait("document.querySelectorAll('.ipc .cols .panel').length === 2", 5)
    c.js(btn % (".ipc", "All channels"))
    check(c.wait("[...document.querySelectorAll('.ipcall tbody th')].map(t => t.textContent.slice(0, 3)).join() === 'D01'", 5) and
          c.js("document.querySelectorAll('.ipc .shead select option').length") == 2, "browser: ... one switched off is not in the table")
    c.js(btn % (".ipcall", "Cancel"))
    c.js("VG.get = window.__get; delete window.__get")
    c.js("document.querySelectorAll('.ipc .shead button').forEach((b, i, l) => { if (i === l.length - 1) b.click(); }); VG.camset(1, 'encode')")
    c.wait("document.querySelectorAll('.ipc .cols .panel').length === 2", 5)
    was = c.js("window.__cam0 = JSON.stringify(window.__cam); 1")
    c.js(btn % (".ipc", "All channels"))
    check(c.wait("document.querySelectorAll('.ipcall tbody tr').length >= 2 && [...document.querySelectorAll('.ipcall tbody tr')].every(r => r.querySelectorAll('select').length === 8)", 5),
          "browser: ... All channels: every camera's encoding in a table")
    check(c.js("[...document.querySelectorAll('.ipcall thead tr:first-child th')].map(t => t.textContent).join()") ==
          ",Codec,Resolution,Frame rate,Bitrate mode,Quality,Bitrate, kbit/s,GOP, s,Sound,", "browser: ... its columns, the screen's")
    c.js(setto % (cell % ("all", 1), "1920x1080"))
    c.js(setto % (cell % ("all", 2), "12"))
    c.js(setto % (row1 % (1, 2), "8"))
    check(c.js(row1 % (0, 1) + ".value + ' ' + " + row1 % (0, 2) + ".value + ' ' + " + row1 % (1, 2) + ".value + ' ' + " + row1 % (0, 5) + ".disabled") ==
          "1920x1080 12 8 true", "browser: ... to all, and one camera by itself")
    c.js(btn % (".ipcall", "Save"))
    check(c.wait("!document.querySelector('.ipcall') && !!window.__puts && Object.keys(window.__puts).length >= 2", 10), "browser: ... saved to each, the window closed")
    check(c.js("(p => { const k = Object.keys(p); return p[k[0]].encoding.main.fps + ' ' + p[k[1]].encoding.main.fps + ' ' + p[k[0]].encoding.main.resolution + ' ' + ('sub' in p[k[0]].encoding); })(window.__puts)") ==
          "12 8 1920x1080 false", "browser: ... what changed alone (%s)" % c.js("JSON.stringify(window.__puts)"))
    c.js("(() => { const b = JSON.parse(window.__cam0); Object.keys(b).forEach(k => { window.__cam[k] = b[k]; }); delete window.__put; })()")
    c.wait("!/Reading/.test(document.querySelector('.ipc .shead').textContent)", 5)
    c.js("document.querySelector('.ipc .shead button[title=\"Read again\"]').click()")
    c.wait("!/Reading/.test(document.querySelector('.ipc .shead').textContent) && document.querySelectorAll('.ipc .cols .panel').length === 2", 5)
    # Encode: what one choice leaves of the others.
    col = "(k => [...document.querySelectorAll('.ipc .cols > div')[%d].querySelectorAll('.row')].find(r => r.firstChild.textContent === k).querySelector('select, input'))('%s')"
    choose = "(() => { const s = " + col + "; s.value = '%s'; s.dispatchEvent(new Event('change')); })()"
    check(c.js(col % (0, "Enabled") + ".disabled") is True and c.js(col % (1, "Enabled") + ".disabled") is False and
          c.js(col % (0, "Bitrate, kbit/s") + ".disabled") is True and
          c.js("[..." + col % (0, "Codec") + ".options].map(o => o.textContent).join()") == "H.264,H.264+,H.265,H.265+,H.265++" and
          c.js("[..." + col % (1, "Resolution") + ".options].map(o => o.textContent).join()") == "800x448 (HD1),352x288 (CIF)",
          "browser: ... Encode: the smart codecs, the sub-stream's own sizes, the main stream always on, VBR's bitrate shown")
    c.js(choose % (0, "Quality", "6"))
    check(c.js(col % (0, "Bitrate, kbit/s") + ".value") == "5527", "browser: ... the best quality: its bitrate (%s)"
          % c.js(col % (0, "Bitrate, kbit/s") + ".value"))
    check(c.js(col % (0, "Frame rate") + ".options.length") == 23, "browser: ... frame rates up to what the camera can (%s)"
          % c.js(col % (0, "Frame rate") + ".options.length"))
    named = c.js("(() => { const st = VG.status; VG.status = { channels: ['analog', 'analog', 'ip', 'ip'].map((kind) => ({ kind })) };"
                 " const r = [1, 2, 3, 4].map((n) => VG.chanName(n, n === 3 ? 'Gate' : '')); VG.status = st; return r.join(' '); })()")
    check(named == "A01 A02 D01-Gate D02", "browser: two inputs, then IP cameras from D01 (%s)" % named)
    c.js(choose % (0, "Resolution", "1920x1080"))
    check(c.js(col % (0, "Frame rate") + ".options.length") == 25 and c.js(col % (1, "Resolution") + ".options.length") == 3,
          "browser: ... a smaller main stream: more of both")
    c.js("(() => { const s = " + col % (1, "Enabled") + "; s.checked = false; s.dispatchEvent(new Event('change')); })()")
    check(c.js(col % (1, "Codec") + ".disabled") is True, "browser: ... a stream switched off: the rest of it grey")
    c.js(btn % (".ipc", "Cancel"))
    check(c.js("/^D01/.test(document.querySelector('.ipc .shead select').selectedOptions[0].textContent) &&"
               " document.querySelectorAll('.ipc .shead select option').length >= 2") is True, "browser: ... the camera in its header")
    c.js(tab % "Light")
    check(c.wait("/On from/.test(%s)" % text, 5) and c.js(row % "On from" + ".disabled") is True,
          "browser: ... Light: the white light's times only with By time")
    check(c.js(row % "Switching threshold" + ".disabled && !" + row % "Switching sensitivity" + ".disabled && " + row % "Day from" + ".disabled") is True,
          "browser: ... the sensitivity in a mode with lights, not the threshold")
    c.js(pick % ("Switching", "timer", "change"))
    check(c.js(row % "Switching sensitivity" + ".disabled && !" + row % "Day from" + ".disabled") is True, "browser: ... switched by time: the day's hours instead")
    c.js(pick % ("Switching", "auto", "change"))
    check(c.wait("document.querySelector('.ipc .pic video').videoWidth > 0 || /cannot play/.test(document.querySelector('.ipc .pic .why').textContent)", 10),
          "browser: ... its sub-stream live (%s)" % c.js("document.querySelector('.ipc .pic .why').textContent"))
    fits = "getComputedStyle(document.querySelector('.ipc .pic video')).objectFit"
    check(c.wait(fits + " === 'fill'", 5), "browser: ... stretched over its box, as its tile in Live (%s)" % c.js(fits))
    c.js("(() => { const s = JSON.parse(JSON.stringify(VG.status)); s.video_aspect = 'fit'; s.channels.forEach((x) => { x.aspect = [4, 3]; });"
         " window.__st = VG.status; VG.status = s; VG.emit('status', s); })()")
    ar = c.js("document.querySelector('.ipc .pic').style.getPropertyValue('--arfix')") or ""
    check(re.search(r"scale\(0\.7[45]\d*, 1\)", ar) is not None, "browser: ... with Fit at the camera's shape (%s)" % ar)
    c.js("VG.status = window.__st; VG.emit('status', VG.status)")
    check(c.wait("(() => { const p = document.querySelector('.ipc .pic').getBoundingClientRect(), a = document.querySelector('.ipc aside').getBoundingClientRect(),"
                 " n = document.querySelector('.ipc .pane').getBoundingClientRect(); return p.width > 200 && Math.abs(p.width / p.height - 16 / 9) < 0.05 &&"
                 " p.top >= a.top && p.right <= n.left; })()", 5), "browser: ... the camera's picture under the tabs")
    c.js(pick % ("Warm Light", "timer", "change"))
    c.js(pick % ("On from", "25:99", "input"))
    c.js(btn % (".ipc", "Save"))
    check(c.wait("/Enter the time as/.test(document.getElementById('toast').textContent)", 5) and c.js("!window.__put") is True,
          "browser: ... not a time: said, nothing written")
    c.js(pick % ("On from", "19:30", "input"))
    c.js(tab % "Image")
    check(c.wait("/Discard the changes/.test((document.querySelector('.ask:not(.ipc) h3') || {}).textContent)", 5),
          "browser: ... another tab with changes: asked first")
    c.js(btn % (".ask:not(.ipc)", "Cancel"))
    c.js(btn % (".ipc", "Save"))
    check(c.wait("JSON.stringify(window.__put) === '{\"light\":{\"white_light\":\"timer\",\"white_light_from\":\"19:30\"}}'", 5),
          "browser: ... written: what was changed, no more (%s)" % c.js("JSON.stringify(window.__put)"))
    c.js(tab % "Image")
    c.wait("/Slow shutter/.test(%s)" % text, 5)
    check(c.js("[...%s.options].slice(0, 3).map(o => o.textContent).join() === 'Auto,1/50 s,1/120 s'" % (row % "Shutter")) is True and
          c.js(row % "Defog level" + ".disabled") is True, "browser: ... Image: shutter times in words")
    c.js(pick % ("Shutter", "8333", "change"))
    check(c.js(row % "Longest" + ".disabled") is True, "browser: ... a fixed time has no limits")
    c.js(btn % (".ipc", "Save"))
    check(c.wait("JSON.stringify(window.__put) === '{\"params\":{\"exposure\":8333}}'", 5), "browser: ... written as microseconds")
    # A slow camera: the page stays as set, what is changed meanwhile too, and is written by the next Save after it.
    c.wait("!/Writing/.test(document.querySelector('.ipc .shead').textContent)", 5)
    c.js("window.__slow = 700; %s.__mark = 1" % (row % "Shutter"))
    c.js(pick % ("Shutter", "4000", "change"))
    c.js(btn % (".ipc", "Save"))
    flip = "(() => { const s = " + row + "; s.checked = !s.checked; s.dispatchEvent(new Event('change')); })()"
    c.js(flip % "Defog")
    check(c.js("!document.querySelector('.ask:not(.ipc)') && /Writing/.test(document.querySelector('.ipc .shead').textContent) && " +
               row % "Shutter" + ".value === '4000'") is True, "browser: ... Save asks nothing, the page stays as set")
    check(c.wait("!/Writing/.test(document.querySelector('.ipc .shead').textContent)", 5) and
          c.js("JSON.stringify(window.__put) === '{\"params\":{\"exposure\":4000}}' && " + row % "Defog" + ".checked && " + row % "Shutter" +
               ".value === '4000' && " + row % "Shutter" + ".__mark === 1") is True,
          "browser: ... written: what was changed meanwhile is still there, the page not drawn again")
    c.js(btn % (".ipc", "Save"))
    c.js(flip % "Stabilization")
    c.js(btn % (".ipc", "Save"))
    check(c.wait("JSON.stringify(window.__put) === '{\"params\":{\"stabilise\":true}}'", 5) and c.wait("!/Writing/.test(document.querySelector('.ipc .shead').textContent)", 5) and
          c.js(row % "Defog" + ".checked && " + row % "Stabilization" + ".checked && window.__cam.params.defog.value") is True,
          "browser: ... Save during a write: written after it (%s)" % c.js("JSON.stringify(window.__put)"))
    c.js("window.__slow = 0")
    # OSD: the camera's own lines of text, written together
    c.js(tab % "OSD")
    check(c.wait("/Line 1/.test(%s) && /Line 2/.test(%s) && !/Line 3/.test(%s)" % (text, text, text), 5) and c.js(row % "Line 1" + ".value") == "Dock",
          "browser: ... OSD: its lines of text")
    c.js(pick % ("Line 2", "Gate 2", "input"))
    c.js(btn % (".ipc", "Save"))
    check(c.wait("JSON.stringify(window.__put) === '{\"texts\":{\"lines\":[{\"text\":\"Dock\",\"position\":\"bottom_left\"},"
                 "{\"text\":\"Gate 2\",\"position\":\"top_left\"}]}}'", 5), "browser: ... written whole (%s)" % c.js("JSON.stringify(window.__put)"))
    c.wait("!/Writing/.test(document.querySelector('.ipc .shead').textContent)", 5)
    # Privacy masks, ROI: rectangles drawn on the picture
    drag = ("(() => { const cv = document.querySelector('.ipc .areas canvas'), b = cv.getBoundingClientRect(); const e = (t, x, y) => cv.dispatchEvent(new PointerEvent(t,"
            " { bubbles: true, pointerId: 1, clientX: b.left + b.width * x, clientY: b.top + b.height * y }));"
            " e('pointerdown', %s, %s); e('pointermove', %s, %s); e('pointerup', %s, %s); })()")
    areas = ("JSON.stringify(window.__put && window.__put.%s && window.__put.%s.areas.map(a => [a.x, a.y, a.width, a.height].map(v => Math.round(v * 100))"
             ".concat('level' in a ? [a.level] : [])))")
    c.js(tab % "Privacy masks")
    check(c.wait("/1 of 4/.test(%s) && !/Level/.test(%s)" % (text, text), 5), "browser: ... Privacy masks: one of four")
    c.js(drag % (.5, .5, .8, .7, .8, .7))                       # a new one
    c.js(drag % (.2, .2, .3, .4, .3, .4))                       # the first moved
    c.js(drag % (.4, .5, .5, .6, .5, .6))                       # its corner
    c.js(drag % (.9, .9, .901, .9, .901, .9))                   # a slip: nothing
    c.js(btn % (".ipc", "Save"))
    check(c.wait(areas % ("masks", "masks") + " === '[[20,30,30,30],[50,50,30,20]]'", 5) and c.js("/2 of 4/.test(%s)" % text) is True,
          "browser: ... one moved and sized, one drawn: written (%s)" % c.js(areas % ("masks", "masks")))
    c.wait("!/Writing/.test(document.querySelector('.ipc .shead').textContent)", 5)
    c.js(drag % (.25, .35, .25, .35, .25, .35))
    c.js(btn % (".ipc .areas", "Delete"))
    c.js(btn % (".ipc", "Save"))
    check(c.wait(areas % ("masks", "masks") + " === '[[50,50,30,20]]'", 5), "browser: ... picked and deleted (%s)" % c.js(areas % ("masks", "masks")))
    c.wait("!/Writing/.test(document.querySelector('.ipc .shead').textContent)", 5)
    c.js(tab % "ROI")
    c.wait("/0 of 3/.test(%s)" % text, 5)
    c.js(drag % (.1, .1, .4, .4, .4, .4))
    c.js("(() => { const l = document.querySelector('.ipc .areas input'); l.value = 5; l.dispatchEvent(new Event('input')); })()")
    c.js(btn % (".ipc", "Save"))
    check(c.wait(areas % ("roi", "roi") + " === '[[10,10,30,30,5]]'", 5), "browser: ... ROI: a region at level 5 (%s)" % c.js(areas % ("roi", "roi")))
    c.wait("!/Writing/.test(document.querySelector('.ipc .shead').textContent)", 5)
    # A camera with no lines nor fields: left untouched, and with a switch
    # turned and turned back, nothing is asked
    c.js("window.__was = JSON.stringify(window.__det); delete window.__det.settings.lines; delete window.__det.settings.fields;"
         " window.__det.settings.enabled = ['motion', 'human']; window.__det.editable.lines = window.__det.editable.fields = 0")
    c.js(tab % "Detection")
    kind = "document.querySelector('.ipc .ai-kinds input.switch')"
    c.wait("!!" + kind, 10)
    for turned in (0, 1):
        if turned:
            c.js("for (let i = 0; i < 2; ++i) { const s = %s; s.checked = !s.checked; s.dispatchEvent(new Event('change')); }" % kind)
        c.js(tab % "ROI")
        check(c.wait("/of 3/.test(%s) && !document.querySelector('.ask:not(.ipc)')" % text, 5),
              "browser: ... Detection left %s: nothing asked" % ("with a switch turned back" if turned else "untouched"))
        c.js(tab % "Detection")
        c.wait("!!" + kind, 10)
    c.js("%s.click()" % kind)
    c.js(tab % "ROI")
    check(c.wait("/Discard the changes/.test((document.querySelector('.ask:not(.ipc) h3') || {}).textContent)", 5), "browser: ... changed: asked")
    c.js(btn % (".ask:not(.ipc)", "Discard"))
    c.js("Object.assign(window.__det, JSON.parse(window.__was))")
    c.js(tab % "Maintenance")
    check(c.wait("/line 120/.test(%s) && !/line 70/.test(%s) && /1-50 of 120/.test(%s)" % (text, text, text), 5),
          "browser: ... Maintenance: the camera's log, a page of it")
    c.js(btn % (".ipc", "Older"))
    c.js(btn % (".ipc", "Check updates"))
    check(c.wait("/line 70/.test(%s) && /Newer firmware: V5.00.R03/.test(%s)" % (text, text), 5), "browser: ... older lines, a newer firmware")
    c.js(btn % (".ipc", "Reboot"))
    c.wait("!!document.querySelector('.ask:not(.ipc)')", 5)
    check(c.js("!window.__rebooted") is True, "browser: ... a reboot is asked about")
    c.js(btn % (".ask:not(.ipc)", "Reboot"))
    check(c.wait("window.__rebooted === 1 && /The camera restarts/.test(%s)" % text, 5), "browser: ... and sent once")
    c.js(btn % (".ipc", "Restore defaults"))
    check(c.wait("/Its address and password stay/.test((document.querySelector('.ask:not(.ipc)') || {}).textContent)", 5) and c.js("!window.__defaults") is True,
          "browser: ... its defaults are asked about")
    c.js(btn % (".ask:not(.ipc)", "Restore"))
    check(c.wait("window.__defaults === 1 && /Defaults restored/.test(%s)" % text, 5), "browser: ... and sent once")
    c.js(tab % "Info")
    check(c.wait("/IPC-DM-G6S/.test(%s) && /6 d 20 h/.test(%s)" % (text, text), 5), "browser: ... Info: the model, how long it has run")
    c.js("(() => { const s = document.querySelector('.ipc .shead select'); s.selectedIndex = 1; s.dispatchEvent(new Event('change')); })()")
    check(c.wait("/^D02/.test(document.querySelector('.ipc .shead select').selectedOptions[0].textContent) && /IPC-DM-G6S/.test(%s)" % text, 5),
          "browser: ... another camera, the same tab")
    # Detection: only what the camera detects, the picture drawn on, the window's own Read again and question
    c.js(tab % "Detection")
    check(c.wait("[...document.querySelectorAll('.ipc .kind .what')].map(k => k.textContent).join() === 'Motion,People,Vehicles,Line crossingOn,IntrusionOff,Siren,Repeat, s,Light,Traces'"
                 .replace("Vehicles,", "VehiclesOff,"), 5), "browser: ... Detection: what the camera detects, no more (%s)"
          % c.js("[...document.querySelectorAll('.ipc .kind .what')].map(k => k.textContent).join()"))
    check(c.js("(() => { const p = document.querySelector('.ai-cv').getBoundingClientRect(), k = document.querySelector('.ai-kinds').getBoundingClientRect();"
               " return p.right <= k.left && Math.abs(p.width * 9 / 16 - p.height) < 2 && p.width > k.width * 1.5; })()") is True,
          "browser: ... the picture large, the kinds beside it")
    c.js("(() => { const cv = document.querySelector('.ai-cv'), b = cv.getBoundingClientRect(); const e = (t, x, y) => cv.dispatchEvent(new PointerEvent(t,"
         " { bubbles: true, pointerId: 1, clientX: b.left + b.width * x, clientY: b.top + b.height * y }));"
         " e('pointerdown', 0.02, 0.02); e('pointermove', 0.07, 0.02); e('pointermove', 0.11, 0.02); e('pointerup', 0.11, 0.02); })()")
    kind = "[...document.querySelectorAll('.ipc .kind')].find(k => k.textContent === '%s').querySelector('input')"
    check(c.js(kind % "Repeat, s" + ".disabled") is True, "browser: ... no siren: how often it sounds is grey")
    c.js("(() => { [%s, %s].forEach(s => { s.checked = true; s.onchange(); }); const r = %s; r.value = 30; r.oninput(); })()"
         % (kind % "Siren", kind % "Traces", kind % "Repeat, s"))
    c.js(tab % "Info")
    check(c.wait("/Discard the changes/.test((document.querySelector('.ask:not(.ipc) h3') || {}).textContent)", 5),
          "browser: ... cells marked, another tab: asked first")
    c.js(btn % (".ask:not(.ipc)", "Cancel"))
    c.js(btn % (".ipc", "Save"))
    check(c.wait("window.__detput && window.__detput.settings.motion_region[0] === '111' + '0'.repeat(19) && window.__detput.settings.lines.length === 1 &&"
                 " JSON.stringify([window.__detput.settings.alarm, window.__detput.settings.traces]) === '[{\"siren\":true,\"sound\":520,\"repeat\":30,\"light\":true},true]'", 5),
          "browser: ... written: the cells dragged over, the siren, the traces")
    c.wait("!document.querySelector('.ask:not(.ipc)')", 5)
    time.sleep(0.3)
    c.js("document.dispatchEvent(new KeyboardEvent('keydown', { key: 'Escape' }))")
    check(c.wait("!document.querySelector('.ipc')", 5), "browser: ... Escape closes it")
    check(c.wait("window.__lives.length > 0 && window.__lives.every(w => w.readyState === 3)", 5),
          "browser: ... and its live picture's connections (%s)" % c.js("window.__lives.map(w => w.readyState).join()"))
    c.js("window.WebSocket = window.__WS; delete window.__WS; delete window.__lives")
    c.js("VG.api = window.__ipc; delete window.__ipc; delete window.__put")


def custom_views(c, file_config, shots):
    """Display > Views, with the mouse as a user has it: a panoramic window
    dragged in, two more clicked, one given CAM2, one sized by its corner;
    saved, chosen in Live, there again after a reload; renamed, removed."""
    def mouse(kind, x, y, **kw):
        c.call("Input.dispatchMouseEvent", type=kind, x=x, y=y, button="left", clickCount=1,
               buttons=0 if kind == "mouseReleased" else 1, **kw)

    def drag(x0, y0, x1, y1, held=None):
        mouse("mousePressed", x0, y0)
        for k in range(1, 5):
            mouse("mouseMoved", x0 + (x1 - x0) * k / 4, y0 + (y1 - y0) * k / 4)
        if held and shots:
            c.shot(os.path.join(shots, held))
        mouse("mouseReleased", x1, y1)

    def at(sel, fx=0.5, fy=0.5):
        r = c.js("(() => { const r = document.querySelector(%s).getBoundingClientRect(); return [r.left, r.top, r.width, r.height]; })()"
                 % json.dumps(sel))
        return r[0] + r[2] * fx, r[1] + r[3] * fy

    def save():
        c.js("[...document.querySelectorAll('button')].find(b => b.textContent === 'Save').click()")

    stored = lambda: [(v["name"], v["tiles"]) for v in file_config().get("views") or []]
    c.size(1280, 800)
    check(c.mouse_ready("window.VG && VG.me"), "views: the page takes the mouse")
    # Display > AI Events: what the live view's bar may show
    c.js("location.hash = '#/settings/display/ai'")
    check(c.wait("(() => { const b = [...document.querySelectorAll('.pane .chpick button.on')].map((x) => x.textContent); return b.includes('Loitering') && b.filter((x) => x === 'All').length === 2; })()", 10),
          "Display > AI Events: every camera and kind at first")
    if shots:
        c.shot(os.path.join(shots, "web-display-ai.png"))
    c.js("(() => { const p = document.querySelector('.pane'); const b = (t) => [...p.querySelectorAll('.chpick button')].find((x) => x.textContent === t);"
         " b('1').click(); b('Animal').click(); b('Loitering').click(); p.querySelector('input[type=checkbox]').click();"
         " const s = p.querySelector('select'); s.value = '60'; s.dispatchEvent(new Event('change')); })()")
    save()
    want = lambda: (file_config().get("ai_feed") or {}, (file_config().get("live") or {}).get("ai_events"))
    for _ in range(50):
        if want()[1]:
            break
        time.sleep(0.1)
    f, on = want()
    check(f.get("kinds") == "human,face,vehicle,plate,line_crossing,intrusion" and f.get("repeat_s") == 60 and on is True
          and f.get("cameras") != "all", "Display > AI Events: saved (%s, %s)" % (f, on))
    r = c.js("VG.get('/ai/events?feed=1&from=1&to=2').then((d) => JSON.stringify(d.feed))")
    check('"repeat_s":60' in str(r), "/ai/events feed=1: tells what the bar may show (%s)" % r)
    # one set elsewhere is shown as it is, and saving another setting writes only that one
    c.js("VG.get('/config/ai_feed').then((d) => VG.api('PUT', '/config/ai_feed', Object.assign(d, { repeat_s: 45 }))).then(() => { window.__put = 1; })")
    c.wait("window.__put === 1", 5)
    c.js("location.hash = '#/settings/display/views'")
    c.wait("!document.querySelector('.pane .chpick')", 5)
    c.js("location.hash = '#/settings/display/ai'")
    check(c.wait("(() => { const s = document.querySelector('.pane select'); return s && s.selectedOptions.length === 1 && s.selectedOptions[0].textContent === '45 s'; })()", 10),
          "Display > AI Events: 45 s, set elsewhere, shown so")
    c.js("VG.get('/config/ai_feed').then((d) => VG.api('PUT', '/config/ai_feed', Object.assign(d, { kinds: 'plate' }))).then(() => { window.__put = 2; })")
    c.wait("window.__put === 2", 5)
    c.js("(() => { const s = document.querySelector('.pane select'); s.value = '300'; s.dispatchEvent(new Event('change')); })()")
    save()
    for _ in range(50):
        if want()[0].get("repeat_s") == 300:
            break
        time.sleep(0.1)
    check(want()[0].get("repeat_s") == 300 and want()[0].get("kinds") == "plate", "... and the kinds changed elsewhere meanwhile stay (%s)" % want()[0])
    # a login with the system right alone: no cameras or live view to read
    c.js("window.__can = VG.can; VG.can = (x) => x === 'system'; location.hash = '#/settings/display/views'")
    c.wait("!document.querySelector('.pane .chpick')", 5)
    c.js("location.hash = '#/settings/display/ai'")
    check(c.wait("document.querySelectorAll('.pane .chpick').length === 1 && !!document.querySelector('.pane select')", 10),
          "Display > AI Events: with the system right alone, its own settings only")
    c.js("VG.can = window.__can")
    c.js("location.hash = '#/settings/display/views'")
    check(c.wait("[...document.querySelectorAll('.pane p')].some(p => /^No views yet/.test(p.textContent))", 10), "views: none yet")
    c.js("location.hash = '#/settings/display/views/new'")
    check(c.wait("!!document.querySelector('.views-ed .screen')", 10), "views: a new one from Live's menu")
    x, y = at("[data-shape='24x12']")
    tx, ty = at(".views-ed .screen", 0.45, 0.31)
    drag(x, y, tx, ty, "webui-views-drag-1280x800.png")
    for _ in range(3):
        c.js("document.querySelector(\"[data-shape='12x12']\").click()")
    wins = lambda: c.js("[...document.querySelectorAll('.views-ed .win')].map((w) => w.innerText.replace(/\\s+/g, ' ').trim()).join('|')")
    # the third window is empty on a recorder of two channels
    third = "3" if c.js("Math.max((VG.status.channels || []).length, (VG.status.platform || {}).max_channels || 0)") > 2 else ""
    lab = "CAM3" if third else "-"
    check(wins() == "CAM1 32:9|CAM2 16:9|%s 16:9" % lab, "views: a panoramic window dragged in, two under it, no room for a fourth (%s)" % wins())
    mouse("mousePressed", *at("[data-win='0']"))
    mouse("mouseReleased", *at("[data-win='0']"))
    c.js("(() => { const s = document.querySelector('.views-ed .pal select'); s.value = '2'; s.onchange(); })()")
    x, y = at("[data-win='2']", 0.99, 0.98)
    mouse("mousePressed", *at("[data-win='2']"))
    mouse("mouseReleased", *at("[data-win='2']"))
    drag(x, y, *at(".views-ed .screen", 16 / 24.0, 0.99))
    c.js("(() => { const n = document.querySelector('.views-ed input.name'); n.value = 'Front'; n.oninput(); })()")
    if shots:
        c.shot(os.path.join(shots, "webui-views-1280x800.png"))
    save()
    check(wait_for(lambda: stored() == [("Front", "0,0,24,12,2 0,12,12,12 12,12,4,12")], 8), "views: saved (%s)" % stored())
    # windows of two sizes do not change places
    drag(*(at("[data-win='1']") + at("[data-win='2']")))
    check(wins() == "CAM2 32:9|CAM1 16:9|%s 9:16" % lab, "views: windows of other sizes stay where they were (%s)" % wins())

    c.js("location.hash = '#/live'")
    check(c.wait("!!document.querySelector('.tools [data-layout=\"view:Front\"]')", 10), "views: its button in Live")
    c.js("document.querySelector('.tools [data-layout=\"view:Front\"]').click()")
    tiles = ("[...document.querySelectorAll('.grid .tile')].map((t) => { const r = t.getBoundingClientRect(),"
             " g = t.parentNode.getBoundingClientRect(); return [t.dataset.cam, (r.left - g.left) / g.width * 24,"
             " (r.top - g.top) / g.height * 24, r.width / g.width * 24, r.height / g.height * 24].map((x) => Math.round(x)).join(','); }).join(' ')")
    made = "2,0,0,24,12 1,0,12,12,12 %s,12,12,4,12" % (third or "0")
    check(c.wait("%s === '%s'" % (tiles, made), 5), "views: Live's tiles as made (%s)" % c.js(tiles))
    if shots:
        time.sleep(3)
        c.shot(os.path.join(shots, "webui-views-live-1280x800.png"))
    pages = c.js("(() => { const v = VG.views.find('Front'); return [VG.views.pages(v, 6), VG.views.cameras(v, 0, 6), VG.views.cameras(v, 1, 6),"
                 " VG.views.cameras(v, 2, 6), VG.views.pages(v, 1), VG.views.cameras(v, 0, 1)].join('|'); })()")
    check(pages == "3|2,1,3|2,4,5|2,6,0|1|0,1,0", "views: CAM2's window on every page of six cameras, the others in order (%s)" % pages)
    c.js("window.__before = 1; location.reload()")       # what is looked at is the page after it
    check(c.wait("!window.__before && window.VG && document.querySelectorAll('.grid .tile').length === 3 && %s === '%s'" % (tiles, made), 15),
          "views: after a reload the same view (%s)" % c.js(tiles))
    c.js("(() => { const t = document.querySelector('.grid .tile'); t.dispatchEvent(new MouseEvent('contextmenu', {bubbles: true, clientX: 300, clientY: 300})); })()")
    names = c.js("[...document.querySelectorAll('.ctxmenu .sub button')].map((b) => b.textContent.trim()).slice(-2).join()")
    check(names == "Front,New view...", "views: in the menu's Split, and New view (%s)" % names)

    c.js("location.hash = '#/settings/display/views'")
    c.wait("!!document.querySelector('.views-ed input.name')", 10)
    c.js("(() => { const n = document.querySelector('.views-ed input.name'); n.value = 'Двор'; n.oninput(); })()")
    save()
    check(wait_for(lambda: stored()[0][0] == "Двор", 8) and c.wait("VG.load('layout') === 'view:Двор'", 5), "views: renamed, Live stays on it")
    c.js("[...document.querySelectorAll('.views-ed button')].find(b => b.textContent === 'Remove').click()")
    save()
    check(wait_for(lambda: not stored(), 8), "views: removed")
    c.js("location.hash = '#/live'")
    check(c.wait("document.querySelectorAll('.grid .tile').length === 4", 10), "views: Live back on four cameras")


def languages(c, base):
    """In Spanish: the texts are, and what the recorder and the browser read is not."""
    c.js("document.cookie = 'vigil_lang=es; Path=/'")
    c.go(base + "/")
    check(c.wait("window.VG && VG.me && T.lang === 'es' && T('Save') === 'Guardar'"), "browser: the pages in Spanish")
    c.js("VG.store('layout', 4); location.hash = '#/live'")
    cells = c.wait("(() => { const t = [...document.querySelectorAll('.tile')]; return t.length === 4 &&"
                   " t.map((e) => [getComputedStyle(e).gridColumnStart, getComputedStyle(e).gridColumnEnd,"
                   " getComputedStyle(e).gridRowStart, getComputedStyle(e).gridRowEnd].join('/')).join(' '); })()", 10)
    check(cells == "1/span 1/1/span 1 2/span 1/1/span 1 1/span 1/2/span 1 2/span 1/2/span 1",
          "browser: ... the live view's tiles in their cells (%s)" % cells)
    all_ = c.js("[VG.set.chansText(new Set([0, 1, 2]), 3), VG.set.chansSet(VG.set.chansText(new Set([0, 1, 2]), 3), 3).size].join()")
    check(all_ == "all,3", "browser: ... every channel is stored as `all` (%s)" % all_)
    err = c.js("VG.api('PUT', '/config/nosuch', 1).then((r) => [r.ok, VG.why(r), VG.whyEn(r)])")
    check(err and err[0] is False and err[1] == "no existe esa sección" and err[2] == "no such section",
          "browser: ... a refused setting says why in Spanish (%s)" % err)
    why = c.js("[T.m('needs 13 MB of video memory, 8 MB left'), T.m('x: no answer in 500 ms; port 80 refused'),"
               " T.m('y9; z: 1.2')].join('|')")
    check(why == "necesita 13 MB de memoria de vídeo, quedan 8 MB|x: sin respuesta en 500 ms; puerto 80 rechazado|y9; z: 1.2",
          "browser: ... the recorder's messages with numbers in them too (%s)" % why)
    c.go(base + "/console")
    out = c.wait("document.readyState === 'complete' && document.querySelector('form button').textContent", 10)
    size = c.js("document.querySelector('#k-size').title")
    key = c.js("[...document.querySelectorAll('[data-key]')].map((b) => b.dataset.key).join()")
    check(out and out != "Log out" and size != "Picture size" and key == "Escape,F1,ContextMenu",
          "browser: ... the Console page too, its keys as they are (%s, %s, %s)" % (out, size, key))
    c.js("document.cookie = 'vigil_lang=; Path=/; Max-Age=0'")


def sigmastar_mode(vigild, tmp, pw_hash, shots):
    """Mode on an SSR621Q (hal_generic.c's VIGIL_NVR_BUDGET=<MB>:sigmastar:
    hal_sigmastar.c's figures, with the SDK's 4 decoders): no analytics
    engine said once, no kinds' columns, a row per channel count with the
    memory its decoders take, 9 and 16 not fitting, the reason; the
    screen's words (ui_set_mode.c)."""
    exe = find_chrome()
    if not exe:
        print("skip: no Chrome or Chromium for the SigmaStar Mode page")
        return
    st_dir = os.path.join(tmp, "sigmastar")
    os.makedirs(st_dir + "/rec")
    with open(st_dir + "/shadow", "w") as f:
        f.write("root:%s:19000:0:99999:7:::\n" % pw_hash)
    port = free_port()
    cfg = st_dir + "/vigil.yaml"
    with open(cfg, "w") as f:
        f.write("mode:\n  ip: 16\ncameras: []\nrecord:\n  path: %s/rec\n  allow_rootfs: true\n  chunk_mb: 4\n  pool_mb: 16\n"
                "api:\n  listen: \"\"\n  shadow: %s/shadow\n  users: %s/users.yaml\n"
                "web:\n  listen: \"127.0.0.1:%d\"\n"
                "rtsp_server:\n  enabled: false\nonvif_server:\n  enabled: false\nnetip_server:\n  enabled: false\n"
                % (st_dir, st_dir, st_dir, port))
    log_path = st_dir + "/vigild.log"
    vd = subprocess.Popen([vigild, "-f", cfg], stdout=open(log_path, "w"), stderr=subprocess.STDOUT,
                          env=dict(os.environ, VIGIL_NVR_BUDGET="158:sigmastar:4"))
    c = None
    try:
        if not check(wait_for(lambda: "web: web interface on" in open(log_path).read(), 15),
                     "sigmastar: vigild serves the web"):
            return
        web = Web(port)
        web.login("root", "testpw")
        st, md = web.api("GET", "/system/mode?max_res=8mp&display=live")
        n = (md or {}).get("nvr", {})
        rows = {r["channels"]: r for r in n.get("rows", [])}
        check(st == 200 and n.get("analytics") is False and n.get("decoders_max") == 4 and rows.get(4, {}).get("fits") and
              not rows.get(16, {}).get("fits") and "needs 16 decoders" in rows.get(16, {}).get("why", ""),
              "sigmastar: /system/mode, no engine, 4 decoders, 16 do not fit (%s)" % {k: (v["fits"], v.get("why")) for k, v in rows.items()})
        c = Chrome(exe, st_dir, 1280, 800)
        base = "http://127.0.0.1:%d" % port
        c.go(base + "/")
        c.wait("location.pathname === '/login' && !!document.querySelector('#password')")
        c.js("document.querySelector('#user').value='root'; document.querySelector('#password').value='testpw';"
             "document.querySelector('form').submit()")
        c.wait("location.pathname === '/' && window.VG && VG.me && VG.me.user === 'root'")
        c.js("location.hash = '#/settings/operation/mode'")
        check(c.wait("document.querySelectorAll('table.modes input[type=radio]').length >= 3 &&"
                     " [...document.querySelectorAll('.pane p.note')].filter(p => /No analytics engine\./.test(p.textContent)).length === 1 &&"
                     " [...document.querySelectorAll('table.modes th')].map(x => x.textContent).join('|') === 'Channels|Video memory'", 10),
              "sigmastar: the web's Mode as the screen's: no engine said once, no kinds' columns")
        check(c.wait("document.querySelector('tr[data-mode=\"16xip\"] input').checked &&"
                     " [...document.querySelectorAll('.pane p.bad')].some(p => p.textContent === '16 channels: needs 16 decoders, it has 4.')", 10),
              "sigmastar: 16 in force does not fit on 4 decoders, and says why")
        if shots:
            c.shot(os.path.join(shots, "webui-mode-sigmastar-1280x800.png"))
    finally:
        if c:
            c.close()
        vd.terminate()
        try:
            vd.wait(15)
        except subprocess.TimeoutExpired:
            vd.kill()


def foreign_disk(vigild, tmp, pw_hash, shots):
    """Disk Manager with a disk another recorder made (its vigil-rec.id
    names another owner): the row says whose it is, Take over asks first
    as the screen does (ui_set_storage.c), Cancel leaves it, the red
    button takes it over through POST /record/takeover?target=."""
    exe = find_chrome()
    if not exe:
        print("skip: no Chrome or Chromium for the foreign disk's page")
        return
    ft = os.path.join(tmp, "foreign")
    os.makedirs(ft + "/disk")
    with open(ft + "/shadow", "w") as f:
        f.write("root:%s:19000:0:99999:7:::\n" % pw_hash)
    port = free_port()
    cfg = ft + "/vigil.yaml"
    with open(cfg, "w") as f:
        f.write("cameras: []\nrecord:\n  allow_rootfs: true\n  chunk_mb: 4\n  pool_mb: 16\n"
                "record_targets:\n  - id: sda1\n    path: %s/disk/rec\n    role: record\n"
                "api:\n  listen: \"\"\n  shadow: %s/shadow\n  users: %s/users.yaml\n"
                "web:\n  listen: \"127.0.0.1:%d\"\n"
                "rtsp_server:\n  enabled: false\nonvif_server:\n  enabled: false\nnetip_server:\n  enabled: false\n"
                % (ft, ft, ft, port))
    idf = ft + "/disk/rec/vigil-rec.id"
    log_path = ft + "/vigild.log"

    def start():
        return subprocess.Popen([vigild, "-f", cfg], stdout=open(log_path, "w"), stderr=subprocess.STDOUT)

    def stop(p):
        p.terminate()
        try:
            return p.wait(15)
        except subprocess.TimeoutExpired:
            p.kill()
            return -9
    # this recorder makes the pool; then it is made another's, as a disk
    # moved from another box is
    vd = start()
    made = wait_for(lambda: os.path.exists(idf) and "chunks of" in open(log_path).read(), 20)
    stop(vd)
    if not check(made, "foreign: a pool made on the disk"):
        return
    with open(idf) as f:
        lines = f.read().splitlines()
    lines = ["owner 02:30:72:2e:fd:3e" if x.startswith("owner ") else "host openipc-hi3536dv100" if x.startswith("host ") else x
             for x in lines]
    with open(idf, "w") as f:
        f.write("\n".join(lines) + "\n")
    vd = start()
    c = None
    try:
        web = Web(port)
        if not check(wait_for(lambda: "web: web interface on" in open(log_path).read(), 15), "foreign: vigild serves the web"):
            return
        web.login("root", "testpw")
        # (the log line is cut short by the build tree's long path: the status says it)
        check(wait_for(lambda: (lambda d: d and (d.get("targets") or [{}])[0].get("state") == "read-only")(
            web.api("GET", "/record/status")[1]), 20), "foreign: vigild mounts it read-only, another recorder's")
        st, d = web.api("GET", "/record/status")
        t = (d or {}).get("targets", [{}])[0]
        check(st == 200 and t.get("foreign") is True and t.get("owner_host") == "openipc-hi3536dv100" and
              t.get("owner") == "02:30:72:2e:fd:3e" and t.get("state") == "read-only",
              "foreign: /record/status says whose it is (%s)" % t)
        st, m = web.api("GET", "/ai/models")
        check(st == 200 and m.get("install_dir") is None and
              "another recorder's, openipc-hi3536dv100 (read-only): take it over" in (m.get("install_error") or "") and
              any(x["kind"] == "disk" for x in m.get("dirs", [])),
              "foreign: its vigil-models looked in, not downloaded to (%s)" % (m or {}).get("install_error"))
        c = Chrome(exe, ft, 1280, 800)
        base = "http://127.0.0.1:%d" % port
        c.go(base + "/")
        c.wait("location.pathname === '/login' && !!document.querySelector('#password')")
        c.js("document.querySelector('#user').value='root'; document.querySelector('#password').value='testpw';"
             "document.querySelector('form').submit()")
        c.wait("location.pathname === '/' && window.VG && VG.me && VG.me.user === 'root'")
        c.js("location.hash = '#/settings/storage/disks'")
        row = c.wait("(() => { const r = document.querySelector('.pane tr.foreign'); return r ? r.textContent : ''; })()", 10)
        check(row and "Another recorder's disk (openipc-hi3536dv100): its recordings are played back, nothing is recorded onto it." in row
              and "Take over" in row, "foreign: the web's row says whose, as the screen's (%s)" % row)
        state = c.js("[...document.querySelectorAll('.pane tbody tr')].map(r => r.textContent).join('|')")
        check("playback only" in (state or ""), "foreign: its state, playback only")
        if shots:
            c.shot(os.path.join(shots, "webui-disks-foreign-1280x800.png"))
        c.js("document.querySelector('.pane tr.foreign button.takeover').click()")
        ask = c.wait("(() => { const a = document.querySelector('.ask'); return a ? a.textContent : ''; })()", 5)
        check(ask and "from openipc-hi3536dv100?" in ask and ask.startswith("Take over ") and
              "The recordings already on it stay and can still be played. From now on this recorder records onto it, "
              "and when the disk is full the oldest recordings, the other recorder's included, are overwritten." in ask,
              "foreign: Take over asks first, the screen's words (%s)" % ask)
        if shots:
            c.shot(os.path.join(shots, "webui-disks-takeover-1280x800.png"))
        c.js("[...document.querySelectorAll('.ask button')].find(b => b.textContent === 'Cancel').click()")
        time.sleep(1)
        st, d = web.api("GET", "/record/status")
        check(not c.js("!!document.querySelector('.ask')") and d["targets"][0].get("foreign") is True and
              "openipc-hi3536dv100" in open(idf).read(), "foreign: Cancel leaves it another recorder's")
        c.js("document.querySelector('.pane tr.foreign button.takeover').click()")
        c.wait("!!document.querySelector('.ask')", 5)
        c.js("[...document.querySelectorAll('.ask button')].find(b => b.textContent === 'Take over').click()")
        ours = wait_for(lambda: (lambda d: d and d["targets"][0].get("state") == "ready" and not d["targets"][0].get("foreign"))(
            web.api("GET", "/record/status")[1]), 15)
        check(ours and "openipc-hi3536dv100" not in open(idf).read(), "foreign: Take over makes it this recorder's, recorded into")
        check(c.wait("!document.querySelector('.pane tr.foreign')", 10), "foreign: the row no longer says another recorder's")
        st, m = web.api("GET", "/ai/models")
        check(st == 200 and (m.get("install_dir") or "").endswith("/vigil-models") and m.get("install_kind") == "disk",
              "foreign: taken over, downloads go to its vigil-models (%s)" % m.get("install_dir"))
        st, rows = web.api("GET", "/logs/operations")
        check("rec_takeover" in json.dumps(rows), "foreign: the operation log has the take-over")
    finally:
        if c:
            c.close()
        check(stop(vd) == 0, "foreign: vigild stops cleanly")
    if FAILS:
        print("---- foreign vigild log\n" + open(log_path).read()[-3000:])


# AI's searches with results to play, answered in the page: 32 faces found,
# 40 tiles of a day (two pages), one change of a lost thing.
AI_FOUND = """(() => {
  window.__api = window.__api || VG.api;
  const now = Math.floor(Date.now() / 1000), ok = (data) => ({ ok: true, status: 200, data });
  window.__asked = [];
  VG.api = async (m, p, b) => {
    window.__asked.push(m + ' ' + p);
    if (p === '/ai/recorder') return ok({ face_search: true, kinds: ['face'], unavailable: {}, channels: [] });
    if (p.startsWith('/ai/events?type=face')) return ok({ total: 1, events: [{ camera: 1, time: now - 60, image: 'f1', pictures: ['target'] }] });
    if (p.startsWith('/ai/faces/search')) return ok({ total: 32, faces: Array.from({ length: 32 }, (_, i) =>
      ({ camera: 1, time: now - 60 - i, time_ms: (now - 60 - i) * 1000, image: 'f' + i, similarity: 0.9 })) });
    if (p.startsWith('/ai/summary')) return ok({ total: 40, events: 40, tiles: Array.from({ length: 12 }, (_, i) =>
      ({ camera: 1, time: now - 60 - i, picture_time: now - 60 - i, type: 'human', count: 1 })) });
    if (p === '/record/lost') return ok({ state: 'done', camera: 1, box: '10101010', total: 1, done: 1, changes: [{ kind: 'gone', before: now - 70, after: now - 60 }] });
    return window.__api(m, p, b);
  };
  // the recording's picture, which this platform cannot decode
  window.__raw = window.__raw || VG.raw;
  const cv = document.createElement('canvas'); cv.width = 64; cv.height = 36; cv.getContext('2d').fillRect(0, 0, 9, 9);
  VG.raw = async (m, p, ...a) => (p.startsWith('/ai/frame') ? new Response(await new Promise((r) => cv.toBlob(r)), { status: 200 }) : window.__raw(m, p, ...a));
})()"""


def search_back(c, shots):
    """A result of AI's searches played, then Playback's Back (or the
    browser's): the page as it was, nothing searched again."""
    on_play = "location.hash.startsWith('#/playback/1/') && !!document.querySelector('.pb.from .shead a.back')"
    crumbs = "[...document.querySelectorAll('.pb .shead h1 span')].map(x => x.textContent).join(' > ')"
    back = "document.querySelector('.pb .shead a.back').click()"
    c.js(AI_FOUND)
    c.js("location.hash = '#/settings/ai/faces'")
    c.wait("document.querySelectorAll('.ai-sum-tile').length === 1", 10)
    c.js("document.querySelector('.ai-sum-tile').click()")
    check(c.wait("document.querySelectorAll('.ai-sum-tile').length === 32", 10), "browser: Face search: the faces like the one picked")
    for how, go in (("Back", back), ("the browser's back", "history.back()")):
        top = c.js("(() => { const p = document.querySelector('.pane'); p.scrollTop = 120; return p.scrollTop; })()")
        c.js("document.querySelectorAll('.ai-sum-tile')[20].click()")
        check(c.wait(on_play, 10) and c.js(crumbs) == "AI > Face search > Playback",
              "browser: ... one played: Playback has Back and says where to (%s)" % c.js(crumbs))
        if shots and how == "Back":
            c.shot(os.path.join(shots, "webui-playback-from-faces-1280x800.png"))
        c.js("window.__asked = []")
        c.js(go)
        check(c.wait("location.hash === '#/settings/ai/faces' && document.querySelectorAll('.ai-sum-tile').length === 32 &&"
                     " Math.abs(document.querySelector('.pane').scrollTop - %d) < 2" % top, 10) and
              c.js("!window.__asked.some(x => x.includes('/ai/faces/search'))"),
              "browser: ... %s: the faces found are there, scrolled to where they were (%s)" % (how, top))
    c.js("location.hash = '#/live'")
    c.wait("!!document.querySelector('.grid')", 10)
    c.js("location.hash = '#/settings/ai/faces'")
    check(c.wait("document.querySelectorAll('.ai-sum-tile').length === 1", 10), "browser: ... opened anew it asks for a face again")
    # Day summary: yesterday, every event, its second page
    c.js("location.hash = '#/settings/ai/summary'")
    c.wait("document.querySelectorAll('.ai-sum-tile').length === 12", 10)
    pick = "(() => { const s = [...document.querySelectorAll('.pane select')]; return s.map(x => x.value).join() + ' ' + (document.querySelector('.pane').textContent.match(/\\d+ \\/ \\d+/) || [''])[0]; })()"
    c.js("(() => { const s = [...document.querySelectorAll('.pane select')]; s[1].value = 'yesterday'; s[2].value = '0'; s[2].onchange(); })()")
    c.wait("document.querySelectorAll('.ai-sum-tile').length === 12", 10)
    c.js("[...document.querySelectorAll('.pane button')].find(b => b.textContent === '›').click()")
    c.wait("document.querySelectorAll('.ai-sum-tile').length === 12", 10)
    before = c.js(pick)
    c.js("document.querySelector('.ai-sum-tile').click()")
    c.wait(on_play, 10)
    c.js(back)
    check(c.wait("document.querySelectorAll('.ai-sum-tile').length === 12", 10) and c.js(pick) == before == "1,yesterday,0 2 / 2",
          "browser: Day summary, one played and Back: the same day, repeats and page (%s)" % c.js(pick))
    # Lost things: the box drawn, the moment and how long
    c.js("location.hash = '#/settings/ai/lost/1/' + (Math.floor(Date.now() / 1000) - 60)")
    c.wait("!!document.querySelector('.ai-lost-row')", 10)
    c.js("(() => { const v = document.querySelector('.ai-lost-cv'), r = v.getBoundingClientRect(), ev = (n, x, y) => v.dispatchEvent(new PointerEvent(n,"
         " {bubbles: true, clientX: r.left + r.width * x, clientY: r.top + r.height * y})); ev('pointerdown', .3, .3); ev('pointermove', .6, .6); ev('pointerup', .6, .6);"
         " const s = [...document.querySelectorAll('.ai-lost-go select')]; s[0].value = 'before'; s[1].value = '24'; })()")
    lost = ("(() => [...document.querySelectorAll('.ai-lost-go select')].map(x => x.value).join() + ' ' + document.querySelector('.ai-lost b.tnum').textContent +"
            " ' ' + !document.querySelector('.ai-lost-go button.primary').disabled)()")
    c.wait("document.querySelector('.ai-lost-cv').width === 64 && !document.querySelector('.ai-lost-go button.primary').disabled", 10)
    before = c.js(lost)
    c.js("[...document.querySelectorAll('.ai-lost-row button')].find(b => /Play/.test(b.textContent)).click()")
    c.wait(on_play, 10)
    c.js(back)
    check(c.wait("!!document.querySelector('.ai-lost-row') && %s === %s" % (lost, json.dumps(before)), 10) and
          before.startswith("before,24") and before.endswith("true"),
          "browser: Lost things, a change played and Back: the box, the moment and how long (%s, was %s)" % (c.js(lost), before))
    c.js("VG.api = window.__api; VG.raw = window.__raw")
    c.js("location.hash = '#/playback'")
    check(c.wait("!!document.querySelector('.pb') && !document.querySelector('.pb .shead')", 10),
          "browser: Playback from the bar has no Back")


# A board's network behind Network > Ethernet, answered in the page: a
# lease from DHCP, 10 and 100 Mbit/s, VLAN 10. What is sent is kept in
# window.__sent and window.__vlan; window.__pending is the change waiting.
SAVE_CLICK = "[...document.querySelectorAll('button')].find(b => b.textContent === 'Save').click()"
APPLY = "[...document.querySelectorAll('.netapply button')].find(b => b.textContent === '%s').click()"
NOW = "[...document.querySelectorAll('.acts.now button')].find(b => b.textContent === '%s').click()"
IFBTN = "[...document.querySelectorAll('.iflist button')].find(b => b.textContent.trim() === '%s')"
ETH_BOARD = """(() => {
  window.__api = window.__api || VG.api;
  window.__cfg = { dhcp: true, address: '', netmask: '', gateway: '', dns1: '', dns2: '', mtu: 0, speed: 0 };
  window.__pending = window.__sent = window.__al = null;
  const st = { interface: 'eth0', present: true, up: true, link: true, speed: 100, duplex: 'full', mac: '02:00:00:00:00:01', mtu: 1500,
    address: '192.0.2.50', netmask: '255.255.254.0', gateway: '192.0.2.1', dns: ['192.0.2.1'], addresses: null };
  const vl = { interface: 'eth0.10', kind: 'vlan', vlan: 10, parent: 'eth0', config: { dhcp: false, address: '10.0.10.2', netmask: '255.255.255.0', gateway: '', mtu: 0 },
    status: { present: true, up: true, link: true, address: '10.0.10.2', netmask: '255.255.255.0', mac: '02:00:00:00:00:01' } };
  const e1 = { interface: 'eth1', kind: 'ethernet', speeds: [10, 100, 1000], config: { dhcp: true, address: '', mtu: 0, speed: 0 }, status: { present: true, up: true, link: false } };
  const w0 = { interface: 'wlan0', kind: 'wifi', status: { present: true, up: true, link: true, address: '192.0.2.70', netmask: '255.255.254.0' } };
  const ok = (data, status) => ({ ok: true, status: status || 200, data });
  VG.api = async (m, p, b) => {
    if (p === '/network/interfaces') return ok({ managed: true, vlans_supported: true, vlans_max: 8, pending: window.__pending,
      interfaces: [{ interface: 'eth0', kind: 'ethernet', speeds: [10, 100], config: window.__cfg, status: st }, vl, e1, w0].map((x) => Object.assign({}, x)) });
    if (p === '/network/interfaces/eth0') { window.__sent = b; window.__pending = b.confirm ? { interface: 'eth0', seconds: 110 } : null;
      return ok(b.confirm ? { job: 1, confirm_within: 120, token: 'ab'.repeat(16) } : { job: 1 }, 202); }
    if (p.startsWith('/network/interfaces/')) { window.__vlan = [p, b.address, b.netmask]; return ok({ job: 1 }, 202); }
    if (p === '/network/aliases' && m === 'PUT') { window.__al = b; return ok({ ok: true }); }
    if (p === '/network/aliases') return ok({ managed: true, vnic: true, aliases: [{ interface: 'eth0', address: '10.10.0.250/24', auto: false, applied: true },
      { interface: 'eth0', address: '192.168.0.250/24', auto: true, applied: true }], addresses: null });
    if (p === '/jobs/1') return ok({ id: 1, state: 'done', message: '' });
    return window.__api(m, p, b);
  };
})()"""


def main():
    vigild, data = sys.argv[1], sys.argv[2]
    shots = sys.argv[4] if len(sys.argv) > 4 and sys.argv[3] == "--shots" else None
    pw = subprocess.run(["openssl", "passwd", "-6", "testpw"], capture_output=True, text=True).stdout.strip()
    upw = subprocess.run(["openssl", "passwd", "-6", "userpw"], capture_output=True, text=True).stdout.strip()
    if not pw:
        print("skip: no openssl to make password hashes")
        return 77
    tmp = tempfile.mkdtemp(prefix="vigil-webui-", dir=os.getcwd())
    port, cam1, cam2 = free_port(), free_port(), free_port()
    with open(tmp + "/shadow", "w") as f:
        f.write("root:%s:19000:0:99999:7:::\n" % pw)
    with open(tmp + "/users.yaml", "w") as f:
        f.write("groups:\n  - name: viewer\n    live: true\nusers:\n"
                "  - name: viewer\n    group: viewer\n    password: \"%s\"\n" % upw)
    os.chmod(tmp + "/users.yaml", 0o600)
    cfg_path = tmp + "/vigil.yaml"
    with open(cfg_path, "w") as f:
        f.write("cameras:\n"
                "  - url: \"netip://admin:Cam1-pw@127.0.0.1:%d/?stream=main\"\n    name: Front\n"
                "  - url: \"netip://admin:@127.0.0.1:%d/?stream=main\"\n    name: Back\n"
                "record:\n  path: %s/rec\n  allow_rootfs: true\n  chunk_mb: 4\n  pool_mb: 32\n  flush_s: 1\n"
                "api:\n  listen: \"\"\n  shadow: %s/shadow\n  users: %s/users.yaml\n"
                "web:\n  listen: \"127.0.0.1:%d\"\n"
                "rtsp_server:\n  enabled: false\nonvif_server:\n  enabled: false\nnetip_server:\n  enabled: false\n"
                % (cam1, cam2, tmp, tmp, tmp, port))
    os.makedirs(tmp + "/rec")
    # a JPEG for CAM1's snapshot (NETIP OPSNAP)
    subprocess.run(["ffmpeg", "-v", "error", "-f", "lavfi", "-i", "testsrc=size=320x240", "-frames:v", "1",
                    tmp + "/snap.jpg"], check=True)

    def file_config():
        out = tmp + "/check.json"
        subprocess.run([vigild, "-f", cfg_path, "-w", out], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        with open(out) as f:
            return json.load(f)

    cams = [subprocess.Popen([sys.executable, HERE + "/netip_server.py", data + "/testsrc_640x360.h264",
                              "--port", str(cam1), "--password", "Cam1-pw", "--snapshot", tmp + "/snap.jpg",
                              "--ptz-log", tmp + "/ptz.log",
                              "--audio", "pcma"],
                             stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL),
            subprocess.Popen([sys.executable, HERE + "/netip_server.py", data + "/testsrc_640x360.h265",
                              "--port", str(cam2)], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)]
    log_path = tmp + "/vigild.log"
    log = open(log_path, "w")
    # the generic platform's fake engine: Recorder events has one to show
    # and a stand-in for GitHub's releases of the plate models (models_fake.py)
    import models_fake
    mfake = models_fake.start()
    vd = subprocess.Popen([vigild, "-f", cfg_path], stdout=log, stderr=subprocess.STDOUT,
                          env=dict(os.environ, VIGIL_FAKE_DETECT="1", VIGIL_MODELS_API=mfake.base,
                                   VIGIL_NVR_BUDGET="300", VIGIL_GENERIC_OUTPUTS="1920x1080@60,1280x720@60"))
    try:
        run(vigild, data, tmp, port, cfg_path, file_config, log_path, shots)
    except Exception as e:                  # noqa: BLE001 - a failure, with the log below
        import traceback
        traceback.print_exc()
        check(False, "the test ran to its end (%r)" % e)
    finally:
        vd.terminate()
        try:
            rc = vd.wait(15)
        except subprocess.TimeoutExpired:
            vd.kill()
            rc = -9
        for c in cams:
            c.terminate()
            c.wait()
        check(rc == 0, "vigild stops cleanly (%s)" % rc)
    try:
        foreign_disk(vigild, tmp, pw, shots)
    except Exception as e:                  # noqa: BLE001
        import traceback
        traceback.print_exc()
        check(False, "foreign: the test ran to its end (%r)" % e)
    try:
        sigmastar_mode(vigild, tmp, pw, shots)
    except Exception as e:                  # noqa: BLE001
        import traceback
        traceback.print_exc()
        check(False, "sigmastar: the test ran to its end (%r)" % e)
    if FAILS:
        print("---- vigild log\n" + open(log_path).read()[-6000:])
    print("%d failed" % len(FAILS))
    if not FAILS:
        shutil.rmtree(tmp, ignore_errors=True)
    return 1 if FAILS else 0


def run(vigild, data, tmp, port, cfg_path, file_config, log_path, shots):
    if True:
        if not check(wait_for(lambda: "web: web interface on" in open(log_path).read(), 10),
                     "vigild serves the web interface with no API port and no screen"):
            return
        wait_for(lambda: open(log_path).read().count(": live H.26") >= 2, 15)
        web = Web(port)

        # ---- the files
        st, hdr, body = web.req("GET", "/app.js", headers={"Accept-Encoding": "gzip, deflate"})
        etag = hdr.get("etag", "")
        check(st == 200 and hdr.get("content-encoding") == "gzip" and b"VG.page" in gzip.decompress(body) and
              hdr.get("content-type", "").startswith("text/javascript") and etag.startswith('"') and
              "no-cache" in hdr.get("cache-control", ""), "app.js: gzip, an ETag, revalidated (%s %s)" % (st, etag))
        check(len(body) < len(gzip.decompress(body)) / 2, "app.js: compressed to %d of %d bytes" %
              (len(body), len(gzip.decompress(body))))
        st, hdr, body = web.req("GET", "/app.js", headers={"Accept-Encoding": "gzip", "If-None-Match": etag})
        check(st == 304 and not body and hdr.get("etag") == etag, "app.js again with its ETag: 304, no body (%s)" % st)
        st, _, _ = web.req("GET", "/app.js")
        check(st == 406, "a client that takes no gzip: 406 (%s)" % st)
        st, hdr, body = web.req("HEAD", "/theme.css", headers={"Accept-Encoding": "gzip"})
        check(st == 200 and not body and int(hdr.get("content-length", 0)) > 0, "HEAD: the length, no body")
        for p in ("/nothing.js", "/index.html", "/kvm.html", "/../vigil.yaml", "/api"):
            st, _, _ = web.req("GET", p, headers={"Accept-Encoding": "gzip"})
            check(st in (401, 404), "%s: not served (%s)" % (p, st))
        st, hdr, _ = web.req("GET", "/")
        check(st == 302 and hdr.get("location") == "/login", "no session: / goes to /login")
        total = 0
        for n in ("index.html", "app.css", "app.js", "live.js", "settings.js", "views.js", "storage.js", "network.js", "system.js", "groups.js", "kvm.js", "theme.css"):
            pth = "/" + n if n != "index.html" else None
            if pth:
                st, hdr, body = web.req("GET", pth, headers={"Accept-Encoding": "gzip"})
                total += len(body)
        print("     the pages' scripts and styles: %d bytes gzip-compressed" % total)

        # ---- the API through port 80
        st, doc = web.api("GET", "/status")
        check(st == 401 and doc and "error" in doc, "no session: /api/v1/status is 401 (%s)" % st)
        st, hdr, _ = web.req("GET", "/api/v1/status")
        check("www-authenticate" not in hdr, "... without a Basic challenge (no browser login dialog)")
        check(web.login("root", "wrong") == 401, "a wrong password: 401")
        # Each account's first login seals its password into the users file
        # (users.h), which ends the sessions made before: both log in first.
        check(web.login("root", "testpw") == 303, "root logs in")
        viewer = Web(port)
        check(viewer.login("viewer", "userpw") == 303, "a user with live only logs in")
        check(web.login("root", "testpw") == 303, "root logs in again (the viewer's first login ended its session)")
        st, me = viewer.api("GET", "/me")
        check(st == 200 and me["user"] == "viewer" and me["permissions"] == ["live"], "/me through port 80: %s" % me)
        st, doc = viewer.api("GET", "/status")
        check(st == 200 and len(doc["channels"]) >= 2, "the viewer reads the status (%s)" % st)
        st, doc = viewer.api("GET", "/config/record")
        check(st == 403 and doc.get("needs") == "storage", "the viewer cannot read Recording's settings (%s %s)" % (st, doc))
        before = file_config()["record"]
        st, doc = viewer.api("PUT", "/config/record", dict(before, segment=300))
        check(st == 403 and doc.get("error") == "permission denied" and file_config()["record"] == before,
              "the viewer cannot save settings: 403, the file unchanged (%s)" % st)
        st, doc = viewer.api("POST", "/system/reboot", {})
        check(st == 403, "the viewer cannot reboot (%s)" % st)
        st, sess = viewer.req("GET", "/session")[0], json.loads(viewer.req("GET", "/session")[2])
        check(sess.get("permissions") == ["live"] and sess.get("console") is False, "/session: %s" % sess)

        st, doc = web.api("PUT", "/config/record", dict(before, segment=300), csrf=False)
        check(st == 403, "a change without X-Vigil-Request: 403 (%s)" % st)
        st, doc = web.api("PUT", "/config/record", dict(before, segment=300), origin="http://evil.example")
        check(st == 403, "a change from another site's page: 403 (%s)" % st)
        st, doc = web.api("PUT", "/config/record", dict(before, segment=5))
        check(st == 400 and doc["errors"][0]["path"] == "record.segment", "a bad value: 400 at record.segment (%s)" % doc)
        st, doc = web.api("PUT", "/config/record", dict(before, segment=300))
        check(st == 200 and doc["segment"] == 300 and file_config()["record"]["segment"] == 300,
              "root saves through port 80: vigil.yaml has it")

        # the status WebSocket, as the session's user
        ws = web.ws("/api/v1/ws", origin="http://evil.example")
        check(ws.status != 101, "the status WebSocket from another site's page: refused (%s)" % ws.status)
        ws.s.close()
        ws = Web(port).ws("/api/v1/ws")
        check(ws.status == 401, "the status WebSocket without a session: 401 (%s)" % ws.status)
        ws.s.close()
        sws = viewer.ws("/api/v1/ws")
        first = []
        while sws.status == 101 and len(first) < 8 and not {"status", "config"} <= set(first):
            first.append(json.loads(sws.recv()[1])["type"])     # a camera's event may come between them
        check("status" in first and "config" in first, "the status WebSocket on port 80: the status and the "
              "configuration's generation at once (%s)" % first)

        # ---- the live video
        lws = viewer.ws("/live")
        check(lws.status == 101, "/live: the viewer's browser connects (%s)" % lws.status)
        lv = Live(lws)
        lv.run(2, lambda l: l.last("hello"))
        check(lv.last("hello") is not None, "/live: hello")
        lv.play([{"id": 0, "camera": 1, "stream": "sub"}, {"id": 1, "camera": 2, "stream": "sub"}])
        lv.run(6, lambda l: len(l.tiles.get(0, {}).get("frags", [])) > 60 and l.tiles.get(1, {}).get("msgs"))
        t0 = lv.tiles.get(0, {})
        tr = next((m for m in t0.get("msgs", []) if m["type"] == "track"), None)
        check(tr and tr["codecs"].startswith("avc1.") and tr["width"] == 640 and tr["name"] == "Front",
              "/live: CAM1's track: %s" % tr)
        check(t0.get("init") and boxes(t0["init"]) == ["ftyp", "moov"], "/live: an init segment (ftyp, moov)")
        frags = t0.get("frags", [])
        check(len(frags) > 40 and frags[0][0] == 1 and all(boxes(f) == ["moof", "mdat"] for _, f in frags),
              "/live: a moof+mdat per frame, the first a keyframe (%d)" % len(frags))
        path = tmp + "/cam1.mp4"
        with open(path, "wb") as f:
            f.write(t0["init"] + b"".join(f2 for _, f2 in frags))
        info, err = probe(path)
        check(info.get("codec_name") == "h264" and info.get("width") == 640 and
              int(info.get("nb_read_frames", 0)) == len(frags), "ffprobe reads it: %s %s" % (info, err[:200]))
        de = decode_errors(path)
        check(not de, "ffmpeg decodes it without errors (%s)" % de[:200])
        t1 = lv.tiles.get(1, {})
        err1 = next((m for m in t1.get("msgs", []) if m["type"] == "error"), None)
        check(err1 and err1["code"] == "codec" and "H.265" in err1["message"],
              "/live: H.265 to a browser that plays only H.264: refused, said why (%s)" % err1)
        # the same browser saying it plays H.265
        lv.play([{"id": 0, "camera": 1, "stream": "sub"}, {"id": 1, "camera": 2, "stream": "main"}],
                codecs=("h264", "h265"))
        n0 = len(lv.tiles[0]["frags"])
        lv.tiles[1] = {"init": None, "frags": [], "msgs": []}
        lv.run(6, lambda l: len(l.tiles[1]["frags"]) > 50)
        t1 = lv.tiles[1]
        tr = next((m for m in t1["msgs"] if m["type"] == "track"), None)
        check(tr and tr["codecs"].startswith("hvc1.") and tr["stream"] == "main", "/live: CAM2's H.265 track: %s" % tr)
        path = tmp + "/cam2.mp4"
        with open(path, "wb") as f:
            f.write((t1["init"] or b"") + b"".join(f2 for _, f2 in t1["frags"]))
        info, err = probe(path)
        check(info.get("codec_name") == "hevc" and not decode_errors(path), "ffprobe and ffmpeg read the H.265: %s" % info)
        check(len(lv.tiles[0]["frags"]) > n0 and not any(m["type"] == "track" for m in lv.tiles[0]["msgs"][1:]),
              "/live: a tile that stays the same goes on without a new track")
        lv.run(3, lambda l: l.last("stats"))
        stt = lv.last("stats")
        check(stt and len(stt["tiles"]) == 2 and stt["tiles"][0]["fps"] > 10, "/live: stats (%s)" % stt)

        # a camera whose sub-stream session gives no video: a grid's tile,
        # opened before either stream was known, goes to the main stream
        cam3 = free_port()
        c3 = subprocess.Popen([sys.executable, HERE + "/netip_server.py", data + "/testsrc_640x360.h264",
                               "--port", str(cam3), "--sub-stall"], stdout=subprocess.DEVNULL,
                              stderr=subprocess.DEVNULL)
        try:
            cams_before = web.api("GET", "/config/cameras")[1]     # CAM1's password as "***", kept
            time.sleep(0.5)
            st, _ = web.api("PUT", "/config/cameras", cams_before + [
                {"url": "netip://admin:@127.0.0.1:%d/?stream=main" % cam3, "name": "Dvr"}])
            check(st == 200, "a third camera, its sub-stream without video (%s)" % st)
            lv.tiles[2] = {"init": None, "frags": [], "msgs": []}
            lv.play([{"id": 0, "camera": 1, "stream": "sub"}, {"id": 1, "camera": 2, "stream": "main"},
                     {"id": 2, "camera": 3, "stream": "sub"}], codecs=("h264", "h265"))
            lv.run(15, lambda l: len(l.tiles[2]["frags"]) > 25)
            tr = [m for m in lv.tiles[2]["msgs"] if m["type"] == "track"]
            check(tr and tr[-1]["stream"] == "main" and len(lv.tiles[2]["frags"]) > 25,
                  "/live: a sub-stream without video: the tile plays the main stream (%s, %d frames)"
                  % (tr[-1] if tr else None, len(lv.tiles[2]["frags"])))
            lv.play([{"id": 0, "camera": 1, "stream": "sub"}, {"id": 1, "camera": 2, "stream": "main"}],
                    codecs=("h264", "h265"))
            st, _ = web.api("PUT", "/config/cameras", cams_before)
            check(st == 200, "... and the third camera taken away (%s)" % st)
        finally:
            c3.kill()

        # a camera's sound: what it is, then its frames
        aws = viewer.ws("/api/v1/channels/1/audio")
        first, frames = None, 0
        if aws.status == 101:
            aws.s.settimeout(5)
            try:
                for _ in range(40):
                    op, data = aws.recv()
                    if op == 1 and first is None:
                        first = json.loads(data)
                    elif op == 2:
                        if first is None:       # a frame before its format: the page would drop it
                            first = {"state": "a frame before the format"}
                            break
                        frames += 1
                        if frames >= 10:
                            break
            except (W.WsError, OSError):
                pass
            aws.s.close()
        check(aws.status == 101 and first and first.get("state") == "audio" and first.get("codec") == "pcma" and
              first.get("rate") == 8000 and frames >= 10,
              "/api/v1/channels/1/audio: G.711A at 8 kHz, then its frames (%s, %d)" % (first, frames))
        aws = web.ws("/api/v1/channels/2/audio")
        none = None
        if aws.status == 101:
            aws.s.settimeout(6)
            try:
                op, data = aws.recv()
                none = json.loads(data) if op == 1 else None
            except (W.WsError, OSError):
                pass
            aws.s.close()
        check(none == {"state": "none"}, "a camera without sound: none (%s)" % none)

        # the limit of browsers
        st, doc = web.api("PUT", "/config/web", dict(file_config()["web"], viewers_max=1))
        check(st == 200, "web.viewers_max 1 saved (%s)" % st)
        l2 = web.ws("/live")
        check(l2.status == 503, "a second browser with the live view: 503 (%s)" % l2.status)
        l2.s.close()
        lws.close()
        time.sleep(0.5)
        web.api("PUT", "/config/web", dict(file_config()["web"], viewers_max=16))

        # a browser on a slow link (or a slow one): keyframes only, a bounded queue
        slow = web.ws("/live", rcvbuf=4096)
        slow.s = Throttled(slow.s, 30000)   # 30 KB/s, a fifth of what the four streams bring
        sl = Live(slow)
        sl.run(2, lambda l: l.last("hello"))
        sl.play([{"id": 0, "camera": 1, "stream": "main"}, {"id": 1, "camera": 2, "stream": "main"},
                 {"id": 2, "camera": 1, "stream": "sub"}, {"id": 3, "camera": 2, "stream": "sub"}],
                codecs=("h264", "h265"))
        sl.run(40, lambda l: any(s.get("keys_only") for m in l.texts if m["type"] == "stats" for s in m["tiles"]))
        st2 = [m for m in sl.texts if m["type"] == "stats"]
        slowest = max((s["dropped"] for m in st2 for s in m["tiles"]), default=0)
        qmax = max((m["queued_max"] for m in st2), default=-1)
        check(any(s["keys_only"] for m in st2 for s in m["tiles"]) and slowest > 0,
              "a browser on a slow link: frames dropped (%d), keyframes only" % slowest)
        check(0 <= qmax <= 1536 * 1024, "... what waits for it stays bounded (%d bytes at most)" % qmax)
        frames = sum(len(t["frags"]) for t in sl.tiles.values())
        keys = sum(k for t in sl.tiles.values() for k, _ in t["frags"])
        check(frames > 0 and keys > 0, "... and still gets pictures (%d, %d of them keyframes)" % (frames, keys))
        slow.close()

        # ---- what other features brought, through port 80
        st, hdr, body = web.req("GET", "/api/v1/channels/1/snapshot.jpg")
        check(st == 200 and body[:2] == b"\xff\xd8" and hdr.get("x-vigil-source", "").startswith("camera"),
              "a snapshot through port 80: CAM1's JPEG (%s %s)" % (st, hdr.get("x-vigil-source")))
        st, doc = web.api("GET", "/channels/1/ptz?wait=5000")
        check(st == 200 and doc["state"] == "ready" and "pan_tilt" in doc["capabilities"], "CAM1's PTZ: %s" % doc)
        st, doc = viewer.api("POST", "/channels/1/ptz", {"stop": True})
        check(st == 403, "the viewer cannot move a camera (%s)" % st)
        st, doc = viewer.api("GET", "/logs/alarms?limit=5")
        check(st == 200 and "entries" in doc, "the viewer reads the alarm log (%s)" % st)
        st, doc = viewer.api("GET", "/logs/operations")
        check(st == 403, "... not the operation log (%s)" % st)
        st, doc = web.api("GET", "/logs/operations?source=web&limit=50")
        check(st == 200 and any(e["user"] == "root" and e["source"] == "web" for e in doc["entries"]),
              "the operation log names root and the web interface for what it did")
        st, hdr, tar = web.req("POST", "/api/v1/system/config/export", {"secrets": "password", "password": "exportpw"},
                               {"X-Vigil-Request": "1", "Origin": web.origin})
        check(st == 200 and hdr.get("content-type") == "application/x-tar" and len(tar) > 1024,
              "configuration export through port 80: a tar (%s, %d bytes)" % (st, len(tar)))
        st, hdr, body = web.req("POST", "/api/v1/system/config/import?dry_run=1", tar,
                                {"X-Vigil-Request": "1", "Origin": web.origin, "Content-Type": "application/x-tar",
                                 "X-Config-Password": "exportpw"})
        summ = json.loads(body) if body else {}
        check(st == 200 and summ.get("cameras", {}).get("import") == 2 and summ.get("applied") is False,
              "... and checked as an import (%s %s)" % (st, summ.get("cameras")))
        st, doc = viewer.api("POST", "/system/config/export", {"secrets": "none"})
        check(st == 403, "the viewer cannot export the configuration (%s)" % st)

        # ---- the session's end closes what it opened
        lv2 = Live(viewer.ws("/live"))
        aws2 = viewer.ws("/api/v1/channels/1/audio")
        st, _, _ = viewer.req("POST", "/logout", "", {"Origin": viewer.origin})
        check(st == 303, "the viewer logs out")
        closed = lv2.run(5, lambda l: l.last("error"))
        e = lv2.last("error")
        check(e and "session ended" in e["message"], "... the live view is told and closed (%s)" % e)
        sws.s.settimeout(5)
        gone, end = False, time.time() + 8
        try:
            while time.time() < end and not gone:
                gone = sws.recv()[0] == 8
        except (W.WsError, OSError):
            gone = True
        check(gone, "... and the status WebSocket closed")
        # the camera's sound too: closed by the server, its frames or not
        agone = aws2.status != 101
        if not agone:
            aws2.s.settimeout(5)
            end = time.time() + 8
            try:
                while time.time() < end and not agone:
                    agone = aws2.recv()[0] == 8
            except (W.WsError, OSError):
                agone = True
        check(agone and aws2.status == 101, "... and the camera's sound closed (%s)" % aws2.status)
        st, _ = viewer.api("GET", "/status")
        check(st == 401, "... the old cookie opens no API (%s)" % st)

        browser(port, tmp, cfg_path, file_config, shots)
        text = open(log_path).read()
        check("AddressSanitizer" not in text, "nothing alarming in vigild's log")


if __name__ == "__main__":
    sys.exit(main())
