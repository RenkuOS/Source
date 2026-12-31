#!/bin/sh
# Copyright 2026, the RenkuOS authors.
# SPDX-License-Identifier: MIT
#
# Checks on the build host with bfs_shell that BFS leaves a volume as it is, and
# cleans up, when it refuses it because of a damaged root directory, also when
# the block bitmap needs a repair. A volume with a log that is too small to
# write to must be mounted read-only.
#
# usage: failed_mount_test.sh <bfs_shell> [<directory>]
# It works in, and then removes, a new directory in <directory> (default:
# $TMPDIR).
set -u
SH=${1:?usage: $0 <bfs_shell> [<directory>]}
W=$(mktemp -d "${2:-${TMPDIR:-/tmp}}/bfs_failed_mount_test.XXXXXX") || exit 1
trap 'rm -rf "$W"' EXIT
BS=1024			# block and inode size
fails=0
die() { echo "FAIL: $1"; exit 1; }
number() { # number <offset> <size>: a little endian number of the image
	od -An -v -tu1 -j "$1" -N "$2" "$W/img" | tr -s ' \n' '\n\n' \
		| awk 'NF { value += $1 * 256 ^ n++ } END { printf "%d", value }'
}
poke() { # poke <offset>: writes stdin there
	dd of="$W/img" bs=1 seek="$1" conv=notrunc 2>/dev/null || die "dd"
}
shell() { # shell <command>...: runs the commands, with the output in $W/out
	{ printf '%s\n' "$@"; echo quit; } | "$SH" "$W/img" >"$W/out" 2>&1
	status=$?
	[ $status -le 128 ] && ! grep -q 'FreeBlock' "$W/out" && return
	echo "FAIL: bfs_shell crashed"; fails=$((fails+1))
}
check() { # check <what> <pattern>: whether the output has the pattern
	if grep -Eq -- "$2" "$W/out"; then echo "ok: $1"
	else echo "FAIL: $1"; sed 's/^/	/' "$W/out"; fails=$((fails+1)); fi
}
checknot() { # checknot <what> <pattern>: whether the output lacks the pattern
	if ! grep -Eq -- "$2" "$W/out"; then echo "ok: $1"
	else echo "FAIL: $1"; sed 's/^/	/' "$W/out"; fails=$((fails+1)); fi
}

unchanged() { # unchanged <what>: whether the image is the same as $W/before
	if cmp -s "$W/before" "$W/img"; then echo "ok: $1"
	else echo "FAIL: $1"; fails=$((fails+1)); fi
}

dd if=/dev/zero of="$W/img" bs=1048576 count=4 2>/dev/null || die "dd"
"$SH" --initialize "$W/img" Failed "block_size $BS" >/dev/null 2>&1 \
	|| die "initialize"

# disk_super_block is at 512; ag_shift, and root_dir
shift=$(number $((512 + 76)) 4)
group=$(number $((512 + 116)) 4)
start=$(number $((512 + 120)) 2)
root=$((((group << shift) + start) * BS))
[ "$(number $root 4)" = $((0x3bbe0ad9)) ] || die "root directory not found"
cp "$W/img" "$W/good" || die "cp"

# no inode magic
head -c 4 /dev/zero | poke $root
cp "$W/img" "$W/before" || die "cp"
shell "ls /myfs"
check "damaged root directory is refused" 'could not create root node'
unchanged "refused volume is unchanged"

# The start of the block bitmap says that the bitmap and the log are free.
head -c 64 /dev/zero | poke $BS
cp "$W/img" "$W/before" || die "cp"
shell "ls /myfs"
check "damaged root directory and bitmap are refused" \
	'could not create root node'
unchanged "refused volume with a damaged bitmap is unchanged"

# with the magic back, the volume is fine
printf '\331\012\276\073' | poke $root
shell "ls /myfs"
check "volume with a good root directory can be mounted" 'bfs: mounted'
check "its block bitmap is repaired" 'log area was not reserved'
shell "ls /myfs"
checknot "the bitmap repair is on the disk" 'log area was not reserved'

# Only some of the reserved blocks are marked free, in two places: these, and
# no others, must be counted as used again. (Mounting an intact volume can
# change the number of used blocks, too, so compare with that.)
cp "$W/good" "$W/img" || die "cp"
shell "ls /myfs"
used=$(number $((512 + 56)) 8)
cp "$W/good" "$W/img" || die "cp"
printf '\017' | poke $((BS + 1))
printf '\000\000' | poke $((BS + 4))
shell "ls /myfs"
check "partly damaged block bitmap is repaired" 'log area was not reserved'
[ "$(number $((512 + 56)) 8)" = "$used" ] \
	&& echo "ok: the number of used blocks is right" \
	|| { echo "FAIL: the number of used blocks is wrong"; fails=$((fails+1)); }
shell "checkfs"
check "checkfs finds nothing to repair" '[^0-9]0 blocks not allocated'
checknot "checkfs finds no blocks to free" '[1-9][0-9]* blocks could be freed'

# An entry whose inode has another name, which checkfs repairs. The name is in
# the first small_data of the inode, after its type and sizes, and a 0x13.
cp "$W/good" "$W/img" || die "cp"
shell "mkdir /myfs/directory"
inode=
for offset in $(LC_ALL=C grep -abo directory "$W/img" | cut -d: -f1); do
	block=$((offset / BS))
	# (the log has a copy of the inode, with the inode_num of the original)
	[ "$(number $((block * BS)) 4)" = $((0x3bbe0ad9)) ] \
		&& [ "$(number $((offset - 4)) 4)" = $((0x13)) ] \
		&& [ $((($(number $((block * BS + 4)) 4) << shift) \
			+ $(number $((block * BS + 8)) 2))) = $block ] && inode=$offset
done
[ -n "$inode" ] || die "inode not found"
printf D | poke "$inode"
cp "$W/img" "$W/good"

# logs (log_blocks.length), empty, or with log_start 0, and log_end 7
for log in "2 0" "9 0" "9 7" "10 0"; do
	length=${log% *}
	cp "$W/good" "$W/img" || die "cp"
	{ printf "\\$(printf %03o $length)\\000"; head -c 8 /dev/zero
		printf "\\00${log#* }"; head -c 7 /dev/zero; } | poke $((512 + 94))
	head -c 64 /dev/zero | poke $BS
	cp "$W/img" "$W/before" || die "cp"
	shell "mkdir /myfs/new" "checkfs" "ls /myfs"
	echo "log of $length blocks, ending at ${log#* }:"
	check "volume can be mounted" 'bfs: mounted'
	check "checkfs finds the other name" 'names? .*match|Names differ'
	if [ $length -lt 10 ]; then
		check "it is read-only" 'make directory.*Read-only file system'
		unchanged "it is unchanged"
	else
		shell "checkfs -c" "ls /myfs"
		check "it can be written to" ' new$'
		checknot "checkfs repaired the name" 'Names differ'
	fi
done

echo "== result: $fails failure(s)"
exit $((fails != 0))
