#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# PC test of the network handling of lulld with fake services (no root, no real network or radio is touched):
#   tests/net-test.sh <build directory>
# Runs about 80 s and prints the log of all parts with times; the lines starting with "check:" say what to look
# for at that point.
set -eu
export LC_ALL=C.UTF-8
if [ "${1:-}" != --inner ]; then
	exec dbus-run-session -- "$0" --inner "$(cd "${1:?build directory}" && pwd)"
fi
BUILD=$2
TESTS=$(cd "$(dirname "$0")" && pwd)
WORK=$(mktemp -d)
export LULL_TEST_ROOT="$WORK/root" XDG_STATE_HOME="$WORK/state" LULL_CONF="$WORK/lull.conf"
PIDS=""
cleanup() {
	for p in $PIDS; do kill "$p" 2>/dev/null || true; done
	wait 2>/dev/null || true
	rm -rf "$WORK"
}
trap cleanup EXIT INT TERM

T0=$(date +%s.%N)
stamp() { echo "$(date +%s.%N) $T0" | awk '{ printf "%8.3f", $1 - $2 }'; }
R=$LULL_TEST_ROOT
mkdir -p "$R/wowlan" "$R/dev" "$R/sys/class/rfkill/rfkill0" "$R/sys/class/net/wlan0/phy80211" "$XDG_STATE_HOME"
: > "$R/dev/rfkill"
echo off > "$R/wowlan/wlan0"
printf '0\n' > "$R/sys/class/rfkill/rfkill0/index"
printf 'phy0\n' > "$R/sys/class/rfkill/rfkill0/name"
printf 'wlan\n' > "$R/sys/class/rfkill/rfkill0/type"
printf '0\n' > "$R/sys/class/rfkill/rfkill0/soft"
ln -s ../../../rfkill/rfkill0 "$R/sys/class/net/wlan0/phy80211/rfkill0"
# the wake state of the (fake) power manager
display() {
	gdbus call --session -d org.kde.Solid.PowerManagement -o /org/kde/Solid/PowerManagement \
		-m io.github.masterxq.LullTest.Display "$([ "$1" = on ] && echo true || echo false)" >/dev/null
	echo "$(stamp) test: display $1"
}
cat > "$LULL_CONF" <<EOF
[windows]
tick=10
large-every=1
network-wait=3
budget=5
EOF

say() { echo "$(stamp) check: $*"; }

# private system bus
SYSBUS=$(dbus-daemon --session --fork --print-address=1 --print-pid=1 | {
	read -r a; read -r p; echo "$a $p"; })
export DBUS_SYSTEM_BUS_ADDRESS=${SYSBUS% *}
PIDS="${SYSBUS#* }"
test_call() {
	gdbus call --system -d org.freedesktop.login1 -o /org/freedesktop/login1 -m "io.github.masterxq.LullTest.$1" \
		"$2" ${3:+"$3"} >/dev/null
}

run() {
	local name=$1; shift
	"$@" > >(while IFS= read -r l; do echo "$(stamp) $name: $l"; done) 2>&1 &
	LAST=$!
	PIDS="$PIDS $LAST"
}
start_system() {
	run sys python3 -u "$TESTS/fake-system.py"
	sleep 1
}
start_lulld() {
	QT_LOGGING_RULES='lull.*.debug=true' run lulld "$BUILD/lulld"
	LULLD=$LAST
	sleep 0.5
}

sleep "$(date +%s.%N | awk '{ print (19.5 - ($1 % 10)) % 10 }')"
T0=$(date +%s.%N)
run pd python3 -u "$TESTS/fake-powerdevil.py"
start_system
start_lulld
run probe "$BUILD/lull-probe" -n 10

# a window every 10 s of the wall clock, the first up to 10 s after the start
say "window 1 (~10 s): CheckConnectivity answers full after 200 ms -> run with network 3 (checked)"
sleep 14
test_call Set check limited
test_call Set connectivity 3
say "window 2 (~20 s): check answers limited, Connectivity becomes 4 at ~23 s -> run then"
sleep 7.5
test_call Set connectivity 4
sleep 3
test_call Set check none
test_call Set connectivity 3
say "window 3 (~30 s): no answer, connectivity limited -> run with network 0 after network-wait 3 s"
sleep 10
test_call Set check deny
test_call Set connectivity 4
say "window 4 (~40 s): CheckConnectivity denied, Connectivity 4 -> run with network 3 at once"
sleep 6
test_call Set check full
say "sleep without wake-on-WLAN: radio blocked, Wi-Fi down, window before the sleep with network 1, inhibitor released"
test_call Sleep true
sleep 2
say "resume with the display off: Wi-Fi stays off, the next window (~50 s) runs with network 1"
test_call Sleep false
sleep 5
display on
say "display on: radio unblocked within 0.5 s, Wi-Fi reconnects"
sleep 2
display off
test_call Set check none
say "sleep without wake-on-WLAN, no reachable network: no Run, inhibitor released after network-wait 3 s"
test_call Sleep true
sleep 3.5
test_call Sleep false
test_call Set check full
display on
sleep 2
echo on > "$R/wowlan/wlan0"
display off
say "sleep with wake-on-WLAN: inhibitor released at once, no rfkill, no window"
test_call Sleep true
sleep 1
test_call Sleep false
sleep 1
echo off > "$R/wowlan/wlan0"
say "sleep, then SIGTERM to lulld: radio unblocked when it exits"
test_call Sleep true
sleep 1
kill "$LULLD"
sleep 1
test_call Sleep false
sleep 1.5
start_lulld
say "sleep, then SIGKILL: the restarted lulld unblocks the radio from its state file"
test_call Sleep true
sleep 1
kill -9 "$LULLD"
test_call Sleep false
sleep 0.5
start_lulld
sleep 2
kill "$LULLD"
sleep 0.5
# without NetworkManager
for p in $PIDS; do kill "$p" 2>/dev/null || true; done
sleep 0.5
SYSBUS=$(dbus-daemon --session --fork --print-address=1 --print-pid=1 | {
	read -r a; read -r p; echo "$a $p"; })
export DBUS_SYSTEM_BUS_ADDRESS=${SYSBUS% *}
PIDS="${SYSBUS#* }"
run pd python3 -u "$TESTS/fake-powerdevil.py"
FAKE_NO_NM=1 start_system
start_lulld
run probe "$BUILD/lull-probe" -n 10
say "without NetworkManager: the window (up to 10 s later) runs at once with network 0"
sleep 12.5
echo "$(stamp) test: end"
