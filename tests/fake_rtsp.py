#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""A camera over RTSP with sound, in plain Python (no GStreamer), for
vigil's audio tests.

    fake_rtsp.py VIDEO [--port 8554] [--fps 25] [--audio pcma|pcmu|aac|opus|none]
                 [--rate 8000] [--aac FILE.aac] [--opus FILE.opus] [--tone 1000]
                 [--audio-first] [--audio-refuse] [--audio-garbage] [--no-sr]
                 [--backchannel pcmu|pcma|aac|none] [--bc-551] [--talk-wav FILE] [--talk-log FILE]
                 [--metadata] [--meta-ctl UDPPORT]
                 [--gop N] [--mid-gop] [--rtcp-fb pli|fir|none]

Serves the Annex-B H.264/H.265 file VIDEO in a loop as live video at
rtsp://host:PORT/live (any path), RTP interleaved over the RTSP connection
(RFC 2326 10.12), with one audio track:
  pcma, pcmu   a --tone Hz sine at --rate (8000 or 16000), 20 ms a packet
  aac          the ADTS frames of --aac, RFC 3640 AAC-hbr, one AU a packet
  opus         the packets of the Ogg Opus file --opus, RFC 7587
Both tracks send RTCP sender reports every second, with one wall clock
(--no-sr: none, so the receiver must align by arrival).
  --audio-first    the SDP lists the audio track before the video
  --audio-refuse   the audio SETUP is answered 461 (the video must go on)
  --audio-garbage  the audio track's packets are not what the SDP says

Keyframes: --gop N sends the file's keyframes N frames apart at least (the
others left out: a long GOP), --mid-gop starts each session past its first
one; --rtcp-fb pli (or fir) offers RTCP feedback for the video
(RTP/AVPF, a=rtcp-fb:96 nack pli / ccm fir), and a PLI (FIR) the client
sends on the video's RTCP channel makes the next frame the file's next
keyframe, said on stdout ("fake_rtsp: PLI").

The ONVIF audio back channel (the camera's speaker): a DESCRIBE with
"Require: www.onvif.org/ver20/backchannel" gets a third track,
trackID=9, a=sendonly, in --backchannel's format (pcmu: PT 0, pcma: PT
8, aac: MPEG4-GENERIC, which a G.711 client must refuse); set up and
played (alone or with the others), the RTP it is sent on its
interleaved channel is the talk, kept in --talk-wav (16-bit mono 8 kHz,
each session after the other) and a JSON line a session in --talk-log.
--backchannel none (the default) ignores the Require header, as cameras
without one do; --bc-551 answers it 551 Option not supported instead.

ONVIF analytics metadata (--metadata): the SDP has a third track,
m=application, a=rtpmap:107 vnd.onvif.metadata/90000, trackID=3. Set up
and played, it carries a tt:MetadataStream document a second (a tracked
object's box, no plate), each cut into RTP packets of at most 300 bytes,
the marker on the last. A datagram to --meta-ctl (UTF-8),
"PLATE <object id>|<text>", is a licence plate the camera read: a
document with that vehicle object and its tt:LicensePlateInfo goes at
once to every client playing the track (the text as numeric character
references when it starts with "&").
"""
import argparse
import os
import random
import socket
import struct
import sys
import threading
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from netip_server import access_units  # noqa: E402
from fake_audio import load, Speaker  # noqa: E402

SPEAKER = [None]
CLIENTS = []
CLIENTS_LOCK = threading.Lock()


def meta_doc(plate=None, obj="12"):
    """A tt:MetadataStream document as metadatastream.xsd has it."""
    t = time.strftime("%Y-%m-%dT%H:%M:%S", time.gmtime()) + ".000Z"
    box = ('<tt:Shape><tt:BoundingBox left="0.1" top="0.5" right="0.6" bottom="-0.2"/>'
           '<tt:CenterOfGravity x="0.35" y="0.15"/></tt:Shape>')
    if plate is None:
        app = box + '<tt:Class><tt:Type Likelihood="0.9">Human</tt:Type></tt:Class>'
    else:
        app = (box + '<tt:Class><tt:Type Likelihood="0.95">Vehicle</tt:Type></tt:Class>'
               '<tt:VehicleInfo><tt:Type Likelihood="0.8">Car</tt:Type></tt:VehicleInfo>'
               '<tt:LicensePlateInfo><tt:PlateNumber Likelihood="0.93">%s</tt:PlateNumber>'
               '<tt:PlateType>Normal</tt:PlateType><tt:CountryCode>RU</tt:CountryCode>'
               '</tt:LicensePlateInfo>' % plate)
    return ('<?xml version="1.0" encoding="UTF-8"?><tt:MetadataStream xmlns:tt="http://www.onvif.org/ver10/schema">'
            '<tt:VideoAnalytics><tt:Frame UtcTime="%s"><tt:Object ObjectId="%s"><tt:Appearance>%s'
            '</tt:Appearance></tt:Object></tt:Frame></tt:VideoAnalytics></tt:MetadataStream>'
            % (t, obj, app)).encode()


def meta_ctl(port):
    u = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    u.bind(("127.0.0.1", port))
    while True:
        d, _ = u.recvfrom(2048)
        line = d.decode("utf-8", "replace").strip()
        if not line.startswith("PLATE "):
            continue
        obj, _, text = line[6:].partition("|")
        if text.startswith("&"):
            text = text[1:]
            text = "".join("&#%d;" % ord(ch) if ord(ch) > 127 else ch for ch in text)
        doc = meta_doc(text, obj)
        with CLIENTS_LOCK:
            clients = list(CLIENTS)
        for c in clients:
            c.send_meta(doc)
        print("fake_rtsp: plate %s sent to %d client(s)" % (text, sum(1 for c in clients if c.mch is not None)),
              flush=True)


class Media:
    def __init__(self, a):
        self.h265 = a.video.endswith((".h265", ".hevc", ".265"))
        self.aus = access_units(open(a.video, "rb").read(), self.h265)
        self.fps = a.fps
        self.kind = a.audio
        self.rate, self.ch, self.asc = a.rate, 1, None
        self.frames, self.samples, self.rate, self.ch, self.asc = load(a.audio, a.rate, a.aac, a.opus, a.tone)

    def backchannel(self, a):
        k = a.backchannel
        if k == "pcmu":
            return "m=audio 0 RTP/AVP 0\r\na=rtpmap:0 PCMU/8000\r\na=control:trackID=9\r\na=sendonly\r\n"
        if k == "pcma":
            return "m=audio 0 RTP/AVP 8\r\na=rtpmap:8 PCMA/8000\r\na=control:trackID=9\r\na=sendonly\r\n"
        return ("m=audio 0 RTP/AVP 97\r\na=rtpmap:97 MPEG4-GENERIC/16000/1\r\n"
                "a=fmtp:97 streamtype=5;profile-level-id=15;mode=AAC-hbr;config=1408;sizelength=13;"
                "indexlength=3;indexdeltalength=3\r\na=control:trackID=9\r\na=sendonly\r\n")

    def sdp(self, a, ip, bc=False):
        v = "m=video 0 RTP/AVP 96\r\na=rtpmap:96 %s/90000\r\na=control:trackID=0\r\n" % ("H265" if self.h265 else "H264")
        if a.rtcp_fb != "none":
            v = v.replace("RTP/AVP 96", "RTP/AVPF 96") + ("a=rtcp-fb:96 nack pli\r\n" if a.rtcp_fb == "pli"
                                                           else "a=rtcp-fb:96 ccm fir\r\n")
        if self.kind == "none":
            au = ""
        elif self.kind in ("pcma", "pcmu"):
            pt = (8 if self.kind == "pcma" else 0) if self.rate == 8000 else 97
            au = "m=audio 0 RTP/AVP %d\r\n" % pt
            if pt == 97:
                au += "a=rtpmap:97 %s/%d\r\n" % (self.kind.upper(), self.rate)
            au += "a=control:trackID=1\r\n"
        elif self.kind == "aac":
            au = ("m=audio 0 RTP/AVP 97\r\na=rtpmap:97 MPEG4-GENERIC/%d/%d\r\n"
                  "a=fmtp:97 streamtype=5;profile-level-id=15;mode=AAC-hbr;config=%s;sizelength=13;"
                  "indexlength=3;indexdeltalength=3\r\na=control:trackID=1\r\n" % (self.rate, self.ch, self.asc.hex()))
        else:
            au = ("m=audio 0 RTP/AVP 111\r\na=rtpmap:111 opus/48000/2\r\na=fmtp:111 sprop-stereo=%d\r\n"
                  "a=control:trackID=1\r\n" % (1 if self.ch == 2 else 0))
        body = ("v=0\r\no=- 1 1 IN IP4 %s\r\ns=fake\r\nt=0 0\r\na=control:*\r\n" % ip) + \
               (au + v if a.audio_first else v + au)
        if a.metadata:
            body += "m=application 0 RTP/AVP 107\r\na=rtpmap:107 vnd.onvif.metadata/90000\r\na=control:trackID=3\r\n"
        return body + (self.backchannel(a) if bc else "")

    def audio_pt(self):
        return {"pcma": 8 if self.rate == 8000 else 97, "pcmu": 0 if self.rate == 8000 else 97,
                "aac": 97, "opus": 111}.get(self.kind, 0)


def nal_units(au):
    return [p for p in au.split(b"\x00\x00\x00\x01") if p]


class Client(threading.Thread):
    def __init__(self, sock, a, media):
        super().__init__(daemon=True)
        self.s, self.a, self.m = sock, a, media
        self.lock = threading.Lock()
        self.vch, self.ach, self.bch, self.mch = None, None, None, None
        self.mseq = random.getrandbits(16)
        self.mlock = threading.Lock()
        self.playing = False
        self.talking = False
        self.force_key = False

    def send(self, data):
        with self.lock:
            self.s.sendall(data)

    def rtp(self, ch, pt, marker, seq, ts, ssrc, payload):
        pkt = struct.pack(">BBHII", 0x80, pt | (0x80 if marker else 0), seq & 0xFFFF, ts & 0xFFFFFFFF, ssrc) + payload
        self.send(b"$" + bytes([ch]) + struct.pack(">H", len(pkt)) + pkt)

    def send_meta(self, doc):
        """A metadata document in packets of at most 300 bytes, the marker on the last."""
        if self.mch is None or not self.playing:
            return
        ts = int(time.time() * 90000)
        parts = [doc[i:i + 300] for i in range(0, len(doc), 300)]
        try:
            with self.mlock:                    # one document's packets together, in order
                for k, part in enumerate(parts):
                    self.rtp(self.mch, 107, k == len(parts) - 1, self.mseq, ts, 0x4D455441, part)
                    self.mseq += 1
        except OSError:
            pass

    def sr(self, ch, ssrc, rtp_ts, pkts, octets):
        now = time.time() + 2208988800
        sec = int(now)
        frac = int((now - sec) * 4294967296) & 0xFFFFFFFF
        pkt = struct.pack(">BBHIIIIII", 0x80, 200, 6, ssrc, sec, frac, rtp_ts & 0xFFFFFFFF, pkts, octets)
        self.send(b"$" + bytes([ch + 1]) + struct.pack(">H", len(pkt)) + pkt)

    def stream(self):
        m, a = self.m, self.a
        vssrc, assrc = random.getrandbits(32), random.getrandbits(32)
        v0, a0 = random.getrandbits(32), random.getrandbits(32)
        vseq, aseq = random.getrandbits(16), random.getrandbits(16)
        t0 = time.time()
        vi = ai = 0
        vsamples = asamples = 0
        next_sr = t0
        next_meta = t0 + 1.0
        vp = ap = 0
        since_key = 0 if a.mid_gop else None
        if a.mid_gop:
            vi = len(m.aus) * 3 // 5
            t0 -= vi / m.fps
        while self.playing:
            tv = t0 + vi / m.fps
            ta = t0 + asamples / m.rate if (self.ach is not None and m.frames) else 1e18
            now = time.time()
            if self.mch is not None and now >= next_meta:
                self.send_meta(meta_doc())
                next_meta = now + 1.0
            if now >= next_sr and not a.no_sr:
                self.sr(self.vch, vssrc, v0 + int((now - t0) * 90000), vp, 0)
                if self.ach is not None and m.frames:
                    self.sr(self.ach, assrc, a0 + int((now - t0) * m.rate), ap, 0)
                next_sr = now + 1.0
            t = min(tv, ta)
            if t > now:
                time.sleep(min(t - now, 0.05))
                continue
            if tv <= ta:
                key, au = m.aus[vi % len(m.aus)]
                skip = self.force_key and not key
                if key and self.force_key:
                    self.force_key = False
                elif key and a.gop and since_key is not None and since_key < a.gop:
                    skip = True
                if skip:
                    vi += 1
                    t0 -= 1.0 / m.fps           # left out, not waited for
                    if since_key is not None:
                        since_key += 1
                    continue
                since_key = 0 if key else (None if since_key is None else since_key + 1)
                ts = v0 + vi * 90000 // m.fps
                nals = nal_units(au)
                for k, nal in enumerate(nals):
                    last = k == len(nals) - 1
                    if len(nal) <= 1400:
                        self.rtp(self.vch, 96, last, vseq, ts, vssrc, nal)
                        vseq += 1
                        vp += 1
                        continue
                    if m.h265:
                        hdr = bytes([(nal[0] & 0x81) | 49 << 1, nal[1]])
                        typ, body = (nal[0] >> 1) & 0x3F, nal[2:]
                    else:
                        hdr = bytes([(nal[0] & 0xE0) | 28])
                        typ, body = nal[0] & 0x1F, nal[1:]
                    for off in range(0, len(body), 1400):
                        chunk = body[off:off + 1400]
                        fu = typ | (0x80 if off == 0 else 0) | (0x40 if off + 1400 >= len(body) else 0)
                        self.rtp(self.vch, 96, last and off + 1400 >= len(body), vseq, ts, vssrc,
                                 hdr + bytes([fu]) + chunk)
                        vseq += 1
                        vp += 1
                vi += 1
            else:
                k = ai % len(m.frames)
                frame = m.frames[k]
                ts = a0 + asamples
                if a.audio_garbage:
                    payload = b"\xff" * 7                       # AAC: header length past the end; Opus: bad TOC
                    if m.kind in ("pcma", "pcmu"):
                        payload = frame
                    pt = m.audio_pt() ^ 1
                elif m.kind == "aac":
                    payload = struct.pack(">HH", 16, len(frame) << 3) + frame
                    pt = 97
                else:
                    payload = frame
                    pt = m.audio_pt()
                self.rtp(self.ach, pt, 1, aseq, ts, assrc, payload)
                aseq += 1
                ap += 1
                asamples += m.samples[k]
                ai += 1

    def rtcp(self, pkt):
        """The client's RTCP on the video's channel: a PLI or FIR asks for a keyframe."""
        while len(pkt) >= 4:
            fmt, pt, words = pkt[0] & 0x1F, pkt[1], struct.unpack(">H", pkt[2:4])[0]
            if pt == 206 and fmt in (1, 4):
                kind = "PLI" if fmt == 1 else "FIR"
                print("fake_rtsp: %s" % kind, flush=True)
                if kind.lower() == self.a.rtcp_fb:
                    self.force_key = True
            pkt = pkt[4 + 4 * words:]

    def reply(self, cseq, code="200 OK", extra="", body=""):
        head = "RTSP/1.0 %s\r\nCSeq: %s\r\nSession: 12345678;timeout=60\r\n%s" % (code, cseq, extra)
        if body:
            head += "Content-Type: application/sdp\r\nContent-Length: %d\r\n" % len(body)
        self.send((head + "\r\n" + body).encode())

    def run(self):
        buf = b""
        try:
            while True:
                d = self.s.recv(4096)
                if not d:
                    break
                buf += d
                while True:
                    if buf.startswith(b"$"):
                        if len(buf) < 4:
                            break
                        n = 4 + struct.unpack(">H", buf[2:4])[0]
                        if len(buf) < n:
                            break
                        if self.vch is not None and buf[1] == self.vch + 1:
                            self.rtcp(buf[4:n])
                        if self.talking and buf[1] == self.bch and n >= 16 and buf[4] >> 6 == 2:
                            pt = buf[5] & 0x7F
                            cc = buf[4] & 0x0F
                            SPEAKER[0].audio("pcma" if pt == 8 else "pcmu", buf[16 + 4 * cc:n])
                        buf = buf[n:]
                        continue
                    end = buf.find(b"\r\n\r\n")
                    if end < 0:
                        break
                    req, buf = buf[:end].decode(errors="replace"), buf[end + 4:]
                    self.handle(req)
        except OSError:
            pass
        finally:
            self.playing = False
            with CLIENTS_LOCK:
                if self in CLIENTS:
                    CLIENTS.remove(self)
            if self.talking:
                self.talking = False
                SPEAKER[0].stop("hung up")
            self.s.close()

    def handle(self, req):
        lines = req.split("\r\n")
        method, url = lines[0].split(" ")[:2]
        hdr = {}
        for l in lines[1:]:
            if ":" in l:
                k, v = l.split(":", 1)
                hdr[k.strip().lower()] = v.strip()
        cseq = hdr.get("cseq", "0")
        if method == "OPTIONS":
            self.reply(cseq, extra="Public: OPTIONS, DESCRIBE, SETUP, PLAY, TEARDOWN, GET_PARAMETER\r\n")
        elif method == "DESCRIBE":
            ip = self.s.getsockname()[0]
            base = url if url.endswith("/") else url + "/"
            req = "www.onvif.org/ver20/backchannel" in hdr.get("require", "")
            if req and self.a.bc_551:
                self.reply(cseq, "551 Option not supported", extra="Unsupported: www.onvif.org/ver20/backchannel\r\n")
                return
            bc = req and self.a.backchannel != "none"
            self.reply(cseq, extra="Content-Base: %s\r\n" % base, body=self.m.sdp(self.a, ip, bc))
        elif method == "SETUP":
            tr = hdr.get("transport", "")
            if "interleaved=" not in tr:
                self.reply(cseq, "461 Unsupported Transport")
                return
            ch = int(tr.split("interleaved=")[1].split("-")[0])
            if "trackID=9" in url:
                if self.a.backchannel == "none":
                    self.reply(cseq, "404 Not Found")
                    return
                self.bch = ch
            elif "trackID=3" in url:
                if not self.a.metadata:
                    self.reply(cseq, "404 Not Found")
                    return
                self.mch = ch
            elif "trackID=1" in url:
                if self.a.audio_refuse or self.m.kind == "none":
                    self.reply(cseq, "461 Unsupported Transport")
                    return
                self.ach = ch
            else:
                self.vch = ch
            self.reply(cseq, extra="Transport: RTP/AVP/TCP;unicast;interleaved=%d-%d\r\n" % (ch, ch + 1))
            print("fake_rtsp: SETUP %s on %d" % (url, ch), flush=True)
        elif method == "PLAY":
            self.reply(cseq, extra="Range: npt=0.000-\r\n")
            if self.bch is not None and not self.talking:
                self.talking = True
                SPEAKER[0].start("%s:%d" % self.s.getpeername(), "PLAY")
            if not self.playing and self.vch is not None:
                self.playing = True
                threading.Thread(target=self.stream, daemon=True).start()
        elif method == "TEARDOWN":
            self.reply(cseq)
            self.playing = False
            if self.talking:
                self.talking = False
                SPEAKER[0].stop()
        else:
            self.reply(cseq)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("video")
    ap.add_argument("--port", type=int, default=8554)
    ap.add_argument("--fps", type=int, default=25)
    ap.add_argument("--audio", default="pcma", choices=["pcma", "pcmu", "aac", "opus", "none"])
    ap.add_argument("--rate", type=int, default=8000)
    ap.add_argument("--tone", type=int, default=1000)
    here = os.path.join(os.path.dirname(os.path.abspath(__file__)), "data")
    ap.add_argument("--aac", default=os.path.join(here, "tone_16k.aac"))
    ap.add_argument("--opus", default=os.path.join(here, "tone_48k.opus"))
    ap.add_argument("--audio-first", action="store_true")
    ap.add_argument("--audio-refuse", action="store_true")
    ap.add_argument("--audio-garbage", action="store_true")
    ap.add_argument("--no-sr", action="store_true")
    ap.add_argument("--backchannel", default="none", choices=["pcmu", "pcma", "aac", "none"])
    ap.add_argument("--bc-551", action="store_true")
    ap.add_argument("--talk-wav", default="")
    ap.add_argument("--talk-log", default="")
    ap.add_argument("--metadata", action="store_true")
    ap.add_argument("--gop", type=int, default=0)
    ap.add_argument("--mid-gop", action="store_true")
    ap.add_argument("--rtcp-fb", default="none", choices=["pli", "fir", "none"])
    ap.add_argument("--meta-ctl", type=int, default=0)
    a = ap.parse_args()
    if a.meta_ctl:
        threading.Thread(target=meta_ctl, args=(a.meta_ctl,), daemon=True).start()
    SPEAKER[0] = Speaker(a.talk_wav, a.talk_log)
    m = Media(a)
    srv = socket.socket()
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind(("0.0.0.0", a.port))
    srv.listen(8)
    print("fake_rtsp: %s with %s audio (%d Hz) on :%d" % (a.video, a.audio, m.rate, a.port), flush=True)
    while True:
        c, _ = srv.accept()
        c.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        cl = Client(c, a, m)
        with CLIENTS_LOCK:
            CLIENTS.append(cl)
        cl.start()


if __name__ == "__main__":
    main()
