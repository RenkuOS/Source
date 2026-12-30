#!/bin/sh
# SPDX-License-Identifier: MIT
# Builds two copies of gnu_hash_lookup_module.c, one with only a GNU hash
# table and one with only a SysV hash table, and runs gnu_hash_lookup_test on
# them. Then sweeps the system libraries: every exported symbol of every
# loaded image must be found at its .dynsym address.
set -eu

source_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
build_dir=${1:?usage: test_gnu_hash_lookup.sh build-directory}
mkdir -p "$build_dir"
cd "$build_dir"

for style in gnu sysv; do
	gcc -O2 -Wall -Wextra -fPIC -shared -Wl,--hash-style=$style \
		-Wl,--version-script="$source_dir/gnu_hash_lookup_module.map" \
		-Wl,-soname=libgh_$style.so \
		"$source_dir/gnu_hash_lookup_module.c" -o libgh_$style.so
done
hash_tables()
{
	readelf -d "$1" | grep -o -e '(HASH)' -e '(GNU_HASH)' | tr '\n' ' '
}
if [ "$(hash_tables libgh_gnu.so)" != "(GNU_HASH) " ] \
		|| [ "$(hash_tables libgh_sysv.so)" != "(HASH) " ]; then
	echo "unexpected hash tables: $(hash_tables libgh_gnu.so)/$(hash_tables libgh_sysv.so)"
	exit 1
fi

gcc -O2 -Wall -Wextra "$source_dir/gnu_hash_lookup_test.c" -o gnu_hash_lookup_test \
	-L. -lgh_gnu
default_path=%A/lib:/boot/home/config/non-packaged/lib:/boot/home/config/lib
default_path=$default_path:/boot/system/non-packaged/lib:/boot/system/lib
export LIBRARY_PATH="$PWD:${LIBRARY_PATH:-$default_path}"
./gnu_hash_lookup_test "$PWD/libgh_gnu.so" "$PWD/libgh_sysv.so"
./gnu_hash_lookup_test sweep libbe.so libtracker.so libtranslation.so \
	libmedia.so libnetwork.so libdebug.so
