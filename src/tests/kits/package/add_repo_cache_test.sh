#!/bin/sh
# SPDX-License-Identifier: MIT
#
# Regression test: a refresh must write the cache next to the repository's
# config, even if a cache of the same name in the other (user or system)
# location has the same checksum. Run it on a test machine only: it adds and
# drops a repository called "cachetest" in the system and for the user. Its
# repository is local (file://), so no network is needed.
#
# Usage: sh add_repo_cache_test.sh
#	PKGMAN=<path> picks the pkgman to test.

PKGMAN=${PKGMAN:-pkgman}
work=/boot/home/add_repo_cache_test
url=file://$work/repo
userCache=$(finddir B_USER_CACHE_DIRECTORY)/package-repositories/cachetest
systemCache=$(finddir B_SYSTEM_CACHE_DIRECTORY)/package-repositories/cachetest
userConfig=$(finddir B_USER_SETTINGS_DIRECTORY)/package-repositories/cachetest
systemConfig=$(finddir B_SYSTEM_SETTINGS_DIRECTORY)/package-repositories/cachetest

cleanup()
{
	rm -f "$userConfig" "$userCache" "$systemConfig" "$systemCache"
}

rm -rf "$work"
mkdir -p "$work/src/data/cachetest_foo" "$work/repo/packages"
echo test > "$work/src/data/cachetest_foo/README"
cat > "$work/src/.PackageInfo" <<EOF
name cachetest_foo
version 1.0-1
architecture any
summary "test package"
description "test package"
packager "test <test@example.org>"
vendor "test"
copyrights { "test" }
licenses { "MIT" }
provides { cachetest_foo = 1.0 }
EOF
package create -q -C "$work/src" "$work/repo/packages/cachetest_foo-1.0-1-any.hpkg"
cat > "$work/repo/repo.info" <<EOF
name cachetest
vendor "test"
summary "test repository"
priority 1
baseurl $url
identifier tag:example.org,2026:cachetest
architecture $(getarch)
EOF
(cd "$work/repo" && package_repo create repo.info packages/*.hpkg > /dev/null \
	&& sha256sum repo | cut -d' ' -f1 > repo.sha256) || exit 1

cleanup
$PKGMAN add-repo "$url" < /dev/null > /dev/null 2>&1
$PKGMAN add-repo -u "$url" < /dev/null > /dev/null 2>&1
failures=0
if [ -e "$systemCache" ]; then
	echo "PASS: system repository has its cache"
else
	echo "FAIL: system repository has no cache"
	failures=$((failures + 1))
fi
if [ -e "$userCache" ]; then
	echo "PASS: user repository of the same name has its cache"
else
	echo "FAIL: user repository of the same name has no cache"
	failures=$((failures + 1))
fi

cleanup
rm -rf "$work"
[ $failures -eq 0 ]
