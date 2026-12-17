#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# PC test of freezing, packet attribution, windows of allowed applications and the wake statistics of lulld with
# fake services (no root, nothing real is frozen):
#   tests/apps-test.sh <build directory>
# Runs up to 50 s (a window may also run in the first wakeup, depending on the wall clock) and prints the log of all parts with times; the lines starting with "check:" say what to look
# for at that point.
set -eu
export LC_ALL=C.UTF-8
if [ "${1:-}" != --inner ]; then
	exec dbus-run-session -- "$0" --inner "$(cd "${1:?build directory}" && pwd)"
fi
BUILD=$2
TESTS=$(cd "$(dirname "$0")" && pwd)
WORK=$(mktemp -d)
export LULL_TEST_ROOT="$WORK/root" XDG_STATE_HOME="$WORK/state" LULL_CONF="$WORK/lull.conf" XDG_DATA_DIRS="$WORK/share" \
	XDG_DATA_HOME="$WORK/home" LULL_USER_CGROUP=/user.slice/user-1000.slice/user@1000.service
PIDS=""
cleanup() {
	for p in $PIDS; do kill "$p" 2>/dev/null || true; done
	wait 2>/dev/null || true
	rm -rf "$WORK"
}
trap cleanup EXIT INT TERM

T0=$(date +%s.%N)
stamp() { echo "$(date +%s.%N) $T0" | awk '{ printf "%8.3f", $1 - $2 }'; }
say() { echo "$(stamp) check: $*"; }
R=$LULL_TEST_ROOT
APPS=$R/sys/fs/cgroup$LULL_USER_CGROUP/app.slice
mkdir -p "$R/sys/class/wakeup" "$R/sys/class/net" "$R/sys/devices/platform/rtc/rtc/rtc0" \
	"$R/sys/devices/platform/wifi/net/wlan0" "$R/proc/net" "$WORK/share/applications" "$XDG_STATE_HOME"
# wakeup sources: the RTC and a Wi-Fi chip that reports for its interface
for s in 0:rtc:rtc 1:wifi:wifi; do
	IFS=: read -r n name dev <<< "$s"
	mkdir -p "$R/sys/class/wakeup/wakeup$n"
	echo "$name" > "$R/sys/class/wakeup/wakeup$n/name"
	echo 0 > "$R/sys/class/wakeup/wakeup$n/event_count"
	ln -s "../../../devices/platform/$dev" "$R/sys/class/wakeup/wakeup$n/device"
done
ln -s ../../devices/platform/wifi/net/wlan0 "$R/sys/class/net/wlan0"
ln -s ../../../wifi "$R/sys/devices/platform/wifi/net/wlan0/device"
# the power manager names the device of the wakeup source in its wake state
wake() { # rtc | wifi
	call Wake "'$1'"
}
display() {
	call Display "$([ "$1" = on ] && echo true || echo false)"
	echo "$(stamp) test: display $1"
}
printf '  sl  local_address rem_address   st tx_queue rx_queue\n' > "$R/proc/net/tcp"

# units: three applications, one allowed always, one daemon without a desktop entry
cat > "$R/units" <<EOF
app-org.example.Messenger@autostart.service
app-org.example.Other-1234.scope
app-org.example.Dialer-55.scope
app-org.example.Signal@autostart.service
app-org.example.daemon@autostart.service
EOF
for id in org.example.Messenger org.example.Other org.example.Dialer org.example.Signal; do
	printf '[Desktop Entry]\nType=Application\nName=%s\n' "$id" > "$WORK/share/applications/$id.desktop"
done
pid=4000
while read -r unit; do
	mkdir -p "$APPS/$unit"
	echo "usage_usec 1000" > "$APPS/$unit/cpu.stat"
	pid=$((pid + 1))
	mkdir -p "$R/proc/$pid"
	echo "0::$LULL_USER_CGROUP/app.slice/$unit" > "$R/proc/$pid/cgroup"
done < "$R/units"
# pids: 4001 Messenger, 4002 Other, 4003 Dialer, 4004 Signal, 4005 daemon
cg() { echo "$LULL_USER_CGROUP/app.slice/$1"; }

cat > "$LULL_CONF" <<EOF
[windows]
tick=12
large-every=1
thaw-all=false
early-share=0
budget=5
[apps]
idle=0.6
packet-wait=1
[allow]
org.example.Messenger=packets
org.example.Dialer=always
org.example.Signal=12
EOF

SYSBUS=$(dbus-daemon --session --fork --print-address=1 --print-pid=1 | {
	read -r a; read -r p; echo "$a $p"; })
export DBUS_SYSTEM_BUS_ADDRESS=${SYSBUS% *}
PIDS="${SYSBUS#* }"
call() {
	gdbus call --system -d org.freedesktop.login1 -o /org/freedesktop/login1 -m "io.github.masterxq.LullTest.$1" "${@:2}" >/dev/null
}
run() {
	local name=$1; shift
	"$@" > >(while IFS= read -r l; do echo "$(stamp) $name: $l"; done) 2>&1 &
	LAST=$!
	PIDS="$PIDS $LAST"
}
# the windows lie on the grid of the wall clock: start so that one comes about 15 s from now
sleep "$(date +%s.%N | awk '{ print (21 - ($1 % 12)) % 12 }')"
T0=$(date +%s.%N)
run fake python3 -u "$TESTS/fake-desktop.py"
sleep 1
QT_LOGGING_RULES='lull.*.debug=true' run lulld "$BUILD/lulld"
LULLD=$LAST
sleep 1

say "sleep: Messenger, Other, Signal frozen; Dialer (always) and the daemon not; Other holds a delay inhibitor and is frozen once it released it"
call Hold "'delay'" "uint32 4002" "uint32 400"
call Sleep true
sleep 1.5
wake wifi
say "wakeup by Wi-Fi, packet for Messenger (allowed): thawed, done after ~0.6 s idle, then wakeupHandled"
call Sleep false
sleep 0.3
call Packet "'wlan0'" "'$(cg app-org.example.Messenger@autostart.service)'"
sleep 2
call Sleep true
sleep 1
wake wifi
say "wakeup by Wi-Fi, packet for Other (not allowed): wakeupHandled at once, Other stays frozen"
call Sleep false
sleep 0.3
call Packet "'wlan0'" "'$(cg app-org.example.Other-1234.scope)'"
sleep 1
call Sleep true
sleep 1
wake wifi
say "wakeup by Wi-Fi without a packet: wakeupHandled after packet-wait 1 s"
call Sleep false
sleep 2
call Sleep true
sleep 1
wake rtc
say "wakeup by the RTC that is not ours: nothing (power manager decides), applications stay frozen"
call Sleep false
sleep 1
call OnThaw "'app-org.example.Signal@autostart.service'" "uint32 4004" "uint32 1500"
say "window (~15 s after start): Signal thawed, holds a block inhibitor 1.5 s, done ~0.6 s after it, window ends, wakeupHandled"
sleep 5
display on
say "display on: everything thawed"
sleep 1
"$BUILD/lullctl" wakes 1 | sed "s/^/$(stamp) lullctl: /"
display off
call Sleep true
sleep 1
wake wifi
say "wakeup by Wi-Fi, first packet for the daemon (service), 0.2 s later one for Messenger (allowed): both waited for, Messenger thawed, wakeupHandled after Messenger is done"
call Sleep false
sleep 0.2
call Packet "'wlan0'" "'$(cg app-org.example.daemon@autostart.service)'"
sleep 0.2
call Packet "'wlan0'" "'$(cg app-org.example.Messenger@autostart.service)'"
sleep 1.5
call Sleep true
sleep 1
say "resume with the display on: window 2 (~27 s after start) runs while awake"
call Sleep false
sleep 3.5
display off
call Sleep true
sleep 1
wake wifi
call StateDelay "uint32 300"
say "wakeup by Wi-Fi, packet for Messenger 0.05 s after the resume, wake state 0.3 s after it: the packet counts, Messenger thawed, wakeupHandled after Messenger is done"
call Sleep false
sleep 0.05
call Packet "'wlan0'" "'$(cg app-org.example.Messenger@autostart.service)'"
sleep 1.5
call Sleep true
sleep 1
wake wifi
call StateDelay "uint32 300"
say "wakeup by Wi-Fi, late report of a packet from before the suspend, wake state 0.3 s after the resume: ignored, Messenger stays frozen, wakeupHandled after packet-wait 1 s"
call Sleep false
sleep 0.05
call OldPacket "'wlan0'" "'$(cg app-org.example.Messenger@autostart.service)'"
sleep 1.5
call Sleep true
sleep 1
say "SIGTERM while frozen: thawed when lulld exits"
kill "$LULLD"
sleep 1
echo "$(stamp) test: end"
