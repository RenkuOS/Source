/*
 * Copyright 2026, RenkuOS contributors.
 * SPDX-License-Identifier: MIT
 */

// repo_writer_test [<dir>]
// Checks that BPackageInfo::InitCheck() stays fast with many users and
// groups, and that BRepositoryWriter refuses to write a repository that
// BRepositoryReader would reject. Writes its files to <dir> (default /tmp).


#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <OS.h>
#include <Path.h>

#include <package/PackageInfo.h>
#include <package/RepositoryInfo.h>
#include <package/hpkg/RepositoryReader.h>
#include <package/hpkg/RepositoryWriter.h>
#include <package/hpkg/StandardErrorOutput.h>


using namespace BPackageKit;
using namespace BPackageKit::BHPKG;


static int sFailures = 0;


static void
check(bool ok, const char* what)
{
	printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
	if (!ok)
		sFailures++;
}


class Listener : public BRepositoryWriterListener {
public:
	virtual void PrintErrorVarArgs(const char* format, va_list args)
	{
		printf("  writer: ");
		vprintf(format, args);
	}

	virtual void OnPackageAdded(const BPackageInfo& packageInfo) {}
	virtual void OnRepositoryInfoSectionDone(uint32 uncompressedSize) {}
	virtual void OnPackageAttributesSectionDone(uint32 stringCount,
		uint32 uncompressedSize) {}
	virtual void OnRepositoryDone(uint32 headerSize,
		uint32 repositoryInfoLength, uint32 licenseCount, uint32 packageCount,
		uint32 packageAttributesSize, uint64 totalSize) {}
};


static void
test_many_groups()
{
	BPackageInfo info;
	info.SetName("users_test");
	info.SetSummary("summary");
	info.SetDescription("description");
	info.SetVendor("vendor");
	info.SetPackager("packager");
	info.SetArchitecture(B_PACKAGE_ARCHITECTURE_ANY);
	info.SetVersion(BPackageVersion("1"));
	info.AddCopyright("copyright");
	info.AddLicense("MIT");
	info.AddProvides(BPackageResolvable("users_test"));

	// one user in all of 50000 groups
	const int kGroupCount = 50000;
	BStringList groups;
	for (int i = 0; i < kGroupCount; i++) {
		BString group;
		group << "group" << i;
		info.AddGroup(group);
		groups.Add(group);
	}
	info.AddUser(BUser("user", "", "/boot/home", "/bin/sh", groups));

	bigtime_t start = system_time();
	status_t error = info.InitCheck();
	bigtime_t elapsed = system_time() - start;
	printf("  InitCheck() with %d groups: %s, %" B_PRIdBIGTIME " ms\n",
		kGroupCount, strerror(error), elapsed / 1000);
	check(error == B_OK && elapsed < 1000000,
		"InitCheck() with many groups takes less than a second");

	// a group that isn't declared is still caught
	groups.Add("undeclared");
	info.ClearUsers();
	info.AddUser(BUser("user", "", "/boot/home", "/bin/sh", groups));
	check(info.InitCheck() == B_BAD_VALUE, "an undeclared group is refused");
}


// Writes a repository with a license of the given size to path. Returns the
// writer's result; a written repository is read back into _readResult.
static status_t
write_repository(const char* path, size_t licenseSize, status_t& _readResult)
{
	unlink(path);

	BRepositoryInfo repositoryInfo;
	repositoryInfo.SetName("test");
	repositoryInfo.SetIdentifier("tag:test");
	repositoryInfo.SetBaseURL("https://example.com/test");
	repositoryInfo.SetVendor("vendor");
	repositoryInfo.SetSummary("summary");
	repositoryInfo.SetPriority(1);
	repositoryInfo.SetArchitecture(B_PACKAGE_ARCHITECTURE_X86_64);
	BString license;
	license.SetTo('x', licenseSize);
	repositoryInfo.AddLicense("Big", license);

	Listener listener;
	BRepositoryWriter writer(&listener, &repositoryInfo);
	status_t error = writer.Init(path);
	if (error == B_OK)
		error = writer.Finish();

	_readResult = B_NO_INIT;
	if (error == B_OK) {
		BStandardErrorOutput errorOutput;
		BRepositoryReader reader(&errorOutput);
		_readResult = reader.Init(path);
	}
	return error;
}


static void
test_repository_limits(const char* directory)
{
	BPath path(directory, "repo_writer_test.repo");
	status_t readResult;

	// a normal repository is written and can be read back
	status_t error = write_repository(path.Path(), 1000, readResult);
	check(error == B_OK && readResult == B_OK,
		"a repository with a small license is written and readable");

	// a repository info over the reader's limit is refused, and no file left
	error = write_repository(path.Path(), 2 * 1024 * 1024, readResult);
	printf("  2 MB license: write %s, read %s\n", strerror(error),
		strerror(readResult));
	check(error != B_OK && access(path.Path(), F_OK) != 0,
		"a repository with a 2 MB license is refused and not written");

	unlink(path.Path());
}


int
main(int argc, const char** argv)
{
	test_many_groups();
	test_repository_limits(argc > 1 ? argv[1] : "/tmp");

	printf("%s\n", sFailures == 0 ? "all tests passed"
		: "some tests FAILED");
	return sFailures == 0 ? 0 : 1;
}
