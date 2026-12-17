#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# The shipped default configuration: every section once, and only keys lulld reads (a key in the wrong section
# would be taken for an application of the allow list).
#   tests/conf-test.sh <lull.conf> <scheduler.cpp>
set -eu
conf=$1 source=$2
fail=0
for section in windows wifi apps allow; do
	n=$(grep -c "^\[$section\]\$" "$conf" || true)
	[ "$n" = 1 ] || { echo "section [$section] appears $n times"; fail=1; }
done
[ "$(grep -c '^\[' "$conf")" = 4 ] || { echo "unexpected section"; fail=1; }
awk -F= '/^\[/ { section = $0 } /^[a-zA-Z]/ { print section, $1 }' "$conf" | while read -r section key; do
	if [ "$section" = "[allow]" ]; then
		case $key in *.*) ;; *) echo "[allow] $key is no application id"; exit 1 ;; esac
	else
		grep -q "u\"$key\"_s" "$source" || { echo "$section $key is not read by lulld"; exit 1; }
	fi
done || fail=1
[ "$fail" = 0 ] && echo "conf: all checks passed"
exit "$fail"
