#!/bin/bash
# SPDX-License-Identifier: MIT
# Copyright 2026, Haiku, Inc. All rights reserved.
# Distributed under the terms of the MIT License.
#
# screen_blanker crashed when it quit while running the Flurry screen saver:
# it quit its window (deleting the saver's BGLView) before it stopped the
# renderer thread, which then called Flurry::StopSaver() on the deleted view.
#
# Runs screen_blanker with the given module several times, quits it with
# "hey ... quit" (as waking up does, through QuitRequested()), and checks
# that it exits instead of entering the debugger. Runs on the desktop of a
# test guest. It switches the debug_server to "report" so that a crash
# leaves a report instead of an alert, and sets the screen saver module with
# set_screensaver_module (built next to this script, must be in the current
# directory); both are restored at the end.
#
# Usage: [BLANKER=<screen_blanker binary>] screen_blanker_quit_test.sh
#	[<module> [<rounds>]]
blanker=${BLANKER:-/boot/system/bin/screen_blanker}
module=${1:-Flurry}
rounds=${2:-5}
settings=/boot/home/config/settings/ScreenSaver_settings
debugSettings=/boot/home/config/settings/system/debug_server/settings
failures=0

running() {
	roster | grep -q "x-vnd.Haiku.screenblanker"
}

if [ -f "$settings" ]; then
	cp "$settings" "$settings.screen_blanker_quit_test"
fi
./set_screensaver_module "$module" || exit 2
mkdir -p "$(dirname "$debugSettings")"
[ -f "$debugSettings" ] && cp "$debugSettings" "$debugSettings.test-backup"
echo "default_action report" > "$debugSettings"

before=$(ls /boot/home/Desktop/screen_blanker-*.report 2>/dev/null | wc -l)

# The renderer used views that were already deleted. With the default
# allocator the freed memory usually is still readable and nothing shows,
# so screen_blanker runs with the guarded heap of libroot_debug.so
# (MALLOC_DEBUG=g), which unmaps freed memory, when that library is there
# (package haiku_devel).
debugLibrary=$LIBROOT_DEBUG
for directory in $(finddir B_SYSTEM_LIB_DIRECTORY) \
		$(finddir B_SYSTEM_DEVELOP_DIRECTORY)/lib; do
	if [ -z "$debugLibrary" ] && [ -f $directory/libroot_debug.so ]; then
		debugLibrary=$directory/libroot_debug.so
	fi
done
if [ -z "$debugLibrary" ]; then
	echo "note: libroot_debug.so not found (package haiku_devel, or set" \
		"LIBROOT_DEBUG): using the default allocator"
fi

for round in $(seq "$rounds"); do
	if [ -n "$debugLibrary" ]; then
		LD_PRELOAD="$debugLibrary" MALLOC_DEBUG=g "$blanker" &
	else
		"$blanker" &
	fi
	pid=$!
	sleep 6
	if ! running; then
		echo "FAIL round $round: screen_blanker did not start"
		failures=$((failures + 1))
		continue
	fi
	hey screen_blanker quit > /dev/null 2>&1
	for _ in $(seq 50); do
		running || break
		sleep 0.2
	done
	if running; then
		echo "FAIL round $round: screen_blanker still running 10 s after" \
			"quit (crashed?)"
		failures=$((failures + 1))
		kill -9 $pid 2>/dev/null
		sleep 1
	else
		echo "ok   round $round"
	fi
done

sleep 3
after=$(ls /boot/home/Desktop/screen_blanker-*.report 2>/dev/null | wc -l)
if [ "$after" -gt "$before" ]; then
	echo "FAIL $((after - before)) crash report(s) of screen_blanker:"
	ls -t /boot/home/Desktop/screen_blanker-*.report | head -$((after - before))
	failures=$((failures + 1))
fi

if [ -f "$debugSettings.test-backup" ]; then
	mv "$debugSettings.test-backup" "$debugSettings"
else
	rm -f "$debugSettings"
fi
if [ -f "$settings.screen_blanker_quit_test" ]; then
	mv "$settings.screen_blanker_quit_test" "$settings"
else
	rm -f "$settings"
fi

echo "module $module, $rounds rounds: $failures failures"
[ $failures -eq 0 ]
