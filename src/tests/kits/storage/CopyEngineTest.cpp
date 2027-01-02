/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */


#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <CopyEngine.h>
#include <DiskDeviceRoster.h>
#include <File.h>
#include <fs_volume.h>
#include <Path.h>
#include <String.h>

#include <TestSuiteAddon.h>
#include <cppunit/TestFixture.h>
#include <cppunit/extensions/HelperMacros.h>


#define TEST_DIR "/tmp/copy-engine-test"


class CopyEngineTest : public CppUnit::TestFixture {
	CPPUNIT_TEST_SUITE(CopyEngineTest);
	CPPUNIT_TEST(File_CopyEntry_CopiesData);
	CPPUNIT_TEST(ExistingFile_CopyEntry_ReturnsFileExists);
	CPPUNIT_TEST(SameFile_CopyEntry_KeepsFile);
	CPPUNIT_TEST(SameDirectory_CopyEntry_KeepsDirectory);
	CPPUNIT_TEST(ExistingDirectory_CopyEntry_MergesDirectories);
	CPPUNIT_TEST(FullVolume_CopyEntry_RemovesPartialFile);
	CPPUNIT_TEST_SUITE_END();

public:
	void setUp()
	{
		system("rm -rf " TEST_DIR);
		CPPUNIT_ASSERT_EQUAL(0, mkdir(TEST_DIR, 0755));
	}

	void tearDown()
	{
		fs_unmount_volume(TEST_DIR "/mnt", 0);
		// mkfs registered the image as a disk device; the kernel wants the
		// path normalized (/tmp is a symlink)
		BPath image(TEST_DIR "/image", NULL, true);
		if (image.InitCheck() == B_OK)
			BDiskDeviceRoster().UnregisterFileDevice(image.Path());
		system("rm -rf " TEST_DIR);
	}

	void File_CopyEntry_CopiesData()
	{
		_WriteFile(TEST_DIR "/a", "contents");
		CPPUNIT_ASSERT_EQUAL(B_OK,
			BCopyEngine().CopyEntry(TEST_DIR "/a", TEST_DIR "/b"));
		CPPUNIT_ASSERT_EQUAL(BString("contents"), _ReadFile(TEST_DIR "/b"));
	}

	void ExistingFile_CopyEntry_ReturnsFileExists()
	{
		_WriteFile(TEST_DIR "/a", "new");
		_WriteFile(TEST_DIR "/b", "old");
		CPPUNIT_ASSERT_EQUAL(B_FILE_EXISTS,
			BCopyEngine().CopyEntry(TEST_DIR "/a", TEST_DIR "/b"));
		CPPUNIT_ASSERT_EQUAL(BString("old"), _ReadFile(TEST_DIR "/b"));

		CPPUNIT_ASSERT_EQUAL(B_OK,
			BCopyEngine(BCopyEngine::UNLINK_DESTINATION).CopyEntry(
				TEST_DIR "/a", TEST_DIR "/b"));
		CPPUNIT_ASSERT_EQUAL(BString("new"), _ReadFile(TEST_DIR "/b"));
	}

	void SameFile_CopyEntry_KeepsFile()
	{
		// Copying a file onto itself used to unlink it first, and then
		// fail to open the source.
		_WriteFile(TEST_DIR "/a", "contents");
		CPPUNIT_ASSERT_EQUAL(B_BAD_VALUE,
			BCopyEngine(BCopyEngine::UNLINK_DESTINATION).CopyEntry(
				TEST_DIR "/a", TEST_DIR "/a"));
		CPPUNIT_ASSERT_EQUAL(BString("contents"), _ReadFile(TEST_DIR "/a"));

		// ... also when reached through another path
		CPPUNIT_ASSERT_EQUAL(B_BAD_VALUE,
			BCopyEngine(BCopyEngine::UNLINK_DESTINATION).CopyEntry(
				TEST_DIR "/a", TEST_DIR "/../copy-engine-test/a"));
		CPPUNIT_ASSERT_EQUAL(BString("contents"), _ReadFile(TEST_DIR "/a"));
	}

	void SameDirectory_CopyEntry_KeepsDirectory()
	{
		CPPUNIT_ASSERT_EQUAL(0, mkdir(TEST_DIR "/dir", 0755));
		_WriteFile(TEST_DIR "/dir/a", "contents");
		CPPUNIT_ASSERT_EQUAL(B_BAD_VALUE,
			BCopyEngine(BCopyEngine::COPY_RECURSIVELY
					| BCopyEngine::MERGE_EXISTING_DIRECTORIES
					| BCopyEngine::UNLINK_DESTINATION)
				.CopyEntry(TEST_DIR "/dir", TEST_DIR "/dir"));
		CPPUNIT_ASSERT_EQUAL(BString("contents"),
			_ReadFile(TEST_DIR "/dir/a"));
	}

	void ExistingDirectory_CopyEntry_MergesDirectories()
	{
		CPPUNIT_ASSERT_EQUAL(0, mkdir(TEST_DIR "/src", 0755));
		CPPUNIT_ASSERT_EQUAL(0, mkdir(TEST_DIR "/src/sub", 0755));
		_WriteFile(TEST_DIR "/src/sub/new", "new");
		CPPUNIT_ASSERT_EQUAL(0, mkdir(TEST_DIR "/dest", 0755));
		CPPUNIT_ASSERT_EQUAL(0, mkdir(TEST_DIR "/dest/sub", 0755));
		_WriteFile(TEST_DIR "/dest/sub/old", "old");

		// without the flag, the directory is in the way
		CPPUNIT_ASSERT_EQUAL(B_FILE_EXISTS,
			BCopyEngine(BCopyEngine::COPY_RECURSIVELY).CopyEntry(
				TEST_DIR "/src", TEST_DIR "/dest"));

		CPPUNIT_ASSERT_EQUAL(B_OK,
			BCopyEngine(BCopyEngine::COPY_RECURSIVELY
					| BCopyEngine::MERGE_EXISTING_DIRECTORIES)
				.CopyEntry(TEST_DIR "/src", TEST_DIR "/dest"));
		CPPUNIT_ASSERT_EQUAL(BString("new"),
			_ReadFile(TEST_DIR "/dest/sub/new"));
		CPPUNIT_ASSERT_EQUAL(BString("old"),
			_ReadFile(TEST_DIR "/dest/sub/old"));
	}

	void FullVolume_CopyEntry_RemovesPartialFile()
	{
		// A 2 MiB volume can't take a 4 MiB file.
		CPPUNIT_ASSERT(system("dd if=/dev/zero of=" TEST_DIR
			"/image bs=1k count=2048 2>/dev/null"
			" && mkfs -q -t bfs " TEST_DIR "/image full >/dev/null") == 0);
		CPPUNIT_ASSERT_EQUAL(0, mkdir(TEST_DIR "/mnt", 0755));
		CPPUNIT_ASSERT(fs_mount_volume(TEST_DIR "/mnt", TEST_DIR "/image",
			"bfs", 0, NULL) >= 0);

		BFile file(TEST_DIR "/big", B_CREATE_FILE | B_WRITE_ONLY);
		CPPUNIT_ASSERT_EQUAL(B_OK, file.InitCheck());
		char buffer[64 * 1024];
		memset(buffer, 'x', sizeof(buffer));
		for (int i = 0; i < 64; i++) {
			CPPUNIT_ASSERT_EQUAL((ssize_t)sizeof(buffer),
				file.Write(buffer, sizeof(buffer)));
		}
		file.Unset();

		CPPUNIT_ASSERT(BCopyEngine().CopyEntry(TEST_DIR "/big",
			TEST_DIR "/mnt/big") != B_OK);
		struct stat st;
		CPPUNIT_ASSERT_MESSAGE("partial copy left behind",
			lstat(TEST_DIR "/mnt/big", &st) != 0);
	}

private:
	static void _WriteFile(const char* path, const char* contents)
	{
		BFile file(path, B_CREATE_FILE | B_ERASE_FILE | B_WRITE_ONLY);
		CPPUNIT_ASSERT_EQUAL(B_OK, file.InitCheck());
		CPPUNIT_ASSERT_EQUAL((ssize_t)strlen(contents),
			file.Write(contents, strlen(contents)));
	}

	static BString _ReadFile(const char* path)
	{
		BFile file(path, B_READ_ONLY);
		if (file.InitCheck() != B_OK)
			return BString("<missing>");
		char buffer[256];
		ssize_t bytesRead = file.Read(buffer, sizeof(buffer));
		if (bytesRead < 0)
			return BString("<unreadable>");
		return BString(buffer, bytesRead);
	}
};


CPPUNIT_TEST_SUITE_NAMED_REGISTRATION(CopyEngineTest, getTestSuiteName());
