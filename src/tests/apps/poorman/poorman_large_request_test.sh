#!/bin/bash
# SPDX-License-Identifier: MIT
# Copyright 2026, RenkuOS contributors.
# Distributed under the terms of the MIT License.
#
# Haiku ticket #19501: PoorMan read a request with a single recv() into a
# 500 byte buffer and closed the connection without an answer when the
# request was longer (or arrived in more than one piece).
#
# Starts PoorMan (it serves ~/public_html, its default), requests a file
# with headers of growing size, and checks the answers: 200 up to the
# limit; a request over 16 KiB is refused (PoorMan answers 400 and closes,
# which curl may only see as a reset connection), and PoorMan keeps
# serving. Runs on the desktop of a test guest;
# needs curl.
#
# Usage: [POORMAN=<PoorMan binary>] poorman_large_request_test.sh
poorman=${POORMAN:-/boot/system/apps/PoorMan}
failures=0

mkdir -p /boot/home/public_html
echo "poorman test" > /boot/home/public_html/poorman_test.html

"$poorman" &
for _ in $(seq 50); do
	curl -s -m 1 -o /dev/null http://127.0.0.1/ && break
	sleep 0.2
done

check() {
	# check <header size> <expected status>
	local header
	header=$(printf '%*s' "$1" "" | tr ' ' x)
	local status
	status=$(curl -s -m 10 -o /dev/null -w '%{http_code}' \
		-H "X-Test: $header" http://127.0.0.1/poorman_test.html)
	if [ "$status" = "$2" ] \
		|| { [ "$2" = refused ] && [ "$status" != 200 ]; }; then
		echo "ok   header of $1 bytes: $status"
	else
		echo "FAIL header of $1 bytes: got \"$status\", expected $2"
		failures=$((failures + 1))
	fi
}

for size in 100 400 520 600 1000 2000 8000; do
	check $size 200
done
check 20000 refused
check 100 200

hey PoorMan quit > /dev/null 2>&1
rm -f /boot/home/public_html/poorman_test.html

echo "$failures failures"
[ $failures -eq 0 ]
