#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# hi3520dv200-board-test.sh — the checks for a Hi3520DV200 DVR once vigil
# drives its decoder chip itself (docs/afe.md, docs/platforms/hisilicon.md),
# run on the board (BusyBox sh), from an NFS-booted kernel or a flashed
# image. Everything it finds goes into OUT (default /tmp/board-test); copy
# that directory back.
#
#   hi3520dv200-board-test.sh [step...]     (default: info vendor vigil checks mem)
#
#   info     the board: kernel command line, U-Boot's memory split
#            (totalmem, osmem, bootargs, sdktype), modules, MMZ
#   vendor   the chip's registers as the vendor's driver leaves them: with
#            nvp6134_ex loaded and OLD_VIGILD (a vigild from before the
#            AFE, which sets 4x AHD 720P25 through /dev/nc_vdec) run for 15 s;
#            then the vendor modules are unloaded
#   vigil    vigild from VIGILD with CONFIG (the 4x720P kit config): its log,
#            then the chip's registers as vigil set them (twice, 5 s
#            apart, vigild paused for each dump: the registers that change
#            by themselves are status), and their differences with the
#            vendor's (regs.diff: "bank reg vendor vigil", the status ones
#            marked; docs/afe.md "Verified" lists what may differ)
#   checks   OpenIPC/vigil#29's four checks again (the log; VI and VENC
#            counters, frames and VbFail; the API's status; RTSP for the
#            host to decode), and the new ones: each input's signal
#            ("no signal" without a camera), the snapshot of input 1 (a
#            JPEG at 1280x720), its sub-stream's encoder, recording when a
#            disk is mounted
#   mem      the media memory: MMZ zones and what is taken, VB pools, Linux's
#            free memory and vigild's
#   modes    each other mode in turn (960H, 1080N, 720N, D1, 2x1080P, and
#            with CAM_HOST 2x720P + an IP camera): vigild restarted, its log
#            and the counters per mode, within the MMZ the board booted with
#   stop     vigild stopped
#
# Environment: VIGILD (default: vigild beside this script, else in PATH),
# AFE_DEMO (the same for afe_demo), CONFIG (hi3520dv200-board-test.yaml
# beside this script), OUT, OLD_VIGILD, CAM_HOST, CAM_PORT (554), CAM_USER
# (admin), CAM_PASS, CAM_PATH (an H.264 RTSP camera for the hybrid mode),
# API (default 127.0.0.1:8090).

here=$(cd "$(dirname "$0")" && pwd)
OUT=${OUT:-/tmp/board-test}
API=${API:-127.0.0.1:8090}
CONFIG=${CONFIG:-$here/hi3520dv200-board-test.yaml}
pick() { [ -x "$here/$1" ] && echo "$here/$1" || command -v "$1"; }
VIGILD=${VIGILD:-$(pick vigild)}
AFE_DEMO=${AFE_DEMO:-$(pick afe_demo)}
BANKS=0,1,2,5,6,7,8,9,0xa,0xb,0x11
mkdir -p "$OUT"

say() { echo "== $*" | tee -a "$OUT/summary.txt"; }
ok() { echo "ok   $*" | tee -a "$OUT/summary.txt"; }
bad() { echo "FAIL $*" | tee -a "$OUT/summary.txt"; }
check() { if eval "$1"; then ok "$2"; else bad "$2"; fi; }
api() { wget -q -O - "http://$API$1" 2>/dev/null; }

# The vigild this script started: its PID as recorded when it started it
# (whatever the binary is called), while that process still runs it.
PIDFILE=$OUT/vigild.pid
vigild_pid() {
	p=$(cat "$PIDFILE" 2>/dev/null)
	[ -n "$p" ] && [ -d "/proc/$p" ] && tr '\0' ' ' <"/proc/$p/cmdline" 2>/dev/null | grep -q -- ' -f ' && echo "$p"
}

stop_vigild() {
	p=$(vigild_pid)
	rm -f "$PIDFILE"
	[ -n "$p" ] || return 0
	kill "$p"
	for i in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15; do [ -d "/proc/$p" ] || return 0; sleep 1; done
	kill -9 "$p" 2>/dev/null
}

# vigild with config $1 for $2 seconds before returning (it keeps running).
start_vigild() {
	stop_vigild
	[ -x "$VIGILD" ] || { bad "no vigild ($VIGILD)"; return 1; }
	/etc/init.d/S95vigil stop >/dev/null 2>&1
	"$VIGILD" -f "$1" >"$OUT/$3.log" 2>&1 &
	echo $! >"$PIDFILE"
	sleep "$2"
	[ -n "$(vigild_pid)" ] || { bad "vigild exited: $(tail -5 "$OUT/$3.log")"; return 1; }
}

# The chip's registers into $1, vigild (when running) paused meanwhile:
# both select the chip's register banks. afe_demo puts back the bank it
# found selected.
dump_regs() {
	p=$(vigild_pid)
	[ -n "$p" ] && kill -STOP "$p"
	"$AFE_DEMO" dump 0 $BANKS >"$1"
	r=$?
	[ -n "$p" ] && kill -CONT "$p"
	return $r
}

# Registers that differ between two dumps ("bank reg value" lines): "bank
# reg a b", one a line (BusyBox's diff prints unified output only).
regs_differ() { awk 'NR == FNR { v[$1 " " $2] = $3; next } ($1 " " $2) in v && v[$1 " " $2] != $3 { print $1, $2, v[$1 " " $2], $3 }' "$1" "$2"; }

step_info() {
	say "info"
	{
		uname -a
		echo "cmdline: $(cat /proc/cmdline)"
		for v in totalmem osmem sdktype bootargs; do echo "$v=$(fw_printenv -n $v 2>/dev/null)"; done
		grep -E "MemTotal|MemFree|MemAvailable" /proc/meminfo
		lsmod
		devmem 0x2003002c 32 2>/dev/null | sed 's/^/PERI_CRG11 (VI_ADC_CLK bits 19:18 = 01: 27 MHz) /'
		devmem 0x200f00c0 32 2>/dev/null | sed 's/^/muxctrl_reg48 (GPIO1_2: 0) /'
		ls -l /dev/gpioi2c /dev/nc_vdec 2>&1
		cat /proc/media-mem 2>/dev/null | head -20
	} >"$OUT/info.txt" 2>&1
	cat "$OUT/info.txt"
	check "[ -c /dev/gpioi2c ]" "gpioi2c loaded (vigil's bus to the chip)"
	check "grep -q 'mem=' /proc/cmdline" "the kernel's mem= (Linux's share): $(sed -n 's/.*\(mem=[^ ]*\).*/\1/p' /proc/cmdline)"
	[ -x "$AFE_DEMO" ] && "$AFE_DEMO" probe | tee "$OUT/probe.txt"
	check "grep -qi 'nvp' '$OUT/probe.txt' 2>/dev/null" "afe_demo finds the decoder chip"
}

unload_vendor() {
	rmmod open_nvp6134_ex 2>/dev/null || rmmod nvp6134_ex 2>/dev/null
	rmmod nvp6114_ex 2>/dev/null
	check "[ ! -e /dev/nc_vdec ]" "the vendor's chip driver not loaded"
}

step_vendor() {
	say "vendor: the registers under nvp6134_ex"
	if [ ! -e /dev/nc_vdec ]; then
		modprobe nvp6134_ex 2>/dev/null || insmod /lib/modules/*/hisilicon/nvp6134_ex.ko 2>/dev/null ||
			insmod /lib/modules/*/*/open_nvp6134_ex.ko 2>/dev/null
	fi
	check "[ -e /dev/nc_vdec ]" "nvp6134_ex loaded (/dev/nc_vdec)"
	if [ -n "$OLD_VIGILD" ] && [ -x "$OLD_VIGILD" ]; then
		# Its own configuration: four inputs, nothing it may not know.
		{
			echo "cameras:"
			for i in 0 1 2 3; do printf '  - protocol: capture\n    channel: %d\n' $i; done
			echo "api:"
			echo "  listen: \"$API\""
			echo "  auth: false"
		} >"$OUT/old.yaml"
		VIGILD=$OLD_VIGILD start_vigild "$OUT/old.yaml" 15 vigild-vendor
		grep -E "nvp6134:|VI:" "$OUT/vigild-vendor.log"
		stop_vigild
	else
		echo "   (no OLD_VIGILD: the dump is the module's load state, 1080P no video)"
	fi
	dump_regs "$OUT/regs-vendor.txt" && ok "regs-vendor.txt: $(wc -l <"$OUT/regs-vendor.txt") registers"
	sleep 5
	dump_regs "$OUT/regs-vendor-2.txt"
	unload_vendor
}

step_vigil() {
	say "vigil: vigild drives the chip"
	unload_vendor
	start_vigild "$CONFIG" 20 vigild || return
	grep -E "hi3520dv200:|video_pipe:|VI:|VENC|VPSS|mode " "$OUT/vigild.log" | head -40
	dump_regs "$OUT/regs-vigil.txt" && ok "regs-vigil.txt: $(wc -l <"$OUT/regs-vigil.txt") registers"
	sleep 5
	dump_regs "$OUT/regs-vigil-2.txt"
	# Status: what changed by itself between two dumps under either driver.
	{
		regs_differ "$OUT/regs-vigil.txt" "$OUT/regs-vigil-2.txt"
		[ -s "$OUT/regs-vendor-2.txt" ] && regs_differ "$OUT/regs-vendor.txt" "$OUT/regs-vendor-2.txt"
	} | awk '{ print $1, $2 }' | sort -u >"$OUT/regs-moving.txt"
	echo "   $(wc -l <"$OUT/regs-moving.txt") registers changed by themselves within 5 s (status): regs-moving.txt"
	if [ -s "$OUT/regs-vendor.txt" ]; then
		regs_differ "$OUT/regs-vendor.txt" "$OUT/regs-vigil.txt" |
			awk 'NR == FNR { m[$1 " " $2] = 1; next } { print $0 (($1 " " $2) in m ? "  status" : "") }' \
				"$OUT/regs-moving.txt" - >"$OUT/regs.diff"
		n=$(wc -l <"$OUT/regs.diff")
		s=$(grep -c ' status$' "$OUT/regs.diff")
		say "regs.diff: $n registers differ from the vendor's, $s of them status (docs/afe.md, Verified: what may differ)"
		grep -v ' status$' "$OUT/regs.diff"
	fi
}

# A /proc/umap/<mod> table's column `col` of the row whose first field is `key`.
umap_counter() { awk -v k="$2" -v c="$3" '$1 == k { print $c; exit }' "/proc/umap/$1" 2>/dev/null; }

step_checks() {
	say "checks"
	[ -n "$(vigild_pid)" ] || start_vigild "$CONFIG" 20 vigild || return
	log=$OUT/vigild.log
	# 1. The log, as in #29.
	check "grep -q 'analog decoder NVP61' '$log'" "the chip found by vigil: $(grep -o 'analog decoder [^:]*' "$log" | head -1)"
	check "grep -q 'inputs 1-4 AHD 720P' '$log'" "set up: $(grep -o 'inputs 1-[0-9] .*' "$log" | head -1)"
	check "grep -q 'VI: frames on the bus' '$log'" "$(grep -o 'VI: frames on the bus.*' "$log" | head -1)"
	check "! grep -q 'VENC: [0-9]* (H.264' '$log'" "every encoder created"
	# 2. Capture and encoding: the counters 5 s apart.
	cat /proc/umap/vi >"$OUT/umap-vi-1.txt" 2>&1
	cat /proc/umap/venc >"$OUT/umap-venc-1.txt" 2>&1
	cat /proc/umap/vpss >"$OUT/umap-vpss-1.txt" 2>&1
	sleep 5
	cat /proc/umap/vi >"$OUT/umap-vi-2.txt" 2>&1
	cat /proc/umap/venc >"$OUT/umap-venc-2.txt" 2>&1
	cat /proc/umap/vpss >"$OUT/umap-vpss-2.txt" 2>&1
	echo "   /proc/umap/vi and venc saved twice, 5 s apart: VI's IntCnt and VbFail, VENC's frames per channel"
	grep -iE "vbfail|intcnt|chn" "$OUT/umap-vi-2.txt" | head -12
	# 3. The API. Its JSON is pretty-printed ("key":<tab>value): made one
	# line without the spaces after the colons, a channel a line from its
	# "camera": on.
	api /api/v1/status >"$OUT/status.json"
	tr -d '\n\t' <"$OUT/status.json" | sed 's/": */":/g; s/{"camera":/\n&/g' >"$OUT/status-lines.txt"
	n=$(grep -c '"live":true' "$OUT/status-lines.txt")
	check "[ $n -ge 1 ]" "the API: $n channel(s) live"
	grep '"camera":' "$OUT/status-lines.txt" | sed 's/.*"camera":\([0-9]*\),.*"state":"\([^"]*\)","status":"\([a-z_]*\)".*"width":\([0-9]*\),"height":\([0-9]*\),"fps":\([0-9]*\),"main_kbps":\([0-9]*\),"sub_kbps":\([0-9]*\).*/   CAM\1 \3 (\2) \4x\5 \6 fps, main \7 kbit\/s, sub \8 kbit\/s/' | head -8
	check "grep -q '\"width\":1280,\"height\":720' '$OUT/status-lines.txt'" "1280x720 encoded"
	check "grep -q '\"state\":\"no signal\"' '$OUT/status-lines.txt' || [ $n -ge 4 ]" "inputs without a camera say 'no signal' (or all four have one)"
	# 4. RTSP, for the host.
	ip=$(ip -4 addr show eth0 2>/dev/null | sed -n 's/.*inet \([0-9.]*\).*/\1/p' | head -1)
	say "on the host: ffprobe rtsp://$ip/ch1/main and rtsp://$ip/ch1/sub; the monitor: CAM1's camera in its tile"
	# The snapshot of input 1: from the VENC JPEG channel (the log says
	# "from the platform's encoder"), not VO's tile encoded in software.
	wget -q -O "$OUT/cam1.jpg" "http://$API/api/v1/channels/1/snapshot.jpg"
	check "[ -s '$OUT/cam1.jpg' ] && [ \"\$(head -c 2 '$OUT/cam1.jpg' | od -An -tx1 | tr -d ' ')\" = ffd8 ]" \
		"snapshot.jpg of CAM1: a JPEG of $(wc -c <"$OUT/cam1.jpg" 2>/dev/null) bytes"
	check "grep -q 'input 1: snapshot from the platform' '$log'" \
		"$(grep -o 'input 1: snapshot[^)]*)' "$log" | tail -1) (the VENC JPEG channel)"
	check "! grep -q 'VENC: JPEG' '$log'" "the JPEG channel created and bound"
	# The sub-stream: its encoder (VENC 8) and its bit rate in the status.
	check "grep -qE '^ *8 ' '$OUT/umap-venc-2.txt'" "input 1's sub-stream encoder (VENC 8) in /proc/umap/venc"
	sk=$(grep '"camera":1,' "$OUT/status-lines.txt" | sed -n 's/.*"sub_kbps":\([0-9]*\).*/\1/p')
	check "[ \"${sk:-0}\" -gt 0 ]" "CAM1's sub-stream: ${sk:-0} kbit/s"
	if grep -q ' /mnt/sda1 ' /proc/mounts; then
		check "grep -q '\"recording\":true' '$OUT/status-lines.txt'" "recording onto /mnt/sda1"
		api /api/v1/record/status >"$OUT/record-status.json"
	else
		echo "   no disk mounted at /mnt/sda1: recording not checked"
	fi
}

step_mem() {
	say "mem"
	{
		cat /proc/media-mem 2>/dev/null
		echo
		cat /proc/umap/vb 2>/dev/null
		echo
		free
		grep -E "MemTotal|MemFree|MemAvailable" /proc/meminfo
		p=$(vigild_pid)
		[ -n "$p" ] && grep -E "VmRSS|VmHWM|Threads" "/proc/$p/status"
	} >"$OUT/mem.txt" 2>&1
	grep -iE "zone|total|used|free|MemAvailable|VmRSS" "$OUT/mem.txt" | head -20
	grep -E "mode .* common pools" "$OUT/vigild.log" 2>/dev/null
}

# A configuration for a mode: $1 inputs at $2 (CAM1.., the first with its
# sub-stream recorded), $3 IP cameras of class $4 after them (CAM_URL, when
# given: CAM_HOST), and the rest of CONFIG from its api: section on.
mode_config() {
	{
		printf 'mode:\n  analog: %s\n  analog_format: "%s"\n  ip: %s\n  ip_format: "%s"\ncameras:\n' "$1" "$2" "$3" "$4"
		i=0
		while [ $i -lt "$1" ]; do
			printf '  - protocol: capture\n    channel: %d\n    name: Input %d\n' $i $((i + 1))
			[ $i = 0 ] && printf '    record_sub: "on"\n'
			i=$((i + 1))
		done
		[ "$3" != 0 ] && [ -n "$CAM_HOST" ] &&
			printf '  - protocol: rtsp\n    host: "%s"\n    port: %s\n    user: "%s"\n    password: "%s"\n    path: "%s"\n    name: IP camera\n' \
				"$CAM_HOST" "${CAM_PORT:-554}" "${CAM_USER:-admin}" "$CAM_PASS" "${CAM_PATH:-/}"
		sed -n '/^api:/,$p' "$CONFIG"
	} >"$OUT/mode.yaml"
}

run_mode() {
	say "mode $1"
	mode_config "$2" "$3" "$4" "$5"
	start_vigild "$OUT/mode.yaml" 20 "vigild-$1" || return
	grep -E "mode |inputs 1-|VI:|VENC|VPSS|common pools|refused|failed" "$OUT/vigild-$1.log" | head -20
	cat /proc/umap/vi >"$OUT/umap-vi-$1.txt" 2>&1
	cat /proc/umap/venc >"$OUT/umap-venc-$1.txt" 2>&1
	api /api/v1/status >"$OUT/status-$1.json"
	tr -d '\n\t' <"$OUT/status-$1.json" | sed 's/": */":/g' >"$OUT/status-$1-line.txt"
	echo "   live: $(grep -o '"live":true' "$OUT/status-$1-line.txt" | wc -l), sizes: $(grep -o '"width":[0-9]*,"height":[0-9]*' "$OUT/status-$1-line.txt" | sort -u | tr '\n' ' ')"
	wget -q -O "$OUT/cam1-$1.jpg" "http://$API/api/v1/channels/1/snapshot.jpg" && echo "   snapshot: $(wc -c <"$OUT/cam1-$1.jpg") bytes"
}

step_modes() {
	run_mode 4x960h 4 960h 0 ""
	run_mode 4x1080n 4 1080n 0 ""
	run_mode 4x720n 4 720n 0 ""
	run_mode 4xd1 4 d1 0 ""
	run_mode 2x1080p 2 1080p 0 ""
	[ -n "$CAM_HOST" ] && run_mode 2x720p+1xip1080p 2 720p 1 1080p
	run_mode 4x720p 4 720p 0 ""
}

steps=${*:-info vendor vigil checks mem}
for s in $steps; do
	case "$s" in
	info | vendor | vigil | checks | mem | modes) "step_$s" ;;
	stop) stop_vigild ;;
	*) echo "unknown step $s"; exit 2 ;;
	esac
done
say "results in $OUT ($(grep -c '^FAIL' "$OUT/summary.txt") FAIL lines in summary.txt)"
