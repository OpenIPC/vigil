#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""A fake ONVIF camera with an Analytics service, for vigil's detection tests.

    fake_onvif_analytics.py [--host 127.0.0.1] [--port 8899] [--user admin]
                            [--password ''] [--log FILE] [--xm] [--public H:P]
                            [--no-analytics] [--no-rules]

Answers SOAP 1.2 over HTTP with a checked WS-UsernameToken (as
fake_onvif_ptz.py does):
  /onvif/device_service     GetSystemDateAndTime (no login), GetCapabilities
                            (Media, Analytics), GetServices
  /onvif/media_service      GetProfiles: Profile_1 with VideoAnalyticsConfiguration VAC_1
  /onvif/analytics_service  GetSupportedRules (CellMotionDetector,
                            LineDetector maxInstances 4, FieldDetector, a vendor's
                            HumanDetector), GetSupportedAnalyticsModules,
                            GetAnalyticsModules (a CellMotionEngine: Sensitivity,
                            CellLayout 22 x 18), ModifyAnalyticsModules, GetRules,
                            ModifyRules, CreateRules, DeleteRules
The camera starts with every cell on, sensitivity 50, a line "Door" across
the lower third and a field "Lawn". ActiveCells is PackBits in base64, the
first cell in the top bit, as the Analytics Service Specification says.

--xm behaves as an XM camera was measured to: Analytics only in
GetCapabilities (not GetServices), ModifyRules and CreateRules answered OK
and ignored. --no-analytics: no Analytics service at all. --no-rules:
the service listed, but GetRules answered with a fault ("Method not
implemented"), as an OpenIPC camera does. Every call that changes
something is a JSON line in --log: time, op, what it carried.
"""
import argparse
import base64
import hashlib
import json
import re
import socketserver
import sys
import threading
import time
from http.server import BaseHTTPRequestHandler, HTTPServer

NS = ('xmlns:s="http://www.w3.org/2003/05/soap-envelope" xmlns:tt="http://www.onvif.org/ver10/schema" '
      'xmlns:tds="http://www.onvif.org/ver10/device/wsdl" xmlns:trt="http://www.onvif.org/ver10/media/wsdl" '
      'xmlns:tan="http://www.onvif.org/ver20/analytics/wsdl"')
SOAP = '<?xml version="1.0" encoding="UTF-8"?><s:Envelope ' + NS + '><s:Body>%s</s:Body></s:Envelope>'
COLS, ROWS = 22, 18


def log(*a):
    print("fake-onvif-analytics:", *a, flush=True)


def xml_text(body, local):
    m = re.search(r"<(?:\w+:)?%s(?:\s[^>]*)?>(.*?)</(?:\w+:)?%s>" % (local, local), body, re.S)
    return m.group(1).strip() if m else ""


def packbits(data):
    out, i, n = bytearray(), 0, len(data)
    while i < n:
        run = 1
        while i + run < n and run < 128 and data[i + run] == data[i]:
            run += 1
        if run >= 2:
            out += bytes([257 - run, data[i]])
            i += run
            continue
        lit = 1
        while i + lit < n and lit < 128 and not (i + lit + 1 < n and data[i + lit] == data[i + lit + 1]):
            lit += 1
        out.append(lit - 1)
        out += data[i:i + lit]
        i += lit
    return bytes(out)


def unpackbits(data):
    out, i = bytearray(), 0
    while i < len(data):
        h = data[i] - 256 if data[i] > 127 else data[i]
        i += 1
        if h >= 0:
            out += data[i:i + h + 1]
            i += h + 1
        elif h != -128:
            out += bytes([data[i]]) * (1 - h)
            i += 1
    return bytes(out)


def cells_b64(rows):
    """rows: lists of 0/1, COLS each."""
    bits = bytearray((COLS * ROWS + 7) // 8)
    for r, row in enumerate(rows):
        for c, v in enumerate(row):
            if v:
                k = r * COLS + c
                bits[k // 8] |= 0x80 >> (k % 8)
    return base64.b64encode(packbits(bytes(bits))).decode()


def cells_rows(b64):
    bits = unpackbits(base64.b64decode(b64)) + bytes(64)
    return [[1 if bits[(r * COLS + c) // 8] & (0x80 >> ((r * COLS + c) % 8)) else 0 for c in range(COLS)]
            for r in range(ROWS)]


class State:
    def __init__(self):
        self.lock = threading.Lock()
        self.sens = 50
        self.cells = [[1] * COLS for _ in range(ROWS)]
        self.items = [("MinCount", "5"), ("AlarmOnDelay", "100"), ("AlarmOffDelay", "100")]
        # name -> (type, points)
        self.rules = {"Door": ("tt:LineDetector", [(-0.8, -0.33), (0.8, -0.33)]),
                      "Lawn": ("tt:FieldDetector", [(-0.5, 0.5), (0.5, 0.5), (0.5, -0.1), (-0.5, -0.1)])}

    def module_xml(self):
        return ('<tan:AnalyticsModule Name="MyCellMotionModule" Type="tt:CellMotionEngine"><tt:Parameters>'
                '<tt:SimpleItem Name="Sensitivity" Value="%d"/><tt:ElementItem Name="Layout">'
                '<tt:CellLayout Columns="%d" Rows="%d"><tt:Transformation><tt:Translate x="-1.0" y="-1.0"/>'
                '<tt:Scale x="%.6f" y="%.6f"/></tt:Transformation></tt:CellLayout></tt:ElementItem></tt:Parameters>'
                '</tan:AnalyticsModule>' % (self.sens, COLS, ROWS, 2.0 / COLS, 2.0 / ROWS))

    def rules_xml(self):
        out = ['<tan:Rule Name="MyMotionDetectorRule" Type="tt:CellMotionDetector"><tt:Parameters>%s'
               '<tt:SimpleItem Name="ActiveCells" Value="%s"/></tt:Parameters></tan:Rule>'
               % ("".join('<tt:SimpleItem Name="%s" Value="%s"/>' % kv for kv in self.items),
                  cells_b64(self.cells))]
        for name, (typ, pts) in self.rules.items():
            el, shape = ("Segments", "Polyline") if typ.endswith("LineDetector") else ("Field", "Polygon")
            out.append('<tan:Rule Name="%s" Type="%s"><tt:Parameters><tt:ElementItem Name="%s"><tt:%s>%s</tt:%s>'
                       '</tt:ElementItem></tt:Parameters></tan:Rule>'
                       % (name, typ, el, shape, "".join('<tt:Point x="%g" y="%g"/>' % p for p in pts), shape))
        return "".join(out)


STATE = State()


def parse_rules(body):
    """The tan:Rule elements of a request: [(name, type, items{}, points[])]."""
    out = []
    for m in re.finditer(r'<(?:\w+:)?Rule\s+([^>]*)>(.*?)</(?:\w+:)?Rule>', body, re.S):
        attrs, inner = m.group(1), m.group(2)
        name = re.search(r'Name="([^"]*)"', attrs)
        typ = re.search(r'Type="([^"]*)"', attrs)
        items = dict(re.findall(r'<(?:\w+:)?SimpleItem\s+Name="([^"]*)"\s+Value="([^"]*)"', inner))
        pts = [(float(x), float(y)) for x, y in re.findall(r'<(?:\w+:)?Point\s+x="([^"]*)"\s+y="([^"]*)"', inner)]
        out.append((name.group(1) if name else "", typ.group(1) if typ else "", items, pts))
    return out


class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, *a):
        pass

    def reply(self, status, inner):
        raw = (SOAP % inner).encode()
        self.send_response(status)
        self.send_header("Content-Type", "application/soap+xml; charset=utf-8")
        self.send_header("Content-Length", str(len(raw)))
        self.send_header("Connection", "close")
        self.end_headers()
        try:
            self.wfile.write(raw)
        except OSError:
            pass
        self.close_connection = True

    def fault(self, code, text, status=400):
        self.reply(status, '<s:Fault><s:Code><s:Value>s:Sender</s:Value><s:Subcode><s:Value>%s</s:Value>'
                           '</s:Subcode></s:Code><s:Reason><s:Text xml:lang="en">%s</s:Text></s:Reason></s:Fault>'
                   % (code, text))

    def authorized(self, body):
        a = self.server.args
        user, pw = xml_text(body, "Username"), xml_text(body, "Password")
        nonce, created = xml_text(body, "Nonce"), xml_text(body, "Created")
        if not (user and pw and nonce and created):
            return False
        want = base64.b64encode(hashlib.sha1(base64.b64decode(nonce) + created.encode() +
                                             a.password.encode()).digest()).decode()
        return user == a.user and pw == want

    def record(self, op, **kw):
        line = {"t": round(time.time(), 3), "op": op}
        line.update(kw)
        if self.server.args.log:
            with open(self.server.args.log, "a") as f:
                f.write(json.dumps(line) + "\n")
        log(json.dumps(line))

    def do_POST(self):
        a = self.server.args
        body = self.rfile.read(int(self.headers.get("Content-Length", "0"))).decode(errors="replace")
        m = re.search(r"<s:Body>\s*<(?:\w+:)?(\w+)", body)
        op = m.group(1) if m else "?"
        base = "http://%s" % (a.public or "%s:%d" % (a.host, a.port))
        if op == "GetSystemDateAndTime":
            t = time.gmtime()
            return self.reply(200, "<tds:GetSystemDateAndTimeResponse><tds:SystemDateAndTime><tt:UTCDateTime>"
                                   "<tt:Time><tt:Hour>%d</tt:Hour><tt:Minute>%d</tt:Minute><tt:Second>%d"
                                   "</tt:Second></tt:Time><tt:Date><tt:Year>%d</tt:Year><tt:Month>%d</tt:Month>"
                                   "<tt:Day>%d</tt:Day></tt:Date></tt:UTCDateTime></tds:SystemDateAndTime>"
                                   "</tds:GetSystemDateAndTimeResponse>"
                              % (t.tm_hour, t.tm_min, t.tm_sec, t.tm_year, t.tm_mon, t.tm_mday))
        if not self.authorized(body):
            log("%s %s NOT AUTHORIZED" % (self.path, op))
            return self.fault("ter:NotAuthorized", "Sender not Authorized")
        with STATE.lock:
            if self.path == "/onvif/device_service":
                return self.device(op, base)
            if self.path == "/onvif/media_service" and op == "GetProfiles":
                vac = "" if a.no_analytics else (
                    '<tt:VideoAnalyticsConfiguration token="VAC_1"><tt:Name>va</tt:Name><tt:UseCount>1</tt:UseCount>'
                    '</tt:VideoAnalyticsConfiguration>')
                return self.reply(200, '<trt:GetProfilesResponse><trt:Profiles token="Profile_1" fixed="true">'
                                       '<tt:Name>main</tt:Name><tt:VideoSourceConfiguration token="VSC_1">'
                                       '<tt:Name>vs</tt:Name><tt:SourceToken>VideoSource_1</tt:SourceToken>'
                                       '</tt:VideoSourceConfiguration>%s</trt:Profiles></trt:GetProfilesResponse>'
                                  % vac)
            if self.path == "/onvif/analytics_service" and not a.no_analytics:
                return self.analytics(op, body)
        return self.fault("ter:ActionNotSupported", "not here")

    def device(self, op, base):
        a = self.server.args
        if op == "GetCapabilities":
            an = "" if a.no_analytics else (
                "<tt:Analytics><tt:XAddr>%s/onvif/analytics_service</tt:XAddr><tt:RuleSupport>true</tt:RuleSupport>"
                "<tt:AnalyticsModuleSupport>true</tt:AnalyticsModuleSupport></tt:Analytics>" % base)
            return self.reply(200, "<tds:GetCapabilitiesResponse><tds:Capabilities>%s<tt:Media><tt:XAddr>"
                                   "%s/onvif/media_service</tt:XAddr></tt:Media></tds:Capabilities>"
                                   "</tds:GetCapabilitiesResponse>" % (an, base))
        if op == "GetServices":
            svc = [("http://www.onvif.org/ver10/media/wsdl", "media_service")]
            if not a.no_analytics and not a.xm:
                svc.append(("http://www.onvif.org/ver20/analytics/wsdl", "analytics_service"))
            return self.reply(200, "<tds:GetServicesResponse>%s</tds:GetServicesResponse>" % "".join(
                "<tds:Service><tds:Namespace>%s</tds:Namespace><tds:XAddr>%s/onvif/%s</tds:XAddr></tds:Service>"
                % (ns, base, path) for ns, path in svc))
        return self.fault("ter:ActionNotSupported", "not here")

    def analytics(self, op, body):
        a = self.server.args
        if xml_text(body, "ConfigurationToken") not in ("VAC_1", ""):
            return self.fault("ter:NoConfig", "no such configuration")
        if op == "GetSupportedRules":
            return self.reply(200, '<tan:GetSupportedRulesResponse><tan:SupportedRules>'
                                   '<tt:RuleDescription Name="tt:CellMotionDetector"><tt:Parameters>'
                                   '<tt:SimpleItemDescription Name="ActiveCells" Type="xs:base64Binary"/>'
                                   '</tt:Parameters></tt:RuleDescription>'
                                   '<tt:RuleDescription Name="tt:LineDetector" maxInstances="4"><tt:Parameters>'
                                   '<tt:ElementItemDescription Name="Segments" Type="tt:Polyline"/>'
                                   '</tt:Parameters></tt:RuleDescription>'
                                   '<tt:RuleDescription Name="tt:FieldDetector" maxInstances="4"><tt:Parameters>'
                                   '<tt:ElementItemDescription Name="Field" Type="tt:Polygon"/>'
                                   '</tt:Parameters></tt:RuleDescription>'
                                   '<tt:RuleDescription Name="fake:HumanDetector"/>'
                                   '</tan:SupportedRules></tan:GetSupportedRulesResponse>')
        if op == "GetSupportedAnalyticsModules":
            return self.reply(200, '<tan:GetSupportedAnalyticsModulesResponse><tan:SupportedAnalyticsModules>'
                                   '<tt:AnalyticsModuleDescription Name="tt:CellMotionEngine"/>'
                                   '</tan:SupportedAnalyticsModules></tan:GetSupportedAnalyticsModulesResponse>')
        if op == "GetAnalyticsModules":
            return self.reply(200, "<tan:GetAnalyticsModulesResponse>%s</tan:GetAnalyticsModulesResponse>"
                              % STATE.module_xml())
        if op == "ModifyAnalyticsModules":
            m = re.search(r'<(?:\w+:)?SimpleItem\s+Name="Sensitivity"\s+Value="(\d+)"', body)
            if m:
                STATE.sens = int(m.group(1))
            self.record(op, sensitivity=STATE.sens)
            return self.reply(200, "<tan:ModifyAnalyticsModulesResponse/>")
        if op == "GetRules":
            if a.no_rules:
                return self.fault("ter:NotImplemented", "Method not implemented", 500)
            if a.rules_error:
                return self.fault("ter:InvalidArgVal", "Rules unavailable", 500)
            return self.reply(200, "<tan:GetRulesResponse>%s</tan:GetRulesResponse>" % STATE.rules_xml())
        if op in ("ModifyRules", "CreateRules"):
            rules = parse_rules(body)
            self.record(op, rules=[{"name": n, "type": t, "items": i, "points": p} for n, t, i, p in rules],
                        ignored=bool(a.xm))
            if a.xm:
                return self.reply(200, "<tan:%sResponse/>" % op)
            for name, typ, items, pts in rules:
                if typ.endswith("CellMotionDetector"):
                    if "ActiveCells" in items:
                        STATE.cells = cells_rows(items["ActiveCells"])
                    STATE.items = [(k, v) for k, v in items.items() if k != "ActiveCells"]
                elif op == "ModifyRules" and name not in STATE.rules:
                    return self.fault("ter:RuleNotExistent", "no rule " + name)
                elif op == "CreateRules" and name in STATE.rules:
                    return self.fault("ter:RuleAlreadyExistent", "rule " + name)
                else:
                    STATE.rules[name] = (typ, pts)
            return self.reply(200, "<tan:%sResponse/>" % op)
        if op == "DeleteRules":
            names = re.findall(r"<(?:\w+:)?RuleName>([^<]*)</(?:\w+:)?RuleName>", body)
            self.record(op, names=names)
            for n in names:
                STATE.rules.pop(n, None)
            return self.reply(200, "<tan:DeleteRulesResponse/>")
        return self.fault("ter:ActionNotSupported", "not here")


class Server(socketserver.ThreadingMixIn, HTTPServer):
    daemon_threads = True
    allow_reuse_address = True


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--host", default="127.0.0.1")
    ap.add_argument("--port", type=int, default=8899)
    ap.add_argument("--user", default="admin")
    ap.add_argument("--password", default="")
    ap.add_argument("--log", default="")
    ap.add_argument("--xm", action="store_true")
    ap.add_argument("--no-analytics", action="store_true")
    ap.add_argument("--no-rules", action="store_true")
    ap.add_argument("--rules-error", action="store_true")
    ap.add_argument("--public", default="", help="HOST:PORT the addresses in the answers name (behind a NAT)")
    args = ap.parse_args()
    srv = Server((args.host, args.port), Handler)
    srv.args = args
    log("analytics camera on http://%s:%d/onvif/device_service" % (args.host, args.port))
    try:
        srv.serve_forever()
    except KeyboardInterrupt:
        pass


if __name__ == "__main__":
    sys.exit(main())
