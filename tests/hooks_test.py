#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""End-to-end test of the webhooks (docs/api.md, Webhooks).

    hooks_test.py VIGILD CLIP

A fake HTTP server in this script that the hooks point at, and a fake
NETIP camera pushing alarms on command (netip_server.py --alarm-ctl).
Through the API: the token sealed and shown as ***; a rule naming a hook
that is not there refused, and a hook a rule names kept; Send test.
CAM1's motion with a rule sending to all hooks: ha (POST, bearer, a
picture, on_stop) gets a form with the alarm as JSON and the JPEG, then
the stop as plain JSON; get1 (GET, a URL template) the start only; flaky
(503 at first) is tried once more. A hook turned off gets nothing. Only
the standard library.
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
from urllib.parse import parse_qs, urlparse

from api_test import HASH, Api, check, failures, free_port, wait_for

HERE = os.path.dirname(os.path.abspath(__file__))
CAM_PASS = "camsecret"
TOKEN = "LongLived.T0ken-xyz"


class Hook(BaseHTTPRequestHandler):
    calls = []
    lock = threading.Lock()
    flaky = 0

    def log_message(self, *a):
        pass

    def handle_any(self):
        n = int(self.headers.get("Content-Length") or 0)
        body = self.rfile.read(n) if n else b""
        u = urlparse(self.path)
        call = {"method": self.command, "path": u.path, "query": parse_qs(u.query), "auth": self.headers.get("Authorization"),
                "type": self.headers.get("Content-Type", ""), "body": body, "fields": {}, "files": {}}
        if call["type"].startswith("multipart/"):
            msg = BytesParser(policy=HTTP).parsebytes(b"Content-Type: " + call["type"].encode() + b"\r\n\r\n" + body)
            for p in msg.iter_parts():
                name = p.get_param("name", header="content-disposition")
                data = p.get_payload(decode=True) or b""
                if p.get_filename():
                    call["files"][name] = {"filename": p.get_filename(), "type": p.get_content_type(), "data": data}
                else:
                    call["fields"][name] = data.decode("utf-8", "replace")
        code = 200
        if u.path == "/flaky":
            Hook.flaky += 1
            code = 503 if Hook.flaky == 1 else 200
        with Hook.lock:
            Hook.calls.append(call)
        self.send_response(code)
        self.send_header("Content-Length", "2")
        self.end_headers()
        self.wfile.write(b"ok")

    do_GET = do_POST = do_PUT = handle_any


def calls(path=None):
    with Hook.lock:
        return [c for c in Hook.calls if path is None or c["path"] == path]


def main():
    vigild, clip = sys.argv[1], sys.argv[2]
    tmp = tempfile.mkdtemp(prefix="vigil-hooks-", dir=os.getcwd())
    api_port, cam_port = free_port(), free_port()
    ctl = free_port(socket.SOCK_DGRAM)
    srv = HTTPServer(("127.0.0.1", 0), Hook)
    threading.Thread(target=srv.serve_forever, daemon=True).start()
    base = "http://127.0.0.1:%d" % srv.server_address[1]
    shadow = os.path.join(tmp, "shadow")
    with open(shadow, "w") as f:
        f.write("root:%s:19000:0:99999:7:::\n" % HASH)
    rec = os.path.join(tmp, "rec")
    os.makedirs(rec)
    cfg_path = os.path.join(tmp, "vigil.yaml")
    with open(cfg_path, "w") as f:
        f.write("cameras:\n  - url: %s\n    name: Gate\n"
                "record:\n  path: %s\n  allow_rootfs: true\n  chunk_mb: 4\n  pool_mb: 16\n"
                "api:\n  listen: 127.0.0.1:%d\n  auth: on\n  user: root\n  shadow: %s\n  users: %s\n"
                "onvif_server:\n  enabled: false\nnetip_server:\n  enabled: false\nrtsp_server:\n  enabled: false\n"
                "web:\n  listen: \"\"\n"
                % (json.dumps("netip://admin:%s@127.0.0.1:%d/" % (CAM_PASS, cam_port)), json.dumps(rec), api_port,
                   json.dumps(shadow),
                   json.dumps(os.path.join(tmp, "users.yaml"))))
    cam_log = open(os.path.join(tmp, "cam.log"), "w")
    cam = subprocess.Popen([sys.executable, os.path.join(HERE, "netip_server.py"), clip, "--port", str(cam_port),
                            "--password", CAM_PASS, "--alarm-ctl", str(ctl)], stdout=cam_log, stderr=subprocess.STDOUT)
    log_path = os.path.join(tmp, "vigild.log")
    time.sleep(0.5)
    vd = subprocess.Popen([vigild, "-f", cfg_path, "-t", "120"], stdout=open(log_path, "w"), stderr=subprocess.STDOUT)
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

        def hook_state(name):
            st, _, doc = api.json("GET", "/api/v1/network/services")
            return ([h for h in doc.get("hooks", []) if h.get("name") == name] or [{}])[0] if st == 200 else {}

        check(wait_for(live, 15), "the camera is live")
        check(wait_for(lambda: "alarm subscription" in open(cam_log.name).read(), 5), "vigild asked it for alarms")

        hooks = [
            {"name": "ha", "url": base + "/api/webhook/vigil", "auth": "bearer", "token": TOKEN, "snapshot": True,
             "on_stop": True},
            {"name": "get1", "url": base + "/get?e={event}&s={state}&n={name}&c={camera}", "method": "get"},
            {"name": "flaky", "url": base + "/flaky", "body": "{\"text\": \"{name}: {label} {state}\"}"},
            {"name": "off", "url": base + "/off", "enabled": False},
        ]
        st, _, err = api.json("PUT", "/api/v1/config/hooks", hooks)
        check(st == 200, "four hooks saved (%s %s)" % (st, err))
        st, _, doc = api.json("GET", "/api/v1/config/hooks")
        check(st == 200 and doc[0]["token"] == "***" and doc[1]["method"] == "get" and doc[2]["timeout"] == 10,
              "GET /config/hooks: the token as ***, the defaults: %s" % doc)
        raw = open(cfg_path).read()
        check(TOKEN not in raw and "enc:v1:" in raw, "the token sealed in the file")
        st, _, err = api.json("PUT", "/api/v1/config/alarm_rules",
                              [{"source": "motion", "camera": 1, "hook": "nope", "cooldown": 0}])
        check(st == 400, "a rule naming no hook refused (%s)" % st)
        st, _, err = api.json("PUT", "/api/v1/config/alarm_rules",
                              [{"source": "motion", "camera": 1, "hook": "all", "cooldown": 0}])
        check(st == 200, "the rule saved: every hook (%s %s)" % (st, err))
        check(wait_for(lambda: " applied" in vlog(), 5), "applied")

        # ---- Send test
        st, _, _ = api.json("POST", "/api/v1/network/hooks/ha/test")
        check(st == 202, "Send test: 202 (%s)" % st)
        check(wait_for(lambda: calls("/api/webhook/vigil"), 10), "the test request came")
        c = calls("/api/webhook/vigil")[0]
        doc = json.loads(c["body"] or b"{}")
        check(c["method"] == "POST" and c["auth"] == "Bearer " + TOKEN and c["type"] == "application/json" and
              doc.get("state") == "test" and doc.get("type") == "alarm",
              "POST, the bearer token, the alarm as JSON, state test: %s %s" % (c["auth"], doc))
        check(wait_for(lambda: hook_state("ha").get("ok") is True and hook_state("ha").get("result") == "HTTP 200", 5),
              "the page's last result: HTTP 200 (%s)" % hook_state("ha"))
        st, _, _ = api.json("POST", "/api/v1/network/hooks/nope/test")
        check(st == 404, "a test of no such hook: 404 (%s)" % st)

        # ---- an alarm
        time.sleep(1)
        with Hook.lock:
            Hook.calls.clear()
        netip("VideoMotion Start")
        check(wait_for(lambda: calls("/api/webhook/vigil") and calls("/get"), 20),
              "the start to ha and get1: %s" % [x["path"] for x in calls()])
        c = calls("/api/webhook/vigil")[0]
        ev = json.loads(c["fields"].get("event", "{}"))
        ph = c["files"].get("snapshot", {})
        check(c["type"].startswith("multipart/form-data") and ev.get("state") == "start" and ev.get("event") == "motion" and
              ev.get("camera") == 1 and ev.get("name") == "Gate" and ph.get("data", b"")[:2] == b"\xff\xd8" and
              ph.get("type") == "image/jpeg",
              "ha: a form, the alarm as the field event and the JPEG as snapshot: %s" % ev)
        g = calls("/get")[0]
        check(g["method"] == "GET" and g["query"].get("e") == ["motion"] and g["query"].get("s") == ["start"] and
              g["query"].get("n") == ["Gate"] and g["query"].get("c") == ["1"] and not g["body"],
              "get1: GET, the URL's placeholders filled: %s" % g["query"])
        check(wait_for(lambda: len(calls("/flaky")) >= 2, 15), "flaky: a 503, then tried once more (%d)" % len(calls("/flaky")))
        f = calls("/flaky")
        check(f and json.loads(f[-1]["body"]) == {"text": "Gate: Motion start"} and f[-1]["type"] == "application/json",
              "flaky: its template, filled: %r" % (f[-1]["body"] if f else None))
        check(wait_for(lambda: hook_state("flaky").get("ok") is True, 5), "flaky: ok at last (%s)" % hook_state("flaky"))
        check(not calls("/off"), "a hook turned off: nothing")

        # ---- its stop: to ha (on_stop) only, as plain JSON
        netip("VideoMotion Stop")
        check(wait_for(lambda: len(calls("/api/webhook/vigil")) >= 2, 15), "the stop to ha")
        time.sleep(1)
        s_ = calls("/api/webhook/vigil")[-1]
        check(s_["type"] == "application/json" and json.loads(s_["body"]).get("state") == "stop",
              "ha: the stop, as JSON without a picture: %s" % s_["body"][:200])
        check(len(calls("/get")) == 1 and len(calls("/flaky")) == 2, "get1 and flaky: no stop (no on_stop)")
        check(not any(TOKEN in l for l in vlog().splitlines()), "the token is in no log line")

        # ---- a hook a rule names cannot be removed
        st, _, err = api.json("PUT", "/api/v1/config/alarm_rules",
                              [{"source": "motion", "camera": 1, "hook": "get1", "cooldown": 0}])
        st2, _, err2 = api.json("PUT", "/api/v1/config/hooks", hooks[:1])
        check(st == 200 and st2 == 400 and "get1" in json.dumps(err2), "get1 named by a rule: kept (%s %s)" % (st2, err2))
    finally:
        vd.terminate()
        try:
            vd.wait(15)
        except subprocess.TimeoutExpired:
            vd.kill()
        cam.terminate()
        srv.shutdown()
        if failures:
            print("\n".join(l for l in open(log_path).read().splitlines()[-60:]))
    print("%d failure(s)" % len(failures))
    sys.exit(1 if failures else 0)


if __name__ == "__main__":
    main()
