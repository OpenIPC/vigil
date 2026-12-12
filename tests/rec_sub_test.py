#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""rec_sub_test.py VIGILD DATA_DIR [SECONDS]

Sub-stream recording end to end (docs/recording.md, "Sub-streams"): two
fake NETIP cameras, CAM1 an H.265 main stream with an H.264 sub-stream
recorded too (cameras[].record_sub), CAM2 its main stream only; a pool of
six 4 MiB chunks, half of it the sub-streams' (record.sub_share), small
enough for the ring to go round in SECONDS (90 by default). Then: the
channel status of both streams, record/status per stream, the sub-stream
kept longer than the main one, the read API with stream=sub (days, spans,
init, fragments, export, checked with ffprobe), a SIGKILL with both of
CAM1's streams open (both recovered), record_sub switched off through the
configuration API without a restart, DELETE stream=sub, and a clean stop
that leaves every chunk closed and playable.
"""
import json
import os
import shutil
import signal
import subprocess
import sys
import tempfile
import time

from rec_test import Api, check, decode_errors, ffprobe, free_port, wait_for
import rec_test


def main():
    vigild, data = sys.argv[1], sys.argv[2]
    secs = int(sys.argv[3]) if len(sys.argv) > 3 else 90
    here = os.path.dirname(os.path.abspath(__file__))
    if not shutil.which("ffprobe"):
        print("skip: no ffprobe")
        return 77
    tmp = tempfile.mkdtemp(prefix="vigil-recsub-", dir=os.getcwd())
    procs = []
    try:
        return run(vigild, data, secs, here, tmp, procs)
    finally:
        for p in procs:
            if p.poll() is None:
                p.kill()
                p.wait()
        if rec_test.FAILS == 0 and not os.environ.get("KEEP"):
            shutil.rmtree(tmp, ignore_errors=True)
        else:
            print("kept", tmp)


def ffprobe_audio(path):
    r = subprocess.run(["ffprobe", "-v", "error", "-select_streams", "a:0", "-show_entries", "stream=codec_name",
                        "-of", "json", path], capture_output=True, text=True)
    try:
        return (json.loads(r.stdout).get("streams") or [{}])[0]
    except ValueError:
        return {}


def camera_yaml(port, name, sub):
    return ("  - url: \"netip://admin:@127.0.0.1:%d/\"\n    name: %s\n    record_sub: \"%s\"\n" %
            (port, name, "on" if sub else "off"))


def run(vigild, data, secs, here, tmp, procs):
    api_port, c1, c2 = free_port(), free_port(), free_port()
    rec = os.path.join(tmp, "rec")
    cfg = os.path.join(tmp, "vigil.yaml")
    with open(cfg, "w") as f:
        f.write("cameras:\n" + camera_yaml(c1, "Gate", True) + camera_yaml(c2, "Yard", False) +
                "record:\n  path: %s\n  allow_rootfs: true\n  chunk_mb: 4\n  pool_mb: 24\n  flush_s: 1\n"
                "  sub_share: 50\n"
                "api:\n  listen: \"127.0.0.1:%d\"\n  auth: false\n"
                "web:\n  enabled: false\nrtsp_server:\n  enabled: false\nonvif_server:\n  enabled: false\n"
                "netip_server:\n  enabled: false\ndisplay:\n  video_aspect: fit\n" % (json.dumps(rec), api_port))

    def camera(port, clip, fps, sub=None, sub_fps=25):
        # CAM1 with sound (AAC) on both of its streams, as XM cameras send it
        cmd = [sys.executable, os.path.join(here, "netip_server.py"), os.path.join(data, clip), "--port", str(port),
               "--fps", str(fps)] + (["--audio", "aac"] if sub else [])
        if sub:
            cmd += ["--sub-file", os.path.join(data, sub), "--sub-fps", str(sub_fps)]
        p = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        procs.append(p)
        return p

    log = open(os.path.join(tmp, "vigild.log"), "a")

    def start_vigild():
        p = subprocess.Popen([vigild, "-f", cfg], stdout=log, stderr=subprocess.STDOUT)
        procs.append(p)
        return p

    # CAM1: an H.265 main stream at ~1.7 Mbit/s, an H.264 sub-stream at a
    # tenth of it; CAM2 the H.264 clip as both (~1.6 Mbit/s), its
    # sub-stream not recorded: 24 MiB go round in about a minute.
    cams = [camera(c1, "majestic_1080p.h265", 100, "testsrc_704x576.h264", 10),
            camera(c2, "testsrc_640x360.h264", 100)]
    time.sleep(0.5)
    t_start = time.time()
    v = start_vigild()
    api = Api(api_port)

    def channels():
        st, d = api.json("GET", "/api/v1/status")
        return d["channels"] if st == 200 else []

    def both_recording():
        ch = channels()
        return len(ch) >= 2 and ch[0]["recording"] and ch[0].get("sub_recording") and ch[1]["recording"]
    check(wait_for(both_recording, 25), "CAM1 records both streams, CAM2 its main one")
    ch = channels()
    check(ch and ch[0].get("sub_rec_state") == "recording" and not ch[1].get("sub_recording") and
          ch[1].get("sub_rec_state") == "off", "status: CAM1 sub %s, CAM2 sub not asked for (%s)" %
          (ch[0].get("sub_rec_state") if ch else "?", ch[1].get("sub_rec_state") if len(ch) > 1 else "?"))

    time.sleep(max(0, t_start + secs * 0.8 - time.time()))
    t_now = time.time()
    st, s = api.json("GET", "/api/v1/record/status")
    check(st == 200 and s.get("sub_share") == 50 and s["pool"]["free"] == 0, "record/status: the pool full, "
          "sub_share 50 (%s)" % (s or {}).get("pool"))
    streams = (s or {}).get("streams", {})
    print("  streams:", json.dumps(streams))
    check(streams.get("main", {}).get("chunks", 0) >= 2 and streams.get("sub", {}).get("chunks", 0) >= 1 and
          streams["sub"].get("write_kbps", 0) > 0, "record/status: both stream kinds have chunks and a rate")
    cams_st = {c["camera"]: c for c in (s or {}).get("cameras", [])}
    c1s = cams_st.get(1, {})
    print("  CAM1: main from -%.0f s, sub from -%.0f s" % (t_now - c1s.get("oldest", t_now),
                                                          t_now - c1s.get("sub", {}).get("oldest", t_now)))
    check("sub" in c1s and "sub" not in cams_st.get(2, {"sub": 1}), "record/status: CAM1 has a sub-stream, CAM2 not")
    check(c1s.get("oldest", 0) > t_start + 10, "the ring went round: CAM1's main stream from %.0f s after the start" %
          (c1s.get("oldest", 0) - t_start))
    check(c1s.get("sub", {}).get("oldest", t_now) < c1s.get("oldest", 0) - 10,
          "the sub-stream is kept longer: from %.0f s, the main from %.0f s" %
          (c1s.get("sub", {}).get("oldest", 0) - t_start, c1s.get("oldest", 0) - t_start))

    lt = time.localtime(t_start)
    st, d = api.json("GET", "/api/v1/record/days?camera=1&stream=sub&month=%04d-%02d" % (lt.tm_year, lt.tm_mon))
    check(st == 200 and d["stream"] == "sub" and lt.tm_mday in d["days"], "days stream=sub: today (%s)" % d)
    st, d = api.json("GET", "/api/v1/record/days?camera=2&stream=sub&month=%04d-%02d" % (lt.tm_year, lt.tm_mon))
    check(st == 200 and d["days"] == [], "days stream=sub: none for CAM2")
    st, sp = api.json("GET", "/api/v1/record/spans?camera=1&stream=sub&from=%.3f&to=%.3f" % (t_start - 60, t_now + 60))
    spans = sp["spans"] if st == 200 else []
    check(len(spans) == 1 and spans[0]["from"] < t_start + 10 and spans[0]["to"] > t_now - 6,
          "spans stream=sub: one, from the start (%s)" % [(round(x["from"] - t_start), round(x["to"] - t_start))
                                                          for x in spans])
    st, _ = api.json("GET", "/api/v1/record/spans?camera=1&stream=extra&from=1&to=2")
    check(st == 400, "stream=extra: 400")

    # the MSE pieces of the sub-stream: H.264 for a browser without H.265
    at = spans[0]["from"] + 5 if spans else t_start + 5
    st, h, init = api.call("GET", "/api/v1/record/init?camera=1&stream=sub&at=%.3f" % at)
    codecs = h.get("X-Vigil-Codecs", "")
    check(st == 200 and init[4:8] == b"ftyp" and codecs.startswith("avc1."), "init stream=sub: %s" % codecs)
    # the web's player fits the 704x576 sub-stream at the camera's shape, its
    # main stream's (1920x1080), as the recorder's player does
    check(h.get("X-Vigil-Aspect") == "fit" and h.get("X-Vigil-Shape") == "16:9",
          "init stream=sub: fit at the main stream's shape (%s %s)" % (h.get("X-Vigil-Aspect"), h.get("X-Vigil-Shape")))
    # ... also inside the latest main fragment, which no later one follows
    st, h, _ = api.call("GET", "/api/v1/record/init?camera=1&stream=sub&at=%.3f" % (t_now - 4))
    check(st == 200 and h.get("X-Vigil-Shape") == "16:9",
          "init stream=sub near the end: the main stream's shape (%s %s)" % (st, h.get("X-Vigil-Shape")))
    st, h, frag = api.call("GET", "/api/v1/record/fragments?camera=1&stream=sub&from=%.3f&count=4" % at)
    mse = os.path.join(tmp, "mse_sub.mp4")
    with open(mse, "wb") as f:
        f.write(init + frag)
    p = ffprobe(mse, "stream=codec_name,width,nb_read_frames")
    s0 = (p.get("streams") or [{}])[0]
    check(st == 200 and s0.get("codec_name") == "h264" and s0.get("width") == 704 and not decode_errors(mse),
          "fragments stream=sub: %s frames of H.264 704 wide" % s0.get("nb_read_frames"))
    st, h, _ = api.call("GET", "/api/v1/record/init?camera=1&at=%.3f" % (t_now - 5))
    check(st == 200 and h.get("X-Vigil-Codecs", "").startswith("hvc1."), "and the main stream is H.265 (%s)" %
          h.get("X-Vigil-Codecs"))

    # an export of the sub-stream, from the host
    frm, to = (spans[0]["from"] + 3, spans[0]["to"] - 2) if spans else (t_start, t_now)
    st, h, body = api.call("GET", "/api/v1/record/export.mp4?camera=1&stream=sub&from=%.3f&to=%.3f" % (frm, to))
    out = os.path.join(tmp, "sub.mp4")
    with open(out, "wb") as f:
        f.write(body)
    p = ffprobe(out, "stream=codec_name,width,height,nb_read_frames:format=duration")
    s0 = (p.get("streams") or [{}])[0]
    dur = float(p.get("format", {}).get("duration", 0))
    frames = int(s0.get("nb_read_frames", 0))
    errs = decode_errors(out)
    print("  sub export: %d bytes, %s %sx%s, %d frames, %.1f s of %.1f" % (len(body), s0.get("codec_name"),
          s0.get("width"), s0.get("height"), frames, dur, to - frm))
    check(st == 200 and "CAM1_sub_" in h.get("Content-Disposition", "") and s0.get("codec_name") == "h264" and
          s0.get("width") == 704 and not errs, "export stream=sub: H.264, CAM1_sub_..., decodes %s" % errs[:200])
    pa = ffprobe_audio(out)
    check(pa.get("codec_name") == "aac", "export stream=sub: the sub-stream's sound as its second track (%s)" %
          pa.get("codec_name"))
    check(abs(dur - (to - frm)) < 4.5 and abs(frames / 10.0 - (to - frm)) < 5,
          "export stream=sub: lasts the range (%.1f s, %d frames at 10 fps)" % (dur, frames))
    st, _ = api.json("GET", "/api/v1/record/export.mp4?camera=2&stream=sub&from=%.3f&to=%.3f" % (frm, to))
    check(st == 404, "export of CAM2's sub-stream, not recorded: 404")
    st, s = api.json("GET", "/api/v1/record/status")
    c1s = {c["camera"]: c for c in (s or {}).get("cameras", [])}.get(1, {})
    check(st == 200 and "dropped" in c1s and "dropped" in c1s.get("sub", {}) and
          "dropped" in s.get("streams", {}).get("sub", {}) and isinstance(s.get("log"), list) and
          any("pool" in x["text"] for x in s["log"]),
          "record/status: drops per stream (%s main, %s sub) and the store's own last lines (%d)" %
          (c1s.get("dropped"), c1s.get("sub", {}).get("dropped"), len(s.get("log", []))))

    # ---- killed with both of CAM1's streams open
    v.send_signal(signal.SIGKILL)
    v.wait()
    t_kill = time.time()
    for c in cams:
        c.kill()
        c.wait()
    time.sleep(1)
    log.flush()
    pos = os.path.getsize(os.path.join(tmp, "vigild.log"))
    v = start_vigild()

    def ready():
        st, d = api.json("GET", "/api/v1/record/status")
        return st == 200 and d["state"] == "ready"
    check(wait_for(ready, 15, 0.1), "after SIGKILL: started again, the pool ready")
    text = open(os.path.join(tmp, "vigild.log")).read()[pos:]
    recovered = [line for line in text.splitlines() if "recovered:" in line]
    check(len(recovered) == 3, "three open chunks recovered, CAM1's two among them: %s" %
          [line.split("rec: ")[-1] for line in recovered])
    for stream in ("main", "sub"):
        st, sp = api.json("GET", "/api/v1/record/spans?camera=1&stream=%s&from=%.3f&to=%.3f" %
                          (stream, t_kill - 60, t_kill + 5))
        spans = sp["spans"] if st == 200 else []
        check(spans and t_kill - 6 < spans[-1]["to"] <= t_kill + 0.5,
              "CAM1 %s: only the unflushed tail lost at the kill (%.1f s)" %
              (stream, t_kill - spans[-1]["to"] if spans else -1))
    st, h, body = api.call("GET", "/api/v1/record/export.mp4?camera=1&stream=sub&from=%.3f&to=%.3f" %
                           (t_kill - 20, t_kill + 5))
    out2 = os.path.join(tmp, "sub_kill.mp4")
    with open(out2, "wb") as f:
        f.write(body)
    check(st == 200 and not decode_errors(out2), "the recovered sub-stream chunk exports and plays")

    cams = [camera(c1, "majestic_1080p.h265", 100, "testsrc_704x576.h264", 10),
            camera(c2, "testsrc_640x360.h264", 100)]
    check(wait_for(both_recording, 25), "recording both again")
    time.sleep(8)                       # enough of the sub-stream for rec_check's 50 frames

    # ---- record_sub off through the API: no restart, the sub-stream stops
    st, cc = api.json("GET", "/api/v1/config/cameras")
    if st == 200:
        cc[0]["record_sub"] = "off"
    log.flush()
    pos_off = os.path.getsize(os.path.join(tmp, "vigild.log"))
    st, _ = api.json("PUT", "/api/v1/config/cameras", cc)
    t_off = time.time()
    check(st == 200, "PUT cameras with record_sub off: %s" % st)

    def sub_stopped():
        ch = channels()
        return ch and ch[0]["recording"] and not ch[0].get("sub_recording")
    check(wait_for(sub_stopped, 10), "CAM1's sub-stream no longer recorded, its main one still")
    time.sleep(4)
    text = open(os.path.join(tmp, "vigild.log")).read()[pos_off:]
    check("CAM1: sub-stream no longer recorded" in text and ": online" not in text,
          "without reconnecting the camera")
    st, sp = api.json("GET", "/api/v1/record/spans?camera=1&stream=sub&from=%.3f&to=%.3f" % (t_kill, time.time()))
    spans = sp["spans"] if st == 200 else []
    check(spans and abs(spans[-1]["to"] - t_off) < 3, "the sub-stream's span ends there (%.1f s)" %
          (spans[-1]["to"] - t_off if spans else -99))

    # ---- freeing one stream's recordings
    st, d = api.json("DELETE", "/api/v1/record/recordings?camera=1&stream=sub&from=0&to=%.3f" % (time.time() + 60))
    check(st == 200 and d.get("freed", 0) >= 1, "DELETE stream=sub: %s" % d)
    st, s = api.json("GET", "/api/v1/record/status")
    c1s = {c["camera"]: c for c in (s or {}).get("cameras", [])}.get(1, {})
    check(st == 200 and c1s.get("chunks", 0) >= 1 and c1s.get("sub", {}).get("chunks", 0) <= 1,
          "the main stream's chunks stay (%s main, %s sub)" % (c1s.get("chunks"), c1s.get("sub", {}).get("chunks")))
    st, _ = api.json("DELETE", "/api/v1/record/recordings?camera=1&stream=both&from=0&to=1")
    check(st == 400, "DELETE stream=both: 400")

    # ---- a clean stop leaves every chunk closed, playable as it is
    v.send_signal(signal.SIGTERM)
    v.wait(timeout=20)
    r = subprocess.run([sys.executable, os.path.join(here, "rec_check.py"), rec, "--cameras", "2", "--codec", "hevc",
                        "--codec", "h264", "--sub-codec", "h264", "--sub-codec", "-"], capture_output=True, text=True)
    print(r.stdout.strip())
    check(r.returncode == 0 and " open," not in r.stdout, "after SIGTERM: every chunk closed, each decodes")
    print("%d failure(s)" % rec_test.FAILS)
    return 1 if rec_test.FAILS else 0


if __name__ == "__main__":
    sys.exit(main())
