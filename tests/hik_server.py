#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""A fake Hikvision device's ISAPI (docs/hikvision.md) for its settings.

    hik_server.py DATA.json --host 127.0.0.51 --port 8051 [--password pw]
                  [--log FILE] [--no-sections] [--restart] [--zone-only]
                  [--type NVR] [--channel N]

DATA.json holds a camera's documents by address (tests/data/hik_*.json);
they are answered, and what is PUT is kept: a whole document, or a section
of the picture's at an address of its own. HTTP Digest, one nonce at a
time. As real ones do it refuses WDR, HLC and BLC over one another
(MutexWithWDR, ...), leaves ImageFlipStyle out while it is off, and keeps
a number out of its range as it was.

  --no-sections  the picture only as a whole
  --restart      a changed SmartCodec answers "Reboot Required"
  --zone-only    its log takes times with their zone alone, not "Z"
  --type         its deviceType
  --channel      its documents are channel N's (a recorder's)
--log: a line of JSON for each request but GETs, and each GET's address.
Standard library only.
"""
import argparse
import hashlib
import json
import os
import re
import threading
import xml.etree.ElementTree as ET
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

NS = "http://www.hikvision.com/ver20/XMLSchema"
SECTIONS = {"WDR": "WDR", "BLC": "BLC", "HLC": "HLC", "color": "Color", "sharpness": "Sharpness", "ircutFilter": "IrcutFilter",
            "noiseReduce": "NoiseReduce", "dehaze": "Dehaze", "whiteBalance": "WhiteBalance", "exposure": "Exposure",
            "Shutter": "Shutter", "Gain": "Gain", "powerLineFrequency": "powerLineFrequency", "imageFlip": "ImageFlip",
            "EIS": "EIS", "lensDistortionCorrection": "LensDistortionCorrection", "corridor": "corridor"}
IMAGE = "/ISAPI/Image/channels/1"


def bare(xml):
    """The document's tree, its names without their namespace."""
    root = ET.fromstring(xml)
    for e in root.iter():
        e.tag = e.tag.split("}")[-1]
    return root


def out(root):
    root.attrib.setdefault("version", "2.0")
    x = ET.tostring(root, encoding="unicode")
    return '<?xml version="1.0" encoding="UTF-8"?>\n' + re.sub(r"^<(\w+)", r'<\1 xmlns="%s"' % NS, x, count=1)


def status(code, text, sub):
    return ('<?xml version="1.0" encoding="UTF-8"?>\n<ResponseStatus version="2.0" xmlns="%s">\n<requestURL></requestURL>\n'
            "<statusCode>%d</statusCode>\n<statusString>%s</statusString>\n<subStatusCode>%s</subStatusCode>\n</ResponseStatus>\n"
            % (NS, code, text, sub))


OK = (200, status(1, "OK", "ok"))
RESTART = (200, status(7, "Reboot Required", "rebootRequired"))


def refused(sub, http=403, code=4):
    return http, status(code, "Invalid Operation", sub)


class Device:
    def __init__(self, a):
        with open(a.data) as f:
            self.docs = json.load(f)["documents"]
        if a.channel != 1:
            self.docs = {self.at(p, 1, a.channel): x for p, x in self.docs.items()}
        self.a = a
        self.lock = threading.Lock()
        if a.type:
            p = "/ISAPI/System/deviceInfo"
            self.docs[p] = re.sub(r"<deviceType>.*?<", "<deviceType>%s<" % a.type, self.docs[p])
        self.nonce = hashlib.md5(os.urandom(8)).hexdigest()

    @staticmethod
    def at(p, a, b):
        p = re.sub(r"/channels/%d0([12])(?=/|$)" % a, r"/channels/%d0\1" % b, p)
        return re.sub(r"/(channels|LineDetection|FieldDetection)/%d(?=/|$)" % a, r"/\1/%d" % b, p)

    def say(self, **k):
        if self.a.log:
            with self.lock, open(self.a.log, "a") as f:
                f.write(json.dumps(k) + "\n")

    def image(self, new):
        """What of the picture cannot be on together."""
        def on(sec, el):
            return (new.findtext("%s/%s" % (sec, el)) or "").strip() in ("true", "open", "auto")
        which = [s for s, el in (("WDR", "mode"), ("HLC", "enabled"), ("BLC", "enabled")) if on(s, el)]
        return which

    def put(self, path, body):
        if path == "/ISAPI/System/reboot":
            return OK
        if path.startswith("/ISAPI/System/factoryReset"):
            return RESTART if path.endswith("mode=basic") else refused("badParameters", 400, 6)
        try:
            new = bare(body)
        except ET.ParseError:
            return refused("badXmlFormat", 400, 5)
        part = path[len(IMAGE) + 1:] if path.startswith(IMAGE + "/") else ""
        if part in SECTIONS and part != "supplementLight":
            if self.a.no_sections:
                return refused("notSupport")
            whole = bare(self.docs[IMAGE])
            old = whole.find(SECTIONS[part])
            if old is None or new.tag != SECTIONS[part]:
                return refused("notSupport")
            whole[list(whole).index(old)] = new
            path, new = IMAGE, whole
        if path not in self.docs:
            return 404, status(4, "Invalid Operation", "notSupport")
        was = bare(self.docs[path])
        if new.tag != was.tag:
            return refused("badXmlContent", 400, 6)
        if path == IMAGE:
            on = self.image(new)
            before = self.image(was)
            if len(on) > 1 and len(on) > len(before) or len(on) > 1 and set(on) != set(before):
                return refused("MutexWith" + on[0])
            flip = new.find("ImageFlip")
            if flip is not None and flip.findtext("enabled") != "true" and flip.find("ImageFlipStyle") is not None:
                flip.remove(flip.find("ImageFlipStyle"))
            level = new.find("Color/brightnessLevel")
            if level is not None and not 0 <= int(level.text) <= 100:
                level.text = was.findtext("Color/brightnessLevel")
        smart = "Video/SmartCodec/enabled"
        again = self.a.restart and new.findtext(smart) != was.findtext(smart)
        self.docs[path] = out(new)
        return RESTART if again else OK

    def search(self, body):
        q = bare(body)
        t = q.findtext("timeSpanList/timeSpan/startTime") or ""
        if self.a.zone_only and t.endswith("Z"):
            return refused("badParameters", 400, 6)
        pos, n = int(q.findtext("searchResultPostion")), int(q.findtext("maxResults"))
        every = 120
        items = "".join(
            "<searchMatchItem><logDescriptor><metaId>log.std-cgi.com/Operation/localLogin</metaId><StartDateTime>%sT%02d:%02d:00Z"
            "</StartDateTime><paraType></paraType><userName>admin</userName><ipAddress>192.0.2.%d</ipAddress></logDescriptor></searchMatchItem>"
            % (t[:10], i // 60, i % 60, i + 1) for i in range(pos, min(pos + n, every)))
        return 200, ('<?xml version="1.0" encoding="UTF-8"?><CMSearchResult version="2.0" xmlns="%s"><searchID>%s</searchID>'
                     "<responseStatus>true</responseStatus><responseStatusStrg>%s</responseStatusStrg><numOfMatches>%d</numOfMatches>"
                     "<matchList>%s</matchList></CMSearchResult>"
                     % (NS, q.findtext("searchID"), "MORE" if pos + n < every else "OK", min(n, every - pos), items))


def handler(dev):
    class H(BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"

        def answer(self, code, body, extra=()):
            b = body.encode()
            self.send_response(code)
            for k, v in extra:
                self.send_header(k, v)
            self.send_header("Content-Type", "application/xml; charset=\"UTF-8\"")
            self.send_header("Content-Length", str(len(b)))
            self.send_header("Connection", "close")
            self.end_headers()
            self.wfile.write(b)
            self.close_connection = True

        def known(self):
            h = self.headers.get("Authorization", "")
            f = dict(re.findall(r'(\w+)="?([^",]+)"?', h[7:])) if h.startswith("Digest ") else {}

            def md5(s):
                return hashlib.md5(s.encode()).hexdigest()
            a1 = md5("admin:device:" + dev.a.password)
            a2 = md5("%s:%s" % (self.command, self.path))
            want = md5(":".join([a1, dev.nonce, f.get("nc", ""), f.get("cnonce", ""), "auth", a2]))
            return f.get("uri") == self.path and f.get("response") == want

        def serve(self):
            body = self.rfile.read(int(self.headers.get("Content-Length") or 0)).decode()
            if not self.known():
                self.answer(401, status(4, "Invalid Operation", "invalidOperation"),
                            [("WWW-Authenticate", 'Digest qop="auth", realm="device", nonce="%s"' % dev.nonce)])
                return
            if self.command == "GET":
                dev.say(what="get", path=self.path)
                x = dev.docs.get(self.path)
                self.answer(*((200, x) if x else (404, status(4, "Invalid Operation", "notSupport"))))
                return
            with dev.lock:
                r = dev.search(body) if self.path == "/ISAPI/ContentMgmt/logSearch" else dev.put(self.path, body)
            dev.say(what=self.command.lower(), path=self.path, body=body, http=r[0])
            self.answer(*r)

        do_GET = do_PUT = do_POST = serve

        def log_message(self, *a):
            pass
    return H


def main():
    p = argparse.ArgumentParser()
    p.add_argument("data")
    p.add_argument("--host", default="127.0.0.1")
    p.add_argument("--port", type=int, required=True)
    p.add_argument("--password", default="pw")
    p.add_argument("--log")
    p.add_argument("--no-sections", action="store_true")
    p.add_argument("--restart", action="store_true")
    p.add_argument("--zone-only", action="store_true")
    p.add_argument("--type", default="")
    p.add_argument("--channel", type=int, default=1)
    a = p.parse_args()
    ThreadingHTTPServer((a.host, a.port), handler(Device(a))).serve_forever()


if __name__ == "__main__":
    main()
