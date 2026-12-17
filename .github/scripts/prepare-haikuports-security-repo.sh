#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
#
# Prepare the x86_64 HaikuPorts build-package cache for security updates that
# are available in HaikuPorts' current repository but not yet in the stable
# build-packages snapshot. The snapshot URL is keyed by the checked-in package
# list hash, so a locally changed list has no server-side snapshot. This script
# reconstructs the solver cache from the old snapshot, replaces the affected
# package entries and their explicit dependencies, and stages the exact
# official Haiku Project packages that jam will use. Local x86_64 image builds
# must run it after configure and the <build>package_repo build whenever the
# checked-in pin file changes; the CI workflows already do. Pass the build
# directory as the optional first argument when it is not generated.x86_64.
# Remove it once Haiku's build-packages snapshot is regenerated.
set -euo pipefail

ARCH=x86_64
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
GENERATED="${1:-$ROOT/generated.$ARCH}"
case "$GENERATED" in
	/*) ;;
	*) GENERATED="$ROOT/$GENERATED" ;;
esac
DL="$GENERATED/download"
REPOSITORIES="$GENERATED/objects/haiku/$ARCH/packaging/repositories"
CACHE="$REPOSITORIES/HaikuPorts"
CHECKSUM_FILE="$REPOSITORIES/HaikuPorts-checksum"
PIN="$ROOT/build/jam/repositories/HaikuPorts/$ARCH"
HOST_PLATFORM="$(uname -s | tr '[:upper:]' '[:lower:]')"
HOST_MACHINE="$(uname -m)"
case "$HOST_MACHINE" in
	x86_64|amd64) HOST_ARCH=x86_64 ;;
	i?86) HOST_ARCH=x86 ;;
	aarch64|arm64) HOST_ARCH=arm64 ;;
	*) HOST_ARCH="$HOST_MACHINE" ;;
esac
REPO_TOOL="$GENERATED/objects/$HOST_PLATFORM/$HOST_ARCH/release/tools/package_repo/package_repo"
BASE_SNAPSHOT_SHA256=f8a8dc5f1746b8a0fee3699ffc3d026f397722635f30f4d226f4a34ea47eab83
BASE_REPO_SHA256=cec35f0983fbd07fbd9a77c63e0ebdc526fe490c7e67d72d4b29dcac1296a4b1
BASE_REPO_INFO_SHA256=f3f1c9a8373ed491f29b7caa8deaa9c35beb9d2ce88cc558c00a46d2c0ba0bf1
BASE_REPO_URL="https://eu.hpkg.haiku-os.org/haikuports/master/build-packages/$BASE_SNAPSHOT_SHA256/repo"
CURRENT_PACKAGES_URL="https://eu.hpkg.haiku-os.org/haikuports/master/x86_64/current/packages"

packages=(
	ca_root_certificates-2026_10_20-1-any.hpkg
	lz4-1.9.4-2-x86_64.hpkg
	lz4_devel-1.9.4-2-x86_64.hpkg
	libedit-20260512_3.1-1-x86_64.hpkg
	libedit_devel-20260512_3.1-1-x86_64.hpkg
	openssh-10.6p2-2-x86_64.hpkg
	openssl3-3.5.10-1-x86_64.hpkg
	openssl3_devel-3.5.10-1-x86_64.hpkg
	zstd-1.5.7-1-x86_64.hpkg
	zstd_bin-1.5.7-1-x86_64.hpkg
	zstd_devel-1.5.7-1-x86_64.hpkg
	xz_utils-5.8.5-1-x86_64.hpkg
	xz_utils_devel-5.8.5-1-x86_64.hpkg
	openssl3_source-3.5.10-1-source.hpkg
	lz4_source-1.9.4-2-source.hpkg
	openssh_source-10.6p2-2-source.hpkg
	libedit_source-20260512_3.1-1-source.hpkg
	zstd_source-1.5.7-1-source.hpkg
	xz_utils_source-5.8.5-1-source.hpkg
)
sha256s=(
	2b0d001ccc8af1be383343e51d66c5ee22ee87d7aef5621f1400903f2836e0aa
	505682c0584144a7086c7ec4177aba06a6e9c11e22fc22958247e04e78a23b31
	f318f490b310e9ac3e21692f66c3ee7c3b02dacf3c139fae16aede9aa1b5c08e
	28223979fe346853aee30f79d97061cb2337e89dbe208ec96575053cb5618c85
	05a4f0bcbfb7954d84491d963b06cda26bac8ec119cdfb4cc4a2c519627333da
	c79b4ae84038e7ccdae811a5125a97c8c64602110fb9d539825fe6fa1e3e18a1
	af8efda874888f60c889467733e4b09c543f09a62e6b984914f506cb96a9530d
	ac760f85ac421603ca10575f0ca7a1225e946a2e8d5b5413addbf667a32edbb5
	f20c71bce2961502d021e2ae5b95c994d343346b5b89bdc6eb6da0ed1df032ea
	ffb0c6a40f0dafdfb1505062db6c5d77abcfc2e87917003f8f12a469d3b7a70d
	e3c76f26b7e97333c50af470deb61b2e14eaf6032dd63b547c4f3c672fc86782
	22e4e5ed08ca510e0f4f3a364c0544abb4ba9ca9375fe70d28983397939be872
	cbf3efa92f7e3da1b5b8139bf0475f18aa34bbba460069aafcaf8e5a1c509c48
	45dd8c003424ecbb3efd4e096b84d6986d7532bf0dfa1a16d1d53a16ae9fa1d3
	1050d174ff0d36381da2a4446411d1469b47e9723a6ce8f3526d32cc37dd80b2
	dd2ec7c174ec0ad847f9c5e0b66c550305ff6b29b82d7cbc9308ff3e70ee513c
	d9bee4c15320a70f1b9a270047650edce5de52927a94d3440e144b6da844f159
	1218011b29cf1bbc238b8d08244bd14115f16d724a470723de41aa512ab029e1
	2c9d2e7a59a3b3383de62804f4b80344732755b8d6c28d03fd81a8b78ee376d3
)

replacement_pins=(
	ca_root_certificates-2026_10_20-1
	lz4-1.9.4-2
	lz4_devel-1.9.4-2
	libedit-20260512_3.1-1
	libedit_devel-20260512_3.1-1
	openssh-10.6p2-2
	openssl3-3.5.10-1
	openssl3_devel-3.5.10-1
	xz_utils-5.8.5-1
	xz_utils_devel-5.8.5-1
	zstd-1.5.7-1
	zstd_bin-1.5.7-1
	zstd_devel-1.5.7-1
)

for pin in "${replacement_pins[@]}"; do
	grep -q "^	$pin$" "$PIN" || {
		echo "ERROR: $pin is not pinned in $PIN" >&2
		exit 1
	}
done
[[ -x $REPO_TOOL ]] || {
	echo "ERROR: build <build>package_repo before running this script" >&2
	exit 1
}

mkdir -p "$DL" "$REPOSITORIES"
work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT

fetch_exact() {
	local file="$1" sha256="$2" output="$3"
	if [[ ! -f $output ]] || ! echo "$sha256  $output" | sha256sum -c --status; then
		wget --retry-connrefused --timeout 30 -O "$output" \
			"$CURRENT_PACKAGES_URL/$file"
	fi
	echo "$sha256  $output" | sha256sum -c --status
}

wget --retry-connrefused --timeout 30 -O "$work/base-repo" "$BASE_REPO_URL"
echo "$BASE_REPO_SHA256  $work/base-repo" | sha256sum -c --status
wget --retry-connrefused --timeout 30 -O "$work/repo.info" "$BASE_REPO_URL.info"
echo "$BASE_REPO_INFO_SHA256  $work/repo.info" | sha256sum -c --status

for i in "${!packages[@]}"; do
	fetch_exact "${packages[$i]}" "${sha256s[$i]}" "$DL/${packages[$i]}"
done

"$REPO_TOOL" list -f "$work/base-repo" \
	| sed -n 's/^[[:space:]]*\(.*\.hpkg\)$/\1/p' \
	> "$work/base-package.list"

# Every exact-version pin must either still come from the base snapshot or be
# one of the replacements this script stages explicitly. Without this check a
# later unrelated pin bump silently loses that package from the solver cache.
sed -E 's/-(x86_64|any|source)\.hpkg$//' "$work/base-package.list" | sort -u > "$work/base-pins"
printf '%s\n' "${replacement_pins[@]}" | sort -u > "$work/replacement-pins"
awk '/^\t[^#[:space:]]/ && $1 ~ /-[0-9]+$/ { print $1 }' "$PIN" \
	| sort -u > "$work/exact-pins"
missing=0
while IFS= read -r pin; do
	if grep -Fxq "$pin" "$work/replacement-pins" \
		|| grep -Fxq "$pin" "$work/base-pins"; then
		continue
	fi
	echo "ERROR: $pin is pinned but is in neither the base snapshot nor this script's replacement list" >&2
	missing=1
done < "$work/exact-pins"
if [[ $missing != 0 ]]; then
	echo "Update the security-cache preparation script for the new pin before building." >&2
	exit 1
fi

grep -v -E '^(ca_root_certificates|lz4|lz4_devel|lz4_source|libedit|libedit_devel|libedit_source|openssh|openssh_source|xz_utils|xz_utils_devel|xz_utils_source|openssl3|openssl3_devel|openssl3_source|zstd|zstd_bin|zstd_devel|zstd_source)-' \
	"$work/base-package.list" > "$work/package.list"
printf '%s\n' "${packages[@]}" >> "$work/package.list"

# Create the checksum target before the cache target. Jam then sees both as
# up to date and does not replace the reconstructed cache with the missing
# server-side snapshot. Keep the base snapshot hash in the checksum target:
# unchanged packages are still fetched from that existing snapshot, while
# this script stages the updated packages directly in the download cache.
printf '%s\n' "$BASE_SNAPSHOT_SHA256" > "$CHECKSUM_FILE"
# package_repo derives its repository-info input by appending .info to the
# target path. Keep that implementation detail in the temporary directory;
# jam independently generates the real HaikuPorts-info target.
cp "$work/repo.info" "$work/cache.info"
"$REPO_TOOL" update -C "$DL" -q -t "$work/base-repo" "$work/cache" \
	"$work/package.list"

listing="$($REPO_TOOL list -f "$work/cache")"
for file in "${packages[@]}"; do
	grep -q "$file" <<<"$listing" || {
		echo "ERROR: $file missing from reconstructed repository cache" >&2
		exit 1
	}
done
for file in "${packages[@]}"; do
	family="${file%%-*}"
	count=$(grep -c "^[[:space:]]*${family}-" <<<"$listing" || true)
	if [[ $count != 1 ]]; then
		echo "ERROR: $family appears $count times in repository cache" >&2
		exit 1
	fi
done

mv -f "$work/cache" "$CACHE"
echo "prepared x86_64 HaikuPorts security-update repository cache"
