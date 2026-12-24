#!/bin/sh
# SPDX-License-Identifier: MIT
# Copyright 2026 R5 Operating System Contributors
# Modifications Copyright 2026 Akakor
#
# Ported-from: https://github.com/r5-operating-system/r5os, commit d3bf0a1c9ea8,
#	distro/pdfium/{pins,fetch-pdfium,build-pdfium,pack-pdfium}.sh
# Ported-from-license: MIT
#
# Builds pdfium_devel, a package with PDFium as a static library and its public
# headers, for the PDF translator. See README.md.
#
# usage: build-pdfium.sh <generated dir> <cross tools prefix> <work dir>

set -e

if [ $# -ne 3 ]; then
	echo "usage: $0 <generated dir> <cross tools prefix> <work dir>" >&2
	exit 1
fi
here=$(cd "$(dirname "$0")" && pwd)
generated=$(cd "$1" && pwd)
crossPrefix=$2
mkdir -p "$3"
work=$(cd "$3" && pwd)

# A commit hash covers the content, so it is the integrity check. The
# revisions of the dependencies are the ones that PDFium's DEPS names.
version=8206.0
revision=2
pdfiumCommit=9469fd74d12d2ed03cbbf600962d95cb032bf7b9
chromium=https://chromium.googlesource.com

src=$work/pdfium
out=$work/out
stage=$work/package


# fetch <dir> <url> <commit>
fetch()
{
	if [ "$(git -C "$1" rev-parse HEAD 2>/dev/null)" = "$3" ] \
		&& [ -d "$1/.git" ]; then
		return
	fi
	mkdir -p "$1"
	git -C "$1" init -q
	git -C "$1" fetch -q --depth 1 "$2" "$3"
	git -C "$1" -c advice.detachedHead=false checkout -q FETCH_HEAD
	echo "fetched $1 at $3"
}


# fetch_dep <dir in the PDFium tree> <url> <commit>
fetch_dep()
{
	grep -q "$3" "$src/DEPS" || { echo "DEPS does not name $3" >&2; exit 1; }
	fetch "$src/$1" "$2" "$3"
}


# header_dir <package>: the headers of a package that jam has extracted
header_dir()
{
	for dir in "$generated"/build_packages/$1-[0-9]*/develop/headers; do
		if [ -d "$dir" ]; then
			echo "$dir"
			return
		fi
	done
	echo "$1: no headers in $generated/build_packages" >&2
	exit 1
}


freetype=$(header_dir freetype)
icu=$(header_dir icu74)
png=$(header_dir libpng16)
jpeg=$(header_dir libjpeg_turbo)
zlib=$(header_dir zlib)

fetch "$src" https://pdfium.googlesource.com/pdfium $pdfiumCommit
fetch_dep build $chromium/chromium/src/build.git \
	25b83e4e27227b1121cf83fd1cd89a7c81a59afd
fetch_dep buildtools $chromium/chromium/src/buildtools.git \
	d0d4c192e3c718016b3a0c5d44ccec632bccfe96
fetch_dep third_party/abseil-cpp \
	$chromium/chromium/src/third_party/abseil-cpp.git \
	56722f9eb6f40fb1a140caffd36e8f1f61b57aaf
fetch_dep third_party/highway/src \
	$chromium/external/github.com/google/highway.git \
	2607d3b5b0113992fe84d3848859eae13b3b52c1
fetch_dep third_party/libyuv $chromium/libyuv/libyuv.git \
	1e2e3a35993609da1d89ac170b907719d555f4b3
fetch_dep third_party/fast_float/src \
	$chromium/external/github.com/fastfloat/fast_float.git \
	42f254836ee416ffcf2f4e6576260003ac33d48c
fetch_dep third_party/dragonbox/src \
	$chromium/external/github.com/jk-jeon/dragonbox.git \
	beeeef91cf6fef89a4d4ba5e95d47ca64ccb3a44
fetch_dep third_party/harfbuzz/src \
	$chromium/external/github.com/harfbuzz/harfbuzz.git \
	c8f3caa93552614c7f2dac71d506671fbe07dacf

# GN is a tool for the host, built from source. It reads its version from the
# history, which a shallow clone does not have.
gnCommit=98f6dd2be85d0eba8f31ee3ad1def5402383cff3
grep -q "git_revision:$gnCommit" "$src/DEPS"
fetch "$work/gn" https://gn.googlesource.com/gn $gnCommit
if [ ! -x "$work/gn/out/gn" ]; then
	(
		cd "$work/gn"
		CC=gcc CXX=g++ AR=ar python3 build/gen.py --no-last-commit-position \
			--allow-warnings
		cat > out/last_commit_position.h <<-EOF
			#define LAST_COMMIT_POSITION_NUM 0
			#define LAST_COMMIT_POSITION "0"
		EOF
		ninja -C out gn
	)
fi

# What RenkuOS adds to PDFium's build
put()
{
	mkdir -p "$(dirname "$src/$2")"
	cp "$here/gn/$1" "$src/$2"
}
put toolchain.gn build/toolchain/renkuos/BUILD.gn
put icu.gn third_party/icu/BUILD.gn
put libjpeg_turbo.gn third_party/libjpeg_turbo/BUILD.gn
put gclient_args.gni build/config/gclient_args.gni

# Only PDFium's tests use these, but GN must find them.
mkdir -p "$src/third_party/test_fonts" "$src/third_party/simdutf"
echo 'group("test_fonts") { }' > "$src/third_party/test_fonts/BUILD.gn"
echo 'group("simdutf") { }' > "$src/third_party/simdutf/BUILD.gn"

# apply_patch <dir> <patch>, unless an earlier run did
apply_patch()
{
	if ! git -C "$1" apply --reverse --check "$here/patches/$2" 2>/dev/null; then
		git -C "$1" apply "$here/patches/$2"
	fi
}
apply_patch "$src" pdfium-allocator-compare-const.patch
apply_patch "$src" pdfium-export-static.patch
apply_patch "$src/build" build-gcc13-c2x.patch
apply_patch "$src/build" build-haiku-is-linux.patch
apply_patch "$src/third_party/abseil-cpp" abseil-haiku-gettid.patch

# GN asks pkg-config for FreeType, and only for that.
cat > "$work/pkg-config" <<EOF
#!/bin/sh
case "\$*" in
	*--cflags*freetype2*) echo "-I$freetype/freetype2 -lfreetype" ;;
	*) echo ;;
esac
EOF
chmod +x "$work/pkg-config"

arguments="
	target_os=\"linux\" target_cpu=\"x64\"
	custom_toolchain=\"//build/toolchain/renkuos:x64\"
	host_toolchain=\"//build/toolchain/renkuos:x64\"
	cross_prefix=\"$crossPrefix\"
	icu_headers=\"$icu\"
	pkg_config=\"$work/pkg-config\"
	is_clang=false is_debug=false is_component_build=false
	symbol_level=0 treat_warnings_as_errors=false
	use_sysroot=false use_custom_libcxx=false use_remoteexec=false
	use_glib=false use_gio=false use_ozone=false
	pdf_is_standalone=true pdf_is_complete_lib=true
	pdf_enable_v8=false pdf_enable_xfa=false pdf_use_skia=false
	pdf_use_partition_alloc=false pdf_enable_fontations=false
	pdf_enable_rust_bmp=false pdf_enable_rust_jpeg=false
	pdf_enable_rust_png=false pdf_enable_brotli=false
	pdf_bundle_freetype=false use_system_freetype=true
	use_system_zlib=true use_system_libpng=true use_system_libjpeg=true
	use_system_lcms2=false use_system_libopenjpeg2=false"
export CPATH="$png:$jpeg:$zlib"
# GN does not accept tabs, so the arguments go through echo
"$work/gn/out/gn" gen "$out" --root="$src" --root-target=//:pdfium \
	--script-executable=python3 --args="$(echo $arguments)"
ninja -C "$out" pdfium

rm -rf "$stage"
mkdir -p "$stage/develop/lib" "$stage/develop/headers/pdfium" \
	"$stage/data/licenses" "$stage/documentation/packages/pdfium"
cp "$out/obj/libpdfium.a" "$stage/develop/lib/"
cp "$src"/public/*.h "$stage/develop/headers/pdfium/"

# the license texts of everything in libpdfium.a
docs=$stage/documentation/packages/pdfium
third=$src/third_party
cp "$src/LICENSE" "$docs/LICENSE.pdfium"
cp "$third/agg23/copying" "$docs/LICENSE.agg23"
cp "$third/lcms/src/LICENSE" "$docs/LICENSE.lcms2"
cp "$third/libopenjpeg/src/LICENSE" "$docs/LICENSE.openjpeg"
cp "$third/abseil-cpp/LICENSE" "$docs/LICENSE.abseil"
cp "$third/highway/src/LICENSE" "$docs/LICENSE.highway"
cp "$third/libyuv/LICENSE" "$docs/LICENSE.libyuv"
cp "$third/libyuv/PATENTS" "$docs/PATENTS.libyuv"
cp "$third/fast_float/src/LICENSE-MIT" "$docs/LICENSE.fast_float"
cp "$third/dragonbox/src/LICENSE-Boost" "$docs/LICENSE.dragonbox"
cp "$third/harfbuzz/src/COPYING" "$docs/LICENSE.harfbuzz"
cp "$third/dragonbox/src/LICENSE-Boost" "$stage/data/licenses/Boost v1.0"
cp "$third/agg23/copying" "$stage/data/licenses/AGG 2.3"

cat > "$stage/.PackageInfo" <<EOF
name			pdfium_devel
version			$version-$revision
architecture	x86_64
summary			"PDF library, for the PDF translator (development files)"
description		"PDFium, commit $pdfiumCommit, as a static library, without
JavaScript and XFA. Built by 3rdparty/pdfium of the RenkuOS source."
packager		"The RenkuOS project"
vendor			"RenkuOS"
licenses {
	"BSD (3-clause)"
	"BSD (2-clause)"
	"MIT"
	"Apache v2"
	"Boost v1.0"
	"AGG 2.3"
}
copyrights {
	"2014 The PDFium Authors"
	"2002-2005 Maxim Shemanarev"
	"2023 Marti Maria Saguer"
	"2002-2014 Universite catholique de Louvain (UCL), Belgium, and the other OpenJPEG authors"
	"2017 The Abseil Authors"
	"2020 Google LLC (Highway)"
	"2011 The LibYuv Project Authors"
	"2021 The fast_float authors"
	"2020-2025 Junekey Jeon"
	"2010-2022 Google, Inc. and the other HarfBuzz authors"
}
provides {
	pdfium_devel = $version
	devel:libpdfium = $version
}
requires {
	haiku
}
EOF

package=$work/pdfium_devel-$version-$revision-x86_64.hpkg
rm -f "$package"
"$generated/objects/linux/x86_64/release/tools/package/package" create \
	-C "$stage" "$package"
# The library is the same in every build of the same source, the package is not.
sha256sum "$package" "$stage/develop/lib/libpdfium.a"
