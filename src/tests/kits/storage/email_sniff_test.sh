#!/bin/sh
# SPDX-License-Identifier: MIT
#
# An e-mail file that lost its type (or one written by another program) must
# be identified as text/x-email, not text/plain (Haiku ticket #18205): the
# MIME database had no sniffer rule for text/x-email.
#
# The test writes two messages and a plain text file, lets "mimeset -F"
# identify them with the installed MIME database, and checks the types.
#
# usage: email_sniff_test.sh [sniff-rule]
#	With a rule, it is first set for text/x-email in the user's MIME
#	database (for testing a rule without a rebuilt system), and the user's
#	text/x-email is removed again afterwards.

dir=$(mktemp -d /boot/home/email_sniff_test.XXXXXX) || exit 2
trap 'rm -rf "$dir"' EXIT

if [ -n "$1" ]; then
	userType=$(finddir B_USER_SETTINGS_DIRECTORY)/mime_db/text/x-email
	if [ -e "$userType" ]; then
		echo "$userType exists already, not touching it" >&2
		exit 2
	fi
	setmime -set text/x-email -sniffRule "$1" || exit 2
	trap 'rm -rf "$dir"; rm -f "$userType"' EXIT
fi

printf 'Return-Path: <a@example.com>\r\nReceived: from a by b; Fri, 12 Dec 2025 11:46:16 +0000\r\nFrom: A <a@example.com>\r\nTo: b@example.com\r\nSubject: test\r\nMessage-ID: <1@example.com>\r\n\r\nbody\r\n' \
	> "$dir/received-mail"
printf 'Delivered-To: b@example.com\nFrom: x@example.com\nSubject: hi\n\nhi\n' \
	> "$dir/delivered-mail"
printf 'From: A\nTo: B\nSubject: hello\nMIME-Version: 1.0\n\nhi\n' \
	> "$dir/composed-mail"
printf 'Hello,\nthis is a plain note.\n' > "$dir/plain-text"

failures=0
check()
{
	mimeset -F "$dir/$1"
	type=$(catattr -d BEOS:TYPE "$dir/$1" 2>/dev/null)
	if [ "$type" = "$2" ]; then
		echo "ok: $1 is $type"
	else
		echo "FAIL: $1 is $type, expected $2"
		failures=$((failures + 1))
	fi
}

check received-mail text/x-email
check delivered-mail text/x-email
check composed-mail text/x-email
check plain-text text/plain

echo "$failures failure(s)"
[ $failures -eq 0 ]
