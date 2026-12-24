#!/bin/sh
# SPDX-License-Identifier: MIT
#
# Regression tests for pkgman's prompts and options. Run it on a test machine
# only: it adds and drops repositories in the system. Its repositories are
# local (file://), so no network is needed.
#
# Usage: sh pkgman_prompt_test.sh
#	PKGMAN=<path> picks the pkgman to test.

PKGMAN=${PKGMAN:-pkgman}
work=/boot/home/pkgman_prompt_test
failures=0

pass() { echo "PASS: $1"; }
fail() { echo "FAIL: $1"; failures=$((failures + 1)); }
check() # description command...
{
	description=$1
	shift
	if "$@" > /dev/null 2>&1; then
		pass "$description"
	else
		fail "$description"
	fi
}
quiet() { "$@" > /dev/null 2>&1; }

make_package() # name version [extra .PackageInfo lines]
{
	directory=$work/src-$1
	rm -rf "$directory"
	mkdir -p "$directory/data/$1"
	echo "$1 $2" > "$directory/data/$1/README"
	cat > "$directory/.PackageInfo" <<EOF
name $1
version $2-1
architecture any
summary "pkgman test package"
description "pkgman test package"
packager "test <test@example.org>"
vendor "test"
copyrights { "test" }
licenses { "MIT" }
provides { $1 = $2 }
$3
EOF
	package create -q -C "$directory" "$work/$1-$2-1-any.hpkg"
}

make_repo() # directory name [packages...]
{
	directory=$work/$1
	name=$2
	shift 2
	rm -rf "$directory"
	mkdir -p "$directory/packages"
	cat > "$directory/repo.info" <<EOF
name $name
vendor "test"
summary "pkgman test repository"
priority 1
baseurl file://$directory
identifier tag:example.org,2026:$name
architecture $(getarch)
EOF
	for package; do cp "$work/$package" "$directory/packages/"; done
	(cd "$directory" && ${MAKE_REPO:-package_repo create} repo.info \
		packages/*.hpkg > /dev/null \
		&& sha256sum repo | cut -d' ' -f1 > repo.sha256)
}

cleanup()
{
	for repo in pkgmantest pkgmantest-broken; do
		echo yes | quiet $PKGMAN drop-repo $repo
	done
	rm -f "$userConfigs/pkgmantest"
	quiet $PKGMAN uninstall -y pkgmantest_plain
}

userConfigs=/boot/home/config/settings/package-repositories
systemConfigs=/boot/system/settings/package-repositories
rm -rf "$work"
mkdir -p "$work"
cleanup

make_package pkgmantest_needsx 1.0 'requires { pkgmantest_nonexistent }'
make_package pkgmantest_needsy 1.0 'requires { pkgmantest_nonexistent }'
make_package pkgmantest_plain 1.0
make_repo r1 pkgmantest pkgmantest_needsx-1.0-1-any.hpkg \
	pkgmantest_needsy-1.0-1-any.hpkg pkgmantest_plain-1.0-1-any.hpkg
make_repo broken pkgmantest-broken pkgmantest_needsx-1.0-1-any.hpkg
make_repo broken-same pkgmantest pkgmantest_needsx-1.0-1-any.hpkg
rm "$work/broken/repo" "$work/broken/repo.sha256" \
	"$work/broken-same/repo" "$work/broken-same/repo.sha256"
	# their refresh fails

check "add-repo" $PKGMAN add-repo "file://$work/r1"
(sleep 60) | quiet timeout 30 $PKGMAN add-repo "file://$work/r1"
check "add-repo doesn't wait on a pipe nobody writes to" [ $? -ne 124 ]
check "add-repo -y" $PKGMAN add-repo -y "file://$work/r1"
(sleep 60) | quiet timeout 30 $PKGMAN install pkgmantest_needsx
check "install doesn't wait on a pipe nobody writes to for a solution" \
	[ $? -ne 124 ]
(printf '1\n'; sleep 60) | quiet timeout 30 $PKGMAN install pkgmantest_needsx \
	pkgmantest_needsy
check "install doesn't wait for the answer to its second problem" \
	[ $? -ne 124 ]
(sleep 60) | quiet timeout 30 $PKGMAN install pkgmantest_plain
check "nobody answering \"Continue?\" on a pipe means no" \
	[ ! -e /boot/system/packages/pkgmantest_plain-1.0-1-any.hpkg ]
quiet $PKGMAN add-repo -u "file://$work/broken-same"
check "add-repo -u removes its broken config named like a system one" \
	sh -c "[ ! -e $userConfigs/pkgmantest ] \
		&& $PKGMAN list-repos | grep -q 'file://$work/r1'"
check "drop-repo takes \"NO\" for no" \
	sh -c "! (echo NO | $PKGMAN drop-repo pkgmantest 2>&1 | grep -q 'please')"
check "drop-repo -y" $PKGMAN drop-repo -y pkgmantest
quiet $PKGMAN add-repo -u "file://$work/r1"
quiet $PKGMAN add-repo "file://$work/broken-same"
check "add-repo refreshes the system config it wrote, not the user's" \
	sh -c "[ ! -e $systemConfigs/pkgmantest -a -e $userConfigs/pkgmantest ]"
quiet $PKGMAN add-repo "file://$work/broken"
check "add-repo removes a repository whose refresh failed" \
	sh -c "! $PKGMAN list-repos | grep -q pkgmantest-broken"

cleanup
rm -rf "$work"

echo "$failures failure(s)"
[ $failures -eq 0 ]
