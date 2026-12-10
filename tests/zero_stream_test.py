#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""The zero channel's stream end to end (src/core/zero_stream.c, docs/rtsp.md "ch0").

    zero_stream_test.py VIGILD [mjpeg]

The generic platform with VIGIL_GENERIC_ZERO=1 says it encodes its screen
(hal_generic.c: grey bars and a moving white band as I_PCM H.264). Checked:
off by default (the API says so, /ch0 answers 404); switched on through
the API it runs at the size asked, /api/v1/system/zero_stream counts its
pictures; RTSP /ch0 (with a login) decodes with ffmpeg at that size, the
band where the platform drew it; /ch0/sub and a playback of /ch0 are
refused; the web interface's /live plays camera 0 (the screen) as fMP4
that ffprobe decodes, for a user with the remote permission only, as
RTSP /ch0 does (403 for one without it, and for anyone with RTSP logins
off); rtsp_server.auth counts at once, off and on; a size the platform
does not take is refused with a reason, and a /live viewer is told the
stream stopped; switched off it is gone.

With "mjpeg" the platform encodes JPEG only (VIGIL_GENERIC_ZERO=2, as
SigmaStar's i2m): the stream runs as MJPEG whatever codec is set, RTSP
/ch0 is RTP/JPEG (RFC 2435) that ffmpeg decodes at that size with the
band in it, a size not in 16s is refused with why, and /live tells a
browser it is for RTSP players.
"""
import json
import os
import shutil
import subprocess
import sys
import tempfile
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import web_test as W                     # noqa: E402  the WebSocket client
from test_ports import free_port         # noqa: E402
from webui_test import Web, Live, wait_for, probe  # noqa: E402

FAILS = []


def check(cond, what):
    print(("ok   " if cond else "FAIL ") + what, flush=True)
    if not cond:
        FAILS.append(what)
    return cond


def rtsp_status(url):
    r = subprocess.run(["ffprobe", "-v", "error", "-rtsp_transport", "tcp", "-show_entries",
                        "stream=codec_name,width,height", "-of", "csv=p=0", url],
                       capture_output=True, text=True, timeout=30)
    return r.returncode, (r.stdout.strip() or r.stderr.strip()[-200:])


def run(tmp, wport, rport):
    w = Web(wport)
    check(w.login("root", "testpw") == 303, "root logs in to the web interface")
    st, d = w.api("GET", "/system/zero_stream")
    check(st == 200 and d and d.get("state") == "off", "off by default (%s %s)" % (st, d))
    rc, out = rtsp_status("rtsp://root:testpw@127.0.0.1:%d/ch0" % rport)
    check(rc != 0 and "404" in out, "rtsp /ch0 while off: 404 (%s)" % out)

    st, d = w.api("PUT", "/config/zero_channel", {"stream": True, "size": "320x180", "fps": 10})
    check(st == 200, "switched on through the API (%s %s)" % (st, d))
    d = wait_for(lambda: (lambda r: r[1] if r[1] and r[1].get("state") == "running" and r[1].get("frames", 0) > 5
                          else None)(w.api("GET", "/system/zero_stream")), 15)
    check(d is not None and d["width"] == 320 and d["height"] == 180 and d["codec"] == "h264" and d["rtsp"] == "/ch0",
          "running at 320x180 H.264, pictures counted (%s)" % d)

    # RTSP: decoded by ffmpeg, the platform's picture in it.
    rc, out = rtsp_status("rtsp://root:testpw@127.0.0.1:%d/ch0" % rport)
    check(rc == 0 and out == "h264,320,180", "rtsp /ch0: ffprobe sees H.264 320x180 (%s)" % out)
    rc, out = rtsp_status("rtsp://root:testpw@127.0.0.1:%d/ch0/main" % rport)
    check(rc == 0 and out == "h264,320,180", "rtsp /ch0/main too (%s)" % out)
    frame = tmp + "/ch0.gray"
    r = subprocess.run(["ffmpeg", "-v", "error", "-rtsp_transport", "tcp", "-i", "rtsp://root:testpw@127.0.0.1:%d/ch0" % rport,
                        "-frames:v", "3", "-f", "rawvideo", "-pix_fmt", "gray", "-y", frame],
                       capture_output=True, text=True, timeout=30)
    ok = r.returncode == 0 and os.path.getsize(frame) == 3 * 320 * 180
    if ok:
        with open(frame, "rb") as f:
            y = f.read()[-320 * 180:]
        row = y[90 * 320:91 * 320]
        band = [x for x in range(320) if row[x] > 220]
        # a white band at most 16 wide over the bars, the first one dark
        ok = 1 <= len(band) <= 20 and min(row) < 40
    check(ok, "rtsp /ch0 decodes, the platform's picture in it (%s)" % (r.stderr.strip()[-200:] or "band"))
    rc, out = rtsp_status("rtsp://root:testpw@127.0.0.1:%d/ch0/sub" % rport)
    check(rc != 0, "rtsp /ch0/sub refused (%s)" % out)
    rc, out = rtsp_status("rtsp://root:testpw@127.0.0.1:%d/playback/ch0?starttime=20260101T000000Z" % rport)
    check(rc != 0, "a playback of /ch0 refused: it is never recorded (%s)" % out)
    st, d = w.api("GET", "/system/zero_stream")
    check(st == 200 and d.get("state") == "running", "still running after the clients left")

    # The web interface: camera 0 over /live as fMP4.
    lv = Live(w.ws("/live"))
    lv.play([{"id": 0, "camera": 0, "stream": "main"}])
    lv.run(8, until=lambda l: len(l.tiles.get(0, {}).get("frags", [])) >= 10)
    t = lv.tiles.get(0, {})
    track = next((m for m in t.get("msgs", []) if m.get("type") == "track"), None)
    check(track is not None and track.get("camera") == 0 and track.get("width") == 320 and track.get("height") == 180,
          "/live camera 0: a track of the screen (%s)" % track)
    check(t.get("init") is not None and len(t.get("frags", [])) >= 10, "/live camera 0: an init and fragments (%d)"
          % len(t.get("frags", [])))
    if t.get("init") and t.get("frags"):
        mp4 = tmp + "/ch0.mp4"
        with open(mp4, "wb") as f:
            f.write(t["init"])
            for _, frag in t["frags"]:
                f.write(frag)
        s, err = probe(mp4)
        check(s.get("codec_name") == "h264" and s.get("width") == 320 and int(s.get("nb_read_frames", 0)) >= 10,
              "/live camera 0: its fMP4 decodes (%s %s)" % (s, err[-200:]))
    lv.ws.close()

    v = Web(wport)
    check(v.login("viewer", "userpw") == 303, "a user with only the live permission logs in")
    lv = Live(v.ws("/live"))
    lv.play([{"id": 0, "camera": 0}])
    lv.run(3, until=lambda l: l.tiles.get(0))
    check(not lv.tiles.get(0, {}).get("frags"), "without the remote permission no screen over /live")
    lv.ws.close()
    rc, out = rtsp_status("rtsp://viewer:userpw@127.0.0.1:%d/ch0" % rport)
    check(rc != 0 and "403" in out, "without the remote permission no screen over RTSP either: 403 (%s)" % out)
    # The viewer's first login rewrote the users file (its password kept
    # for RTSP), which ends every session: root logs in again.
    check(w.login("root", "testpw") == 303, "root logs in again")

    # rtsp_server.auth counts as soon as it is saved, either way.
    st, d = w.api("PUT", "/config/rtsp_server", {"port": rport, "auth": False})
    check(st == 200, "RTSP logins switched off (%s %s)" % (st, d))
    check(wait_for(lambda: "failed: 403" in rtsp_status("rtsp://127.0.0.1:%d/ch0" % rport)[1], 10),
          "RTSP logins off: no one has the screen, 403")
    st, d = w.api("PUT", "/config/rtsp_server", {"port": rport, "auth": True})
    check(wait_for(lambda: "failed: 401" in rtsp_status("rtsp://127.0.0.1:%d/ch0" % rport)[1], 10),
          "RTSP logins on again: 401 without one")

    # A viewer of the screen's stream is told when it stops (here: a size
    # the platform refuses), not left on its last picture.
    lv = Live(w.ws("/live"))
    lv.play([{"id": 0, "camera": 0, "stream": "main"}])
    lv.run(8, until=lambda l: len(l.tiles.get(0, {}).get("frags", [])) >= 3)
    st, d = w.api("PUT", "/config/zero_channel", {"stream": True, "size": "1280x720", "fps": 10})
    check(st == 200, "a larger size saved (%s %s)" % (st, d))
    lv.run(5, until=lambda l: any(m.get("type") == "error" for m in l.tiles.get(0, {}).get("msgs", [])))
    err = next((m for m in lv.tiles.get(0, {}).get("msgs", []) if m.get("type") == "error"), None)
    check(len(lv.tiles.get(0, {}).get("frags", [])) >= 3 and err is not None,
          "/live camera 0: the stream stopping is told to its viewer (%s)" % err)
    lv.ws.close()
    d = wait_for(lambda: (lambda r: r[1] if r[1] and r[1].get("state") == "failed" else None)(
        w.api("GET", "/system/zero_stream")), 10)
    check(d is not None and "640x360" in d.get("why", ""), "a size the platform does not take: failed, why (%s)" % d)

    st, d = w.api("PUT", "/config/zero_channel", {"stream": False, "size": "auto"})
    d = wait_for(lambda: (lambda r: r[1] if r[1] and r[1].get("state") == "off" else None)(
        w.api("GET", "/system/zero_stream")), 10)
    check(d is not None, "switched off: off")
    rc, out = rtsp_status("rtsp://root:testpw@127.0.0.1:%d/ch0" % rport)
    check(rc != 0 and "404" in out, "rtsp /ch0 gone (%s)" % out)


def run_mjpeg(tmp, wport, rport):
    w = Web(wport)
    check(w.login("root", "testpw") == 303, "root logs in to the web interface")
    st, d = w.api("PUT", "/config/zero_channel", {"stream": True, "size": "320x176", "fps": 10, "codec": "h264"})
    check(st == 200, "switched on, H.264 asked for (%s %s)" % (st, d))
    d = wait_for(lambda: (lambda r: r[1] if r[1] and r[1].get("state") == "running" and r[1].get("frames", 0) > 5
                          else None)(w.api("GET", "/system/zero_stream")), 15)
    check(d is not None and d["width"] == 320 and d["height"] == 176 and d["codec"] == "mjpeg",
          "running at 320x176 as MJPEG, what the platform makes (%s)" % d)
    rc, out = rtsp_status("rtsp://root:testpw@127.0.0.1:%d/ch0" % rport)
    check(rc == 0 and out == "mjpeg,320,176", "rtsp /ch0: ffprobe sees MJPEG 320x176 (%s)" % out)
    frame = tmp + "/ch0.gray"
    r = subprocess.run(["ffmpeg", "-v", "error", "-rtsp_transport", "tcp", "-i", "rtsp://root:testpw@127.0.0.1:%d/ch0" % rport,
                        "-frames:v", "3", "-f", "rawvideo", "-pix_fmt", "gray", "-y", frame],
                       capture_output=True, text=True, timeout=30)
    ok = r.returncode == 0 and os.path.getsize(frame) == 3 * 320 * 176
    if ok:
        with open(frame, "rb") as f:
            y = f.read()[-320 * 176:]
        row = y[88 * 320:89 * 320]
        band = [x for x in range(320) if row[x] > 200]
        ok = 1 <= len(band) <= 24 and min(row) < 48
    check(ok, "rtsp /ch0 (RTP/JPEG) decodes, the platform's picture in it (%s)"
          % (r.stderr.strip()[-200:] or "band %s" % (band if ok else "")))
    lv = Live(w.ws("/live"))
    lv.play([{"id": 0, "camera": 0, "stream": "main"}])
    lv.run(4, until=lambda l: any(m.get("type") == "error" for m in l.tiles.get(0, {}).get("msgs", [])))
    err = next((m for m in lv.tiles.get(0, {}).get("msgs", []) if m.get("type") == "error"), None)
    check(err is not None and "MJPEG" in err.get("message", "") and not lv.tiles.get(0, {}).get("frags"),
          "/live camera 0: MJPEG is for RTSP players, the browser is told (%s)" % err)
    lv.ws.close()
    st, d = w.api("PUT", "/config/zero_channel", {"stream": True, "size": "320x180", "fps": 10})
    d = wait_for(lambda: (lambda r: r[1] if r[1] and r[1].get("state") == "failed" else None)(
        w.api("GET", "/system/zero_stream")), 10)
    check(d is not None and "multiple of 16" in d.get("why", ""), "320x180: not in 16s, refused, why (%s)" % d)
    st, d = w.api("PUT", "/config/zero_channel", {"stream": False, "size": "auto"})
    d = wait_for(lambda: (lambda r: r[1] if r[1] and r[1].get("state") == "off" else None)(
        w.api("GET", "/system/zero_stream")), 10)
    check(d is not None, "switched off: off")


def main():
    vigild = sys.argv[1]
    mjpeg = len(sys.argv) > 2 and sys.argv[2] == "mjpeg"
    for tool in ("ffmpeg", "ffprobe", "openssl"):
        if not shutil.which(tool):
            print("skip: no %s" % tool)
            return 77
    pw = subprocess.run(["openssl", "passwd", "-6", "testpw"], capture_output=True, text=True).stdout.strip()
    upw = subprocess.run(["openssl", "passwd", "-6", "userpw"], capture_output=True, text=True).stdout.strip()
    tmp = tempfile.mkdtemp(prefix="vigil-zero-", dir=os.getcwd())
    wport, rport = free_port(), free_port()
    with open(tmp + "/shadow", "w") as f:
        f.write("root:%s:19000:0:99999:7:::\n" % pw)
    with open(tmp + "/users.yaml", "w") as f:
        f.write("groups:\n  - name: viewer\n    live: true\nusers:\n"
                "  - name: viewer\n    group: viewer\n    password: \"%s\"\n" % upw)
    os.chmod(tmp + "/users.yaml", 0o600)
    cfg = tmp + "/vigil.yaml"
    with open(cfg, "w") as f:
        f.write("record:\n  path: \"\"\n"
                "api:\n  listen: \"\"\n  shadow: %s/shadow\n  users: %s/users.yaml\n"
                "web:\n  listen: \"127.0.0.1:%d\"\n"
                "rtsp_server:\n  port: %d\n"
                "onvif_server:\n  enabled: false\nnetip_server:\n  enabled: false\n" % (tmp, tmp, wport, rport))
    log_path = tmp + "/vigild.log"
    log = open(log_path, "w")
    env = dict(os.environ, VIGIL_GENERIC_ZERO="2" if mjpeg else "1")
    vd = subprocess.Popen([vigild, "-f", cfg], stdout=log, stderr=subprocess.STDOUT, env=env)
    try:
        if not wait_for(lambda: "web" in open(log_path).read() or vd.poll() is not None, 10):
            check(False, "vigild starts")
        time.sleep(1)
        (run_mjpeg if mjpeg else run)(tmp, wport, rport)
    except Exception as e:                  # noqa: BLE001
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
        check(rc == 0, "vigild stops cleanly (%s)" % rc)
    if FAILS:
        print("---- vigild log\n" + open(log_path).read()[-6000:])
    print("%d failed" % len(FAILS))
    if not FAILS:
        shutil.rmtree(tmp, ignore_errors=True)
    return 1 if FAILS else 0


if __name__ == "__main__":
    sys.exit(main())
