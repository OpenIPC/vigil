#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""vbackup_test.py VIGILD DATA_DIR [SECONDS]

Video backups end to end (docs/api.md, "Backup"): two fake NETIP cameras
recorded into the store for about a minute and a half (SECONDS, 90 by
default), CAM1 gone for a while in the middle (a gap) and a motion event;
then backups through the API into a directory standing for a USB stick:
both cameras over the whole range with the gap kept, one file per span,
the gap removed, only around the event, and files cut at 1 MiB. Every
file is checked with ffprobe: it decodes, starts at its range's start
(the edit list), lasts its range, and holds the frames recorded in it;
the 1 MiB parts are under the limit, follow each other, and hold the
same frames as the whole. A backup is cancelled half way: no part file
is left.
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


def check(cond, what):
    global FAILS
    print("%s %s" % ("ok  " if cond else "FAIL", what), flush=True)
    if not cond:
        FAILS += 1
    return cond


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
            raw = e.read()
            try:
                return e.code, json.loads(raw) if raw else None
            except ValueError:
                return e.code, None
        except OSError:
            return 0, None


def wait_for(fn, secs, step=0.3):
    end = time.time() + secs
    while time.time() < end:
        v = fn()
        if v:
            return v
        time.sleep(step)
    return fn()


def probe(path):
    """frames, duration, start, codec; and whether it decodes cleanly."""
    r = subprocess.run(["ffprobe", "-v", "error", "-count_frames", "-select_streams", "v:0", "-show_entries",
                        "stream=codec_name,nb_read_frames,start_time:format=duration", "-of", "json", path],
                       capture_output=True, text=True)
    try:
        p = json.loads(r.stdout)
    except ValueError:
        p = {}
    s = (p.get("streams") or [{}])[0]
    e = subprocess.run(["ffmpeg", "-v", "error", "-i", path, "-fps_mode", "passthrough", "-f", "null", "-"],
                       capture_output=True, text=True).stderr
    errs = "\n".join(line for line in e.splitlines()
                     if "non monotonically increasing dts" not in line and "Last message repeated" not in line)
    return {"frames": int(s.get("nb_read_frames", 0) or 0), "duration": float(p.get("format", {}).get("duration", 0)),
            "start": float(s.get("start_time", 0) or 0), "codec": s.get("codec_name"), "errors": errs.strip()}


def main():
    vigild, data = sys.argv[1], sys.argv[2]
    secs = int(sys.argv[3]) if len(sys.argv) > 3 else 90
    here = os.path.dirname(os.path.abspath(__file__))
    if not shutil.which("ffprobe") or not shutil.which("ffmpeg"):
        print("skip: no ffprobe / ffmpeg")
        return 77
    # In the build tree: recordings need a disk, allow_rootfs the root filesystem.
    tmp = tempfile.mkdtemp(prefix="vigil-bak-", dir=os.getcwd())
    procs = []
    try:
        return run(vigild, data, secs, here, tmp, procs)
    finally:
        for p in procs:
            if p.poll() is None:
                p.kill()
                p.wait()
        if FAILS == 0 and not os.environ.get("KEEP"):
            link = os.path.join(tmp, "usb")
            if os.path.islink(link):
                shutil.rmtree(os.readlink(link), ignore_errors=True)
            shutil.rmtree(tmp, ignore_errors=True)
        else:
            print("kept", tmp)


def run_job(api, body, secs=60):
    st, j = api.json("POST", "/api/v1/backup/jobs", body)
    if not check(st == 202 and j and j["id"] > 0, "queued: %s (%s %s)" % (body.get("gaps", "keep"), st, j)):
        return None

    def ended():
        st, d = api.json("GET", "/api/v1/backup/jobs/%d" % j["id"])
        return d if st == 200 and d["state"] not in ("queued", "running") else None
    return wait_for(ended, secs, 0.2)


def run(vigild, data, secs, here, tmp, procs):
    api_port, c1, c2 = free_port(), free_port(), free_port()
    rec, usb = os.path.join(tmp, "rec"), os.path.join(tmp, "usb")
    if len(usb) > 100:
        # The API takes a destination directory of at most 120 characters,
        # and the files' paths in it: a build tree deep down backs up to a
        # short directory at the top of its own filesystem instead (a disk,
        # as the build tree is), removed with the test's.
        mnt = tmp
        while not os.path.ismount(mnt):
            mnt = os.path.dirname(mnt)
        if len(mnt) < 70 and os.access(mnt, os.W_OK):
            usb = tempfile.mkdtemp(prefix="vigil-bak-usb-", dir=mnt)
            os.symlink(usb, os.path.join(tmp, "usb"))
        else:
            os.mkdir(usb)
    else:
        os.mkdir(usb)
    cfg = os.path.join(tmp, "vigil.yaml")
    with open(cfg, "w") as f:
        f.write("cameras:\n"
                "  - url: \"netip://admin:@127.0.0.1:%d/\"\n    name: Front gate\n"
                "  - url: \"netip://admin:@127.0.0.1:%d/\"\n    name: Yard\n"
                "record:\n  path: %s\n  allow_rootfs: true\n  chunk_mb: 4\n  pool_mb: 96\n  flush_s: 1\n"
                "api:\n  listen: \"127.0.0.1:%d\"\n  auth: false\n"
                "web:\n  enabled: false\nrtsp_server:\n  enabled: false\nonvif_server:\n  enabled: false\n"
                "netip_server:\n  enabled: false\n" % (c1, c2, json.dumps(rec), api_port))

    def camera(port, clip):
        p = subprocess.Popen([sys.executable, os.path.join(here, "netip_server.py"), os.path.join(data, clip),
                              "--port", str(port)], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        procs.append(p)
        return p

    cam1 = camera(c1, "testsrc_640x360.h264")
    camera(c2, "majestic_1080p.h265")
    log = open(os.path.join(tmp, "vigild.log"), "w")
    procs.append(subprocess.Popen([vigild, "-f", cfg], stdout=log, stderr=subprocess.STDOUT))
    api = Api(api_port)
    t_start = time.time()

    def recording(n):
        def f():
            st, d = api.json("GET", "/api/v1/status")
            return st == 200 and sum(1 for c in d["channels"][:n] if c["recording"]) == n
        return f
    if not check(wait_for(recording(2), 25), "both cameras recording"):
        return 1
    time.sleep(max(0, t_start + secs * 0.35 - time.time()))
    cam1.kill()
    cam1.wait()
    t_gap = time.time()
    time.sleep(12)
    cam1 = camera(c1, "testsrc_640x360.h264")
    check(wait_for(recording(2), 25), "CAM1 back")
    time.sleep(4)
    st, _ = api.json("POST", "/api/v1/channels/1/events", {"events": ["motion"]})
    t_motion = time.time()
    check(st == 200, "a motion event for CAM1")
    time.sleep(max(0, t_start + secs - time.time()))
    t_end = time.time() - 3                     # flushed by now
    frm, to = t_start - 30, t_end

    st, s = api.json("GET", "/api/v1/backup/search?cameras=1,2&from=%.3f&to=%.3f" % (frm, to))
    spans = s["spans"] if st == 200 else []
    print("  spans:", [(x["camera"], round(x["from"] - t_start, 1), round(x["to"] - t_start, 1), x["bytes"])
                       for x in spans])
    c1s = [x for x in spans if x["camera"] == 1]
    check(len(c1s) == 2 and len([x for x in spans if x["camera"] == 2]) == 1 and all(x["bytes"] > 0 for x in spans),
          "search: CAM1 in two spans around its gap, CAM2 in one, with sizes")
    check(all(x.get("kind") == "continuous" for x in spans), "search: each a continuous segment")
    check(c1s and t_gap - 6 < c1s[0]["to"] <= t_gap + 1, "CAM1's first span ends at the gap")
    st, s = api.json("GET", "/api/v1/backup/search?cameras=1&events=motion&from=%.3f&to=%.3f" % (frm, to))
    ev = s["spans"] if st == 200 else []
    check(len(ev) == 1 and ev[0]["events"] == ["motion"] and ev[0]["from"] <= t_motion - 4,
          "search, events: one window around the motion (%s)" % ev)
    recorded = {cam: sum(x["to"] - x["from"] for x in spans if x["camera"] == cam) for cam in (1, 2)}

    def files_of(job):
        return [f for f in job["files"] if f["state"] == "done"]

    def check_file(f, what, fps=25):
        path = os.path.join(usb, "vigil-backup", f["name"])
        p = probe(path)
        rng = f["to"] - f["from"]
        print("  %s: %s, %d frames, %.2f s from %.3f, range %.2f s, %d bytes" %
              (what, f["name"], p["frames"], p["duration"], p["start"], rng, os.path.getsize(path)))
        check(os.path.getsize(path) == f["bytes"] and not p["errors"], "%s: decodes without errors %s" %
              (what, p["errors"][:200]))
        return p

    # ---- the whole range: a file a segment (record.block); CAM1's gap
    # (its camera away) ends one, so CAM1 has two, CAM2 one
    job = run_job(api, {"cameras": [1, 2], "from": frm, "to": to, "dest": usb})
    if job:
        fs = files_of(job)
        check(job["state"] == "done" and len(fs) == 3 and job["files_done"] == 3 and
              len([f for f in fs if f["camera"] == 1]) == 2,
              "keep: done, 3 files, CAM1's two (%s: %s)" % (job["state"], job["message"]))
        names = [f["name"] for f in fs]
        check(any(n.startswith("CAM1_Front-gate_") for n in names) and any(n.startswith("CAM2_Yard_") for n in names),
              "named CAM<n>_<name>_<start>-<end>.mp4: %s" % names)
        for f in fs:
            p = check_file(f, "keep CAM%d" % f["camera"])
            rng = f["to"] - f["from"]
            check(p["codec"] == ("h264" if f["camera"] == 1 else "hevc"), "keep CAM%d: %s" % (f["camera"], p["codec"]))
            # the edit list starts the picture at the span's start; gaps on the clock
            check(-4.5 <= p["start"] <= 0.1 and abs(p["duration"] + p["start"] - rng) < 4.5,
                  "keep CAM%d: lasts its range (%.2f of %.2f s)" % (f["camera"], p["duration"], rng))
        keep_frames = {}
        for f in fs:
            keep_frames[f["camera"]] = keep_frames.get(f["camera"], 0) + \
                probe(os.path.join(usb, "vigil-backup", f["name"]))["frames"]
        for cam, n in keep_frames.items():
            check(abs(n / 25.0 - recorded[cam]) < 5, "keep CAM%d: %d frames for %.1f s recorded" % (cam, n, recorded[cam]))
    else:
        keep_frames = {}

    # ---- one file per span
    job = run_job(api, {"cameras": [1], "from": frm, "to": to, "dest": usb, "gaps": "split"})
    if job:
        fs = files_of(job)
        check(job["state"] == "done" and len(fs) == 2, "split: CAM1's two spans, two files (%d)" % len(fs))
        for f in fs:
            p = check_file(f, "split")
            check(abs(p["duration"] + p["start"] - (f["to"] - f["from"])) < 4.5, "split: the span's length")

    # ---- the gap removed
    job = run_job(api, {"cameras": [1], "from": frm, "to": to, "dest": usb, "gaps": "remove"})
    if job:
        fs = files_of(job)
        ps = [check_file(f, "remove") for f in fs]
        dur, frames = sum(p["duration"] for p in ps), sum(p["frames"] for p in ps)
        check(len(fs) == 2 and abs(dur - recorded[1]) < 5 and abs(frames - keep_frames.get(1, 0)) < 3,
              "remove: a file a segment, the same frames: %.1f s for %.1f s recorded" % (dur, recorded[1]))

    # ---- only around the event
    job = run_job(api, {"cameras": [1], "from": frm, "to": to, "dest": usb, "events": ["motion"], "pre": 5,
                        "post": 10})
    if job:
        fs = files_of(job)
        p = check_file(fs[0], "event") if fs else {"duration": 0, "start": 0}
        check(len(fs) == 1 and 12 < p["duration"] + p["start"] < 30 and fs[0]["from"] <= t_motion - 4,
              "event: one clip from before the motion to after it (%.1f s)" % p["duration"])

    # ---- files cut at 1 MiB: under it, one after the other, the same frames
    job = run_job(api, {"cameras": [2], "from": frm, "to": to, "dest": usb, "split_mb": 1}, 90)
    if job:
        fs = files_of(job)
        sizes = [f["bytes"] for f in fs]
        check(job["state"] == "done" and len(fs) >= 3 and max(sizes) <= 1 << 20,
              "split_mb 1: %d parts, the largest %d bytes" % (len(fs), max(sizes) if sizes else 0))
        frames = 0
        follow = all(abs(a["to"] - b["from"]) < 0.002 for a, b in zip(fs, fs[1:]))
        for f in fs:
            p = check_file(f, "part")
            frames += p["frames"]
            check(-0.05 <= p["start"] <= 0.05 or f is fs[0], "part: starts at its first frame (%.3f)" % p["start"])
        check(follow, "the parts follow each other: %s" % [(round(f["from"] - t_start, 2), round(f["to"] - t_start, 2))
                                                           for f in fs])
        check(abs(frames - keep_frames.get(2, 0)) <= 2, "the parts hold the frames of the whole: %d and %d" %
              (frames, keep_frames.get(2, 0)))

    # ---- a time-lapse: one file of keyframes
    q = "camera=1&from=%.3f&to=%.3f&speed=1" % (frm, to)
    st, tl = api.json("GET", "/api/v1/backup/timelapse?" + q)
    job = run_job(api, {"cameras": [1], "from": frm, "to": to, "dest": usb, "timelapse": {"speed": 1}})
    if check(st == 200 and job and job["state"] == "done" and job["files_done"] == 1, "time-lapse: %s" % (job or st)):
        f = files_of(job)[0]
        p = probe(os.path.join(usb, "vigil-backup", f["name"]))
        check(f["name"].endswith("_timelapse.mp4") and p["frames"] == tl["frames"] and not p["errors"] and
              abs(p["duration"] - tl["length"]) < 0.3, "time-lapse: %s plays, as told before (%s, %s)" % (f["name"], p, tl))
    st, _ = api.json("DELETE", "/api/v1/backup/jobs/%d" % job["id"]) if job else (0, None)

    codes = [api.json("POST", "/api/v1/backup/jobs", {"cameras": [1], "from": frm, "to": to, "dest": usb, "timelapse": x})[0]
             for x in (60, "60", {}, {"speed": -1}, {"length": 0})]
    check(codes == [400] * 5, "time-lapse: bad ones refused, no copy instead (%s)" % codes)

    # ---- cancelled half way: the file under way goes
    st, j = api.json("POST", "/api/v1/backup/jobs", {"cameras": [1, 2], "from": frm, "to": to, "dest": usb,
                                                     "gaps": "split", "split_mb": 1})
    st, j = api.json("DELETE", "/api/v1/backup/jobs/%d" % j["id"]) if st == 202 else (st, None)

    def gone():
        st_, jj = api.json("GET", "/api/v1/backup/jobs/%d" % j["id"])
        left = [n for n in os.listdir(os.path.join(usb, "vigil-backup")) if n.endswith(".part")]
        return jj and jj["state"] == "cancelled" and not left
    if j:
        wait_for(gone, 10)              # the worker stops between writes: not at a fixed 1 s
    st, j = api.json("GET", "/api/v1/backup/jobs/%d" % j["id"]) if j else (0, None)
    parts = [n for n in os.listdir(os.path.join(usb, "vigil-backup")) if n.endswith(".part")]
    check(j and j["state"] == "cancelled" and not parts, "cancelled: %s, no part file left (%s)" %
          (j and j["state"], parts))
    st, d = api.json("GET", "/api/v1/backup/jobs")
    check(st == 200 and len(d["jobs"]) == 6 and d["jobs"][0]["id"] > d["jobs"][-1]["id"], "the jobs, newest first")
    st, d = api.json("DELETE", "/api/v1/backup/jobs/%d" % d["jobs"][-1]["id"])
    check(st == 200 and d["state"] == "forgotten", "an ended job forgotten")
    print("%d failure(s)" % FAILS)
    return 1 if FAILS else 0


if __name__ == "__main__":
    sys.exit(main())
