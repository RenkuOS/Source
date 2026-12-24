#!/bin/bash
# SPDX-License-Identifier: MIT
#
# On an English desktop, ask HaikuDepot to install a package that is not in
# its model. HaikuDepot must survive and run the install request queued
# behind it.
# Usage: install_missing_package_test.sh [path to HaikuDepot]
#
# This is not built or run by jam. Run it by hand in a Terminal on a booted
# nightly image, from a writable directory, with HaikuDepot closed. It
# drives the window with hey and needs the package and hey commands of
# the image. Each request refreshes the repositories first, so a run takes
# about two minutes with a network and up to ten without one. Set
# "default_action report" in the debug_server settings beforehand:
# with the default crash alert a crashed HaikuDepot stays around and the
# script waits for it instead of failing.
set -eu

app=${1:-/boot/system/apps/HaikuDepot}
pkg=hdmissingpackagetest
team=
work=$(mktemp -d "$PWD/hd-missing-package.XXXXXX")

cleanup()
{
	if [[ -n $team ]]; then
		hey "$team" quit >/dev/null 2>&1 || true
	fi
	rm -rf "$work"
}
trap cleanup EXIT

# The missing dependency makes the second request stop at a dialog instead
# of installing anything.
mkdir -p "$work/root/data/$pkg"
echo test > "$work/root/data/$pkg/file"
cat > "$work/info" <<INFO
name $pkg
version 1.0-1
architecture any
summary "HaikuDepot missing package test"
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

# Gives up early when HaikuDepot is gone.
wait_for()
{
	local deadline=$((SECONDS + $1))
	shift
	until "$@"; do
		kill -0 "$team" 2>/dev/null || return 1
		((SECONDS < deadline)) || return 1
		sleep 1
	done
}

"$app" "$work/$pkg.hpkg" > "$work/HaikuDepot.log" 2>&1 &
team=$!
wait_for 30 package_ready || { echo "FAIL: Install unavailable at startup"; exit 2; }

# The Install button sends this message, which names the package. Requests
# run one after the other, each after a repository refresh.
hey "$team" pkgi of Window "$window" with title="\"Install absent_$pkg\"" \
	and package_name="\"absent_$pkg\"" >/dev/null 2>&1 || true
hey "$team" pkgi of Window "$window" with title="\"Install $pkg\"" \
	and package_name="\"$pkg\"" >/dev/null 2>&1 || true

if ! problems=$(wait_for 600 find_window "Package problems"); then
	if kill -0 "$team" 2>/dev/null; then
		echo "FAIL: no package problems dialog for the second request"
		exit 2
	fi
	echo "FAIL: HaikuDepot quit after the request for a package it does not know"
	exit 1
fi
echo "second request reached the package problems dialog"

# The buttons send messages without replies. Check the resulting UI.
hey "$team" _CNC of Window "$problems" >/dev/null 2>&1 || true
wait_for 30 package_ready || { echo "FAIL: Install missing or disabled after Cancel"; exit 1; }

echo PASS
