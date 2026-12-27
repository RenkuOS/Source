/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */


#include <stdio.h>
#include <sys/stat.h>
#include <unistd.h>

#include <File.h>
#include <PlainTextCatalog.h>

#include <TestSuiteAddon.h>
#include <cppunit/TestFixture.h>
#include <cppunit/extensions/HelperMacros.h>


using BPrivate::PlainTextCatalog;


static const char* kSignature = "x-vnd.test-catkeys";


class PlainTextCatalogTest : public CppUnit::TestFixture {
	CPPUNIT_TEST_SUITE(PlainTextCatalogTest);
	CPPUNIT_TEST(WriteRead_IDKeys_KeepsEveryID);
	CPPUNIT_TEST(ReadFromFile_NoFinalNewline_Loads);
	CPPUNIT_TEST(ReadFromFile_HeaderWithoutNewline_Loads);
	CPPUNIT_TEST(ReadFromFile_EmptyLastTranslationNoNewline_Loads);
	CPPUNIT_TEST(ReadFromFile_BadIDMarker_IsOrdinaryKey);
	CPPUNIT_TEST_SUITE_END();

public:
	void setUp()
	{
		snprintf(fDir, sizeof(fDir), "/tmp/PlainTextCatalogTest-%d",
			(int)getpid());
		mkdir(fDir, 0755);
		snprintf(fPath, sizeof(fPath), "%s/test.catkeys", fDir);
	}

	void tearDown()
	{
		unlink(fPath);
		rmdir(fDir);
	}

	void WriteRead_IDKeys_KeepsEveryID()
	{
		{
			PlainTextCatalog catalog(fPath, kSignature, "de");
			CPPUNIT_ASSERT_EQUAL(B_OK, catalog.SetString(12345, "eins"));
			CPPUNIT_ASSERT_EQUAL(B_OK, catalog.SetString(678, "zwei"));
			CPPUNIT_ASSERT_EQUAL(B_OK,
				catalog.SetString("house", "Haus", "ctx"));
			CPPUNIT_ASSERT_EQUAL(B_OK, catalog.WriteToFile());
		}

		PlainTextCatalog catalog(fPath, kSignature, "de");
		CPPUNIT_ASSERT_EQUAL(B_OK, catalog.ReadFromFile());
		CPPUNIT_ASSERT_EQUAL((int32)3, catalog.CountItems());
		CPPUNIT_ASSERT_EQUAL(BString("eins"),
			BString(catalog.GetString((uint32)12345)));
		CPPUNIT_ASSERT_EQUAL(BString("zwei"),
			BString(catalog.GetString((uint32)678)));
		CPPUNIT_ASSERT_EQUAL(BString("Haus"),
			BString(catalog.GetString("house", "ctx")));
	}

	void ReadFromFile_NoFinalNewline_Loads()
	{
		{
			PlainTextCatalog catalog(fPath, kSignature, "de");
			CPPUNIT_ASSERT_EQUAL(B_OK,
				catalog.SetString("house", "Haus", "ctx"));
			CPPUNIT_ASSERT_EQUAL(B_OK, catalog.WriteToFile());
		}
		_RemoveFinalNewline();

		PlainTextCatalog catalog(fPath, kSignature, "de");
		CPPUNIT_ASSERT_EQUAL(B_OK, catalog.ReadFromFile());
		CPPUNIT_ASSERT_EQUAL(BString("Haus"),
			BString(catalog.GetString("house", "ctx")));
	}

	void ReadFromFile_HeaderWithoutNewline_Loads()
	{
		{
			PlainTextCatalog catalog(fPath, kSignature, "de");
			CPPUNIT_ASSERT_EQUAL(B_OK, catalog.WriteToFile());
		}
		_RemoveFinalNewline();

		PlainTextCatalog catalog(fPath, kSignature, "de");
		CPPUNIT_ASSERT_EQUAL(B_OK, catalog.ReadFromFile());
		CPPUNIT_ASSERT_EQUAL((int32)0, catalog.CountItems());
	}

	void ReadFromFile_EmptyLastTranslationNoNewline_Loads()
	{
		// collectcatkeys writes ID keys with an empty translation
		{
			PlainTextCatalog catalog(fPath, kSignature, "de");
			CPPUNIT_ASSERT_EQUAL(B_OK, catalog.SetString(12345, ""));
			CPPUNIT_ASSERT_EQUAL(B_OK, catalog.WriteToFile());
		}
		_RemoveFinalNewline();

		PlainTextCatalog catalog(fPath, kSignature, "de");
		// the fingerprint check fails unless the key is CatKey(12345) again
		CPPUNIT_ASSERT_EQUAL(B_OK, catalog.ReadFromFile());
		CPPUNIT_ASSERT_EQUAL((int32)1, catalog.CountItems());
	}

	void ReadFromFile_BadIDMarker_IsOrdinaryKey()
	{
		// A comment that only looks like the ID marker stays a comment
		static const char* kComments[] = {
			"B_TRANSLATE_ID:4294967296",
			"B_TRANSLATE_ID:-1",
			"B_TRANSLATE_ID: 7",
		};
		{
			PlainTextCatalog catalog(fPath, kSignature, "de");
			for (int i = 0; i < 3; i++) {
				CPPUNIT_ASSERT_EQUAL(B_OK,
					catalog.SetString("", "x", "", kComments[i]));
			}
			CPPUNIT_ASSERT_EQUAL(B_OK, catalog.WriteToFile());
		}

		PlainTextCatalog catalog(fPath, kSignature, "de");
		CPPUNIT_ASSERT_EQUAL(B_OK, catalog.ReadFromFile());
		CPPUNIT_ASSERT_EQUAL((int32)3, catalog.CountItems());
	}

private:
	void _RemoveFinalNewline()
	{
		BFile file(fPath, B_READ_WRITE);
		off_t size;
		CPPUNIT_ASSERT_EQUAL(B_OK, file.GetSize(&size));
		char last;
		CPPUNIT_ASSERT_EQUAL((ssize_t)1, file.ReadAt(size - 1, &last, 1));
		CPPUNIT_ASSERT_EQUAL('\n', last);
		CPPUNIT_ASSERT_EQUAL(B_OK, file.SetSize(size - 1));
	}

private:
	char	fDir[64];
	char	fPath[96];
};


CPPUNIT_TEST_SUITE_NAMED_REGISTRATION(PlainTextCatalogTest,
	getTestSuiteName());
