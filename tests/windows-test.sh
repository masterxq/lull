#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# PC test of the windows of lulld with fake services and the test application on the client library (no root,
# nothing real is frozen): the grid, what is granted, runs that take too long, the large window with applications
# that do not register, runs for packets and at exact times, missed wakeups, the network check, a restart of lulld.
#   tests/windows-test.sh <build directory> [-v]
# Checks itself: prints one line per check and exits with 1 if one failed; -v prints the log of all parts.
# The grid is 4 s with a large window every 12 s, so that the run takes about four minutes.
set -eu
export LC_ALL=C.UTF-8
if [ "${1:-}" != --inner ]; then
	# a service directory of its own, so that nothing but the test starts a lulld
	SERVICES=$(mktemp -d)
	export SERVICES
	sed "s|<standard_session_servicedirs */>|<servicedir>$SERVICES</servicedir>|" /usr/share/dbus-1/session.conf > "$SERVICES/session.conf"
	status=0
	dbus-run-session --config-file="$SERVICES/session.conf" -- "$0" --inner "$(cd "${1:?build directory}" && pwd)" "${2:-}" || status=$?
	rm -rf "$SERVICES"
	exit "$status"
fi
BUILD=$2
VERBOSE=${3:-}
TESTS=$(cd "$(dirname "$0")" && pwd)
WORK=$(mktemp -d)
LOG=$WORK/log
: > "$LOG"
export LULL_TEST_ROOT="$WORK/root" XDG_STATE_HOME="$WORK/state" LULL_CONF="$WORK/lull.conf" XDG_DATA_DIRS="$WORK/share" \
	XDG_DATA_HOME="$WORK/home" HOME="$WORK/user" LULL_USER_CGROUP=/user.slice/user-1000.slice/user@1000.service
PIDS=""
FAILED=0
cleanup() {
	[ ! -e "$WORK/lulld.pid" ] || PIDS="$PIDS $(cat "$WORK/lulld.pid")"
	for p in $PIDS; do kill "$p" 2>/dev/null || true; done
	wait 2>/dev/null || true
	[ -z "$VERBOSE" ] && [ "$FAILED" = 0 ] || cat "$LOG"
	rm -rf "$WORK"
}
trap cleanup EXIT INT TERM

T0=$(date +%s.%N)
stamp() { echo "$(date +%s.%N) $T0" | awk '{ printf "%8.3f", $1 - $2 }'; }
R=$LULL_TEST_ROOT
APPS=$R/sys/fs/cgroup$LULL_USER_CGROUP/app.slice
mkdir -p "$R/sys/class/wakeup" "$R/sys/class/net" "$R/sys/devices/platform/rtc/rtc/rtc0" \
	"$R/sys/devices/platform/wifi/net/wlan0" "$R/proc/net" "$WORK/share/applications" "$XDG_STATE_HOME"
for s in 0:rtc:rtc 1:wifi:wifi; do
	IFS=: read -r n name dev <<< "$s"
	mkdir -p "$R/sys/class/wakeup/wakeup$n"
	echo "$name" > "$R/sys/class/wakeup/wakeup$n/name"
	echo 0 > "$R/sys/class/wakeup/wakeup$n/event_count"
	ln -s "../../../devices/platform/$dev" "$R/sys/class/wakeup/wakeup$n/device"
done
ln -s ../../devices/platform/wifi/net/wlan0 "$R/sys/class/net/wlan0"
ln -s ../../../wifi "$R/sys/devices/platform/wifi/net/wlan0/device"
printf '  sl  local_address rem_address   st tx_queue rx_queue\n' > "$R/proc/net/tcp"
: > "$R/units"
unit() { # <application id>: a running unit of it, prints its cgroup
	local name="app-org.example.$1@autostart.service"
	mkdir -p "$APPS/$name"
	echo "usage_usec 1000" > "$APPS/$name/cpu.stat"
	echo "$name" >> "$R/units"
	printf '[Desktop Entry]\nType=Application\nName=%s\n' "$1" > "$WORK/share/applications/org.example.$1.desktop"
	echo "$LULL_USER_CGROUP/app.slice/$name"
}
# an earlier file: LULL_CONF is read after it
mkdir -p "$HOME/.config"
cat > "$HOME/.config/lull.conf" <<CONF
[allow]
org.example.Free=no
org.example.Blocked=packets,interval=4,exact
CONF
cat > "$LULL_CONF" <<CONF
[windows]
tick=4
large-every=3
budget-tick=1.5
budget=3
thaw-all-idle=0.6
network-wait=3
network-wait-tick=1
early-share=0.25
[apps]
registered=packets,interval=4,exact
idle=0.6
packet-wait=1
[allow]
org.example.Messenger=packets,interval=4
org.example.Slow=interval=4
org.example.Mail=interval=12
org.example.Thief=interval=12
org.example.Clock=exact
org.example.Dialer=always
org.example.Blocked=no
org.example.Free=default
org.example.Typo=packets,intervall=4,exakt
CONF

SYSBUS=$(dbus-daemon --session --fork --print-address=1 --print-pid=1 | {
	read -r a; read -r p; echo "$a $p"; })
export DBUS_SYSTEM_BUS_ADDRESS=${SYSBUS% *}
PIDS="${SYSBUS#* }"
call() {
	gdbus call --system -d org.freedesktop.login1 -o /org/freedesktop/login1 -m "io.github.masterxq.LullTest.$1" "${@:2}" >/dev/null
}
run() {
	local name=$1; shift
	"$@" > >(while IFS= read -r l; do echo "$(stamp) $name: $l" >> "$LOG"; done) 2>&1 &
	LAST=$!
	PIDS="$PIDS $LAST"
}
# an application: its unit, and the test application in it (the process writes its own cgroup before it starts)
app() { # <id> <probe arguments>
	local id=$1 cg; shift
	cg=$(unit "$id")
	run "$id" sh -c 'mkdir -p "$0/proc/$$" && echo "0::$1" > "$0/proc/$$/cgroup" && shift && exec "$@"' "$R" "$cg" \
		"$BUILD/lull-probe" -l "$id" "$@"
	eval "PID_$id=$LAST"
}
# another process in the unit of an application, with a registration of its own
app_in() { # <id> <label> <probe arguments>
	local id=$1 label=$2; shift 2
	run "$label" sh -c 'mkdir -p "$0/proc/$$" && echo "0::$1" > "$0/proc/$$/cgroup" && shift && exec "$@"' "$R" \
		"$LULL_USER_CGROUP/app.slice/app-org.example.$id@autostart.service" "$BUILD/lull-probe" -l "$label" "$@"
	eval "PID_$label=$LAST"
}
packet() { # <id>: a packet for the application wakes the system out of a sleep of its own
	# after a tick that is followed by another one: right before a large window the wakeup would take that along
	sleep "$(date +%s.%N | awk '{ p = $1 % 12; print (p < 0.8 ? 0.8 : p < 4.8 ? 4.8 : 12.8) - p }')"
	call Sleep true
	sleep 0.7
	mark
	call Wake wifi
	call Sleep false
	sleep 0.2
	call Packet "'wlan0'" "'$LULL_USER_CGROUP/app.slice/app-org.example.$1@autostart.service'"
}
MARK=0
mark() { MARK=$(wc -l < "$LOG"); }
# expect <seconds> <what> <extended regex>: a line after the mark matches within the time
expect() {
	local end=$(( $(date +%s) + $1 )) what=$2 re=$3
	while :; do
		if tail -n +$((MARK + 1)) "$LOG" | grep -Eq -- "$re"; then
			echo "ok      $what"
			return 0
		fi
		[ "$(date +%s)" -lt "$end" ] || break
		sleep 0.1
	done
	echo "FAILED  $what   (no line matches: $re)"
	FAILED=1
}
# absent <what> <regex>: no line after the mark matches
absent() {
	if tail -n +$((MARK + 1)) "$LOG" | grep -Eq -- "$2"; then
		echo "FAILED  $1   (a line matches: $2)"
		FAILED=1
	else
		echo "ok      $1"
	fi
}
count() { tail -n +$((MARK + 1)) "$LOG" | grep -Ec -- "$1" || true; }
# sleeps until s seconds after the next tick of the grid (large: of the next large window)
until_tick() { # <seconds after it> [large]
	local step=4
	[ "${2:-}" = large ] && step=12
	sleep "$(echo "$(date +%s.%N) $step $1" | awk '{ print $2 - ($1 % $2) + $3 }')"
}
start_lulld() {
	QT_LOGGING_RULES='lull.*.debug=true' run lulld "$BUILD/lulld"
	LULLD=$LAST
}

# from now on lulld is started by the bus, for whoever calls it first
start_lulld_by_bus() {
	cat > "$SERVICES/lull.service" <<CONF
[D-BUS Service]
Name=io.github.masterxq.Lull1
Exec=/bin/sh -c 'echo \$\$ > "$WORK/lulld.pid"; exec "$BUILD/lulld" >> "$LOG" 2>&1'
CONF
	dbus-update-activation-environment LULL_TEST_ROOT XDG_STATE_HOME XDG_DATA_DIRS XDG_DATA_HOME HOME LULL_USER_CGROUP \
		DBUS_SYSTEM_BUS_ADDRESS
	gdbus call --session -d org.freedesktop.DBus -o /org/freedesktop/DBus -m org.freedesktop.DBus.ReloadConfig > /dev/null
}

run fake python3 -u "$TESTS/fake-desktop.py"
expect 5 "fake services up" 'fake: ready'
start_lulld
expect 5 "lulld up" 'lulld: .*tick 4 s, large window every 12 s'
expect 1 "words the configuration does not know are reported" 'lulld: .*org.example.Typo: not understood, ignored: "intervall=4, exakt"'
unit Other > /dev/null
unit Dialer > /dev/null

echo "--- what is granted"
mark
app Messenger -N -p 6
app Mail -N -p -u 4
app Slow -x 1 4
expect 5 "an interval is rounded down to the grid (6 s asked, 4 s tick)" 'Messenger: .*grant interval 4 s packets 1'
expect 5 "limited by its entry in the allow list: the large window (options set while registering)" 'Mail: .*grant interval 12 s packets 0'
expect 5 "a listed application gets what it asks for" 'Slow: .*grant interval 4 s'
app Free -N -p 6
expect 5 "a registered application without an entry gets what it asks for" 'Free: .*grant interval 4 s packets 1 exact 1'
kill "$PID_Free"
expect 3 "and leaves" 'lulld: .*unregistered org.example.Free'
sed -i '/Free/d' "$R/units"
app Blocked -N -p 6
expect 5 "an application blocked with \"no\" gets the large window only" 'Blocked: .*grant interval 12 s packets 0 exact 0'

echo "--- runs on the grid, runs that take too long"
expect 14 "run at a tick, budget of a tick" 'Messenger: .*run [0-9]+ window budget 1500 network 1'
expect 8 "no answer within the budget" 'lulld: .*Slow no answer after [0-9]+ ms'
expect 2 "its interval is stretched to the large window" 'Slow: .*grant interval 12 s .*stretch 1'
mark
until_tick 0.5 large
until_tick 0.5 large
expect 1 "run in a large window with its budget" 'Mail: .*run [0-9]+ window budget 3000 network 1.* large'
expect 1 "gap of the fast application is the tick" 'Messenger: .*gap 4 s'
expect 1 "gap in the large windows" 'Mail: .*gap 12 s'
expect 1 "the stretched application still runs in the large windows" 'Slow: .*run [0-9]+ window budget 3000.* gap 12 s'
n=$(count 'Slow: .*run [0-9]+ window')
[ "$n" -le 3 ] && echo "ok      and only there ($n runs in two large windows)" || { echo "FAILED  and only there ($n runs)"; FAILED=1; }
absent "the stretch stays while it keeps taking too long" 'Slow: .*grant interval 4 s'
n=$(count 'lulld: .*window [0-9]+ \(')
[ "$n" -ge 3 ] && [ "$n" -le 9 ] && echo "ok      one window per tick ($n in ~26 s)" || { echo "FAILED  one window per tick ($n)"; FAILED=1; }

echo "--- lullctl"
mark
"$BUILD/lullctl" grants | sed "s/^/$(stamp) lullctl: /" >> "$LOG"
expect 1 "grants lists the registrations" 'lullctl: org.example.Messenger .* 6 +4 +0 .*packets'
expect 1 "grants shows overruns and the stretch" 'lullctl: org.example.Slow .* 4 +12 +1 .* [1-9][0-9]* '
"$BUILD/lullctl" run org.example.Mail | sed "s/^/$(stamp) lullctl: /" >> "$LOG"
expect 2 "lullctl run sends a run at once" 'Mail: .*run [0-9]+ test budget 3000'

echo "--- sleep, large window: applications that do not register run until they are idle"
kill "$PID_Slow"; sed -i '/Slow/d' "$R/units"
until_tick 1.5 large
mark
call Sleep true
expect 3 "applications frozen before the sleep" 'systemd: freeze app-org.example.Other'
absent "an application that is always allowed is not frozen" 'freeze app-org.example.Dialer'
until_tick 0.3
call Wake rtc
call Sleep false
expect 3 "tick in the sleep: the registered application is thawed for its run" 'systemd: thaw app-org.example.Messenger'
expect 3 "the wakeup ends when it is done" 'pd: wakeupHandled'
absent "a tick does not thaw the others" 'thaw app-org.example.(Other|Mail)'
call Sleep true
mark
until_tick 0.3 large
call Wake rtc
call Sleep false
expect 3 "large window: the application without registration is thawed" 'systemd: thaw app-org.example.Other'
expect 3 "and counts as done when idle" 'lulld: .*org.example.Other done after [0-9]+ ms \( idle \)'
expect 3 "the wakeup ends after the large window" 'pd: wakeupHandled'

echo "--- a packet for a registered application"
packet Messenger
expect 3 "run for the packet" 'Messenger: .*run [0-9]+ packet budget 3000'
expect 3 "the wakeup ends when it is done" 'pd: wakeupHandled'
app Push -p -w 200 0
for n in 1 2 3; do app_in Push "Quiet$n" 0; done
app_in Push PushToo -p -w 900 0
expect 3 "several registrations in one unit" 'PushToo: .*grant interval 0 s packets 1'
packet Push
expect 3 "an application without an entry in the allow list is thawed for its packet" 'systemd: thaw app-org.example.Push'
expect 3 "and gets a run" 'Push: .*run [0-9]+ packet budget 3000'
expect 3 "every registration of the unit that asked for packets gets one" 'PushToo: .*run [0-9]+ packet budget 3000'
sleep 0.3
absent "the wakeup goes on while one is at work" 'pd: wakeupHandled'
expect 3 "and ends when all are done" 'pd: wakeupHandled'
absent "a registration that did not ask for packets gets none" 'Quiet[0-9]: .*run [0-9]+ packet'
kill "$PID_Push" "$PID_PushToo"
expect 3 "the registrations that asked for packets leave" 'lulld: .*unregistered org.example.Push PushToo'
packet Push
expect 3 "nobody asked for packets: the application stays frozen" 'for org.example.Push after [0-9]+ ms: application not allowed'
absent "really" 'thaw app-org.example.Push'
kill "$PID_Quiet1" "$PID_Quiet2" "$PID_Quiet3"
sed -i '/Push/d' "$R/units"
packet Other
expect 3 "a packet for an application that does not register" 'for org.example.Other after [0-9]+ ms: application not allowed'
packet Blocked
expect 3 "a packet for a blocked application that asked for packets" 'for org.example.Blocked after [0-9]+ ms: application not allowed'
expect 3 "lets the system sleep again" 'pd: wakeupHandled'
absent "no run for it" 'Blocked: .*run [0-9]+ packet'
packet Mail
expect 3 "a packet for an application whose entry does not have packets" 'for org.example.Mail after [0-9]+ ms: application not allowed'

echo "--- asleep again right after a wakeup, the wake state of that wakeup comes late"
sleep "$(date +%s.%N | awk '{ p = $1 % 12; print (p < 0.8 ? 0.8 : p < 4.8 ? 4.8 : 12.8) - p }')"
call Sleep true
sleep 0.5
mark
call Wake wifi
call Resleep "uint32 20"
expect 2 "the state of the first wakeup came" 'fake: pd: state Dark'
sleep 0.4
absent "it is not taken for the resume of the sleep that began" 'lulld: .*resumed:'
mark
call Wake wifi
call Sleep false
expect 1 "the second wakeup is seen" 'lulld: .*resumed: network wlan0 display off'
call Packet "'wlan0'" "'$LULL_USER_CGROUP/app.slice/app-org.example.Messenger@autostart.service'"
expect 2 "its packet gives the application a run" 'Messenger: .*run [0-9]+ packet budget 3000'
expect 3 "the wakeup ends when it is done" 'pd: wakeupHandled'

echo "--- a wakeup that never came: the runs are caught up in the next wakeup"
call Sleep true
call Drop true
until_tick 0.5
until_tick 0.5
mark
call Wake wifi
call Sleep false
sleep 0.2
call Packet "'wlan0'" "'$LULL_USER_CGROUP/app.slice/app-org.example.Other@autostart.service'"
expect 3 "overdue run in a wakeup for something else" 'lulld: .*window [0-9]+ \( early'
expect 3 "the application runs" 'Messenger: .*run [0-9]+ window'
call Drop false
call Sleep true
expect 3 "frozen again for the next sleep" 'systemd: freeze app-org.example.Messenger'
mark
call Sleep false
expect 2 "resume with the display on: everything thawed" 'lulld: .*display on: applications thawed'
call Display false

echo "--- the network"
until_tick 1.8
mark
until_tick 0.5
absent "no check while the connection is the one confirmed before" 'network: connectivity check'
call Net reconnect
mark
until_tick 1
expect 2 "a new connection is checked before the run" 'network: connectivity check \(full\)'
expect 2 "run with the network confirmed" 'Messenger: .*run [0-9]+ window budget [0-9]+ network 1 checked'
# the next tick is not a large window, which waits longer
until_tick 0.5 large
call Net none
call Net reconnect
mark
until_tick 2
expect 2 "no answer of the check: run after the short wait, without network" 'Messenger: .*run [0-9]+ window budget [0-9]+ network 0'
expect 1 "the wait at a tick is short" 'lulld: .*no reachable network after 1[0-9][0-9][0-9] ms'
call Net full

echo "--- an exact time"
mark
app Clock -a 3 0
expect 3 "the right for exact times is granted" 'Clock: .*grant interval 0 s packets 0 exact 1'
expect 7 "run at the exact time" 'Clock: .*run [0-9]+ exact budget 3000'
mark
app Thief -a 2 0
expect 6 "without the right the time comes from a timer of the application" 'Thief: .*run [0-9]+ exact \(fallback\)'
mark
app Clock2 -w 50 -a 10 -a 2 -a 2 -a 6 0
expect 4 "an application without an entry in the allow list may as well" 'Clock2: .*run [0-9]+ exact budget 3000'
expect 12 "times an interval apart come when asked for, in any order" 'lulld: .*exact time [0-9]+ for org.example.Clock2 at'
sleep 9
n=$(count 'Clock2: .*run [0-9]+ exact budget')
[ "$n" = 4 ] && echo "ok      and all of them, two at the same time" || { echo "FAILED  and all of them ($n of 4)"; FAILED=1; }
n=$(count 'lulld: .*exact times of org.example.Clock2 due')
[ "$n" = 3 ] && echo "ok      in one wakeup" || { echo "FAILED  in one wakeup ($n for 3 times)"; FAILED=1; }
absent "none is put off" 'exact time [0-9]+ for org.example.Clock2 at .*asked for'
mark
app Greedy -w 50 -r -a 1 0
app_in Greedy Greedy2 -w 50 -r -a 2 0
sleep 14
n=$(count 'lulld: .*exact times of org.example.Greedy due')
[ "$n" -ge 3 ] && [ "$n" -le 4 ] && echo "ok      asking again and again gives a run per interval, also with two registrations ($n in 14 s)" \
	|| { echo "FAILED  asking again and again gives a run per interval ($n in 14 s)"; FAILED=1; }
expect 1 "the second registration gets its runs in the same wakeups" 'Greedy2: .*run [0-9]+ exact budget'
expect 5 "a run just now" 'lulld: .*exact times of org.example.Greedy due'
kill "$PID_Greedy" "$PID_Greedy2"
expect 2 "both leave" 'lulld: .*unregistered org.example.Greedy Greedy2'
mark
app_in Greedy Greedy3 -w 50 -r -a 0 0
expect 3 "a new registration does not start afresh" 'exact time [0-9]+ for org.example.Greedy at .*asked for'
kill "$PID_Greedy3"
mark
app Hang -x 1 -a 3 -a 3 0
expect 9 "a run at an exact time without an answer" 'lulld: .*Hang no answer after [0-9]+ ms'
expect 1 "takes the time of the second one at the same time, which is put off" 'exact time [0-9]+ for org.example.Hang at .*asked for'
expect 6 "and comes then" 'Hang: .*run [0-9]+ exact .* gap [45] s'
kill "$PID_Hang"
mark
app Cut -w 1500 -a 3 -a 3 0
expect 6 "a run at an exact time" 'Cut: .*run [0-9]+ exact budget'
call Sleep true
expect 2 "cut by the sleep: the one that waited for it is planned again" 'exact time [0-9]+ for org.example.Cut at .*asked for'
call Wake rtc
call Sleep false
expect 6 "and comes" 'Cut: .*run [0-9]+ exact .* gap [34] s'
kill "$PID_Cut"
mark
# shellcheck disable=SC2046
app Many $(printf -- '-a 500 %.0s' $(seq 65)) 0
expect 5 "the number of open times is limited" 'lulld: .*org.example.Many has 64 exact times open'
kill "$PID_Many" "$PID_Clock2"
sed -i '/Greedy/d; /Hang/d; /Cut/d; /Many/d; /Clock2/d' "$R/units"

echo "--- the power manager restarts and has forgotten the wakeups"
until_tick 0.5 large
app Clock4 -w 50 -a 7 0
sleep 0.5
mark
call Restart 300
expect 2 "the power manager is back" 'fake: pd: back'
expect 1 "it is asked for the exact time again" 'lulld: .*exact time [0-9]+ for org.example.Clock4 at'
n=$(count 'fake: pd: schedule [0-9]+')
[ "$n" -ge 2 ] && echo "ok      and for the next window, long before it" || { echo "FAILED  and for the next window ($n of 2)"; FAILED=1; }
expect 5 "the window comes with this wakeup" 'lulld: .*window [0-9]+ \( own wakeup tick'
expect 6 "the exact time as well" 'Clock4: .*run [0-9]+ exact budget'
absent "the wakeup of another program with an old number stays" 'fake: pd: clear 1$'

echo "--- an application that exits in its run"
mark
app Crash -c 1 4
expect 8 "the application exits" 'Crash: .*exits in the run'
expect 3 "its registration goes with it" 'lulld: .*unregistered org.example.Crash'
sed -i '/Crash/d' "$R/units"

echo "--- lulld restarts while applications are frozen"
until_tick 1.8
call Sleep true
sleep 0.8
mark
kill -9 "$LULLD"
sleep 0.3
start_lulld
expect 5 "the new lulld thaws what the old one froze" 'lulld: .*thawing what a previous instance froze'
expect 5 "the applications register again" 'Messenger: .*registered$'
expect 5 "and get their grant" 'Messenger: .*grant interval 4 s'
call Sleep false
expect 8 "runs go on" 'Messenger: .*run [0-9]+ window'

echo "--- without lulld the application runs on its own timer"
mark
kill "$LULLD"
expect 3 "lulld thaws everything when it exits" 'lulld: .*thawing|Messenger: .*not registered'
expect 3 "and takes its wakeup back from the power manager" 'fake: pd: clear [0-9]+'
expect 8 "fallback run after the interval asked for" 'Messenger: .*run [0-9]+ window \(fallback\)'

echo "--- the system allows registered applications the large windows only"
sed -i 's/^registered=.*/registered=no/' "$LULL_CONF"
start_lulld
expect 5 "lulld up again" 'lulld: .*tick 4 s, large window every 12 s'
mark
app Free -N -p 6
expect 5 "no short interval, no packets, no exact times" 'Free: .*grant interval 12 s packets 0 exact 0'
packet Free
expect 3 "a packet for an application that asked for packets in vain" 'for org.example.Free after [0-9]+ ms: application not allowed'
kill "$PID_Free"

echo "--- the shipped configuration"
kill "$LULLD"
sleep 0.5
cp "$TESTS/../data/lull.conf" "$HOME/.config/lull.conf"
unset LULL_CONF
mark
start_lulld
expect 5 "lulld takes it" 'lulld: .*tick 60 s, large window every 900 s'
absent "and understands all of it" 'not understood|ignored'
app Free -N -p 85
expect 5 "an application without an entry gets a run a minute, packets and exact times" 'Free: .*grant interval 60 s packets 1 exact 1'

echo "--- the first application starts lulld"
kill "$LULLD"
sleep 0.5
mark
start_lulld_by_bus
app First -N 60
expect 5 "it is registered" 'First: .*grant interval 60 s'
sleep 0.5
n=$("$BUILD/lullctl" grants | grep -c '^org.example.First')
[ "$n" = 1 ] && echo "ok      once" || { echo "FAILED  once ($n registrations)"; FAILED=1; }

echo "$(stamp) test: end" >> "$LOG"
[ "$FAILED" = 0 ] && echo "windows-test: all checks passed" || echo "windows-test: FAILED"
exit "$FAILED"
