#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Keyframe requests end to end (src/core/key_req.c, docs/architecture.md).

    keyframe_test.py VIGILD CLIP [--measure]

A NETIP camera (netip_server.py) with a long GOP that starts its streams
mid-GOP, behind a vigild whose NETIP server is on:
  - answer: vigild asks for a keyframe of each stream as it connects
    (1562 with the channel and the stream in the header) and has it at
    once, so a client of vigild's own NETIP server claiming the
    sub-stream gets its first I-frame at once too, not at the camera's
    next one; the client's own 1562 is answered Ret 100 and passed on to
    the camera;
  - ignore: a camera that never answers is asked KEY_IGNORED_N times a
    stream and then left alone, said once, and its video goes on;
  - refuse: a camera that answers Ret 101 is asked once a stream.
An RTSP camera (fake_rtsp.py) joined mid-GOP: asked with RTCP PLI or FIR
when its SDP offers them, else ONVIF's SetSynchronizationPoint of its
profile (fake_onvif_snap.py, which never makes the keyframe: three
requests, then none); in Media2 when Media does not take the call; the
profile whose stream URI is the path played.
The recorder's plates (recdet.h): a camera read for plates is looked at on
its sub-stream (the fake engine's vehicle), and its main stream's
keyframes, asked for, are what its plates are read from.
--measure prints the time from a client's start to its first I-frame, with
the camera answering and ignoring (the latter is how vigild behaved before
it asked).
"""
import base64
import json
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import time
import urllib.request

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from netip_srv_test import HASH, Conn, check, failures, monitor_req, sofia  # noqa: E402
from test_ports import free_port  # noqa: E402

GOP = 750                       # 30 s at 25 fps: over the sub-stream's 1 MiB GOP cache
IGNORED_N = 3                   # key_req.h


def start(vigild, clip, tmp, mode, procs, gop=GOP):
    cam, port, api_port = free_port(), free_port(), free_port()
    srv_log = os.path.join(tmp, "cam-%s.log" % mode)
    procs.append(subprocess.Popen([sys.executable, os.path.join(HERE, "netip_server.py"), clip, "--port", str(cam),
                                   "--password", "cam", "--gop", str(gop), "--mid-gop", "--iframe-req", mode],
                                  stdout=open(srv_log, "w"), stderr=subprocess.STDOUT))
    with open(os.path.join(tmp, "shadow"), "w") as f:
        f.write("root:%s:19000:0:99999:7:::\n" % HASH)
    users = os.path.join(tmp, "users.yaml")
    with open(users, "w") as f:
        f.write("users:\n  - name: viewer\n    group: user\n    password: \"%s\"\n    netip_password: \"%s\"\n"
                % (HASH, sofia("secret")))
    os.chmod(users, 0o600)
    cfg = os.path.join(tmp, "%s.yaml" % mode)
    with open(cfg, "w") as f:
        f.write("cameras:\n  - url: \"netip://admin:cam@127.0.0.1:%d/\"\n"
                "api:\n  listen: \"127.0.0.1:%d\"\n  shadow: \"%s/shadow\"\n  users: \"%s\"\n"
                "web:\n  enabled: false\nnetip_server:\n  port: %d\n" % (cam, api_port, tmp, users, port))
    log = os.path.join(tmp, "vigild-%s.log" % mode)
    procs.append(subprocess.Popen([vigild, "-f", cfg, "-t", "120"], stdout=open(log, "w"),
                                  stderr=subprocess.STDOUT))
    end = time.time() + 10
    while time.time() < end:
        try:
            Conn(port).close()
            break
        except OSError:
            time.sleep(0.2)
    return port, log, srv_log


def wait_for(path, pattern, secs, kinds=1):
    """What the pattern finds once it has `kinds` different first groups (both streams), or at the end."""
    m, end = [], time.time() + secs
    while time.time() < end:
        with open(path) as f:
            m = re.findall(pattern, f.read())
        if len({x[0] if isinstance(x, tuple) else x for x in m}) >= kinds:
            return m
        time.sleep(0.1)
    return m


def first_iframe(port, stream, secs):
    """A client of vigild's NETIP server: seconds from its Start to its first I-frame (None: none)."""
    m = Conn(port)
    rid, r = m.login("viewer", "secret")
    if r.get("Ret") != 100:
        return None, m
    m.reply(1413, monitor_req(m.session, "Claim", 0, stream))
    t0 = time.monotonic()
    m.send(1410, monitor_req(m.session, "Start", 0, stream))
    m.s.settimeout(secs)
    end = time.time() + secs
    try:
        while time.time() < end:
            rid, data, _ = m.msg()
            if rid == 1412 and len(data) >= 4 and struct.unpack(">I", data[:4])[0] == 0x1FC:
                return time.monotonic() - t0, m
    except OSError:
        pass
    return None, m


def case_answer(vigild, clip, tmp, procs, measure):
    port, log, srv = start(vigild, clip, tmp, "answer", procs)
    got = wait_for(log, r"CAM1( sub)?: keyframe (\d+) ms after asking \(NETIP OPForceIframe\)", 8, 2)
    asked = wait_for(srv, r"keyframe asked ch0 stream (\d)", 1, 2)
    check(len({g[0] for g in got}) == 2 and all(int(g[1]) < 1000 for g in got) and set(asked) == {"0", "1"},
          "connected mid-GOP: both streams asked (1562, channel and stream in the header), keyframes in %s ms"
          % [g[1] for g in got])
    time.sleep(1.5)                             # the requests' second has passed
    t, m = first_iframe(port, "Extra1", 10)
    check(t is not None and t < 2, "a client of the sub-stream: first I-frame in %s s, not up to the camera's %d s "
          "GOP" % (None if t is None else "%.2f" % t, GOP // 25))
    if measure:
        print("measure: answer: client's first I-frame %.3f s after its Start" % t if t else "measure: none")
    m.close()
    time.sleep(1.1)
    c = Conn(port)
    c.login("viewer", "secret")
    n0 = len(wait_for(srv, r"keyframe asked ch0 stream 1", 0.1))
    c.s.sendall(struct.pack("<BB2xIIBBHI", 0xFF, 0, c.session, 1, 0, 1, 1562, 2) + b"\n\0")
    rid, data, _ = c.msg()
    check(rid == 1563 and b'"Ret":100' in data.replace(b" ", b""), "a client's own 1562: 1563 Ret 100 (%s)" % data)
    end, n1 = time.time() + 3, n0
    while time.time() < end and n1 <= n0:
        n1 = len(wait_for(srv, r"keyframe asked ch0 stream 1", 0.1))
        time.sleep(0.1)
    check(n1 > n0, "... passed on to the camera, its sub-stream")
    c.close()


def case_ignore(vigild, clip, tmp, procs, measure):
    gop = GOP if measure else 250
    port, log, srv = start(vigild, clip, tmp, "ignore", procs, gop)
    said = wait_for(log, r"CAM1( sub)? 127\.0\.0\.1: no keyframe came for 3 requests in a row", 10, 2)
    time.sleep(3)
    with open(srv) as f:
        text = f.read()
    n = [text.count("keyframe asked ch0 stream %d" % s) for s in (0, 1)]
    check(len(set(said)) == 2 and n == [IGNORED_N, IGNORED_N],
          "a camera that ignores them: %s requests a stream, then left alone, said once a stream" % n)
    with open(log) as f:
        text = f.read()
    check("keyframe" not in text.replace("no keyframe came", ""), "... and nothing else said of keyframes")
    if measure:
        t, m = first_iframe(port, "Extra1", GOP // 25 + 5)
        print("measure: ignore: client's first I-frame %s s after its Start" % (None if t is None else "%.3f" % t))
        m.close()


def case_refuse(vigild, clip, tmp, procs, measure):
    port, log, srv = start(vigild, clip, tmp, "refuse", procs, 100)
    # a refusal may be "not now" (XM's Ret -1): asked again a second on,
    # and left alone after IGNORED_N in a row
    said = wait_for(log, r"it does not take keyframe requests \(OPForceIframe Ret 101, %d in a row\)" % IGNORED_N, 8)
    time.sleep(4)
    with open(srv) as f:
        text = f.read()
    n = [text.count("keyframe asked ch0 stream %d" % s) for s in (0, 1)]
    check(said and n == [IGNORED_N, IGNORED_N], "a camera that refuses: asked %d times a stream (%s), said" %
          (IGNORED_N, n))


def rtsp_cam(vigild, clip, tmp, procs, mode, fake_args, onvif=False, onvif_args=()):
    cam, api_port = free_port(), free_port()
    srv = os.path.join(tmp, "rtsp-%s.log" % mode)
    procs.append(subprocess.Popen([sys.executable, os.path.join(HERE, "fake_rtsp.py"), clip, "--port", str(cam),
                                   "--audio", "none", "--mid-gop", "--gop", "250"] + fake_args,
                                  stdout=open(srv, "w"), stderr=subprocess.STDOUT))
    extra = ""
    onvif_log = os.path.join(tmp, "onvif-%s.log" % mode)
    if onvif:
        op = free_port()
        procs.append(subprocess.Popen([sys.executable, os.path.join(HERE, "fake_onvif_snap.py"), "--port", str(op),
                                       "--user", "admin", "--password", "cam"] + list(onvif_args),
                                      stdout=open(onvif_log, "w"), stderr=subprocess.STDOUT))
        extra = "    onvif_port: %d\n    onvif_path: /onvif/device_service\n" % op
    cfg = os.path.join(tmp, "%s.yaml" % mode)
    with open(cfg, "w") as f:
        f.write("cameras:\n  - protocol: rtsp\n    host: 127.0.0.1\n    port: %d\n    path: /live\n"
                "    user: admin\n    password: cam\n%s"
                "api:\n  listen: \"127.0.0.1:%d\"\n  auth: false\nrecord:\n  path: \"\"\n"
                "web:\n  enabled: false\nnetip_server:\n  enabled: false\nonvif_server:\n  enabled: false\n"
                "rtsp_server:\n  enabled: false\n" % (cam, extra, api_port))
    log = os.path.join(tmp, "vigild-%s.log" % mode)
    time.sleep(0.5)
    procs.append(subprocess.Popen([vigild, "-f", cfg, "-t", "60"], stdout=open(log, "w"), stderr=subprocess.STDOUT))
    return log, srv, onvif_log


def case_rtsp_pli(vigild, clip, tmp, procs, measure):
    for fb in ("pli", "fir"):
        log, srv, _ = rtsp_cam(vigild, clip, tmp, procs, "rtsp-" + fb, ["--rtcp-fb", fb])
        got = wait_for(log, r"CAM1: keyframe (\d+) ms after asking \(RTCP %s\)" % fb.upper(), 8)
        check(got and int(got[0]) < 1000 and wait_for(srv, "fake_rtsp: %s" % fb.upper(), 1),
              "RTSP joined mid-GOP, the SDP offering %s: asked over RTCP, keyframe in %s ms" % (fb.upper(), got))


def case_rtsp_onvif(vigild, clip, tmp, procs, measure):
    log, srv, onvif = rtsp_cam(vigild, clip, tmp, procs, "rtsp-onvif", [], onvif=True)
    said = wait_for(log, r"CAM1 127\.0\.0\.1: no keyframe came for 3 requests in a row \(ONVIF "
                         r"SetSynchronizationPoint\)", 12)
    asked = wait_for(onvif, r"SetSynchronizationPoint (\S+)", 1)
    check(asked and set(asked) == {"Profile_main"} and len(asked) == IGNORED_N and said,
          "RTSP without RTCP feedback: ONVIF SetSynchronizationPoint of its main profile (%s); the fake's "
          "never comes: left alone after %d" % (asked, IGNORED_N))
    with open(srv) as f:
        check("PLI" not in f.read(), "... and no RTCP feedback the SDP does not offer")


def case_rtsp_onvif_media2(vigild, clip, tmp, procs, measure):
    log, _, onvif = rtsp_cam(vigild, clip, tmp, procs, "rtsp-media2", [], onvif=True, onvif_args=["--media2-sync"])
    said = wait_for(log, r"CAM1 127\.0\.0\.1: no keyframe came for 3 requests in a row", 15)
    asked = wait_for(onvif, r"SetSynchronizationPoint (\S+) \(media2\)", 1)
    with open(onvif) as f:
        media1 = f.read().count("/onvif/media_service SetSynchronizationPoint")
    check(said and asked == ["Profile_main"] * IGNORED_N and media1 == 1,
          "a camera whose Media lists the profiles but takes SetSynchronizationPoint only in Media2: Media "
          "tried once (%d), then Media2 (%s)" % (media1, asked))


def case_rtsp_onvif_uri(vigild, clip, tmp, procs, measure):
    # The camera's main slot set to its second stream's path: the profile
    # whose GetStreamUri is that path is asked, not the slot's.
    log, _, onvif = rtsp_cam(vigild, clip, tmp, procs, "rtsp-uri", [], onvif=True,
                             onvif_args=["--uri", "Profile_main=/main", "--uri", "Profile_sub=/live"])
    said = wait_for(log, r"CAM1 127\.0\.0\.1: no keyframe came for 3 requests in a row", 15)
    asked = wait_for(onvif, r"SetSynchronizationPoint (\S+)", 1)
    check(said and asked == ["Profile_sub"] * IGNORED_N,
          "the stream played is the camera's second: its profile asked, by its stream URI (%s)" % asked)


def case_plates(vigild, clip, tmp, procs, measure):
    """The recorder's plates from the main stream's keyframes (recdet.h):
    a camera read for plates is looked at on its sub-stream, and when a
    look has a vehicle due (the fake engine's, VIGIL_FAKE_DETECT) the
    camera is asked for a keyframe of its main stream, which is read."""
    data = os.path.dirname(os.path.abspath(clip))
    cam, api_port = free_port(), free_port()
    srv_log = os.path.join(tmp, "cam-plates.log")
    procs.append(subprocess.Popen([sys.executable, os.path.join(HERE, "netip_server.py"),
                                   os.path.join(data, "majestic_1080p.h265"), "--port", str(cam), "--password", "cam",
                                   "--sub-file", clip, "--gop", "250", "--iframe-req", "answer"],
                                  stdout=open(srv_log, "w"), stderr=subprocess.STDOUT))
    with open(os.path.join(tmp, "shadow"), "w") as f:
        f.write("root:%s:19000:0:99999:7:::\n" % HASH)
    cfg = os.path.join(tmp, "plates.yaml")
    with open(cfg, "w") as f:
        f.write("cameras:\n  - url: \"netip://admin:cam@127.0.0.1:%d/\"\n    rec_detect: normal\n"
                "alarm_rules:\n  - source: rec_plate\n    camera: 0\n    enabled: true\n"
                "api:\n  listen: \"127.0.0.1:%d\"\n  shadow: \"%s/shadow\"\nweb:\n  enabled: false\n"
                "record:\n  path: %s/disk\n  allow_rootfs: true\n  chunk_mb: 4\n  pool_mb: 16\n  images_pct: 5\n"
                % (cam, api_port, tmp, tmp))
    os.makedirs(os.path.join(tmp, "disk"), exist_ok=True)
    t_from = int(time.time()) - 5
    log = os.path.join(tmp, "vigild-plates.log")
    procs.append(subprocess.Popen([vigild, "-f", cfg, "-t", "120"], stdout=open(log, "w"), stderr=subprocess.STDOUT,
                                  env=dict(os.environ, VIGIL_FAKE_DETECT="vehicle,plate")))
    got = wait_for(log, r"CAM1: plate A123BC77 \(recorder, RU", 20)
    check(bool(got), "a plate read from a keyframe of the main stream")
    asked = wait_for(srv_log, r"keyframe asked ch0 stream 0", 1)
    check(len(asked) >= 1, "the camera asked for a keyframe of its main stream (%d times)" % len(asked))

    def recorder():
        req = urllib.request.Request("http://127.0.0.1:%d/api/v1/ai/recorder" % api_port)
        req.add_header("Authorization", "Basic " + base64.b64encode(b"root:secret").decode())
        with urllib.request.urlopen(req, timeout=5) as r:
            return json.load(r)["channels"][0]
    time.sleep(7)                               # another "vehicle": asked again, a second apart at most once
    c = recorder()
    check(c.get("looking") and c.get("plates") and c.get("plate_keys", 0) >= 2 and c.get("plate_key_wait_ms", 9999) < 1500
          and "plate_keys_unused" in c,
          "looked at, plates read from %s keyframes, %s ms after asking on average" %
          (c.get("plate_keys"), c.get("plate_key_wait_ms")))
    asked = wait_for(srv_log, r"keyframe asked ch0 stream (\d)", 1)
    # one at most: the sub-stream's ask as it connects mid-GOP (case_answer)
    check(asked.count("1") <= 1, "the sub-stream is the one decoded: not asked for keyframes for plates (%d)"
          % asked.count("1"))
    # the recorder's own detections come without pictures: the camera's
    # picture now, kept as theirs, so event lists show one as they do for
    # a camera's own detection
    def images(kind):
        req = urllib.request.Request("http://127.0.0.1:%d/api/v1/ai/images?kind=%s&from=%d&to=%d"
                                     % (api_port, kind, t_from, int(time.time()) + 5))
        req.add_header("Authorization", "Basic " + base64.b64encode(b"root:secret").decode())
        try:
            with urllib.request.urlopen(req, timeout=5) as r:
                return json.load(r)
        except Exception:
            return {}
    end = time.time() + 20
    while time.time() < end and not images("plate").get("total"):
        time.sleep(1)
    pl = images("plate")
    pi = (pl.get("images") or [{}])[0]
    check(pl.get("total", 0) >= 1 and pi.get("plate") == "A123BC77" and pi.get("detect") == "recorder" and
          (pi.get("pictures") or {}).get("full", {}).get("bytes", 0) > 1000,
          "the recorder's plate kept with a picture, its text with it (%s)" % pi)
    if measure:
        print("measure: plates: %s" % c)


def main():
    vigild, clip = sys.argv[1:3]
    measure = "--measure" in sys.argv
    for case in (case_answer, case_ignore, case_refuse, case_rtsp_pli, case_rtsp_onvif, case_rtsp_onvif_media2,
                 case_rtsp_onvif_uri, case_plates):
        tmp = tempfile.mkdtemp(prefix="vigil-key-", dir=os.getcwd())
        procs = []
        n = len(failures)
        try:
            case(vigild, clip, tmp, procs, measure)
        finally:
            for p in procs:
                p.terminate()
            for p in procs:
                try:
                    p.wait(5)
                except subprocess.TimeoutExpired:
                    p.kill()
        if len(failures) > n:
            for name in sorted(os.listdir(tmp)):
                if name.endswith(".log"):
                    print("---- %s\n%s" % (name, open(os.path.join(tmp, name)).read()))
        shutil.rmtree(tmp, ignore_errors=True)
    if failures:
        print("FAIL: %d check(s)" % len(failures))
        sys.exit(1)
    print("PASS")


if __name__ == "__main__":
    main()
