#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""A plugin for the tests (docs/plugins.md): takes TCP clients on the port
it is set to and hands them to vigild. "relay": the client's own socket;
"p2p": one end of a socket pair, the bytes copied, as a plugin must whose
clients do not come over TCP. What vigild says is printed (its log)."""
import json
import selectors
import socket
import subprocess
import sys

ctl = socket.socket(fileno=3)
sel = selectors.DefaultSelector()
sel.register(ctl, selectors.EVENT_READ, "ctl")
listener, way, peer = None, "relay", {}


def tell(o, fds=()):
    data = [json.dumps(o).encode()]
    if fds:
        socket.send_fds(ctl, data, fds)
    else:
        ctl.send(data[0])


def end(s):
    for x in (s, peer.pop(s, None)):
        if x:
            peer.pop(x, None)
            sel.unregister(x)
            x.close()


while True:
    for key, _ in sel.select():
        s = key.fileobj
        if key.data == "ctl":
            msg = ctl.recv(65536)
            if not msg:
                sys.exit(0)                     # vigild is gone
            m = json.loads(msg)
            print(json.dumps(m, sort_keys=True), flush=True)
            if m["op"] == "settings":
                if not m["enabled"]:            # off: only the QR code's text is asked for
                    tell({"op": "state", "serial": "gate-serial",
                          "values": {"me": "gate-" + m["mac"]}})
                    sys.exit(0)
                way = m["settings"]["way"]
                if listener:
                    sel.unregister(listener)
                    listener.close()
                listener = socket.create_server(("127.0.0.1", int(m["settings"]["port"])), backlog=128)
                sel.register(listener, selectors.EVENT_READ, "accept")
                tell({"op": "state", "online": True, "message": "Ready", "serial": "gate-serial",
                      "values": {"address": {"text": "Ready", "detail": "gate:%s" % m["settings"]["port"]},
                                 "me": "gate-" + m["mac"], "nonsense": "x"}})
            elif m["op"] == "button" and m["key"] == "die":
                sys.exit(3)
            elif m["op"] == "button" and m["key"] == "plain":
                tell({"op": "state", "online": True, "message": "Plain"})
            elif m["op"] == "button" and m["key"] == "odd":
                tell({"op": "state", "online": True, "message": "Odd", "serial": "no good!", "values": ["no", {"text": "names"}]})
                print("worker %d" % subprocess.Popen(["sleep", "300"]).pid, flush=True)
            elif m["op"] == "button" and m["key"] == "shut":
                sel.unregister(ctl)
                ctl.close()
            elif m["op"] == "button" and m["key"] == "eat":
                try:
                    bytearray(200 << 20)
                except MemoryError:
                    print("no 200 MB", flush=True)
                eaten = [b"x" * (1 << 20) for _ in range(80)]
        elif key.data == "accept":
            c, _ = s.accept()
            o = {"op": "client", "service": "netip", "path": way, "client": "198.51.100.7"}
            if way == "relay":
                tell(o, [c.fileno()])
                c.close()
            else:
                a, b = socket.socketpair()
                tell(o, [b.fileno()])
                b.close()
                peer[a], peer[c] = c, a
                sel.register(a, selectors.EVENT_READ, "pump")
                sel.register(c, selectors.EVENT_READ, "pump")
        elif s in peer:
            try:
                d = s.recv(1 << 18)
                peer[s].sendall(d)
            except OSError:
                d = b""
            if not d:
                end(s)
