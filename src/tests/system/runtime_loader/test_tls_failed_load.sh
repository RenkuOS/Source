#!/bin/sh
# SPDX-License-Identifier: MIT
set -eu

source_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
build_dir=${1:?usage: test_tls_failed_load.sh build-directory}
mkdir -p "$build_dir"
cd "$build_dir"

module="$source_dir/tls_failed_load_module.c"
gcc -O2 -Wall -Wextra -fPIC -shared "$module" -o libtfl_pre.so
gcc -O2 -Wall -Wextra -fPIC -shared "$module" -o libtfl_good.so
gcc -O2 -Wall -Wextra -fPIC -shared -DTLS_FAILED_LOAD_TOUCH_IN_INIT \
	"$module" -o libtfl_dep.so
gcc -O2 -Wall -Wextra -fPIC -shared -DTLS_FAILED_LOAD_MISSING "$module" \
	-o libtfl_bad.so -L. -ltfl_dep
gcc -O2 -Wall -Wextra "$source_dir/tls_failed_load_test.c" \
	-o tls_failed_load_test
LIBRARY_PATH=.:${LIBRARY_PATH:-%A/lib:/boot/system/lib} ./tls_failed_load_test ./libtfl_pre.so \
	./libtfl_bad.so ./libtfl_good.so
