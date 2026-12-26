#!/bin/bash
#
# Copyright 2026 Akakor. All rights reserved.
# Distributed under the terms of the MIT License.
# SPDX-License-Identifier: MIT
#
# Host test for the f2fs driver: writes to volumes with f2fs_shell, reads them
# back, and lets fsck.f2fs check them. Needs f2fs-tools.
#
#	jam "<build>f2fs_shell"
#	host_test.sh <path to f2fs_shell>

shell=$(realpath "$1") || exit 2
work=$(mktemp -d) && cd "$work" || exit 2
trap 'rm -rf "$work"' EXIT
fail=0

check() {	# name, command...
	local name=$1; shift
	if "$@"; then echo "OK $name"; else echo "FAIL $name"; fail=1; fi
}

run() {	# image; commands on stdin
	"$shell" "$1" > shell.log 2>&1
}

is_clean() {	# image
	fsck.f2fs -f --dry-run "$1" > fsck.log 2>&1 || return 1
	! grep -v "other corrupted bugs *\[Ok" fsck.log \
		| grep -E "Fail|ASSERT|\[FIX\]|corrupted|mismatch"
}

mkdir -p tree/deep/er tree/wide
for size in 0 1 3400 4095 4096 4097 100000 3700000 9000000; do
	head -c $size /dev/urandom > tree/size-$size
done
for i in $(seq 1 500); do
	echo "$i" > "tree/wide/a-file-in-a-wide-directory-$i"
done
echo deep > tree/deep/er/file
echo name > "tree/deep/ünïcödé-日本語"

while read -r name options; do
	image=$name.img
	truncate -s 200M $image
	# shellcheck disable=SC2086
	mkfs.f2fs -q $options $image || { check "$name: mkfs.f2fs" false; continue; }

	run $image <<-END
		cp -r :tree /myfs/tree
		mkdir /myfs/gone
		cp :tree/size-100000 /myfs/gone/file
		mv /myfs/tree/deep /myfs/moved
		ln /myfs/moved/er/file /myfs/hardlink
		ln -s moved/er/file /myfs/symlink
		rm -r /myfs/gone
		sync
	END
	check "$name: fsck.f2fs after writing" is_clean $image

	rm -rf out && mkdir out
	run $image <<-END
		cp -r /myfs/tree :out/tree
		cp -r /myfs/moved :out/tree/deep
		rm -r /myfs/tree
	END
	check "$name: contents" diff -r tree out/tree
	check "$name: fsck.f2fs after deleting" is_clean $image
done <<END
plain
extra -O extra_attr,inode_checksum,sb_checksum,flexible_inline_xattr,inode_crtime
END

exit $fail
