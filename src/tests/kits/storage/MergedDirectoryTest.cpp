/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */


#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include <Entry.h>
#include <File.h>
#include <MergedDirectory.h>

#include <TestSuiteAddon.h>
#include <cppunit/TestFixture.h>
#include <cppunit/extensions/HelperMacros.h>


#define TEST_DIR "/tmp/merged-directory-test"


class MergedDirectoryTest : public CppUnit::TestFixture {
	CPPUNIT_TEST_SUITE(MergedDirectoryTest);
	CPPUNIT_TEST(TwoDirs_GetNextRef_ReturnsAllEntries);
	CPPUNIT_TEST(Reinitialized_GetNextRef_StartsAtFirstDir);
	CPPUNIT_TEST_SUITE_END();

public:
	void setUp()
	{
		system("rm -rf " TEST_DIR);
		CPPUNIT_ASSERT_EQUAL(0, mkdir(TEST_DIR, 0755));
		CPPUNIT_ASSERT_EQUAL(0, mkdir(TEST_DIR "/a", 0755));
		CPPUNIT_ASSERT_EQUAL(0, mkdir(TEST_DIR "/b", 0755));
		CPPUNIT_ASSERT_EQUAL(B_OK,
			BFile(TEST_DIR "/a/one", B_CREATE_FILE).InitCheck());
		CPPUNIT_ASSERT_EQUAL(B_OK,
			BFile(TEST_DIR "/b/two", B_CREATE_FILE).InitCheck());
	}

	void tearDown()
	{
		system("rm -rf " TEST_DIR);
	}

	void TwoDirs_GetNextRef_ReturnsAllEntries()
	{
		BMergedDirectory merged;
		CPPUNIT_ASSERT_EQUAL(B_OK, merged.Init());
		CPPUNIT_ASSERT_EQUAL(B_OK, merged.AddDirectory(TEST_DIR "/a"));
		CPPUNIT_ASSERT_EQUAL(B_OK, merged.AddDirectory(TEST_DIR "/b"));
		CPPUNIT_ASSERT_EQUAL(2, _CountNamedEntries(merged));
	}

	void Reinitialized_GetNextRef_StartsAtFirstDir()
	{
		// Init() used to keep the index of the directory it had read last,
		// so the first directories added afterwards were skipped.
		BMergedDirectory merged;
		CPPUNIT_ASSERT_EQUAL(B_OK, merged.Init());
		CPPUNIT_ASSERT_EQUAL(B_OK, merged.AddDirectory(TEST_DIR "/a"));
		CPPUNIT_ASSERT_EQUAL(B_OK, merged.AddDirectory(TEST_DIR "/b"));
		CPPUNIT_ASSERT_EQUAL(2, _CountNamedEntries(merged));

		CPPUNIT_ASSERT_EQUAL(B_OK, merged.Init());
		CPPUNIT_ASSERT_EQUAL(B_OK, merged.AddDirectory(TEST_DIR "/a"));
		CPPUNIT_ASSERT_EQUAL(1, _CountNamedEntries(merged));
	}

private:
	static int _CountNamedEntries(BMergedDirectory& merged)
	{
		int count = 0;
		entry_ref ref;
		while (merged.GetNextRef(&ref) == B_OK) {
			if (strcmp(ref.name, ".") != 0 && strcmp(ref.name, "..") != 0)
				count++;
		}
		return count;
	}
};


CPPUNIT_TEST_SUITE_NAMED_REGISTRATION(MergedDirectoryTest, getTestSuiteName());
