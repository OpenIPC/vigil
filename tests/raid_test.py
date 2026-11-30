#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""RAID through the API end to end (docs/management.md, "RAID").

    raid_test.py VIGILD CLIP

vigild runs on a fake system (VIGIL_SYS_ROOT: an OpenIPC os-release, four
2 GiB disks as sparse files, md's personalities in /proc/mdstat) with
tests/fake_mdadm.py as its mdadm, which does to the fake sysfs what md
does. The test plays the kernel's part for what md does by itself: a
member failing, a rebuild progressing and ending; and mount(2), which an
unprivileged test cannot do, by writing /proc/mounts.

A mirror is made of two disks (refusals first), formatted (a real ext4 by
the host's mkfs.ext4 on the array's file), recorded onto by a fake NETIP
camera as a recording target named by its UUID; a member fails: the state,
the event, the raid_degraded alarm and the alarm log, recording going on;
a third disk replaces it: the rebuild and its progress, the alarm ending
when it is done. vigild restarted after a "reboot" (md's state gone, the
failed disk pulled) assembles the array from its members' superblocks.
Then the array is deleted and its disks are free. Only the standard
library.
"""
import json
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import time

from api_test import Api, WebSocket, check, failures, free_port, wait_for

GIB = 1 << 30
DISKS = ("sdb", "sdc", "sdd", "sde")


def write(root, rel, text):
    p = root + rel
    os.makedirs(os.path.dirname(p), exist_ok=True)
    with open(p, "w") as f:
        f.write(text)


def read(root, rel):
    try:
        with open(root + rel) as f:
            return f.read()
    except OSError:
        return ""


def why(d):
    """A 400's message and field."""
    e = ((d or {}).get("errors") or [{}])[0]
    return e.get("message", (d or {}).get("error", "")), e.get("path", "")


def mounts(root, extra=""):
    write(root, "/proc/mounts", "/dev/root / squashfs ro 0 0\nproc /proc proc rw 0 0\n" + extra)


def ext4_uuid(path):
    with open(path, "rb") as f:
        f.seek(0x438)
        if f.read(2) != b"\x53\xef":
            return ""
        f.seek(0x468)
        u = f.read(16).hex()
    return "%s-%s-%s-%s-%s" % (u[0:8], u[8:12], u[12:16], u[16:20], u[20:32])


def main():
    vigild, clip = sys.argv[1], sys.argv[2]
    here = os.path.dirname(os.path.abspath(__file__))
    if not shutil.which("mkfs.ext4"):
        print("skip: no mkfs.ext4")
        sys.exit(77)
    # In the build tree, not /tmp: recordings need a disk (tmpfs is refused).
    tmp = tempfile.mkdtemp(prefix="vigil-raid-", dir=os.getcwd())
    root = os.path.join(tmp, "root")
    for d in ("etc", "tmp", "mnt", "sbin", "proc", "dev", "sys/block"):
        os.makedirs(os.path.join(root, d), exist_ok=True)
    write(root, "/etc/os-release", "NAME=Buildroot\nOPENIPC_VERSION=2.6.11.30\nBUILD_OPTION=lite\n")
    write(root, "/proc/cmdline", "console=ttyS0 root=/dev/mtdblock3 rootfstype=squashfs\n")
    write(root, "/proc/meminfo", "MemTotal: 84000 kB\nMemAvailable: 51200 kB\n")
    write(root, "/proc/sys/kernel/osrelease", "4.9.84\n")
    write(root, "/proc/mdstat", "Personalities : [raid1] [raid0] [raid10] [raid6] [raid5] [raid4]\n"
                                "unused devices: <none>\n")
    mounts(root)
    for d in DISKS:
        write(root, "/sys/block/%s/size" % d, "%d\n" % (2 * GIB // 512))
        write(root, "/sys/block/%s/device/model" % d, "WDC WD20PURZ-85G\n")
        with open(os.path.join(root, "dev", d), "wb"):
            pass
        os.truncate(os.path.join(root, "dev", d), 2 * GIB)
    # The host's mkfs.ext4 makes the array's filesystem (on a file); vigild
    # looks for its tools under the root.
    os.symlink(shutil.which("mkfs.ext4"), os.path.join(root, "sbin/mkfs.ext4"))
    mdadm = os.path.join(root, "sbin/mdadm")
    shutil.copy(os.path.join(here, "fake_mdadm.py"), mdadm)
    os.chmod(mdadm, 0o755)

    api_port, cam_port = free_port(), free_port()
    cfg = os.path.join(tmp, "vigil.yaml")
    with open(cfg, "w") as f:
        f.write("cameras:\n  - url: \"netip://admin:@127.0.0.1:%d/\"\n    name: Gate\n"
                "record:\n  path: \"\"\n  allow_rootfs: true\n  chunk_mb: 4\n  pool_mb: 32\n  flush_s: 1\n"
                "api:\n  listen: \"127.0.0.1:%d\"\n  auth: false\n"
                "web:\n  enabled: false\nrtsp_server:\n  enabled: false\nonvif_server:\n  enabled: false\n"
                "netip_server:\n  enabled: false\n" % (cam_port, api_port))
    env = dict(os.environ, VIGIL_SYS_ROOT=root)
    log_path = os.path.join(tmp, "vigild.log")
    procs = []
    procs.append(subprocess.Popen([sys.executable, os.path.join(here, "netip_server.py"), clip,
                                   "--port", str(cam_port), "--fps", "25"],
                                  stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL))

    def start():
        log = open(log_path, "a")
        mark = os.path.getsize(log_path)
        p = subprocess.Popen([vigild, "-f", cfg], stdout=log, stderr=subprocess.STDOUT, env=env)
        procs.append(p)
        check(wait_for(lambda: "api: listening" in open(log_path).read()[mark:], 10), "vigild serves the API")
        return p

    api = Api(api_port, user=None)

    def raid():
        st, _, d = api.json("GET", "/api/v1/storage/raid")
        return d if st == 200 else {}

    def array(name="md0"):
        return next((a for a in raid().get("arrays", []) if a["name"] == name), {})

    def job(st, d, secs=30):
        if st != 202:
            return {"state": "refused %s" % st, "message": json.dumps(d)}
        jid = d["job"]
        return wait_for(lambda: (lambda j: j if j.get("state") in ("done", "failed") else None)(
            api.json("GET", "/api/v1/jobs/%d" % jid)[2] or {}), secs) or {}

    def mdlog():
        return read(root, "/mdadm.log")

    def alarm_on():
        st, _, d = api.json("GET", "/api/v1/alarms")
        return [a for a in (d or {}).get("active", []) if a["source"] == "raid_degraded"]

    def target():
        st, _, d = api.json("GET", "/api/v1/record/status")
        t = (d or {}).get("targets", [])
        return t[0] if t else {}

    def event(text, secs=10):
        return wait_for(lambda: ws.find(lambda m: m.get("type") == "event" and m["data"]["text"] == text), secs)

    def texts():
        return [m["data"]["text"] for m in ws.find(lambda m: m.get("type") == "event")][-6:]

    def md(rel, text):
        write(root, "/sys/block/md0/md/" + rel, text)

    try:
        vd = start()
        ws = WebSocket(api_port, None)
        check(ws.status == 101, "WebSocket")

        r = raid()
        check(r.get("supported") and [l["level"] for l in r["levels"]] == ["raid1", "raid0", "raid10", "raid5"] and
              [d["name"] for d in r["disks"]] == list(DISKS) and r["arrays"] == [],
              "supported, the levels, four free disks: %s" % json.dumps(r)[:300])

        # Refusals.
        st, _, d = api.json("POST", "/api/v1/storage/raid", {"level": "raid1", "disks": ["sdb", "sdc"]})
        check(st == 400 and why(d)[1] == "confirm", "no confirmation: 400 %s" % d)
        st, _, d = api.json("POST", "/api/v1/storage/raid", {"level": "raid5", "disks": ["sdb", "sdc"],
                                                              "confirm": "sdb,sdc"})
        check(st == 400 and "3 to 8" in why(d)[0], "raid5 of two: 400 %s" % d)
        st, _, d = api.json("POST", "/api/v1/storage/raid", {"level": "raid6", "disks": ["sdb", "sdc", "sdd", "sde"],
                                                              "confirm": "sdb,sdc,sdd,sde"})
        check(st == 400, "raid6 is not made: %s" % st)
        st, _, d = api.json("POST", "/api/v1/storage/raid", {"level": "raid1", "disks": ["sdb", "sdx"],
                                                              "confirm": "sdb,sdx"})
        check(st == 400 and "sdx" in why(d)[0], "no such disk: %s" % d)

        # The mirror: made, its file formatted; mount(2) fails unprivileged.
        st, _, d = api.json("POST", "/api/v1/storage/raid", {"level": "raid1", "disks": ["sdb", "sdc"],
                                                              "confirm": "sdb,sdc", "fs": "ext4"})
        j = job(st, d, 90)
        check("md0 made: raid1 of 2 disks" in j.get("message", "") and "formatted as ext4" in j.get("message", ""),
              "a mirror made and formatted: %s %s" % (j.get("state"), j.get("message")))
        check("--create md0 --run --metadata=1.2 --level=raid1 --raid-devices=2 --bitmap=internal sdb sdc" in mdlog(),
              "mdadm --create as meant")
        check("ARRAY /dev/md0 metadata=1.2" in read(root, "/etc/mdadm.conf"), "mdadm.conf written")
        a = array()
        check(a.get("level") == "raid1" and a.get("state") == "resyncing" and a.get("progress") == 0 and
              [(m["disk"], m["state"]) for m in a.get("members", [])] == [("sdb", "ok"), ("sdc", "ok")],
              "md0 resyncing: %s" % json.dumps(a))
        st, _, dl = api.json("GET", "/api/v1/disks")
        by = {x["name"]: x for x in (dl or {}).get("disks", [])}
        check(by.get("sdb", {}).get("state") == "raid member" and by["sdb"]["array"] == "md0" and
              by.get("md0", {}).get("raid") and by["md0"]["fs"] == "ext4" and by["md0"]["model"] == "RAID 1, 2 disks",
              "Disk Manager: the members and the array (%s, %s)" % (by.get("sdb"), by.get("md0")))
        check([x["name"] for x in raid()["disks"]] == ["sdd", "sde"], "sdd and sde still free")
        st, _, d = api.json("POST", "/api/v1/disks/sdb/format", {"fs": "ext4", "confirm": "sdb"})
        check(st == 400 and "md0" in why(d)[0], "a member is not formatted: %s" % d)
        md("sync_completed", "2093056 / 4192256\n")
        check(wait_for(lambda: array().get("progress") == 49.9, 3), "the resync's progress: %s" % array().get("progress"))
        md("sync_action", "idle\n")
        md("sync_completed", "none\n")
        check(wait_for(lambda: array().get("state") == "clean", 3), "clean")
        check(event("RAID md0: running (clean)"), "the event: %s" % texts())

        # Recorded onto, as automount.sh would have mounted it (mount(2) is
        # the kernel's: here /proc/mounts says so).
        uuid = ext4_uuid(os.path.join(root, "dev/md0"))
        check(len(uuid) == 36, "the array's ext4 UUID: %s" % uuid)
        os.makedirs(os.path.join(root, "mnt/md0"), exist_ok=True)
        mounts(root, "/dev/md0 /mnt/md0 ext4 rw,relatime 0 0\n")
        st, _, d = api.json("PUT", "/api/v1/config/record_targets",
                            [{"id": "raid", "disk": "uuid:" + uuid, "dir": "rec", "role": "record"}])
        check(st == 200, "the array as the recording target (%s %s)" % (st, d))
        check(wait_for(lambda: target().get("state") == "ready" and target().get("writing") == [1], 30),
              "CAM1 recording onto md0: %s" % json.dumps(target())[:300])
        t0 = time.time()

        # sdc fails: md marks it faulty and takes it out of its slot.
        md("dev-sdc/state", "faulty\n")
        md("dev-sdc/slot", "none\n")
        md("degraded", "1\n")
        check(wait_for(lambda: array().get("state") == "degraded", 10), "degraded: %s" % array().get("state"))
        a = array()
        check([(m["disk"], m["slot"], m["state"]) for m in a["members"]] ==
              [("sdb", 0, "ok"), (None, 1, "missing"), ("sdc", None, "failed")] and a["degraded"] == 1,
              "the members: %s" % a["members"])
        on = wait_for(alarm_on, 10)
        check(on and on[0]["detail"] == "md0 degraded" and on[0]["camera"] == 0, "the raid_degraded alarm: %s" % on)
        check(event("RAID md0: degraded (sdc failed)"), "the event: %s" % texts())
        st, _, lg = api.json("GET", "/api/v1/logs/alarms?type=raid_degraded")
        ent = (lg or {}).get("entries", [])
        check(ent and ent[0]["detail"] == "md0: sdc failed" and ent[0]["state"] == "start", "the alarm log: %s" % ent[:2])
        st, _, d = api.json("POST", "/api/v1/storage/raid/md0/remove", {"member": "sdb"})
        check(st == 400 and "cannot do without" in why(d)[0], "the last good member stays: %s" % d)
        st, _, d = api.json("POST", "/api/v1/storage/raid/md0/replace", {"disk": "sdb"})
        check(st == 400 and "md0" in why(d)[0], "a member does not replace: %s" % d)

        # sdd in sdc's place: rebuilt onto.
        st, _, d = api.json("POST", "/api/v1/storage/raid/md0/replace", {"disk": "sdd"})
        j = job(st, d)
        check(j.get("state") == "done" and "rebuilding" in j.get("message", ""), "replaced: %s" % j.get("message"))
        check("md0 --remove failed" in mdlog() and "md0 --add sdd" in mdlog(), "failed taken out, sdd added")
        check(wait_for(lambda: array().get("state") == "rebuilding", 10), "rebuilding: %s" % array().get("state"))
        a = array()
        check(("sdd", 1, "rebuilding") in [(m["disk"], m["slot"], m["state"]) for m in a["members"]] and
              a["progress"] == 0 and a["speed"] == 30000, "onto sdd: %s" % a["members"])
        md("sync_completed", "3144704 / 4192256\n")
        check(wait_for(lambda: array().get("progress") == 75.0, 3) and array().get("eta") == 17,
              "75 %% rebuilt, %s s left" % array().get("eta"))
        check(alarm_on(), "still an alarm while rebuilding")
        check(event("RAID md0: rebuilding"), "the event: %s" % texts())
        md("dev-sdd/state", "in_sync\n")
        md("sync_action", "idle\n")
        md("sync_completed", "none\n")
        md("degraded", "0\n")
        check(wait_for(lambda: array().get("state") == "clean", 10), "clean again")
        check(wait_for(lambda: not alarm_on(), 10), "the alarm ends")
        check(event("RAID md0: clean"), "the event: %s" % texts())
        st, _, lg = api.json("GET", "/api/v1/logs/alarms?type=raid_degraded")
        ent = (lg or {}).get("entries", [])
        check(ent and ent[0]["state"] == "stop" and ent[0]["detail"] == "md0: clean", "the alarm log's end: %s" % ent[:1])

        # Recording went on through it all.
        t = target()
        check(t.get("state") == "ready" and t.get("writing") == [1] and t.get("dropped") == 0 and
              t.get("io_errors") == 0, "still recording onto md0, nothing dropped: %s" % json.dumps(t)[:200])
        st, _, sp = api.json("GET", "/api/v1/record/spans?camera=1&from=%.3f&to=%.3f" % (t0 - 60, time.time() + 5))
        spans = (sp or {}).get("spans", [])
        check(spans and spans[0]["from"] <= t0 + 2 and spans[-1]["to"] >= time.time() - 5,
              "one recording across the failure and the rebuild: %s" % spans)
        files = [f for f in os.listdir(os.path.join(root, "mnt/md0/rec"))] if os.path.isdir(
            os.path.join(root, "mnt/md0/rec")) else []
        check(any(f.startswith("chunk") or f.endswith(".vgc") for f in files) or len(files) > 2,
              "the pool on the array: %s" % files[:6])

        # A reboot: md forgets everything; the failed sdc is pulled out.
        vd.send_signal(15)
        vd.wait(15)
        ws.close()
        for d in DISKS:
            shutil.rmtree(os.path.join(root, "sys/block", d, "holders"), ignore_errors=True)
        shutil.rmtree(os.path.join(root, "sys/block/md0"))
        shutil.rmtree(os.path.join(root, "sys/block/sdc"))
        os.remove(os.path.join(root, "dev/sdc"))
        mounts(root)
        vd = start()
        check(wait_for(lambda: array().get("state") == "clean", 20), "md0 assembled at the start: %s" % array())
        a = array()
        check(sorted(m["disk"] for m in a.get("members", [])) == ["sdb", "sdd"], "of sdb and sdd: %s" % a.get("members"))
        check("--assemble --scan --run" in mdlog(), "mdadm --assemble --scan --run")

        # Deleted: the disks are free again.
        st, _, d = api.json("POST", "/api/v1/storage/raid/md0/delete", {"confirm": "md1"})
        check(st == 400 and why(d)[1] == "confirm", "the name typed wrong: %s" % d)
        st, _, d = api.json("POST", "/api/v1/storage/raid/md0/delete", {"confirm": "md0"})
        j = job(st, d)
        check(j.get("state") == "done" and "2 disks free" in j.get("message", ""), "deleted: %s" % j.get("message"))
        r = raid()
        check(r["arrays"] == [] and [x["name"] for x in r["disks"]] == ["sdb", "sdd", "sde"],
              "no array, sdb, sdd and sde free: %s" % [x["name"] for x in r["disks"]])

        # A RAID 5: md makes it degraded and rebuilds its last disk; that
        # first sync is no alarm.
        st, _, d = api.json("POST", "/api/v1/storage/raid", {"level": "raid5", "disks": ["sdb", "sdd", "sde"],
                                                              "confirm": "sdb,sdd,sde"})
        j = job(st, d, 90)
        check("md0 made: raid5 of 3 disks" in j.get("message", ""), "a RAID 5 made: %s" % j.get("message"))
        a = array()
        check(a.get("state") == "rebuilding" and a.get("initial") and a.get("redundancy") == 1 and
              a.get("size") == 2 * (2 * GIB // 512 - 2048) * 512, "its first sync: %s" % json.dumps(a)[:200])
        time.sleep(6)
        check(not alarm_on(), "no alarm for it: %s" % alarm_on())
        vd.send_signal(15)
        vd.wait(15)
    finally:
        for p in procs:
            if p.poll() is None:
                p.kill()
                p.wait()
        if failures:
            print(open(log_path).read()[-5000:])
            print("kept", tmp)
        elif not os.environ.get("KEEP"):
            shutil.rmtree(tmp, ignore_errors=True)
    if failures:
        print("%d FAILED" % len(failures))
        sys.exit(1)
    print("PASS")


if __name__ == "__main__":
    main()
