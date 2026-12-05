#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
#
# Prepare the x86_64 HaikuPorts build-package cache for security updates that
# are available in HaikuPorts' current repository but not yet in the stable
# build-packages snapshot. The snapshot URL is keyed by the checked-in package
# list hash, so a locally changed list has no server-side snapshot. This script
# reconstructs the solver cache from the old snapshot, replaces the affected
# package entries, and stages the exact official Haiku Project packages that
# jam will use. Remove it once Haiku's build-packages snapshot is regenerated.
set -euo pipefail

ARCH=x86_64
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
GENERATED="$ROOT/generated.$ARCH"
DL="$GENERATED/download"
REPOSITORIES="$GENERATED/objects/haiku/$ARCH/packaging/repositories"
CACHE="$REPOSITORIES/HaikuPorts"
CHECKSUM_FILE="$REPOSITORIES/HaikuPorts-checksum"
PIN="$ROOT/build/jam/repositories/HaikuPorts/$ARCH"
REPO_TOOL="$GENERATED/objects/linux/x86_64/release/tools/package_repo/package_repo"
BASE_SNAPSHOT_SHA256=f8a8dc5f1746b8a0fee3699ffc3d026f397722635f30f4d226f4a34ea47eab83
BASE_REPO_URL="https://eu.hpkg.haiku-os.org/haikuports/master/build-packages/$BASE_SNAPSHOT_SHA256/repo"
CURRENT_PACKAGES_URL="https://eu.hpkg.haiku-os.org/haikuports/master/x86_64/current/packages"

packages=(
	libedit-20260512_3.1-1-x86_64.hpkg
	libedit_devel-20260512_3.1-1-x86_64.hpkg
	openssh-10.6p2-2-x86_64.hpkg
	openssl3-3.5.9-1-x86_64.hpkg
	openssl3_devel-3.5.9-1-x86_64.hpkg
	zstd-1.5.7-1-x86_64.hpkg
	zstd_bin-1.5.7-1-x86_64.hpkg
	zstd_devel-1.5.7-1-x86_64.hpkg
	openssl3_source-3.5.9-1-source.hpkg
	openssh_source-10.6p2-2-source.hpkg
	libedit_source-20260512_3.1-1-source.hpkg
	zstd_source-1.5.7-1-source.hpkg
)
sha256s=(
	28223979fe346853aee30f79d97061cb2337e89dbe208ec96575053cb5618c85
	05a4f0bcbfb7954d84491d963b06cda26bac8ec119cdfb4cc4a2c519627333da
	c79b4ae84038e7ccdae811a5125a97c8c64602110fb9d539825fe6fa1e3e18a1
	04691139473bf16b19f762c390f214c1f4a91d20f39b8ef6ce91d9b9d55377db
	db0eb15d0d8a5aa5eef32a4ff3b83dbe4a9dc9ac3b9dcd5e2b867270f505a04b
	f20c71bce2961502d021e2ae5b95c994d343346b5b89bdc6eb6da0ed1df032ea
	ffb0c6a40f0dafdfb1505062db6c5d77abcfc2e87917003f8f12a469d3b7a70d
	e3c76f26b7e97333c50af470deb61b2e14eaf6032dd63b547c4f3c672fc86782
	10858e4bcf26941eba42982f11b71e12784d3453d06fee07bd938f53fd9c6875
	dd2ec7c174ec0ad847f9c5e0b66c550305ff6b29b82d7cbc9308ff3e70ee513c
	d9bee4c15320a70f1b9a270047650edce5de52927a94d3440e144b6da844f159
	1218011b29cf1bbc238b8d08244bd14115f16d724a470723de41aa512ab029e1
)

for pin in libedit-20260512_3.1-1 libedit_devel-20260512_3.1-1 openssh-10.6p2-2 openssl3-3.5.9-1 openssl3_devel-3.5.9-1 zstd-1.5.7-1 \
		zstd_bin-1.5.7-1 zstd_devel-1.5.7-1; do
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
for i in "${!packages[@]}"; do
	fetch_exact "${packages[$i]}" "${sha256s[$i]}" "$DL/${packages[$i]}"
done

cat > "$work/repo.info" <<'INFO'
name HaikuPorts-BuildPackages
vendor "Haiku Project"
summary "The HaikuPorts/Build-Packages repository"
priority 1
baseurl https://eu.hpkg.haiku-os.org/haikuports/master/build-packages
identifier https://eu.hpkg.haiku-os.org/haikuports/master/build-packages/
architecture x86_64
INFO
cp "$work/repo.info" "$CACHE.info"

"$REPO_TOOL" list -f "$work/base-repo" \
	| sed -n 's/^[[:space:]]*\(.*\.hpkg\)$/\1/p' \
	| grep -v -E '^(libedit|libedit_devel|libedit_source|openssh|openssh_source|openssl3|openssl3_devel|openssl3_source|zstd|zstd_bin|zstd_devel|zstd_source)-' \
	> "$work/package.list"
printf '%s\n' "${packages[@]}" >> "$work/package.list"

# Create the checksum target before the cache target. Jam then sees both as
# up to date and does not replace the reconstructed cache with the missing
# server-side snapshot.
sha256sum "$PIN" | sed 's,[[:space:]].*,,' > "$CHECKSUM_FILE"
"$REPO_TOOL" update -C "$DL" -q -t "$work/base-repo" "$CACHE" \
	"$work/package.list"

listing="$($REPO_TOOL list -f "$CACHE")"
for file in "${packages[@]}"; do
	grep -q "$file" <<<"$listing" || {
		echo "ERROR: $file missing from reconstructed repository cache" >&2
		exit 1
	}
done
if grep -E '(libedit|libedit_devel)-20230828_3\.1|openssh-10\.4p1|(openssl3|openssl3_devel)-3\.5\.7|(zstd|zstd_bin|zstd_devel)-1\.5\.6' \
		<<<"$listing"; then
	echo "ERROR: old network security packages remain in repository cache" >&2
	exit 1
fi

echo "prepared x86_64 HaikuPorts security-update repository cache"
