#!/bin/sh
# SPDX-License-Identifier: MIT
#
# Regression tests for pkgman's transactions, package checksums and the list
# of auto-installed packages. Run it on a test machine only: it adds and drops
# repositories and installs and uninstalls small test packages in the system.
# Its repositories are local (file://), so no network is needed.
#
# Usage: sh pkgman_test.sh
#	PKGMAN=<path> picks the pkgman to test. The empty checksum case needs
#	make_unchecked_repo (built from this directory) in the PATH, and is
#	skipped without it.

PKGMAN=${PKGMAN:-pkgman}
work=/boot/home/pkgman_test
admin=/boot/system/packages/administrative
auto=$admin/auto_installed_packages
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

transaction_count()
{
	ls -d $admin/transaction-* 2> /dev/null | wc -l
}

cleanup()
{
	for repo in pkgmantest pkgmantest-unchecked; do
		echo yes | quiet $PKGMAN drop-repo $repo
	done
	for package in pkgmantest_foo pkgmantest_foo2 pkgmantest_unchecked \
			pkgmantest_a_kept pkgmantest_gone; do
		quiet $PKGMAN uninstall -y $package
	done
	[ -e $auto ] && sed -i '/^pkgmantest_/d' $auto
}

rm -rf "$work"
mkdir -p "$work"
cleanup

make_package pkgmantest_foo 1.0
make_package pkgmantest_foo2 1.0 'replaces { pkgmantest_foo }'
make_package pkgmantest_gone 1.0
make_package pkgmantest_a_kept 1.0
make_package pkgmantest_local 1.0
	# downloaded before pkgmantest_gone
make_repo r1 pkgmantest pkgmantest_foo-1.0-1-any.hpkg \
	pkgmantest_gone-1.0-1-any.hpkg pkgmantest_a_kept-1.0-1-any.hpkg
make_repo r2 pkgmantest pkgmantest_foo2-1.0-1-any.hpkg
mv "$work/r1/packages/pkgmantest_gone-1.0-1-any.hpkg" "$work"
	# its download fails

# transactions
quiet $PKGMAN add-repo "file://$work/r1"
before=$(transaction_count)
quiet $PKGMAN install -y pkgmantest_gone
check "a failed install fails" [ $? -ne 0 ]
check "a failed install with nothing downloaded leaves no directory" \
	[ "$(transaction_count)" -eq "$before" ]
for i in 1 2; do
	quiet $PKGMAN install -y "$work/pkgmantest_local-1.0-1-any.hpkg" \
		pkgmantest_gone
done
check "failed installs leave no copies of a local package" \
	[ "$(transaction_count)" -eq "$before" ]
for i in 1 2 3; do
	quiet $PKGMAN install -y pkgmantest_a_kept pkgmantest_gone
done
check "failed installs leave one directory with one copy of a download" \
	[ "$(transaction_count)" -le $((before + 1)) -a \
		"$(ls $admin/transaction-*/pkgmantest_a_kept-* 2> /dev/null \
			| wc -l)" -eq 1 ]
mv "$work/pkgmantest_gone-1.0-1-any.hpkg" "$work/r1/packages"
$PKGMAN install -y pkgmantest_a_kept pkgmantest_gone > "$work/output" 2>&1
check "the next install reuses the download" grep -q Re-using "$work/output"
check "a successful install leaves no transaction directory" \
	[ "$(transaction_count)" -eq "$before" ]

if type make_unchecked_repo > /dev/null 2>&1; then
	make_package pkgmantest_unchecked 1.0
	MAKE_REPO=make_unchecked_repo make_repo unchecked pkgmantest-unchecked \
		pkgmantest_unchecked-1.0-1-any.hpkg
	quiet $PKGMAN add-repo "file://$work/unchecked"
	quiet $PKGMAN install -y pkgmantest_unchecked
	check "a package without a checksum isn't installed" \
		[ ! -e /boot/system/packages/pkgmantest_unchecked-1.0-1-any.hpkg ]
else
	echo "SKIP: a package without a checksum (no make_unchecked_repo)"
fi

# a renamed package stays explicitly installed
quiet $PKGMAN install -y pkgmantest_foo
echo yes | quiet $PKGMAN drop-repo pkgmantest
quiet $PKGMAN add-repo "file://$work/r2"
quiet $PKGMAN update -y
check "update installs the renamed package" \
	[ -e /boot/system/packages/pkgmantest_foo2-1.0-1-any.hpkg ]
check "the renamed package isn't marked auto-installed" \
	sh -c "! grep -qx pkgmantest_foo2 $auto"
check "autoremove would keep the renamed package" \
	sh -c "! (echo no | $PKGMAN autoremove 2>&1 | grep -q pkgmantest_foo2)"

cleanup
rm -rf "$work"

echo "$failures failure(s)"
[ $failures -eq 0 ]
