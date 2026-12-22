#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""End to end: a camera's sound played through ALSA (src/platform/alsa).

    alsa_test.py VIGILD CLIP

A camera with a 1 kHz G.711 tone (fake_rtsp.py) and a generic vigild built
with ALSA, `-a 1` (the camera heard), its output alsa-lib's `file` plugin
($VIGIL_ALSA_DEVICE): what the card would have played lands in a raw file
(48 kHz, stereo, 16-bit) over the `null` device. Then:
  - the log names the device, and the camera plays;
  - the file holds about as long as the camera was heard, the 1 kHz tone;
  - display.hdmi_volume 50 plays it at a quarter of the amplitude (the
    squared volume), hdmi_mute at none;
  - vigild stops within its time with the output open;
  - without $VIGIL_ALSA_DEVICE (or with "none"), generic opens no device.
"""
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import threading
import time

from api_test import check, failures, free_port

HERE = os.path.dirname(os.path.abspath(__file__))
RATE = 48000


def raw_left(path):
    """The left channel of a raw 48 kHz stereo 16-bit file."""
    data = open(path, "rb").read() if os.path.exists(path) else b""
    n = len(data) // 4
    return struct.unpack("<%dh" % (2 * n), data[:4 * n])[::2]


def tone_hz(samples):
    cross = sum(1 for i in range(1, len(samples)) if (samples[i - 1] < 0) != (samples[i] < 0))
    return cross / 2 / (len(samples) / RATE) if samples else 0


def run_vigild(vigild, tmp, name, url, env_dev, display="", secs=5, conf=None):
    cfg = os.path.join(tmp, "%s.yaml" % name)
    with open(cfg, "w") as f:
        f.write("api:\n  listen: \"\"\nweb:\n  enabled: false\nonvif_server:\n  enabled: false\n"
                "netip_server:\n  enabled: false\nrtsp_server:\n  enabled: false\n" + display)
    env = dict(os.environ)
    env.pop("VIGIL_ALSA_DEVICE", None)
    if env_dev is not None:
        env["VIGIL_ALSA_DEVICE"] = env_dev
    if conf:
        env["ALSA_CONFIG_PATH"] = conf
    t0 = time.time()
    try:
        r = subprocess.run([vigild, "-f", cfg, "-t", str(secs), "-o", "none", "-a", "1", "-c", url],
                           capture_output=True, text=True, timeout=30, env=env)
        log = r.stdout + r.stderr
    except subprocess.TimeoutExpired:
        log = "timed out"
    ran = time.time() - t0
    open(os.path.join(tmp, "%s.log" % name), "w").write(log)
    return log, ran


def main():
    vigild, clip = sys.argv[1], sys.argv[2]
    tmp = tempfile.mkdtemp(prefix="vigil-alsa-", dir=os.getcwd())
    port = free_port()
    cam = subprocess.Popen([sys.executable, os.path.join(HERE, "fake_rtsp.py"), clip, "--port", str(port),
                            "--audio", "pcma"], stdout=open(os.path.join(tmp, "cam.log"), "w"),
                           stderr=subprocess.STDOUT)
    url = "rtsp://127.0.0.1:%d/live" % port
    try:
        time.sleep(1)
        peaks = {}
        for name, display in (("full", "display:\n  hdmi_volume: 100\n"), ("half", "display:\n  hdmi_volume: 50\n"),
                              ("muted", "display:\n  hdmi_volume: 100\n  hdmi_mute: true\n")):
            raw = os.path.join(tmp, "%s.raw" % name)
            log, ran = run_vigild(vigild, tmp, name, url, "file:'%s',raw" % raw, display)
            check("generic: sound on file:" in log, "%s: the log names the device" % name)
            check("playing" in log, "%s: the camera plays" % name)
            check(ran < 9, "%s: vigild stopped in time with the output open (%.1f s)" % (name, ran))
            left = raw_left(raw)
            dur = len(left) / RATE
            check(3 < dur < ran + 0.2, "%s: %.2f s of 48 kHz stereo written in a %.1f s run" % (name, dur, ran))
            # the camera's sound, past the silence ahead of it
            body = left[RATE:] if len(left) > 2 * RATE else left
            peaks[name] = max((abs(s) for s in body), default=0)
            if name == "full":
                hz = tone_hz(body)
                check(abs(hz - 1000) < 20, "full: the camera's 1 kHz tone (%.0f Hz)" % hz)
        full = peaks.get("full", 0)
        check(full > 1000, "full: the tone is loud (peak %d)" % full)
        check(full and abs(peaks.get("half", 0) / full - 0.25) < 0.03,
              "volume 50: a quarter of the amplitude (peak %d of %d)" % (peaks.get("half", 0), full))
        check(peaks.get("muted", -1) == 0, "muted: silence (peak %d)" % peaks.get("muted", -1))

        # A device that is not there at the start (an HDMI port without its
        # monitor) and comes later: found when a camera is heard, 10 s after
        # the first try.
        conf, raw = os.path.join(tmp, "alsa.conf"), os.path.join(tmp, "late.raw")
        open(conf, "w").write("# no device yet\n")

        def plug_in():
            open(conf, "w").write("pcm.late { type file slave.pcm { type null } file '%s' format raw }\n" % raw)
        threading.Timer(4, plug_in).start()
        log, _ = run_vigild(vigild, tmp, "late", url, "late", "display:\n  hdmi_volume: 100\n", 16, conf)
        check("does not open now" in log, "late: no device at the start, said")
        check(os.path.exists(raw) and max((abs(s) for s in raw_left(raw)), default=0) > 1000,
              "late: there 4 s later, the camera is heard on it")

        for name, dev in (("unset", None), ("none", "none")):
            log, _ = run_vigild(vigild, tmp, name, url, dev)
            check("sound on" not in log and "playing" not in log,
                  "VIGIL_ALSA_DEVICE %s: no device opened, nothing played" % (dev or "unset"))
    finally:
        cam.terminate()
        try:
            cam.wait(10)
        except subprocess.TimeoutExpired:
            cam.kill()
        if not failures:
            shutil.rmtree(tmp, ignore_errors=True)
        else:
            print("kept", tmp)
    sys.exit(1 if failures else 0)


if __name__ == "__main__":
    main()
