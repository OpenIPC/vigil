#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""End-to-end test of the licence plates (src/core/plate.h).

    plates_test.py VIGILD CLIP

Fakes only, on 127.0.0.1: fake_rtsp.py streams CLIP with an ONVIF
analytics metadata track (--metadata) and sends a plate document when told
(--meta-ctl); a small HTTP server here stands for majestic's plates
(/api/v1/plates?after=N, Basic login) and for a camera's snapshot URL.

vigild runs with three channels on the RTSP camera:
  CAM1  events auto, metadata auto: the metadata track is set up, its
        plates taken; pictures on events
  CAM2  events majestic: plates from the feed (metadata auto is off then)
  CAM3  metadata off: the track is not set up
and records into the build tree. Then: one event per plate however many
times the camera repeats it, a plate in character references, the
feed's new records only, the API's plate search (look-alikes, camera,
time), the store's event log with the plates' text, the AI event search,
a picture per plate, the WebSocket's plate events, the alarm for a
listed plate and POST /channels/N/plates.
"""
import base64
import json
import os
import socket
import subprocess
import sys
import tempfile
import threading
import time
import urllib.parse
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

from api_test import HASH, Api, WebSocket, check, failures, free_port, wait_for

HERE = os.path.dirname(os.path.abspath(__file__))
CAM_PASS = "campw"
PLATE_RU = "А123ВС 77"            # А123ВС 77, Cyrillic
PLATE_FEED = "В456ЕК 99"          # В456ЕК 99, Cyrillic
PLATE_RESTART = "Е001ЕЕ 50"      # read by the camera after it started again
# majestic's ring of reads, newest first, numbered
PLATE_LEGACY = "К321КК 33"       # from the feed of an older majestic, without the ring
FEED = {"reads": [{"seq": 1, "t": 1700000000000, "text": "OLD001 77", "conf": 97}], "asked": 0, "auth": 0,
        "refused": 0, "after": [], "no_ring": False, "records": [], "legacy_asked": 0, "down": False}
JPEG = open(os.path.join(HERE, "data", "snapshot_640x360.jpg"), "rb").read()


class Fake(BaseHTTPRequestHandler):
    def log_message(self, *a):
        pass

    def do_GET(self):
        path = urllib.parse.urlparse(self.path).path
        if path == "/cgi-bin/snapshot.cgi":
            self.send_response(200)
            self.send_header("Content-Type", "image/jpeg")
            self.send_header("Content-Length", str(len(JPEG)))
            self.end_headers()
            self.wfile.write(JPEG)
            return
        if FEED["down"] and path.startswith("/api/v1/"):
            self.send_error(503)            # the camera not answering for a while
            return
        if path == "/api/v1/analytics" or (path == "/api/v1/plates" and not FEED["no_ring"]):
            pass
        else:
            self.send_error(404)
            return
        want = "Basic " + base64.b64encode(("admin:%s" % CAM_PASS).encode()).decode()
        if self.headers.get("Authorization") != want:
            FEED["refused"] += 1
            self.send_response(401)
            self.send_header("WWW-Authenticate", 'Basic realm="majestic"')
            self.send_header("Content-Length", "0")
            self.end_headers()
            return
        FEED["auth"] += 1
        if path == "/api/v1/analytics":
            # an older majestic: the latest event of each detector
            FEED["legacy_asked"] += 1
            body = json.dumps({"sources": FEED["records"]}).encode()
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)
            return
        FEED["asked"] += 1
        q = urllib.parse.parse_qs(urllib.parse.urlparse(self.path).query)
        after = int(q.get("after", ["0"])[0])
        FEED["after"].append(after)
        reads = FEED["reads"]
        body = json.dumps({"reads": [r for r in reads if r["seq"] > after],
                           "newest": reads[0]["seq"] if reads else 0}).encode()
        self.send_response(200)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)


def free_udp_port():
    return free_port(socket.SOCK_DGRAM)


def main():
    vigild, clip = sys.argv[1], sys.argv[2]
    tmp = tempfile.mkdtemp(prefix="vigil-plates-", dir=os.getcwd())
    api_port, rtsp_port, meta_ctl = free_port(), free_port(), free_udp_port()
    http = ThreadingHTTPServer(("127.0.0.1", 0), Fake)
    threading.Thread(target=http.serve_forever, daemon=True).start()
    http_port = http.server_address[1]
    shadow = os.path.join(tmp, "shadow")
    with open(shadow, "w") as f:
        f.write("root:%s:19000:0:99999:7:::\n" % HASH)
    rec = os.path.join(tmp, "rec")
    os.makedirs(rec)
    cam = "rtsp://admin:%s@127.0.0.1:%d/live" % (CAM_PASS, rtsp_port)
    # Each camera's ONVIF device service at a port nobody answers: its
    # events are tried there, not at whatever else this host runs on 80.
    onvif = ['    onvif_url: "http://127.0.0.1:%d/onvif/device_service"\n' % free_port() for _ in range(3)]
    cfg_path = os.path.join(tmp, "vigil.yaml")
    with open(cfg_path, "w") as f:
        f.write("cameras:\n"
                "  - url: %s\n%s"
                "    snapshot_on_event: on\n"
                "    snapshot_url: \"http://127.0.0.1:%d/cgi-bin/snapshot.cgi\"\n"
                "  - url: %s\n%s"
                "    events: majestic\n"
                "  - url: %s\n%s"
                "    metadata: off\n"
                "record:\n  path: %s\n  allow_rootfs: true\n  chunk_mb: 4\n  pool_mb: 16\n"
                "snapshot:\n  event_count: 1\n"
                "alarm_actions:\n  plates: \"a123bc77, X999XX\"\n"
                "alarm_rules:\n  - source: plate\n    camera: 0\n    toast: true\n"
                "api:\n  listen: 127.0.0.1:%d\n  auth: on\n  user: root\n  shadow: %s\n  users: %s\n"
                "onvif_server:\n  enabled: false\n"
                "netip_server:\n  enabled: false\n"
                "rtsp_server:\n  enabled: false\n"
                "web:\n  listen: \"\"\n"
                % (json.dumps(cam), onvif[0], http_port, json.dumps(cam), onvif[1], json.dumps(cam), onvif[2],
                   json.dumps(rec), api_port, json.dumps(shadow), json.dumps(os.path.join(tmp, "users.yaml"))))

    cam_log_path = os.path.join(tmp, "rtsp.log")
    cam_log = open(cam_log_path, "w")
    fake = subprocess.Popen([sys.executable, os.path.join(HERE, "fake_rtsp.py"), clip, "--port", str(rtsp_port),
                             "--audio", "none", "--metadata", "--meta-ctl", str(meta_ctl)],
                            stdout=cam_log, stderr=subprocess.STDOUT)
    log_path = os.path.join(tmp, "vigild.log")
    log = open(log_path, "w")
    time.sleep(0.5)
    env = dict(os.environ, VIGIL_MAJESTIC_PORT=str(http_port), VIGIL_MAJESTIC_RETRY="4")
    vd = subprocess.Popen([vigild, "-f", cfg_path, "-t", "150"], stdout=log, stderr=subprocess.STDOUT, env=env)
    udp = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)

    def plate(text, obj=12):
        udp.sendto(("PLATE %d|%s" % (obj, text)).encode(), ("127.0.0.1", meta_ctl))

    def vlog():
        return open(log_path, encoding="utf-8", errors="replace").read()

    def cam_said():
        return open(cam_log_path, encoding="utf-8", errors="replace").read()

    ws = None
    try:
        if not check(wait_for(lambda: "api: listening" in vlog(), 30), "vigild serves the API"):
            sys.exit(1)                 # a plain return would count as passed
        api = Api(api_port)

        def live(ch):
            st, _, doc = api.json("GET", "/api/v1/status")
            return st == 200 and len(doc["channels"]) >= ch and doc["channels"][ch - 1]["live"]

        check(wait_for(lambda: live(1) and live(2) and live(3), 20), "three channels live")
        check(wait_for(lambda: "metadata: ONVIF analytics track set up" in vlog(), 5), "CAM1's metadata track set up")
        check(cam_said().count("trackID=3") == 1,
              "only CAM1 set the track up: CAM2 (events majestic) and CAM3 (metadata off) did not (%d)"
              % cam_said().count("trackID=3"))
        check(wait_for(lambda: "CAM2: majestic plates from http://127.0.0.1:%d/api/v1/plates" % http_port in vlog(),
                       10) and FEED["auth"] > 0, "CAM2 reads majestic's plates, logged in")
        ws = WebSocket(api_port, api.auth)
        check(ws.status == 101, "WebSocket up")
        t_from = int(time.time()) - 1
        time.sleep(2)                                       # the boxes-only documents go by

        def ws_plates(ch=None):
            return [m["data"] for m in list(ws.messages)
                    if m["type"] == "event" and m["data"].get("event") == "plate" and
                    (ch is None or m["data"]["camera"] == ch)]

        # ---- the metadata track: a plate read again and again is one event
        for _ in range(5):
            plate(PLATE_RU)
            time.sleep(0.3)
        check(wait_for(lambda: len(ws_plates(1)) == 1, 5), "WebSocket: CAM1's plate, once for five reads")
        got = ws_plates(1)
        check(got and got[0]["plate"] == PLATE_RU and got[0]["text"] == "plate " + PLATE_RU,
              "its text as the camera sent it, Cyrillic: %s" % (got[0] if got else None))
        check("CAM1: plate %s (onvif, RU, 93 %%)" % PLATE_RU in vlog(), "logged with its origin, country, confidence")
        plate("&K777OO 99", 31)                             # as numeric character references
        check(wait_for(lambda: any(p["plate"] == "K777OO 99" for p in ws_plates(1)), 5),
              "a plate in character references")
        time.sleep(1)
        check(len(ws_plates(1)) == 2, "two plates in all from CAM1 (%d)" % len(ws_plates(1)))
        check(not ws_plates(3), "CAM3 (metadata off): none")

        # ---- majestic's plates: only the reads after the last told of
        time.sleep(1.5)
        check(not ws_plates(2), "the camera's earlier read is not news")
        refused = FEED["refused"]
        # a confirmed read, and the camera's unconfirmed guess at a listed plate
        FEED["reads"] = [{"seq": 6, "t": int(time.time() * 1000), "text": "X999XX", "conf": 20, "unconfirmed": True,
                          "why": "unsure"},
                         {"seq": 5, "t": int(time.time() * 1000), "text": PLATE_FEED, "conf": 95,
                          "chars": [99, 95, 97]}] + FEED["reads"]
        check(wait_for(lambda: len(ws_plates(2)) == 2, 5), "CAM2: the camera's two new reads (%s)" % ws_plates(2))
        got = ws_plates(2)
        check(len(got) == 2 and got[0]["plate"] == PLATE_FEED and not got[0].get("unconfirmed") and
              got[1]["plate"] == "X999XX" and got[1].get("unconfirmed") is True,
              "oldest first; the guess marked unconfirmed: %s" % got)
        asked = FEED["asked"]
        check(wait_for(lambda: FEED["asked"] >= asked + 3, 6), "the plates polled every second")
        check(len(ws_plates(2)) == 2, "the same reads again are not new plates")
        check(FEED["refused"] == refused and FEED["after"][-1] == 6,
              "each poll logged in at once, asking after the last read (%d refused, after=%d)"
              % (FEED["refused"] - refused, FEED["after"][-1]))
        # the guess confirmed: the confirmation is the one an alarm waits for
        FEED["reads"] = [{"seq": 7, "t": int(time.time() * 1000), "text": "X999XX", "conf": 92}] + FEED["reads"]
        check(wait_for(lambda: len(ws_plates(2)) == 3 and not ws_plates(2)[2].get("unconfirmed"), 5),
              "the guess's confirmation is a plate of its own (%s)" % ws_plates(2))
        # reads the camera made while it did not answer are not lost
        FEED["down"] = True
        time.sleep(2.5)
        FEED["reads"] = [{"seq": 8, "t": int(time.time() * 1000), "text": "M808MM 08", "conf": 97}] + FEED["reads"]
        time.sleep(1)
        FEED["down"] = False
        check(wait_for(lambda: len(ws_plates(2)) == 4 and ws_plates(2)[3]["plate"] == "M808MM 08", 8),
              "a read made while the camera did not answer (%s)" % ws_plates(2))
        # the camera started again: it numbers from 1
        FEED["reads"] = [{"seq": 1, "t": int(time.time() * 1000), "text": PLATE_RESTART, "conf": 96}]
        check(wait_for(lambda: len(ws_plates(2)) == 5 and ws_plates(2)[4]["plate"] == PLATE_RESTART, 5),
              "a camera that started again: its new read (%s)" % ws_plates(2)[-1:])
        # an older majestic, without the ring: its feed of each detector's
        # latest event instead, a plate's whole figure its box's score
        FEED["no_ring"] = True
        check(wait_for(lambda: "no /api/v1/plates" in vlog() and FEED["legacy_asked"] > 0, 5),
              "without the ring, the feed is followed")
        time.sleep(1.5)
        FEED["records"] = [{"src": "motion", "id": 4},
                           {"src": "plate", "active": True, "text": PLATE_LEGACY, "read": 3,
                            "chars": [99, 61, 98], "r": [[100, 200, 300, 200, 2, 88, 7]]}]
        check(wait_for(lambda: len(ws_plates(2)) == 6 and ws_plates(2)[5]["plate"] == PLATE_LEGACY, 5),
              "the feed's new plate (%s)" % ws_plates(2))
        check("plate %s (majestic, 88 %%)" % PLATE_LEGACY in vlog(), "its figure, the box's score, not the least glyph's")
        # the camera upgraded since: the list is tried again, and followed
        FEED["no_ring"] = False
        check(wait_for(lambda: "/api/v1/plates answers again" in vlog(), 10), "the list is tried again, and taken")

        # ---- the API
        st, _, r = api.json("POST", "/api/v1/channels/3/plates", {"plate": "Т321УХ 777", "confidence": 66})
        check(st == 200 and r["new"] is True, "POST a plate to CAM3 (%s %s)" % (st, r))
        st, _, r = api.json("POST", "/api/v1/channels/3/plates", {"plate": "T321YX777"})
        check(st == 200 and r["new"] is False, "the same plate in Latin letters: the same event")
        st, _, r = api.json("POST", "/api/v1/channels/3/plates", {"confidence": 1})
        check(st == 400, "a plate without text refused (%s)" % st)

        def plates(q):
            st, _, doc = api.json("GET", "/api/v1/ai/plates?from=%d&to=%d%s" % (t_from, int(time.time()) + 5, q))
            return doc if st == 200 else {"plates": [], "total": -1, "status": st}

        check(wait_for(lambda: plates("")["total"] == 9, 8), "nine plates in the store (%s)" % plates("")["total"])
        doc = plates("&plate=" + urllib.parse.quote("a123bc"))
        check(doc["total"] == 1 and doc["plates"][0]["plate"] == PLATE_RU and doc["plates"][0]["camera"] == 1 and
              doc["plates"][0]["country"] == "RU" and doc["plates"][0]["confidence"] == 93 and
              doc["plates"][0]["kind"] == "Normal",
              "search a123bc (Latin) finds the Cyrillic plate: %s" % doc)
        doc = plates("&plate=" + urllib.parse.quote("В456"))
        check(doc["total"] == 1 and doc["plates"][0]["camera"] == 2, "search В456 (Cyrillic) finds CAM2's")
        doc = plates("&plate=" + urllib.parse.quote("k777oo"))
        check(doc["total"] == 1 and doc["plates"][0]["plate"] == "K777OO 99", "search k777oo, lower case")
        doc = plates("&plate=" + urllib.parse.quote("t3?1"))
        check(doc["total"] == 1 and doc["plates"][0]["camera"] == 3, "search with ? finds CAM3's posted plate")
        for q, want in (("a*77", [PLATE_RU]), ("K7*", ["K777OO 99"]), ("*99", ["В456ЕК 99", "K777OO 99"]), ("123*", [])):
            doc = plates("&plate=" + urllib.parse.quote(q))
            got = [p["plate"] for p in doc["plates"]]
            check(got == want, "search %s, the whole plate's pattern: %s" % (q, got))
        doc = plates("&camera=1")
        check(doc["total"] == 2 and all(p["camera"] == 1 for p in doc["plates"]), "CAM1's two")
        doc = plates("&order=asc")
        check(doc["total"] == 9 and doc["plates"][0]["plate"] == PLATE_RU, "oldest first")
        st, _, _ = api.json("GET", "/api/v1/ai/plates?from=10&to=5")
        check(st == 400, "a bad range refused")
        st, _, doc = api.json("GET", "/api/v1/ai/plates?from=%d&to=%d" % (t_from - 7200, t_from - 3600))
        check(st == 200 and doc["total"] == 0, "none an hour before")
        doc = plates("&plate=" + urllib.parse.quote("a123bc"))
        check(doc["plates"] and doc["plates"][0]["recorded"] is True, "CAM1's plate fell in its recording")

        # a picture of each of CAM1's plates (snapshot_on_event), found with it
        check(wait_for(lambda: all(p.get("snapshot", "").endswith("_plate.jpg") for p in plates("&camera=1")["plates"]),
                       10), "CAM1's plates have their pictures: %s" % plates("&camera=1")["plates"])
        snap = plates("&camera=1")["plates"][0].get("snapshot")
        if snap:
            st, _, body = api.call("GET", "/api/v1/snapshots/" + snap)
            check(st == 200 and body[:2] == b"\xff\xd8", "the picture is a JPEG")

        # the store's event log: plate events with their text; the AI search
        st, _, doc = api.json("GET", "/api/v1/record/events?type=plate&from=%d&to=%d" % (t_from, time.time() + 5))
        texts = sorted(e.get("plate", "") for e in doc.get("events", [])) if st == 200 else []
        check(texts == sorted([PLATE_RU, "K777OO 99", PLATE_FEED, "X999XX", "X999XX", "M808MM 08", PLATE_RESTART,
                               PLATE_LEGACY, "Т321УХ 777"]),
              "record/events: nine plate events with their text: %s" % texts)
        st, _, doc = api.json("GET", "/api/v1/ai/plates?from=%d&to=%d&plate=x999xx" % (t_from, int(time.time()) + 5))
        marks = sorted(bool(p.get("unconfirmed")) for p in doc.get("plates", [])) if st == 200 else []
        check(marks == [False, True], "the store keeps which X999XX was the guess: %s" % marks)
        st, _, doc = api.json("GET", "/api/v1/ai/events?type=plate&from=%d&to=%d" % (t_from, time.time() + 5))
        check(st == 200 and doc["total"] == 9 and all(e["type"] == "plate" and e.get("plate") for e in doc["events"]),
              "ai/events: the plates as events of kind plate")

        # ---- the alarm for a listed plate: only A123BC77's
        st, _, doc = api.json("GET", "/api/v1/alarms?recent=50")
        rec_al = [a for a in doc.get("recent", []) if a["source"] == "plate"] if st == 200 else []
        starts = sorted((a["camera"], a["detail"]) for a in rec_al if a["state"] == "start")
        check(starts == [(1, PLATE_RU), (2, "X999XX")],
              "alarm plate: CAM1's listed plate and CAM2's X999XX once confirmed -- not for its guess: %s" % rec_al)
        check(wait_for(lambda: ws.find(lambda m: m["type"] == "alarm" and m["data"]["source"] == "plate"), 3),
              "WebSocket: the plate alarm")
        st, _, doc = api.json("GET", "/api/v1/schema")
        check(st == 200 and "plates" in json.dumps(doc), "alarm_actions.plates in the schema")
    finally:
        if ws:
            ws.close()
        vd.terminate()
        try:
            vd.wait(10)
        except subprocess.TimeoutExpired:
            vd.kill()
        fake.terminate()
        fake.wait(5)
        http.shutdown()
        log.close()
        text = open(log_path, encoding="utf-8", errors="replace").read()
        print("---- vigild\n" + "\n".join(l for l in text.splitlines() if "plate" in l or "metadata" in l
                                         or "majestic" in l))
    if failures:
        print("FAILED: %d" % len(failures))
        sys.exit(1)
    print("PASS")


if __name__ == "__main__":
    main()
