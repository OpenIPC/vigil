#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""no_typed_confirm.py SRC_DIR: fail if a user interface asks for a word
typed to confirm something (a disk's name, RESET, ...) or for anything
through the browser's prompt(). A destructive action is a warning saying
what is lost and a red button, with Cancel focused (docs/ui.md); typing on
the on-screen keyboard is not a confirmation the owner wants. The API's
own `confirm` fields stay: the interfaces fill them."""
import os
import re
import sys

ROOT = sys.argv[1] if len(sys.argv) > 1 else os.path.join(os.path.dirname(__file__), "..")
RULES = [
    (re.compile(r"\b[Tt]ype\b.{0,60}\bto (confirm|go on)"), "a word typed to confirm"),
    (re.compile(r"[Tt]ype (its|the disk's|the device's) name"), "a name typed to confirm"),
    (re.compile(r"(?<![\w.])(window\.)?prompt\s*\("), "prompt()"),
]
bad = 0
for sub, exts in (("src/ui", (".c", ".h")), ("src/api/web", (".js", ".html"))):
    for dirpath, _, files in os.walk(os.path.join(ROOT, sub)):
        for name in sorted(files):
            if not name.endswith(exts):
                continue
            path = os.path.join(dirpath, name)
            with open(path, encoding="utf-8", errors="replace") as f:
                for n, line in enumerate(f, 1):
                    for rx, what in RULES:
                        if rx.search(line):
                            print("%s:%d: %s: %s" % (os.path.relpath(path, ROOT), n, what, line.strip()))
                            bad += 1
print("%d typed confirmation(s)" % bad)
sys.exit(1 if bad else 0)
