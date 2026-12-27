#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""End-to-end test of the cameras' detection settings and the AI endpoints
(docs/api.md, Detection and AI).

    detect_test.py VIGILD CLIP

Fakes only (never a real camera): channel 1 an XM camera over NETIP
(netip_server.py: Detect.* and SystemFunction, --detect-log), channel 2 a
NETIP camera without detection settings (--detect none), channel 3 an ONVIF
camera with an Analytics service (fake_onvif_analytics.py), channel 4 one
that behaves as XM's ONVIF does (answers OK, keeps its rules), channel 5 an
ONVIF camera without analytics, channel 6 one that lists the service but
answers GetRules with a fault (as OpenIPC's does). Then, through the API: what each can do and
how it is set; a motion region, sensitivity, a line and a field written
and read back, and what reached the fake cameras (only what was asked;
XM's EventHandler untouched); a camera that does not take what it is sent
reported as not verified; bad settings refused before anything is sent;
the permissions (cameras to change it, playback for the events and
statistics); events reported through the API found again by /ai/events
(from the alarm log: no disk here) and counted by /ai/stats. Only the
standard library.
"""
import base64
import json
import os
import socket
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.request
from test_ports import free_port                  # noqa: E402  one registry for parallel ctest

HERE = os.path.dirname(os.path.abspath(__file__))
# openssl passwd -6 -salt vigiltestsalt secret
HASH = ("$6$vigiltestsalt$YNf0cVVTPqcmB27N7LaoJSiqJTsS7DvT6GejoILXrgfuBwdj8rCp9"
        "lnFrtSM5TO4kEOwYmcBLCsL4TzvT5U4b1")

failures = []


def check(cond, what):
    print(("ok   " if cond else "FAIL ") + what, flush=True)
    if not cond:
        failures.append(what)
    return cond


def api(port, method, path, body=None, user="root", password="secret"):
    req = urllib.request.Request("http://127.0.0.1:%d%s" % (port, path), method=method,
                                 data=None if body is None else json.dumps(body).encode())
    req.add_header("Authorization", "Basic " + base64.b64encode(("%s:%s" % (user, password)).encode()).decode())
    req.add_header("Content-Type", "application/json")
    try:
        with urllib.request.urlopen(req, timeout=30) as r:
            return r.status, json.loads(r.read() or b"null")
    except urllib.error.HTTPError as e:
        try:
            return e.code, json.loads(e.read() or b"null")
        except ValueError:
            return e.code, None


def listening(port, secs=15):
    """The fake camera on `port` takes connections, within `secs`."""
    end = time.time() + secs
    while time.time() < end:
        try:
            socket.create_connection(("127.0.0.1", port), 1).close()
            return True
        except OSError:
            time.sleep(0.05)
    return False


def jlines(path):
    try:
        with open(path) as f:
            return [json.loads(line) for line in f if line.endswith("\n") and line.strip()]
    except OSError:
        return []


def main():
    vigild, clip = sys.argv[1], sys.argv[2]
    tmp = tempfile.mkdtemp(prefix="vigil-detect-", dir=os.getcwd())
    api_port, cam1, cam2, cam8 = free_port(), free_port(), free_port(), free_port()
    onv = [free_port() for _ in range(5)]
    shadow = os.path.join(tmp, "shadow")
    with open(shadow, "w") as f:
        f.write("root:%s:19000:0:99999:7:::\n" % HASH)
    cfg = os.path.join(tmp, "vigil.yaml")
    with open(cfg, "w") as f:
        f.write("cameras:\n"
                "  - url: \"netip://admin:cam@127.0.0.1:%d/?ch=0\"\n    name: Gate\n"
                "  - url: \"netip://admin:cam@127.0.0.1:%d/?ch=0\"\n    name: Old\n"
                "  - url: \"rtsp://admin:onv@127.0.0.1:9/a\"\n    name: Yard\n    events: \"off\"\n"
                "    onvif_url: \"http://127.0.0.1:%d/onvif/device_service\"\n"
                "  - url: \"rtsp://admin:onv@127.0.0.1:9/b\"\n    name: XMonvif\n    events: \"off\"\n"
                "    onvif_url: \"http://127.0.0.1:%d/onvif/device_service\"\n"
                "  - url: \"rtsp://admin:onv@127.0.0.1:9/c\"\n    name: Plain\n    events: \"off\"\n"
                "    onvif_url: \"http://127.0.0.1:%d/onvif/device_service\"\n"
                "  - url: \"rtsp://admin:onv@127.0.0.1:9/d\"\n    name: Openipc\n    events: \"off\"\n"
                "    onvif_url: \"http://127.0.0.1:%d/onvif/device_service\"\n"
                "  - url: \"rtsp://admin:onv@127.0.0.1:9/e\"\n    name: Broken\n    events: \"off\"\n"
                "    onvif_url: \"http://127.0.0.1:%d/onvif/device_service\"\n"
                "  - url: \"netip://admin:cam@127.0.0.1:%d/?ch=0\"\n    name: Denied\n"
                "api:\n  listen: 127.0.0.1:%d\n  shadow: %s\n  users: %s\n"
                "onvif_server:\n  enabled: false\nrtsp_server:\n  enabled: false\nnetip_server:\n  enabled: false\n"
                % (cam1, cam2, onv[0], onv[1], onv[2], onv[3], onv[4], cam8, api_port, json.dumps(shadow),
                   json.dumps(os.path.join(tmp, "users.yaml"))))
    dlog = os.path.join(tmp, "detect.log")
    procs = [subprocess.Popen([sys.executable, os.path.join(HERE, "netip_server.py"), clip, "--port", str(cam1),
                               "--password", "cam", "--detect-log", dlog, "--siren"],
                              stdout=open(os.path.join(tmp, "cam1.log"), "w"), stderr=subprocess.STDOUT),
             subprocess.Popen([sys.executable, os.path.join(HERE, "netip_server.py"), clip, "--port", str(cam2),
                               "--password", "cam", "--detect", "none"],
                              stdout=open(os.path.join(tmp, "cam2.log"), "w"), stderr=subprocess.STDOUT),
             subprocess.Popen([sys.executable, os.path.join(HERE, "netip_server.py"), clip, "--port", str(cam8),
                               "--password", "cam", "--detect", "denied"],
                              stdout=open(os.path.join(tmp, "cam8.log"), "w"), stderr=subprocess.STDOUT)]
    olog = [os.path.join(tmp, "onvif%d.log" % i) for i in range(5)]
    for i, extra in enumerate(([], ["--xm"], ["--no-analytics"], ["--no-rules"], ["--rules-error"])):
        procs.append(subprocess.Popen([sys.executable, os.path.join(HERE, "fake_onvif_analytics.py"),
                                       "--port", str(onv[i]), "--password", "onv", "--log", olog[i]] + extra,
                                      stdout=open(os.path.join(tmp, "onvif%d.out" % i), "w"),
                                      stderr=subprocess.STDOUT))
    # The fakes first: vigild answers at once, and a detection read is one
    # connection to the camera, with no retry, so a fake still starting
    # (a loaded CI runner) was "connect: Connection refused".
    for port, name in [(cam1, "cam1"), (cam2, "cam2"), (cam8, "cam8")] + [(onv[i], "onvif%d" % i) for i in range(5)]:
        if not listening(port):
            for pr in procs:
                pr.kill()
            check(False, "the fake %s listens on %d" % (name, port))
            print("%d failure(s)" % len(failures))
            sys.exit(1)
    vlog = os.path.join(tmp, "vigild.log")
    vd = subprocess.Popen([vigild, "-f", cfg, "-o", "none", "-t", "180"], stdout=open(vlog, "w"),
                          stderr=subprocess.STDOUT)
    try:
        end, st = time.time() + 30, 0
        while time.time() < end:
            try:
                st, _ = api(api_port, "GET", "/api/v1/status")
            except OSError:
                st = 0
            if st == 200:
                break
            time.sleep(0.2)
        if not check(st == 200, "vigild answers"):
            sys.exit(1)                 # a plain return would count as passed

        # ---- NETIP (XM) ----
        st, d = api(api_port, "GET", "/api/v1/channels/1/detection")
        check(st == 200 and d["state"] == "ready" and d["backend"] == "netip", "CAM1: ready over NETIP (%s)" % st)
        sup = set(d.get("supported", []))
        check(sup == {"motion", "human", "face", "vehicle", "line_crossing", "intrusion"},
              "CAM1 detects motion, people, faces, vehicles, lines, fields: %s" % sorted(sup))
        ed = d.get("editable", {})
        check(ed.get("motion_region") == {"columns": 22, "rows": 18} and ed.get("lines") == 4 and
              ed.get("lines_and_fields") == 4 and ed.get("sensitivity", {}).get("motion") == 20,
              "editable: a 22 x 18 grid, 4 rules, motion in steps of 20: %s" % json.dumps(ed))
        s = d.get("settings", {})
        check(s.get("sensitivity", {}).get("motion") == 40 and len(s.get("motion_region", [])) == 18 and
              s["motion_region"][0] == "1" * 22 and len(s.get("lines", [])) == 1 and
              "motion" in s.get("enabled", []), "as set: Level 3, every cell, one line")
        region = ["0" * 22] * 18
        region[2] = "1" * 11 + "0" * 11
        put = {"settings": {"enabled": ["motion", "human", "line_crossing", "intrusion"],
                            "sensitivity": {"motion": 80, "human": 100}, "motion_region": region,
                            "lines": [{"a": [0.1, 0.5], "b": [0.9, 0.5], "direction": "a_to_b"}],
                            "fields": [[[0.2, 0.2], [0.8, 0.2], [0.8, 0.8], [0.2, 0.8]]]}}
        st, d = api(api_port, "PUT", "/api/v1/channels/1/detection", put)
        check(st == 200 and d.get("verified") is True, "CAM1: written and read back (%s %s)"
              % (st, d.get("mismatch") if d else ""))
        s = d.get("settings", {}) if d else {}
        check(s.get("motion_region", [""] * 3)[2] == region[2] and s.get("sensitivity", {}).get("motion") == 80
              and len(s.get("fields", [])) == 1 and s["lines"][0]["direction"] == "a_to_b",
              "the answer is the camera's: the region, 80, the field, the direction")
        sets = jlines(dlog)
        names = [x["name"] for x in sets]
        check("Detect.MotionDetect" in names and "Detect.HumanDetection" in names and
              "Detect.FaceDetection" not in names, "the camera got MotionDetect and HumanDetection only: %s" % names)
        md = [x for x in sets if x["name"] == "Detect.MotionDetect"][-1]["value"][0]
        check(md["Level"] == 5 and md["Region"][2] == "0x000007FF" and md["Region"][0] == "0x00000000" and
              md["EventHandler"]["RecordLatch"] == 30, "MotionDetect: Level 5, the row as XM writes it, the "
              "EventHandler untouched")
        hd = [x for x in sets if x["name"] == "Detect.HumanDetection"][-1]["value"][0]
        r0, r1 = hd["PedRule"][0], hd["PedRule"][1]
        check(hd["Sensitivity"] == 3 and r0["RuleType"] == 0 and r0["RuleLine"]["AlarmDirect"] == 1 and
              r0["RuleLine"]["Pts"]["StartX"] == 819 and r1["RuleType"] == 1 and r1["RuleRegion"]["PtsNum"] == 4
              and r1["Enable"] is True and hd["PedRule"][2]["Enable"] is False,
              "HumanDetection: the line in slot 1, the area in slot 2, the rest off")
        n_sets = len(sets)
        st, d = api(api_port, "PUT", "/api/v1/channels/1/detection",
                    {"settings": {"lines": [{"a": [0, 0], "b": [1, 1]}] * 3, "fields": [[[0, 0], [1, 0], [1, 1]]] * 2}})
        check(st == 400 and "together" in d.get("error", ""), "five lines and fields where 4 fit: 400 (%s)"
              % (d.get("error") if d else st))
        st, d = api(api_port, "PUT", "/api/v1/channels/1/detection", {"settings": {"motion_region": ["1"]}})
        check(st == 400, "a region of the wrong shape: 400")
        check(len(jlines(dlog)) == n_sets, "nothing sent to the camera for them")
        st, d = api(api_port, "GET", "/api/v1/channels/1/detection?cached=1")
        check(st == 200 and d.get("state") == "ready", "cached: what was read last, the camera not asked")

        # What it does itself on motion, what it draws.
        al, ed = d["settings"].get("alarm"), d["editable"]
        check(al == {"siren": False, "sound": 520, "repeat": 0, "light": True} and ed["alarm"]["siren"] is True and
              [x["id"] for x in ed["alarm"]["sounds"]] == [520, 529] and ed["alarm"]["repeat"] == 3600 and ed["alarm"]["light"] is True and
              ed.get("traces") is True and d["settings"].get("traces") is False, "its siren, sounds, light, traces: %s %s" % (al, ed))
        st, d = api(api_port, "PUT", "/api/v1/channels/1/detection",
                    {"settings": {"alarm": {"siren": True, "sound": 529, "repeat": 30, "light": False}, "traces": True}})
        sets = jlines(dlog)[n_sets:]
        check(st == 200 and d.get("verified") is True and [x["name"] for x in sets] == ["Detect.MotionDetect", "Detect.HumanDetection"],
              "written, read back (%s %s)" % (st, d.get("mismatch") if d else ""))
        eh = sets[0]["value"][0]["EventHandler"] if sets else {}
        check(eh.get("VoiceEnable") is True and eh.get("VoiceType") == 529 and eh.get("VoiceTipInterval") == 30 and
              eh.get("TipEnable") is False and eh.get("RecordLatch") == 30 and sets[0]["value"][0]["Level"] == 5,
              "the EventHandler's own four, the rest as it was")
        check(api(api_port, "PUT", "/api/v1/channels/1/detection", {"settings": {"alarm": {"sound": 7}}})[0] == 400, "a sound it lacks: 400")

        st, d = api(api_port, "GET", "/api/v1/channels/2/detection")
        check(st == 200 and d["state"] == "none" and "Detect" in d.get("error", ""),
              "CAM2 (no Detect configuration): none, why: %s" % (d.get("error") if d else st))
        st, d = api(api_port, "PUT", "/api/v1/channels/2/detection", {"settings": {"enabled": ["motion"]}})
        check(st == 409, "writing to it: 409 (%s)" % st)
        st, d = api(api_port, "GET", "/api/v1/channels/8/detection")
        check(st == 200 and d["state"] == "none", "CAM8 (settings answered, every kind denied): none (%s)" % (d or st))

        # ---- ONVIF ----
        st, d = api(api_port, "GET", "/api/v1/channels/3/detection")
        check(st == 200 and d["state"] == "ready" and d["backend"] == "onvif", "CAM3: ready over ONVIF")
        s = d.get("settings", {})
        check(set(d.get("supported", [])) == {"motion", "human", "line_crossing", "intrusion"} and
              d["editable"]["enabled"] == [] and s["sensitivity"]["motion"] == 50 and len(s["lines"]) == 1 and
              len(s["fields"]) == 1 and s["motion_region"][17] == "1" * 22,
              "CellMotionEngine 50, every cell, the line Door, the field Lawn")
        region = ["0" * 22] * 18
        region[0] = "1" + "0" * 21
        put = {"settings": {"sensitivity": {"motion": 70}, "motion_region": region,
                            "lines": [s["lines"][0], {"a": [0.5, 0.0], "b": [0.5, 1.0]}], "fields": []}}
        st, d = api(api_port, "PUT", "/api/v1/channels/3/detection", put)
        check(st == 200 and d.get("verified") is True, "CAM3: written and read back (%s %s)"
              % (st, d.get("mismatch") if d else ""))
        ops = [x["op"] for x in jlines(olog[0])]
        check(ops[:4] == ["ModifyAnalyticsModules", "DeleteRules", "ModifyRules", "CreateRules"],
              "ModifyAnalyticsModules, DeleteRules (the field), ModifyRules, CreateRules (the new line): %s" % ops)
        cr = [x for x in jlines(olog[0]) if x["op"] == "CreateRules"]
        check(cr and cr[0]["rules"][0]["name"] == "vigilLine1" and cr[0]["rules"][0]["points"] == [[0.0, 1.0], [0.0, -1.0]],
              "the new line: vigilLine1, top to bottom in ONVIF's space")
        s = d.get("settings", {}) if d else {}
        check(s.get("motion_region", [""])[0] == region[0] and "intrusion" not in s.get("enabled", []) and
              len(s.get("lines", [])) == 2, "read back: one cell, no field, two lines")

        st, d = api(api_port, "PUT", "/api/v1/channels/4/detection",
                    {"settings": {"lines": [], "motion_region": ["0" * 22] * 18}})
        check(st == 200 and d.get("verified") is False and "motion grid" in d.get("mismatch", ""),
              "CAM4 (XM's ONVIF): answered OK, changed nothing, said so: %s" % (d.get("mismatch") if d else st))
        st, d = api(api_port, "GET", "/api/v1/channels/5/detection")
        check(st == 200 and d["state"] == "none" and "analytics" in d.get("error", ""),
              "CAM5: no analytics service: none (%s)" % (d.get("error") if d else st))
        st, d = api(api_port, "GET", "/api/v1/channels/6/detection")
        check(st == 200 and d["state"] == "none" and "no detection settings" in d.get("error", ""),
              "CAM6: GetRules refused: none, not an error (%s)" % (d.get("error") if d else st))
        st, d = api(api_port, "GET", "/api/v1/channels/7/detection")
        check(st == 200 and d["state"] == "error" and "Rules unavailable" in d.get("error", ""),
              "CAM7: GetRules failed otherwise: an error (%s)" % (d if d else st))
        st, d = api(api_port, "GET", "/api/v1/channels/9/detection")
        check(st == 200 and d["state"] == "off", "an empty channel: off")
        check(api(api_port, "GET", "/api/v1/channels/99/detection")[0] == 404, "no such channel: 404")

        # ---- permissions ----
        check(api(api_port, "POST", "/api/v1/users", {"name": "anna", "group": "user", "password": "annapw"})[0]
              in (200, 201), "a user of the group user")
        st, _ = api(api_port, "PUT", "/api/v1/channels/1/detection", {"settings": {}}, "anna", "annapw")
        check(st == 403, "anna cannot change a camera's detection: 403 (%s)" % st)
        st, _ = api(api_port, "GET", "/api/v1/ai/stats?from=0&to=100", user="anna", password="annapw")
        check(st == 200, "she may count events (playback): %s" % st)

        # ---- events and statistics (the alarm log: no disk here) ----
        t0 = time.time()
        for ch, typ in ((1, "human"), (1, "human"), (3, "vehicle"), (1, "motion")):
            api(api_port, "POST", "/api/v1/channels/%d/events" % ch, {"events": [typ]})
            time.sleep(0.3)
        # found once the alarm log has them: polled, not a fixed 1.5 s
        end = time.time() + 15
        while True:
            st, d = api(api_port, "GET", "/api/v1/ai/events?from=%d&to=%d" % (t0 - 5, t0 + 60))
            if (d and d.get("total", 0) >= 3) or time.time() >= end:
                break
            time.sleep(0.2)
        evs = d.get("events", []) if d else []
        check(st == 200 and d["total"] >= 3 and all(e["source"] == "alarm_log" for e in evs),
              "the events found in the alarm log: %s" % [(e["camera"], e["type"]) for e in evs])
        st, d = api(api_port, "GET", "/api/v1/ai/events?from=%d&to=%d&camera=3&type=vehicle" % (t0 - 5, t0 + 60))
        check(st == 200 and [(e["camera"], e["type"]) for e in d["events"]] == [(3, "vehicle")], "CAM3's vehicle")
        st, d = api(api_port, "GET", "/api/v1/ai/stats?from=%d&to=%d&bucket=hour" % (t0 - 60, t0 + 3600))
        check(st == 200 and d["vehicles"] == 1 and d["people"] >= 1 and d["bucket"] == "hour" and
              any(c["camera"] == 1 for c in d["cameras"]), "stats: a vehicle, people, CAM1's (%s)" % json.dumps(d)[:300])
        check(api(api_port, "GET", "/api/v1/ai/stats?from=10&to=5")[0] == 400, "a range backwards: 400")
        check(api(api_port, "GET", "/api/v1/ai/stats?from=0&to=10&bucket=week")[0] == 400, "a bucket of a week: 400")
        check(api(api_port, "GET", "/api/v1/ai/events?from=0&to=10&type=disk")[0] == 400, "the recorder's own: 400")

        with open(vlog) as f:
            text = f.read()
        check("onv" not in text.replace("onvif", "").replace("ONVIF", "") and ":cam@" not in text,
              "no camera password in the log")
    finally:
        if vd.poll() is None:
            vd.kill()
        for p in procs:
            p.kill()
    print("%d failure(s)" % len(failures))
    sys.exit(1 if failures else 0)


if __name__ == "__main__":
    main()
