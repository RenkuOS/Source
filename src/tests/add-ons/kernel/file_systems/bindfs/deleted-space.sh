#!/bin/sh
# SPDX-License-Identifier: MIT
#
# Quick regression test: a source file deleted while a bindfs mount exists
# must release its blocks immediately.
#
# Usage: sh deleted-space.sh [source-directory] [bindfs-mountpoint] [MiB]

set -e

source=${1:-/data/src}
mountpoint=${2:-/bmnt}
size=${3:-200}

free_blocks()
{
	df "$source" | sed -n 's/^ *Free Blocks:.*(\([0-9]*\) blocks).*/\1/p'
}

mkdir -p "$source/keep" "$mountpoint"

before=$(free_blocks)
mount -t bindfs -p "source=$source" "$mountpoint"

dd if=/dev/zero of="$source/keep/f" bs=1M count="$size"
sync
stat "$mountpoint/keep/f" >/dev/null
rm "$source/keep/f"
sync

after=$(free_blocks)
unmount "$mountpoint"

echo "bindfs deleted-space: free blocks before=$before after=$after"

if [ -z "$before" ] || [ -z "$after" ]; then
	echo "FAIL: could not determine free block count"
	exit 1
fi

# Allow for minor metadata churn; the bug retains the whole file.
if [ $((before - after)) -gt 1024 ]; then
	echo "FAIL: deleted file's blocks are still allocated while bindfs is mounted"
	exit 1
fi

echo "PASS"
