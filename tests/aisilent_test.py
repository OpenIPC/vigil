#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""A stock XM camera's AI push connections that stay open and go silent.

    aisilent_test.py VIGILD CLIP

Three netip_server.py cameras with --ai-stock. CAM1's claimed connection
sends its 2066 for a while, then nothing; CAM2 stops answering the
KeepAlives on the subscriptions' connection: vigild notices both and gives
the connections up, to open them again. CAM3 never gave either sign of life
after its first 2066: its connections stay, as that is how it is. The video
goes on for all three. (Claimed and subscribed again: aistock_test.py.)
"""
import json
import os
import subprocess
import sys
import tempfile
import time

from api_test import check, failures, free_port, wait_for

HERE = os.path.dirname(os.path.abspath(__file__))
CAMS = (["--ai-stock-beat", "2", "--ai-stock-mute", "claim:8"],
        ["--ai-stock-beat", "2", "--ai-stock-mute", "ctl:8"],
        ["--ai-stock-mute", "ctl:0"])


def main():
    vigild, clip = sys.argv[1], sys.argv[2]
    tmp = tempfile.mkdtemp(prefix="vigil-aisilent-", dir=os.getcwd())
    ports = [free_port() for _ in CAMS]
    cfg_path = os.path.join(tmp, "vigil.yaml")
    with open(cfg_path, "w") as f:
        f.write("cameras:\n")
        for p in ports:
            f.write("  - url: \"netip://admin:@127.0.0.1:%d/?ch=0\"\n    ai_push: faces\n" % p)
        f.write("record:\n  path: %s\n  allow_rootfs: true\n  chunk_mb: 4\n  pool_mb: 24\n"
                "api:\n  enabled: false\nonvif_server:\n  enabled: false\nnetip_server:\n  enabled: false\n"
                "rtsp_server:\n  enabled: false\n" % json.dumps(os.path.join(tmp, "rec")))
    os.makedirs(os.path.join(tmp, "rec"))
    cam_logs = [os.path.join(tmp, "cam%d.log" % (i + 1)) for i in range(len(CAMS))]
    fakes = [subprocess.Popen([sys.executable, os.path.join(HERE, "netip_server.py"), clip, "--port", str(p),
                               "--fps", "10", "--ai", "all", "--ai-stock", "--ai-msgid", "3016", "--alive", "4"] + extra,
                              stdout=open(l, "w"), stderr=subprocess.STDOUT)
             for p, extra, l in zip(ports, CAMS, cam_logs)]
    time.sleep(0.5)
    log_path = os.path.join(tmp, "vigild.log")
    vlog = lambda: open(log_path, encoding="utf-8", errors="replace").read()
    ended = lambda cam: [l for l in vlog().splitlines() if "CAM%d " % cam in l and "AI push connections ended" in l]
    vd = subprocess.Popen([vigild, "-f", cfg_path, "-t", "90"], stdout=open(log_path, "a"), stderr=subprocess.STDOUT)
    try:
        check(wait_for(lambda: all("CAM%d 127.0.0.1: AI pushes claimed" % c in vlog() for c in (1, 2, 3)), 25),
              "all three claimed")
        t0 = time.monotonic()
        check(wait_for(lambda: ended(1), 35) and "nothing on the claimed connection for" in ended(1)[0],
              "CAM1: the claimed connection's silence noticed (%s)" % ended(1))
        check(wait_for(lambda: ended(2), 35) and "KeepAlives not answered for" in ended(2)[0],
              "CAM2: the KeepAlives' silence noticed (%s)" % ended(2))
        check(time.monotonic() - t0 >= 14, "neither before three were missing (%.0f s)" % (time.monotonic() - t0))
        time.sleep(max(0, 30 - (time.monotonic() - t0)))
        check(not ended(3), "CAM3: never gave a sign of life, left as it is (%s)" % ended(3))
        check("no video" not in vlog() and not any("offline" in l for l in vlog().splitlines()),
              "the video went on for all")
    finally:
        vd.terminate()
        try:
            vd.wait(10)
        except subprocess.TimeoutExpired:
            vd.kill()
        for f in fakes:
            f.terminate()
            f.wait(5)
        print("---- vigild\n" + "\n".join(l for l in vlog().splitlines() if "CAM" in l))
    if failures:
        print("FAILED: %d" % len(failures))
        sys.exit(1)
    print("PASS")


if __name__ == "__main__":
    main()
