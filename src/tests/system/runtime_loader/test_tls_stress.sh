#!/bin/sh
# SPDX-License-Identifier: MIT
# Builds tls_stress_module.c and tls_stress_test.c and runs the test. On
# arm64 it does so twice: gcc's default there is the traditional TLS dialect
# (__tls_get_addr()), and -mtls-dialect=desc uses runtime_loader's TLS
# descriptor resolver instead.
set -eu

source_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
build_dir=${1:?usage: test_tls_stress.sh build-directory}
mkdir -p "$build_dir"
cd "$build_dir"

dialects=default
[ "$(uname -m)" = arm64 ] && dialects="default desc"

gcc -O2 -Wall -Wextra "$source_dir/tls_stress_test.c" -o tls_stress_test
for dialect in $dialects; do
	flags=
	[ $dialect = desc ] && flags=-mtls-dialect=desc
	gcc -O2 -Wall -Wextra -fPIC -shared $flags \
		"$source_dir/tls_stress_module.c" -o tls_stress_module_$dialect.so
	echo "TLS dialect: $dialect"
	./tls_stress_test ./tls_stress_module_$dialect.so
done
