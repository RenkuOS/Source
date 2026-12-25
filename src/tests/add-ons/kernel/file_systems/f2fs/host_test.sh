#!/bin/bash
#
# Copyright 2026 Akakor. All rights reserved.
# Distributed under the terms of the MIT License.
# SPDX-License-Identifier: MIT
#
# Host test for the f2fs driver: writes to volumes with f2fs_shell, reads them
# back, and lets fsck.f2fs check them. Then it damages volumes, and checks that
# these only give errors. Needs f2fs-tools and python3.
#
#	jam "<build>f2fs_shell"
#	host_test.sh <path to f2fs_shell>

shell=$(realpath "$1") || exit 2
damage=$(dirname "$(realpath "$0")")/damage_image.py
work=$(mktemp -d) && cd "$work" || exit 2
trap 'rm -rf "$work"' EXIT
fail=0

check() {	# name, command...
	local name=$1; shift
	if "$@"; then echo "OK $name"; else echo "FAIL $name"; fail=1; fi
}

run() {	# image; commands on stdin
	timeout 60 "$shell" "$1" > shell.log 2>&1
}

survives() {	# image, expected output; commands on stdin
	run "$1"
	local status=$?
	# 124 is an endless loop, and more a crash
	[ $status -le 1 ] && ! grep -i "panic\|sanitizer" shell.log \
		&& grep -q "$2" shell.log && return 0
	echo "  status $status"
	return 1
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

# how many blocks of a file that begin with <length> times a Q end in zeros,
# and how many do not
tails() {	# image, length
	python3 - "$1" "$2" <<-END
		import sys
		length = int(sys.argv[2])
		clear = dirty = 0
		with open(sys.argv[1], 'rb') as image:
		    while block := image.read(4096):
		        if block[:length] == b'Q' * length:
		            if block[length:] == bytes(4096 - length):
		                clear += 1
		            elif block[length:] != b'Q' * (4096 - length):
		                dirty += 1
		print(clear, dirty)
	END
}

truncate -s 60M full.img && mkfs.f2fs -q full.img
head -c 98304 /dev/zero | tr '\0' Q > tree/letters
run full.img <<-END
	cp :tree/letters /myfs/letters
	sync
	truncate 50000 /myfs/letters
END
check "shrink: fsck.f2fs" is_clean full.img
check "shrink: the rest of the last block" [ "$(tails full.img 848)" = "1 0" ]

run full.img <<-END
	cp :tree/size-3700000 /myfs/whole
	cp :tree/size-100000 /myfs/start
END
for i in $(seq 1 10); do echo "cp :tree/size-9000000 /myfs/filler-$i"; done \
	| run full.img
check "full volume: is full" grep -q "No space left" shell.log
head -c 3700000 /dev/urandom > new
run full.img <<-END
	overwrite new /myfs/whole
	overwrite new /myfs/start
END
check "full volume: overwrite" grep -q "3700000 of 3700000" shell.log
check "full volume: write what fits" grep -q " 102400 of 3700000" shell.log
run full.img <<-END
	cp /myfs/whole :whole
	cp /myfs/start :start
END
check "full volume: contents" cmp new whole
check "full volume: contents of the part" cmp <(head -c 102400 new) start
check "full volume: fsck.f2fs" is_clean full.img

truncate -s 200M base.img && mkfs.f2fs -q base.img
run base.img <<-END
	mkdir /myfs/dir
	mkdir /myfs/dir/sub
	mkdir /myfs/dir/other
	cp :tree/size-9000000 /myfs/dir/big
	cp :tree/size-100000 /myfs/dir/victim
	cp :tree/size-1 /myfs/dir/file
END
check "base for the damaged images" is_clean base.img

while read -r case expected; do
	cp base.img damaged.img
	python3 "$damage" damaged.img "$case" || { check "$case" false; continue; }
	check "damaged: $case" survives damaged.img "$expected" <<-END
		info
		ls /myfs
		ls /myfs/dir
		cp /myfs/dir/big :big
		cp :tree/size-3700000 /myfs/dir/big
		mv /myfs/dir/other /myfs/dir/sub/other
		mv /myfs/dir/file /myfs/dir/victim
		rm /myfs/dir/big
		rm -r /myfs/dir
	END
done <<END
own_node node .* is damaged
other_node node .* is damaged
volume_name F2FS Volume
missing_inode could not read inode
parent_is_file volume name
parent_is_child volume name
root_is_file Mounting FS failed
synced_circle mounting read-only
missing_orphan mounting read-only
block_count no valid checkpoint
END

exit $fail
