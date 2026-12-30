#!/bin/sh
# Copyright 2026, Ian Dumych, idumych@gmail.com.
# SPDX-License-Identifier: MIT
#
# Tests growing BFS on the build host with bfs_shell: fills a volume, grows
# it, fills the new space, and checks the file system and every file's
# contents after a remount; shrinking and growing past what the journal
# allows must be refused. Needs about 3 GB of free disk space.
#
# usage: grow_test.sh <bfs_shell> [<directory>]   (BS=1024|2048|4096 block size)
# It works in, and then removes, <directory>/bfs_grow_test (default: $TMPDIR).
set -u
SH=${1:?usage: $0 <bfs_shell> [<directory>]}
W=${2:-${TMPDIR:-/tmp}}/bfs_grow_test
BS=${BS:-2048}
rm -rf "$W"; mkdir -p "$W/data1" "$W/data2" "$W/out"
fails=0
run() { printf '%s\n' "$@" quit | "$SH" "$W/img" 2>&1; }
check() { # checkfs output must report no errors
	o=$(run "checkfs")
	echo "$o" | grep -E "blocks not allocated|already set|could be freed|nodes checked" | tr -s ' \t' ' ' | tr '\n' ';'
	echo
	echo "$o" | grep -qE "[1-9][0-9]* blocks not allocated|[1-9][0-9]* blocks already set|[1-9][0-9]* blocks could be freed|rror" \
		&& { echo "FAIL: checkfs reports problems"; fails=$((fails+1)); }
}
expect() { # expect <what> <pattern> <output>
	if echo "$3" | grep -q "$2"; then echo "ok: $1"; else echo "FAIL: $1"; echo "$3" | tail -3; fails=$((fails+1)); fi
}
info() { run "info" | grep -iE "blocks|size" | head -4 | tr -s ' \t' ' ' | tr '\n' ';'; echo; }

# data: big random files and a tree of small ones
for i in 1 2 3; do head -c 150M /dev/urandom > "$W/data1/big$i"; done
mkdir -p "$W/data1/tree"; for i in $(seq 1 400); do head -c $((i * 97)) /dev/urandom > "$W/data1/tree/f$i"; done
for i in 1 2 3 4 5 6 7 8 9 10 11 12; do head -c 200M /dev/urandom > "$W/data2/big$i"; done

truncate -s 1G "$W/img"
"$SH" --initialize "$W/img" Grow "block_size $BS" >/dev/null 2>&1 || { echo "FAIL: initialize"; exit 1; }
run "cp -r :$W/data1 /myfs/" "sync" >/dev/null
echo "== 1 GiB, filled:"; info; check

echo "== shrinking must be refused"
expect "shrink refused" "Resizing failed" "$(run "resizefs 536870912")"

echo "== grow by 1 MiB (within the bitmap's spare bits)"
truncate -s $((1024 * 1048576 + 1048576)) "$W/img"
expect "small grow" "successfully" "$(run "resizefs $((1024 * 1048576 + 1048576))")"
check

echo "== grow to 4 GiB (bitmap takes journal blocks)"
truncate -s 4G "$W/img"
expect "grow to 4 GiB" "successfully" "$(run "resizefs 4294967296")"
info; check

echo "== fill the new space (2.4 GB more), remount, check"
run "cp -r :$W/data2 /myfs/" "sync" >/dev/null
info; check

echo "== contents after remount"
run "cp -r /myfs/data1 :$W/out/" "cp -r /myfs/data2 :$W/out/" >/dev/null
for d in data1 data2; do
	if (cd "$W/$d" && find . -type f -exec md5sum {} + | sort -k2) > "$W/a.md5" \
		&& (cd "$W/out/$d" && find . -type f -exec md5sum {} + | sort -k2) > "$W/b.md5" \
		&& cmp -s "$W/a.md5" "$W/b.md5"; then
		echo "ok: $d identical ($(wc -l < "$W/a.md5") files)"
	else echo "FAIL: $d differs"; fails=$((fails+1)); fi
done

echo "== grow past the limit must be refused"
truncate -s 2T "$W/img"
expect "too far refused" "Resizing failed" "$(run "resizefs 2199023255552")"
check

echo "== result: $fails failure(s)"
rm -rf "$W"
exit $fails
