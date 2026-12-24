#!/bin/sh
# Copyright 2026, RenkuOS contributors.
# Distributed under the terms of the MIT License.
# SPDX-License-Identifier: MIT
# "desklink --list" asked Deskbar once for the number of its items and then
# went up through the IDs until it had found that many. When an item was
# removed in the meantime it never found them, and asked Deskbar for the
# next ID forever.
#
# Usage: desklink_list_test.sh [<desklink>]
# Runs on Haiku in a desktop session. 20 times: links 6 files, removes the
# links in the background and lists the items 15 times meanwhile. Every
# listing has to end within 10 seconds. Leaves alone the links that existed
# before.

desklink=${1:-desklink}
dir=/tmp/desklink_list_test.$$
rounds=20
hung=0

mkdir "$dir" || exit 1
for i in 1 2 3 4 5 6; do
	cp /bin/true "$dir/desklink_list_test_$i"
done

round=0
while [ $round -lt $rounds ]; do
	for i in 1 2 3 4 5 6; do
		"$desklink" "$dir/desklink_list_test_$i" > /dev/null
	done
	(
		for i in 1 2 3 4 5 6; do
			"$desklink" --remove=desklink_list_test_$i > /dev/null
		done
	) &
	count=0
	while [ $count -lt 15 ]; do
		timeout 10 "$desklink" --list > /dev/null
		if [ $? -eq 124 ]; then
			hung=$((hung + 1))
			break
		fi
		count=$((count + 1))
	done
	wait
	round=$((round + 1))
done

rm -rf "$dir"

if [ $hung -ne 0 ]; then
	echo "FAIL: desklink --list did not end in $hung of $rounds rounds"
	exit 1
fi
echo "PASS"
