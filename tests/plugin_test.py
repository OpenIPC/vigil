#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Plugins (docs/plugins.md), with one of the tests' own (tests/plugin).

    plugin_test.py VIGILD H264_CLIP [SHOTS_DIR]

36 cameras (one netip_server.py answers for all) and the plugin installed:
  - found, off, its texts in a language; bad settings refused; its
    password never shown; one others may write to is not run;
  - on: gets its settings, says its state; a button; the cameras' events;
  - its rights in the accounts, off until given; its QR code while it is
    off;
  - a client through it: nobody allowed, then one group, not another; no
    changes until it has all of the right; the logs name the way; a guesser locked out
    there, not the LAN;
  - every sub-stream at once, then every main stream, by both ways;
  - its page in a browser, where there is one;
  - its right changed: its clients end; it dies: started again; off: gone.
"""
import http.client
import json
import os
import shutil
import socket
import subprocess
import sys
import tempfile
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import viewers_test as V                                         # noqa: E402
import webui_fit as F                                            # noqa: E402
import webui_test as U                                           # noqa: E402
from netip_srv_test import Conn, HASH, closed, lan_search, sofia             # noqa: E402
from test_ports import free_port                                 # noqa: E402

CAMS = V.CAMS
check, failures = V.check, V.failures


class Api:
    def __init__(self, port):
        self.port = port

    def __call__(self, method, path, body=None):
        import base64
        c = http.client.HTTPConnection("127.0.0.1", self.port, timeout=10)
        c.request(method, "/api/v1" + path, json.dumps(body) if body is not None else None,
                  {"Authorization": "Basic " + base64.b64encode(b"root:secret").decode(),
                   "Content-Type": "application/json"})
        r = c.getresponse()
        d = r.read()
        c.close()
        return r.status, json.loads(d or b"null")


def wait(f, secs=15):
    end = time.time() + secs
    while time.time() < end:
        r = f()
        if r:
            return r
        time.sleep(0.1)
    return f()


def main():
    vigild, clip = sys.argv[1:3]
    tmp = tempfile.mkdtemp(prefix="vigil-plugin-", dir=os.getcwd())
    procs = []
    try:
        run(vigild, clip, tmp, procs)
    finally:
        for p in procs:
            p.terminate()
        for p in procs:
            try:
                p.wait(10)
            except subprocess.TimeoutExpired:
                p.kill()
    if failures:
        print("FAIL: %d check(s)" % len(failures))
        print(open(tmp + "/a.log").read()[-6000:])
        return 1
    shutil.rmtree(tmp, ignore_errors=True)
    print("PASS")
    return 0


def page(exe, tmp, wport, api, plugin):
    """Network > Plugins on the web, in English and Russian, wide and narrow."""
    shots = sys.argv[3] if len(sys.argv) > 3 else None
    base = "http://127.0.0.1:%d" % wport
    for lang, w in (("en", 1280), ("ru", 390)):
        c = U.Chrome(exe, tmp, w, 900)
        try:
            c.go(base + "/login")
            c.wait("!!document.querySelector('#password')")
            c.js("document.cookie = 'vigil_lang=%s; Path=/'; document.querySelector('#user').value='root';"
                 "document.querySelector('#password').value='secret'; document.querySelector('form').submit()" % lang)
            c.wait("location.pathname === '/' && window.VG && VG.me && T.lang === '%s'" % lang, 15)
            c.js("location.hash = '#/settings/network/plugins/gate'")
            name = "Test gate" if lang == "en" else "Тестовый шлюз"
            ok = c.wait("[...document.querySelectorAll('.shead h1 span')].some((x) => x.textContent === '%s')" % name, 10)
            check(ok, "browser, %s: the plugin's page" % lang)
            check(c.wait("!!document.querySelector('.qrbox canvas') && /gate-/.test(document.querySelector('.qrbox').textContent)", 5) and
                  not c.js("/Cannot show|Не удалось/.test(document.querySelector('.pane').textContent)"), "browser, %s: its QR code" % lang)
            time.sleep(0.5)
            if shots:
                c.shot("%s/web-%s.png" % (shots, lang))
            bad = [x for x in c.js(F.FIT) if x["kind"] != "format"]     # the date's form is webui_fit's own set-up
            check(not bad, "browser, %s: its texts fit (%s)" % (lang, bad))
            c.js("document.querySelector('.qrbtn').click()")
            w = c.js("[document.querySelector('.qrbtn canvas'), document.querySelector('.veil canvas')].map((x) => x.offsetWidth)")
            check(w[1] >= min(3 * w[0], 300 if lang == "ru" else 9999), "browser, %s: the code large (%s)" % (lang, w))
            if shots:
                c.shot("%s/web-qr-%s.png" % (shots, lang))
            c.js("document.querySelector('.veil').click()")
            check(c.js("!document.querySelector('.veil')"), "... a click closes it")
            mid = c.js("['canvas', 'b'].map((x) => { const r = document.querySelector('.qrbox .code ' + x).getBoundingClientRect(); return r.left + r.right; })")
            check(abs(mid[0] - mid[1]) <= 2, "... its text under its middle (%s)" % mid)
            c.js("document.querySelector('.shead .back').click()")
            ok = c.wait("document.querySelectorAll('.plug').length >= 1 && /%s \\(v1.0\\)/.test(document.querySelector('.plugs').textContent)" % name, 10)
            check(ok, "browser, %s: back to the list" % lang)
            time.sleep(0.3)
            if shots:
                c.shot("%s/web-list-%s.png" % (shots, lang))
            bad = [x for x in c.js(F.FIT) if x["kind"] != "format"]
            check(not bad, "... its texts fit (%s)" % bad)
            sw = "[...document.querySelectorAll('.plug')].find((x) => x.textContent.includes('%s')).querySelector('input')" % name
            for on in (False, True):
                c.js(sw + ".click()")
                check(wait(lambda: plugin()["enabled"] is on), "browser, %s: switched %s" % (lang, "on" if on else "off"))
            check(wait(lambda: plugin()["state"] == "online"), "... online again")
            c.js("location.hash = '#/settings/network/plugins/gate'")
            c.wait("!!document.querySelector('.pane [data-path=note] input')", 10)
            if lang == "en":
                c.js("document.querySelector('.pane [data-path=note] input').value = 'from the web'; document.querySelector('.acts.sticky button.primary').click()")
                check(wait(lambda: "from the web" in json.dumps(plugin())), "browser: saved")
                f = {x["key"]: x["value"] for x in plugin()["fields"] if "value" in x}
                check(f["note"] == "from the web" and f["secret"] == "***" and f["loud"] is True, "... its other settings as they were")
            c.js("location.hash = '#/settings/account/groups'")
            ok = c.wait("[...document.querySelectorAll('.pane h4')].some((x) => /%s/.test(x.textContent))" %
                        ("Test gate: Access" if lang == "en" else "Тестовый шлюз: Доступ"), 10)
            check(ok, "browser, %s: its rights at the groups" % lang)
            time.sleep(0.3)
            if shots:
                c.shot("%s/web-groups-%s.png" % (shots, lang))
            bad = [x for x in c.js(F.FIT) if x["kind"] != "format"]
            check(not bad, "browser, %s: they fit (%s)" % (lang, bad))
            if lang == "en":
                c.js("(() => { const r = [...document.querySelectorAll('.pane .panel .row')].find((x) => /^all/.test(x.textContent));"
                     "r.querySelector('select').value = 'view'; document.querySelector('.acts.sticky button.primary').click(); })()")
                check(wait(lambda: api("GET", "/rights")[1]["groups"]["all"]["gate.in"] == "view"), "browser: given")
                api("PUT", "/rights", {"groups": {"all": {"gate.in": "off"}}})
        finally:
            c.close()


def run(vigild, clip, tmp, procs):
    V.CLIP.update(V.units(open(clip, "rb").read()))
    cam, port, aport, gate, wport, alarms = (free_port() for _ in range(6))
    procs.append(subprocess.Popen([sys.executable, HERE + "/netip_server.py", clip, "--port", str(cam),
                                   "--password", "cam", "--fps", "10", "--sub-fps", "10", "--alarm-ctl", str(alarms)],
                                  stdout=subprocess.DEVNULL, stderr=subprocess.STDOUT))
    root = tmp + "/root"
    plugs = root + "/usr/lib/vigil/plugins"
    os.makedirs(root + "/tmp")
    os.makedirs(plugs, 0o755)
    shutil.copytree(HERE + "/plugin", plugs + "/gate")
    shutil.copytree(HERE + "/plugin", plugs + "/open")
    for d in ("/gate", "/open"):
        os.chmod(plugs + d, 0o755)
        os.chmod(plugs + d + "/plugin.json", 0o644)
        os.chmod(plugs + d + "/gate.py", 0o755)
    os.chmod(plugs + "/open/gate.py", 0o777)
    with open(tmp + "/shadow", "w") as f:
        f.write("root:%s:19000:0:99999:7:::\n" % HASH)
    with open(tmp + "/users.yaml", "w") as f:
        f.write("groups:\n" + "".join("  - name: %s\n    live: true\n    cameras: true\n    ptz: true\n    talk: true\n" % g for g in ("seeing", "all")) + "users:\n")
        for u, g in (("viewer", "seeing"), ("other", "all")):
            f.write("  - name: %s\n    group: %s\n    password: \"%s\"\n    netip_password: \"%s\"\n"
                    % (u, g, HASH, sofia("secret")))
    os.chmod(tmp + "/users.yaml", 0o600)
    with open(tmp + "/a.yaml", "w") as f:
        f.write("cameras:\n" + "  - url: \"netip://admin:cam@127.0.0.1:%d/\"\n" % cam * CAMS +
                "api:\n  listen: \"127.0.0.1:%d\"\n  shadow: \"%s/shadow\"\n  users: \"%s/users.yaml\"\n"
                "web:\n  listen: \"127.0.0.1:%d\"\nnetip_server:\n  port: %d\n  changes: true\nonvif_server:\n  enabled: false\n"
                % (aport, tmp, tmp, wport, port))
    log = open(tmp + "/a.log", "w")
    mark = open(tmp + "/mark", "w")         # left open in vigild, as the files it records into are
    p = subprocess.Popen([vigild, "-f", tmp + "/a.yaml"], stdout=log, stderr=subprocess.STDOUT, pass_fds=[mark.fileno()],
                         env=dict(os.environ, VIGIL_SYS_ROOT=root))
    procs.append(p)

    def said():
        return open(tmp + "/a.log").read()

    def plog():
        try:
            return [json.loads(x) for x in open(root + "/tmp/vigil-plugin-gate.log") if x.startswith("{")]
        except (OSError, ValueError):
            return []
    n = wait(lambda: said().count(": live H.264") >= CAMS, 30)
    if not check(n, "%d cameras live" % CAMS):
        return
    api = Api(aport)

    def rights(b):
        return api("PUT", "/rights", b)

    def plugin(path="/plugins/gate"):
        return api("GET", path)[1]

    def serial():
        """What a client on the network is told."""
        c = Conn(port)
        c.login("root", "secret")
        sn = c.reply(1020, {"Name": "SystemInfo", "SessionID": "0x%08X" % c.session})[1]["SystemInfo"]["SerialNo"]
        c.close()
        return sn

    # ---- found, off
    st, d = api("GET", "/plugins?lang=ru")
    by = {x["id"]: x for x in d["plugins"]}
    f = {x["key"]: x for x in by.get("gate", {}).get("fields", [])}
    check(st == 200 and by["gate"]["state"] == "off" and by["gate"]["name"] == "Тестовый шлюз" and
          f["port"]["label"] == "Порт" and f["way"]["label"] == "Way" and len(f) == 14 and "loud" not in f,
          "found, off, its texts translated where it has them")
    check(f["spare"]["value"] == "" and f["spare"]["placeholder"] == "(по умолчанию)", "a number not set, what stands for it")
    f = wait(lambda: {x["key"]: x for x in plugin()["fields"] if x.get("value")}.get("me"), 15) or {}
    check(f.get("value", "").startswith("gate-") and len(f["qr"]) == 25 and all(len(r) == 25 for r in f["qr"]) and
          f["qr"][0].startswith("11111110"), "its QR code while it is off")
    own = serial()
    check(len(own) == 16 and own.startswith("0000"), "the recorder's own serial number while it is off (%s)" % own)
    runs = len(plog())
    time.sleep(3)
    check(len(plog()) == runs == 1 and plugin()["state"] == "off" and not plugin().get("pid"), "asked once, not running")
    # a switch of its own rights: seen and set by who has it
    check(api("PUT", "/plugins/gate", {"settings": {"loud": False}})[0] == 400, "a field without its right: refused")
    st, d = api("GET", "/rights?lang=ru")
    check(st == 200 and [(x["id"], x["type"], x["label"]) for x in d["rights"]] ==
          [("gate.in", "clients", "Доступ"), ("gate.loud", "switch", "Loudness")] and
          d["groups"]["admin"] == {"gate.in": "off", "gate.loud": False} and d["system"]["gate.in"] == "off",
          "its rights, off for everyone")
    st, d = rights({"system": {"gate.loud": True}})
    check(st == 200 and d["system"]["gate.loud"] is True and "loud" in [x["key"] for x in plugin()["fields"]], "given: it is there")
    for b in ({"system": {"gate.in": "all"}}, {"groups": {"admin": {"gate.none": True}}}, {"groups": {"admin": {"gate.in": True}}}):
        check(rights(b)[0] == 400, "refused: %s" % b)
    check(rights({"groups": {"none": {"gate.in": "view"}}})[0] == 404, "an unknown group: 404")
    check(by["open"]["state"] == "error" and "write" in by["open"]["message"], "one others may write to: %s" %
          by["open"]["message"])
    for body, where in (({"settings": {"port": 70000}}, "port"), ({"settings": {"port": ""}}, "port"), ({"settings": {"spare": 0}}, "spare"), ({"settings": {"way": "tunnel"}}, "way"),
                        ({"settings": {"address": "x"}}, "address"), ({"settings": {"note": "x" * 17}}, "note"),
                        ({"settings": {"nothing": "x"}}, "nothing"), ({"run": 1}, "run")):
        st, d = api("PUT", "/plugins/gate", body)
        check(st == 400 and where in json.dumps(d), "refused: %s (%s)" % (body, st))
    check(api("PUT", "/plugins/none", {"enabled": True})[0] == 404, "an unknown plugin: 404")
    check(api("POST", "/plugins/gate/button", {"key": "ping"})[0] == 409, "a button while off: 409")

    # ---- on
    st, d = api("PUT", "/plugins/gate", {"settings": {"spare": 7000}})
    check(st == 200 and {x["key"]: x for x in d["fields"]}["spare"]["value"] == 7000 and not d["enabled"], "a number, set")
    st, d = api("PUT", "/plugins/gate", {"enabled": True, "settings": {"port": gate, "secret": "hush-hush", "spare": ""}})
    f = {x["key"]: x for x in d["fields"]}
    check(st == 200 and f["secret"]["value"] == "***" and f["port"]["value"] == gate, "set, its password ***")
    text = open(tmp + "/a.yaml").read()
    check("hush-hush" not in text and "hush-hush" not in json.dumps(api("GET", "/config")[1]),
          "the password is in neither the file nor the configuration's answer")
    check(wait(lambda: plugin()["state"] == "online"), "online")
    d = plugin("/plugins/gate?lang=ru")
    f = {x["key"]: x for x in d["fields"]}
    check(d["message"] == "Готов" and f["address"]["value"] == "Готов, gate:%d" % gate, "its state and values")
    m = plog()[0]
    check(m["settings"] == {"port": str(gate), "way": "relay", "secret": "hush-hush", "note": "", "spare": "", "loud": "1"} and
          m["netip_port"] == port and "address" not in m["settings"], "it got its settings")
    st, _ = api("POST", "/plugins/gate/button", {"key": "ping"})
    check(st == 200 and wait(lambda: any(x["op"] == "button" and x["key"] == "ping" for x in plog())), "a button")
    st, _ = api("PUT", "/plugins/gate", {"settings": {"secret": "***", "note": "hi"}})
    check(wait(lambda: plog()[-1].get("settings", {}).get("note") == "hi") and
          plog()[-1]["settings"]["secret"] == "hush-hush" and len([1 for x in plog() if x["op"] == "settings"]) == 2,
          "other settings reach it as it runs, *** keeps the password")

    u = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    for word, on in (("Start", True), ("Stop", False)):
        u.sendto(b"VideoMotion %s" % word.encode(), ("127.0.0.1", alarms))
        got = wait(lambda: [x for x in plog() if x["op"] == "event" and x["event"] == "motion" and x["active"] is on])
        check(got and 0 <= got[0]["channel"] < CAMS and abs(got[0]["time"] - time.time()) < 20,
              "a camera's motion reaches it: %s (%d told)" % (word, len(got or [])))
    u.close()

    # ---- who may come in
    c = Conn(gate)
    check(c.login("viewer", "secret")[1].get("Ret") == 203, "nobody allowed: the right password is refused")
    c.close()
    rights({"groups": {"seeing": {"gate.in": "view"}}})
    c = Conn(gate)
    check(c.login("other", "secret")[1].get("Ret") == 203, "one of a group without it is refused")
    c.close()
    c = Conn(gate)
    check(c.login("viewer", "secret")[1].get("Ret") == 100, "the allowed one logs in")
    check("198.51.100.7 (Test gate relay)" in said(), "the log names the address and the way")
    d = api("GET", "/plugins")[1]["clients"]
    check(len(d) == 1 and d[0]["user"] == "viewer" and "198.51.100.7" in d[0]["from"], "who is connected: %s" % d)
    title = {"Name": "ChannelTitle", "SessionID": "0x%08X" % c.session, "ChannelTitle": ["A"] * CAMS}
    check(c.reply(1040, title)[1].get("Ret") == 107, "a change is refused")
    ptz = {"Name": "OPPTZControl", "OPPTZControl": {"Command": "DirectionUp", "Parameter": {"Channel": 0, "Step": 1}}}
    talk = {"Name": "OPTalk", "OPTalk": {"Action": "Claim", "AudioFormat": {"EncodeType": "G711_ALAW"}}}
    got = c.reply(1400, ptz)[1].get("Ret"), c.reply(1434, talk)[1].get("Ret")
    check(got == (107, 107), "to move a camera and to talk too, whatever its group may (%s, %s)" % got)
    r = Conn(gate)
    check(r.login("root", "secret")[1].get("Ret") == 203, "the system account without the right is refused")
    r.close()
    rights({"system": {"gate.in": "full"}})
    r = Conn(gate)
    check(r.login("root", "secret")[1].get("Ret") == 100, "... let in as soon as it has it")
    r.close()
    rights({"system": {"gate.in": "off"}})
    # one that gives it to everyone: who has none set, not who was set to off
    man = plugs + "/gate/plugin.json"
    text = open(man).read()
    with open(man, "w") as f:
        f.write(text.replace('"label": "Access"', '"label": "Access", "default": "full"'))
    ok = wait(lambda: api("GET", "/rights")[1]["groups"]["all"]["gate.in"] == "full", 20)
    d = api("GET", "/rights")[1]
    check(ok and d["groups"]["seeing"]["gate.in"] == "view" and d["system"]["gate.in"] == "off", "full by default, what is set stays")
    check(closed(c, 12), "another plugin.json: started again, its clients end")
    wait(lambda: plugin()["state"] == "online")
    o = Conn(gate)
    check(o.login("other", "secret")[1].get("Ret") == 100, "... and lets them in")
    o.close()
    with open(man, "w") as f:
        f.write(text)
    was = plugin()["pid"]
    wait(lambda: api("GET", "/rights")[1]["groups"]["all"]["gate.in"] == "off", 20)
    wait(lambda: plugin()["state"] == "online" and plugin()["pid"] != was)
    c = Conn(gate)
    c.login("viewer", "secret")
    lan = Conn(port)
    lan.login("other", "secret")
    title["SessionID"] = "0x%08X" % lan.session
    r = lan.reply(1040, title)[1].get("Ret")
    check(r == 100, "the same from the LAN is taken (%s)" % r)
    # a session of the LAN's is not to be claimed from outside
    x = Conn(gate)
    x.session = lan.session
    r = x.reply(1413, V.monitor_req(lan.session, "Claim", 0, "Extra1"))[1].get("Ret")
    check(r == 105, "a LAN session's media claimed from outside: refused (%s)" % r)
    x.close()
    rights({"groups": {"seeing": {"gate.in": "full"}}})
    check(closed(c, 5), "its right changed: its clients end")
    check(lan.get(1048, "ChannelTitle")[1].get("Ret") == 100, "... the LAN's do not")
    c = Conn(gate)
    c.login("viewer", "secret")
    title["SessionID"] = "0x%08X" % c.session
    check(c.reply(1040, title)[1].get("Ret") == 100, "changes allowed: taken")
    r = c.reply(1400, ptz)[1].get("Ret")
    check(r != 107, "... and the camera's moves (%s)" % r)
    c.close()

    # ---- its page
    exe = U.find_chrome()
    if exe:
        page(exe, tmp, wport, api, plugin)
        time.sleep(0.5)

    # ---- everything at once, both ways
    for way in ("relay", "p2p"):
        api("PUT", "/plugins/gate", {"settings": {"way": way}})
        wait(lambda: plog()[-1].get("settings", {}).get("way") == way)
        time.sleep(0.3)
        for kind in ("Extra1", "Main"):
            ctl, socks, refused = V.netip_client(gate, (kind,))
            r = V.Reader([V.Stream(s) for s in socks])
            r.start()
            ok = wait(lambda: all(s.frames >= 5 for s in r.streams), 20)
            who = api("GET", "/plugins")[1]["clients"]
            check(ok and not refused and not any(s.bad for s in r.streams) and who and who[0]["streams"] == CAMS,
                  "%s: %d %s streams at once, whole (%d refused, %d playing, listed %s)" %
                  (way, len(socks), kind, refused, sum(s.frames >= 5 for s in r.streams), who))
            r.stop()
            ctl.close()
            wait(lambda: not api("GET", "/plugins")[1]["clients"])

    # ---- not allowed, again and again: that is no guessing
    for _ in range(25):
        c = Conn(gate)
        c.login("other", "secret")
        c.close()
    c = Conn(gate)
    check(c.login("viewer", "secret")[1].get("Ret") == 100, "25 logins of one not allowed: nobody is locked out")
    c.close()

    # ---- a guesser
    for _ in range(5):
        c = Conn(gate)
        c.login("viewer", "wrong")
        c.close()
    c = Conn(gate)
    try:
        r = c.login("viewer", "secret")[1].get("Ret")
    except (OSError, ConnectionError):
        r = "closed"
    check(r != 100, "five wrong passwords: that address is locked out there (%s)" % r)
    c = Conn(port)
    check(c.login("viewer", "secret")[1].get("Ret") == 100, "... not the LAN")
    c.close()

    # ---- the NETIP server off and on again: it is told
    srv = api("GET", "/config/netip_server")[1]
    api("PUT", "/config/netip_server", dict(srv, enabled=False))
    check(wait(lambda: plog()[-1].get("netip_port") == 0), "the NETIP server off: it is told")
    api("PUT", "/config/netip_server", dict(srv, enabled=True))
    check(wait(lambda: plog()[-1].get("netip_port") == port), "... and on again")

    # ---- its limits
    pid = plugin()["pid"]
    with open("/proc/%d/oom_score_adj" % pid) as f:
        adj = f.read().strip()
    data = [x.split() for x in open("/proc/%d/limits" % pid) if x.startswith("Max data size")][0]
    nnp = [x.split()[1] for x in open("/proc/%d/status" % pid) if x.startswith("NoNewPrivs")][0]
    check(adj == "1000" and data[3] == str(128 << 20) and nnp == "1" and os.getpriority(os.PRIO_PROCESS, pid) >= 5,
          "it runs after the recorder: first to go (%s), %s bytes, no way to more rights (%s)" % (adj, data[3], nnp))
    api("POST", "/plugins/gate/button", {"key": "eat"})
    check(wait(lambda: "no 200 MB" in open(root + "/tmp/vigil-plugin-gate.log").read(), 4), "200 MB at once: refused it")
    check(wait(lambda: "more than 64 MB" in plugin()["message"], 12), "too much memory: ended, said (%s)" % plugin()["message"])
    check(wait(lambda: plugin()["state"] == "online"), "... and started again")

    # ---- its settings in the configuration, as ***: by its name, not its place
    was = plugin("/config/plugins")
    st, _ = api("PUT", "/config/plugins", [{"id": "first", "enabled": False, "settings": ""}] + was)
    d = plugin("/config/plugins")
    note = {x["key"]: x.get("value") for x in plugin()["fields"]}["note"]
    check(st == 200 and [x["id"] for x in d] == ["first", "gate"] and note, "another before it: its settings stay its own (%s)" % note)
    st, d = api("PUT", "/config/plugins", was + [{"id": "second", "enabled": False, "settings": "***"}])
    check(st == 400, "*** for one with none stored: refused (%s)" % st)
    api("PUT", "/config/plugins", was)

    # ---- one that misbehaves
    pid = plugin()["pid"]
    fds = [os.readlink("/proc/%d/fd/%s" % (pid, x)) for x in os.listdir("/proc/%d/fd" % pid)]
    check(not any(x.endswith("/mark") for x in fds), "no file of vigild's is open in it")
    check(wait(lambda: serial() == "gate-serial"), "the serial number it gives: told to clients")
    if "cannot answer searches" in said():
        print("skip the search: UDP 34569 is taken on this host")
    else:
        check((lan_search(port)[0] or {}).get("SN") == "gate-serial", "... and to a LAN search")
    api("POST", "/plugins/gate/button", {"key": "plain"})
    check(wait(lambda: plugin()["message"] == "Plain") and serial() == "gate-serial", "a state without one: it stays")
    api("POST", "/plugins/gate/button", {"key": "odd"})
    check(wait(lambda: plugin()["message"] == "Odd"), "values without names: vigild goes on")
    check(wait(lambda: serial() == own), "a serial number that cannot be one: the recorder's own")
    line = wait(lambda: [x for x in open(root + "/tmp/vigil-plugin-gate.log") if x.startswith("worker ")])
    api("POST", "/plugins/gate/button", {"key": "shut"})
    check(wait(lambda: plugin()["pid"] not in (0, None, pid) and plugin()["state"] == "online", 20),
          "it closes its socket: ended, and started again")

    def alive(n):
        try:
            return open("/proc/%d/stat" % n).read().rsplit(")", 1)[1].split()[0] != "Z"
        except OSError:
            return False
    check(line and wait(lambda: not alive(int(line[0].split()[1])), 3), "... what it had started ended with it")
    restarts = plugin()["restarts"]

    # ---- its end
    pid = plugin()["pid"]
    # its log's name made a link meanwhile, as another plugin could: not followed
    log, other = root + "/tmp/vigil-plugin-gate.log", root + "/precious"
    with open(other, "w") as f:
        f.write("kept")
    os.unlink(log)
    os.symlink(other, log)
    api("POST", "/plugins/gate/button", {"key": "die"})
    check(wait(lambda: plugin()["state"] == "error") and "exit status 3" in plugin()["message"], "it ended: said")
    check(serial() == "gate-serial", "the serial number stays as it is started again")
    check(wait(lambda: plugin()["state"] == "online") and plugin()["pid"] != pid and plugin()["restarts"] == restarts + 1,
          "started again")
    pid = plugin()["pid"]
    check(open(other).read() == "kept" and not os.path.islink(log), "a link in its log's place: not written through")
    api("PUT", "/plugins/gate", {"enabled": False})
    check(wait(lambda: plugin()["state"] == "off" and not os.path.exists("/proc/%d" % pid)), "off: it is gone")
    check(wait(lambda: serial() == own), "... and its serial number with it")
    shutil.rmtree(plugs + "/open")
    check(wait(lambda: len(api("GET", "/plugins")[1]["plugins"]) == 1, 15), "one taken away is no longer listed")
    api("PUT", "/plugins/gate", {"enabled": True})
    wait(lambda: plugin()["state"] == "online")
    pid = plugin()["pid"]
    p.terminate()
    p.wait(20)
    check(not os.path.exists("/proc/%d" % pid), "vigild ends, and it with it")


if __name__ == "__main__":
    sys.exit(main())
