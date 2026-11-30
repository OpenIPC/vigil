#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""End-to-end test of the AI pushes and the event images (src/core/ai_push.h,
src/core/ai_img.h).

    aiimg_test.py VIGILD CLIP

Fakes only, on 127.0.0.1: two netip_server.py cameras that accept
OPIntelAnalysePushImg and push records when told (--ai-ctl):
  CAM1  accepts every kind; whole records on msgid 2062
  CAM2  accepts CarPlate only (Face and FDR refused); records split over
        4000-byte messages on msgid 3001, the target before the frame
vigild records into the build tree with the images share on. Then: the
subscriptions, the msgid logged, a plate with both pictures found by the
plate search and the event search, its pictures over the API, the same
plate pushed again kept once, a person's pictures in the other order
with ImgType said, a split record, an unknown kind dropped, the status,
the API's refusals, the web interface's Playback showing the day's
pictures (with Chrome or Chromium; AIIMG_SHOTS=DIR keeps a screenshot),
and everything still there after a restart.
"""
import cgi
import io
import json
import os
import socket
import threading
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import subprocess
import sys
import tempfile
import time
import urllib.parse

from api_test import HASH, Api, check, failures, free_port, wait_for

HERE = os.path.dirname(os.path.abspath(__file__))
DATA = os.path.join(HERE, "data")
CAR = open(os.path.join(DATA, "ai_car_640x360.jpg"), "rb").read()
PLATE = open(os.path.join(DATA, "ai_plate_200x60.jpg"), "rb").read()
PERSON = open(os.path.join(DATA, "ai_person_640x360.jpg"), "rb").read()
PERSON_T = open(os.path.join(DATA, "ai_person_90x200.jpg"), "rb").read()


def free_udp_port():
    return free_port(socket.SOCK_DGRAM)


# ---- a stand-in for the OpenIPC Club's sample intake (docs/samples.md)
CLUB = {"enrolled": [], "samples": [], "token": "cd" * 32}


class Club(BaseHTTPRequestHandler):
    def reply(self, code, obj):
        b = json.dumps(obj).encode()
        self.send_response(code)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(b)))
        self.end_headers()
        self.wfile.write(b)

    def do_POST(self):
        body = self.rfile.read(int(self.headers.get("Content-Length", 0)))
        if self.path == "/api/v1/samples/enrol":
            form = urllib.parse.parse_qs(body.decode())
            CLUB["enrolled"].append(form)
            if form.get("code") != ["data-test-0001"]:
                return self.reply(403, {"error": "that code is unknown"})
            return self.reply(200, {"camera": "k-test0001", "token": CLUB["token"]})
        if self.path == "/api/v1/samples":
            if self.headers.get("Authorization") != "Bearer " + CLUB["token"]:
                return self.reply(401, {"error": "unknown token"})
            fs = cgi.FieldStorage(fp=io.BytesIO(body), environ={"REQUEST_METHOD": "POST", "CONTENT_TYPE":
                                  self.headers["Content-Type"], "CONTENT_LENGTH": str(len(body))})
            s = {"files": {}}
            for item in fs.list:
                if item.name == "sample":
                    s["doc"] = json.loads(item.value)
                else:
                    s["files"][item.filename] = item.value
            CLUB["samples"].append(s)
            return self.reply(201, {"id": "s-%010d" % len(CLUB["samples"])})
        self.reply(404, {"error": "no"})

    def log_message(self, *a):
        pass


def browser(port, tmp):
    import webui_test as WU
    exe = WU.find_chrome()
    if not exe:
        print("skip: no Chrome or Chromium for the web interface's pictures")
        return
    c = WU.Chrome(exe, tmp, 1280, 800)
    try:
        c.go("http://127.0.0.1:%d/" % port)
        c.wait("location.pathname === '/login' && !!document.querySelector('#password')")
        c.js("document.querySelector('#user').value='root'; document.querySelector('#password').value='secret';"
             "document.querySelector('form').submit()")
        check(c.wait("location.pathname === '/' && window.VG && VG.me && VG.me.user === 'root'"), "browser: logged in")
        c.js("VG.store('pb-cam', 1); location.hash = '#/playback'")
        n = c.wait("(() => { const i = [...document.querySelectorAll('img[src*=\"/ai/images/\"]')];"
                   " return i.length && i.every(x => x.complete && x.naturalWidth > 0) ? i.length : 0; })()", 15)
        check(c.wait("[...document.querySelectorAll('button[title=Right]')].length >= 2", 10),
              "browser: each detection can be marked right or wrong")
        check(c.wait("document.body.textContent.includes('= A123BD')", 10),
              "browser: the plate's corrected text shown under it")
        check(n == 2, "browser: Playback shows CAM1's two detections' pictures under the day's bar (%s)" % n)
        shots = os.environ.get("AIIMG_SHOTS")
        if shots:
            os.makedirs(shots, exist_ok=True)
            c.shot(os.path.join(shots, "webui-playback-pictures.png"))
        check(not c.errors, "browser: no script errors (%s)" % c.errors)
    finally:
        c.close()


def main():
    vigild, clip = sys.argv[1], sys.argv[2]
    tmp = tempfile.mkdtemp(prefix="vigil-aiimg-", dir=os.getcwd())
    api_port, web_port, cam1, cam2 = free_port(), free_port(), free_port(), free_port()
    ctl1, ctl2 = free_udp_port(), free_udp_port()
    shadow = os.path.join(tmp, "shadow")
    with open(shadow, "w") as f:
        f.write("root:%s:19000:0:99999:7:::\n" % HASH)
    rec = os.path.join(tmp, "disk", "rec")
    os.makedirs(rec)
    onvif = ['    onvif_url: "http://127.0.0.1:%d/onvif/device_service"\n' % free_port() for _ in range(2)]
    cfg_path = os.path.join(tmp, "vigil.yaml")
    with open(cfg_path, "w") as f:
        f.write("cameras:\n"
                "  - url: \"netip://admin:@127.0.0.1:%d/?ch=0\"\n%s"
                "    ai_push: all\n"
                "  - url: \"netip://admin:@127.0.0.1:%d/?ch=0\"\n%s"
                "    ai_push: all\n"
                "record:\n  path: %s\n  allow_rootfs: true\n  chunk_mb: 4\n  pool_mb: 16\n  images_pct: 1\n"
                "api:\n  listen: 127.0.0.1:%d\n  auth: on\n  user: root\n  shadow: %s\n  users: %s\n"
                "onvif_server:\n  enabled: false\n"
                "netip_server:\n  enabled: false\n"
                "rtsp_server:\n  enabled: false\n"
                "web:\n  listen: \"127.0.0.1:%d\"\n"
                % (cam1, onvif[0], cam2, onvif[1], json.dumps(rec), api_port, json.dumps(shadow),
                   json.dumps(os.path.join(tmp, "users.yaml")), web_port))

    cam_logs = [os.path.join(tmp, "cam1.log"), os.path.join(tmp, "cam2.log")]
    fakes = [
        subprocess.Popen([sys.executable, os.path.join(HERE, "netip_server.py"), clip, "--port", str(cam1),
                          "--fps", "10", "--ai", "all", "--ai-ctl", str(ctl1)],
                         stdout=open(cam_logs[0], "w"), stderr=subprocess.STDOUT),
        subprocess.Popen([sys.executable, os.path.join(HERE, "netip_server.py"), clip, "--port", str(cam2),
                          "--fps", "10", "--ai", "CarPlate", "--ai-ctl", str(ctl2), "--ai-msgid", "3001",
                          "--ai-split", "4000"],
                         stdout=open(cam_logs[1], "w"), stderr=subprocess.STDOUT),
    ]
    log_path = os.path.join(tmp, "vigild.log")
    time.sleep(0.5)
    udp = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)

    def push(cam, what):
        udp.sendto(what.encode(), ("127.0.0.1", ctl1 if cam == 1 else ctl2))

    club = ThreadingHTTPServer(("127.0.0.1", 0), Club)
    threading.Thread(target=club.serve_forever, daemon=True).start()
    env = dict(os.environ, VIGIL_SAMPLES_HOLD="0", VIGIL_SAMPLES_TICK="1")

    def start():
        return subprocess.Popen([vigild, "-f", cfg_path, "-t", "120"], stdout=open(log_path, "a"),
                                stderr=subprocess.STDOUT, env=env)

    def vlog():
        return open(log_path, encoding="utf-8", errors="replace").read()

    def cam_said(i):
        return open(cam_logs[i - 1], encoding="utf-8", errors="replace").read()

    vd = start()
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

        # ---- the subscriptions
        check(wait_for(lambda: all("AI subscription %s Start mask 3 -> 100" % k in cam_said(1)
                                   for k in ("CarPlate", "HumanDetection", "Face")), 30),
              "CAM1: CarPlate, HumanDetection and Face asked for with both pictures, accepted")
        check(wait_for(lambda: "AI subscription Face Start mask 3 -> 607" in cam_said(2) and
                       "AI subscription FDR Start mask 3 -> 607" in cam_said(2), 30),
              "CAM2: Face refused, then FDR asked for and refused")
        check(wait_for(lambda: "CAM2 127.0.0.1: the camera does not push Face pictures" in vlog() and
                       "asked again in an hour" in vlog(), 5), "the refusal logged, with when it is asked again")
        check(wait_for(lambda: "CAM1 127.0.0.1: the camera pushes its CarPlate detections with pictures" in vlog(), 5),
              "CAM1's acceptance logged")
        check(wait_for(lambda: "event images: in " in vlog(), 10), "the images share open")
        st = q("/api/v1/record/status").get("images", {})
        check(st.get("ready") is True and st.get("percent") == 1 and
              st.get("path", "").endswith("/disk/vigil-images") and st.get("limit_bytes", 0) > 0,
              "record/status: the share, beside the recording directory: %s" % st)

        # ---- a plate, both pictures, whole records on 2062
        push(1, "plate text=A123BC color=0 conf=95 obj=car-1")
        check(wait_for(lambda: "records arrive as msgid 2062" in vlog(), 5), "the push's msgid logged")

        def plates(extra=""):
            return q("/api/v1/ai/plates?%s%s" % (span(), extra))

        check(wait_for(lambda: any(p.get("image") for p in plates().get("plates", [])), 10),
              "the plate search has the plate with its pictures: %s" % plates())
        pl = [p for p in plates().get("plates", []) if p.get("image")]
        img = pl[0]["image"] if pl else 0
        check(pl and pl[0]["plate"] == "A123BC" and pl[0]["camera"] == 1 and pl[0].get("confidence") == 95 and
              sorted(pl[0].get("pictures", [])) == ["full", "target"], "the plate's fields: %s" % pl)
        doc = q("/api/v1/ai/images/%d" % img)
        check(doc.get("kind") == "plate" and doc.get("plate") == "A123BC" and doc.get("plate_color") == "blue" and
              doc.get("box") == {"x": 270, "y": 255, "w": 100, "h": 30} and
              doc.get("pictures", {}).get("full", {}).get("width") == 640 and
              doc.get("pictures", {}).get("target", {}).get("width") == 200 and doc.get("object") == "car-1",
              "the detection: kind, plate, colour, box, sizes: %s" % doc)
        st, hdr, body = api.call("GET", "/api/v1/ai/images/%d/image?kind=full" % img)
        check(st == 200 and body == CAR, "its frame over the API, as the camera sent it (%s, %d bytes)" % (st, len(body)))
        st, hdr, body = api.call("GET", "/api/v1/ai/images/%d/image" % img)
        check(st == 200 and body == PLATE, "its target by default (%s)" % st)
        doc = q("/api/v1/ai/events?type=plate&" + span())
        check(any(e.get("image") == img for e in doc.get("events", [])), "the event search ties the plate to them")
        doc = q("/api/v1/ai/events?type=vehicle&" + span())
        check(doc.get("total", 0) == 0, "a plate push is no vehicle event of its own")

        # ---- the same plate again (the camera tracks the car): kept once
        for _ in range(3):
            push(1, "plate text=A123BC obj=car-1")
            time.sleep(0.3)
        time.sleep(2.5)
        doc = q("/api/v1/ai/images?kind=plate&" + span())
        check(doc.get("total") == 1, "the same plate again and again: one detection kept (%s)" % doc.get("total"))
        check(plates().get("total") == 1, "and one plate event")

        # ---- a person: target first, ImgType said
        push(1, "human obj=p-7 order=target,full said=1")
        check(wait_for(lambda: any(e.get("image") for e in q("/api/v1/ai/events?type=human&" + span()).get("events", [])),
                       10), "a person: an event with its pictures")
        ev = [e for e in q("/api/v1/ai/events?type=human&" + span()).get("events", []) if e.get("image")]
        if ev:
            st, _, body = api.call("GET", "/api/v1/ai/images/%d/image?kind=target" % ev[0]["image"])
            check(st == 200 and body == PERSON_T, "the person's crop is the target, whatever the order")
            st, _, body = api.call("GET", "/api/v1/ai/images/%d/image?kind=full" % ev[0]["image"])
            check(st == 200 and body == PERSON, "and the frame the frame")

        # ---- CAM2: split records on another msgid, the crop first, the new schema
        push(2, "plate text=XYZ789 schema=new order=target,full obj=car-2")
        check(wait_for(lambda: "records arrive as msgid 3001" in vlog(), 5), "CAM2's msgid logged")
        check(wait_for(lambda: plates("&camera=2").get("total") == 1 and plates("&camera=2")["plates"][0].get("image"),
                       10), "CAM2's plate from records split over messages: %s" % plates("&camera=2"))
        p2 = plates("&camera=2").get("plates", [{}])[0]
        if p2.get("image"):
            st, _, body = api.call("GET", "/api/v1/ai/images/%d/image?kind=full" % p2["image"])
            check(st == 200 and body == CAR, "reassembled: the frame whole")
            st, _, body = api.call("GET", "/api/v1/ai/images/%d/image?kind=target" % p2["image"])
            check(st == 200 and body == PLATE, "and the crop")
        push(2, "human obj=x")
        time.sleep(1.5)
        check("AI push human" not in cam_said(2), "CAM2 pushes no person: it was not subscribed")

        # ---- an unknown kind: said once, dropped
        push(1, "odd obj=o-1")
        push(1, "odd obj=o-2")
        check(wait_for(lambda: 'AI push of a kind vigil does not know ("SmokeDetection"): dropped' in vlog(), 6),
              "an unknown kind said")
        time.sleep(1)
        check(vlog().count("SmokeDetection") == 1, "once")

        # ---- the list, the status, the refusals
        doc = q("/api/v1/ai/images?" + span())
        kinds = sorted(i["kind"] for i in doc.get("images", []))
        check(doc.get("total") == 3 and kinds == ["human", "plate", "plate"], "three detections kept: %s" % kinds)
        doc = q("/api/v1/ai/images?camera=2&" + span())
        check(doc.get("total") == 1, "CAM2's")
        st = q("/api/v1/record/status").get("images", {})
        check(st.get("detections") == 3 and st.get("used_bytes", 0) > len(CAR) * 3 and st.get("days") == 1 and
              st.get("kept") == 3, "record/status counts them: %s" % st)
        for path, want in (("/api/v1/ai/images/%d" % (img + 50), 404), ("/api/v1/ai/images/12", 404),
                           ("/api/v1/ai/images/%d/image?kind=side" % img, 400),
                           ("/api/v1/ai/images?kind=cat&" + span(), 400), ("/api/v1/ai/images?from=5&to=1", 400)):
            s, _, _ = api.call("GET", path)
            check(s == want, "%s: %d (%d)" % (path, want, s))
        s, _, _ = api.call("POST", "/api/v1/ai/images")
        check(s == 405, "POST refused (%d)" % s)
        day = time.strftime("%Y/%m/%d")
        idx = os.path.join(tmp, "disk", "vigil-images", day, "index")
        check(os.path.exists(idx) and len(open(idx).read().splitlines()) == 3, "the day's index on the disk: %s" % idx)

        # ---- the owner's word on them, and the samples sent to train on
        person = [i for i in q("/api/v1/ai/images?kind=human&" + span()).get("images", [])]
        check(len(person) == 1, "the person to label")
        s, _, lab = api.json("PUT", "/api/v1/ai/images/%d/label" % img, {"plate": "A123BD"})
        check(s == 200 and lab.get("label") == {"plate": "A123BD"}, "a plate's right text kept (%s %s)" % (s, lab))
        if person:
            s, _, lab = api.json("PUT", "/api/v1/ai/images/%d/label" % person[0]["id"], {"verdict": "wrong"})
            check(s == 200 and lab.get("label") == {"verdict": "wrong"}, "a person marked wrong (%s %s)" % (s, lab))
            s, _, _ = api.json("PUT", "/api/v1/ai/images/%d/label" % person[0]["id"], {"plate": "X1"})
            check(s == 400, "a plate's text on a person refused (%d)" % s)
        s, _, _ = api.json("PUT", "/api/v1/ai/images/%d/label" % img, {"verdict": "maybe"})
        check(s == 400, "a verdict that is none refused (%d)" % s)
        s, _, _ = api.json("PUT", "/api/v1/ai/images/%d/label" % (img + 50), {"verdict": "right"})
        check(s == 404, "a label on no detection refused (%d)" % s)
        check(q("/api/v1/ai/images/%d" % img).get("label") == {"plate": "A123BD"}, "the label read back")
        s, _, _ = api.json("PUT", "/api/v1/config/samples", {"enabled": True, "code": "data-test-0001",
                           "server": "http://127.0.0.1:%d" % club.server_address[1], "budget_mb": 50})
        check(s == 200, "samples on, with a code (%d)" % s)
        check(wait_for(lambda: CLUB["enrolled"], 10), "the recorder enrols with the code")
        cfg = q("/api/v1/config/samples")
        check(wait_for(lambda: q("/api/v1/config/samples").get("token") == "***" and
                       q("/api/v1/config/samples").get("code") == "", 10),
              "the key kept sealed, the code spent: %s" % q("/api/v1/config/samples"))
        raw = open(cfg_path).read()
        check(CLUB["token"] not in raw, "the key is not in the file in the clear")

        def sent(kind):
            return [x for x in CLUB["samples"] if x["doc"]["stages"][0]["labels"] == [kind]]

        check(wait_for(lambda: sent("plate") and sent("person"), 20),
              "the labelled plate and person sent: %s" % [(x["doc"]["stages"][0]["labels"], x["doc"]["trigger"],
                                                            sorted(x["files"])) for x in CLUB["samples"]])
        for x in sent("plate")[:1]:
            d = x["doc"]
            check([s["output"] for s in d["stages"]] == ["boxes", "text"] and d["stages"][1]["parent"] ==
                  {"stage": "s0", "item": 0} and d["stages"][1]["result"][0]["text"] == "A123BC",
                  "the plate: a box, and the camera's text on its crop: %s" % d["stages"])
            check({"stage": "s1", "item": 0, "value": {"text": "A123BD", "source": "owner"}} in d["labels"],
                  "with the owner's text as the Club's label: %s" % d["labels"])
            check(x["files"].get("frame.jpg") == CAR and x["files"].get("regions/1.jpg") == PLATE and
                  d["frame"]["file"] == "frame.jpg" and d["stages"][1]["input"] == {"file": "regions/1.jpg"},
                  "its frame and crop as the camera sent them: %s" % sorted(x["files"]))
            check(d["trigger"]["why"] == "labelled" and d["stages"][0]["model"]["name"] == "onboard-plate-box" and
                  len(d["stages"][0]["model"]["files"]["detector"]) == 64, "why, and the camera's detector named")
        for x in sent("person")[:1]:
            check({"stage": "s0", "item": 0, "value": {"verdict": "wrong", "source": "owner"}} in x["doc"]["labels"]
                  and x["files"].get("frame.jpg") == PERSON, "the person, marked wrong, with its frame")
        n_sent = len(CLUB["samples"])
        time.sleep(3)
        check(len(CLUB["samples"]) == n_sent, "each sent once (%d, then %d)" % (n_sent, len(CLUB["samples"])))
        st = q("/api/v1/samples")
        check(st.get("enabled") is True and st.get("enrolled") is True and st.get("sent", 0) >= 2,
              "GET /api/v1/samples: %s" % st)

        # ---- the web interface: Playback has the day's pictures, and their labels
        browser(web_port, tmp)

        # ---- a restart: all there
        vd.terminate()
        vd.wait(15)
        vd = start()
        check(wait_for(lambda: vlog().count("api: listening") >= 2, 10), "vigild again")
        check(wait_for(lambda: q("/api/v1/ai/images?" + span()).get("total") == 3, 10), "after a restart: three")
        st, _, body = api.call("GET", "/api/v1/ai/images/%d/image?kind=full" % img)
        check(st == 200 and body == CAR, "the frame still there")
        check(wait_for(lambda: q("/api/v1/record/status").get("images", {}).get("detections") == 3, 10),
              "counted again from the days file")
    finally:
        vd.terminate()
        try:
            vd.wait(10)
        except subprocess.TimeoutExpired:
            vd.kill()
        for f in fakes:
            f.terminate()
            f.wait(5)
        club.shutdown()
        text = open(log_path, encoding="utf-8", errors="replace").read()
        print("---- vigild\n" + "\n".join(l for l in text.splitlines()
                                         if "AI" in l or "image" in l or "plate" in l or "human" in l))
    if failures:
        print("FAILED: %d" % len(failures))
        sys.exit(1)
    print("PASS")


if __name__ == "__main__":
    main()
