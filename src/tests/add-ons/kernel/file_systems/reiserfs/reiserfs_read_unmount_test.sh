#!/bin/sh
# Copyright 2026, Thomas Lindell <tlindell@gmail.com>.
# Distributed under the terms of the MIT License.
# SPDX-License-Identifier: MIT
#
# Mounts a ReiserFS image, reads its files, unmounts it, and does both again.
#
# Reading any file entered the kernel debugger on x86_64 ("SMAP violation",
# the read hook copied into the user buffer with memcpy()), and unmounting
# did in a kernel with assertions ("vnodes.IsEmpty()", the root vnode was
# never put). Both take the system down, so run this where that is
# acceptable.
#
# The image is made on the build host:
#   python3 make_reiserfs_test_image.py reiserfs.img
# Usage: reiserfs_read_unmount_test.sh <image file or device>
# Exit status: 0 pass, 1 fail.

if [ $# -ne 1 ]; then
	echo "usage: $0 <image file or device>" >&2
	exit 1
fi

image=$1
dir=/tmp/reiserfs_test.$$
failures=0

check() {
	# check <what> <expected> <actual>
	if [ "$2" = "$3" ]; then
		echo "PASS: $1"
	else
		echo "FAIL: $1: expected '$2', got '$3'"
		failures=$((failures + 1))
	fi
}

sum() {
	sha256sum < "$1" | cut -d' ' -f1
}

mkdir -p $dir || exit 1
for round in 1 2; do
	mount -t reiserfs -ro "$image" $dir
	check "round $round: mount" 0 $?
	sync

	check "round $round: names in /" "big.bin hello.txt sub" \
		"$(ls $dir | tr '\n' ' ' | sed 's/ $//')"
	# a direct item: the file is in the leaf node
	check "round $round: hello.txt" \
		0d44dc3afe2ae3f15e439fcb1a5c7be32244d908430dfd2f263bdd189f0f6f75 \
		"$(sum $dir/hello.txt)"
	# an indirect item of three blocks
	check "round $round: big.bin" \
		96c3dca16c772bef5b8ef2ae71f2766b3ecc190e6d6ed9c87fc6cf8e74a6453f \
		"$(sum $dir/big.bin)"
	# a read that starts in the first block and ends in the second
	check "round $round: big.bin, 20 bytes from 4090" \
		2c65113486709d334a5d9a3c31b85ab7c8a658660f15453b1948c42367f1e182 \
		"$(dd if=$dir/big.bin bs=1 skip=4090 count=20 2>/dev/null \
			| sha256sum | cut -d' ' -f1)"
	check "round $round: sub/inner.txt" \
		2f46675159a0e835c470adb1981363a544d213f157dc5c1f353175977c2394c4 \
		"$(sum $dir/sub/inner.txt)"
	sync

	unmount $dir
	check "round $round: unmount" 0 $?
	sync
done
rmdir $dir

if [ $failures -ne 0 ]; then
	echo "$failures check(s) failed"
	exit 1
fi
echo "all checks passed"
