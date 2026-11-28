#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# fake_sysupgrade.sh: what OpenIPC's sysupgrade prints for an --archive run
# on a split NOR board, line for line (colours included), without touching
# anything, for the tests of vigild's firmware upgrade (test_sys_fwup.c,
# fwup_test.py).
#
#   FAKE_SU_ROOT     the fake system's root: the lock goes in its /tmp
#   FAKE_SU_FAIL     give up at: lock (another one runs), services, unpack,
#                    md5, soc, write (after the flash was touched)
#   FAKE_SU_DELAY    seconds between the steps (default 0.1)
#   FAKE_SU_ARGS     a file the arguments are written to
#   FAKE_SU_STOP     run where the real one stops vigild (S95vigil stop);
#                    $PARENT is the process that started it
#   FAKE_SU_RESTART  run where the real one starts it again after a refusal
R=${FAKE_SU_ROOT:-}
# Who started it (vigild), for FAKE_SU_STOP.
PARENT=$PPID
export PARENT
LOCK=$R/tmp/sysupgrade.lock
D=${FAKE_SU_DELAY:-0.1}
c() { printf '\033[1;%sm%b\033[0m\n' "$1" "$2"; }
step() { sleep "$D"; }
[ -n "$FAKE_SU_ARGS" ] && echo "$*" > "$FAKE_SU_ARGS"
archive=
wipe=0
for a in "$@"; do
	case "$a" in
	--archive=*) archive=${a#*=} ;;
	-n) wipe=1 ;;
	*) c 37 "\nUnknown option: $a"; exit 1 ;;
	esac
done
die() {
	c 31 "$1 Aborting."
	if [ "$touched" = 1 ]; then
		c 37 "\nUnconditional reboot"
		exit 1
	fi
	rm -f "$LOCK"
	[ -n "$FAKE_SU_RESTART" ] && sh -c "$FAKE_SU_RESTART"
	exit 1
}
c 33 "OpenIPC System Updater v1.0.87"
c 36 "\nVendor\tSigmaStar\nSoC\tssr621q\nModel\tssr621q\nKernel\t21:50:00 2026-11-27\nRootFS\tlocal+build, 2026-11-27"
if [ "$FAKE_SU_FAIL" = lock ]; then
	c 31 "\nAnother sysupgrade process is already running!"
	exit 1
fi
mkdir -p "$R/tmp"
echo $$ > "$LOCK"
c 37 "\nStop services, sync files, free up memory"
[ -n "$FAKE_SU_STOP" ] && sh -c "$FAKE_SU_STOP"
step
echo "Stopping vigild: OK"
c 34 "\nMemory:"
echo "              total        used        free      shared  buff/cache   available"
echo "Mem:          83.7M       21.2M       52.1M       44.0K       10.4M       58.6M"
[ "$FAKE_SU_FAIL" = services ] && die "Cannot unmount /mnt/mmcblk0p1: it is in use."
c 33 "\nFirmware"
step
[ -f "$archive" ] || die "File $archive not found"
[ "$FAKE_SU_FAIL" = unpack ] && die "Cannot extract $archive"
echo "firmware.bin.ssr621q"
echo "firmware.bin.ssr621q.md5sum"
c 32 "Local archive unpacked"
step
[ "$FAKE_SU_FAIL" = md5 ] && die "Wrong checksum!"
[ "$FAKE_SU_FAIL" = soc ] && die "/tmp/firmware.bin.ssr621q is built for ssc335, this camera is a ssr621q. Nothing was written."
c 36 "\n=================================================================="
c 36 " UPDATING: local-20261127-build (local+build, 2026-11-27)"
c 36 "       TO: nightly-20261128-aaaaaaa (master+aaaaaaa, 2026-11-28)"
c 36 "=================================================================="
c 37 "\nProtected: flashing continues even if this terminal disconnects."
c 37 "\nMoving the flash phase into RAM"
echo "RAM left to flash from: 51234 KB"
step
c 37 "\nHanding PID 1 over to the RAM root."
c 34 "Flashing from RAM (pid 1)"
c 33 "\nFirmware (split NOR image)"
echo "Update firmware from /tmp/firmware.bin.ssr621q"
echo "Split NOR layout: firmware.bin at 0x50000, the kernel divides it at boot"
touched=1
echo "Writing /tmp/firmware.bin.ssr621q at 0x50000"
step
[ "$FAKE_SU_FAIL" = write ] && die "Writing /tmp/firmware.bin.ssr621q failed: the flash does not read back as the image."
[ "$wipe" = 1 ] || echo "Settings staged at 0x7b0000 for the first boot"
c 32 "Firmware updated"
c 37 "\nUnconditional reboot"
rm -f "$LOCK"
exit 0
