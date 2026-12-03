#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""prepost_test.py VIGILD DATA_DIR

Event recording with pre and post end to end (docs/recording.md, "Pre and
post"): a fake NETIP camera in motion-only hours (record.pre_s 5,
record.post_s 4) with motion reported through the API -- one event, a
second one shortly after the first one's post (one recording), a third
long after (a recording of its own) -- and a second camera recorded
continuously, switched to motion only for a moment and back (one
recording, every frame once). The store has two targets in one group and
a redundant third copying CAM1, and CAM1 records its sub-stream too: the
pre-record buffers go where each stream is routed, and to the copy. Then
the spans and the events through the API, and the exports checked with
ffprobe: where they start, their frames, and that their timeline has no
hole and no frame twice.
"""
import json
import os
import shutil
import socket
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.request
from test_ports import free_port                  # noqa: E402  one registry for parallel ctest

FAILS = 0
PRE, POST = 5, 4


def check(cond, what):
    global FAILS
    print("%s %s" % ("ok  " if cond else "FAIL", what), flush=True)
    if not cond:
        FAILS += 1
    return cond


class Api:
    def __init__(self, port):
        self.base = "http://127.0.0.1:%d" % port

    def call(self, method, path, body=None):
        data = json.dumps(body).encode() if body is not None else None
        req = urllib.request.Request(self.base + path, data=data, method=method)
        if data:
            req.add_header("Content-Type", "application/json")
        try:
            with urllib.request.urlopen(req, timeout=30) as r:
                return r.status, dict(r.headers), r.read()
        except urllib.error.HTTPError as e:
            return e.code, dict(e.headers), e.read()
        except OSError:
            return 0, {}, b""

    def json(self, method, path, body=None):
        st, _, raw = self.call(method, path, body)
        try:
            return st, json.loads(raw) if raw else None
        except ValueError:
            return st, None


def wait_for(fn, secs, step=0.2):
    end = time.time() + secs
    while time.time() < end:
        v = fn()
        if v:
            return v
        time.sleep(step)
    return fn()


def packets(path):
    """The video packets' presentation times, in file order, and ffmpeg's complaints decoding it."""
    r = subprocess.run(["ffprobe", "-v", "error", "-select_streams", "v:0", "-show_entries", "packet=pts_time",
                        "-of", "csv=p=0", path], capture_output=True, text=True)
    pts = [float(x) for x in r.stdout.split() if x.replace(".", "", 1).lstrip("-").isdigit()]
    d = subprocess.run(["ffmpeg", "-v", "error", "-i", path, "-fps_mode", "passthrough", "-f", "null", "-"],
                       capture_output=True, text=True)
    # The null muxer's own complaint about times it rounds to the frame
    # rate (arrival-time stamps a few ms off it): not the file's.
    errs = "\n".join(line for line in d.stderr.splitlines()
                     if "non monotonically increasing dts to muxer" not in line and "Last message repeated" not in line)
    return pts, errs.strip()


def week(letter):
    return {d: letter * 48 for d in ("mon", "tue", "wed", "thu", "fri", "sat", "sun")}


def main():
    vigild, data = sys.argv[1], sys.argv[2]
    here = os.path.dirname(os.path.abspath(__file__))
    if not shutil.which("ffprobe") or not shutil.which("ffmpeg"):
        print("skip: no ffprobe/ffmpeg")
        return 77
    tmp = tempfile.mkdtemp(prefix="vigil-pp-", dir=os.getcwd())
    procs = []
    try:
        return run(vigild, data, here, tmp, procs)
    finally:
        for p in procs:
            if p.poll() is None:
                p.kill()
                p.wait()
        if FAILS == 0 and not os.environ.get("KEEP"):
            shutil.rmtree(tmp, ignore_errors=True)
        else:
            print("kept", tmp)


def run(vigild, data, here, tmp, procs):
    api_port, c1, c2 = free_port(), free_port(), free_port()
    rec = os.path.join(tmp, "rec")
    cfg = os.path.join(tmp, "vigil.yaml")
    targets = "".join("  - id: %s\n    path: %s\n    role: %s\n    group: %s\n" %
                      (i, json.dumps(os.path.join(tmp, "rec-" + i)), "redundant" if i == "r" else "record",
                       "copy" if i == "r" else "main") for i in ("a", "b", "r"))
    m = week("M")
    with open(cfg, "w") as f:
        f.write("cameras:\n"
                "  - url: \"netip://admin:@127.0.0.1:%d/\"\n    name: Gate\n    record_sub: on\n"
                "  - url: \"netip://admin:@127.0.0.1:%d/\"\n    name: Yard\n"
                "record:\n  path: %s\n  allow_rootfs: true\n  chunk_mb: 4\n  pool_mb: 32\n  flush_s: 1\n"
                "  pre_s: %d\n  post_s: %d\n"
                "record_targets:\n%s"
                "record_groups:\n  - name: main\n    cameras: all\n  - name: copy\n    cameras: \"1\"\n"
                "schedule:\n  - camera: 1\n%s"
                "api:\n  listen: \"127.0.0.1:%d\"\n  auth: false\n"
                "web:\n  enabled: false\nrtsp_server:\n  enabled: false\nonvif_server:\n  enabled: false\n"
                "netip_server:\n  enabled: false\n" %
                (c1, c2, json.dumps(rec), PRE, POST, targets, "".join("    %s: \"%s\"\n" % kv for kv in m.items()), api_port))
    for port in (c1, c2):
        procs.append(subprocess.Popen([sys.executable, os.path.join(here, "netip_server.py"),
                                       os.path.join(data, "testsrc_640x360.h264"), "--port", str(port), "--fps", "25"],
                                      stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL))
    log = open(os.path.join(tmp, "vigild.log"), "a")
    procs.append(subprocess.Popen([vigild, "-f", cfg], stdout=log, stderr=subprocess.STDOUT))
    api = Api(api_port)

    def chan(n):
        st, d = api.json("GET", "/api/v1/status")
        return d["channels"][n - 1] if st == 200 and len(d.get("channels", [])) >= n else {}
    check(wait_for(lambda: chan(1).get("rec_state") == "waiting for motion" and chan(2).get("recording"), 25),
          "CAM1 waits for motion, CAM2 records (%s, %s)" % (chan(1).get("rec_state"), chan(2).get("rec_state")))
    time.sleep(PRE + 3)                     # the pre-record buffer full
    st, s = api.json("GET", "/api/v1/record/status")
    pre = (s or {}).get("pre", {})
    check(st == 200 and pre.get("seconds") == PRE and pre.get("bytes", 0) > 0 and pre.get("max", 0) >= 16 << 20,
          "record/status: the pre-record buffer holds %s KiB of %s" % (pre.get("bytes", 0) >> 10, pre.get("max")))

    def motion(state):
        st, _ = api.json("POST", "/api/v1/channels/1/events", {"events": ["motion"], "state": state})
        check(st == 200, "motion %s (%s)" % (state, st))
        return time.time()

    # CAM2: continuous, motion only for 3 s (no event: it stops at its next
    # keyframe and keeps the seconds after), continuous again: one span.
    st, _ = api.json("PUT", "/api/v1/config/schedule", [dict(camera=1, **m), dict(camera=2, **m)])
    check(st == 200, "CAM2 to motion only (%s)" % st)
    t_cm = time.time()
    check(wait_for(lambda: chan(2).get("rec_state") == "waiting for motion", 5), "CAM2 waits for motion")
    # CAM1's first event while CAM2 waits
    ta = motion("start")
    time.sleep(max(0, t_cm + 3 - time.time()))
    st, _ = api.json("PUT", "/api/v1/config/schedule", [dict(camera=1, **m)])
    check(st == 200, "CAM2 back to continuous (%s)" % st)
    t_mc = time.time()
    time.sleep(max(0, ta + 3 - time.time()))
    ta_end = motion("stop")
    # The second within pre_s of the first one's post: one recording.
    time.sleep(POST + 2)
    tb = motion("start")
    time.sleep(2)
    tb_end = motion("stop")
    # The third long after the second one's post: a recording of its own.
    time.sleep(POST + PRE + 8)
    tc = motion("start")
    time.sleep(2)
    tc_end = motion("stop")
    time.sleep(POST + 4)
    t_end = time.time()
    print("  events (s from the first): %s" % [round(x - ta, 1) for x in (ta, ta_end, tb, tb_end, tc, tc_end)])

    st, sp = api.json("GET", "/api/v1/record/spans?camera=1&from=%.3f&to=%.3f" % (ta - 60, t_end + 5))
    spans = sp["spans"] if st == 200 else []
    print("  CAM1 spans:", [(round(s["from"] - ta, 2), round(s["to"] - ta, 2)) for s in spans])
    check(len(spans) == 2, "CAM1: two recordings (%d)" % len(spans))
    if len(spans) == 2:
        a, c = spans
        # From the keyframe pre_s to pre_s + a GOP (1 s) before the event.
        check(PRE - 0.1 <= ta - a["from"] <= PRE + 1.2, "the first starts %.2f s before its event" % (ta - a["from"]))
        # The post after the second event's end, give or take the second it
        # is looked at, to the end of the GOP.
        check(tb_end + POST - 1.2 <= a["to"] <= tb_end + POST + 2.2,
              "the first goes on %.2f s after the second event's end (merged)" % (a["to"] - tb_end))
        check(PRE - 0.1 <= tc - c["from"] <= PRE + 1.2, "the second starts %.2f s before its event" % (tc - c["from"]))
        check(tc_end + POST - 1.2 <= c["to"] <= tc_end + POST + 2.2, "and ends %.2f s after it" % (c["to"] - tc_end))
        evs = [[e["time"] for e in s["events"] if e["type"] == "motion"] for s in spans]
        check(len(evs[0]) == 2 and len(evs[1]) == 1 and all(abs(x - y) < 0.5 for x, y in zip(evs[0] + evs[1], (ta, tb, tc))),
              "the events in their spans: %s" % [[round(x - s["from"], 2) for x in e] for s, e in zip(spans, evs)])
        check(evs[0] and evs[0][0] - a["from"] >= PRE - 0.1 and evs[1] and evs[1][0] - c["from"] >= PRE - 0.1,
              "each recording has pre_s of video before its event")
    # Its segments (record.block): the recording that started again for the
    # second event is a segment of its own, though the span goes on; each
    # recorded for an event.
    st, sg = api.json("GET", "/api/v1/record/segments?camera=1&from=%.3f&to=%.3f" % (ta - 60, t_end + 5))
    segs = sg["segments"] if st == 200 else []
    print("  CAM1 segments:", [(round(s["from"] - ta, 2), round(s["to"] - ta, 2), s["kind"], s["events"]) for s in segs])
    check(len(segs) == 3 and len(spans) == 2 and all(s["kind"] == "event" and "motion" in s["events"] and s["bytes"] > 0
                                                     for s in segs) and
          abs(segs[0]["from"] - spans[0]["from"]) < 0.1 and abs(segs[1]["to"] - spans[0]["to"]) < 0.1 and
          0 <= segs[1]["from"] - segs[0]["to"] < 0.5 and ta_end + POST - 1.2 <= segs[1]["from"] <= tb and
          abs(segs[2]["from"] - spans[1]["from"]) < 0.1,
          "CAM1: three event segments, the second from the second event's recording")
    # Its sub-stream: the same recordings, from its own pre-record buffer.
    st, sp = api.json("GET", "/api/v1/record/spans?camera=1&stream=sub&from=%.3f&to=%.3f" % (ta - 60, t_end + 5))
    subs = sp["spans"] if st == 200 else []
    print("  CAM1 sub spans:", [(round(s["from"] - ta, 2), round(s["to"] - ta, 2)) for s in subs])
    check(len(subs) == 2 and len(spans) == 2 and all(abs(x["from"] - y["from"]) < 1.2 and abs(x["to"] - y["to"]) < 1.2
                                                     for x, y in zip(subs, spans)),
          "CAM1's sub-stream: the same two recordings")
    st, s = api.json("GET", "/api/v1/record/status")
    tg = {t["id"]: t for t in (s or {}).get("targets", [])}
    check(all(tg.get(i, {}).get("state") == "ready" for i in ("a", "b", "r")) and
          tg.get("r", {}).get("used_bytes", 0) > 0,
          "three targets ready, the copy holds CAM1 (%s)" % {i: (t.get("state"), t.get("used_bytes")) for i, t in tg.items()})
    st, ev = api.json("GET", "/api/v1/record/events?camera=1&from=%.3f&to=%.3f" % (ta - 60, t_end + 5))
    check(st == 200 and len(ev["events"]) == 3 and all(e["recorded"] for e in ev["events"]),
          "events: three, each recorded (%s)" % [e.get("recorded") for e in (ev or {}).get("events", [])])

    # The merged recording: every frame once, one timeline.
    if len(spans) == 2:
        out = os.path.join(tmp, "cam1.mp4")
        st, _, body = api.call("GET", "/api/v1/record/export.mp4?camera=1&from=%.3f&to=%.3f" %
                               (spans[0]["from"], spans[0]["to"]))
        with open(out, "wb") as f:
            f.write(body)
        pts, errs = packets(out)
        steps = [b - a for a, b in zip(pts, pts[1:])]
        dur = spans[0]["to"] - spans[0]["from"]
        print("  CAM1 export: %d frames over %.2f s, steps %.3f .. %.3f s" %
              (len(pts), dur, min(steps or [0]), max(steps or [0])))
        check(st == 200 and not errs and steps and min(steps) > 0.01 and max(steps) < 0.2 and
              abs(len(pts) / 25.0 - dur) < 1.5,
              "CAM1's merged recording plays: %d frames for %.1f s, no hole, none twice %s" % (len(pts), dur, errs[:200]))

    # CAM2: one span across continuous, motion only and continuous again.
    st, sp = api.json("GET", "/api/v1/record/spans?camera=2&from=%.3f&to=%.3f" % (t_cm - 30, t_end + 5))
    s2 = sp["spans"] if st == 200 else []
    print("  CAM2 spans:", [(round(s["from"] - t_cm, 2), round(s["to"] - t_cm, 2)) for s in s2])
    check(len(s2) == 1 and s2[0]["from"] < t_cm - 5 and s2[0]["to"] > t_end - 3,
          "CAM2: one recording through C, M (%.1f s) and C" % (t_mc - t_cm))
    # Its segments: recording stopped while it waited, so two, continuous.
    st, sg = api.json("GET", "/api/v1/record/segments?camera=2&from=%.3f&to=%.3f" % (t_cm - 30, t_end + 5))
    g2 = sg["segments"] if st == 200 else []
    print("  CAM2 segments:", [(round(s["from"] - t_cm, 2), round(s["to"] - t_cm, 2), s["kind"]) for s in g2])
    check(len(g2) == 2 and all(s["kind"] == "continuous" for s in g2) and 0 <= g2[1]["from"] - g2[0]["to"] < 0.5 and
          t_cm - 1 <= g2[1]["from"] <= t_mc + 2,
          "CAM2: a segment before it waited and one from its recording again, continuous")
    out = os.path.join(tmp, "cam2.mp4")
    frm, to = t_cm - 5, t_mc + 5
    st, _, body = api.call("GET", "/api/v1/record/export.mp4?camera=2&from=%.3f&to=%.3f" % (frm, to))
    with open(out, "wb") as f:
        f.write(body)
    pts, errs = packets(out)
    steps = [b - a for a, b in zip(pts, pts[1:])]
    print("  CAM2 export: %d frames, steps %.3f .. %.3f s" % (len(pts), min(steps or [0]), max(steps or [0])))
    check(st == 200 and not errs and steps and min(steps) > 0.01 and max(steps) < 0.2,
          "CAM2 across the switches: no hole, no frame twice %s" % errs[:200])
    text = open(os.path.join(tmp, "vigild.log")).read()
    check("CAM1: not recording: waiting for motion" in text, "the log says CAM1 waits for motion")
    print("%d failure(s)" % FAILS)
    return 1 if FAILS else 0


if __name__ == "__main__":
    sys.exit(main())
