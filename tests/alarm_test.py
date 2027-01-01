#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""End-to-end test of the alarm rules (src/core/alarm.h, docs/api.md Alarms).

    alarm_test.py VIGILD CLIP

Two fake NETIP cameras on 127.0.0.1 (netip_server.py): CAM1 with a PTZ head
(--ptz-log), CAM2 pushing alarms on command (--alarm-ctl). Beside them a
fake SMTP server and a fake alarm center, both in this script. The rules
are put through the API as the Alarm page puts them: CAM2's motion shows it
full screen, mails, posts to the alarm center, sends CAM1 to preset 3,
records CAM2 and is latched; CAM2's alarm input records it in the
schedule's motion hours. Then: the alarm listed with its actions, the
WebSocket's alarm messages, the mail (one for the burst), the posts, the
preset, the latched alarm after its stop, acknowledging it, the cooldown,
recording kept on by the alarm input, the snapshot attached to the mail,
and logins locked out as an alarm.
"""
import base64
import http.client
import json
import os
import socket
import subprocess
import sys
import tempfile
import threading
import time
from http.server import BaseHTTPRequestHandler, HTTPServer

from api_test import HASH, Api, WebSocket, check, failures, free_port, wait_for

HERE = os.path.dirname(os.path.abspath(__file__))
CAM_PASS = "camsecret"
ARMED = "A" * 48


class Smtp(threading.Thread):
    """Plain SMTP, enough for curl: every message's envelope and text."""

    def __init__(self):
        super().__init__(daemon=True)
        self.sock = socket.socket()
        self.sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.sock.bind(("127.0.0.1", 0))
        self.sock.listen(4)
        self.port = self.sock.getsockname()[1]
        self.mails = []

    def run(self):
        while True:
            try:
                c, _ = self.sock.accept()
            except OSError:
                return
            threading.Thread(target=self.serve, args=(c,), daemon=True).start()

    def serve(self, c):
        f = c.makefile("rb")
        c.sendall(b"220 fake smtp\r\n")
        rcpt, data = [], None
        for line in f:
            cmd = line.decode(errors="replace").strip()
            up = cmd.upper()
            if data is not None:
                if cmd == ".":
                    self.mails.append({"rcpt": rcpt, "text": "\n".join(data)})
                    rcpt, data = [], None
                    c.sendall(b"250 queued\r\n")
                else:
                    data.append(cmd)
            elif up.startswith("EHLO") or up.startswith("HELO"):
                c.sendall(b"250-fake\r\n250 OK\r\n")
            elif up.startswith("RCPT"):
                rcpt.append(cmd.split(":", 1)[1].strip(" <>"))
                c.sendall(b"250 OK\r\n")
            elif up.startswith("DATA"):
                data = []
                c.sendall(b"354 go on\r\n")
            elif up.startswith("QUIT"):
                c.sendall(b"221 bye\r\n")
                break
            else:
                c.sendall(b"250 OK\r\n")
        c.close()


class Center(BaseHTTPRequestHandler):
    posts = []

    def do_POST(self):
        n = int(self.headers.get("Content-Length", "0"))
        Center.posts.append(json.loads(self.rfile.read(n)))
        self.send_response(200)
        self.send_header("Content-Length", "0")
        self.end_headers()

    def log_message(self, *a):
        pass


def free_udp_port():
    return free_port(socket.SOCK_DGRAM)


def rule(source, camera, **kw):
    r = {"source": source, "camera": camera}
    r.update(kw)
    return r


def main():
    vigild, clip = sys.argv[1], sys.argv[2]
    tmp = tempfile.mkdtemp(prefix="vigil-alarm-", dir=os.getcwd())
    api_port, cam1_port, cam2_port, ctl = free_port(), free_port(), free_port(), free_udp_port()
    smtp = Smtp()
    smtp.start()
    center = HTTPServer(("127.0.0.1", 0), Center)
    threading.Thread(target=center.serve_forever, daemon=True).start()
    shadow = os.path.join(tmp, "shadow")
    with open(shadow, "w") as f:
        f.write("root:%s:19000:0:99999:7:::\n" % HASH)
    rec = os.path.join(tmp, "rec")
    os.makedirs(rec)
    cam1 = "netip://admin:%s@127.0.0.1:%d/" % (CAM_PASS, cam1_port)
    cam2 = "netip://admin:%s@127.0.0.1:%d/" % (CAM_PASS, cam2_port)
    cfg_path = os.path.join(tmp, "vigil.yaml")
    with open(cfg_path, "w") as f:
        f.write("cameras:\n"
                "  - url: %s\n"
                "    name: Gate\n"
                "  - url: %s\n"
                "    name: Yard\n"
                "record:\n  path: %s\n  allow_rootfs: true\n  chunk_mb: 4\n  pool_mb: 16\n"
                "schedule:\n  - camera: 2\n%s"
                "smtp:\n  enabled: true\n  server: 127.0.0.1\n  port: %d\n  security: none\n"
                "  from: nvr@example.org\n  to: owner@example.org\n"
                "alarm:\n  enabled: false\n  host: 127.0.0.1\n  port: %d\n  path: /alarms\n  interval: 0\n"
                "api:\n  listen: 127.0.0.1:%d\n  auth: on\n  user: root\n  shadow: %s\n  users: %s\n"
                "onvif_server:\n  enabled: false\n"
                "netip_server:\n  enabled: false\n"
                "rtsp_server:\n  enabled: false\n"
                "web:\n  listen: \"\"\n"
                % (json.dumps(cam1), json.dumps(cam2), json.dumps(rec),
                   "".join("    %s: %s\n" % (d, "M" * 48) for d in ("mon", "tue", "wed", "thu", "fri", "sat", "sun")),
                   smtp.port, center.server_address[1], api_port, json.dumps(shadow),
                   json.dumps(os.path.join(tmp, "users.yaml"))))

    ptz_log = os.path.join(tmp, "ptz.jsonl")
    logs = [open(os.path.join(tmp, n), "w") for n in ("cam1.log", "cam2.log")]
    cams = [subprocess.Popen([sys.executable, os.path.join(HERE, "netip_server.py"), clip, "--port", str(cam1_port),
                              "--password", CAM_PASS, "--ptz-log", ptz_log], stdout=logs[0], stderr=subprocess.STDOUT),
            subprocess.Popen([sys.executable, os.path.join(HERE, "netip_server.py"), clip, "--port", str(cam2_port),
                              "--password", CAM_PASS, "--alarm-ctl", str(ctl)], stdout=logs[1],
                             stderr=subprocess.STDOUT)]
    log_path = os.path.join(tmp, "vigild.log")
    log = open(log_path, "w")
    time.sleep(0.5)
    vd = subprocess.Popen([vigild, "-f", cfg_path, "-t", "150"], stdout=log, stderr=subprocess.STDOUT)
    udp = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)

    def netip(cmd):
        udp.sendto(cmd.encode(), ("127.0.0.1", ctl))

    def vlog():
        return open(log_path).read()

    def ptz_lines():
        try:
            return [json.loads(l) for l in open(ptz_log) if l.endswith("\n") and l.strip()]
        except OSError:
            return []

    ws = None
    try:
        if not check(wait_for(lambda: "api: listening" in vlog(), 30), "vigild serves the API"):
            sys.exit(1)                 # a plain return would count as passed
        api = Api(api_port)

        def alarms():
            st, _, doc = api.json("GET", "/api/v1/alarms")
            return doc if st == 200 else {"active": [], "recent": []}

        def active(source, camera):
            return [a for a in alarms()["active"] if a["source"] == source and a["camera"] == camera]

        def rec_state(ch):
            st, _, doc = api.json("GET", "/api/v1/status")
            return doc["channels"][ch - 1].get("rec_state") if st == 200 and len(doc["channels"]) >= ch else None

        def live(ch):
            st, _, doc = api.json("GET", "/api/v1/status")
            return st == 200 and len(doc["channels"]) >= ch and doc["channels"][ch - 1]["live"]

        check(wait_for(lambda: live(1) and live(2), 15), "both cameras live")
        check(wait_for(lambda: "alarm subscription" in open(logs[1].name).read(), 5),
              "CAM2 asked its camera for alarms")

        # ---- the rules, as the Alarm page saves them
        rules = [rule("motion", 2, popup=True, toast=True, mail=True, center=True, ptz_camera=1, ptz_preset="3",
                      record=True, latch=True, cooldown=20, snapshot=True),
                 rule("alarm_input", 2, toast=False, record=True),
                 rule("motion", 0, enabled=False)]
        st, _, err = api.json("PUT", "/api/v1/config/alarm_rules", rules)
        check(st == 200, "alarm_rules saved (%s %s)" % (st, err))
        st, _, err = api.json("PUT", "/api/v1/config/alarm_actions",
                              {"mail_to": "guard@example.org", "mail_interval": 10, "record_post": 3,
                               "popup_secs": 8})
        check(st == 200, "alarm_actions saved (%s %s)" % (st, err))
        st, _, err = api.json("PUT", "/api/v1/config/alarm_rules", [rule("flood", 0)])
        check(st == 400 and err["errors"][0]["path"] == "alarm_rules[0].source", "an unknown source refused")
        st, _, got = api.json("GET", "/api/v1/config/alarm_rules")
        check(st == 200 and len(got) == 3 and got[0]["mon"] == ARMED and got[0]["ptz_preset"] == "3",
              "read back: armed all week by default")
        check(wait_for(lambda: "configuration" in vlog() and " applied" in vlog(), 5), "applied")
        ws = WebSocket(api_port, api.auth)
        check(ws.status == 101, "WebSocket up")
        time.sleep(1)

        # ---- CAM2's motion: every action of its rule
        netip("VideoMotion Start")
        check(wait_for(lambda: active("motion", 2), 5), "CAM2 motion listed")
        a = (active("motion", 2) or [{}])[0]
        check(a.get("armed") and a.get("active") and a.get("latched") and not a.get("acknowledged") and
              set(a.get("actions", [])) == {"popup", "toast", "record", "snapshot", "mail", "center", "ptz"} and a.get("rule") == 0,
              "armed by CAM2's own rule, its actions ran: %s" % a)
        check(not active("motion", 1), "CAM1 has none")
        check(wait_for(lambda: ws.find(lambda m: m["type"] == "alarm" and m["data"]["state"] == "start" and
                                       m["data"]["source"] == "motion" and m["data"]["camera"] == 2), 3),
              "WebSocket: an alarm start")
        check(wait_for(lambda: any(p.get("type") == "alarm" and p.get("state") == "start" and p.get("camera") == 2 and
                                   p.get("device") for p in Center.posts), 5),
              "the alarm center got the start: %s" % Center.posts)
        check(wait_for(lambda: any(x["cmd"] == "GotoPreset" and x["preset"] == 3 for x in ptz_lines()), 5),
              "CAM1 went to preset 3: %s" % ptz_lines()[-3:])
        # A trouble mail (smtp.to) may come too: the alarm's is the one to mail_to.
        def alarm_mails():
            return [x for x in smtp.mails if x["rcpt"] == ["guard@example.org"]]
        check(wait_for(alarm_mails, 15), "a mail came")
        m = alarm_mails()[0] if alarm_mails() else {"rcpt": [], "text": ""}
        check(m["rcpt"] == ["guard@example.org"] and "D02-Yard: Motion" in m["text"],
              "to alarm_actions.mail_to, about CAM2's motion: %s %s" % (m["rcpt"], m["text"][-300:]))
        check("image/jpeg" in m["text"] and "motion" in m["text"].split("image/jpeg", 1)[-1][:300],
              "the rule's snapshot attached, named after the alarm")
        check(rec_state(2) in ("recording", "ready"), "CAM2 records in its motion hours (%s)" % rec_state(2))

        # ---- its stop: latched, still listed until acknowledged
        netip("VideoMotion Stop")
        check(wait_for(lambda: active("motion", 2) and not active("motion", 2)[0]["active"], 5),
              "after its stop: still listed (latched)")
        check(wait_for(lambda: any(p.get("state") == "stop" and p.get("camera") == 2 for p in Center.posts), 5),
              "the alarm center got the stop")
        aid = (active("motion", 2) or [{"id": 0}])[0]["id"]
        st, _, j = api.json("POST", "/api/v1/alarms/ack", {"id": aid + 1000})
        check(st == 404, "acknowledging an unknown id: 404 (%s)" % st)
        st, _, j = api.json("POST", "/api/v1/alarms/ack", {"id": "x"})
        check(st == 400, "a bad id: 400")
        st, _, j = api.json("POST", "/api/v1/alarms/ack", {"id": aid})
        check(st == 200 and j["acknowledged"] == 1 and not active("motion", 2), "acknowledged: gone (%s)" % j)
        check(wait_for(lambda: ws.find(lambda m: m["type"] == "alarm" and m["data"]["state"] == "ack" and
                                       m["data"]["id"] == aid and m["data"]["by"] == "root"), 3),
              "WebSocket: the acknowledgement, by root")
        rec_list = alarms()["recent"]
        check([r["state"] for r in rec_list[:3]] == ["ack", "stop", "start"] and rec_list[0]["id"] == aid,
              "the history, newest first: %s" % [(r["state"], r["source"]) for r in rec_list[:3]])

        # ---- within the cooldown: listed, no actions
        n_ptz, n_posts = len([x for x in ptz_lines() if x["cmd"] == "GotoPreset"]), len(Center.posts)
        netip("VideoMotion Start")
        check(wait_for(lambda: active("motion", 2), 5), "listed again")
        a = (active("motion", 2) or [{}])[0]
        check(a.get("cooldown") and a.get("actions") == [], "within the cooldown: no actions (%s)" % a)
        time.sleep(1.5)
        check(len([x for x in ptz_lines() if x["cmd"] == "GotoPreset"]) == n_ptz and len(Center.posts) == n_posts,
              "no preset, no post")
        # acknowledged while it goes on: still listed, no longer counted by Operation > Status
        def counted():
            return (api.json("GET", "/api/v1/system/stats")[2] or {}).get("alarms", {}).get("active")
        others = [x for x in alarms()["active"] if x["active"] and x["id"] != a.get("id")]
        check(wait_for(lambda: counted() == len(others) + 1, 6), "the status counts it (%s)" % counted())
        api.json("POST", "/api/v1/alarms/ack", {"id": a.get("id", 0)})
        check(active("motion", 2) and wait_for(lambda: counted() == len(others), 6),
              "acknowledged while it goes on: listed, not counted (%s)" % counted())
        netip("VideoMotion Stop")
        wait_for(lambda: not active("motion", 2), 5)
        netip("VideoMotion Start")
        wait_for(lambda: active("motion", 2), 5)
        netip("VideoMotion Stop")
        st, _, j = api.json("POST", "/api/v1/alarms/ack", {})
        # the camera's Stop may still be on its way: gone once it has come
        check(st == 200 and j["acknowledged"] >= 1 and wait_for(lambda: not alarms()["active"], 5),
              "acknowledge all: none left")

        # ---- the alarm input records CAM2 in its motion hours, record_post after
        check(wait_for(lambda: rec_state(2) == "waiting for motion", 12),
              "nothing going on: CAM2 waits for motion (%s)" % rec_state(2))
        netip("LocalAlarm Start")
        check(wait_for(lambda: rec_state(2) in ("recording", "ready"), 5),
              "the alarm input: CAM2 records (%s)" % rec_state(2))
        netip("LocalAlarm Stop")
        time.sleep(2)
        check(rec_state(2) in ("recording", "ready"), "on for record_post after it (%s)" % rec_state(2))
        # record.post_s (10 s) after the event, longer than record_post here
        check(wait_for(lambda: rec_state(2) == "waiting for motion", 15), "then waits again (%s)" % rec_state(2))

        # ---- a disabled rule for every camera: CAM1's motion does nothing
        st, _, _ = api.json("POST", "/api/v1/channels/1/events", {"events": ["motion"], "state": "start"})
        check(wait_for(lambda: active("motion", 1), 5) and not active("motion", 1)[0]["armed"],
              "CAM1's motion: listed, not armed (the rule for every camera is off)")
        api.json("POST", "/api/v1/channels/1/events", {"events": ["motion"], "state": "stop"})

        # ---- wrong passwords: the lockout is an alarm
        def guess():
            conn = http.client.HTTPConnection("127.0.0.1", api_port, timeout=10, source_address=("127.0.0.3", 0))
            tok = base64.b64encode(b"root:guess").decode()
            conn.request("GET", "/api/v1/status", headers={"Authorization": "Basic " + tok})
            conn.getresponse().read()
            conn.close()
        threads = [threading.Thread(target=guess) for _ in range(5)]
        for t in threads:
            t.start()
        for t in threads:
            t.join()
        check(wait_for(lambda: active("login_lockout", 0), 5) and
              active("login_lockout", 0)[0]["detail"] == "127.0.0.3" and not active("login_lockout", 0)[0]["armed"],
              "logins from 127.0.0.3 locked out: an alarm of the recorder's (no rule: not armed)")
    finally:
        if ws:
            ws.close()
        vd.terminate()
        try:
            vd.wait(10)
        except subprocess.TimeoutExpired:
            vd.kill()
        for p in cams:
            p.terminate()
            p.wait(5)
        log.close()
        center.shutdown()
        print("---- vigild\n" + "\n".join(l for l in open(log_path).read().splitlines()
                                          if "alarm" in l or "CAM" in l or "mail" in l))
    if failures:
        print("FAILED: %d" % len(failures))
        sys.exit(1)
    print("PASS")


if __name__ == "__main__":
    main()
