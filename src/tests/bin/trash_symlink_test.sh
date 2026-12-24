#!/bin/sh
# SPDX-License-Identifier: MIT
# Ticket #19042: "trash" could not trash a symbolic link that points to a file
# on another volume (e.g. /boot/system/bin/shutdown on packagefs): it looked
# for the trash on the volume of the link's target, and failed with "No such
# file or directory".
#
# Usage: trash_symlink_test.sh [<trash>]
# Runs on Haiku. Trashes a link to a packaged file, a link to a local file and
# a dangling link, and checks each is gone from its directory, is in the trash,
# and that the link targets are untouched.

trash=${1:-trash}
dir=/boot/home/trash-symlink-test
trashDir=$(finddir B_TRASH_DIRECTORY)
status=0

rm -rf "$dir"
mkdir -p "$dir"
cd "$dir" || exit 1
printf 'x' > local
ln -s /boot/system/bin/shutdown packaged-link
ln -s local local-link
ln -s does-not-exist dangling-link

for link in packaged-link local-link dangling-link; do
	"$trash" "./$link"
	result=$?
	if [ $result -ne 0 ] || [ -L "$link" ]; then
		echo "FAIL: trash ./$link (exit $result) left the link in place"
		status=1
	elif [ ! -L "$trashDir/$link" ]; then
		echo "FAIL: $link is not in $trashDir"
		status=1
	else
		echo "ok: $link trashed"
		rm -f "$trashDir/$link"
	fi
done

if [ ! -f local ] || [ ! -x /boot/system/bin/shutdown ]; then
	echo "FAIL: a link target was affected"
	status=1
fi

cd /
rm -rf "$dir"
if [ $status -eq 0 ]; then
	echo PASS
fi
exit $status
