# SPDX-License-Identifier: GPL-3.0-or-later
"""What a running vigild is doing, for a test that caught it stuck (a request
not answered): each thread's state and where in the kernel it waits, and
with gdb at hand every thread's backtrace. The failures this is for were
seen on CI runners and not on any machine here (CI builds with -g; the
runners allow sudo, which ptrace may need)."""

import os
import shutil
import subprocess


def threads(pid):
    out = ["vigild's threads (pid %d):" % pid]
    try:
        for t in sorted(os.listdir("/proc/%d/task" % pid), key=int):
            def rd(f):
                try:
                    return open("/proc/%d/task/%s/%s" % (pid, t, f)).read().strip()
                except OSError:
                    return "?"
            st = rd("stat")
            out.append("  %s %-16s %s %s" % (t, rd("comm"), st[st.rfind(")") + 2:][:1], rd("wchan")))
    except OSError as e:
        out.append("  (%s)" % e)
    return "\n".join(out)


def backtraces(pid):
    gdb = shutil.which("gdb")
    if not gdb:
        return "(no gdb for the backtraces)"
    cmd = [gdb, "-p", str(pid), "-batch", "-nx", "-ex", "set pagination off", "-ex", "thread apply all bt"]
    last = ""
    for pre in ([], ["sudo", "-n"]):
        try:
            r = subprocess.run(pre + cmd, capture_output=True, text=True, timeout=90)
        except (OSError, subprocess.TimeoutExpired) as e:
            last = str(e)
            continue
        if "Thread " in r.stdout:
            return "\n".join(l for l in r.stdout.splitlines() if l.startswith(("Thread ", "#")) or not l.strip())
        last = (r.stderr or r.stdout).strip()[-300:]
    return "(gdb could not attach: %s)" % last


def dump(pid, why):
    """Print it all, headed by why."""
    print("==== %s: vigild (pid %d) as it is now" % (why, pid), flush=True)
    print(threads(pid), flush=True)
    print(backtraces(pid), flush=True)
    print("==== end of the dump", flush=True)
