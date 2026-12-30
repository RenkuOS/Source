/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */

/*!	Feeds malformed package and repository files to the package readers and
	checks that they are rejected with an error instead of crashing, reading
	stray memory, allocating without bound or getting the dependency wrong.
	Well-formed files of the same shape must still be read. Prints what it
	checked and exits 1 if any check failed.
*/


#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <string>

#include <ByteOrder.h>
#include <File.h>
#include <Message.h>

#include <package/PackageInfo.h>
#include <package/RepositoryInfo.h>
#include <package/hpkg/NoErrorOutput.h>
#include <package/hpkg/RepositoryContentHandler.h>
#include <package/hpkg/RepositoryReader.h>
#include <package/hpkg/v1/PackageInfoContentHandler.h>
#include <package/hpkg/v1/PackageReader.h>


using namespace BPackageKit;
using namespace BPackageKit::BHPKG;


typedef std::string Bytes;

enum {
	kTypeUInt = 2,
	kTypeString = 3
};

// version 2 attribute IDs (PackageAttributes.h)
enum {
	kDirectoryEntry = 0,
	kFileType = 1,
	kPackageName = 15,
	kPackageSummary = 16,
	kPackageDescription = 17,
	kPackageVendor = 18,
	kPackagePackager = 19,
	kPackageArchitecture = 21,
	kPackageVersionMajor = 22,
	kPackageCopyright = 26,
	kPackageLicense = 27,
	kPackageRequires = 29,
	kPackageResolvableOperator = 34,
	kPackage = 54
};

// version 1 attribute ID
static const int kV1PackageName = 18;

static int sFailures = 0;
static std::string sDirectory;


static Bytes
uleb128(uint64 value)
{
	Bytes bytes;
	do {
		uint8 byte = value & 0x7f;
		value >>= 7;
		if (value != 0)
			byte |= 0x80;
		bytes += (char)byte;
	} while (value != 0);
	return bytes;
}


static Bytes
tag(int id, int type, int encoding, bool hasChildren)
{
	return uleb128(((encoding << 11) | ((hasChildren ? 1 : 0) << 10)
		| (type << 7) | id) + 1);
}


static Bytes
tagV1(int id, int type, int encoding, bool hasChildren)
{
	return uleb128(((encoding << 10) | ((hasChildren ? 1 : 0) << 9)
		| (type << 6) | id) + 1);
}


static Bytes
stringAttribute(int id, const char* value, bool hasChildren = false)
{
	return tag(id, kTypeString, 0, hasChildren) + value + Bytes(1, '\0');
}


static Bytes
uintAttribute(int id, uint8 value)
{
	return tag(id, kTypeUInt, 0, false) + (char)value;
}


static Bytes
end()
{
	return Bytes(1, '\0');
}


static Bytes
packageAttributes(const Bytes& extra)
{
	return stringAttribute(kPackageName, "crafted")
		+ stringAttribute(kPackageSummary, "summary")
		+ stringAttribute(kPackageDescription, "description")
		+ stringAttribute(kPackageVendor, "vendor")
		+ stringAttribute(kPackagePackager, "packager")
		+ uintAttribute(kPackageArchitecture, B_PACKAGE_ARCHITECTURE_ANY)
		+ stringAttribute(kPackageVersionMajor, "1")
		+ stringAttribute(kPackageCopyright, "copyright")
		+ stringAttribute(kPackageLicense, "MIT")
		+ extra;
}


static Bytes
dependency(bool withOperator)
{
	return stringAttribute(kPackageRequires, "foo", true)
		+ (withOperator
			? uintAttribute(kPackageResolvableOperator,
				B_PACKAGE_RESOLVABLE_OP_GREATER_EQUAL)
			: Bytes())
		+ stringAttribute(kPackageVersionMajor, "1")
		+ end();
}


static Bytes
nestedEntries(int depth)
{
	Bytes toc;
	for (int i = 0; i < depth; i++)
		toc += stringAttribute(kDirectoryEntry, "a", true)
			+ uintAttribute(kFileType, 1);
	toc += Bytes(depth, '\0');
	return toc + end();
}


template<typename Type>
static void
append(Bytes& bytes, Type value)
{
	bytes.append((const char*)&value, sizeof(value));
}


//! A version 2 package with an uncompressed heap.
static Bytes
packageV2(const Bytes& toc, const Bytes& attributes)
{
	const uint16 headerSize = 80;
	uint64 heapSize = toc.size() + attributes.size();
	Bytes file;
	append(file, B_HOST_TO_BENDIAN_INT32('hpkg'));
	append(file, B_HOST_TO_BENDIAN_INT16(headerSize));
	append(file, B_HOST_TO_BENDIAN_INT16(2));
	append(file, B_HOST_TO_BENDIAN_INT64(headerSize + heapSize));
	append(file, B_HOST_TO_BENDIAN_INT16(1));
	append(file, B_HOST_TO_BENDIAN_INT16(0));		// no compression
	append(file, B_HOST_TO_BENDIAN_INT32(64 * 1024));
	append(file, B_HOST_TO_BENDIAN_INT64(heapSize));
	append(file, B_HOST_TO_BENDIAN_INT64(heapSize));
	append(file, B_HOST_TO_BENDIAN_INT32(attributes.size()));
	append(file, B_HOST_TO_BENDIAN_INT32(0));		// strings length
	append(file, B_HOST_TO_BENDIAN_INT32(0));		// strings count
	append(file, B_HOST_TO_BENDIAN_INT32(0));
	append(file, B_HOST_TO_BENDIAN_INT64(toc.size()));
	append(file, B_HOST_TO_BENDIAN_INT64(0));
	append(file, B_HOST_TO_BENDIAN_INT64(0));
	return file + toc + attributes;
}


//! A version 1 package with uncompressed sections.
static Bytes
packageV1(const Bytes& attributes, uint32 attributesStringsLength)
{
	const uint16 headerSize = 72;
	Bytes toc = end();
	Bytes file;
	append(file, B_HOST_TO_BENDIAN_INT32('hpkg'));
	append(file, B_HOST_TO_BENDIAN_INT16(headerSize));
	append(file, B_HOST_TO_BENDIAN_INT16(1));
	append(file, B_HOST_TO_BENDIAN_INT64(
		headerSize + toc.size() + attributes.size()));
	append(file, B_HOST_TO_BENDIAN_INT32(0));		// no compression
	append(file, B_HOST_TO_BENDIAN_INT32(attributes.size()));
	append(file, B_HOST_TO_BENDIAN_INT32(attributes.size()));
	append(file, B_HOST_TO_BENDIAN_INT32(attributesStringsLength));
	append(file, B_HOST_TO_BENDIAN_INT32(0));		// strings count
	append(file, B_HOST_TO_BENDIAN_INT32(0));		// no compression
	append(file, B_HOST_TO_BENDIAN_INT64(toc.size()));
	append(file, B_HOST_TO_BENDIAN_INT64(toc.size()));
	append(file, B_HOST_TO_BENDIAN_INT64(0));
	append(file, B_HOST_TO_BENDIAN_INT64(0));
	return file + toc + attributes;
}


//! A repository with an uncompressed heap.
static Bytes
repository(const Bytes& packages)
{
	BRepositoryInfo info;
	info.SetName("crafted");
	info.SetIdentifier("crafted");
	info.SetVendor("vendor");
	info.SetSummary("summary");
	info.SetPriority(1);
	info.SetArchitecture(B_PACKAGE_ARCHITECTURE_X86_64);
	BMessage archive;
	ssize_t infoSize = -1;
	Bytes infoBytes;
	if (info.Archive(&archive) == B_OK
		&& (infoSize = archive.FlattenedSize()) > 0) {
		infoBytes.resize(infoSize);
		if (archive.Flatten(&infoBytes[0], infoSize) != B_OK)
			infoBytes.clear();
	}
	if (infoBytes.empty()) {
		printf("FAIL: could not flatten the repository info\n");
		sFailures++;
	}

	const uint16 headerSize = 72;
	uint64 heapSize = infoBytes.size() + packages.size();
	Bytes file;
	append(file, B_HOST_TO_BENDIAN_INT32('hpkr'));
	append(file, B_HOST_TO_BENDIAN_INT16(headerSize));
	append(file, B_HOST_TO_BENDIAN_INT16(2));
	append(file, B_HOST_TO_BENDIAN_INT64(headerSize + heapSize));
	append(file, B_HOST_TO_BENDIAN_INT16(1));
	append(file, B_HOST_TO_BENDIAN_INT16(0));		// no compression
	append(file, B_HOST_TO_BENDIAN_INT32(64 * 1024));
	append(file, B_HOST_TO_BENDIAN_INT64(heapSize));
	append(file, B_HOST_TO_BENDIAN_INT64(heapSize));
	append(file, B_HOST_TO_BENDIAN_INT32(infoBytes.size()));
	append(file, B_HOST_TO_BENDIAN_INT32(0));
	append(file, B_HOST_TO_BENDIAN_INT64(packages.size()));
	append(file, B_HOST_TO_BENDIAN_INT64(0));
	append(file, B_HOST_TO_BENDIAN_INT64(0));
	return file + infoBytes + packages;
}


static std::string
writeFile(const char* name, const Bytes& bytes)
{
	std::string path = sDirectory + "/" + name;
	BFile file(path.c_str(), B_READ_WRITE | B_CREATE_FILE | B_ERASE_FILE);
	if (file.InitCheck() != B_OK
		|| file.Write(bytes.data(), bytes.size()) != (ssize_t)bytes.size()) {
		printf("FAIL: could not write %s\n", path.c_str());
		sFailures++;
	}
	return path;
}


static void
check(bool ok, const char* what, status_t error)
{
	printf("%s: %s (%s)\n", ok ? "ok" : "FAIL", what, strerror(error));
	if (!ok)
		sFailures++;
}


static status_t
readV1(const std::string& path)
{
	BNoErrorOutput errorOutput;
	V1::BPackageReader reader(&errorOutput);
	status_t error = reader.Init(path.c_str());
	if (error != B_OK)
		return error;

	BPackageInfo info;
	V1::BPackageInfoContentHandler handler(info);
	return reader.ParseContent(&handler);
}


class RepositoryHandler : public BRepositoryContentHandler {
public:
	virtual status_t HandleRepositoryInfo(const BRepositoryInfo& info)
	{
		return B_OK;
	}

	virtual status_t HandlePackage(const char* packageName)
	{
		return B_OK;
	}

	virtual status_t HandlePackageAttribute(
		const BPackageInfoAttributeValue& value)
	{
		return B_OK;
	}

	virtual status_t HandlePackageDone(const char* packageName)
	{
		return B_OK;
	}

	virtual void HandleErrorOccurred()
	{
	}
};


static status_t
readRepository(const std::string& path)
{
	BNoErrorOutput errorOutput;
	BRepositoryReader reader(&errorOutput);
	status_t error = reader.Init(path.c_str());
	if (error != B_OK)
		return error;

	RepositoryHandler handler;
	return reader.ParseContent(&handler);
}


int
main()
{
	// unbuffered, so that the checks before a crash are seen
	setvbuf(stdout, NULL, _IONBF, 0);

	char directory[] = "/tmp/hpkg_reader_test.XXXXXX";
	if (mkdtemp(directory) == NULL) {
		perror("mkdtemp");
		return 1;
	}
	sDirectory = directory;

	// a dependency with an operator and a version
	{
		BPackageInfo info;
		status_t error = info.ReadFromPackageFile(writeFile("valid.hpkg",
			packageV2(end(), packageAttributes(dependency(true)) + end()))
				.c_str());
		bool ok = error == B_OK && info.RequiresList().CountItems() == 1
			&& info.RequiresList().ItemAt(0)->Operator()
				== B_PACKAGE_RESOLVABLE_OP_GREATER_EQUAL;
		check(ok, "a package with a \"foo >= 1\" dependency is read", error);
	}

	// a dependency with a version but no operator
	{
		BPackageInfo info;
		status_t error = info.ReadFromPackageFile(writeFile("no_op.hpkg",
			packageV2(end(), packageAttributes(dependency(false)) + end()))
				.c_str());
		check(error != B_OK,
			"a dependency with a version but no operator is rejected", error);
	}

	// the same in a repository, where the dependency is nested one level
	// deeper: the handler that fails must be freed before its parent
	{
		Bytes packages = stringAttribute(kPackage, "crafted", true)
			+ packageAttributes(dependency(false)) + end() + end();
		status_t error = readRepository(writeFile("no_op.hpkr",
			repository(packages)));
		check(error != B_OK, "the same dependency in a repository is "
			"rejected", error);

		packages = stringAttribute(kPackage, "crafted", true)
			+ packageAttributes(dependency(true)) + end() + end();
		error = readRepository(writeFile("valid.hpkr", repository(packages)));
		check(error == B_OK, "a valid repository is read", error);
	}

	// directory entries nested 1000 deep are fine, 100000 deep are not
	{
		BPackageInfo info;
		status_t error = info.ReadFromPackageFile(writeFile("nested_1000.hpkg",
			packageV2(nestedEntries(1000), packageAttributes(end())))
				.c_str());
		check(error == B_OK, "a TOC nested 1000 levels deep is read", error);

		error = info.ReadFromPackageFile(writeFile("nested_100000.hpkg",
			packageV2(nestedEntries(100000), packageAttributes(end())))
				.c_str());
		check(error != B_OK, "a TOC nested 100000 levels deep is rejected",
			error);
	}

	// version 1 packages
	{
		Bytes name = tagV1(kV1PackageName, kTypeString, 0, false) + "crafted"
			+ Bytes(1, '\0');
		status_t error = readV1(writeFile("v1_valid.hpkg",
			packageV1(name + end(), 0)));
		check(error == B_OK, "a version 1 package is read by the version 1 "
			"reader", error);

		BPackageInfo info;
		error = info.ReadFromPackageFile(
			(sDirectory + "/v1_valid.hpkg").c_str());
		check(error != B_OK, "BPackageInfo doesn't read version 1 packages",
			error);

		Bytes numberName = tagV1(kV1PackageName, kTypeUInt, 3, false);
		append(numberName, B_HOST_TO_BENDIAN_INT64(0x4141414141414141ULL));
		error = readV1(writeFile("v1_number_name.hpkg",
			packageV1(numberName + end(), 0)));
		check(error != B_OK, "a version 1 package name that is a number is "
			"rejected", error);

		error = readV1(writeFile("v1_strings_length.hpkg",
			packageV1(name + end(), 0xfffffff0)));
		check(error != B_OK, "a version 1 strings length beyond the section "
			"is rejected", error);
	}

	std::string command = "rm -rf " + sDirectory;
	system(command.c_str());

	if (sFailures > 0) {
		printf("%d check(s) failed\n", sFailures);
		return 1;
	}
	printf("all checks passed\n");
	return 0;
}
