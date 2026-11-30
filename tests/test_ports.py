#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Free ports for the tests, never the same one to two tests at once.

    from test_ports import free_port      # in a test
    PORT=$(python3 test_ports.py)          # in a shell script

A port the kernel calls free (bound to 0, then closed) stays free until
the fake camera or vigild that is given it binds it, a moment later. In
that moment the kernel may hand the same port to another test under
parallel ctest; then one of the two servers cannot bind, and its test
fails on whatever answers instead (webui_e2e: a camera that never
answered the login). Each port given out is noted in a directory of this
user's, shared by every test and build tree on the machine, and not
given out again for HOLD seconds (longer than any test runs).
"""
import os
import socket
import sys
import tempfile
import time

HOLD = 1800
DIR = os.path.join(tempfile.gettempdir(), "vigil-test-ports-%d" % os.getuid())


def _taken(port):
    """Note `port` as given out; False when another test has it."""
    path = os.path.join(DIR, str(port))
    try:
        os.close(os.open(path, os.O_CREAT | os.O_EXCL | os.O_WRONLY, 0o600))
        return True
    except FileExistsError:
        pass
    try:
        if time.time() - os.stat(path).st_mtime > HOLD:
            os.utime(path)
            return True
    except OSError:
        pass
    return False


def free_port(kind=socket.SOCK_STREAM):
    os.makedirs(DIR, exist_ok=True)
    p = 0
    for _ in range(500):
        s = socket.socket(socket.AF_INET, kind)
        s.bind(("127.0.0.1", 0))
        p = s.getsockname()[1]
        s.close()
        if _taken(p):
            return p
    return p


if __name__ == "__main__":
    print(free_port(socket.SOCK_DGRAM if "--udp" in sys.argv[1:] else socket.SOCK_STREAM))
