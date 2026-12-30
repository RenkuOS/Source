#!/bin/sh
# Copyright 2026, RenkuOS contributors.
# Distributed under the terms of the MIT License.
# SPDX-License-Identifier: MIT
# RenkuOS pull request #254: desklink put the name of the linked file into
# two shell command lines without quoting it for the shell: the "Remove
# replicant" action of the link's menu, and the command line that Deskbar
# runs to restore the links when it starts. A file name with a space was
# split into two words, and one with ";", "&", "$(...)" or backticks in it
# ran a command.
#
# Usage: desklink_remove_test.sh
# Runs on Haiku in a desktop session, with the desklink to test installed:
# Deskbar loads the link's code from it. Links files with shell characters
# in their names, restarts Deskbar, expects every link back, sends each link
# the message of its "Remove replicant" menu item, and expects the link and
# its saved entry gone. None of the commands in the names may have run.
# Restarts Deskbar once. Leaves alone the links that existed before.

dir=/tmp/desklink_remove_test.$$
marker=desklink_remove_test_marker
settings=$(finddir B_USER_SETTINGS_DIRECTORY)/desklink
failed=0

fail()
{
	echo "FAIL: $*"
	failed=1
}

# A command in a name creates the marker in the home directory: the names
# cannot contain a slash.
check_marker()
{
	if [ -e "$HOME/$marker" ]; then
		fail "$1: a command in a file name was run"
		rm -f "$HOME/$marker"
	fi
}

listed()
{
	desklink --list | sed "s/^Item [0-9]*: //" | grep -q -F -x -- "'$1'"
}

# wait_listed <name> <yes|no>: up to ten seconds
wait_listed()
{
	tries=0
	while [ $tries -lt 20 ]; do
		if listed "$1"; then
			[ $2 = yes ] && return 0
		else
			[ $2 = no ] && return 0
		fi
		sleep 0.5
		tries=$((tries + 1))
	done
	return 1
}

saved()
{
	[ -f "$settings" ] && message "$settings" | grep -q -F -- "refname = string(\"$1\","
}

mkdir "$dir" || exit 1
rm -f "$HOME/$marker"

# one name per line
names="desklink test plain
desklink test it's here
desklink test \"quoted\"
desklink test a;cd;touch $marker;b
desklink test c&cd&&touch $marker&d
desklink test e\`cd;touch $marker\`f
desklink test g\$(cd;touch $marker)h
desklink test i';cd;touch $marker;'j
desklink test k\";cd;touch $marker;\"l
desklink_test_m;cd;touch\${IFS}$marker;n
desklink_test_o\$(cd;touch\${IFS}$marker)p"

echo "$names" > "$dir/names"

while IFS= read -r name; do
	cp /bin/true "$dir/$name"
	desklink "$dir/$name" > /dev/null
	wait_listed "$name" yes || fail "$name: no link after desklink"
	saved "$name" || fail "$name: link not saved"
	check_marker "$name"
done < "$dir/names"

# Deskbar restores the saved links when it starts
kill $(pidof Deskbar) 2> /dev/null
sleep 2
pidof Deskbar > /dev/null || /boot/system/Deskbar &
tries=0
while [ $tries -lt 60 ] && ! desklink --list > /dev/null 2>&1; do
	sleep 0.5
	tries=$((tries + 1))
done

while IFS= read -r name; do
	wait_listed "$name" yes || fail "$name: no link after a Deskbar restart"
done < "$dir/names"
sleep 2
check_marker "the restart of Deskbar"

# what "Remove replicant" in the menu of the link sends to it
while IFS= read -r name; do
	hey -s Deskbar rmln of View "$name" of Window Deskbar > /dev/null
	wait_listed "$name" no || fail "$name: the link is still there"
	if saved "$name"; then
		fail "$name: the link is still saved"
	fi
	check_marker "$name"
done < "$dir/names"

# clean up whatever is left: this is not through the shell
while IFS= read -r name; do
	if listed "$name" || saved "$name"; then
		desklink "--remove=$name" > /dev/null
	fi
done < "$dir/names"
sleep 1
check_marker "the removal"
rm -rf "$dir"

if [ $failed -ne 0 ]; then
	echo "FAIL"
	exit 1
fi
echo "PASS"
