/*
 * Copyright 2026, RenkuOS contributors.
 * SPDX-License-Identifier: MIT
 */

// make_unchecked_repo <repo.info> <package> ...
// Writes a repository file "repo" beside <repo.info>, like
// "package_repo create" does, but with no checksums for its packages: pkgman
// must refuse to install them (pkgman_test.sh).


#include <stdarg.h>
#include <stdio.h>

#include <Entry.h>
#include <Path.h>

#include <package/PackageInfo.h>
#include <package/RepositoryInfo.h>
#include <package/hpkg/RepositoryWriter.h>


using namespace BPackageKit;
using namespace BPackageKit::BHPKG;


class Listener : public BRepositoryWriterListener {
public:
	virtual void PrintErrorVarArgs(const char* format, va_list args)
	{
		vfprintf(stderr, format, args);
	}

	virtual void OnPackageAdded(const BPackageInfo& packageInfo) {}
	virtual void OnRepositoryInfoSectionDone(uint32 uncompressedSize) {}
	virtual void OnPackageAttributesSectionDone(uint32 stringCount,
		uint32 uncompressedSize) {}
	virtual void OnRepositoryDone(uint32 headerSize,
		uint32 repositoryInfoLength, uint32 licenseCount, uint32 packageCount,
		uint32 packageAttributesSize, uint64 totalSize) {}
};


int
main(int argc, const char** argv)
{
	if (argc < 3) {
		fprintf(stderr, "usage: %s <repo.info> <package> ...\n", argv[0]);
		return 1;
	}

	BEntry infoEntry(argv[1]);
	BRepositoryInfo repositoryInfo(infoEntry);
	BPath repositoryPath;
	if (repositoryInfo.InitCheck() != B_OK
		|| BPath(argv[1]).GetParent(&repositoryPath) != B_OK
		|| repositoryPath.Append("repo") != B_OK) {
		fprintf(stderr, "can't read %s\n", argv[1]);
		return 1;
	}

	Listener listener;
	BRepositoryWriter writer(&listener, &repositoryInfo);
	if (writer.Init(repositoryPath.Path()) != B_OK) {
		fprintf(stderr, "can't create %s\n", repositoryPath.Path());
		return 1;
	}

	for (int i = 2; i < argc; i++) {
		BPackageInfo packageInfo;
		if (packageInfo.ReadFromPackageFile(argv[i]) != B_OK
			|| packageInfo.InitCheck() != B_OK) {
			fprintf(stderr, "can't read package %s\n", argv[i]);
			return 1;
		}
		packageInfo.SetChecksum("");
		if (writer.AddPackageInfo(packageInfo) != B_OK)
			return 1;
	}

	return writer.Finish() == B_OK ? 0 : 1;
}
