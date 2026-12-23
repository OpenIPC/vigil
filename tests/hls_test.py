#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""End to end: cameras played over HLS (source_hls.c).

    hls_test.py VIGILD

A small web server plays live streams made with ffmpeg, segments of 2 s
appearing as time goes: H.264 with B-frames and AAC in two sizes behind a
redirection, answered in chunks; one size only, encrypted (AES-128), its
timestamps starting again half way; a transport stream without a
playlist. One vigild plays them: each live at its own rate, not in
bursts; the first one's sub-stream the small size, the others without
one; what is recorded decodes; a wrong address says what is wrong with
it; the login in an address is not in the log. Skipped (77) without
ffmpeg or its libx264.
"""
import http.server
import json
import os
import shutil
import subprocess
import sys
import tempfile
import threading
import time

from api_test import HASH, Api, check, failures, free_port, wait_for

SEG_S = 2
SECONDS = 60
SECRET = "s3cr3tlogin"
KEY = bytes(range(16))


def run(cmd, timeout=90):
    return subprocess.run(cmd, capture_output=True, text=True, timeout=timeout)


def make(tmp, name, size, extra=()):
    d = os.path.join(tmp, name)
    os.makedirs(d)
    r = run(["ffmpeg", "-v", "error", "-f", "lavfi", "-i", "testsrc2=size=%s:rate=25" % size, "-f", "lavfi", "-i",
             "sine=frequency=500:sample_rate=44100", "-t", str(SECONDS), "-c:v", "libx264", "-preset", "veryfast",
             "-g", "50", "-keyint_min", "50", "-sc_threshold", "0", "-bf", "2", "-pix_fmt", "yuv420p", "-c:a", "aac",
             "-f", "hls", "-hls_time", str(SEG_S), "-hls_list_size", "0", *extra,
             "-hls_segment_filename", os.path.join(d, "%d.ts"), os.path.join(d, "all.m3u8")])
    return r.returncode == 0


class Server(http.server.ThreadingHTTPServer):
    daemon_threads = True
    allow_reuse_address = True


def handler(tmp, t0):
    class H(http.server.BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"
        disable_nagle_algorithm = True

        def log_message(self, *a):
            pass

        def give(self, body, ctype, chunked=False, code=200, **head):
            self.send_response(code)
            self.send_header("Content-Type", ctype)
            for k, v in head.items():
                self.send_header(k, v)
            if chunked:
                self.send_header("Transfer-Encoding", "chunked")
                self.end_headers()
                for i in range(0, len(body), 5000):
                    p = body[i:i + 5000]
                    self.wfile.write(b"%x\r\n%s\r\n" % (len(p), p))
                self.wfile.write(b"0\r\n\r\n")
            else:
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)

        def live(self, name, key):
            """The last five segments there are by now."""
            n = min(SECONDS // SEG_S, 4 + int((time.time() - t0) / SEG_S))
            first = max(0, n - 5)
            out = ["#EXTM3U", "#EXT-X-VERSION:3", "#EXT-X-TARGETDURATION:%d" % SEG_S,
                   "#EXT-X-MEDIA-SEQUENCE:%d" % first]
            if key:
                out.append('#EXT-X-KEY:METHOD=AES-128,URI="/key.bin"')
            for i in range(first, n):
                if key and i == 12:
                    out.append("#EXT-X-DISCONTINUITY")
                out += ["#EXTINF:%.3f," % SEG_S, "%d.ts?t=%s" % (i, SECRET)]
            return ("\r\n".join(out) + "\r\n").encode()

        def do_GET(self):
            path = self.path.split("?")[0]
            part = path.strip("/").split("/")
            try:
                if path == "/%s/two.m3u8" % SECRET:
                    self.give(b"", "text/plain", code=302, Location="/v/master.m3u8")
                elif path == "/v/master.m3u8":
                    self.give(b"#EXTM3U\n#EXT-X-STREAM-INF:BANDWIDTH=300000,RESOLUTION=320x240\n../small/live.m3u8\n"
                              b"#EXT-X-STREAM-INF:BANDWIDTH=2000000,RESOLUTION=1280x720\n../big/live.m3u8\n",
                              "application/vnd.apple.mpegurl")
                elif part[-1] == "live.m3u8":
                    self.give(self.live(part[0], part[0] == "enc"), "application/vnd.apple.mpegurl")
                elif part[-1] == "parts.m3u8":
                    out = ["#EXTM3U", "#EXT-X-VERSION:4", "#EXT-X-TARGETDURATION:%d" % SEG_S]
                    at = 0
                    for i in range(4):          # one file's parts, the first left out
                        n = os.path.getsize(os.path.join(tmp, "small", "%d.ts" % i))
                        if i:
                            out += ["#EXTINF:%d," % SEG_S, "#EXT-X-BYTERANGE:%d@%d" % (n, at), "file.ts"]
                        at += n
                    self.give(("\n".join(out + ["#EXT-X-ENDLIST"]) + "\n").encode(), "application/vnd.apple.mpegurl")
                elif part[-1] == "file.ts":
                    with open(os.path.join(tmp, "small", "raw.ts"), "rb") as f:
                        data = f.read()
                    if part[0] == "ranges":
                        a, b = self.headers["Range"].split("=")[1].split("-")
                        self.give(data[int(a):int(b) + 1], "video/mp2t", code=206)
                    else:
                        self.give(data, "video/mp2t")
                elif path == "/key.bin":
                    self.give(KEY, "application/octet-stream")
                elif path == "/page":
                    self.give(b"<html></html>", "text/html; charset=utf-8")
                elif path == "/raw.ts":
                    self.send_response(200)
                    self.send_header("Connection", "close")
                    self.end_headers()
                    with open(os.path.join(tmp, "small", "raw.ts"), "rb") as f:
                        data = f.read()
                    step = len(data) // (SECONDS * 5)
                    for i in range(0, len(data), step):
                        self.wfile.write(data[i:i + step])
                        time.sleep(0.2)
                    self.close_connection = True
                elif len(part) == 2 and part[1].endswith(".ts") and os.path.exists(os.path.join(tmp, *part)):
                    with open(os.path.join(tmp, *part), "rb") as f:
                        self.give(f.read(), "video/mp2t", chunked=part[0] == "big")
                else:
                    self.give(b"no", "text/plain", code=404)
            except (BrokenPipeError, ConnectionResetError):
                self.close_connection = True
    return H


def main():
    if len(sys.argv) < 2:
        print(__doc__)
        return 2
    vigild = sys.argv[1]
    if not shutil.which("ffmpeg") or not shutil.which("ffprobe") or "libx264" not in run(["ffmpeg", "-hide_banner", "-encoders"]).stdout:
        print("skip: no ffmpeg with libx264")
        return 77
    tmp = tempfile.mkdtemp(prefix="vigil-hls-", dir=os.getcwd())
    proc = None
    try:
        with open(os.path.join(tmp, "k"), "wb") as f:
            f.write(KEY)
        with open(os.path.join(tmp, "keyinfo"), "w") as f:
            f.write("key.bin\n%s\n" % os.path.join(tmp, "k"))
        ok = make(tmp, "big", "1280x720") and make(tmp, "small", "320x240") and \
            make(tmp, "enc", "640x480", ("-hls_key_info_file", os.path.join(tmp, "keyinfo")))
        if not check(ok, "ffmpeg makes the streams"):
            return 1
        with open(os.path.join(tmp, "small", "raw.ts"), "wb") as out:
            for i in range(SECONDS // SEG_S):
                with open(os.path.join(tmp, "small", "%d.ts" % i), "rb") as f:
                    out.write(f.read())
        # Encrypted segments counted from 0 by their number: played again
        # as 12 and on they need that number's IV, so they are given one.
        for i in range(12, SECONDS // SEG_S):
            src = os.path.join(tmp, "enc", "%d.ts" % (i % 12))
            r = run(["openssl", "enc", "-d", "-aes-128-cbc", "-K", KEY.hex(), "-iv", "%032x" % (i % 12), "-in", src,
                     "-out", src + ".clear"])
            r2 = run(["openssl", "enc", "-aes-128-cbc", "-K", KEY.hex(), "-iv", "%032x" % i, "-in", src + ".clear",
                      "-out", os.path.join(tmp, "enc", "again%d" % i)])
            ok = ok and r.returncode == 0 and r2.returncode == 0
        for i in range(12, SECONDS // SEG_S):
            os.replace(os.path.join(tmp, "enc", "again%d" % i), os.path.join(tmp, "enc", "%d.ts" % i))
        check(ok, "the encrypted ones numbered")

        port = free_port()
        srv = Server(("127.0.0.1", port), handler(tmp, time.time()))
        threading.Thread(target=srv.serve_forever, daemon=True).start()

        with open(os.path.join(tmp, "shadow"), "w") as f:
            f.write("root:%s:19000:0:99999:7:::\n" % HASH)
        api_port, cfg, log = free_port(), os.path.join(tmp, "v.json"), os.path.join(tmp, "v.log")
        os.makedirs(os.path.join(tmp, "rec"))
        cam = {"protocol": "hls", "host": "127.0.0.1", "port": port}
        with open(cfg, "w") as f:
            json.dump({"cameras": [dict(cam, path="/%s/two.m3u8?x=%s" % (SECRET, SECRET), name="two"),
                                   dict(cam, path="/enc/live.m3u8", name="enc"),
                                   dict(cam, path="/raw.ts", name="raw"), dict(cam, path="/page", name="page")],
                       "api": {"listen": "127.0.0.1:%d" % api_port, "shadow": os.path.join(tmp, "shadow"),
                               "users": os.path.join(tmp, "users.yaml")},
                       "web": {"enabled": False}, "onvif_server": {"enabled": False},
                       "netip_server": {"enabled": False}, "rtsp_server": {"enabled": False},
                       "record": {"path": os.path.join(tmp, "rec"), "allow_rootfs": True, "chunk_mb": 4,
                                  "pool_mb": 64}}, f)
        proc = subprocess.Popen([vigild, "-f", cfg, "-t", "75"], stdout=open(log, "w"), stderr=subprocess.STDOUT)
        if not check(wait_for(lambda: "api: listening" in open(log).read(), 15), "vigild serves its API"):
            return 1
        api = Api(api_port)

        def chans():
            return api.json("GET", "/api/v1/status")[2].get("channels", [])

        def main_of(c):
            return c.get("main") or {}

        up = wait_for(lambda: sum(1 for c in chans()[:3] if main_of(c).get("status") == "live") == 3, 20)
        check(up, "three streams live (%s)" % [main_of(c).get("state") for c in chans()[:4]])
        time.sleep(4)
        fps = [[], [], []]
        for _ in range(9):                      # past the segments that start again
            c = chans()
            for i in range(3):
                fps[i].append(((c[i].get("streams") or [None])[0] or {}).get("fps", 0))
            time.sleep(1.5)
        for i, n in enumerate(("two sizes", "encrypted", "no playlist")):
            check(all(22 <= f <= 28 for f in fps[i]), "%s: 25 fps, no bursts and no holes (%s)" % (n, fps[i]))
        c = chans()
        check([(x or {}).get("width") for x in c[0].get("streams") or []] == [1280, 320] and
              (c[0].get("sub") or {}).get("status") == "live", "the small size is the sub-stream (%s)" % json.dumps(c[0].get("streams")))
        check(c[1].get("sub") is None and c[2].get("sub") is None, "one size: no sub-stream (%s)" % c[1].get("sub"))
        check("web page" in json.dumps(c[3]), "a web page's address says so (%s)" % main_of(c[3]).get("state"))
        text = open(log).read()
        check("aac" in text.lower() and SECRET not in text and SECRET not in json.dumps(c),
              "sound found; the login in the address neither logged nor in the status")

        # by hand: the address alone
        def test(url):
            st, _, d = api.json("POST", "/api/v1/devices/test", {"protocol": "hls", "main": url})
            if st != 200 and st != 202:
                return st, d
            return st, wait_for(lambda: (lambda x: x if x.get("running") is False and x.get("id") == d["id"] else None)(
                api.json("GET", "/api/v1/discovery/job")[2] or {}), 20) if d.get("running") else d
        st, d = test("  http://127.0.0.1:%d/enc/live.m3u8 " % port)
        res = (d.get("results") or [{}])[0]
        check((res.get("codec"), res.get("width")) == ("H.264", 640), "an address tested, blanks around it (%s %s)" % (st, json.dumps(d)[:300]))
        st, d = test("http://127.0.0.1:%d/ranges/parts.m3u8" % port)
        res = (d.get("results") or [{}])[0]
        check((res.get("codec"), res.get("width")) == ("H.264", 320), "parts of one file (%s %s)" % (st, json.dumps(d)[:300]))
        st, d = test("http://127.0.0.1:%d/whole/parts.m3u8" % port)
        check("whole files" in json.dumps(d), "a server that gives no parts: refused, said why (%s %s)" % (st, json.dumps(d)[:300]))
        st, d = test("https://www.youtube.com/watch?v=x")
        check("YouTube" in json.dumps(d), "a YouTube page refused, said why (%s %s)" % (st, json.dumps(d)[:300]))
        st, _, d = api.json("POST", "/api/v1/channels/5/assign",
                            {"manual": {"protocol": "hls", "main": "http://127.0.0.1:%d/small/live.m3u8?a=1" % port}})
        check(st in (200, 202), "added to channel 5 (%s %s)" % (st, json.dumps(d)[:200]))
        check(wait_for(lambda: len(chans()) > 4 and main_of(chans()[4]).get("status") == "live", 25), "channel 5 is live")
        conf = api.json("GET", "/api/v1/config/cameras")[2][4]
        check((conf["protocol"], conf["host"], conf["port"], conf["path"]) == ("hls", "127.0.0.1", port, "/small/live.m3u8?a=1"),
              "its fields (%s)" % {k: conf[k] for k in ("protocol", "host", "port", "path")})

        # what was recorded
        now = time.time()
        for ch in (1, 2):
            st, _, sg = api.json("GET", "/api/v1/record/segments?camera=%d&from=%d&to=%d" % (ch, now - 600, now + 5))
            seg = (sg.get("segments") or [{}])[-1] if st == 200 else {}
            check(seg.get("bytes", 0) > 100000, "CAM%d is recorded (%s)" % (ch, json.dumps(sg)[:160]))
            st, _, mp4 = api.call("GET", "/api/v1/record/export.mp4?camera=%d&from=%.3f&to=%.3f" % (ch, seg.get("from", 0), seg.get("from", 0) + 14))
            out = os.path.join(tmp, "x.mp4")
            with open(out, "wb") as f:
                f.write(mp4)
            r = run(["ffmpeg", "-v", "error", "-xerror", "-i", out, "-f", "null", "-"])
            check(st == 200 and r.returncode == 0 and not r.stderr.strip(), "CAM%d's recording decodes (%s)" % (ch, r.stderr[:200]))
            r = run(["ffprobe", "-v", "error", "-select_streams", "v", "-show_entries", "frame=pts_time,pict_type", "-of", "csv=p=0", out])
            f = [x.split(",") for x in r.stdout.split()]
            t = [float(x[0]) for x in f]
            gaps = [b - a for a, b in zip(t, t[1:])]
            check(len(t) > 250 and max(gaps) < 0.09 and min(gaps) > 0 and "B" in {x[1] for x in f},
                  "CAM%d's recording: every picture in its order, B-frames too (%d, %.3f to %.3f s apart)" % (
                      ch, len(t), min(gaps or [0]), max(gaps or [0])))
        proc.terminate()
        check(proc.wait(20) == 0, "vigild ends")
        text = open(log).read()
        check("too slowly" not in text.replace("(small)", ""), "it never ran dry")
        proc = None
    finally:
        if proc:
            proc.kill()
        if failures:
            print(open(os.path.join(tmp, "v.log")).read()[-6000:] if os.path.exists(os.path.join(tmp, "v.log")) else "")
        shutil.rmtree(tmp, ignore_errors=True)
    print("%d failed" % len(failures))
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
