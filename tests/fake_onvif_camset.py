#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""A fake ONVIF camera's own settings, for vigil's camera settings tests:
its picture (Imaging), its streams' encoding (Media and Media2) and its
OSD.

    fake_onvif_camset.py [--host 127.0.0.1] [--port 8899] [--user admin]
                         [--password ''] [--log FILE] [--no-media2]
                         [--stubborn] [--refuse-osd] [--no-imaging]

Answers SOAP 1.2 over HTTP with a checked WS-UsernameToken (as
fake_onvif_analytics.py does):
  /onvif/device_service   GetSystemDateAndTime (no login), GetCapabilities
                          (Media, Imaging), GetServices (Media, Media2, Imaging)
  /onvif/media_service    Media: GetProfiles (Profile_1: the main stream,
                          VEC_1; Profile_2: the sub-stream, VEC_2; both on
                          VSC_1 of VideoSource_1), GetVideoEncoderConfiguration,
                          GetVideoEncoderConfigurationOptions (H.264 only),
                          SetVideoEncoderConfiguration, GetVideoSourceConfiguration,
                          GetVideoSourceConfigurationOptions (Rotate ON, OFF),
                          SetVideoSourceConfiguration, GetOSDs, GetOSDOptions,
                          SetOSD, CreateOSD, DeleteOSD
  /onvif/media2_service   Media2: GetProfiles, GetVideoEncoderConfigurations,
                          GetVideoEncoderConfigurationOptions (H.264 and H.265,
                          CBR), SetVideoEncoderConfiguration
  /onvif/imaging_service  GetImagingSettings, GetOptions, SetImagingSettings
The camera starts with brightness, saturation and contrast 50 (0..100),
sharpness 5 (0..10), the IR-cut filter AUTO, WDR off at 50; the main stream
H.264 1920x1080 25 fps 4096 kbit/s VBR GOP 50 Main, the sub-stream H.264
640x360 15 fps 512 kbit/s; a Plain OSD "Yard" top left and the date and time
top right. A Set outside what the options list is a fault
(ter:InvalidArgVal) and changes nothing.

--no-media2: Media only (no H.265, no bitrate mode, as older cameras).
--osd-xy: no corners named, positions by coordinates alone. --stubborn: every Set answered OK and ignored. --refuse-osd: SetOSD,
CreateOSD and DeleteOSD answered with a fault. --no-imaging: no Imaging
service. Every Set is a JSON line in --log: time, op, what it carried.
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
      'xmlns:tr2="http://www.onvif.org/ver20/media/wsdl" xmlns:timg="http://www.onvif.org/ver20/imaging/wsdl"')
SOAP = '<?xml version="1.0" encoding="UTF-8"?><s:Envelope ' + NS + '><s:Body>%s</s:Body></s:Envelope>'
MAIN_RES = [(1920, 1080), (1280, 720)]
SUB_RES = [(640, 360), (352, 288)]
FPS = [25, 20, 15, 10, 5, 1]


def log(*a):
    print("fake-onvif-camset:", *a, flush=True)


def xml_text(body, local):
    m = re.search(r"<(?:\w+:)?%s(?:\s[^>]*)?>(.*?)</(?:\w+:)?%s>" % (local, local), body, re.S)
    return m.group(1).strip() if m else ""


def xml_attr(body, local, attr):
    m = re.search(r"<(?:\w+:)?%s\s[^>]*?\b%s=\"([^\"]*)\"" % (local, attr), body, re.S)
    return m.group(1) if m else ""


def unesc(t):
    return t.replace("&lt;", "<").replace("&gt;", ">").replace("&quot;", '"').replace("&amp;", "&")


def esc(t):
    return t.replace("&", "&amp;").replace("<", "&lt;").replace(">", "&gt;").replace('"', "&quot;")


class Bad(Exception):
    pass


class State:
    def __init__(self):
        self.lock = threading.Lock()
        self.img = {"Brightness": 50, "ColorSaturation": 50, "Contrast": 50, "Sharpness": 5, "IrCutFilter": "AUTO",
                    "WdrMode": "OFF", "WdrLevel": 50}
        self.rotate = "OFF"
        self.enc = {"VEC_1": {"Encoding": "H264", "W": 1920, "H": 1080, "Quality": 4, "FPS": 25, "Bitrate": 4096,
                              "Gov": 50, "Profile": "Main", "CBR": False},
                    "VEC_2": {"Encoding": "H264", "W": 640, "H": 360, "Quality": 3, "FPS": 15, "Bitrate": 512,
                              "Gov": 30, "Profile": "Main", "CBR": False}}
        self.osds = {"OSD_1": {"text": "Plain", "plain": "Yard", "pos": "UpperLeft"},
                     "OSD_2": {"text": "DateAndTime", "plain": "", "pos": "UpperRight"}}
        self.next_osd = 3

    # ---- the answers ----

    def imaging(self):
        i = self.img
        return ("<timg:ImagingSettings><tt:BacklightCompensation><tt:Mode>OFF</tt:Mode></tt:BacklightCompensation>"
                "<tt:Brightness>%d</tt:Brightness><tt:ColorSaturation>%d</tt:ColorSaturation><tt:Contrast>%d"
                "</tt:Contrast><tt:Exposure><tt:Mode>AUTO</tt:Mode></tt:Exposure><tt:IrCutFilter>%s</tt:IrCutFilter>"
                "<tt:Sharpness>%d</tt:Sharpness><tt:WideDynamicRange><tt:Mode>%s</tt:Mode><tt:Level>%d</tt:Level>"
                "</tt:WideDynamicRange><tt:WhiteBalance><tt:Mode>AUTO</tt:Mode></tt:WhiteBalance>"
                "</timg:ImagingSettings>"
                % (i["Brightness"], i["ColorSaturation"], i["Contrast"], i["IrCutFilter"], i["Sharpness"],
                   i["WdrMode"], i["WdrLevel"]))

    @staticmethod
    def imaging_options():
        rng = "<tt:%s><tt:Min>0</tt:Min><tt:Max>%d</tt:Max></tt:%s>"
        return ("<timg:ImagingOptions>%s%s%s<tt:IrCutFilterModes>ON</tt:IrCutFilterModes><tt:IrCutFilterModes>OFF"
                "</tt:IrCutFilterModes><tt:IrCutFilterModes>AUTO</tt:IrCutFilterModes>%s<tt:WideDynamicRange>"
                "<tt:Mode>OFF</tt:Mode><tt:Mode>ON</tt:Mode><tt:Level><tt:Min>0</tt:Min><tt:Max>100</tt:Max>"
                "</tt:Level></tt:WideDynamicRange></timg:ImagingOptions>"
                % (rng % ("Brightness", 100, "Brightness"), rng % ("ColorSaturation", 100, "ColorSaturation"),
                   rng % ("Contrast", 100, "Contrast"), rng % ("Sharpness", 10, "Sharpness")))

    def venc(self, tok, el, media2):
        e = self.enc[tok]
        mc = ("<tt:Multicast><tt:Address><tt:Type>IPv4</tt:Type><tt:IPv4Address>0.0.0.0</tt:IPv4Address>"
              "</tt:Address><tt:Port>0</tt:Port><tt:TTL>1</tt:TTL><tt:AutoStart>false</tt:AutoStart></tt:Multicast>")
        if media2:
            return ('<%s token="%s" GovLength="%d" Profile="%s"><tt:Name>%s</tt:Name><tt:UseCount>2</tt:UseCount>'
                    '<tt:Encoding>%s</tt:Encoding><tt:Resolution><tt:Width>%d</tt:Width><tt:Height>%d</tt:Height>'
                    '</tt:Resolution><tt:RateControl ConstantBitRate="%s"><tt:FrameRateLimit>%d</tt:FrameRateLimit>'
                    '<tt:BitrateLimit>%d</tt:BitrateLimit></tt:RateControl>%s<tt:Quality>%d</tt:Quality></%s>'
                    % (el, tok, e["Gov"], e["Profile"], tok.lower(), e["Encoding"], e["W"], e["H"],
                       "true" if e["CBR"] else "false", e["FPS"], e["Bitrate"], mc, e["Quality"], el))
        h264 = ("<tt:H264><tt:GovLength>%d</tt:GovLength><tt:H264Profile>%s</tt:H264Profile></tt:H264>"
                % (e["Gov"], e["Profile"])) if e["Encoding"] == "H264" else ""
        return ('<%s token="%s"><tt:Name>%s</tt:Name><tt:UseCount>2</tt:UseCount><tt:Encoding>%s</tt:Encoding>'
                '<tt:Resolution><tt:Width>%d</tt:Width><tt:Height>%d</tt:Height></tt:Resolution><tt:Quality>%d'
                '</tt:Quality><tt:RateControl><tt:FrameRateLimit>%d</tt:FrameRateLimit><tt:EncodingInterval>1'
                '</tt:EncodingInterval><tt:BitrateLimit>%d</tt:BitrateLimit></tt:RateControl>%s%s'
                '<tt:SessionTimeout>PT60S</tt:SessionTimeout></%s>'
                % (el, tok, tok.lower(), e["Encoding"], e["W"], e["H"], e["Quality"], e["FPS"], e["Bitrate"], h264,
                   mc, el))

    @staticmethod
    def res_xml(tok):
        return "".join("<tt:ResolutionsAvailable><tt:Width>%d</tt:Width><tt:Height>%d</tt:Height>"
                       "</tt:ResolutionsAvailable>" % r for r in (MAIN_RES if tok == "VEC_1" else SUB_RES))

    def venc_options(self, tok):
        return ("<trt:Options><tt:QualityRange><tt:Min>1</tt:Min><tt:Max>6</tt:Max></tt:QualityRange>"
                "<tt:JPEG><tt:ResolutionsAvailable><tt:Width>320</tt:Width><tt:Height>240</tt:Height>"
                "</tt:ResolutionsAvailable></tt:JPEG><tt:H264>%s<tt:GovLengthRange><tt:Min>1</tt:Min><tt:Max>150"
                "</tt:Max></tt:GovLengthRange><tt:FrameRateRange><tt:Min>1</tt:Min><tt:Max>25</tt:Max>"
                "</tt:FrameRateRange><tt:EncodingIntervalRange><tt:Min>1</tt:Min><tt:Max>1</tt:Max>"
                "</tt:EncodingIntervalRange><tt:H264ProfilesSupported>Baseline</tt:H264ProfilesSupported>"
                "<tt:H264ProfilesSupported>Main</tt:H264ProfilesSupported><tt:H264ProfilesSupported>High"
                "</tt:H264ProfilesSupported></tt:H264><tt:Extension><tt:H264><tt:BitrateRange><tt:Min>64</tt:Min>"
                "<tt:Max>8192</tt:Max></tt:BitrateRange></tt:H264></tt:Extension></trt:Options>" % self.res_xml(tok))

    def venc2_options(self, tok):
        out = ""
        for enc, profs in (("H264", "Baseline Main High"), ("H265", "Main")):
            out += ('<tr2:Options GovLengthRange="1 150" FrameRatesSupported="%s" ProfilesSupported="%s" '
                    'ConstantBitRateSupported="true"><tt:Encoding>%s</tt:Encoding><tt:QualityRange><tt:Min>1</tt:Min>'
                    '<tt:Max>6</tt:Max></tt:QualityRange>%s<tt:BitrateRange><tt:Min>64</tt:Min><tt:Max>8192</tt:Max>'
                    '</tt:BitrateRange></tr2:Options>' % (" ".join(map(str, FPS)), profs, enc, self.res_xml(tok)))
        return out

    def osd_xml(self, tok, el):
        o = self.osds[tok]
        txt = ("<tt:Type>Plain</tt:Type><tt:PlainText>%s</tt:PlainText>" % esc(o["plain"]) if o["text"] == "Plain"
               else "<tt:Type>%s</tt:Type><tt:DateFormat>yyyy-MM-dd</tt:DateFormat><tt:TimeFormat>HH:mm:ss"
                    "</tt:TimeFormat>" % o["text"])
        return ('<%s token="%s"><tt:VideoSourceConfigurationToken>VSC_1</tt:VideoSourceConfigurationToken>'
                '<tt:Type>Text</tt:Type><tt:Position><tt:Type>%s</tt:Type>%s</tt:Position><tt:TextString>%s'
                '</tt:TextString></%s>' % (el, tok, o["pos"], '<tt:Pos x="%s" y="%s"></tt:Pos>' % o["xy"] if o.get("xy") else "", txt, el))

    # ---- the changes ----

    def set_venc(self, body, media2):
        cfg = re.search(r"<(?:\w+:)?Configuration\s([^>]*)>(.*?)</(?:\w+:)?Configuration>", body, re.S)
        if not cfg:
            raise Bad("no Configuration")
        attrs, inner = cfg.group(1), cfg.group(2)
        tok = (re.search(r'token="([^"]*)"', attrs) or [None, ""])[1]
        if tok not in self.enc:
            raise Bad("no configuration " + tok)
        enc = xml_text(inner, "Encoding")
        w, h = int(xml_text(inner, "Width") or 0), int(xml_text(inner, "Height") or 0)
        fps, br = int(float(xml_text(inner, "FrameRateLimit") or 0)), int(xml_text(inner, "BitrateLimit") or 0)
        q = int(float(xml_text(inner, "Quality") or 0))
        if media2:
            gov = int((re.search(r'GovLength="(\d+)"', attrs) or [None, "0"])[1])
            prof = (re.search(r'Profile="([^"]*)"', attrs) or [None, "Main"])[1]
            cbr = xml_attr(inner, "RateControl", "ConstantBitRate") == "true"
            encs = ("H264", "H265")
        else:
            gov, prof, cbr = int(xml_text(inner, "GovLength") or 0), xml_text(inner, "H264Profile") or "Main", False
            encs = ("H264",)
        ok_res = MAIN_RES if tok == "VEC_1" else SUB_RES
        if enc not in encs or (w, h) not in ok_res or not 1 <= fps <= 25 or (media2 and fps not in FPS) or \
                not 64 <= br <= 8192 or not 1 <= gov <= 150 or not 1 <= q <= 6 or \
                prof not in (("Main",) if enc == "H265" else ("Baseline", "Main", "High")):
            raise Bad("%s %dx%d %d fps %d kbit/s GOP %d quality %d %s: not one the camera can take"
                      % (enc, w, h, fps, br, gov, q, prof))
        return tok, {"Encoding": enc, "W": w, "H": h, "Quality": q, "FPS": fps, "Bitrate": br, "Gov": gov,
                     "Profile": prof, "CBR": cbr}

    def set_imaging(self, body):
        new = dict(self.img)
        for k in ("Brightness", "ColorSaturation", "Contrast", "Sharpness"):
            v = xml_text(body, k)
            if v:
                n = float(v)
                if not 0 <= n <= (10 if k == "Sharpness" else 100):
                    raise Bad("%s %s out of range" % (k, v))
                new[k] = int(round(n))
        ir = xml_text(body, "IrCutFilter")
        if ir:
            if ir not in ("ON", "OFF", "AUTO"):
                raise Bad("IrCutFilter " + ir)
            new["IrCutFilter"] = ir
        wdr = xml_text(body, "WideDynamicRange")
        if wdr:
            new["WdrMode"] = xml_text(wdr, "Mode") or new["WdrMode"]
            if xml_text(wdr, "Level"):
                new["WdrLevel"] = int(float(xml_text(wdr, "Level")))
        return new


STATE = State()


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
                   % (code, esc(text)))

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
        line = {"t": round(time.time(), 3), "op": op, "path": self.path}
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
        base = "http://%s:%d" % (a.host, a.port)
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
            try:
                if self.path == "/onvif/device_service":
                    return self.device(op, base)
                if self.path == "/onvif/media_service":
                    return self.media(op, body)
                if self.path == "/onvif/media2_service" and not a.no_media2:
                    return self.media2(op, body)
                if self.path == "/onvif/imaging_service" and not a.no_imaging:
                    return self.imaging(op, body)
            except Bad as e:
                self.record(op, refused=str(e))
                return self.fault("ter:InvalidArgVal", str(e))
        return self.fault("ter:ActionNotSupported", "not here")

    def device(self, op, base):
        a = self.server.args
        if op == "GetCapabilities":
            img = "" if a.no_imaging else "<tt:Imaging><tt:XAddr>%s/onvif/imaging_service</tt:XAddr></tt:Imaging>" % base
            return self.reply(200, "<tds:GetCapabilitiesResponse><tds:Capabilities>%s<tt:Media><tt:XAddr>"
                                   "%s/onvif/media_service</tt:XAddr></tt:Media></tds:Capabilities>"
                                   "</tds:GetCapabilitiesResponse>" % (img, base))
        if op == "GetDeviceInformation" and self.server.args.osd_xy:
            return self.reply(200, "<tds:GetDeviceInformationResponse><tds:Manufacturer>Dahua</tds:Manufacturer>"
                                   "<tds:Model>X</tds:Model></tds:GetDeviceInformationResponse>")
        if op == "GetServices":
            svc = [("http://www.onvif.org/ver10/media/wsdl", "media_service")]
            if not a.no_media2:
                svc.append(("http://www.onvif.org/ver20/media/wsdl", "media2_service"))
            if not a.no_imaging:
                svc.append(("http://www.onvif.org/ver20/imaging/wsdl", "imaging_service"))
            return self.reply(200, "<tds:GetServicesResponse>%s</tds:GetServicesResponse>" % "".join(
                "<tds:Service><tds:Namespace>%s</tds:Namespace><tds:XAddr>%s/onvif/%s</tds:XAddr></tds:Service>"
                % (ns, base, path) for ns, path in svc))
        return self.fault("ter:ActionNotSupported", "not here")

    def media(self, op, body):
        a = self.server.args
        if op == "GetProfiles":
            prof = ""
            for p, v in (("Profile_1", "VEC_1"), ("Profile_2", "VEC_2")):
                prof += ('<trt:Profiles token="%s" fixed="true"><tt:Name>%s</tt:Name>'
                         '<tt:VideoSourceConfiguration token="VSC_1"><tt:Name>vs</tt:Name><tt:UseCount>2</tt:UseCount>'
                         '<tt:SourceToken>VideoSource_1</tt:SourceToken><tt:Bounds x="0" y="0" width="1920" '
                         'height="1080"/></tt:VideoSourceConfiguration>%s</trt:Profiles>'
                         % (p, p.lower(), STATE.venc(v, "tt:VideoEncoderConfiguration", False)))
            return self.reply(200, "<trt:GetProfilesResponse>%s</trt:GetProfilesResponse>" % prof)
        tok = xml_text(body, "ConfigurationToken")
        if op == "GetVideoEncoderConfiguration":
            if tok not in STATE.enc:
                return self.fault("ter:NoConfig", "no such configuration")
            return self.reply(200, "<trt:GetVideoEncoderConfigurationResponse>%s"
                                   "</trt:GetVideoEncoderConfigurationResponse>"
                              % STATE.venc(tok, "trt:Configuration", False))
        if op == "GetVideoEncoderConfigurationOptions":
            return self.reply(200, "<trt:GetVideoEncoderConfigurationOptionsResponse>%s"
                                   "</trt:GetVideoEncoderConfigurationOptionsResponse>"
                              % STATE.venc_options(tok or "VEC_1"))
        if op == "SetVideoEncoderConfiguration":
            t, new = STATE.set_venc(body, False)
            self.record(op, token=t, config=new)
            if not a.stubborn:
                STATE.enc[t] = new
            return self.reply(200, "<trt:SetVideoEncoderConfigurationResponse/>")
        if op == "GetVideoSourceConfiguration":
            return self.reply(200, '<trt:GetVideoSourceConfigurationResponse><trt:Configuration token="VSC_1">'
                                   '<tt:Name>vs</tt:Name><tt:UseCount>2</tt:UseCount><tt:SourceToken>VideoSource_1'
                                   '</tt:SourceToken><tt:Bounds x="0" y="0" width="1920" height="1080"/>'
                                   '<tt:Extension><tt:Rotate><tt:Mode>%s</tt:Mode>%s</tt:Rotate></tt:Extension>'
                                   '</trt:Configuration></trt:GetVideoSourceConfigurationResponse>'
                              % (STATE.rotate, "<tt:Degree>180</tt:Degree>" if STATE.rotate == "ON" else ""))
        if op == "GetVideoSourceConfigurationOptions":
            return self.reply(200, "<trt:GetVideoSourceConfigurationOptionsResponse><trt:Options>"
                                   "<tt:BoundsRange><tt:XRange><tt:Min>0</tt:Min><tt:Max>0</tt:Max></tt:XRange>"
                                   "</tt:BoundsRange><tt:VideoSourceTokensAvailable>VideoSource_1"
                                   "</tt:VideoSourceTokensAvailable><tt:Extension><tt:Rotate><tt:Mode>OFF</tt:Mode>"
                                   "<tt:Mode>ON</tt:Mode><tt:DegreeList><tt:Items>180</tt:Items></tt:DegreeList>"
                                   "</tt:Rotate></tt:Extension></trt:Options>"
                                   "</trt:GetVideoSourceConfigurationOptionsResponse>")
        if op == "SetVideoSourceConfiguration":
            mode = xml_text(xml_text(body, "Rotate"), "Mode")
            if mode not in ("ON", "OFF") or xml_text(body, "SourceToken") != "VideoSource_1" or \
                    xml_attr(body, "Bounds", "width") != "1920":
                raise Bad("the video source configuration: %s" % mode)
            self.record(op, rotate=mode, degree=xml_text(body, "Degree"))
            if not a.stubborn:
                STATE.rotate = mode
            return self.reply(200, "<trt:SetVideoSourceConfigurationResponse/>")
        return self.osd(op, body)

    def osd(self, op, body):
        a = self.server.args
        if op == "GetOSDs":
            return self.reply(200, "<trt:GetOSDsResponse>%s</trt:GetOSDsResponse>"
                              % "".join(STATE.osd_xml(t, "trt:OSDs") for t in sorted(STATE.osds)))
        if op == "GetOSDOptions":
            if a.osd_xy:            # as Dahua's: coordinates alone
                return self.reply(200, '<trt:GetOSDOptionsResponse><trt:OSDOptions><tt:MaximumNumberOfOSDs Total="3" '
                                       'PlainText="2" DateAndTime="1"/><tt:Type>Text</tt:Type><tt:PositionOption>Custom'
                                       '</tt:PositionOption><tt:TextOption><tt:Type>Plain</tt:Type><tt:Type>DateAndTime'
                                       '</tt:Type></tt:TextOption></trt:OSDOptions></trt:GetOSDOptionsResponse>')
            return self.reply(200, '<trt:GetOSDOptionsResponse><trt:OSDOptions><tt:MaximumNumberOfOSDs Total="4" '
                                   'PlainText="3" DateAndTime="1"/><tt:Type>Text</tt:Type><tt:PositionOption>UpperLeft'
                                   '</tt:PositionOption><tt:PositionOption>UpperRight</tt:PositionOption>'
                                   '<tt:PositionOption>LowerLeft</tt:PositionOption><tt:PositionOption>LowerRight'
                                   '</tt:PositionOption><tt:PositionOption>Custom</tt:PositionOption><tt:TextOption>'
                                   '<tt:Type>Plain</tt:Type><tt:Type>DateAndTime</tt:Type></tt:TextOption>'
                                   '</trt:OSDOptions></trt:GetOSDOptionsResponse>')
        if op in ("SetOSD", "CreateOSD", "DeleteOSD"):
            if a.refuse_osd:
                self.record(op, refused="refuse-osd")
                return self.fault("ter:InvalidArgVal", "the OSD cannot be changed")
            if op == "DeleteOSD":
                tok = xml_text(body, "OSDToken")
                if tok not in STATE.osds:
                    raise Bad("no OSD " + tok)
                self.record(op, token=tok)
                if not a.stubborn:
                    del STATE.osds[tok]
                return self.reply(200, "<trt:DeleteOSDResponse/>")
            tok = xml_attr(body, "OSD", "token")
            pos, ttype = xml_text(xml_text(body, "Position"), "Type"), xml_text(xml_text(body, "TextString"), "Type")
            if pos not in ("UpperLeft", "UpperRight", "LowerLeft", "LowerRight", "Custom") or \
                    ttype not in ("Plain", "DateAndTime", "Date", "Time"):
                raise Bad("an OSD of %s at %s" % (ttype, pos))
            new = {"text": ttype, "plain": unesc(xml_text(body, "PlainText")), "pos": pos}
            if pos == "Custom":
                new["xy"] = (xml_attr(body, "Pos", "x"), xml_attr(body, "Pos", "y"))
                if not all(-1 <= float(v or "9") <= 1 for v in new["xy"]):
                    raise Bad("a Custom position without its coordinates")
            elif a.osd_xy:
                raise Bad("no position " + pos)
            if op == "SetOSD" and tok not in STATE.osds:
                raise Bad("no OSD " + tok)
            if op == "CreateOSD":
                tok = "OSD_%d" % STATE.next_osd
                STATE.next_osd += 1
            self.record(op, token=tok, osd=new)
            if not a.stubborn:
                STATE.osds[tok] = new
            return self.reply(200, "<trt:%sResponse>%s</trt:%sResponse>"
                              % (op, "<trt:OSDToken>%s</trt:OSDToken>" % tok if op == "CreateOSD" else "", op))
        return self.fault("ter:ActionNotSupported", "not here")

    def media2(self, op, body):
        a = self.server.args
        if op == "GetProfiles":
            prof = ""
            for p, v in (("Profile_1", "VEC_1"), ("Profile_2", "VEC_2")):
                prof += ('<tr2:Profiles token="%s" fixed="true"><tr2:Name>%s</tr2:Name><tr2:Configurations>'
                         '<tr2:VideoSource token="VSC_1"><tt:Name>vs</tt:Name><tt:UseCount>2</tt:UseCount>'
                         '<tt:SourceToken>VideoSource_1</tt:SourceToken><tt:Bounds x="0" y="0" width="1920" '
                         'height="1080"/></tr2:VideoSource>%s</tr2:Configurations></tr2:Profiles>'
                         % (p, p.lower(), STATE.venc(v, "tr2:VideoEncoder", True)))
            return self.reply(200, "<tr2:GetProfilesResponse>%s</tr2:GetProfilesResponse>" % prof)
        tok = xml_text(body, "ConfigurationToken")
        if op == "GetVideoEncoderConfigurations":
            toks = [tok] if tok else sorted(STATE.enc)
            if any(t not in STATE.enc for t in toks):
                return self.fault("ter:NoConfig", "no such configuration")
            return self.reply(200, "<tr2:GetVideoEncoderConfigurationsResponse>%s"
                                   "</tr2:GetVideoEncoderConfigurationsResponse>"
                              % "".join(STATE.venc(t, "tr2:Configurations", True) for t in toks))
        if op == "GetVideoEncoderConfigurationOptions":
            return self.reply(200, "<tr2:GetVideoEncoderConfigurationOptionsResponse>%s"
                                   "</tr2:GetVideoEncoderConfigurationOptionsResponse>"
                              % STATE.venc2_options(tok or "VEC_1"))
        if op == "SetVideoEncoderConfiguration":
            t, new = STATE.set_venc(body, True)
            self.record(op, token=t, config=new)
            if not a.stubborn:
                STATE.enc[t] = new
            return self.reply(200, "<tr2:SetVideoEncoderConfigurationResponse/>")
        return self.fault("ter:ActionNotSupported", "not here")

    def imaging(self, op, body):
        a = self.server.args
        if xml_text(body, "VideoSourceToken") != "VideoSource_1":
            return self.fault("ter:NoSource", "no such video source")
        if op == "GetImagingSettings":
            return self.reply(200, "<timg:GetImagingSettingsResponse>%s</timg:GetImagingSettingsResponse>"
                              % STATE.imaging())
        if op == "GetOptions":
            return self.reply(200, "<timg:GetOptionsResponse>%s</timg:GetOptionsResponse>" % STATE.imaging_options())
        if op == "SetImagingSettings":
            new = STATE.set_imaging(xml_text(body, "ImagingSettings"))
            sent = re.findall(r"<(?:\w+:)?(\w+)>", xml_text(body, "ImagingSettings"))
            self.record(op, elements=sent, settings=new)
            if not a.stubborn:
                STATE.img = new
            return self.reply(200, "<timg:SetImagingSettingsResponse/>")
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
    ap.add_argument("--no-media2", action="store_true")
    ap.add_argument("--no-imaging", action="store_true")
    ap.add_argument("--stubborn", action="store_true")
    ap.add_argument("--refuse-osd", action="store_true")
    ap.add_argument("--osd-xy", action="store_true", help="its OSDs are placed by coordinates alone")
    args = ap.parse_args()
    if args.osd_xy:                 # as Dahua's come
        STATE.osds["OSD_1"].update(pos="Custom", xy=("-0.963867", "-0.833740"))
        STATE.osds["OSD_2"].update(pos="Custom", xy=("0.298584", "0.914062"))
    srv = Server((args.host, args.port), Handler)
    srv.args = args
    log("camera on http://%s:%d/onvif/device_service" % (args.host, args.port))
    try:
        srv.serve_forever()
    except KeyboardInterrupt:
        pass


if __name__ == "__main__":
    sys.exit(main())
