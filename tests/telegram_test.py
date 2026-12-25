#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""End-to-end test of the Telegram bot (docs/api.md, Alarms: telegram).

    telegram_test.py VIGILD CLIP

A fake Bot API server in this script (telegram.api pointed at it) and a
fake NETIP camera pushing alarms on command (netip_server.py --alarm-ctl).
Through the API: the token sealed and shown as ***; Send test message;
CAM1's motion with a rule that has Telegram and Record on: a picture with
the alarm as its caption to each chat, then a clip of the recording
(sendVideo, an MP4); Telegram turned off: nothing sent; a token the server
refuses: the page's last result says Unauthorized. Only the standard
library.
"""
import json
import os
import socket
import subprocess
import sys
import tempfile
import threading
import time
from email.parser import BytesParser
from email.policy import HTTP
from http.server import BaseHTTPRequestHandler, HTTPServer

from api_test import HASH, Api, check, failures, free_port, wait_for

HERE = os.path.dirname(os.path.abspath(__file__))
CAM_PASS = "camsecret"
TOKEN = "123456:AAtestTOKEN_x-y"


class Bot(BaseHTTPRequestHandler):
    calls = []
    lock = threading.Lock()

    def log_message(self, *a):
        pass

    def do_POST(self):
        n = int(self.headers.get("Content-Length") or 0)
        body = self.rfile.read(n)
        parts = self.path.split("/")
        token, method = (parts[1][3:], parts[2]) if len(parts) >= 3 and parts[1].startswith("bot") else ("", "")
        msg = BytesParser(policy=HTTP).parsebytes(b"Content-Type: " + self.headers.get("Content-Type", "").encode() +
                                                  b"\r\n\r\n" + body)
        fields, files = {}, {}
        for p in msg.iter_parts() if msg.is_multipart() else []:
            name = p.get_param("name", header="content-disposition")
            data = p.get_payload(decode=True) or b""
            if p.get_filename():
                files[name] = {"filename": p.get_filename(), "type": p.get_content_type(), "data": data}
            else:
                fields[name] = data.decode("utf-8", "replace")
        with Bot.lock:
            Bot.calls.append({"token": token, "method": method, "fields": fields, "files": files})
        if token != TOKEN:
            out, code = {"ok": False, "error_code": 401, "description": "Unauthorized"}, 401
        else:
            out, code = {"ok": True, "result": {"message_id": len(Bot.calls)}}, 200
        b = json.dumps(out).encode()
        self.send_response(code)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(b)))
        self.end_headers()
        self.wfile.write(b)


def calls(method=None):
    with Bot.lock:
        return [c for c in Bot.calls if method is None or c["method"] == method]


def main():
    vigild, clip = sys.argv[1], sys.argv[2]
    tmp = tempfile.mkdtemp(prefix="vigil-telegram-", dir=os.getcwd())
    api_port, cam_port = free_port(), free_port()
    ctl = free_port(socket.SOCK_DGRAM)
    bot = HTTPServer(("127.0.0.1", 0), Bot)
    threading.Thread(target=bot.serve_forever, daemon=True).start()
    shadow = os.path.join(tmp, "shadow")
    with open(shadow, "w") as f:
        f.write("root:%s:19000:0:99999:7:::\n" % HASH)
    rec = os.path.join(tmp, "rec")
    os.makedirs(rec)
    cfg_path = os.path.join(tmp, "vigil.yaml")
    with open(cfg_path, "w") as f:
        f.write("cameras:\n  - url: %s\n    name: Gate\n"
                "record:\n  path: %s\n  allow_rootfs: true\n  chunk_mb: 4\n  pool_mb: 16\n  pre_s: 2\n"
                "schedule:\n  - camera: 1\n%s"
                "telegram:\n  enabled: true\n  token: \"%s\"\n  chats: \"111, @nvr_alarms\"\n  photo: true\n"
                "  clip: 4\n  api: http://127.0.0.1:%d\n"
                "api:\n  listen: 127.0.0.1:%d\n  auth: on\n  user: root\n  shadow: %s\n  users: %s\n"
                "onvif_server:\n  enabled: false\nnetip_server:\n  enabled: false\nrtsp_server:\n  enabled: false\n"
                "web:\n  listen: \"\"\n"
                % (json.dumps("netip://admin:%s@127.0.0.1:%d/" % (CAM_PASS, cam_port)), json.dumps(rec),
                   "".join("    %s: %s\n" % (d, "M" * 48) for d in ("mon", "tue", "wed", "thu", "fri", "sat", "sun")),
                   TOKEN, bot.server_address[1], api_port, json.dumps(shadow),
                   json.dumps(os.path.join(tmp, "users.yaml"))))
    cam_log = open(os.path.join(tmp, "cam.log"), "w")
    cam = subprocess.Popen([sys.executable, os.path.join(HERE, "netip_server.py"), clip, "--port", str(cam_port),
                            "--password", CAM_PASS, "--alarm-ctl", str(ctl)], stdout=cam_log, stderr=subprocess.STDOUT)
    log_path = os.path.join(tmp, "vigild.log")
    time.sleep(0.5)
    vd = subprocess.Popen([vigild, "-f", cfg_path, "-t", "150"], stdout=open(log_path, "w"), stderr=subprocess.STDOUT)
    udp = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)

    def netip(cmd):
        udp.sendto(cmd.encode(), ("127.0.0.1", ctl))

    def vlog():
        return open(log_path).read()

    try:
        if not check(wait_for(lambda: "api: listening" in vlog(), 30), "vigild serves the API"):
            sys.exit(1)                 # a plain return would count as passed
        api = Api(api_port)

        def live():
            st, _, doc = api.json("GET", "/api/v1/status")
            return st == 200 and doc["channels"] and doc["channels"][0]["live"]

        def tg_state():
            st, _, doc = api.json("GET", "/api/v1/network/services")
            return doc.get("telegram", {}) if st == 200 else {}

        check(wait_for(live, 15), "the camera is live")
        check(wait_for(lambda: "alarm subscription" in open(cam_log.name).read(), 5), "vigild asked it for alarms")

        # ---- the token: sealed in the file, *** through the API
        st, _, doc = api.json("GET", "/api/v1/config/telegram")
        check(st == 200 and doc["token"] == "***" and doc["chats"] == "111, @nvr_alarms" and doc["clip"] == 4,
              "GET /config/telegram: the token as ***: %s" % doc)
        st, _, err = api.json("PUT", "/api/v1/config/telegram", dict(doc, chats="111, not a chat"))
        check(st == 400, "a chat that is neither an id nor an @name refused")
        st, _, err = api.json("PUT", "/api/v1/config/telegram", dict(doc, token="no-colon"))
        check(st == 400, "a token not shaped as @BotFather's refused")

        # ---- Send test message
        st, _, _ = api.json("POST", "/api/v1/network/telegram/test")
        check(st == 202, "Send test message: 202 (%s)" % st)
        check(wait_for(lambda: len(calls("sendMessage")) >= 2, 10), "the test message went to both chats")
        m = calls("sendMessage")[:2]
        check(sorted(c["fields"].get("chat_id") for c in m) == ["111", "@nvr_alarms"] and
              all("test message" in c["fields"].get("text", "") and c["token"] == TOKEN for c in m),
              "to 111 and @nvr_alarms, through the bot: %s" % [c["fields"] for c in m])
        check(wait_for(lambda: tg_state().get("ok") is True, 5), "the page's last result: ok (%s)" % tg_state())

        # ---- an alarm: its picture with the alarm as the caption, then a clip
        st, _, err = api.json("PUT", "/api/v1/config/alarm_rules",
                              [{"source": "motion", "camera": 1, "telegram": True, "record": True, "cooldown": 0}])
        check(st == 200, "the rule saved (%s %s)" % (st, err))
        check(wait_for(lambda: " applied" in vlog(), 5), "applied")
        time.sleep(4)                   # some recording before the alarm (record.pre_s)
        Bot.calls.clear()
        netip("VideoMotion Start")
        check(wait_for(lambda: len(calls("sendPhoto")) >= 2, 20), "a picture to each chat: %s" %
              [c["method"] for c in calls()])
        for c in calls("sendPhoto")[:2]:
            ph = c["files"].get("photo", {})
            check("Gate" in c["fields"].get("caption", "") and "Motion" in c["fields"].get("caption", "") and
                  ph.get("data", b"")[:2] == b"\xff\xd8" and ph.get("type") == "image/jpeg",
                  "chat %s: a JPEG, captioned with the alarm: %r" % (c["fields"].get("chat_id"),
                                                                     c["fields"].get("caption")))
        t0 = int(time.time())
        if not check(wait_for(lambda: len(calls("sendVideo")) >= 2, 40), "then the clip to each chat: %s" %
                     [c["method"] for c in calls()]):
            for s_ in (0, 1):
                print("spans stream %d:" % s_, api.json("GET", "/api/v1/record/spans?camera=1&stream=%d&from=%d&to=%d"
                                                         % (s_, t0 - 120, t0 + 60))[2])
        v = calls("sendVideo")[:1]
        if v:
            d = v[0]["files"].get("video", {}).get("data", b"")
            check(d[4:8] == b"ftyp" and len(d) > 10000 and v[0]["files"]["video"]["type"] == "video/mp4" and
                  "clip" in v[0]["fields"].get("caption", ""),
                  "an MP4 of %d bytes, captioned as a clip: %r" % (len(d), v[0]["fields"].get("caption")))
        netip("VideoMotion Stop")
        check(not any(TOKEN in l for l in vlog().splitlines()), "the token is in no log line")

        # ---- Telegram off: nothing goes
        st, _, cur = api.json("GET", "/api/v1/config/telegram")
        st, _, _ = api.json("PUT", "/api/v1/config/telegram", dict(cur, enabled=False))
        check(st == 200, "Telegram turned off (%s %s)" % (st, _))
        time.sleep(1)
        n = len(calls())
        netip("VideoMotion Start")
        time.sleep(4)
        netip("VideoMotion Stop")
        check(len(calls()) == n and "not sent (Telegram is off" in vlog(), "off: the alarm sends nothing")

        # ---- a token the server refuses
        st, _, _ = api.json("PUT", "/api/v1/config/telegram", dict(cur, enabled=True, token="999:refused"))
        check(st == 200, "another token")
        api.json("POST", "/api/v1/network/telegram/test")
        check(wait_for(lambda: tg_state().get("ok") is False and "Unauthorized" in tg_state().get("result", ""), 10),
              "refused: the page says Unauthorized (%s)" % tg_state())
        check("999:refused" not in json.dumps(tg_state()), "and not the token")
    finally:
        vd.terminate()
        try:
            vd.wait(15)
        except subprocess.TimeoutExpired:
            vd.kill()
        cam.terminate()
        bot.shutdown()
        if failures:
            print("\n".join(l for l in open(log_path).read().splitlines()[-60:]))
    print("%d failure(s)" % len(failures))
    sys.exit(1 if failures else 0)


if __name__ == "__main__":
    main()
