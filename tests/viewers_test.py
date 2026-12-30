#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Every stream of a full recorder to several viewers at once.

    viewers_test.py VIGILD H264_CLIP

36 cameras (one netip_server.py answers for all), then:
  - a NETIP client takes the main and the sub-stream of each, 72 streams;
  - a second one takes the same 72: vigild's memory hardly grows, the
    pictures being shared (view_mem.h);
  - an RTSP client takes the 36 sub-streams, a browser's live view 36
    tiles, while the others go on;
  - a client that stops reading its 36 main streams: the others lose
    nothing, vigild's memory stays within the viewers' budget;
  - the clients gone, their connections and threads are too.
"""
import os
import selectors
import shutil
import socket
import subprocess
import sys
import tempfile
import threading
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from netip_srv_test import Conn, HASH, HDR, monitor_req, sofia   # noqa: E402
from test_ports import free_port                                 # noqa: E402
from webui_test import Live, Web                                 # noqa: E402

CAMS = 36
failures = []


def check(cond, what):
    print(("ok   " if cond else "FAIL ") + what, flush=True)
    if not cond:
        failures.append(what)
    return cond


def proc(pid):
    out = {}
    with open("/proc/%d/status" % pid) as f:
        for line in f:
            k, _, v = line.partition(":")
            if k in ("VmRSS", "Threads"):
                out[k] = int(v.split()[0])
    return out["VmRSS"], out["Threads"], len(os.listdir("/proc/%d/fd" % pid))


def units(data):
    """The NAL units of an Annex-B buffer, without their trailing zeros."""
    return [u.rstrip(b"\0") for u in data.split(b"\0\0\1")[1:]]


CLIP = set()                    # the clip's units: what a viewer gets must be among them


class Stream:
    """One media connection: its messages taken apart, frames counted,
    each picture's units compared with the clip's."""

    def __init__(self, sock, buf=b""):
        self.s, self.buf = sock, bytearray(buf)
        self.first, self.frames, self.need, self.bad, self.au = None, 0, 0, 0, bytearray()

    def feed(self, data):
        self.buf += data
        while len(self.buf) >= 20:
            _, _, _, _, _, _, msgid, n = HDR.unpack(self.buf[:20])
            if len(self.buf) < 20 + n:
                return
            if msgid == 1412:
                self.media(bytes(self.buf[20:20 + n]))
            del self.buf[:20 + n]

    def media(self, d):
        if self.need <= 0:
            tag = int.from_bytes(d[:4], "big")
            if tag not in (0x1FC, 0x1FD):
                self.bad += 1
                return
            head = 16 if tag == 0x1FC else 8
            self.need = int.from_bytes(d[head - 4:head], "little")
            self.first = self.first or tag
            self.frames += 1
            self.au.clear()
            d = d[head:]
        self.need -= len(d)
        self.au += d
        self.bad += self.need < 0
        if not self.need:
            self.bad += any(u not in CLIP for u in units(bytes(self.au))) or not units(bytes(self.au))


class Reader(threading.Thread):
    """Every stream of a client read by one thread, until stop()."""

    def __init__(self, streams):
        super().__init__(daemon=True)
        self.streams, self.quit = streams, False
        self.sel = selectors.DefaultSelector()
        self.ended = 0
        for st in streams:
            st.s.setblocking(False)
            self.sel.register(st.s, selectors.EVENT_READ, st)

    def run(self):
        while not self.quit:
            for key, _ in self.sel.select(0.2):
                try:
                    d = key.fileobj.recv(1 << 18)
                except BlockingIOError:
                    continue
                except OSError:
                    d = b""
                if not d:
                    self.ended += 1
                    self.sel.unregister(key.fileobj)
                    continue
                key.data.feed(d)

    def stop(self):
        self.quit = True
        self.join()
        for st in self.streams:
            st.s.close()


class Rtp:
    """One interleaved RTSP session: its packets counted, by sequence,
    each unit put together (RFC 6184) and compared with the clip's."""

    def __init__(self, sock):
        self.s, self.buf, self.frames, self.gaps, self.seq = sock, bytearray(), 0, 0, None
        self.fu, self.bad = None, 0

    def feed(self, data):
        self.buf += data
        while len(self.buf) >= 4:
            if self.buf[0] != 0x24:             # the PLAY's answer
                i = self.buf.find(b"\r\n\r\n")
                if i < 0:
                    return
                del self.buf[:i + 4]
                continue
            n = int.from_bytes(self.buf[2:4], "big")
            if len(self.buf) < 4 + n:
                return
            if not self.buf[1]:
                seq = int.from_bytes(self.buf[6:8], "big")
                self.gaps += self.seq is not None and seq != (self.seq + 1) & 0xFFFF
                self.seq = seq
                self.frames += self.buf[5] >> 7
                self.payload(bytes(self.buf[16:4 + n]))
            del self.buf[:4 + n]


    def payload(self, d):
        if d[0] & 31 != 28:
            self.bad += d.rstrip(b"\0") not in CLIP
            return
        if d[1] & 0x80:
            self.fu = bytearray([d[0] & 0xE0 | d[1] & 31])
        if self.fu is not None:
            self.fu += d[2:]
            if d[1] & 0x40:
                self.bad += bytes(self.fu).rstrip(b"\0") not in CLIP
                self.fu = None


def netip_client(port, streams=("Main", "Extra1")):
    """Logs in, claims every camera's streams on a connection each, starts
    them: (the control connection, its media sockets, refused claims)."""
    ctl = Conn(port)
    rid, r = ctl.login("viewer", "secret")
    socks, refused = [], 0
    for ch in range(CAMS):
        for kind in streams:
            c = Conn(port)
            c.session = ctl.session
            rid, r = c.reply(1413, monitor_req(ctl.session, "Claim", ch, kind))
            refused += r.get("Ret") != 100
            socks.append(c.s)
            ctl.send(1410, monitor_req(ctl.session, "Start", ch, kind))
    ctl.s.settimeout(5)
    for _ in range(CAMS * len(streams)):
        while ctl.msg()[0] != 1411:
            pass
    return ctl, socks, refused


def rtsp_play(port, ch):
    s = socket.create_connection(("127.0.0.1", port), timeout=5)
    url = "rtsp://127.0.0.1:%d/ch%d/sub" % (port, ch)
    f, sess = s.makefile("rb", buffering=0), ""

    def ask(method, u, extra=""):
        s.sendall(("%s %s RTSP/1.0\r\nCSeq: 1\r\n%s\r\n" % (method, u, extra)).encode())
    for method, u, extra in (("DESCRIBE", url, ""), ("SETUP", url + "/trackID=0",
                             "Transport: RTP/AVP/TCP;unicast;interleaved=0-1\r\n")):
        ask(method, u, extra)
        head = b""
        while not head.endswith(b"\r\n\r\n"):
            b = f.read(1)
            if not b:
                raise EOFError("%s %s: closed after %r" % (method, u, head))
            head += b
        if b" 200 " not in head.split(b"\r\n")[0]:
            s.close()
            return None
        for line in head.decode().split("\r\n"):
            if line.lower().startswith("session:"):
                sess = line.split(":")[1].split(";")[0].strip()
            if line.lower().startswith("content-length:"):
                left = int(line.split(":")[1])
                while left:
                    b = f.read(left)
                    if not b:
                        raise EOFError("%s %s: %d bytes of its body missing" % (method, u, left))
                    left -= len(b)
    ask("PLAY", url, "Session: %s\r\n" % sess)
    return s


def main():
    vigild, clip = sys.argv[1:3]
    ram_kb = int(sys.argv[3]) if len(sys.argv) > 3 else 0       # a board with so much RAM, by a fake /proc/meminfo
    tmp = tempfile.mkdtemp(prefix="vigil-viewers-", dir=os.getcwd())
    procs = []
    try:
        run(vigild, clip, tmp, procs, ram_kb)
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


def run(vigild, clip, tmp, procs, ram_kb):
    CLIP.update(units(open(clip, "rb").read()))
    cam, port, rport, wport = free_port(), free_port(), free_port(), free_port()
    procs.append(subprocess.Popen([sys.executable, HERE + "/netip_server.py", clip, "--port", str(cam),
                                   "--password", "cam", "--fps", "10", "--sub-fps", "10"],
                                  stdout=subprocess.DEVNULL, stderr=subprocess.STDOUT))
    with open(tmp + "/shadow", "w") as f:
        f.write("root:%s:19000:0:99999:7:::\n" % HASH)
    with open(tmp + "/users.yaml", "w") as f:
        f.write("groups:\n  - name: viewer\n    live: true\nusers:\n  - name: viewer\n    group: viewer\n"
                "    password: \"%s\"\n    netip_password: \"%s\"\n" % (HASH, sofia("secret")))
    os.chmod(tmp + "/users.yaml", 0o600)
    with open(tmp + "/a.yaml", "w") as f:
        f.write("cameras:\n" + "  - url: \"netip://admin:cam@127.0.0.1:%d/\"\n" % cam * CAMS +
                "api:\n  listen: \"\"\n  shadow: \"%s/shadow\"\n  users: \"%s/users.yaml\"\n"
                "web:\n  listen: \"127.0.0.1:%d\"\nnetip_server:\n  port: %d\n"
                "rtsp_server:\n  port: %d\n  auth: false\nonvif_server:\n  enabled: false\n"
                % (tmp, tmp, wport, port, rport))
    log = open(tmp + "/a.log", "w")
    env = dict(os.environ)
    if ram_kb:
        os.makedirs(tmp + "/root/proc")
        with open(tmp + "/root/proc/meminfo", "w") as f:
            f.write("MemTotal: %d kB\nMemFree: %d kB\nMemAvailable: %d kB\n" % (ram_kb, ram_kb // 2, ram_kb // 2))
        env["VIGIL_SYS_ROOT"] = tmp + "/root"
    p = subprocess.Popen([vigild, "-f", tmp + "/a.yaml"], stdout=log, stderr=subprocess.STDOUT, env=env)
    procs.append(p)
    end = time.time() + 30
    while time.time() < end and open(tmp + "/a.log").read().count(": live H.264") < CAMS:
        time.sleep(0.3)
    n = open(tmp + "/a.log").read().count(": live H.264")
    if not check(n >= CAMS, "%d cameras live (%d)" % (CAMS, n)):
        return
    time.sleep(2)
    base = proc(p.pid)
    print("     no viewers: %d KB, %d threads, %d descriptors" % base)

    def started(r):
        return all(s.frames >= 5 for s in r.streams)

    def wait(r, secs=20):
        end = time.time() + secs
        while time.time() < end and not started(r):
            time.sleep(0.2)
        return started(r)

    # ---- every stream, then every stream again
    readers, ctls, rss = [], [], []
    for who in ("a", "a second"):
        ctl, socks, refused = netip_client(port)
        r = Reader([Stream(s) for s in socks])
        r.start()
        ctls.append(ctl)
        readers.append(r)
        ok = wait(r)
        check(not refused and ok and all(s.first == 0x1FC and not s.bad for s in r.streams),
              "%s NETIP client: %d streams at once, each from a keyframe, whole (%d refused, %d playing)" %
              (who, len(socks), refused, sum(s.frames >= 5 for s in r.streams)))
        time.sleep(3)
        rss.append(proc(p.pid))
        print("     with it: %d KB, %d threads, %d descriptors" % rss[-1])
    # its connections and their threads, not another copy of the pictures
    grown = rss[1][0] - rss[0][0]
    check(grown < 72 * 40, "the second client's 72 streams took %d KB (%d a stream)" % (grown, grown // 72))

    # ---- RTSP and a browser on top
    socks = [rtsp_play(rport, ch + 1) for ch in range(CAMS)]
    got = [s for s in socks if s]
    r = Reader([Rtp(s) for s in got])
    r.start()
    ok = wait(r)
    time.sleep(2)
    check(len(got) == CAMS and ok and not any(s.gaps or s.bad for s in r.streams),
          "an RTSP client: %d sub-streams at once, no packet missing, the camera's own bytes (%d playing, %d bad units)" %
          (len(got), sum(s.frames >= 5 for s in r.streams), sum(s.bad for s in r.streams)))
    readers.append(r)
    # the second of a stream starts at what is kept of it: pictures from before it came
    late = Reader([Rtp(s) for s in (rtsp_play(rport, ch + 1) for ch in range(CAMS)) if s])
    late.start()
    ok = wait(late)
    late.stop()
    check(len(late.streams) == CAMS and ok and not any(s.gaps or s.bad for s in late.streams),
          "a second RTSP client of the same: the pictures kept are whole (%d playing, %d bad units)" %
          (sum(s.frames >= 5 for s in late.streams), sum(s.bad for s in late.streams)))
    web = Web(wport)
    check(web.login("viewer", "secret") == 303, "the browser logs in")
    live = Live(web.ws("/live"))
    live.play([{"id": i, "camera": i + 1, "stream": "sub"} for i in range(CAMS)])
    live.run(15, lambda v: sum(len(t["frags"]) >= 5 for t in v.tiles.values()) == CAMS)
    n = sum(bool(t["init"]) and len(t["frags"]) >= 5 and t["frags"][0][0] for t in live.tiles.values())
    bad = 0
    for t in live.tiles.values():
        for _, frag in t["frags"]:
            d = frag[frag.index(b"mdat") + 4:]
            while d:
                k = int.from_bytes(d[:4], "big")
                bad += d[4:4 + k].rstrip(b"\0") not in CLIP
                d = d[4 + k:]
    check(n == CAMS and not bad, "a browser: %d tiles playing, each from a keyframe, the camera's own bytes "
          "(%d, %d bad units)" % (CAMS, n, bad))
    now = proc(p.pid)
    print("     with them: %d KB, %d threads, %d descriptors" % now)

    # ---- one that stops reading
    ctl, stalled, refused = netip_client(port, ("Main",))
    before = [s.frames for s in readers[0].streams]
    t0 = time.time()
    peak = 0
    while time.time() - t0 < 4:                 # less than the 5 s a client may take nothing
        live.run(0.2)
        peak = max(peak, proc(p.pid)[0])
    secs = time.time() - t0
    rates = [(s.frames - b) / secs for s, b in zip(readers[0].streams, before)]
    check(not refused and min(rates) > 7, "36 stalled main streams: the others go on at %.1f to %.1f of 10 pictures/s" %
          (min(rates), max(rates)))
    budget = int(open(tmp + "/a.log").read().split("network viewers ")[1].split()[0])
    check(peak - now[0] < budget * 5 // 3, "... and hold %d KB at most (the viewers' budget is %d KB)" % (peak - now[0], budget))
    check(not any(r.ended for r in readers) and not any(s.bad for r in readers[:2] for s in r.streams) and
          not any(s.gaps or s.bad for s in readers[2].streams), "no client lost a picture or its connection")
    for s in stalled:
        s.close()

    # ---- all gone
    live.ws.s.close()
    for r in readers:
        r.stop()
    for c in ctls + [ctl]:
        c.close()
    end = time.time() + 20
    while time.time() < end and proc(p.pid)[2] > base[2] + 8:
        time.sleep(0.3)
    after = proc(p.pid)
    print("     all gone: %d KB, %d threads, %d descriptors" % after)
    check(after[1] <= base[1] + 4 and after[2] <= base[2] + 8, "the clients gone, their threads and descriptors too")
    check(p.poll() is None, "vigild still runs")


if __name__ == "__main__":
    sys.exit(main())
