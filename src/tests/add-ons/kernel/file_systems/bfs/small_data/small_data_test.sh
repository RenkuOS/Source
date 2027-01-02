#!/bin/sh
# Copyright 2026, the RenkuOS authors.
# SPDX-License-Identifier: MIT
#
# Damages the small_data section of inodes, and checks on the build host with
# bfs_shell that BFS refuses to mount a volume whose root directory has an item
# that ends beyond the inode, and that checkfs restores a file name that is not
# terminated. It also checks that the byte after the data of the last item may be
# missing, as BeOS leaves it out if the item fills the inode. Without
# AddressSanitizer, accesses beyond the inode may go unnoticed.
#
# usage: small_data_test.sh <bfs_shell> [<directory>]
# It works in, and then removes, a new directory in <directory> (default:
# $TMPDIR).
set -u
SH=${1:?usage: $0 <bfs_shell> [<directory>]}
W=$(mktemp -d "${2:-${TMPDIR:-/tmp}}/bfs_small_data_test.XXXXXX") || exit 1
trap 'rm -rf "$W"' EXIT
BS=1024			# block and inode size
ITEM=232		# sizeof(bfs_inode), where the first small_data item is
fails=0
die() { echo "FAIL: $1"; exit 1; }
number() { # number <offset> <size>: a little endian number of the image
	od -An -v -tu1 -j "$1" -N "$2" "$W/good" | tr -s ' \n' '\n\n' \
		| awk 'NF { value += $1 * 256 ^ n++ } END { printf "%d", value }'
}
restore() { # starts over with an intact image
	cp "$W/good" "$W/img" || die "cp"
}
poke() { # poke <offset>: writes stdin there
	dd of="$W/img" bs=1 seek="$1" conv=notrunc 2>/dev/null
}
shell() { # shell <command>...: runs the commands, with the output in $W/out
	{ printf '%s\n' "$@"; echo quit; } | "$SH" "$W/img" >"$W/out" 2>&1
}
check() { # check <what> <command>...: whether the command succeeds
	what=$1; shift
	if "$@"; then echo "ok: $what"
	else echo "FAIL: $what"; sed 's/^/	/' "$W/out"; fails=$((fails+1)); fi
}
has() { grep -Eq -- "$1" "$W/out"; }
hasnot() { ! has "$1"; }

dd if=/dev/zero of="$W/good" bs=1048576 count=4 2>/dev/null || die "dd"
"$SH" --initialize "$W/good" Small "block_size $BS" >/dev/null 2>&1 \
	|| die "initialize"
restore
shell "mkdir /myfs/victim"
cp "$W/img" "$W/good" || die "cp"

# disk_super_block is at 512; ag_shift, and root_dir
shift=$(number $((512 + 76)) 4)
group=$(number $((512 + 116)) 4)
start=$(number $((512 + 120)) 2)
root=$((((group << shift) + start) * BS))
[ "$(number $root 4)" = $((0x3bbe0ad9)) ] \
	&& [ "$(number $((root + ITEM + 4)) 2)" != 0 ] \
	|| die "no root directory with a small_data item found"

# The inode of "victim" has its name in the first item, 12 bytes into it. The
# last match is the inode, others are in the log.
victim=$(od -An -v -tx1 "$W/good" | awk '
	NR % 64 == 16 && $5 $6 $7 $8 $9 $10 $11 == "76696374696d00" {
		block = int(NR / 64)
	}
	END { print block + 0 }')
victim=$((victim * BS))
[ $victim != 0 ] && [ "$(number $victim 4)" = $((0x3bbe0ad9)) ] \
	&& [ "$(number $((victim + ITEM + 6)) 2)" = 6 ] \
	|| die "inode of the directory not found"

shell "ls /myfs" "checkfs -c"
check "intact volume can be mounted" has 'bfs: mounted'
check "intact volume has no errors" hasnot "could not be opened|don't match"

# The first item claims to have 65535 bytes of data.
printf '\377\377' | poke $((root + ITEM + 6)) || die "dd"
shell "ls /myfs"
check "item of the root directory that ends beyond the inode is refused" \
	has 'could not create root node'

# checkfs restores a name that is not terminated, rather than removing the file.
repaired() { # repaired <what>
	shell "checkfs"
	check "$1: is noticed" has "names don't match"
	check "$1: the inode can be opened" hasnot "could not be opened"
	shell "ls /myfs" "checkfs -c"
	check "$1: the directory still exists" has ' victim$'
	check "$1: the name is restored" \
		hasnot "could not be opened|don't match"
}

restore
printf X | poke $((victim + ITEM + 12 + 6)) || die "dd"
repaired "name without null byte"

# a name up to the end of the inode
restore
size=$((BS - ITEM - 13))
{
	printf 'RTSC\001\000'
	printf "\\$(printf %03o $((size % 256)))\\$(printf %03o $((size / 256)))"
	printf '\023\000\000'
	head -c $((size + 2)) /dev/zero | tr '\000' A
} | poke $((victim + ITEM)) || die "dd"
repaired "name up to the end of the inode"

# the same, but without room for a null byte
restore
size=$((size + 1))
{
	printf 'RTSC\001\000'
	printf "\\$(printf %03o $((size % 256)))\\$(printf %03o $((size / 256)))"
	printf '\023\000\000'
	head -c $((size + 1)) /dev/zero | tr '\000' A
} | poke $((victim + ITEM)) || die "dd"
repaired "name that fills the inode"

# An item takes 11 bytes, its name, and its data. The inode is full if the last
# one ends without the null byte after its data.
ROOM=$((BS - ITEM))
item() { # item <name> <data size> [<data>]: the data is filled with "x"
	printf 'RTSC'
	printf "\\$(printf %03o ${#1})\\000"
	printf "\\$(printf %03o $(($2 % 256)))\\$(printf %03o $(($2 / 256)))"
	printf '%s\000\000\000%s' "$1" "${3-}"
	left=$(($2 - $(printf %s "${3-}" | wc -c)))
	[ $left -le 0 ] || head -c $left /dev/zero | tr '\000' x
}
null() { printf '\000'; }
NAME=$(printf '\023')
fill() { # fill: replaces the items of the directory with stdin
	{ cat; head -c $ROOM /dev/zero; } | head -c $ROOM \
		| poke $((victim + ITEM)) || die "dd"
}
renamed() { # renamed <what> <length>: renames it to a name of that length
	new=$(head -c "$2" /dev/zero | tr '\000' n)
	shell "mv /myfs/victim /myfs/$new" "ls /myfs" "checkfs -c"
	check "$1: can be renamed" has " $new\$"
	check "$1: has no errors after that" \
		hasnot "could not be opened|don't match|differ"
}

last=$((ROOM - 19 - 12))
restore
{ item "$NAME" 6 victim; null; item a $last; } | fill || exit 1
shell "checkfs" "ls /myfs" "listattr /myfs/victim"
check "attribute that fills the inode is accepted" \
	hasnot "could not be opened|don't match"
check "attribute that fills the inode survives checkfs" has " $last +\"?a"
# A query with a pattern must not read on after the last byte of the inode. The
# second query must always find the file, so that a failure is noticed.
found() { # found <pattern> <count>: 2 if it matches the attribute, 1 if not
	shell "query name==\"victim\"&&a==\"$1\"" 'query name=="victim"'
	matches=$(grep -c '/victim$' "$W/out")
	hasnot 'Error:|AddressSanitizer' && [ "$matches" = "$2" ]
}
for pattern in 'x*x' 'x*x?'; do
	check "attribute that fills the inode is found by $pattern" \
		found "$pattern" 2
done
for pattern in '*[!x]' '*[!x]*'; do
	check "nothing behind an attribute that fills the inode matches $pattern" \
		found "$pattern" 1
done
renamed "attribute that fills the inode" 7

restore
{ item "$NAME" 6 victim; null; item a $((last + 1)); } | fill || exit 1
shell "checkfs -c"
check "attribute that ends beyond the inode is refused" \
	has "could not be opened"

# The new name takes just as much as is freed by moving out one attribute, or
# one byte less or more.
for length in 160 161 162; do
	restore
	{
		item "$NAME" 6 victim; null
		for name in aaaa bbbb cccc dddd; do item $name 139; null; done
		item eeee $((ROOM - 19 - 4 * 155 - 15))
	} | fill || exit 1
	renamed "full inode, and a name of $length bytes" $length
done

# the name itself fills the inode
restore
{ item a $last; null; item "$NAME" 6 victim; } | fill || exit 1
repaired "right name that fills the inode"

echo "== result: $fails failure(s)"
exit $((fails != 0))
