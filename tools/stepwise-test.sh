#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
#
# tools/stepwise-test.sh [LOG]
#
# Brings the card up one step at a time: bind, check, then the driver (one
# keeper process that holds the card open, one worker), crashes the worker on
# purpose and checks that a new one takes over without the card being reset.
# Every step is written to LOG (default ~/hd60pro-stepwise.log) and synced to
# disk BEFORE it runs, together with the kernel log, so that if the machine
# freezes the log still shows which step did it.
#
# Run as your normal user from the repository, with the installed services
# stopped, after a restart (a closed card needs one to work again).
#
# Never re-enable the card's "pm" reset: it is a D3hot round trip, the card
# does not come back from D3hot and the machine locks up.
set -u

here=$(cd "$(dirname "$0")/.." && pwd)
bin=$here/userspace/hd60pro
log=${1:-$HOME/hd60pro-stepwise.log}

if [ "$(id -u)" = 0 ]; then
	echo "Run this as your normal user (it asks for sudo where needed)." >&2
	exit 1
fi
[ -x "$bin" ] || { echo "build the driver first: make -C userspace" >&2; exit 1; }
sudo -v || exit 1

: > "$log"
note() {
	echo "=== $(date +%T.%N) $*" | tee -a "$log"
	sync -f "$log"
}
# The kernel log, flushed to disk three times a second.
sudo timeout 900 dmesg -w --time-format iso >> "$log" 2>&1 &
( while sleep 0.3; do sync -f "$log"; done ) &
syncer=$!
trap 'kill $syncer 2>/dev/null; sudo pkill -f "dmesg -w --time-format iso" 2>/dev/null' EXIT

step() {	# step NAME COMMAND...: log, sync, run, log the result
	local name=$1
	shift
	note "STEP $name: starting: $*"
	sleep 1
	"$@" >> "$log" 2>&1
	local rc=$?
	note "STEP $name: finished, exit code $rc"
	sleep 2
	return $rc
}

note "kernel $(uname -r), cmdline: $(cat /proc/cmdline)"
note "memlock limit: $(ulimit -l), vfio-pci disable_idle_d3: $(cat /sys/module/vfio_pci/parameters/disable_idle_d3 2>/dev/null || echo "not loaded yet")"

bdf=$(for d in /sys/bus/pci/devices/*; do
	[ "$(cat "$d/vendor")" = 0x12ab ] && [ "$(cat "$d/subsystem_vendor")" = 0x1cfa ] && basename "$d"
done | head -1)
[ -n "$bdf" ] || { note "no HD60 Pro found"; exit 1; }
note "card at $bdf, reset methods offered: $(cat /sys/bus/pci/devices/$bdf/reset_method)"

step 1-bind sudo "$here/system/hd60pro-bind" "$(id -un)" || exit 1
note "reset methods now: \"$(cat /sys/bus/pci/devices/$bdf/reset_method)\" (must be empty), idle D3 disabled: $(cat /sys/module/vfio_pci/parameters/disable_idle_d3)"
step 2-check "$bin" check || exit 1

note "STEP 3-run: starting the driver for 40 seconds"
"$bin" -v run /dev/video60 >> "$log" 2>&1 &
keeper=$!
sleep 15
worker=$(pgrep -P "$keeper" -x hd60pro | head -1)
if [ -n "$worker" ]; then
	note "STEP 4-crash: killing worker $worker with SIGSEGV; the keeper must start a new one without a reset"
	kill -SEGV "$worker"
else
	note "STEP 4-crash: no worker running (see above); skipping"
fi
sleep 25
note "STEP 5-stop: stopping the driver"
kill -TERM "$keeper" 2>/dev/null
wait "$keeper"
note "STEP 5-stop: driver exited with code $?"
note "card resets seen by the kernel during the run (1 expected: the bus reset at the final close):"
grep -c "vfio-pci $bdf: resetting" "$log" >> "$log"
note "done: the machine survived"
