/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */

/*!	Feeds malformed data to the version 1 package data readers (used by
	"package extract"), to BMessage::Unflatten() and BRepositoryInfo, and to
	the repository reader, and checks that each is rejected with an error
	instead of overflowing a buffer, reading past one, recursing without
	bound or indexing past a table. Well-formed data of the same shape must
	still be read. Prints what it checked and exits 1 if a check failed.
	The last check runs in a thread with a 256 KB stack, like HaikuDepot's
	workers: without the fix it overflows the stack and the test crashes.
*/


#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <string>

#include <ByteOrder.h>
#include <DataIO.h>
#include <File.h>
#include <Message.h>
#include <OS.h>

#include <MessageAdapter.h>
#include <package/RepositoryInfo.h>
#include <package/hpkg/BlockBufferPoolNoLock.h>
#include <package/hpkg/DataReader.h>
#include <package/hpkg/NoErrorOutput.h>
#include <package/hpkg/RepositoryContentHandler.h>
#include <package/hpkg/RepositoryReader.h>
#include <package/hpkg/v1/HPKGDefs.h>
#include <package/hpkg/v1/PackageData.h>
#include <package/hpkg/v1/PackageDataReader.h>
#include <util/KMessage.h>


using namespace BPackageKit;
using namespace BPackageKit::BHPKG;


typedef std::string Bytes;

static const size_t kPoolBufferSize
	= V1::B_HPKG_DEFAULT_DATA_CHUNK_SIZE_ZLIB;

static int sFailures = 0;
static std::string sDirectory;


static void
check(bool ok, const char* what, status_t error)
{
	printf("%s: %s (%s)\n", ok ? "ok" : "FAIL", what, strerror(error));
	if (!ok)
		sFailures++;
}


/*!	Stands in for the package file's heap. It reads zeros, and refuses (and
	remembers) any read bigger than a buffer of the pool: such a read would
	run past the buffer it is given.
*/
class HeapReader : public BDataReader {
public:
	HeapReader()
		:
		fLargestRead(0)
	{
	}

	virtual status_t ReadData(off_t offset, void* buffer, size_t size)
	{
		if (size > fLargestRead)
			fLargestRead = size;
		if (size > kPoolBufferSize)
			return B_ERROR;
		memset(buffer, 0, size);
		return B_OK;
	}

	size_t LargestRead() const
	{
		return fLargestRead;
	}

private:
	size_t	fLargestRead;
};


static status_t
readV1Data(const V1::BPackageData& data, HeapReader& heap, BMallocIO& output)
{
	BBlockBufferPoolNoLock bufferPool(kPoolBufferSize, 2);
	status_t error = bufferPool.Init();
	if (error != B_OK)
		return error;

	BAbstractBufferedDataReader* reader;
	error = V1::BPackageDataReaderFactory(&bufferPool)
		.CreatePackageDataReader(&heap, data, reader);
	if (error != B_OK)
		return error;

	error = reader->ReadDataToOutput(0, data.UncompressedSize(), &output);
	delete reader;
	return error;
}


static void
testV1Data()
{
	// zlib data of 200000 bytes for a single chunk of 100 bytes
	{
		V1::BPackageData data;
		data.SetData((uint64)200000, (uint64)0);
		data.SetCompression(V1::B_HPKG_COMPRESSION_ZLIB);
		data.SetUncompressedSize(100);
		HeapReader heap;
		BMallocIO output;
		status_t error = readV1Data(data, heap, output);
		check(error != B_OK && heap.LargestRead() <= kPoolBufferSize,
			"version 1 zlib data bigger than its chunk is rejected without "
			"reading past the chunk buffer", error);
	}

	// 4 bytes of inline data with a size of 1000 (without the fix, 996 bytes
	// of the stack beyond the data would be copied out; a size of 1000000
	// as in a crafted package runs off the stack)
	{
		V1::BPackageData data;
		data.SetData((uint8)4, "abcd");
		data.SetUncompressedSize(1000);
		HeapReader heap;
		BMallocIO output;
		status_t error = readV1Data(data, heap, output);
		check(error != B_OK && output.BufferLength() == 0,
			"version 1 inline data with a bigger size is rejected without "
			"reading past it", error);

		data.SetUncompressedSize(4);
		BMallocIO validOutput;
		error = readV1Data(data, heap, validOutput);
		check(error == B_OK && validOutput.BufferLength() == 4
				&& memcmp(validOutput.Buffer(), "abcd", 4) == 0,
			"version 1 inline data is read", error);
	}
}


static void
putInt32(Bytes& bytes, size_t offset, int32 value)
{
	memcpy(&bytes[offset], &value, sizeof(value));
}


/*!	A flattened KMessage with one message field per level, \a depth levels
	deep. Each level is a 28 byte message header and a 20 byte field header
	("m") followed by the next level, so all levels are aligned.
*/
static Bytes
nestedKMessage(int depth)
{
	const size_t kHeaderSize = 28;
	const size_t kFieldHeaderSize = 20;
	const size_t kLevelSize = kHeaderSize + kFieldHeaderSize;
	Bytes bytes(depth * kLevelSize + kHeaderSize, '\0');
	for (int level = 0; level <= depth; level++) {
		size_t offset = level * kLevelSize;
		int32 size = bytes.size() - offset;
		putInt32(bytes, offset, 'kMsG');	// KMessage::kMessageHeaderMagic
		putInt32(bytes, offset + 4, size);
		putInt32(bytes, offset + 8, 0);			// what
		putInt32(bytes, offset + 12, -1);		// sender
		putInt32(bytes, offset + 16, -1);		// target token
		putInt32(bytes, offset + 20, -1);		// reply port
		putInt32(bytes, offset + 24, -1);		// reply token
		if (level == depth)
			break;

		offset += kHeaderSize;
		putInt32(bytes, offset, B_MESSAGE_TYPE);
		putInt32(bytes, offset + 4, size - kLevelSize);	// element size
		putInt32(bytes, offset + 8, 1);			// element count
		putInt32(bytes, offset + 12, size - kHeaderSize);	// field size
		int16 headerSize = kFieldHeaderSize;
		memcpy(&bytes[offset + 16], &headerSize, sizeof(headerSize));
		bytes[offset + 18] = 'm';
	}
	return bytes;
}


static void
testMessages()
{
	BMessage message;
	Bytes nested = nestedKMessage(16);
	status_t error = message.Unflatten(nested.data(), nested.size());
	check(error == B_OK, "a KMessage nested 16 levels deep is unflattened",
		error);

	nested = nestedKMessage(64);
	error = message.Unflatten(nested.data(), nested.size());
	check(error != B_OK, "a KMessage nested 64 levels deep is rejected",
		error);

	// a native message whose header claims more data than the buffer holds
	BMessage small('smal');
	small.AddInt32("value", 1);
	ssize_t size = small.FlattenedSize();
	Bytes flat(size, '\0');
	small.Flatten(&flat[0], size);
	error = message.Unflatten(flat.data(), flat.size());
	check(error == B_OK, "a native message is unflattened", error);

	// The header starts with format, what, flags, target,
	// current_specifier, message_area, reply_port, reply_target, reply_team,
	// data_size and field_count, all 32 bit. Without the check the sizes
	// below are allocated before the read fails (B_NO_MEMORY when that
	// fails); with it they are refused as B_BAD_VALUE.
	const size_t kFlagsOffset = 2 * sizeof(int32);
	const size_t kAreaOffset = 5 * sizeof(int32);
	const size_t kDataSizeOffset = 9 * sizeof(int32);
	const size_t kFieldCountOffset = 10 * sizeof(int32);
	Bytes bad = flat;
	putInt32(bad, kDataSizeOffset, 0x40000000);
	error = message.Unflatten(bad.data(), bad.size());
	check(error != B_OK, "a native message claiming 1 GB of data in a small "
		"buffer is rejected", error);

	// The old code returns B_BAD_VALUE for a read that falls short too, so
	// only a size it can't allocate tells old from new: 2^31 fields are
	// 48 GB. On 32 bit the old code already refused that many fields.
	if (sizeof(void*) == 8) {
		bad = flat;
		putInt32(bad, kFieldCountOffset, 0x7fffffff);
		error = message.Unflatten(bad.data(), bad.size());
		check(error == B_BAD_VALUE, "a native message claiming 2^31 fields "
			"in a small buffer is rejected before allocating", error);

		// the pass-by-area flag without an area does not skip the check
		int32 flags;
		memcpy(&flags, &bad[kFlagsOffset], sizeof(flags));
		putInt32(bad, kFlagsOffset, flags | 0x0080);	// PASS_BY_AREA
		putInt32(bad, kAreaOffset, -1);
		error = message.Unflatten(bad.data(), bad.size());
		check(error == B_BAD_VALUE, "the same with the pass-by-area flag and "
			"no area is rejected before allocating", error);
	}
}


static BMessage
repositoryInfoArchive()
{
	BRepositoryInfo info;
	info.SetName("crafted");
	info.SetIdentifier("crafted");
	info.SetVendor("vendor");
	info.SetSummary("summary");
	info.SetPriority(1);
	info.SetArchitecture(B_PACKAGE_ARCHITECTURE_X86_64);
	BMessage archive;
	info.Archive(&archive);
	return archive;
}


static void
testRepositoryInfo()
{
	BMessage archive = repositoryInfoArchive();
	BRepositoryInfo info;
	status_t error = info.SetTo(&archive);
	check(error == B_OK, "a repository info archive is read", error);

	archive.ReplaceUInt8("architecture", 200);
	error = info.SetTo(&archive);
	check(error != B_OK, "a repository architecture past the known ones is "
		"rejected", error);
}


template<typename Type>
static void
append(Bytes& bytes, Type value)
{
	bytes.append((const char*)&value, sizeof(value));
}


//! A repository with an uncompressed heap and no packages.
static std::string
writeRepository(const char* name, const Bytes& info)
{
	const uint16 headerSize = 72;
	Bytes packages(1, '\0');
	uint64 heapSize = info.size() + packages.size();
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
	append(file, B_HOST_TO_BENDIAN_INT32(info.size()));
	append(file, B_HOST_TO_BENDIAN_INT32(0));
	append(file, B_HOST_TO_BENDIAN_INT64(packages.size()));
	append(file, B_HOST_TO_BENDIAN_INT64(0));
	append(file, B_HOST_TO_BENDIAN_INT64(0));
	file += info + packages;

	std::string path = sDirectory + "/" + name;
	BFile output(path.c_str(), B_READ_WRITE | B_CREATE_FILE | B_ERASE_FILE);
	if (output.InitCheck() != B_OK
		|| output.Write(file.data(), file.size()) != (ssize_t)file.size()) {
		printf("FAIL: could not write %s\n", path.c_str());
		sFailures++;
	}
	return path;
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


static status_t
readRepositoryThread(void* data)
{
	return readRepository(*(std::string*)data);
}


static void
testRepositories()
{
	BMessage archive = repositoryInfoArchive();
	ssize_t size = archive.FlattenedSize();
	Bytes native(size, '\0');
	archive.Flatten(&native[0], size);
	status_t error = readRepository(writeRepository("native.hpkr", native));
	check(error == B_OK, "a repository with a native info archive is read",
		error);

	// the same info marked as passed by area (with no area: a real area id
	// would make Unflatten() take over that area)
	Bytes byArea = native;
	int32 flags;
	memcpy(&flags, &byArea[2 * sizeof(int32)], sizeof(flags));
	putInt32(byArea, 2 * sizeof(int32), flags | 0x0080);	// PASS_BY_AREA
	putInt32(byArea, 5 * sizeof(int32), -1);		// message_area
	error = readRepository(writeRepository("by_area.hpkr", byArea));
	check(error != B_OK, "a repository info marked as passed by area is "
		"rejected", error);

	// the same info as a KMessage
	KMessage kMessage;
	error = ::BPrivate::MessageAdapter::ConvertToKMessage(&archive, kMessage);
	if (error == B_OK) {
		error = readRepository(writeRepository("kmessage.hpkr",
			Bytes((const char*)kMessage.Buffer(), kMessage.ContentSize())));
	}
	check(error != B_OK, "a repository with a KMessage info archive is "
		"rejected", error);

	// a deeply nested KMessage, read with HaikuDepot's worker stack size
	std::string path = writeRepository("nested.hpkr", nestedKMessage(20000));
	thread_id thread = spawn_thread(&readRepositoryThread, "read repository",
		B_NORMAL_PRIORITY, &path);
	// (threads get a 256 KB stack by default)
	error = thread;
	if (thread >= 0) {
		resume_thread(thread);
		status_t result;
		wait_for_thread(thread, &result);
		error = result;
	}
	check(error != B_OK, "a repository with a KMessage info nested 20000 "
		"levels deep is rejected", error);
}


int
main()
{
	// unbuffered, so that the checks before a crash are seen
	setvbuf(stdout, NULL, _IONBF, 0);

	char directory[] = "/tmp/untrusted_input_test.XXXXXX";
	if (mkdtemp(directory) == NULL) {
		perror("mkdtemp");
		return 1;
	}
	sDirectory = directory;

	testV1Data();
	testMessages();
	testRepositoryInfo();
	testRepositories();

	std::string command = "rm -rf " + sDirectory;
	system(command.c_str());

	if (sFailures > 0) {
		printf("%d check(s) failed\n", sFailures);
		return 1;
	}
	printf("all checks passed\n");
	return 0;
}
