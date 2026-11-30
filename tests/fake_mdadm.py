#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""A stand-in for mdadm on a fake system (VIGIL_SYS_ROOT), for raid_test.py.

vigild runs it as <root>/sbin/mdadm with device paths under the root
(<root>/dev/sdb). It does to the fake sysfs what the kernel's md driver
would: /sys/block/mdN/{size,md/...} and each member's dev-<name>/{state,
slot}, the members' holders/, a 1.2 superblock 4 KiB into each member's
device file (magic, the array's UUID and name, level, raid_disks, the
member's slot), and /dev/mdN as a sparse file the size of the array.
What the kernel does by itself (a member failing, a rebuild progressing
and ending) the test does to the same files.

    --create MD --run --metadata=1.2 --level=L --raid-devices=N [--bitmap=internal] DEV...
    MD --add DEV | --fail DEV | --remove DEV|failed|detached
    --stop MD | --zero-superblock DEV | --detail --scan | --assemble --scan --run

Every call is appended to <root>/mdadm.log.
"""
import os
import shutil
import struct
import sys
import uuid

ROOT = os.environ.get("VIGIL_SYS_ROOT", "")
SB_OFF = 4096
MAGIC = 0xa92b4efc
DATA_OFF = 2048                     # sectors before the data, as mdadm 1.2 on a small disk
LEVELS = {"raid0": 0, "raid1": 1, "raid5": 5, "raid10": 10}


def path(rel):
    return ROOT + rel


def name_of(p):
    return os.path.basename(p)


def write(rel, text):
    p = path(rel)
    os.makedirs(os.path.dirname(p), exist_ok=True)
    with open(p, "w") as f:
        f.write(text)


def read(rel, dflt=""):
    try:
        with open(path(rel)) as f:
            return f.read().strip()
    except OSError:
        return dflt


def md_dir(md):
    return "/sys/block/%s/md" % md


def sectors(dev):
    try:
        return int(read("/sys/block/%s/size" % dev, "0"))
    except ValueError:
        return 0


def superblock(dev, set_uuid, set_name, level, raid_disks, slot):
    with open(path("/dev/" + dev), "r+b") as f:
        sb = bytearray(256)
        struct.pack_into("<IIi", sb, 0, MAGIC, 1, 0)
        sb[16:32] = set_uuid
        nm = set_name.encode()[:32]
        sb[32:32 + len(nm)] = nm
        struct.pack_into("<i", sb, 72, level)
        struct.pack_into("<i", sb, 92, raid_disks)
        struct.pack_into("<I", sb, 160, slot)
        f.seek(SB_OFF)
        f.write(sb)


def read_sb(dev):
    try:
        with open(path("/dev/" + dev), "rb") as f:
            f.seek(SB_OFF)
            sb = f.read(256)
    except OSError:
        return None
    if len(sb) < 256 or struct.unpack_from("<I", sb, 0)[0] != MAGIC:
        return None
    return {"uuid": bytes(sb[16:32]), "name": sb[32:64].rstrip(b"\0").decode(),
            "level": struct.unpack_from("<i", sb, 72)[0], "raid_disks": struct.unpack_from("<i", sb, 92)[0],
            "slot": struct.unpack_from("<I", sb, 160)[0]}


def hold(dev, md, on):
    d = path("/sys/block/%s/holders/%s" % (dev, md))
    if on:
        os.makedirs(d, exist_ok=True)
    elif os.path.isdir(d):
        os.rmdir(d)


def members(md):
    d = path(md_dir(md))
    return sorted(x[4:] for x in os.listdir(d) if x.startswith("dev-")) if os.path.isdir(d) else []


def set_member(md, dev, state, slot):
    write("%s/dev-%s/state" % (md_dir(md), dev), state + "\n")
    write("%s/dev-%s/slot" % (md_dir(md), dev), ("%d" % slot if slot is not None else "none") + "\n")


def drop_member(md, dev):
    shutil.rmtree(path("%s/dev-%s" % (md_dir(md), dev)), ignore_errors=True)
    hold(dev, md, False)


def degraded(md):
    n = int(read(md_dir(md) + "/raid_disks", "0"))
    full = set()
    for dev in members(md):
        st, sl = read("%s/dev-%s/state" % (md_dir(md), dev)), read("%s/dev-%s/slot" % (md_dir(md), dev))
        if "in_sync" in st and sl.isdigit():
            full.add(int(sl))
    write(md_dir(md) + "/degraded", "%d\n" % (n - len(full)))


def make(md, level, devs, set_uuid, set_name, slots, sync):
    n = len(slots)
    smallest = min(sectors(d) for d in devs) - DATA_OFF
    data = {"raid0": smallest * n, "raid1": smallest, "raid5": smallest * (n - 1),
            "raid10": smallest * n // 2}[level]
    write("/sys/block/%s/size" % md, "%d\n" % data)
    write(md_dir(md) + "/level", level + "\n")
    write(md_dir(md) + "/raid_disks", "%d\n" % n)
    write(md_dir(md) + "/array_state", "clean\n")
    write(md_dir(md) + "/uuid", set_uuid.hex() + "\n")
    write(md_dir(md) + "/name", set_name + "\n")
    write(md_dir(md) + "/sync_action", ("resync" if sync else "idle") + "\n")
    write(md_dir(md) + "/sync_completed", ("0 / %d" % (smallest) if sync else "none") + "\n")
    write(md_dir(md) + "/sync_speed", ("20000" if sync else "0") + "\n")
    for dev, slot in zip(devs, slots):
        set_member(md, dev, "in_sync", slot)
        hold(dev, md, True)
    degraded(md)
    dev = path("/dev/" + md)
    if not os.path.exists(dev):
        with open(dev, "wb"):
            pass
    os.truncate(dev, data * 512)


def create(args):
    md = name_of(args[0])
    level = next(a.split("=", 1)[1] for a in args if a.startswith("--level="))
    n = int(next(a.split("=", 1)[1] for a in args if a.startswith("--raid-devices=")))
    devs = [name_of(a) for a in args[1:] if not a.startswith("--")]
    if len(devs) != n or level not in LEVELS:
        print("mdadm: bad create: %s" % args, file=sys.stderr)
        return 2
    for d in devs:
        if os.path.isdir(path("/sys/block/%s/holders" % d)) and os.listdir(path("/sys/block/%s/holders" % d)):
            print("mdadm: cannot open /dev/%s: Device or resource busy" % d)
            return 1
    set_uuid = uuid.uuid4().bytes
    set_name = "nvr:%s" % md[2:]
    for i, d in enumerate(devs):
        superblock(d, set_uuid, set_name, LEVELS[level], n, i)
    make(md, level, devs, set_uuid, set_name, list(range(n)), level != "raid0")
    if level == "raid5":
        # As mdadm makes a RAID 5: degraded, its last disk rebuilt.
        set_member(md, devs[-1], "", n - 1)
        write(md_dir(md) + "/sync_action", "recover\n")
        degraded(md)
    print("mdadm: array /dev/%s started." % md)
    return 0


def manage(md, op, target):
    if not os.path.isdir(path(md_dir(md))):
        print("mdadm: error opening /dev/%s: No such file or directory" % md)
        return 1
    if op == "--add":
        dev = name_of(target)
        n = int(read(md_dir(md) + "/raid_disks"))
        used = set()
        for m in members(md):
            sl = read("%s/dev-%s/slot" % (md_dir(md), m))
            if sl.isdigit() and "faulty" not in read("%s/dev-%s/state" % (md_dir(md), m)):
                used.add(int(sl))
        free = [s for s in range(n) if s not in used]
        u = bytes.fromhex(read(md_dir(md) + "/uuid"))
        lvl = LEVELS[read(md_dir(md) + "/level")]
        if free:
            superblock(dev, u, read(md_dir(md) + "/name"), lvl, n, free[0])
            set_member(md, dev, "", free[0])
            write(md_dir(md) + "/sync_action", "recover\n")
            write(md_dir(md) + "/sync_completed", "0 / %d\n" % (sectors(dev) - DATA_OFF))
            write(md_dir(md) + "/sync_speed", "30000\n")
        else:
            superblock(dev, u, read(md_dir(md) + "/name"), lvl, n, 0xffff)
            set_member(md, dev, "spare", None)
        hold(dev, md, True)
        print("mdadm: added /dev/%s" % dev)
        return 0
    if op == "--fail":
        dev = name_of(target)
        if dev not in members(md):
            print("mdadm: set device faulty failed for /dev/%s: No such device" % dev)
            return 1
        set_member(md, dev, "faulty", None)
        degraded(md)
        print("mdadm: set /dev/%s faulty in /dev/%s" % (dev, md))
        return 0
    if op == "--remove":
        if target in ("failed", "detached"):
            for m in members(md):
                gone = not os.path.exists(path("/dev/" + m))
                if (target == "failed" and "faulty" in read("%s/dev-%s/state" % (md_dir(md), m))) or \
                        (target == "detached" and gone):
                    drop_member(md, m)
            return 0
        dev = name_of(target)
        st = read("%s/dev-%s/state" % (md_dir(md), dev), None)
        if st is None:
            print("mdadm: /dev/%s is not in /dev/%s" % (dev, md))
            return 1
        if "faulty" not in st and "spare" not in st:
            print("mdadm: hot remove failed for /dev/%s: Device or resource busy" % dev)
            return 1
        drop_member(md, dev)
        print("mdadm: hot removed /dev/%s from /dev/%s" % (dev, md))
        return 0
    return 2


def stop(md):
    if not os.path.isdir(path(md_dir(md))):
        print("mdadm: error opening /dev/%s" % md)
        return 1
    for m in members(md):
        hold(m, md, False)
    shutil.rmtree(path("/sys/block/" + md), ignore_errors=True)
    print("mdadm: stopped /dev/%s" % md)
    return 0


def zero(dev):
    try:
        with open(path("/dev/" + name_of(dev)), "r+b") as f:
            f.seek(SB_OFF)
            f.write(b"\0" * 256)
    except OSError:
        return 1
    return 0


def detail_scan():
    for d in sorted(os.listdir(path("/sys/block"))):
        if d.startswith("md") and os.path.isdir(path(md_dir(d))):
            u = read(md_dir(d) + "/uuid")
            print("ARRAY /dev/%s metadata=1.2 name=%s UUID=%s:%s:%s:%s" %
                  (d, read(md_dir(d) + "/name"), u[0:8], u[8:16], u[16:24], u[24:32]))
    return 0


def assemble():
    groups = {}
    for d in sorted(os.listdir(path("/sys/block"))):
        if d.startswith("md"):
            continue
        h = path("/sys/block/%s/holders" % d)
        if os.path.isdir(h) and os.listdir(h):
            continue
        sb = read_sb(d)
        if sb and sb["slot"] < 0xffff:
            groups.setdefault(sb["uuid"], []).append((d, sb))
    made = 0
    for u, devs in groups.items():
        sb = devs[0][1]
        level = {v: k for k, v in LEVELS.items()}[sb["level"]]
        md = next("md%d" % i for i in range(32) if not os.path.isdir(path(md_dir("md%d" % i))))
        make(md, level, [d for d, _ in devs], u, sb["name"], [s["slot"] for _, s in devs], False)
        write(md_dir(md) + "/raid_disks", "%d\n" % sb["raid_disks"])
        degraded(md)
        print("mdadm: /dev/%s has been started with %d drives." % (md, len(devs)))
        made += 1
    return 0 if made else 1


def main(argv):
    with open(path("/mdadm.log"), "a") as f:
        f.write(" ".join(name_of(a) if a.startswith(ROOT + "/") else a for a in argv) + "\n")
    if not argv:
        return 2
    if argv[0] == "--create":
        return create(argv[1:])
    if argv[0] == "--stop":
        return stop(name_of(argv[1]))
    if argv[0] == "--zero-superblock":
        return zero(argv[1])
    if argv[0] == "--detail" and "--scan" in argv:
        return detail_scan()
    if argv[0] == "--assemble":
        return assemble()
    if len(argv) >= 3 and argv[1] in ("--add", "--fail", "--remove"):
        return manage(name_of(argv[0]), argv[1], argv[2])
    print("mdadm: not understood: %s" % argv, file=sys.stderr)
    return 2


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
