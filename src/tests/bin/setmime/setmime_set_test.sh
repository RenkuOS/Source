#!/bin/bash
# SPDX-License-Identifier: MIT
# Copyright 2026, RenkuOS contributors.
# Distributed under the terms of the MIT License.
#
# setmime -set/-add/-force/-dump must work on the type given on the command
# line. setmime passed BMimeType::Type() back to BMimeType::SetTo(), which
# frees that string before copying it: the type became garbage and setmime
# failed with "could not install mimetype '<garbage>'".
#
# With the default allocator the freed bytes usually survive and the defect
# does not show, so setmime is run with the guarded heap of libroot_debug.so
# (MALLOC_DEBUG=g), which unmaps freed memory: the use after free then
# crashes setmime. Without that library (package haiku_devel) the test still
# runs, but cannot find the defect.
#
# Usage: setmime_set_test.sh [setmime binary]
setmime=${1:-setmime}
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

run_setmime() {
	if [ -n "$debugLibrary" ]; then
		LD_PRELOAD="$debugLibrary" MALLOC_DEBUG=g "$setmime" "$@"
	else
		"$setmime" "$@"
	fi
}
type=text/x-renkuos-setmime-test
failures=0

check() {
	if [ "$1" = 0 ]; then
		echo "  ok  : $2"
	else
		echo "  FAIL: $2"
		failures=$((failures + 1))
	fi
}

run_setmime -remove $type > /dev/null 2>&1

run_setmime -set $type -short "Setmime test" -attribute test:volume \
	-attrName Volume -attrType LONG -attrWidth 60 > /dev/null 2>&1
check $? "-set installs a new type with an attribute"

dump=$(run_setmime -dumpAll $type 2>&1)
check $? "-dump the type"
echo "$dump" | grep -q "Setmime test"
check $? "the short description is set"
echo "$dump" | grep -q "test:volume"
check $? "the attribute is set"

run_setmime -remove $type > /dev/null 2>&1
check $? "-remove the type"

echo "$failures failure(s)"
[ $failures = 0 ]
