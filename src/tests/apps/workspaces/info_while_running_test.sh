#!/bin/bash
# SPDX-License-Identifier: MIT
# Haiku #20147. Run on a desktop with Workspaces closed.
# Usage: info_while_running_test.sh [path to Workspaces]
set -eu
app=${1:-/boot/system/apps/Workspaces}
if pidof Workspaces >/dev/null; then
	echo "Close Workspaces before running this test." >&2
	exit 2
fi

expected=$(timeout 10 "$app" -i) || exit 2
if [[ ! $expected =~ ^layout\ \(columns,rows\):\ [1-9][0-9]*x[1-9][0-9]*$ ]]; then
	echo "Unexpected layout without a running instance: '$expected'" >&2
	exit 2
fi

"$app" >/dev/null 2>&1 &
team=$!
trap 'hey "$team" quit >/dev/null 2>&1 || true' EXIT
until [[ $(hey -o "$team" count Window 2>/dev/null) =~ ^[1-9][0-9]*$ ]]; do
	if ! kill -0 "$team" 2>/dev/null || ((SECONDS >= 15)); then
		echo "Workspaces did not open a window." >&2
		exit 2
	fi
	sleep 0.1
done

actual=$(timeout 10 "$app" -i) || exit 1
if [[ $actual != "$expected" ]]; then
	echo "Expected '$expected' with Workspaces running, got '$actual'." >&2
	exit 1
fi
echo "PASS: $actual with and without Workspaces running"
