#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# fake_camex.sh: what camex 6.x prints as a client (the time, the level,
# the sentence), for the tests of vigild's P2P clients (test_sys_p2p.c).
# What it does follows from --server-host:
#
#   up.*     comes up: tun0, 10.151.232.12/16; mesh.* also reports two peers
#   lost.*   comes up, then loses the server
#   die.*    the server does not know the network: an error, exit 1
#
#   FAKE_CAMEX_DIR   where each start appends a line to starts.<host> (the
#                    time in ms and the arguments)
host= port=5800 name=9C6B004CE02D
for a in "$@"; do
	case "$a" in
	--server-host=*) host=${a#*=} ;;
	--port=*) port=${a#*=} ;;
	--name=*) name=${a#*=} ;;
	esac
done
if [ -n "$FAKE_CAMEX_DIR" ]; then
	ms=$(date +%s%N | cut -c1-13)
	echo "$ms $*" >> "$FAKE_CAMEX_DIR/starts.$host"
fi
say() {
	# camex's own: "%02d:%02d:%02d %s " with "[INFO] ", "[WARN] ", "[ERROR]"
	printf '%s %s %s\n' "$(date +%H:%M:%S)" "$1" "$2"
}
trap 'say "[INFO] " "Client stopped"; exit 0' TERM INT
say "[INFO] " "camex 6.3.0, client $name"
case "$host" in
die.*)
	say "[ERROR]" "Server $host:$port does not know this network (or is not the real server)"
	say "[ERROR]" "Initialization failed"
	exit 1
	;;
esac
sleep 0.1
say "[INFO] " "Received config from server: 10.151.232.12/16, gateway 10.151.0.1, MTU 1420"
say "[INFO] " "Connection to server $host:$port established (UDP)"
say "[INFO] " "TUN backend: tun0 (/dev/net/tun), offloads on"
say "[INFO] " "Tunnel up: tun0 10.151.232.12/16, MTU 1420, server $host:$port (UDP)"
case "$host" in
mesh.*)
	say "[INFO] " "Mesh: peer CAM-b direct at 203.0.113.7:41508"
	say "[INFO] " "Mesh: peer CAM-c stays on the server: no answer to punches"
	;;
lost.*)
	sleep 0.3
	say "[ERROR]" "Connection lost: no answer from server $host:$port for 30s"
	say "[INFO] " "Reconnecting to server $host:$port..."
	;;
esac
while :; do
	sleep 0.1
done
