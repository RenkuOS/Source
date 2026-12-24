#!/bin/sh
# SPDX-License-Identifier: MIT
# Ticket #19901: df printed its headings with ANSI bold sequences even when
# its output was not a terminal, which garbled e.g. "watch df".
#
# Usage: df_no_escapes_in_pipe_test.sh [<df>]
# Passes if df's output into a pipe, with and without a path, has no escape
# character.

df=${1:-df}
status=0

escapes=$("$df" | tr -dc '\033' | wc -c)
echo "escape characters in piped output: $escapes"
if [ "$escapes" -ne 0 ]; then
	echo "FAIL: df wrote escape sequences into a pipe"
	status=1
fi

for arg in "" /boot; do
	escapes=$("$df" $arg | tr -dc '\033' | wc -c)
	if [ "$escapes" -ne 0 ]; then
		echo "FAIL: \"df $arg\" wrote escape sequences into a pipe"
		status=1
	fi
done

if [ $status -eq 0 ]; then
	echo PASS
fi
exit $status
