#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""End to end: RTMP push and pull (docs/rtmp.md).

    rtmp_test.py VIGILD DATA

ffmpeg plays each RTMP server (-listen 1): it takes one stream pushed to
it and keeps it in an FLV file, or serves one FLV file to one player.
A camera with G.711 and one with H.265 and AAC (fake_rtsp.py), and two
pulled from ffmpeg (rtmp://, H.264 with AAC and H.265), behind one
vigild, which pushes:
  - H.264 with the camera's G.711 as AAC 48 kHz: the 1 kHz tone in it;
  - the same with silence (AAC, nothing heard), and with no sound track;
  - H.265 (Enhanced RTMP) with the camera's AAC as it is (16 kHz);
  - rtmps:// through a TLS front (socat, the test's own CA given
    with VIGIL_TLS_CA) to a plain ffmpeg; and to one whose certificate
    the CA did not sign: refused, the status says why;
  - each pulled camera on, as it came.
The FLV files are probed and decoded (ffprobe, ffmpeg -xerror); the API's
/api/v1/network/rtmp says each push live with its sound, never the key,
and /api/v1/config/rtmp_push shows the key as ***. The pulled cameras are
live with their codec and sound in /api/v1/status. Skipped (77) without
ffmpeg, socat, or a vigild built without TLS or the AAC encoder (said).
"""
import json
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import urllib.parse
import wave

from api_test import HASH, Api, check, failures, free_port, wait_for

HERE = os.path.dirname(os.path.abspath(__file__))
KEY = "s3cr3t-key-1234"
SECONDS = 6
SERVER_S = 25          # each server takes this long a stream: the pushes stay live while the status is read


def run(cmd, timeout=60):
    try:
        return subprocess.run(cmd, capture_output=True, text=True, timeout=timeout)
    except subprocess.TimeoutExpired:
        return None


def probe(path):
    r = run(["ffprobe", "-v", "error", "-show_entries", "stream=codec_type,codec_name,sample_rate,channels",
             "-of", "json", path], 20)
    if not r or r.returncode:
        return {}
    out = {}
    for s in json.loads(r.stdout).get("streams", []):
        out[s["codec_type"]] = s
    return out


def decodes(path):
    r = run(["ffmpeg", "-v", "error", "-xerror", "-i", path, "-f", "null", "-"], 60)
    return r is not None and r.returncode == 0 and not r.stderr.strip()


def max_volume(path):
    r = run(["ffmpeg", "-hide_banner", "-i", path, "-map", "0:a", "-af", "volumedetect", "-f", "null", "-"], 60)
    for line in (r.stderr if r else "").splitlines():
        if "max_volume:" in line:
            return float(line.split("max_volume:")[1].split()[0])
    return None


def tone_hz(path, tmp):
    wav = os.path.join(tmp, "tone.wav")
    r = run(["ffmpeg", "-v", "error", "-y", "-i", path, "-map", "0:a", "-ac", "1", "-ar", "48000", wav], 60)
    if not r or r.returncode:
        return 0
    with wave.open(wav) as w:
        n, rate = w.getnframes(), w.getframerate()
        s = struct.unpack("<%dh" % n, w.readframes(n))
    s = s[rate // 2:]                       # past the encoder's start
    cross = sum(1 for a, b in zip(s, s[1:]) if a < 0 <= b)
    return cross * rate / len(s) if s else 0


def tls_front(port, to, cert, key):
    """rtmps:// for a plain ffmpeg: socat's TLS on `port` (cert, key), the
    bytes to and from 127.0.0.1:`to`."""
    return subprocess.Popen(["socat", "OPENSSL-LISTEN:%d,bind=127.0.0.1,reuseaddr,fork,verify=0,cert=%s,key=%s"
                             % (port, cert, key), "TCP:127.0.0.1:%d" % to],
                            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)


def make_ca(tmp, name):
    ca_key, ca = os.path.join(tmp, name + "-ca.key"), os.path.join(tmp, name + "-ca.pem")
    key, csr, crt = (os.path.join(tmp, name + x) for x in ("-srv.key", "-srv.csr", "-srv.pem"))
    ext = os.path.join(tmp, name + "-ext")
    with open(ext, "w") as f:
        f.write("subjectAltName=DNS:localhost,IP:127.0.0.1\n")
    for cmd in (["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-keyout", ca_key, "-out", ca,
                 "-days", "2", "-subj", "/CN=vigil-test-" + name],
                ["openssl", "req", "-newkey", "rsa:2048", "-nodes", "-keyout", key, "-out", csr, "-subj",
                 "/CN=localhost"],
                ["openssl", "x509", "-req", "-in", csr, "-CA", ca, "-CAkey", ca_key, "-CAcreateserial", "-out",
                 crt, "-days", "2", "-extfile", ext]):
        r = run(cmd, 30)
        if not r or r.returncode:
            return None
    return ca, crt, key


def main():
    if len(sys.argv) < 3:
        print(__doc__)
        return 2
    vigild, data = sys.argv[1], sys.argv[2]
    for tool in ("ffmpeg", "ffprobe", "openssl", "socat"):
        if not shutil.which(tool):
            print("skip: no %s" % tool)
            return 77
    h264 = os.path.join(data, "testsrc_640x360.h264")
    h265 = os.path.join(data, "testsrc_640x360.h265")
    aac = os.path.join(data, "tone_16k.aac")
    tmp = tempfile.mkdtemp(prefix="vigil-rtmp-")
    procs = []
    try:
        good = make_ca(tmp, "good")
        bad = make_ca(tmp, "bad")
        if not good or not bad:
            print("skip: openssl cannot make the test's certificates")
            return 77
        # The pulled streams, as FLV files ffmpeg serves.
        pull264, pull265 = os.path.join(tmp, "pull264.flv"), os.path.join(tmp, "pull265.flv")
        # Made by ffmpeg's encoders, its sound interleaved with the
        # pictures (a raw stream and a sound muxed into FLV are not: its
        # server then holds the first picture back for seconds).
        r1 = run(["ffmpeg", "-v", "error", "-y", "-f", "lavfi", "-i", "testsrc2=size=640x360:rate=25", "-f",
                  "lavfi", "-i", "sine=frequency=1000:sample_rate=16000", "-c:v", "libx264", "-preset",
                  "ultrafast", "-g", "25", "-bf", "0", "-c:a", "aac", "-b:a", "32k", "-ac", "1", "-t", "40", pull264])
        r2 = run(["ffmpeg", "-v", "error", "-y", "-f", "lavfi", "-i", "testsrc2=size=640x360:rate=25", "-c:v",
                  "libx265", "-preset", "ultrafast", "-x265-params", "keyint=25:bframes=0:log-level=error", "-t",
                  "40", pull265])
        if not check(r1 and not r1.returncode and r2 and not r2.returncode, "ffmpeg makes the FLV files to pull"):
            return 1

        cams = []
        for args in ([h264, "--audio", "pcma"], [h265, "--audio", "aac", "--aac", aac]):
            p = free_port()
            procs.append(subprocess.Popen([sys.executable, os.path.join(HERE, "fake_rtsp.py")] + args +
                                          ["--port", str(p)], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL))
            cams.append({"protocol": "rtsp", "host": "127.0.0.1", "port": p, "path": "/live"})
        pulls = []
        for src in (pull264, pull265):
            p = free_port()
            procs.append(subprocess.Popen(["ffmpeg", "-v", "error", "-re", "-i", src, "-c",
                                           "copy", "-f", "flv", "-listen", "1",
                                           "rtmp://127.0.0.1:%d/live/cam" % p],
                                          stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL))
            pulls.append(p)
            cams.append({"protocol": "rtmp", "host": "127.0.0.1", "port": p, "path": "/live/cam"})

        # The servers pushed to: ffmpeg keeping SECONDS of what it gets.
        pushes = [  # name, channel, stream, audio, scheme, expect
            ("g711", 1, "camera", "rtmp"),
            ("silent", 1, "silent", "rtmp"),
            ("mute", 1, "off", "rtmp"),
            ("hevc", 2, "camera", "rtmp"),
            ("tls", 1, "camera", "rtmps"),
            ("untrusted", 1, "silent", "rtmps"),
            ("pulled", 3, "camera", "rtmp"),
        ]
        outs, entries, servers = {}, [], []
        for name, ch, audio, scheme in pushes:
            p = free_port()
            out = os.path.join(tmp, name + ".flv")
            outs[name] = out
            servers.append(subprocess.Popen(["ffmpeg", "-v", "warning", "-listen", "1", "-i",
                                           "rtmp://127.0.0.1:%d/live2/%s" % (p, KEY), "-c", "copy", "-t",
                                           str(SERVER_S), "-y", out],
                                          stdout=subprocess.DEVNULL, stderr=open(out + ".log", "w")))
            procs.append(servers[-1])
            if scheme == "rtmps":
                tp = free_port()
                cert = good if name == "tls" else bad
                procs.append(tls_front(tp, p, cert[1], cert[2]))
                url = "rtmps://localhost:%d/live2" % tp
            else:
                url = "rtmp://127.0.0.1:%d/live2" % p
            entries.append({"name": name, "channel": ch, "url": url, "key": KEY, "audio": audio})

        with open(os.path.join(tmp, "shadow"), "w") as f:
            f.write("root:%s:19000:0:99999:7:::\n" % HASH)
        api_port = free_port()
        cfg = os.path.join(tmp, "v.json")
        os.makedirs(os.path.join(tmp, "rec"), exist_ok=True)
        with open(cfg, "w") as f:
            json.dump({"cameras": cams, "rtmp_push": entries,
                       "api": {"listen": "127.0.0.1:%d" % api_port, "shadow": os.path.join(tmp, "shadow"),
                               "users": os.path.join(tmp, "users.yaml")},
                       "web": {"enabled": False}, "onvif_server": {"enabled": False},
                       "netip_server": {"enabled": False}, "rtsp_server": {"enabled": False},
                       "record": {"path": os.path.join(tmp, "rec"), "allow_rootfs": True, "chunk_mb": 4,
                                  "pool_mb": 16}}, f)
        log = os.path.join(tmp, "v.log")
        env = dict(os.environ, VIGIL_TLS_CA=good[0])
        procs.append(subprocess.Popen([vigild, "-f", cfg, "-t", "90"], stdout=open(log, "w"),
                                      stderr=subprocess.STDOUT, env=env))
        if not check(wait_for(lambda: "api: listening" in open(log).read(), 15), "vigild serves its API"):
            return 1
        api = Api(api_port)
        st, _, doc = api.json("GET", "/api/v1/network/rtmp")
        if st != 200 or not doc.get("tls") or not doc.get("aac_encoder"):
            print("skip: vigild without %s" % ("TLS" if st == 200 and not doc.get("tls") else "the AAC encoder"
                                                  if st == 200 else "the RTMP API (%d)" % st))
            return 77

        def states():
            st, _, d = api.json("GET", "/api/v1/network/rtmp")
            return {e["name"]: e for e in d.get("push", [])} if st == 200 else {}

        wait_for(lambda: sum(1 for n, e in states().items() if e["state"] == "live" and e["kbps"] > 0) >=
                 len(pushes) - 1, 30)
        s = states()
        for name, *_ in pushes:
            e = s.get(name, {})
            if name == "untrusted":
                continue
            check(e.get("state") == "live" and e.get("kbps", 0) > 0,
                  "%s: live (%s, %s kbit/s)" % (name, e.get("state"), e.get("kbps")))
        raw = json.dumps(s)
        check(KEY not in raw, "the status never shows the key")
        check("AAC 48 kHz from G.711A" in s.get("g711", {}).get("audio", ""), "g711: the camera's G.711 as AAC "
              "(%s)" % s.get("g711", {}).get("audio"))
        check("AAC 16000" in s.get("hevc", {}).get("audio", "") and s.get("hevc", {}).get("video", "").startswith(
            "H.265"), "hevc: H.265 with the camera's AAC as it is (%s, %s)" % (s.get("hevc", {}).get("video"),
                                                                          s.get("hevc", {}).get("audio")))
        u = wait_for(lambda: (lambda e: e if e.get("state") == "error" else None)(states().get("untrusted", {})), 20)
        check(u and "not trusted" in u.get("message", ""), "untrusted: refused, said (%s)" %
              (u or {}).get("message"))
        st, _, conf = api.json("GET", "/api/v1/config/rtmp_push")
        check(st == 200 and conf and all(e.get("key") == "***" for e in conf), "the config shows the key as ***")
        with open(cfg) as f:
            check(KEY not in f.read(), "the key is sealed in the file")

        # The key sent back as ***: kept by name, a renamed push's by its
        # server; refused with another server's host, or a name unknown.
        r = api.json("GET", "/api/v1/config/rtmp_push")[2]
        swapped = [dict(r[1], name="silent2"), r[0]] + r[2:]
        st, _, d = api.json("PUT", "/api/v1/config/rtmp_push", swapped)
        check(st == 200, "a reorder and a rename with the keys as *** is taken (%s %s)" % (st, d))
        moved = [dict(e) for e in swapped]
        moved[1]["url"] = "rtmp://elsewhere.example.org/live2"
        st, _, d = api.json("PUT", "/api/v1/config/rtmp_push", moved)
        check(st == 400 and "server changed" in json.dumps(d), "*** with another server: refused (%s)" % st)
        # The same host on another port, or the other scheme (rtmps:// to
        # rtmp:// would send it in the clear): refused too.
        u = urllib.parse.urlsplit(swapped[1]["url"])
        other = dict(rtmp="rtmps", rtmps="rtmp")[u.scheme]
        for what, url in (("another port", u._replace(netloc="%s:%d" % (u.hostname, (u.port or 1935) + 1)).geturl()),
                          ("the other scheme", u._replace(scheme=other).geturl())):
            moved = [dict(e) for e in swapped]
            moved[1]["url"] = url
            st, _, d = api.json("PUT", "/api/v1/config/rtmp_push", moved)
            check(st == 400 and "server changed" in json.dumps(d), "*** with %s: refused (%s)" % (what, st))
        st, _, d = api.json("PUT", "/api/v1/config/rtmp_push", [dict(r[0], name="nobody", url="rtmp://x/y")])
        check(st == 400 and "send the key" in json.dumps(d), "*** for a push not stored: refused (%s)" % st)
        st, _, d = api.json("PUT", "/api/v1/config/rtmp_push", r)
        check(st == 200, "the list put back")

        # The pulled cameras.
        st, _, sd = api.json("GET", "/api/v1/status")
        ch = sd.get("channels", []) if st == 200 else []
        for i, (codec, has_audio) in ((2, ("H.264", True)), (3, ("H.265", False))):
            c = ch[i] if len(ch) > i else {}
            check(c.get("live") and c.get("codec") == codec and (bool(c.get("audio")) == has_audio),
                  "pulled channel %d: live %s%s (%s, %s, %s)" % (i + 1, codec, " with AAC" if has_audio else "",
                                                                c.get("live"), c.get("codec"), c.get("audio")))

        # What the servers got.
        # The servers end their files after SERVER_S of stream.
        wait_for(lambda: all(p.poll() is not None for p in servers), SERVER_S + 20)
        for name, ch_, audio, scheme in pushes:
            if name == "untrusted":
                check(not os.path.exists(outs[name]) or os.path.getsize(outs[name]) == 0,
                      "untrusted: nothing reached the server behind it")
                continue
            # ffmpeg warns of a stream name it did not expect: the key
            # the server got is the one set, not its sealed form.
            check("Unexpected stream" not in open(outs[name] + ".log").read(),
                  "%s: the server got the stream key as set" % name)
            p = probe(outs[name])
            v, a = p.get("video", {}), p.get("audio")
            want_v = "hevc" if name == "hevc" else "h264"
            check(v.get("codec_name") == want_v, "%s: the server got %s (%s)" % (name, want_v, v.get("codec_name")))
            check(decodes(outs[name]), "%s: it decodes without an error" % name)
            if audio == "off":
                check(a is None, "%s: no sound track" % name)
                continue
            check(a and a.get("codec_name") == "aac", "%s: AAC sound (%s)" % (name, a))
            if name == "hevc":
                check(a and a.get("sample_rate") == "16000", "hevc: the camera's AAC at 16 kHz (%s)" % a)
                continue
            if name == "pulled":
                check(a and a.get("sample_rate") == "16000", "pulled: the pulled camera's AAC as it came (%s)" % a)
                continue
            check(a and a.get("sample_rate") == "48000" and a.get("channels") == 1, "%s: 48 kHz mono (%s)" % (name, a))
            mv = max_volume(outs[name])
            if audio == "silent":
                check(mv is not None and mv < -80, "%s: silence (%s dB)" % (name, mv))
            else:
                hz = tone_hz(outs[name], tmp)
                check(mv is not None and mv > -30 and abs(hz - 1000) < 50,
                      "%s: the camera's 1 kHz tone (%s dB, %.0f Hz)" % (name, mv, hz))
    finally:
        for p in procs:
            if p.poll() is None:
                p.terminate()
        for p in procs:
            try:
                p.wait(10)
            except subprocess.TimeoutExpired:
                p.kill()
        if failures:
            print("kept: " + tmp)
        else:
            shutil.rmtree(tmp, ignore_errors=True)
    print("%d failure(s)" % len(failures))
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
