#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""capture_test.py VIGILD DATA_DIR

A hybrid DVR's analog inputs end to end, on the generic platform's
made-up board (VIGIL_GENERIC_ANALOG, src/platform/generic/hal_generic.c):
two local inputs, each "encoding" testsrc_640x360.h264 as a board's
encoder would hand its access units over, and a NETIP camera beside them
(the mode 2x720P + 1xIP 1080P). Then: the three channels live together;
the inputs recorded into the pool like a camera, CAM1's sub-stream too
(record_sub), each playing back with ffprobe; the input's snapshot
(/snapshot.jpg: the platform's JPEG, X-Vigil-Source input); video loss on
input 2 (the decoder chip's, faked by VIGIL_GENERIC_SIGNAL) shown as "no
signal" in the channel's status and back; the format the chip detects
(`signal_label`, for the tile's moment) and `signal_seq` moving when it
changes or the signal comes back, not while it stays.
"""
import json
import os
import shutil
import subprocess
import sys
import tempfile
import time

from rec_test import Api, check, decode_errors, ffprobe, free_port, wait_for
import rec_test


def main():
    vigild, data = sys.argv[1], sys.argv[2]
    here = os.path.dirname(os.path.abspath(__file__))
    if not shutil.which("ffprobe"):
        print("skip: no ffprobe")
        return 77
    tmp = tempfile.mkdtemp(prefix="vigil-capture-", dir=os.getcwd())
    procs = []
    try:
        return run(vigild, data, here, tmp, procs)
    finally:
        for p in procs:
            if p.poll() is None:
                p.kill()
                p.wait()
        if rec_test.FAILS == 0 and not os.environ.get("KEEP"):
            shutil.rmtree(tmp, ignore_errors=True)
        else:
            print("kept", tmp)


def run(vigild, data, here, tmp, procs):
    api_port, cam_port = free_port(), free_port()
    rec = os.path.join(tmp, "rec")
    cfg = os.path.join(tmp, "vigil.yaml")
    sig = os.path.join(tmp, "signal")
    with open(sig, "w") as f:
        f.write("11\n\nAHD 1080P25\n")
    with open(cfg, "w") as f:
        f.write("mode:\n  analog: 2\n  analog_format: \"720p\"\n  ip: 1\n  ip_format: \"1080p\"\n"
                "cameras:\n"
                "  - protocol: capture\n    channel: 0\n    name: Gate\n    record_sub: \"on\"\n"
                "  - protocol: capture\n    channel: 1\n    name: Yard\n"
                "  - url: \"netip://admin:@127.0.0.1:%d/\"\n    name: Street\n"
                "record:\n  path: %s\n  allow_rootfs: true\n  chunk_mb: 4\n  pool_mb: 48\n  flush_s: 1\n"
                "api:\n  listen: \"127.0.0.1:%d\"\n  auth: false\n"
                "web:\n  enabled: false\nrtsp_server:\n  enabled: false\nonvif_server:\n  enabled: false\n"
                "netip_server:\n  enabled: false\n" % (cam_port, json.dumps(rec), api_port))
    cam = subprocess.Popen([sys.executable, os.path.join(here, "netip_server.py"),
                            os.path.join(data, "testsrc_640x360.h264"), "--port", str(cam_port), "--fps", "25"],
                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    procs.append(cam)
    env = dict(os.environ, VIGIL_GENERIC_ANALOG="4", VIGIL_GENERIC_SIGNAL=sig,
               VIGIL_GENERIC_CAPTURE=os.path.join(data, "testsrc_640x360.h264"),
               VIGIL_GENERIC_CAPTURE_JPEG=os.path.join(data, "snapshot_640x360.jpg"))
    log = open(os.path.join(tmp, "vigild.log"), "a")
    time.sleep(0.5)
    t_start = time.time()
    v = subprocess.Popen([vigild, "-f", cfg], stdout=log, stderr=subprocess.STDOUT, env=env)
    procs.append(v)
    api = Api(api_port)

    def channels():
        st, d = api.json("GET", "/api/v1/status")
        return d["channels"] if st == 200 else []

    def all_live():
        ch = channels()
        return len(ch) >= 3 and all(c.get("status") == "live" for c in ch[:3])
    check(wait_for(all_live, 25), "the two inputs and the IP camera live together")
    ch = channels()
    for i in range(min(3, len(ch))):
        c = ch[i]
        print("  CAM%d %s: %s %sx%s %s fps, state '%s', kind %s" % (i + 1, c.get("name"), c.get("status"),
              c.get("width"), c.get("height"), c.get("fps"), c.get("state"), c.get("kind")))
    main = (ch[0].get("main") or {}) if ch else {}
    check(main.get("state") == "test input" and ch[0].get("width") == 640 and ch[0].get("kind") == "analog",
          "CAM1: an analog channel, the input's detected format as its main stream's state, 640x360 (%s)" %
          main.get("state"))

    check(ch and ch[0].get("signal") is True and ch[0].get("signal_label") == "test input" and
          ch[1].get("signal_format") == "AHD 1080P25" and ch[1].get("signal_label") == "1080P (AHD)" and
          ch[1].get("signal_seq", 0) > 0 and ch[2].get("signal") is None,
          "the inputs' signal and format, none for the IP camera (%s)" %
          [(c.get("signal"), c.get("signal_label"), c.get("signal_seq")) for c in ch[:3]])
    seq0 = ch[1].get("signal_seq", 0) if len(ch) > 1 else 0

    def recording():
        c = channels()
        return len(c) >= 3 and c[0]["recording"] and c[0].get("sub_recording") and c[1]["recording"] and \
            c[2]["recording"]
    check(wait_for(recording, 20), "recording: CAM1 both streams, CAM2 and the IP camera their main ones")
    ch = channels()
    check(ch and ch[1].get("sub_rec_state") in ("off", "", None) and not ch[1].get("sub_recording"),
          "CAM2's sub-stream not recorded, nor run (%s)" % (ch[1].get("sub_rec_state") if len(ch) > 1 else "-"))

    # ---- the input's snapshot: the platform's JPEG
    st, h, body = api.call("GET", "/api/v1/channels/1/snapshot.jpg")
    check(st == 200 and h.get("Content-Type") == "image/jpeg" and h.get("X-Vigil-Source") == "input" and
          body[:2] == b"\xff\xd8", "snapshot.jpg of CAM1: %d, %s, %d bytes" % (st, h.get("X-Vigil-Source"), len(body)))
    st, h, _ = api.call("GET", "/api/v1/channels/1/snapshot.jpg?source=nvr")
    check(st == 503, "source=nvr: no tile on this platform (%d)" % st)

    # ---- another format on input 2, then video loss, and back
    c = channels()
    check(len(c) > 1 and c[1].get("signal_seq") == seq0, "the same format: the same signal_seq")
    with open(sig, "w") as f:
        f.write("11\n\nTVI 720P30\n")

    def changed():
        c = channels()
        return len(c) > 1 and c[1].get("signal_label") == "720P (TVI)" and c[1].get("signal_seq", 0) > seq0
    check(wait_for(changed, 8), "a new format on input 2: named, signal_seq moved")
    seq1 = channels()[1].get("signal_seq", 0)
    with open(sig, "w") as f:
        f.write("10\n")

    def lost():
        c = channels()
        return len(c) >= 2 and c[1].get("status") == "no_video" and c[1].get("state") == "no signal" and \
            c[1].get("signal") is False and c[1].get("signal_label") == ""
    check(wait_for(lost, 8), "input 2 without a camera: CAM2 'no signal' (%s)" %
          ({k: channels()[1].get(k) for k in ("status", "state")} if len(channels()) > 1 else "-"))
    c = channels()
    check(c and c[0].get("status") == "live", "CAM1 still live")
    with open(sig, "w") as f:
        f.write("11\n\nTVI 720P30\n")

    def back():
        c = channels()
        return len(c) >= 2 and c[1].get("status") == "live" and c[1].get("signal") is True and \
            c[1].get("signal_seq", 0) > seq1
    check(wait_for(back, 8), "a camera back on input 2: CAM2 live again")

    # ---- what was recorded plays
    time.sleep(max(0, t_start + 16 - time.time()))
    t_now = time.time()
    for cam_no, stream in ((1, "main"), (1, "sub"), (2, "main"), (3, "main")):
        st, sp = api.json("GET", "/api/v1/record/spans?camera=%d&stream=%s&from=%.3f&to=%.3f" %
                          (cam_no, stream, t_start - 60, t_now + 60))
        spans = sp["spans"] if st == 200 else []
        if not spans:
            check(False, "CAM%d %s: recorded (%s)" % (cam_no, stream, sp))
            continue
        frm, to = spans[0]["from"] + 1, min(spans[-1]["to"], t_now) - 1
        st, h, body = api.call("GET", "/api/v1/record/export.mp4?camera=%d&stream=%s&from=%.3f&to=%.3f" %
                               (cam_no, stream, frm, to))
        out = os.path.join(tmp, "cam%d_%s.mp4" % (cam_no, stream))
        with open(out, "wb") as f:
            f.write(body)
        p = ffprobe(out, "stream=codec_name,width,height,nb_read_frames:format=duration")
        s0 = (p.get("streams") or [{}])[0]
        errs = decode_errors(out)
        check(st == 200 and s0.get("codec_name") == "h264" and s0.get("width") == 640 and
              int(s0.get("nb_read_frames", 0)) > 50 and not errs,
              "CAM%d %s: %s %sx%s, %s frames over %.0f s, decodes %s" % (cam_no, stream, s0.get("codec_name"),
              s0.get("width"), s0.get("height"), s0.get("nb_read_frames"), to - frm, errs[:200]))

    v.terminate()
    check(v.wait(15) == 0, "a clean stop")
    print("%d failed" % rec_test.FAILS)
    return 1 if rec_test.FAILS else 0


if __name__ == "__main__":
    sys.exit(main())
