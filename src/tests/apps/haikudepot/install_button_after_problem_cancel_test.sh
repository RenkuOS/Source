#!/bin/bash
# SPDX-License-Identifier: MIT
#
# On an English desktop, cancel an install with an unsatisfied dependency
# twice in the same HaikuDepot session. Install must be enabled after each.
# Usage: install_button_after_problem_cancel_test.sh [path to HaikuDepot]
set -eu

app=${1:-/boot/system/apps/HaikuDepot}
pkg=hdproblemcanceltest
team=
work=$(mktemp -d "$PWD/hd-problem-cancel.XXXXXX")

cleanup()
{
	if [[ -n $team ]]; then
		hey "$team" quit >/dev/null 2>&1 || true
	fi
	rm -rf "$work"
}
trap cleanup EXIT

mkdir -p "$work/root/data/$pkg"
echo test > "$work/root/data/$pkg/file"
cat > "$work/info" <<INFO
name $pkg
version 1.0-1
architecture any
summary "HaikuDepot problem window cancel test"
description "Requires a package that does not exist"
packager "test"
vendor "test"
copyrights { "none" }
licenses { "MIT" }
provides { $pkg = 1.0 }
requires { nonexistent_dependency_for_$pkg >= 9 }
INFO
(cd "$work/root" && package create -q -i "$work/info" "$work/$pkg.hpkg")

# Window indices can change when the problem dialog opens or closes.
find_window()
{
	local count i title
	count=$(hey -o "$team" count Window 2>/dev/null) || return 1
	[[ $count =~ ^[0-9]+$ ]] || return 1
	for ((i = 0; i < count; i++)); do
		title=$(hey -o "$team" get Title of Window "$i" 2>/dev/null) || continue
		if [[ $title == "$1"* ]] &&
			[[ $(hey -o "$team" get Hidden of Window "$i" 2>/dev/null) == false ]]; then
			echo "$i"
			return 0
		fi
	done
	return 1
}

# Walk the view hierarchy without depending on the layout of the package window.
install_enabled()
{
	local count i label
	count=$(hey -o "$team" count View of "$@" 2>/dev/null) || return 1
	[[ $count =~ ^[0-9]+$ ]] || return 1
	for ((i = 0; i < count; i++)); do
		label=$(hey -o "$team" get Label of View "$i" of "$@" 2>/dev/null) || label=
		if [[ $label == "Install $pkg" ]]; then
			[[ $(hey -o "$team" get Enabled of View "$i" of "$@" 2>/dev/null) == true ]]
			return
		fi
		install_enabled View "$i" of "$@" && return 0
	done
	return 1
}

package_ready()
{
	if find_window "Package problems" >/dev/null; then
		return 1
	fi
	window=$(find_window "HaikuDepot - $pkg ") || return 1
	install_enabled Window "$window"
}

wait_for()
{
	local deadline=$((SECONDS + $1))
	shift
	until "$@"; do
		((SECONDS < deadline)) || return 1
		sleep 1
	done
}

"$app" "$work/$pkg.hpkg" > "$work/HaikuDepot.log" 2>&1 &
team=$!
wait_for 30 package_ready || { echo "FAIL: Install unavailable at startup"; exit 2; }

for round in 1 2; do
	# Send the Install button's message and allow time for repository refresh.
	hey "$team" pkgi of Window "$window" with title="\"Install $pkg\"" \
		and package_name="\"$pkg\"" >/dev/null 2>&1 || true
	problems=$(wait_for 300 find_window "Package problems") \
		|| { echo "FAIL round $round: no package problems dialog"; exit 2; }

	# The buttons send messages without replies. Check the resulting UI.
	hey "$team" _CNC of Window "$problems" >/dev/null 2>&1 || true
	wait_for 30 package_ready \
		|| { echo "FAIL round $round: Install missing or disabled after Cancel"; exit 1; }
	echo "round $round: Install enabled after Cancel"
done

echo PASS
