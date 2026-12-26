#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""End to end: the cameras' sound through vigild.

    audio_test.py VIGILD CLIP

For each codec (G.711A, G.711U at 16 kHz, AAC, Opus): a camera with sound
over RTSP (fake_rtsp.py) and over NETIP (netip_server.py --audio) behind a
vigild A, which serves them on its RTSP server (no login) and NETIP server;
then:
  - the status says the camera's sound (channels[].audio);
  - vigild's RTSP server: ffprobe sees the video and the audio track, over
    TCP and UDP; 4 s of the sound taken with ffmpeg last 4 s at the rate,
    and the G.711 tone is 1 kHz; its first sound and picture are within
    300 ms of each other (the tracks' sender reports line them up);
  - a vigild B taking A's NETIP server hears the same codec;
  - the recordings: each export has the picture and the sound (ffprobe,
    ffmpeg), the MSE init has the sound for AAC and Opus, not G.711;
  - a vigild with -a CH:WAV decodes and resamples that camera's sound
    into a WAV file: 48 kHz stereo, as long as it ran, the 1 kHz tone
    (AAC and Opus when the build has their decoders);
and the failures: an RTSP camera refusing its audio SETUP, one sending
garbage for sound, one with cameras[].audio off: the video plays, the
status says no sound. Skipped (77) without ffprobe.
"""
import json
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import time
import wave

from api_test import HASH, Api, check, failures, free_port, wait_for

HERE = os.path.dirname(os.path.abspath(__file__))


def sofia(password):
    import hashlib
    d = hashlib.md5(password.encode()).digest()
    chars = "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz"
    return "".join(chars[(d[2 * i] + d[2 * i + 1]) % 62] for i in range(8))


def run(cmd, timeout=30):
    try:
        return subprocess.run(cmd, capture_output=True, text=True, timeout=timeout)
    except subprocess.TimeoutExpired:
        return None


def probe(url, transport):
    r = run(["ffprobe", "-v", "error", "-rtsp_transport", transport, "-show_entries",
             "stream=codec_type,codec_name,sample_rate", "-of", "json", url], 20)
    if not r or r.returncode:
        return []
    return json.loads(r.stdout).get("streams", [])


def tone_hz(path):
    """The frequency of a mono 16-bit WAV's tone, by its zero crossings."""
    w = wave.open(path)
    n, rate, ch = w.getnframes(), w.getframerate(), w.getnchannels()
    data = struct.unpack("<%dh" % (n * ch), w.readframes(n))[::ch]
    cross = sum(1 for i in range(1, len(data)) if (data[i - 1] < 0) != (data[i] < 0))
    return cross / 2 / (len(data) / rate) if data else 0


def first_times(url):
    """The pts of the first video and audio packets a client gets."""
    r = run(["ffprobe", "-v", "error", "-rtsp_transport", "tcp", "-read_intervals", "%+3", "-show_entries",
             "packet=stream_index,pts_time", "-show_entries", "stream=index,codec_type", "-of", "json", url], 30)
    if not r or r.returncode:
        return None, None
    doc = json.loads(r.stdout)
    kind = {s["index"]: s["codec_type"] for s in doc.get("streams", [])}
    first = {}
    for p in doc.get("packets", []):
        k = kind.get(p["stream_index"])
        if k and k not in first and p.get("pts_time") not in (None, "N/A"):
            first[k] = float(p["pts_time"])
    return first.get("video"), first.get("audio")


CASES = [  # name, fake_rtsp/netip_server args, status codec, rate, ffprobe codec
    ("pcma", ["--audio", "pcma"], ["--audio", "pcma"], "G.711A", 8000, "pcm_alaw"),
    ("pcmu16", ["--audio", "pcmu", "--rate", "16000"], ["--audio", "pcmu", "--audio-rate", "16000"], "G.711U",
     16000, "pcm_mulaw"),
    ("aac", ["--audio", "aac"], ["--audio", "aac"], "AAC", 16000, "aac"),
    ("opus", ["--audio", "opus"], ["--audio", "opus"], "Opus", 48000, "opus"),
]


def main():
    vigild, clip = sys.argv[1], sys.argv[2]
    if not shutil.which("ffprobe") or not shutil.which("ffmpeg"):
        print("SKIP: no ffprobe/ffmpeg")
        sys.exit(77)
    tmp = tempfile.mkdtemp(prefix="vigil-audio-", dir=os.getcwd())
    procs = []
    try:
        cams = []           # (rtsp url, netip url) per case
        for name, rargs, nargs, _, _, _ in CASES:
            rp, np_ = free_port(), free_port()
            for script, port, args in (("fake_rtsp.py", rp, rargs), ("netip_server.py", np_, nargs)):
                procs.append(subprocess.Popen([sys.executable, os.path.join(HERE, script), clip, "--port", str(port)]
                                              + args + (["--password", "cam"] if script == "netip_server.py" else []),
                                              stdout=open(os.path.join(tmp, "%s-%s.log" % (script, name)), "w"),
                                              stderr=subprocess.STDOUT))
            cams.append(("rtsp://127.0.0.1:%d/live" % rp, "netip://admin:cam@127.0.0.1:%d/" % np_))
        # the failures: refused, garbage, switched off; and one without SRs
        fails = []
        for args in (["--audio-refuse"], ["--audio-garbage", "--audio", "aac"], [], ["--no-sr"]):
            p = free_port()
            procs.append(subprocess.Popen([sys.executable, os.path.join(HERE, "fake_rtsp.py"), clip, "--port", str(p)]
                                          + args, stdout=open(os.path.join(tmp, "fail%d.log" % p), "w"),
                                          stderr=subprocess.STDOUT))
            fails.append("rtsp://127.0.0.1:%d/live" % p)
        time.sleep(1)

        api_port, rtsp_port, netip_port = free_port(), free_port(), free_port()
        with open(os.path.join(tmp, "shadow"), "w") as f:
            f.write("root:%s:19000:0:99999:7:::\n" % HASH)
        users = os.path.join(tmp, "users.yaml")
        with open(users, "w") as f:
            f.write("users:\n  - name: viewer\n    group: user\n    password: \"%s\"\n    netip_password: \"%s\"\n"
                    % (HASH, sofia("secret")))
        os.chmod(users, 0o600)
        cam_yaml = ""
        for r, n in cams:
            cam_yaml += "  - url: %s\n  - url: %s\n" % (json.dumps(r), json.dumps(n))
        cam_yaml += "  - url: %s\n  - url: %s\n  - url: %s\n    audio: \"off\"\n  - url: %s\n" % tuple(
            json.dumps(u) for u in fails)
        cfg = os.path.join(tmp, "a.yaml")
        with open(cfg, "w") as f:
            f.write("cameras:\n" + cam_yaml +
                    "api:\n  listen: \"127.0.0.1:%d\"\n  shadow: \"%s/shadow\"\n  users: \"%s\"\n"
                    "web:\n  enabled: false\nonvif_server:\n  enabled: false\n"
                    "netip_server:\n  port: %d\n"
                    "rtsp_server:\n  port: %d\n  auth: false\n"
                    "record:\n  path: %s/rec\n  allow_rootfs: true\n  chunk_mb: 4\n  pool_mb: 80\n  flush_s: 1\n"
                    % (api_port, tmp, users, netip_port, rtsp_port, tmp))
        os.makedirs(os.path.join(tmp, "rec"), exist_ok=True)
        alog = os.path.join(tmp, "a.log")
        procs.append(subprocess.Popen([vigild, "-f", cfg, "-t", "150"], stdout=open(alog, "w"),
                                      stderr=subprocess.STDOUT))
        if not check(wait_for(lambda: "api: listening" in open(alog).read(), 30), "vigild A serves its API"):
            sys.exit(1)                 # a plain return would count as passed
        api = Api(api_port)

        def chans():
            st, _, doc = api.json("GET", "/api/v1/status")
            return doc["channels"] if st == 200 else []

        n_cams = 2 * len(CASES) + len(fails)
        wait_for(lambda: sum(1 for c in chans() if c.get("live") and (c.get("audio") or c.get("camera", 0) > 2 * len(
            CASES))) >= n_cams, 20)
        ch = chans()
        for i, (name, _, _, codec, rate, ffcodec) in enumerate(CASES):
            for k, proto in enumerate(("rtsp", "netip")):
                c = ch[2 * i + k] if len(ch) > 2 * i + k else {}
                a = c.get("audio") or {}
                check(c.get("live") and a.get("codec") == codec and a.get("rate") == rate,
                      "%s over %s: live with %s %d Hz (%s)" % (name, proto, codec, rate, a))
        base = 2 * len(CASES)
        for k, what in enumerate(("audio SETUP refused", "garbage for sound", "cameras[].audio off")):
            c = ch[base + k] if len(ch) > base + k else {}
            check(c.get("live") and c.get("audio") is None, "%s: the video plays, no sound (%s, %s)" %
                  (what, c.get("live"), c.get("audio")))
        log = open(alog).read()
        check("SETUP: 461" in log, "the refused SETUP is said")
        off_log = open(os.path.join(tmp, "fail%s.log" % fails[2].split(":")[2].split("/")[0])).read()
        check("trackID=1" not in off_log, "audio off: the track is not even set up")

        # vigild's RTSP server: both tracks, the sound itself, A/V together
        for i, (name, _, _, codec, rate, ffcodec) in enumerate(CASES):
            url = "rtsp://127.0.0.1:%d/ch%d/main" % (rtsp_port, 2 * i + 1)
            for tr in ("tcp", "udp"):
                ss = probe(url, tr)
                v = [s for s in ss if s.get("codec_type") == "video"]
                a = [s for s in ss if s.get("codec_type") == "audio"]
                check(v and a and a[0].get("codec_name") == ffcodec and int(a[0].get("sample_rate", 0)) == rate,
                      "RTSP server, %s over %s: video and %s %d Hz (%s)" % (name, tr, ffcodec, rate, ss))
            wav = os.path.join(tmp, "%s.wav" % name)
            r = run(["ffmpeg", "-v", "error", "-y", "-rtsp_transport", "tcp", "-i", url, "-map", "0:a", "-t", "4",
                     "-ac", "1", wav], 30)
            ok = r is not None and r.returncode == 0 and os.path.exists(wav)
            if ok:
                w = wave.open(wav)
                dur = w.getnframes() / w.getframerate()
                check(abs(dur - 4) < 0.1 and w.getframerate() == rate,
                      "%s: 4 s of sound at %d Hz taken (%.2f s at %d)" % (name, rate, dur, w.getframerate()))
                hz = tone_hz(wav)
                check(abs(hz - 1000) < 50, "%s: the camera's 1 kHz tone (%.0f Hz)" % (name, hz))
            else:
                check(False, "%s: ffmpeg took the sound (%s)" % (name, r.stderr if r else "timed out"))
            vt, at = first_times(url)
            check(vt is not None and at is not None and abs(vt - at) < 0.3,
                  "%s: first picture and sound within 300 ms (%s, %s)" % (name, vt, at))
        vt, at = first_times("rtsp://127.0.0.1:%d/ch%d/main" % (rtsp_port, base + 4))
        check(vt is not None and at is not None and abs(vt - at) < 0.3,
              "a camera without sender reports, by arrival: within 300 ms (%s, %s)" % (vt, at))

        check(wait_for(lambda: "malformed packets" in open(alog).read(), 10), "the garbage is said")

        # the recordings: picture and sound in each export; MSE leaves G.711 out
        t_now = time.time()
        for i, (name, _, _, codec, rate, ffcodec) in enumerate(CASES):
            for k in range(2):
                cam = 2 * i + 1 + k
                st, h, body = api.call("GET", "/api/v1/record/export.mp4?camera=%d&from=%.3f&to=%.3f"
                                       % (cam, t_now - 14, t_now - 4))
                out = os.path.join(tmp, "rec-%d.mp4" % cam)
                open(out, "wb").write(body if st == 200 else b"")
                r = run(["ffprobe", "-v", "error", "-show_entries", "stream=codec_type,codec_name,sample_rate,duration",
                         "-of", "json", out], 20)
                ss = json.loads(r.stdout).get("streams", []) if r and r.returncode == 0 else []
                a = [x for x in ss if x.get("codec_type") == "audio"]
                v = [x for x in ss if x.get("codec_type") == "video"]
                ad = float(a[0].get("duration", 0)) if a else 0
                d = run(["ffmpeg", "-v", "error", "-i", out, "-f", "null", "-"], 30)
                check(st == 200 and v and a and a[0].get("codec_name") == ffcodec and int(a[0].get("sample_rate", 0)) ==
                      rate and ad > 7 and d is not None and not d.stderr.strip(),
                      "%s (CAM%d) recorded with its sound: %s, %.1f s of %s, decodes cleanly"
                      % (name, cam, h.get("X-Vigil-Codecs"), ad, ffcodec))
            st, h, _ = api.call("GET", "/api/v1/record/init?camera=%d&at=%.3f" % (2 * i + 1, t_now - 10))
            mse = codec in ("AAC", "Opus")
            check(st == 200 and h.get("X-Vigil-Audio") == ("included" if mse else "left out") and
                  ("," in h.get("X-Vigil-Codecs", "")) == mse,
                  "%s: the MSE init %s the sound (%s, %s)" % (name, "has" if mse else "leaves out",
                                                            h.get("X-Vigil-Audio"), h.get("X-Vigil-Codecs")))

        # vigild B over A's NETIP server
        bport = free_port()
        bcfg = os.path.join(tmp, "b.yaml")
        with open(bcfg, "w") as f:
            f.write("cameras:\n" + "".join("  - url: \"netip://viewer:secret@127.0.0.1:%d/?ch=%d\"\n" %
                                           (netip_port, 2 * i) for i in range(len(CASES))) +
                    "api:\n  listen: \"127.0.0.1:%d\"\n  shadow: \"%s/shadow\"\n  users: \"%s/b-users.yaml\"\n"
                    "web:\n  enabled: false\nonvif_server:\n  enabled: false\nnetip_server:\n  enabled: false\n"
                    "rtsp_server:\n  enabled: false\n" % (bport, tmp, tmp))
        blog = os.path.join(tmp, "b.log")
        procs.append(subprocess.Popen([vigild, "-f", bcfg, "-t", "60"], stdout=open(blog, "w"),
                                      stderr=subprocess.STDOUT))
        if check(wait_for(lambda: "api: listening" in open(blog).read(), 10), "vigild B serves its API"):
            bapi = Api(bport)

            def bchans():
                st, _, doc = bapi.json("GET", "/api/v1/status")
                return doc["channels"] if st == 200 else []
            wait_for(lambda: sum(1 for c in bchans() if c.get("audio")) >= len(CASES), 20)
            bc = bchans()
            for i, (name, _, _, codec, rate, _) in enumerate(CASES):
                a = (bc[i] if len(bc) > i else {}).get("audio") or {}
                check(a.get("codec") == codec and a.get("rate") == rate,
                      "%s through vigild's NETIP server: %s %d Hz (%s)" % (name, codec, rate, a))
        # decoding and resampling to a WAV file, one camera each
        for i, (name, _, _, codec, rate, _) in enumerate(CASES):
            wav = os.path.join(tmp, "out-%s.wav" % name)
            clog = os.path.join(tmp, "c-%s.log" % name)
            ccfg = os.path.join(tmp, "c.yaml")
            with open(ccfg, "w") as f:
                f.write("api:\n  listen: \"\"\nweb:\n  enabled: false\nonvif_server:\n  enabled: false\n"
                        "netip_server:\n  enabled: false\nrtsp_server:\n  enabled: false\n")
            t0 = time.time()
            r = run([vigild, "-f", ccfg, "-t", "5", "-o", "none", "-a", "1:" + wav, "-c", cams[i][0]], 30)
            ran = time.time() - t0
            open(clog, "w").write((r.stdout + r.stderr) if r else "timed out")
            text = open(clog).read()
            if codec in ("AAC", "Opus") and ("%s (" % codec) not in text.split("decoders:")[-1].split("\n")[0]:
                print("skip: no %s decoder in this build" % codec)
                continue
            ok = os.path.exists(wav)
            w = wave.open(wav) if ok else None
            dur = w.getnframes() / w.getframerate() if w else 0
            check(w and w.getframerate() == 48000 and w.getnchannels() == 2 and 3.5 < dur < ran + 0.2,
                  "%s decoded to a WAV: 48 kHz stereo, %.2f s of a %.1f s run" % (name, dur, ran))
            if w:
                hz = tone_hz(wav)
                check(abs(hz - 1000) < 20, "%s decoded: the 1 kHz tone (%.0f Hz)" % (name, hz))
            check("playing" in text, "%s: the log says it plays" % name)
    finally:
        for p in procs:
            p.terminate()
        for p in procs:
            try:
                p.wait(10)
            except subprocess.TimeoutExpired:
                p.kill()
        if not failures:
            shutil.rmtree(tmp, ignore_errors=True)
        else:
            print("kept", tmp)
    sys.exit(1 if failures else 0)


if __name__ == "__main__":
    main()
