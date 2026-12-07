#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""End-to-end test of LLDP (docs/management.md, LLDP) on a veth pair.

    lldp_test.py VIGILD

Needs CAP_NET_ADMIN and CAP_NET_RAW in a network namespace of its own (a
container: docker run --cap-add NET_ADMIN --cap-add NET_RAW ...); skipped
(77) without them, as on CI. vigild announces on va; this script is the
switch on vb: it reads vigild's frame (chassis the MAC of va, port va, the
host name, the management address, TTL 4 x the interval), answers with a
switch's own (a tagged one, PVID 20) and finds it through
GET /api/v1/network/lldp; the switch's shutdown frame removes it; LLDP
turned off sends vigild's own shutdown frame (TTL 0). Only the standard
library.
"""
import base64
import json
import os
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.request

# openssl passwd -6 -salt vigiltestsalt secret
HASH = ("$6$vigiltestsalt$YNf0cVVTPqcmB27N7LaoJSiqJTsS7DvT6GejoILXrgfuBwdj8rCp9"
        "lnFrtSM5TO4kEOwYmcBLCsL4TzvT5U4b1")
MCAST = bytes.fromhex("0180c200000e")
SW_MAC = bytes.fromhex("001b21aabbcc")
failures = []


def check(cond, what):
    print(("ok   " if cond else "FAIL ") + what, flush=True)
    if not cond:
        failures.append(what)
    return cond


def ip(*args):
    return subprocess.run([os.environ.get("IP", "ip")] + list(args), capture_output=True, text=True)


def api(port, method, path, body=None):
    req = urllib.request.Request("http://127.0.0.1:%d/api/v1%s" % (port, path), method=method,
                                 data=None if body is None else json.dumps(body).encode())
    req.add_header("Authorization", "Basic " + base64.b64encode(b"root:secret").decode())
    req.add_header("Content-Type", "application/json")
    try:
        with urllib.request.urlopen(req, timeout=10) as r:
            return r.status, json.loads(r.read() or b"null")
    except urllib.error.HTTPError as e:
        return e.code, None
    except OSError:
        return 0, None


def tlvs(frame):
    """The TLVs of an LLDP frame: [(type, value)], or None."""
    at = 12
    if frame[at:at + 2] == b"\x81\x00":
        at += 4
    if frame[at:at + 2] != b"\x88\xcc":
        return None
    at += 2
    out = []
    while at + 2 <= len(frame):
        h = struct.unpack(">H", frame[at:at + 2])[0]
        t, n = h >> 9, h & 0x1ff
        out.append((t, frame[at + 2:at + 2 + n]))
        at += 2 + n
        if t == 0:
            return out
    return None


def tlv(t, v):
    return struct.pack(">H", t << 9 | len(v)) + v


def switch_frame(ttl):
    body = (tlv(1, b"\x04" + SW_MAC) + tlv(2, b"\x07Gi1/0/3") + tlv(3, struct.pack(">H", ttl)) +
            tlv(4, b"uplink to NVR") + tlv(5, b"core-sw") + tlv(7, struct.pack(">HH", 0x14, 0x04)) +
            tlv(8, bytes([5, 1, 10, 0, 0, 1, 2, 0, 0, 0, 3, 0])) +
            tlv(127, bytes([0x00, 0x80, 0xc2, 0x01, 0x00, 0x14])) + tlv(0, b""))
    return MCAST + SW_MAC + b"\x81\x00\x00\x14\x88\xcc" + body


def recv_lldp(s, secs, want=None):
    end = time.time() + secs
    while time.time() < end:
        s.settimeout(max(0.1, end - time.time()))
        try:
            f, addr = s.recvfrom(2048)
        except socket.timeout:
            break
        if addr[2] == socket.PACKET_OUTGOING:
            continue
        t = tlvs(f)
        if t and (want is None or want(f, t)):
            return f, t
    return None, None


def main():
    vigild = os.path.abspath(sys.argv[1])
    if ip("link", "add", "va", "type", "veth", "peer", "name", "vb").returncode != 0:
        print("SKIP: no veth here (needs CAP_NET_ADMIN in a network namespace of its own)")
        return 77
    try:
        raw = socket.socket(socket.AF_PACKET, socket.SOCK_RAW, socket.htons(0x88cc))
    except PermissionError:
        ip("link", "del", "va")
        print("SKIP: no raw sockets (CAP_NET_RAW)")
        return 77
    ip("addr", "add", "192.0.2.5/24", "dev", "va")
    ip("link", "set", "va", "up")
    ip("link", "set", "vb", "up")
    raw.bind(("vb", 0))
    va_mac = bytes.fromhex(open("/sys/class/net/va/address").read().strip().replace(":", ""))
    tmp = tempfile.mkdtemp(prefix="vigil-lldp-")
    with open(os.path.join(tmp, "shadow"), "w") as f:
        f.write("root:%s:19000:0:99999:7:::\n" % HASH)
    port = 18000 + os.getpid() % 1000
    cfg = os.path.join(tmp, "vigil.yaml")
    with open(cfg, "w") as f:
        f.write("api:\n  listen: 127.0.0.1:%d\n  shadow: %s\n  users: %s\n"
                "web:\n  enabled: false\nonvif_server:\n  enabled: false\nrtsp_server:\n  enabled: false\n"
                "netip_server:\n  enabled: false\nlldp:\n  enabled: true\n  interval: 5\n  interfaces: va\n"
                % (port, json.dumps(os.path.join(tmp, "shadow")), json.dumps(os.path.join(tmp, "users.yaml"))))
    vd = subprocess.Popen([vigild, "-f", cfg, "-o", "none", "-t", "120"], stdout=open(os.path.join(tmp, "vigild.log"), "w"),
                          stderr=subprocess.STDOUT)
    try:
        f, t = recv_lldp(raw, 10, lambda f, t: f[6:12] == va_mac)
        if not check(t is not None, "vigild's frame on vb"):
            return 1
        d = dict((k, v) for k, v in t)
        check(f[:6] == MCAST and d.get(1) == b"\x04" + va_mac and d.get(2) == b"\x05va",
              "to the nearest-bridge address; chassis the MAC of va, port va")
        check(struct.unpack(">H", d[3])[0] == 20, "TTL 4 x the interval: %d" % struct.unpack(">H", d[3])[0])
        check(d.get(5) == socket.gethostname().encode() and d.get(6, b"").startswith(b"vigil "),
              "system name the host name, description vigil's: %r %r" % (d.get(5), d.get(6)))
        check(d.get(7) == b"\x00\x80\x00\x80" and d.get(8, b"")[:6] == bytes([5, 1, 192, 0, 2, 5]),
              "a station; management address 192.0.2.5")
        raw.send(switch_frame(120))
        nb, end = None, time.time() + 10
        while time.time() < end and not nb:
            st, r = api(port, "GET", "/network/lldp")
            if st == 200 and r["neighbors"]:
                nb = r
            else:
                time.sleep(0.3)
        if check(nb is not None, "the switch is listed"):
            n = nb["neighbors"][0]
            check(n["interface"] == "va" and n["chassis_id"] == "00:1b:21:aa:bb:cc" and n["port_id"] == "Gi1/0/3"
                  and n["system_name"] == "core-sw" and n["management_address"] == "10.0.0.1" and n["vlan"] == 20
                  and n["capabilities"] == "bridge, router" and n["enabled_capabilities"] == "bridge"
                  and 0 < n["expires_in"] <= 120, "as the switch said: %s" % json.dumps(n))
            check(nb["interfaces"] == [{"name": "va", "sending": True, "last_sent": nb["interfaces"][0].get("last_sent")}]
                  and nb["enabled"] is True, "announced on va: %s" % json.dumps(nb["interfaces"]))
        raw.send(switch_frame(0))
        gone, end = False, time.time() + 5
        while time.time() < end and not gone:
            st, r = api(port, "GET", "/network/lldp")
            gone = st == 200 and not r["neighbors"]
            time.sleep(0.2)
        check(gone, "the switch's shutdown frame removes it")
        st, _ = api(port, "PUT", "/config/lldp", {"enabled": False})
        check(st == 200, "LLDP turned off (%s)" % st)
        f, t = recv_lldp(raw, 5, lambda f, t: f[6:12] == va_mac and dict(t).get(3) == b"\x00\x00")
        check(t is not None, "vigild's shutdown frame (TTL 0)")
        f, t = recv_lldp(raw, 7, lambda f, t: f[6:12] == va_mac)
        check(t is None, "and nothing after it")
        st, r = api(port, "GET", "/network/lldp")
        check(st == 200 and r["enabled"] is False and r["interfaces"] == [], "off: no interface")
    finally:
        vd.terminate()
        try:
            vd.wait(10)
        except subprocess.TimeoutExpired:
            vd.kill()
        if failures:
            print(open(os.path.join(tmp, "vigild.log")).read()[-3000:])
        shutil.rmtree(tmp, ignore_errors=True)
        ip("link", "del", "va")
    print("%d failure(s)" % len(failures))
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
