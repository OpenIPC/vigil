#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""End-to-end test of a stock XM camera's AI pushes (src/core/source/source_netip.c).

    aistock_test.py VIGILD CLIP

A netip_server.py camera with --ai-stock, as XM's own firmwares behave
(measured on an NT98566 IPC): the subscriptions (2060) sent on the
connection that streams are never answered; on a connection of their own
they are, and the pictures come to another that claims that session's
pushes (2062), on msgid 3016, the records with leftovers in their header
and no padding, the target picture only. Then: vigild notices the
silence, opens the two connections, subscribes there, keeps a face and a
person with their pictures, and the video goes on. A second camera
without the pushes at all (2060 and 2062 never answered) is tried once,
not again before an hour. Then the stock camera closes the subscriptions'
connection, as the real ones did now and then: claimed again 5 s later,
and a face after it kept.
"""
import json
import os
import socket
import subprocess
import sys
import tempfile
import time

from api_test import HASH, Api, check, failures, free_port, wait_for

HERE = os.path.dirname(os.path.abspath(__file__))
DATA = os.path.join(HERE, "data")
PERSON_T = open(os.path.join(DATA, "ai_person_90x200.jpg"), "rb").read()


def main():
    vigild, clip = sys.argv[1], sys.argv[2]
    tmp = tempfile.mkdtemp(prefix="vigil-aistock-", dir=os.getcwd())
    api_port, cam, cam2 = free_port(), free_port(), free_port()
    ctl, alarms = free_port(socket.SOCK_DGRAM), free_port(socket.SOCK_DGRAM)
    shadow = os.path.join(tmp, "shadow")
    with open(shadow, "w") as f:
        f.write("root:%s:19000:0:99999:7:::\n" % HASH)
    rec = os.path.join(tmp, "disk", "rec")
    os.makedirs(rec)
    cfg_path = os.path.join(tmp, "vigil.yaml")
    with open(cfg_path, "w") as f:
        f.write("cameras:\n"
                "  - url: \"netip://admin:@127.0.0.1:%d/?ch=0\"\n"
                "    onvif_url: \"http://127.0.0.1:%d/onvif/device_service\"\n"
                "    ai_push: all\n"
                "  - url: \"netip://admin:@127.0.0.1:%d/?ch=0\"\n"
                "    onvif_url: \"http://127.0.0.1:%d/onvif/device_service\"\n"
                "    ai_push: all\n"
                "record:\n  path: %s\n  allow_rootfs: true\n  chunk_mb: 4\n  pool_mb: 16\n  images_pct: 1\n"
                "api:\n  listen: 127.0.0.1:%d\n  auth: on\n  user: root\n  shadow: %s\n  users: %s\n"
                "display:\n  name_position: \"off\"\n"        # no login for what the camera draws: they are counted
                "onvif_server:\n  enabled: false\n"
                "netip_server:\n  enabled: false\n"
                "rtsp_server:\n  enabled: false\n"
                % (cam, free_port(), cam2, free_port(), json.dumps(rec), api_port, json.dumps(shadow),
                   json.dumps(os.path.join(tmp, "users.yaml"))))

    cam_log = os.path.join(tmp, "cam.log")
    fake = subprocess.Popen([sys.executable, os.path.join(HERE, "netip_server.py"), clip, "--port", str(cam),
                             "--fps", "10", "--ai", "all", "--ai-stock", "--ai-msgid", "3016",
                             "--ai-ctl", str(ctl), "--alarm-ctl", str(alarms), "--ai-stock-drop", "62", "--ai-stock-slow", "3.6"],
                            stdout=open(cam_log, "w"), stderr=subprocess.STDOUT)
    cam2_log = os.path.join(tmp, "cam2.log")
    fake2 = subprocess.Popen([sys.executable, os.path.join(HERE, "netip_server.py"), clip, "--port", str(cam2),
                              "--fps", "10"], stdout=open(cam2_log, "w"), stderr=subprocess.STDOUT)
    log_path = os.path.join(tmp, "vigild.log")
    time.sleep(0.5)
    udp = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)

    def push(what):
        udp.sendto(what.encode(), ("127.0.0.1", ctl))

    def vlog():
        return open(log_path, encoding="utf-8", errors="replace").read()

    def cam_said():
        return open(cam_log, encoding="utf-8", errors="replace").read()

    vd = subprocess.Popen([vigild, "-f", cfg_path, "-t", "150"], stdout=open(log_path, "a"),
                          stderr=subprocess.STDOUT)
    try:
        if not check(wait_for(lambda: "api: listening" in vlog(), 10), "vigild serves the API"):
            return
        api = Api(api_port)
        t_from = int(time.time()) - 1

        def q(path):
            st, _, doc = api.json("GET", path)
            return doc if st == 200 else {"status": st}

        def span():
            return "from=%d&to=%d" % (t_from, int(time.time()) + 5)

        # ---- asked among the video: silence, as the stock firmware
        check(wait_for(lambda: "among the video: not answered (stock)" in cam_said(), 20),
              "the first subscription sent on the streaming connection, not answered")
        check(wait_for(lambda: "asked on a connection of its own, the pictures on a claimed one (2062)" in vlog(), 15),
              "vigild notices the silence and says what it does instead")

        # ---- the camera takes 3.6 s to log in: what comes beside the video does not wait for it
        # (one of the two streams' own logins was the first slow one)
        check(wait_for(lambda: cam_said().count("a slow login") == 2, 10), "the push connection's login begun, slow")
        time.sleep(0.3)
        t0 = time.monotonic()
        udp.sendto(b"VideoMotion Start", ("127.0.0.1", alarms))
        seen = wait_for(lambda: "motion" in ((q("/api/v1/status").get("channels") or [{}])[0].get("events") or []), 8)
        took = time.monotonic() - t0
        check(seen and took < 1.5, "an alarm among the video taken at once meanwhile (%.1f s)" % took)
        check("AI pushes claimed" not in vlog(), "the login still under way then")

        # ---- the two connections: subscriptions on one, pictures claimed on the other
        check(wait_for(lambda: "AI push claim for session 0x" in cam_said() and "-> 100" in cam_said(), 10),
              "the session's pushes claimed (2062 -> 2063 Ret 100)")
        check(wait_for(lambda: "AI pushes claimed on a connection of their own" in vlog(), 5),
              "vigild logs the claim")
        check(wait_for(lambda: all("AI subscription %s Start mask 3 -> 100" % k in cam_said()
                                   for k in ("CarPlate", "HumanDetection", "Face")), 30),
              "CarPlate, HumanDetection and Face asked for on the connection of their own, accepted")
        check(wait_for(lambda: "Face pictures asked for (these cameras say yes to any kind)" in vlog(), 5),
              "the acceptance logged")
        check(vlog().count("CAM1 127.0.0.1: no answer to OPIntelAnalysePushImg") == 1,
              "the media connection asked once only")

        # ---- a face, as the stock camera sends it: msgid 3016, the target only
        push("face obj=553")
        check(wait_for(lambda: "records arrive as msgid 3016" in vlog(), 5), "the claimed records' msgid logged")
        check(wait_for(lambda: q("/api/v1/ai/images?kind=face&" + span()).get("total") == 1, 15),
              "the face kept: %s" % q("/api/v1/ai/images?" + span()))
        imgs = q("/api/v1/ai/images?kind=face&" + span()).get("images", [])
        if imgs:
            doc = q("/api/v1/ai/images/%d" % imgs[0]["id"])
            check(doc.get("object") == "553" and "target" in doc.get("pictures", {}),
                  "its FaceID and its picture: %s" % doc)
            st, _, body = api.call("GET", "/api/v1/ai/images/%d/image?kind=target" % imgs[0]["id"])
            check(st == 200 and body == PERSON_T, "the picture as the camera sent it (%s, %d bytes)" % (st, len(body)))

        check(wait_for(lambda: "the camera sends faces' pictures" in vlog(), 5) and "sends people's" not in vlog() and
              "sends licence" not in vlog(), "only the kind a picture came of taken as the camera's")

        # ---- a person too
        push("human obj=p-3")
        check(wait_for(lambda: q("/api/v1/ai/images?kind=human&" + span()).get("total") == 1, 15),
              "a person kept")

        # ---- and the video went on all along
        chans = q("/api/v1/status").get("channels", [])
        check(chans and chans[0].get("state") == "live" and chans[0].get("recording") is True,
              "the channel live and recording: %s" % ({k: chans[0].get(k) for k in ("state", "recording", "fps")}
                                                       if chans else chans))
        check("AI push connections ended" not in vlog(), "the side connections stayed up")

        # ---- CAM2, no pushes at all: one try, then an hour
        said2 = lambda: open(cam2_log, encoding="utf-8", errors="replace").read()
        check(wait_for(lambda: "CAM2 127.0.0.1: the AI push connections could not be opened (no answer to the "
                       "claim within 4 s); tried again in 3600 s" in vlog(), 20),
              "CAM2: the claim unanswered, tried again in an hour")
        time.sleep(3)
        check(said2().count("AI push claim (not known here)") == 1 and "CAM2 127.0.0.1: online" in vlog(),
              "CAM2: claimed once only, its video on (%d claims)" % said2().count("AI push claim"))

        # ---- CAM1's camera closes the subscriptions' connection after a minute
        check(wait_for(lambda: "CAM1 127.0.0.1: the AI push connections ended (the camera closed the "
                       "subscriptions' connection); opened again in 5 s" in vlog(), 90),
              "the camera's close noticed, said as the camera's, opened again soon")
        check(wait_for(lambda: vlog().count("CAM1 127.0.0.1: AI pushes claimed") == 2 and
                       cam_said().count("AI subscription Face Start mask 3 -> 100") == 2, 20),
              "claimed again and the kinds asked for again")
        push("face obj=600")
        check(wait_for(lambda: q("/api/v1/ai/images?kind=face&" + span()).get("total") == 2, 15),
              "a face after it kept")
        check("among the video: not answered" in cam_said() and
              cam_said().count("among the video: not answered") == 1, "the media connection not asked again")
    finally:
        vd.terminate()
        try:
            vd.wait(10)
        except subprocess.TimeoutExpired:
            vd.kill()
        for f in (fake, fake2):
            f.terminate()
            f.wait(5)
        print("---- vigild\n" + "\n".join(l for l in vlog().splitlines() if "AI" in l or "image" in l))
        print("---- camera\n" + "\n".join(l for l in cam_said().splitlines() if "AI" in l))
    if failures:
        print("FAILED: %d" % len(failures))
        sys.exit(1)
    print("PASS")


if __name__ == "__main__":
    main()
