#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""End to end: recordings played over vigild's RTSP server (docs/rtsp.md,
"Recordings") and found and replayed over ONVIF Profile G (docs/onvif.md).

    replay_test.py VIGILD DATA_DIR

A vigild records two NETIP camera emulators (CAM1 H.264 with G.711 sound,
gone for a while: a gap; CAM2 H.265, gone at the same time and back as
H.264) into a small pool, with its RTSP server and Digest logins on.
Then, as clients see it:

  - who may play: the playback permission (a user with live only gets
    403, one with playback only plays recordings and not live);
  - ffprobe and ffmpeg on rtsp://.../ch1/main?start=...&end=...: the
    video and the sound, the right length, ended by the server (RTCP
    BYE); H.265, and played across its change to H.264 ending at the
    change; the Hikvision and Dahua playback paths;
  - an RTSP client of its own, reading ONVIF's replay header extension
    in each packet: the first picture is the keyframe at or before the
    start, a seek with a new PLAY (Immediate) lands where asked with D
    set and the PLAY's CSeq, Scale 4 runs four times the clock, Scale 16
    keyframes only, Rate-Control no as fast as the socket takes it, the
    gap marked E, reverse (Scale -1) GOP by GOP with D, the end of a
    closed range marked T, PAUSE and a PLAY without a range going on;
    clients_max counting a playback client from its DESCRIBE;
  - ONVIF: the services advertised, GetRecordingSummary, GetRecordings,
    FindRecordings / GetRecordingSearchResults, GetRecordingInformation,
    GetMediaAttributes, FindEvents / GetEventSearchResults (the recorded
    stretches as RecordingHistory/Track/State, the motion event),
    GetReplayUri, and that URI played with Require: onvif-replay.

Skipped (77) without ffprobe.
"""
import hashlib
import json
import os
import re
import shutil
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import time
import traceback
import urllib.error
import urllib.request
from test_ports import free_port                  # noqa: E402  one registry for parallel ctest
import diag                                       # noqa: E402  what vigild does when it hangs

HERE = os.path.dirname(os.path.abspath(__file__))
# openssl passwd -6 -salt vigiltestsalt secret
HASH = ("$6$vigiltestsalt$YNf0cVVTPqcmB27N7LaoJSiqJTsS7DvT6GejoILXrgfuBwdj8rCp9"
        "lnFrtSM5TO4kEOwYmcBLCsL4TzvT5U4b1")
REALM = "vigil"
NTP_EPOCH = 2208988800

failures = []


def check(cond, what):
    print(("ok   " if cond else "FAIL ") + what, flush=True)
    if not cond:
        failures.append(what)
    return cond


def md5(s):
    return hashlib.md5(s.encode()).hexdigest()


def clock(t):
    """A time as RTSP's clock= and URLs take it: 20261130T101500.040Z"""
    return time.strftime("%Y%m%dT%H%M%S", time.gmtime(t)) + ".%03dZ" % int(round((t % 1) * 1000) % 1000)


class Pkt:
    """An RTP packet, its ONVIF replay extension read."""

    def __init__(self, ch, b):
        self.ch = ch
        self.marker = b[1] >> 7
        self.pt = b[1] & 0x7f
        self.seq = b[2] << 8 | b[3]
        self.ts = struct.unpack(">I", b[4:8])[0]
        self.ext = None
        off = 12
        if b[0] & 0x10:
            prof, words = struct.unpack(">HH", b[12:16])
            if prof == 0xABAC and words >= 3:
                sec, frac = struct.unpack(">II", b[16:24])
                self.ext = {"t": sec - NTP_EPOCH + frac / 2 ** 32, "C": b[24] >> 7 & 1, "E": b[24] >> 6 & 1,
                            "D": b[24] >> 5 & 1, "T": b[24] >> 4 & 1, "cseq": b[25]}
            off = 16 + 4 * words
        self.payload = b[off:]

    def nal_type(self, h265):
        p = self.payload
        if h265:
            t = (p[0] >> 1) & 0x3f
            return p[2] & 0x3f if t == 49 else t
        t = p[0] & 0x1f
        return p[1] & 0x1f if t == 28 else t


class Rtsp:
    """Just enough of an RTSP client over TCP, with Digest."""

    def __init__(self, port, user=None, password=None):
        self.s = socket.create_connection(("127.0.0.1", port), timeout=10)
        self.buf = b""
        self.cseq = 0
        self.user, self.password = user, password
        self.challenge = None
        self.session = None
        self.queue = []

    def request(self, method, url, extra=""):
        self.cseq += 1
        head = "%s %s RTSP/1.0\r\nCSeq: %d\r\n%s" % (method, url, self.cseq, extra)
        if self.session and "Session:" not in extra:
            head += "Session: %s\r\n" % self.session
        if self.challenge and self.user is not None:
            ha1 = md5("%s:%s:%s" % (self.user, REALM, self.password))
            resp = md5("%s:%s:%s" % (ha1, self.challenge, md5("%s:%s" % (method, url))))
            head += ('Authorization: Digest username="%s", realm="%s", nonce="%s", uri="%s", '
                     'response="%s"\r\n' % (self.user, REALM, self.challenge, url, resp))
        self.s.sendall((head + "\r\n").encode())
        code, hdr, body = self.reply()
        m = re.search(r'WWW-Authenticate: Digest realm="([^"]*)", nonce="([^"]*)"', hdr)
        if code == 401 and m and self.user is not None and not self.challenge:
            self.challenge = m.group(2)
            self.cseq -= 1
            return self.request(method, url, extra)
        return code, hdr, body

    def reply(self):
        while True:
            self.take_packets()
            i = self.buf.find(b"\r\n\r\n")
            if i >= 0 and not self.buf.startswith(b"$"):
                hdr = self.buf[:i].decode()
                cl = re.search(r"Content-Length: *(\d+)", hdr, re.I)
                n = i + 4 + (int(cl.group(1)) if cl else 0)
                while len(self.buf) < n:
                    self.buf += self.s.recv(65536)
                body = self.buf[i + 4:n].decode(errors="replace")
                self.buf = self.buf[n:]
                return int(hdr.split()[1]), hdr, body
            d = self.s.recv(65536)
            if not d:
                raise EOFError
            self.buf += d

    def take_packets(self):
        """Interleaved packets before a reply, kept for packet()."""
        while self.buf.startswith(b"$") and len(self.buf) >= 4:
            n = 4 + (self.buf[2] << 8 | self.buf[3])
            if len(self.buf) < n:
                return
            self.queue.append((self.buf[1], self.buf[4:n]))
            self.buf = self.buf[n:]

    def packet(self, timeout):
        """The next interleaved packet: Pkt (RTP), ("rtcp", ch, bytes), or None."""
        end = time.time() + timeout
        while True:
            self.take_packets()
            if self.queue:
                ch, b = self.queue.pop(0)
                if ch % 2:
                    return ("rtcp", ch, b)
                p = Pkt(ch, b)
                p.at = time.time()
                return p
            if time.time() >= end:
                return None
            self.s.settimeout(max(0.01, end - time.time()))
            try:
                d = self.s.recv(65536)
            except socket.timeout:
                continue
            finally:
                self.s.settimeout(10)
            if not d:
                return None
            self.buf += d

    @staticmethod
    def sr_lag(rtcp, pk, ch=0):
        """How late channel ch's pictures came against the first sender report's
        clock (its NTP time for its RTP time), the median, in seconds; None
        without one."""
        for r in rtcp:
            b = r[2]
            if r[1] == ch + 1 and len(b) >= 20 and b[1] == 200:
                sec, frac, rtp = struct.unpack(">III", b[8:20])
                ntp = sec - NTP_EPOCH + frac / 2 ** 32
                lags = sorted(p.at - (ntp + ((p.ts - rtp + 2 ** 31) % 2 ** 32 - 2 ** 31) / 90000)
                              for p in pk if p.ch == ch)
                return lags[len(lags) // 2] if lags else None
        return None

    def drain(self):
        self.queue = []

    def setup(self, url, audio=False, extra=""):
        code, hdr, sdp = self.request("DESCRIBE", url, "Accept: application/sdp\r\n" + extra)
        if code != 200:
            return code, sdp
        code, hdr, _ = self.request("SETUP", url + "/trackID=0", "Transport: RTP/AVP/TCP;unicast;interleaved=0-1\r\n"
                                    + extra)
        if code != 200:
            return code, sdp
        self.session = re.search(r"Session: *([^;\r\n]+)", hdr).group(1)
        if audio:
            code, hdr, _ = self.request("SETUP", url + "/trackID=1",
                                        "Transport: RTP/AVP/TCP;unicast;interleaved=2-3\r\n" + extra)
        return code, sdp

    def frames(self, secs, video_ch=0, stop_at_t=False):
        """Packets for `secs` (or up to the one with T): [Pkt] and the RTCP seen."""
        out, rtcp = [], []
        end = time.time() + secs
        while time.time() < end:
            p = self.packet(end - time.time())
            if p is None:
                break
            if isinstance(p, tuple):
                rtcp.append(p)
                continue
            out.append(p)
            if stop_at_t and p.ext and p.ext["T"] and p.ch == video_ch:
                break
        return out, rtcp

    def close(self):
        self.s.close()


def firsts(pkts, ch=0):
    """The video's access units: their first packets (those with the extension)."""
    return [p for p in pkts if p.ch == ch and p.ext]


def ffprobe(url, entries="stream=codec_name,width,height,sample_rate", transport="tcp"):
    r = subprocess.run(["ffprobe", "-v", "error", "-rtsp_transport", transport, "-show_entries", entries,
                        "-of", "json", url], capture_output=True, text=True, timeout=60)
    try:
        return json.loads(r.stdout)
    except ValueError:
        return {"error": r.stderr[-300:]}


class Api:
    def __init__(self, port):
        self.base = "http://127.0.0.1:%d" % port

    def json(self, method, path, body=None):
        data = json.dumps(body).encode() if body is not None else None
        req = urllib.request.Request(self.base + path, data=data, method=method)
        if data:
            req.add_header("Content-Type", "application/json")
        try:
            with urllib.request.urlopen(req, timeout=30) as r:
                raw = r.read()
                return r.status, json.loads(raw) if raw else None
        except urllib.error.HTTPError as e:
            return e.code, None
        except OSError:
            return 0, None


def packets(path):
    """The video packets of a file: (time, size) each, a keyframe's size 0
    (over RTSP it has the parameter sets with it, in an export not)."""
    r = subprocess.run(["ffprobe", "-v", "error", "-select_streams", "v:0", "-show_entries", "packet=pts_time,size,flags",
                        "-of", "json", path], capture_output=True, text=True)
    return [(float(p.get("pts_time", "nan")), 0 if p.get("flags", "").startswith("K") else int(p["size"]))
            for p in json.loads(r.stdout or "{}").get("packets", [])]


def wait_for(fn, secs, step=0.3):
    end = time.time() + secs
    while time.time() < end:
        v = fn()
        if v:
            return v
        time.sleep(step)
    return fn()


def main():
    vigild, data = sys.argv[1], sys.argv[2]
    if not shutil.which("ffprobe") or not shutil.which("ffmpeg"):
        print("skip: no ffprobe/ffmpeg")
        return 77
    tmp = tempfile.mkdtemp(prefix="vigil-replay-", dir=os.getcwd())
    procs = []
    try:
        run(vigild, data, tmp, procs)
    except Exception:
        # Stopped short (a request not answered, say): what vigild was doing
        # then, for a failure seen once on a CI runner and not here.
        failures.append("stopped by an exception")
        traceback.print_exc()
        for p in procs:
            if p.poll() is None and os.path.basename(p.args[0]) == "vigild":
                diag.dump(p.pid, "stopped by an exception")
        print("vigild.log, its end:")
        print(open(os.path.join(tmp, "vigild.log")).read()[-4000:])
    finally:
        for p in procs:
            if p.poll() is None:
                p.terminate()
        for p in procs:
            try:
                p.wait(10)
            except subprocess.TimeoutExpired:
                p.kill()
        if failures or os.environ.get("KEEP"):
            print("kept", tmp)
        else:
            shutil.rmtree(tmp, ignore_errors=True)
    print("%d failure(s)" % len(failures))
    return 1 if failures else 0


def run(vigild, data, tmp, procs):
    c1, c2, api_port, port, onvif_port = free_port(), free_port(), free_port(), free_port(), free_port()

    def camera(port, clip, *args):
        p = subprocess.Popen([sys.executable, os.path.join(HERE, "netip_server.py"), os.path.join(data, clip),
                              "--port", str(port), *args], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        procs.append(p)
        return p

    with open(os.path.join(tmp, "shadow"), "w") as f:
        f.write("root:%s:19000:0:99999:7:::\n" % HASH)
    rec = os.path.join(tmp, "rec")
    cfg = os.path.join(tmp, "vigil.yaml")
    with open(cfg, "w") as f:
        f.write("cameras:\n"
                "  - url: \"netip://admin:@127.0.0.1:%d/\"\n    name: Gate\n"
                "  - url: \"netip://admin:@127.0.0.1:%d/\"\n    name: Yard\n"
                "record:\n  path: %s\n  allow_rootfs: true\n  chunk_mb: 4\n  pool_mb: 64\n  flush_s: 1\n"
                "  fragment_s: 1\n  images_pct: 0\n"
                "api:\n  listen: \"127.0.0.1:%d\"\n  auth: false\n  shadow: %s\n  users: %s\n"
                "web:\n  enabled: false\nnetip_server:\n  enabled: false\n"
                "rtsp_server:\n  port: %d\n  clients_max: 6\n"
                "onvif_server:\n  port: %d\n"
                % (c1, c2, json.dumps(rec), api_port, os.path.join(tmp, "shadow"), os.path.join(tmp, "users.yaml"),
                   port, onvif_port))
    env = dict(os.environ, TZ="UTC", VIGIL_ONVIF_WSD_PORT=str(free_port(socket.SOCK_DGRAM)))
    log = open(os.path.join(tmp, "vigild.log"), "w")
    cam1 = camera(c1, "testsrc_640x360.h264", "--audio", "pcma")
    cam2 = camera(c2, "majestic_1080p.h265")
    procs.append(subprocess.Popen([vigild, "-f", cfg], stdout=log, stderr=subprocess.STDOUT, env=env))
    api = Api(api_port)
    # The users through the API: their passwords sealed, so that RTSP and
    # ONVIF digests can be checked (docs/security.md).
    wait_for(lambda: api.json("GET", "/api/v1/status")[0] == 200, 15)
    ok = all(api.json("POST", "/api/v1/groups", g)[0] in (200, 201) for g in (
        {"name": "playonly", "permissions": {"playback": True}}, {"name": "liveonly", "permissions": {"live": True}}))
    ok &= all(api.json("POST", "/api/v1/users", {"name": u, "group": g, "password": "secret"})[0] in (200, 201)
              for u, g in (("anna", "user"), ("bob", "playonly"), ("carl", "liveonly")))
    check(ok, "users anna (live and playback), bob (playback only), carl (live only)")

    def recording(n):
        def f():
            st, d = api.json("GET", "/api/v1/status")
            return st == 200 and sum(1 for c in d["channels"][:n] if c["recording"]) == n
        return f
    if not check(wait_for(recording(2), 25), "both cameras recording"):
        print(open(os.path.join(tmp, "vigild.log")).read()[-3000:])
        return
    t_start = time.time()
    time.sleep(8)
    # The camera stops for a moment, its pictures late and then all at once:
    # recorded a little closer together until they are in time again
    # (rec_pool.c, map_time), in the part played below.
    cam1.send_signal(signal.SIGSTOP)
    time.sleep(0.3)
    cam1.send_signal(signal.SIGCONT)
    time.sleep(7.7)
    st, _ = api.json("POST", "/api/v1/channels/1/events", {"events": ["motion"]})
    check(st == 200, "a motion event for CAM1 (%s)" % st)
    time.sleep(2)
    cam1.kill()
    cam1.wait()
    # CAM2 set from H.265 to H.264 while it is away: its recordings change
    # codec at its gap.
    cam2.kill()
    cam2.wait()
    time.sleep(10)
    cam1 = camera(c1, "testsrc_640x360.h264", "--audio", "pcma")
    cam2 = camera(c2, "testsrc_640x360.h264")
    check(wait_for(recording(2), 25), "CAM1 back and recording")
    time.sleep(16)

    def spans(cam):
        st, d = api.json("GET", "/api/v1/record/spans?camera=%d&from=%.3f&to=%.3f" % (cam, t_start - 60,
                                                                                       time.time() + 60))
        return [(s["from"], s["to"]) for s in (d or {}).get("spans", [])] if st == 200 else []
    sp = spans(1)
    if not check(len(sp) == 2 and sp[1][0] - sp[0][1] > 5, "CAM1 recorded twice, a gap between: %s" % sp):
        print(open(os.path.join(tmp, "vigild.log")).read()[-3000:])
        return
    (a0, a1), (b0, b1) = sp
    base = "rtsp://127.0.0.1:%d" % port
    auth = "rtsp://anna:secret@127.0.0.1:%d" % port

    rtsp_tests(base, auth, port, api_port, tmp, a0, a1, b0, b1, spans(2))
    onvif_tests(onvif_port, port, a0, a1, b0, b1)
    log.flush()
    text = open(os.path.join(tmp, "vigild.log")).read()
    check("plays CH1 main recorded from" in text, "the log says who played which recording")


def rtsp_tests(base, auth, port, api_port, tmp, a0, a1, b0, b1, sp2):
    s = a0 + 5.3
    url = "/ch1/main?start=%s" % clock(s)

    # ---- who may play ----
    c = Rtsp(port)
    check(c.request("DESCRIBE", base + url)[0] == 401, "a recording without a login: 401")
    c.close()
    c = Rtsp(port, "carl", "secret")
    check(c.request("DESCRIBE", base + url)[0] == 403, "a user with live but not playback: 403")
    c.close()
    c = Rtsp(port, "bob", "secret")
    code, sdp = c.setup(base + url)
    check(code == 200 and "a=rtpmap:96 H264/90000" in sdp and "PCMA/8000" in sdp,
          "a user with playback only plays recordings: H.264 and the recorded sound described")
    c.close()
    c = Rtsp(port, "bob", "secret")
    check(c.request("DESCRIBE", base + "/ch1/main")[0] == 403, "... and not live (403)")
    c.close()
    c = Rtsp(port, "anna", "secret")
    check(c.request("DESCRIBE", base + "/ch3/main?start=%s" % clock(s))[0] == 404, "a channel without recordings: 404")
    check(c.request("DESCRIBE", base + "/ch1/main?start=garbage")[0] == 404, "a start that is no time: 404")
    c.close()

    # ---- ffprobe / ffmpeg ----
    e = s + 6
    got = ffprobe(auth + "/ch1/main?start=%s&end=%s" % (clock(s), clock(e)))
    streams = sorted((x.get("codec_name"), x.get("width"), x.get("sample_rate")) for x in got.get("streams", []))
    check(streams == [("h264", 640, None), ("pcm_alaw", None, "8000")], "ffprobe: H.264 640 wide and G.711 at 8 kHz "
          "(%s)" % (streams or got))
    out = os.path.join(tmp, "cut.mkv")
    t0 = time.time()
    r = subprocess.run(["ffmpeg", "-v", "error", "-rtsp_transport", "tcp", "-i",
                        auth + "/ch1/main?start=%s&end=%s" % (clock(s), clock(e)), "-c", "copy", "-y", out],
                       capture_output=True, text=True, timeout=60)
    took = time.time() - t0
    pr = subprocess.run(["ffprobe", "-v", "error", "-count_packets", "-show_entries",
                         "stream=codec_type,nb_read_packets:format=duration", "-of", "json", out],
                        capture_output=True, text=True)
    try:
        info = json.loads(pr.stdout)
        vpk = [int(x["nb_read_packets"]) for x in info["streams"] if x["codec_type"] == "video"][0]
        apk = [int(x["nb_read_packets"]) for x in info["streams"] if x["codec_type"] == "audio"][0]
        dur = float(info["format"]["duration"])
    except (ValueError, KeyError, IndexError):
        vpk = apk = 0
        dur = 0
    check(r.returncode == 0 and 5.5 < took < 14 and 6 <= dur <= 9 and vpk >= 140 and apk > 200,
          "ffmpeg ?start=&end= (6 s): in %.1f s (real time, ended by the server), %.1f s long, %d pictures, "
          "%d sound frames %s" % (took, dur, vpk, apk, r.stderr[-200:]))
    # Every picture decoded, by ffprobe: ffmpeg's own null output would
    # also judge the first picture's time, which ffmpeg guesses (below).
    dec = subprocess.run(["ffprobe", "-v", "error", "-select_streams", "v:0", "-show_entries", "frame=key_frame",
                          "-of", "csv=p=0", out], capture_output=True, text=True)
    nfr = len(dec.stdout.split())
    check(dec.returncode == 0 and not dec.stderr.strip() and nfr == vpk,
          "... and it decodes cleanly (%d of %d pictures) %s" % (nfr, vpk, dec.stderr[-200:]))
    # The pictures' RTP times are the recording's; ffmpeg times them by the
    # sender reports, so a report off the pacing clock (a late send) moved
    # its times there, once two pictures into one frame. Held against an
    # export of the same part, not against the camera's 40 ms: pictures that
    # came late are recorded closer together. Not the first picture:
    # ffmpeg's RTSP reading leaves an H.264 stream's first picture without a
    # time and guesses one (GStreamer's RTSP server's too), at times the
    # second's.
    mp4 = os.path.join(tmp, "cut.mp4")
    with urllib.request.urlopen("http://127.0.0.1:%d/api/v1/record/export.mp4?camera=1&from=%.3f&to=%.3f"
                                % (api_port, s, e + 2), timeout=30) as r, open(mp4, "wb") as f:
        shutil.copyfileobj(r, f)
    got, rec = packets(out)[1:], packets(mp4)
    sizes = [n for _, n in got]
    at = next((i for i in range(len(rec) - len(got) + 1) if [n for _, n in rec[i:i + len(got)]] == sizes), None)
    check(len(got) > 100 and at is not None, "... the recording's pictures, one after another (%d of the export's %d, "
          "from its picture %s)" % (len(got), len(rec), at))
    if at is not None:
        want = [b[0] - a[0] for a, b in zip(rec[at:], rec[at + 1:at + len(got)])]
        off = [(round(a[0], 3), round(b[0] - a[0], 3), round(w, 3)) for a, b, w in zip(got, got[1:], want)
               if abs(b[0] - a[0] - w) > 0.003]
        check(not off, "... as far apart as recorded (%.0f to %.0f ms; off: %s)" % (min(want) * 1000, max(want) * 1000,
                                                                                  off[:4]))
        check(min(want) < 0.0375, "... some closer than the camera's 40 ms, after its stop")

    if sp2:
        s2 = sp2[0][0] + 3
        got = ffprobe(auth + "/ch2/main?start=%s" % clock(s2))
        streams = [(x.get("codec_name"), x.get("width")) for x in got.get("streams", [])]
        check(streams == [("hevc", 1920)], "ffprobe CAM2 (H.265) recorded: %s" % (streams or got))
    if len(sp2) == 2:
        # Played across the codec change: what the SDP said (H.265) up to
        # it, T on its last picture and a BYE; nothing of the H.264 after.
        c = Rtsp(port, "anna", "secret")
        u2 = base + "/ch2/main?start=%s" % clock(sp2[0][1] - 3)
        code, sdp = c.setup(u2)
        c.request("PLAY", u2, "Rate-Control: no\r\n")
        pk, rtcp = c.frames(4.0)
        fr = firsts(pk)
        after = [p for p in fr if p.ext["t"] > sp2[0][1] + 1]
        check(code == 200 and "H265/90000" in sdp and fr and not after and fr[-1].ext["T"] and
              any(len(r[2]) > 48 and r[2][49] == 203 for r in rtcp),
              "CAM2 played across its change to H.264: %d H.265 pictures, T on the last, a BYE; %d after the change"
              % (len(fr), len(after)))
        c.close()
    else:
        check(False, "CAM2 recorded twice, H.265 then H.264: %s" % sp2)
    hik = "/Streaming/tracks/101?starttime=%s&endtime=%s" % (time.strftime("%Y%m%dT%H%M%SZ", time.gmtime(s)),
                                                             time.strftime("%Y%m%dT%H%M%SZ", time.gmtime(s + 2)))
    # Dahua's times are the recorder's local time: vigild runs with TZ=UTC
    # (run), whatever the zone of the machine the test runs on.
    dahua = "/cam/playback?channel=1&subtype=0&starttime=%s" % time.strftime("%Y_%m_%d_%H_%M_%S", time.gmtime(s))
    for path, transport in ((hik, "tcp"), (dahua, "tcp"), ("/playback/ch1/main?start=%d" % int(s), "tcp"),
                            ("/ch1/main?start=%s" % clock(s), "udp")):
        got = ffprobe(auth + path, "stream=codec_name", transport)
        names = sorted(x.get("codec_name") for x in got.get("streams", []))
        check(names == ["h264", "pcm_alaw"], "ffprobe %s over %s: %s" % (path, transport.upper(), names or got))

    # ---- our own client: the replay extension ----
    c = Rtsp(port, "anna", "secret")
    code, sdp = c.setup(base + url, extra="Require: onvif-replay\r\n")
    check(code == 200 and "a=x-onvif-track:VIDEO001" in sdp and "a=range:clock=" in sdp,
          "Require: onvif-replay: the SDP names the track (x-onvif-track) and the range in clock=")
    code, hdr, _ = c.request("PLAY", base + url, "Require: onvif-replay\r\nRange: clock=%s-\r\nRate-Control: no\r\n"
                             % clock(s))
    m = re.search(r"Range: clock=(\d{8}T\d{6}\.\d{3}Z)-", hdr)
    check(code == 200 and m and "RTP-Info: url=" in hdr, "PLAY Range: clock=: 200, the range and RTP-Info said")
    pk, _ = c.frames(1.0)
    fr = firsts(pk)
    check(fr and fr[0].ext["C"] and fr[0].ext["D"] and s - 4 <= fr[0].ext["t"] <= s and
          fr[0].ext["cseq"] == c.cseq & 0xff,
          "the first picture: a keyframe (C), D, at or before the start (%.2f s), the PLAY's CSeq"
          % ((fr[0].ext["t"] - s) if fr else 0))
    ts = [p.ext["t"] for p in fr]
    check(len(fr) > 100 and all(b > a for a, b in zip(ts, ts[1:])),
          "Rate-Control no: %d pictures in a second, their times going forward" % len(fr))
    # a seek: Immediate
    s3 = b0 + 6.5
    code, hdr, _ = c.request("PLAY", base + url, "Require: onvif-replay\r\nRange: clock=%s-\r\nRate-Control: no\r\n"
                             "Immediate: yes\r\n" % clock(s3))
    my = c.cseq & 0xff
    pk, _ = c.frames(1.0)
    fr = [p for p in firsts(pk) if p.ext["cseq"] == my]
    check(code == 200 and fr and fr[0].ext["D"] and fr[0].ext["C"] and s3 - 4 <= fr[0].ext["t"] <= s3,
          "a new PLAY (Immediate) lands at the keyframe at or before it (%.2f s), D and its CSeq"
          % ((fr[0].ext["t"] - s3) if fr else 0))
    c.close()

    # live first, then a recording, on one connection
    c = Rtsp(port, "anna", "secret")
    c.setup(base + "/ch2/main")
    c.request("PLAY", base + "/ch2/main")
    live, _ = c.frames(0.5)
    c.request("TEARDOWN", base + "/ch2/main")
    c.session = None
    code, _ = c.setup(base + url)
    code2, _, _ = c.request("PLAY", base + url, "Range: clock=%s-\r\n" % clock(s))
    pk, _ = c.frames(1.0)
    fr = firsts(pk)
    check(live and not live[0].ext and code == 200 and code2 == 200 and fr and s - 4 <= fr[0].ext["t"] <= s,
          "one connection: CAM2 live (no replay extension), then CAM1's recording")
    c.close()

    # gap: E on the last picture before it
    c = Rtsp(port, "anna", "secret")
    c.setup(base + url, extra="Require: onvif-replay\r\n")
    c.request("PLAY", base + url, "Require: onvif-replay\r\nRange: clock=%s-%s\r\nRate-Control: no\r\n"
              % (clock(a1 - 3), clock(b0 + 3)))
    pk, _ = c.frames(5.0, stop_at_t=True)
    fr = firsts(pk)
    es = [i for i, p in enumerate(fr) if p.ext["E"]]
    ok = es and es[0] + 1 < len(fr) and fr[es[0] + 1].ext["t"] - fr[es[0]].ext["t"] > 5
    check(ok, "across the gap: E on the last picture before it (%s), the next %.1f s later"
          % ([round(fr[i].ext["t"] - a1, 2) for i in es], (fr[es[0] + 1].ext["t"] - fr[es[0]].ext["t"]) if ok else 0))
    check(fr and fr[-1].ext["T"] and fr[-1].ext["E"] and fr[-1].ext["t"] < b0 + 3 + 0.1,
          "the end of the range asked: T and E on the last picture")
    c.close()

    # Scale 4, paced: four times the clock
    c = Rtsp(port, "anna", "secret")
    c.setup(base + url)
    # A scale is a rate: the recording's seconds over the seconds the
    # pictures took to come, the first to the last of this PLAY's (its CSeq
    # in each). Not over a window from the request: a loaded machine takes
    # longer to answer the PLAY, and a 16x play answered 0.5 s late covered
    # 8 s of a second's window, right as it was (6 s once on CI).
    def rate(fr):
        took = fr[-1].at - fr[0].at if len(fr) > 1 else 0
        span = fr[-1].ext["t"] - fr[0].ext["t"] if fr else 0
        return span, took, span / took if took > 0 else 0
    c.request("PLAY", base + url, "Range: clock=%s-\r\nScale: 4.0\r\n" % clock(b0 + 1))
    my = c.cseq & 0xff
    pk, _ = c.frames(2.0)
    fr = [p for p in firsts(pk) if p.ext["cseq"] == my]
    span, took, x = rate(fr)
    check(2 < x < 6 and took > 1 and len(fr) > 50,
          "Scale 4: %.1f s of recording in %.2f s (%.1fx), %d pictures" % (span, took, x, len(fr)))
    rts = (fr[-1].ts - fr[0].ts) / 90000 if fr else 0
    check(abs(rts - took) < 0.5, "... their RTP times as the client shows them: %.2f s apart (came in %.2f s)"
          % (rts, took))
    # Scale 16: keyframes
    code, hdr, _ = c.request("PLAY", base + url, "Range: clock=%s-\r\nScale: 16\r\n" % clock(b0 + 0.5))
    my = c.cseq & 0xff
    pk, _ = c.frames(1.5)
    fr = [p for p in firsts(pk) if p.ext["cseq"] == my]
    nonkey = [p for p in fr if not p.ext["C"]]
    span, took, x = rate(fr)
    check(code == 200 and "Scale: 16" in hdr and len(fr) >= 4 and not nonkey and 8 < x < 24 and span > 8,
          "Scale 16: keyframes only (%d, %d not), %.1f s of recording in %.2f s (%.1fx)"
          % (len(fr), len(nonkey), span, took, x))
    # PAUSE, then PLAY without a range goes on
    c.drain()
    c.request("PLAY", base + url, "Range: clock=%s-\r\n" % clock(b0 + 1))
    pk, rtcp = c.frames(1.0)
    code, _, _ = c.request("PAUSE", base + url)
    c.frames(0.3)
    last = firsts(pk)[-1].ext["t"] if firsts(pk) else 0
    quiet, _ = c.frames(1.0)
    code2, hdr, _ = c.request("PLAY", base + url)
    pk2, rtcp2 = c.frames(1.0)
    fr2 = firsts(pk2)
    check(code == 200 and not firsts(quiet) and code2 == 200 and fr2 and 0 < fr2[0].ext["t"] - last < 1.5,
          "PAUSE: nothing comes; PLAY without a range: on from there (+%.2f s)"
          % ((fr2[0].ext["t"] - last) if fr2 else 0))
    # The sender reports read the clock the pictures are paced by: a player
    # that follows them (ffmpeg) keeps its times. One from the last picture
    # sent put the pause into the clock, and a late send moved it.
    lag, lag2 = Rtsp.sr_lag(rtcp, pk), Rtsp.sr_lag(rtcp2, pk2)
    check(lag is not None and lag2 is not None and abs(lag) < 0.15 and abs(lag2) < 0.15,
          "the PLAY's sender report, and the one going on after the PAUSE: the pictures come when they say "
          "(%s, %s s late)" % (lag if lag is None else round(lag, 3), lag2 if lag2 is None else round(lag2, 3)))
    c.close()

    # reverse, Rate-Control no: GOPs back, each forward, D on each GOP
    c = Rtsp(port, "anna", "secret")
    c.setup(base + url, extra="Require: onvif-replay\r\n")
    code, hdr, _ = c.request("PLAY", base + url, "Require: onvif-replay\r\nRange: clock=%s-%s\r\nRate-Control: no\r\n"
                             "Scale: -1.0\r\n" % (clock(b0 + 12), clock(b0 + 2)))
    pk, _ = c.frames(5.0, stop_at_t=True)
    fr = firsts(pk)
    gops = [p.ext["t"] for p in fr if p.ext["D"]]
    inner_back = sum(1 for a, b in zip(fr, fr[1:]) if not b.ext["D"] and b.ext["t"] <= a.ext["t"])
    check(code == 200 and len(gops) >= 5 and all(b < a for a, b in zip(gops, gops[1:])) and not inner_back and
          all(p.ext["C"] for p in fr if p.ext["D"]),
          "Scale -1: %d GOPs from later to earlier, D and C at each, the pictures in each forward" % len(gops))
    check(fr and fr[-1].ext["T"], "... T at the end of the range")
    c.close()

    # reverse across CAM1's gap, starting in the GOP recorded right after
    # it: the play's first GOP, whose last picture is the last before the gap
    c = Rtsp(port, "anna", "secret")
    c.setup(base + url, extra="Require: onvif-replay\r\n")
    code, hdr, _ = c.request("PLAY", base + url, "Require: onvif-replay\r\nRange: clock=%s-%s\r\nRate-Control: no\r\n"
                             "Scale: -1.0\r\n" % (clock(b0 + 0.5), clock(a1 - 3)))
    pk, _ = c.frames(5.0, stop_at_t=True)
    fr = firsts(pk)
    jump = [i for i, (a, b) in enumerate(zip(fr, fr[1:])) if a.ext["t"] - b.ext["t"] > 5]
    check(code == 200 and jump and fr[jump[0]].ext["E"] and not any(p.ext["E"] for p in fr[:jump[0]]),
          "Scale -1 from the GOP after a gap: E on its last picture, the last before the gap (%s)"
          % ([(round(fr[i].ext["t"] - b0, 2), fr[i].ext["E"]) for i in jump] if fr else "nothing"))
    c.close()

    # ffmpeg ends on the server's BYE at the end of a closed range: done
    # above; a plain client at the end of a range gets the BYE
    c = Rtsp(port, "anna", "secret")
    c.setup(base + "/ch1/main?start=%s&end=%s" % (clock(b0 + 2), clock(b0 + 5)), audio=True)
    c.request("PLAY", base + "/ch1/main?start=%s&end=%s" % (clock(b0 + 2), clock(b0 + 5)), "Rate-Control: no\r\n")
    pk, rtcp = c.frames(3.0, stop_at_t=True)
    more, rtcp2 = c.frames(1.0)
    pk += more
    rtcp += rtcp2
    fr = firsts(pk)
    au = firsts(pk, 2)
    check(fr and fr[-1].ext["T"] and au and au[-1].ext["T"], "the URL's end= reached: T on the last picture and the "
          "last sound frame")
    # The two tracks in the order they were recorded, across the store's
    # fragments too (each holds a second; its last sound frames are
    # recorded after the next one's first picture): a unit sent after one
    # of the other track recorded later would reach the client late.
    late, seen = [], {0: None, 2: None}
    for p in sorted(fr + au, key=lambda p: pk.index(p)):
        o = seen[2 - p.ch]
        if o is not None and o - p.ext["t"] > 0.001:
            late.append(round((o - p.ext["t"]) * 1000))
        seen[p.ch] = p.ext["t"]
    check(fr and au and fr[-1].ext["t"] - fr[0].ext["t"] > 2 and not late,
          "... the pictures and the sound in recording order across fragments (%d units; after a later one: %s ms)"
          % (len(fr) + len(au), late[:8]))
    check(any(len(r[2]) > 48 and r[2][49] == 203 for r in rtcp), "a plain client: an RTCP BYE after the last packet")
    c.close()

    # clients_max (6) counts a playback client from its DESCRIBE, which
    # starts the reader's thread: a seventh that only describes is refused.
    time.sleep(1.0)                         # the players above ended
    url7 = base + "/ch1/main?start=%s" % clock(s)
    held = []
    for _ in range(7):
        c = Rtsp(port, "anna", "secret")
        code, _, _ = c.request("DESCRIBE", url7, "Accept: application/sdp\r\n")
        held.append((c, code))
    codes = [code for _, code in held]
    check(codes[:6] == [200] * 6 and codes[6] == 453,
          "six clients that only describe a recording, the seventh refused (453): %s" % codes)
    for c, _ in held:
        c.close()
    time.sleep(1.0)

    # Without clients_max recordings still have a limit: each has a reader
    # and a buffer of its own (8, or a MiB each of the viewers' memory).
    views = re.search(r"network viewers (\d+) KB", open(os.path.join(tmp, "vigild.log")).read())
    limit = max(8, int(views.group(1)) >> 10)
    check(Api(api_port).json("PUT", "/api/v1/config/rtsp_server", {"port": port, "clients_max": 0})[0] == 200, "clients_max 0")
    time.sleep(1.5)
    held, codes = [], []
    for _ in range(limit + 1):
        c = Rtsp(port, "anna", "secret")
        codes.append(c.request("DESCRIBE", url7, "Accept: application/sdp\r\n")[0])
        held.append(c)
    check(codes == [200] * limit + [453], "clients_max 0: %d recordings at once, one more refused (453): %s" % (limit, codes))
    c = Rtsp(port, "carl", "secret")
    check(c.request("DESCRIBE", base + "/ch1/main", "Accept: application/sdp\r\n")[0] == 200, "... and a live stream still served")
    c.close()
    for c in held:
        c.close()
    time.sleep(1.0)


# ---- ONVIF -----------------------------------------------------------------------------------

ENV = ('<?xml version="1.0" encoding="UTF-8"?><s:Envelope xmlns:s="http://www.w3.org/2003/05/soap-envelope" '
       'xmlns:tt="http://www.onvif.org/ver10/schema" xmlns:tds="http://www.onvif.org/ver10/device/wsdl" '
       'xmlns:tse="http://www.onvif.org/ver10/search/wsdl" xmlns:trc="http://www.onvif.org/ver10/recording/wsdl" '
       'xmlns:trp="http://www.onvif.org/ver10/replay/wsdl" '
       'xmlns:wsnt="http://docs.oasis-open.org/wsn/b-2"><s:Header>%s</s:Header><s:Body>%s</s:Body></s:Envelope>')


def wsse(user, password):
    import base64
    import secrets
    nonce = secrets.token_bytes(16)
    created = time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime())
    digest = base64.b64encode(hashlib.sha1(nonce + created.encode() + password.encode()).digest()).decode()
    return ('<wsse:Security xmlns:wsse="http://docs.oasis-open.org/wss/2004/01/oasis-200401-wss-wssecurity-secext-1.0.xsd" '
            'xmlns:wsu="http://docs.oasis-open.org/wss/2004/01/oasis-200401-wss-wssecurity-utility-1.0.xsd">'
            '<wsse:UsernameToken><wsse:Username>%s</wsse:Username>'
            '<wsse:Password Type="http://docs.oasis-open.org/wss/2004/01/oasis-200401-wss-username-token-profile-1.0#PasswordDigest">%s</wsse:Password>'
            '<wsse:Nonce EncodingType="http://docs.oasis-open.org/wss/2004/01/oasis-200401-wss-soap-message-security-1.0#Base64Binary">%s</wsse:Nonce>'
            '<wsu:Created>%s</wsu:Created></wsse:UsernameToken></wsse:Security>'
            % (user, digest, base64.b64encode(nonce).decode(), created))


def soap(port, svc, body, user="anna", password="secret"):
    data = (ENV % (wsse(user, password) if user else "", body)).encode()
    req = urllib.request.Request("http://127.0.0.1:%d/onvif/%s" % (port, svc), data=data, method="POST")
    req.add_header("Content-Type", "application/soap+xml; charset=utf-8")
    try:
        with urllib.request.urlopen(req, timeout=30) as r:
            return r.status, r.read().decode()
    except urllib.error.HTTPError as e:
        return e.code, e.read().decode(errors="replace")


def xml_time(t):
    return time.strftime("%Y-%m-%dT%H:%M:%S", time.gmtime(t)) + ".%03dZ" % int((t % 1) * 1000)


def parse_xml_time(s):
    import calendar
    m = re.match(r"(\d+)-(\d+)-(\d+)T(\d+):(\d+):(\d+)(\.\d+)?Z", s)
    if not m:
        return 0
    t = calendar.timegm(tuple(int(x) for x in m.groups()[:6]) + (0, 0, 0))
    return t + (float(m.group(7)) if m.group(7) else 0)


def tags(xml, local):
    return re.findall(r"<(?:\w+:)?%s(?:\s[^>]*)?>(.*?)</(?:\w+:)?%s>" % (local, local), xml, re.S)


def onvif_tests(oport, rport, a0, a1, b0, b1):
    st, x = soap(oport, "device_service", "<tds:GetServices><tds:IncludeCapability>true</tds:IncludeCapability>"
                 "</tds:GetServices>", user=None)
    ns = tags(x, "Namespace")
    check(st == 200 and all(n in ns for n in ("http://www.onvif.org/ver10/search/wsdl",
                                              "http://www.onvif.org/ver10/recording/wsdl",
                                              "http://www.onvif.org/ver10/replay/wsdl")) and
          'ReversePlayback="true"' in x,
          "GetServices: recording search, recording control and replay, with their capabilities")
    st, x = soap(oport, "device_service", "<tds:GetCapabilities><tds:Category>All</tds:Category></tds:GetCapabilities>",
                 user=None)
    check(st == 200 and all(re.search(r"<tt:%s><tt:XAddr>http://[^<]*/onvif/\w+</tt:XAddr>" % k, x)
                            for k in ("Recording", "Search", "Replay")),
          "GetCapabilities: Recording, Search and Replay in the extension")

    st, x = soap(oport, "search_service", "<tse:GetRecordingSummary/>", user="carl")
    check(st == 400 and "NotAuthorized" in x, "GetRecordingSummary as a user without playback: refused")
    st, x = soap(oport, "search_service", "<tse:GetRecordingSummary/>")
    frm, until, n = (tags(x, "DataFrom") or [""])[0], (tags(x, "DataUntil") or [""])[0], (tags(x, "NumberRecordings")
                                                                                         or ["0"])[0]
    check(st == 200 and int(n) == 2 and abs(parse_xml_time(frm) - min(a0, a0)) < 30 and
          parse_xml_time(until) >= b1 - 2,
          "GetRecordingSummary: 2 recordings, from %s until %s" % (frm, until))

    st, x = soap(oport, "recording_service", "<trc:GetRecordings/>")
    toks = tags(x, "RecordingToken")
    check(st == 200 and len(toks) == 2 and "<tt:TrackType>Video</tt:TrackType>" in x and
          "<tt:TrackType>Audio</tt:TrackType>" in x,
          "GetRecordings: one recording per camera (%s), video tracks and CAM1's sound" % toks)
    rec1 = toks[0] if toks else "x"

    st, x = soap(oport, "search_service", "<tse:FindRecordings><tse:Scope/><tse:KeepAliveTime>PT10S"
                 "</tse:KeepAliveTime></tse:FindRecordings>")
    tok = (tags(x, "SearchToken") or [""])[0]
    st2, y = soap(oport, "search_service", "<tse:GetRecordingSearchResults><tse:SearchToken>%s</tse:SearchToken>"
                  "<tse:WaitTime>PT5S</tse:WaitTime></tse:GetRecordingSearchResults>" % tok)
    infos = tags(y, "RecordingInformation")
    check(st == 200 and tok and st2 == 200 and "<tt:SearchState>Completed</tt:SearchState>" in y and len(infos) == 2,
          "FindRecordings, GetRecordingSearchResults: both recordings, the search Completed")
    st, y = soap(oport, "search_service", "<tse:GetRecordingSearchResults><tse:SearchToken>%s</tse:SearchToken>"
                 "</tse:GetRecordingSearchResults>" % tok)
    check(st == 400 and "InvalidToken" in y, "... and its token gone once Completed was said")

    st, x = soap(oport, "search_service", "<tse:GetRecordingInformation><tse:RecordingToken>%s</tse:RecordingToken>"
                 "</tse:GetRecordingInformation>" % rec1)
    e, l = parse_xml_time((tags(x, "EarliestRecording") or [""])[0]), parse_xml_time((tags(x, "LatestRecording")
                                                                                       or [""])[0])
    check(st == 200 and abs(e - a0) < 2 and l >= b1 - 2 and "<tt:RecordingStatus>Recording</tt:RecordingStatus>" in x,
          "GetRecordingInformation: earliest %.1f s, latest %.1f s against the spans, Recording" % (e - a0, l - b1))
    st, x = soap(oport, "search_service", "<tse:GetRecordingInformation><tse:RecordingToken>nope</tse:RecordingToken>"
                 "</tse:GetRecordingInformation>")
    check(st == 400 and "InvalidToken" in x, "GetRecordingInformation of no such recording: ter:InvalidToken")

    st, x = soap(oport, "search_service", "<tse:GetMediaAttributes><tse:RecordingTokens>%s</tse:RecordingTokens>"
                 "<tse:Time>%s</tse:Time></tse:GetMediaAttributes>" % (rec1, xml_time(a0 + 5)))
    check(st == 200 and "<tt:Width>640</tt:Width>" in x and "<tt:Encoding>H264</tt:Encoding>" in x and
          "<tt:Encoding>G711</tt:Encoding>" in x,
          "GetMediaAttributes at a recorded time: 640 wide H.264 and G.711")

    st, x = soap(oport, "search_service",
                 "<tse:FindEvents><tse:StartPoint>%s</tse:StartPoint><tse:EndPoint>%s</tse:EndPoint>"
                 "<tse:Scope><tt:IncludedRecordings>%s</tt:IncludedRecordings></tse:Scope><tse:SearchFilter/>"
                 "<tse:IncludeStartState>false</tse:IncludeStartState><tse:KeepAliveTime>PT10S</tse:KeepAliveTime>"
                 "</tse:FindEvents>" % (xml_time(a0 - 30), xml_time(b1 + 30), rec1))
    tok = (tags(x, "SearchToken") or [""])[0]
    results = []
    for _ in range(10):
        st2, y = soap(oport, "search_service", "<tse:GetEventSearchResults><tse:SearchToken>%s</tse:SearchToken>"
                      "<tse:MaxResults>3</tse:MaxResults><tse:WaitTime>PT2S</tse:WaitTime>"
                      "</tse:GetEventSearchResults>" % tok)
        results += tags(y, "Result")
        if "Completed" in y or st2 != 200:
            break
    present = [r for r in results if "RecordingHistory/Track/State" in r]
    times = [parse_xml_time((tags(r, "Time") or [""])[0]) for r in results]
    motion = [r for r in results if "Motion" in r]
    # two stretches: present, gone, present again (the second goes on: CAM1
    # is still being recorded, so it has not ended, Streaming 6.8)
    values = [re.search(r'Name="IsDataPresent" Value="(\w+)"', r).group(1) for r in present]
    check(st == 200 and tok and values == ["true", "false", "true"] and times == sorted(times) and motion,
          "FindEvents, GetEventSearchResults in threes: the recorded stretches as Track/State %s, the motion event, "
          "in time order" % values)

    st, x = soap(oport, "replay_service", "<trp:GetReplayUri><trp:StreamSetup><tt:Stream>RTP-Unicast</tt:Stream>"
                 "<tt:Transport><tt:Protocol>RTSP</tt:Protocol></tt:Transport></trp:StreamSetup>"
                 "<trp:RecordingToken>%s</trp:RecordingToken></trp:GetReplayUri>" % rec1)
    uri = (tags(x, "Uri") or [""])[0]
    check(st == 200 and uri.startswith("rtsp://127.0.0.1:%d/" % rport), "GetReplayUri: %s" % uri)
    if uri:
        c = Rtsp(rport, "anna", "secret")
        code, sdp = c.setup(uri, extra="Require: onvif-replay\r\n")
        code2, hdr, _ = c.request("PLAY", uri, "Require: onvif-replay\r\nRange: clock=%s-\r\nRate-Control: no\r\n"
                                  % clock(b0 + 4))
        pk, _ = c.frames(1.0)
        fr = firsts(pk)
        check(code == 200 and code2 == 200 and fr and b0 <= fr[0].ext["t"] <= b0 + 4,
              "the replay URI played with Require: onvif-replay from a clock= time (+%.1f s)"
              % ((fr[0].ext["t"] - b0) if fr else -1))
        c.close()


if __name__ == "__main__":
    sys.exit(main())
