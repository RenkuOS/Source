/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */


//!	BResources on resource files that are damaged or crafted on purpose.


#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include <string>
#include <vector>

#include <ByteOrder.h>
#include <File.h>
#include <Resources.h>

#include <ResourcesDefs.h>

#include <TestSuiteAddon.h>
#include <cppunit/TestFixture.h>
#include <cppunit/extensions/HelperMacros.h>


static const char* kDamagedFile = "/tmp/damaged-resources-test-file";
static const type_code kVersionInfoType = 'APPV';


struct CraftedResource {
	type_code	type;
	int32		id;
	const void*	data;
	uint32		size;
	const char*	name;
};


/*!	Builds an x86 resource file the way ResourceFile writes one: header,
	index section, unknown section, data, and one info block per resource.
	With \a otherByteOrder every integer is byte-swapped, so the file
	reads as if it came from a machine of the other byte order.
*/
class CraftedResourceFile {
public:
	CraftedResourceFile(const CraftedResource* resources, int32 count,
		bool otherByteOrder)
		:
		fOtherByteOrder(otherByteOrder)
	{
		uint32 indexSectionSize = kResourceIndexSectionHeaderSize
			+ count * kResourceIndexEntrySize;
		indexSectionSize = (indexSectionSize + kResourceIndexSectionAlignment
			- 1) / kResourceIndexSectionAlignment
			* kResourceIndexSectionAlignment;
		uint32 unknownSectionOffset
			= kResourceIndexSectionOffset + indexSectionSize;
		uint32 dataOffset = unknownSectionOffset + kUnknownResourceSectionSize;
		uint32 dataSize = 0;
		for (int32 i = 0; i < count; i++)
			dataSize += resources[i].size;
		uint32 infoTableOffset = dataOffset + dataSize;
		uint32 infoTableSize = count
			* (kMinResourceInfoBlockSize + kResourceInfoSeparatorSize);
		for (int32 i = 0; i < count; i++) {
			if (resources[i].name != NULL)
				infoTableSize += strlen(resources[i].name) + 1;
		}
		fDataOffset = dataOffset;
		fInfoTableEnd = infoTableOffset + infoTableSize;

		fData.resize(kX86ResourcesOffset + infoTableOffset + infoTableSize);
		memcpy(&fData[0], kX86ResourceFileMagic, 4);

		// The unused parts of the index section hold a fill pattern; the
		// reader stops at the first index entry that matches it.
		for (uint32 offset = kResourceIndexSectionOffset;
				offset < unknownSectionOffset; offset += 4) {
			Put32(offset, kUnusedResourceDataPattern[(offset / 4) % 3]);
		}

		// header
		Put32(0, kResourcesHeaderMagic);
		Put32(4, count);
		Put32(8, kResourceIndexSectionOffset);
		Put32(12, kResourceIndexSectionOffset + indexSectionSize);

		// index section header
		uint32 index = kResourceIndexSectionOffset;
		Put32(index, kResourceIndexSectionOffset);
		Put32(index + 4, indexSectionSize);
		Put32(index + 12, unknownSectionOffset);
		Put32(index + 16, kUnknownResourceSectionSize);
		Put32(index + 120, infoTableOffset);
		Put32(index + 124, infoTableSize);

		// index entries and data
		uint32 entry = index + kResourceIndexSectionHeaderSize;
		uint32 offset = dataOffset;
		for (int32 i = 0; i < count; i++) {
			Put32(entry, offset);
			Put32(entry + 4, resources[i].size);
			Put32(entry + 8, 0);
			if (resources[i].size > 0) {
				memcpy(&fData[kX86ResourcesOffset + offset], resources[i].data,
					resources[i].size);
			}
			entry += kResourceIndexEntrySize;
			offset += resources[i].size;
		}

		// info table: type, ID, index, name, separator
		uint32 info = infoTableOffset;
		for (int32 i = 0; i < count; i++) {
			uint16 nameSize = resources[i].name != NULL
				? strlen(resources[i].name) + 1 : 0;
			Put32(info, resources[i].type);
			Put32(info + 4, resources[i].id);
			Put32(info + 8, i + 1);
			Put16(info + 12, nameSize);
			if (nameSize > 0) {
				memcpy(&fData[kX86ResourcesOffset + info + 14],
					resources[i].name, nameSize);
			}
			info += 14 + nameSize;
			Put32(info, 0xffffffff);
			Put32(info + 4, 0xffffffff);
			info += kResourceInfoSeparatorSize;
		}
	}

	// Offsets of parts of the file to damage, relative to the start of
	// the resources, as Put32() takes them.

	static uint32 IndexEntryOffset(int32 index)
	{
		return kResourceIndexSectionOffset + kResourceIndexSectionHeaderSize
			+ index * kResourceIndexEntrySize;
	}

	static uint32 InfoTableSizeOffset()
	{
		return kResourceIndexSectionOffset + 124;
	}

	uint32 DataOffset() const
	{
		return fDataOffset;
	}

	uint32 InfoTableEnd() const
	{
		return fInfoTableEnd;
	}

	void Put32(uint32 offset, uint32 value)
	{
		if (fOtherByteOrder)
			value = B_SWAP_INT32(value);
		memcpy(&fData[kX86ResourcesOffset + offset], &value, 4);
	}

	void Put16(uint32 offset, uint16 value)
	{
		if (fOtherByteOrder)
			value = B_SWAP_INT16(value);
		memcpy(&fData[kX86ResourcesOffset + offset], &value, 2);
	}

	void WriteTo(const char* path) const
	{
		BFile file(path, B_READ_WRITE | B_CREATE_FILE | B_ERASE_FILE);
		CPPUNIT_ASSERT_EQUAL(B_OK, file.InitCheck());
		CPPUNIT_ASSERT_EQUAL((ssize_t)fData.size(),
			file.Write(&fData[0], fData.size()));
	}

private:
	std::vector<uint8>	fData;
	bool				fOtherByteOrder;
	uint32				fDataOffset;
	uint32				fInfoTableEnd;
};


static void
exit_on_crash(int)
{
	_exit(2);
}


/*!	Runs \a function in a child process, so that a crash fails the test
	instead of taking the test runner down with it. Returns the exit
	code of the child: 0 when \a function returned, 2 when it crashed.
*/
static int
run_in_child(void (*function)())
{
	pid_t child = fork();
	if (child == 0) {
		signal(SIGSEGV, exit_on_crash);
		signal(SIGBUS, exit_on_crash);
		signal(SIGILL, exit_on_crash);
		function();
		_exit(0);
	}
	CPPUNIT_ASSERT(child > 0);

	int status;
	CPPUNIT_ASSERT_EQUAL(child, waitpid(child, &status, 0));
	CPPUNIT_ASSERT(WIFEXITED(status));
	return WEXITSTATUS(status);
}


static void
assert_runs_without_crash(void (*function)())
{
	int status = run_in_child(function);
	CPPUNIT_ASSERT_MESSAGE(status == 2 ? "crashed" : "failed", status == 0);
}


static void
load_all_resources()
{
	BFile file(kDamagedFile, B_READ_ONLY);
	BResources resources;
	if (resources.SetTo(&file) != B_OK)
		_exit(1);

	type_code type;
	int32 id;
	const char* name;
	size_t size;
	for (int32 i = 0; resources.GetResourceInfo(i, &type, &id, &name, &size);
			i++) {
		resources.LoadResource(type, id, &size);
	}
}


static void
set_to_must_fail()
{
	BFile file(kDamagedFile, B_READ_ONLY);
	BResources resources;
	if (resources.SetTo(&file) != B_IO_ERROR)
		_exit(1);
}


class DamagedResourcesTest : public CppUnit::TestFixture {
	CPPUNIT_TEST_SUITE(DamagedResourcesTest);
	CPPUNIT_TEST(OtherByteOrder_EmptyVersionInfo_LoadsWithoutCrash);
	CPPUNIT_TEST(OtherByteOrder_ShortVersionInfo_KeepsTrailingBytes);
	CPPUNIT_TEST(OtherByteOrder_AddResource_ReadsBackSameValues);
	CPPUNIT_TEST(WrappingResourceSize_SetTo_ReturnsIoError);
	CPPUNIT_TEST(WrappingInfoTableSize_SetTo_ReturnsIoError);
	CPPUNIT_TEST(InfoTableEndsInsideInfo_SetTo_ReturnsIoError);
	CPPUNIT_TEST(LongName_AddResource_ReadsBackOrFails);
	CPPUNIT_TEST_SUITE_END();

public:
	void tearDown()
	{
		unlink(kDamagedFile);
	}

	void OtherByteOrder_EmptyVersionInfo_LoadsWithoutCrash()
	{
		// An empty resource's data pointer is the ResourceItem object
		// itself: swapping 20 bytes there used to overwrite its vtable.
		const char* string = "after the version info";
		CraftedResource resources[] = {
			{ kVersionInfoType, 1, NULL, 0 },
			{ B_STRING_TYPE, 2, string, (uint32)strlen(string) + 1 },
		};
		CraftedResourceFile(resources, 2, true).WriteTo(kDamagedFile);

		assert_runs_without_crash(load_all_resources);
	}

	void OtherByteOrder_ShortVersionInfo_KeepsTrailingBytes()
	{
		// 18 bytes: four whole integers and two odd bytes. The integers
		// are swapped, the odd bytes are kept, and nothing behind the
		// resource is touched.
		uint8 data[18];
		for (int32 i = 0; i < 4; i++) {
			uint32 value = B_SWAP_INT32(i + 1);
			memcpy(data + i * 4, &value, 4);
		}
		data[16] = 0xaa;
		data[17] = 0xbb;
		CraftedResource resources[] = {
			{ kVersionInfoType, 1, data, sizeof(data) },
		};
		CraftedResourceFile(resources, 1, true).WriteTo(kDamagedFile);

		BFile file(kDamagedFile, B_READ_ONLY);
		BResources resourceFile;
		CPPUNIT_ASSERT_EQUAL(B_OK, resourceFile.SetTo(&file));
		size_t size = 0;
		const uint8* loaded = (const uint8*)resourceFile.LoadResource(
			kVersionInfoType, 1, &size);
		CPPUNIT_ASSERT(loaded != NULL);
		CPPUNIT_ASSERT_EQUAL(sizeof(data), size);

		uint32 values[4];
		memcpy(values, loaded, sizeof(values));
		for (int32 i = 0; i < 4; i++)
			CPPUNIT_ASSERT(values[i] == (uint32)(i + 1));
		char message[64];
		snprintf(message, sizeof(message),
			"odd bytes are %02x %02x, should be aa bb", loaded[16], loaded[17]);
		CPPUNIT_ASSERT_MESSAGE(message,
			loaded[16] == 0xaa && loaded[17] == 0xbb);
	}

	void OtherByteOrder_AddResource_ReadsBackSameValues()
	{
		// Writing to a file of the other byte order must give a file that
		// reads back the same values: the old one and the new one.
		const int32 oldValue = 0x11223344;
		const int32 newValue = 0x55667788;
		int32 stored = B_SWAP_INT32(oldValue);
		CraftedResource resources[] = {
			{ B_INT32_TYPE, 1, &stored, sizeof(stored) },
		};
		CraftedResourceFile(resources, 1, true).WriteTo(kDamagedFile);

		{
			BFile file(kDamagedFile, B_READ_WRITE);
			BResources resourceFile;
			CPPUNIT_ASSERT_EQUAL(B_OK, resourceFile.SetTo(&file));
			CPPUNIT_ASSERT_EQUAL(B_OK, resourceFile.AddResource(B_INT32_TYPE,
				2, &newValue, sizeof(newValue)));
			CPPUNIT_ASSERT_EQUAL(B_OK, resourceFile.Sync());
		}

		BFile file(kDamagedFile, B_READ_ONLY);
		BResources resourceFile;
		CPPUNIT_ASSERT_EQUAL(B_OK, resourceFile.SetTo(&file));
		for (int32 id = 1; id <= 2; id++) {
			size_t size = 0;
			const void* data = resourceFile.LoadResource(B_INT32_TYPE, id,
				&size);
			CPPUNIT_ASSERT(data != NULL);
			CPPUNIT_ASSERT(size == sizeof(int32));
			int32 value;
			memcpy(&value, data, sizeof(value));
			int32 expected = id == 1 ? oldValue : newValue;
			char message[64];
			snprintf(message, sizeof(message), "resource %" B_PRId32
				" reads 0x%08" B_PRIx32 ", should be 0x%08" B_PRIx32, id,
				value, expected);
			CPPUNIT_ASSERT_MESSAGE(message, value == expected);
		}
	}

	void WrappingResourceSize_SetTo_ReturnsIoError()
	{
		// offset + size wraps around to 4 in 32 bits: a 4 GB resource in
		// a 2 KB file used to be accepted.
		const char* string = "a string";
		CraftedResource resources[] = {
			{ B_STRING_TYPE, 1, string, (uint32)strlen(string) + 1 },
		};
		CraftedResourceFile crafted(resources, 1, false);
		crafted.Put32(CraftedResourceFile::IndexEntryOffset(0) + 4,
			0 - crafted.DataOffset() + 4);
		crafted.WriteTo(kDamagedFile);

		BFile file(kDamagedFile, B_READ_ONLY);
		BResources resourceFile;
		status_t error = resourceFile.SetTo(&file);
		if (error == B_OK) {
			const char* name;
			size_t size = 0;
			resourceFile.GetResourceInfo(B_STRING_TYPE, 1, &name, &size);
			char message[64];
			snprintf(message, sizeof(message),
				"accepted a resource of %zu bytes", size);
			CPPUNIT_FAIL(message);
		}
		CPPUNIT_ASSERT_EQUAL(B_IO_ERROR, error);
	}

	void WrappingInfoTableSize_SetTo_ReturnsIoError()
	{
		// info table offset + size wraps around in 32 bits: this used to
		// try to allocate almost 4 GB for the table.
		const char* string = "a string";
		CraftedResource resources[] = {
			{ B_STRING_TYPE, 1, string, (uint32)strlen(string) + 1 },
		};
		CraftedResourceFile crafted(resources, 1, false);
		crafted.Put32(CraftedResourceFile::InfoTableSizeOffset(),
			0 - crafted.DataOffset());
		crafted.WriteTo(kDamagedFile);

		BFile file(kDamagedFile, B_READ_ONLY);
		BResources resourceFile;
		CPPUNIT_ASSERT_EQUAL(B_IO_ERROR, resourceFile.SetTo(&file));
	}

	void InfoTableEndsInsideInfo_SetTo_ReturnsIoError()
	{
		// The table ends 8 bytes after the first info, which is not a
		// separator: there is no room for another info. Reading its name
		// size used to read 2 bytes past the table, which only crashes
		// under the guarded heap (MALLOC_DEBUG=g); the name makes the
		// table 32 bytes long, so that it ends at the guard page.
		const char* string = "a string";
		CraftedResource resources[] = {
			{ B_STRING_TYPE, 1, string, (uint32)strlen(string) + 1,
				"123456789" },
		};
		CraftedResourceFile crafted(resources, 1, false);
		crafted.Put32(crafted.InfoTableEnd() - 8, 0x01010101);
		crafted.Put32(crafted.InfoTableEnd() - 4, 0x01010101);
		crafted.WriteTo(kDamagedFile);

		assert_runs_without_crash(set_to_must_fail);
	}

	void LongName_AddResource_ReadsBackOrFails()
	{
		// The info table stores a name's size, null included, in 16 bits:
		// a name of 65534 characters fits, a longer one used to be written
		// with a wrong size and made the whole file unreadable.
		unlink(kDamagedFile);
		for (int32 length = UINT16_MAX - 1; length <= UINT16_MAX;
				length++) {
			std::string name(length, 'n');
			status_t error;
			{
				BFile file(kDamagedFile,
					B_READ_WRITE | B_CREATE_FILE | B_ERASE_FILE);
				BResources resources;
				CPPUNIT_ASSERT_EQUAL(B_OK, resources.SetTo(&file, true));
				error = resources.AddResource(B_STRING_TYPE, 1, "x", 2,
					name.c_str());
				CPPUNIT_ASSERT_EQUAL(B_OK, resources.Sync());
			}

			BFile file(kDamagedFile, B_READ_ONLY);
			BResources resources;
			CPPUNIT_ASSERT_EQUAL(B_OK, resources.SetTo(&file));
			CPPUNIT_ASSERT_EQUAL(length < UINT16_MAX ? B_OK : B_BAD_VALUE,
				error);
			if (error == B_OK) {
				CPPUNIT_ASSERT(resources.HasResource(B_STRING_TYPE,
					name.c_str()));
			}
		}
	}
};


CPPUNIT_TEST_SUITE_NAMED_REGISTRATION(DamagedResourcesTest,
	getTestSuiteName());
