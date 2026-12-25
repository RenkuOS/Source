/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */


#include <stdio.h>
#include <sys/stat.h>
#include <unistd.h>

#include <DefaultCatalog.h>
#include <File.h>
#include <Message.h>

#include <TestSuiteAddon.h>
#include <cppunit/TestFixture.h>
#include <cppunit/extensions/HelperMacros.h>


using BPrivate::DefaultCatalog;


namespace {


// Gives the test access to what the catalog took from the file header.
class TestCatalog : public DefaultCatalog {
public:
	TestCatalog()
		:
		DefaultCatalog("", "x-vnd.test-catalog", "requested")
	{
	}

	uint32 Fingerprint() const { return fFingerprint; }
	const char* Language() const { return fLanguageName.String(); }
	const char* Signature() const { return fSignature.String(); }
};


}	// unnamed namespace


class DefaultCatalogTest : public CppUnit::TestFixture {
	CPPUNIT_TEST_SUITE(DefaultCatalogTest);
	CPPUNIT_TEST(ReadFromFile_ValidCatalog_Loads);
	CPPUNIT_TEST(ReadFromFile_NoVersionField_ReturnsError);
	CPPUNIT_TEST(ReadFromFile_TruncatedHeader_ReturnsError);
	CPPUNIT_TEST(ReadFromFile_TruncatedEntry_KeepsHeaderValues);
	CPPUNIT_TEST(ReadFromFile_AfterTruncatedEntry_LoadsOtherCatalog);
	CPPUNIT_TEST_SUITE_END();

public:
	void setUp()
	{
		snprintf(fDir, sizeof(fDir), "/tmp/DefaultCatalogTest-%d",
			(int)getpid());
		mkdir(fDir, 0755);
		snprintf(fGood, sizeof(fGood), "%s/good.catalog", fDir);
		snprintf(fOther, sizeof(fOther), "%s/other.catalog", fDir);
		snprintf(fBad, sizeof(fBad), "%s/bad.catalog", fDir);

		_WriteCatalog(fGood, "xx", "Haus", "house");
		_WriteCatalog(fOther, "yy", "Baum", "tree");
	}

	void tearDown()
	{
		unlink(fGood);
		unlink(fOther);
		unlink(fBad);
		rmdir(fDir);
	}

	void ReadFromFile_ValidCatalog_Loads()
	{
		TestCatalog catalog;
		CPPUNIT_ASSERT_EQUAL(B_OK, catalog.ReadFromFile(fGood));
		CPPUNIT_ASSERT_EQUAL(BString("xx"), BString(catalog.Language()));
		CPPUNIT_ASSERT_EQUAL(BString("Haus"),
			BString(catalog.GetString("house", "ctx")));
	}

	void ReadFromFile_NoVersionField_ReturnsError()
	{
		// a valid message, but not a catalog header
		BMessage message('nope');
		message.AddInt32("c:sz", 1);
		BFile file(fBad, B_WRITE_ONLY | B_CREATE_FILE | B_ERASE_FILE);
		CPPUNIT_ASSERT_EQUAL(B_OK, message.Flatten(&file));
		file.Unset();

		TestCatalog catalog;
		status_t status = catalog.ReadFromFile(fBad);
		CPPUNIT_ASSERT_MESSAGE("expected an error code", status < B_OK);
	}

	void ReadFromFile_TruncatedHeader_ReturnsError()
	{
		_CopyTruncated(fGood, fBad, 20);

		TestCatalog catalog;
		CPPUNIT_ASSERT(catalog.ReadFromFile(fBad) < B_OK);
		CPPUNIT_ASSERT_EQUAL(BString("requested"),
			BString(catalog.Language()));
		CPPUNIT_ASSERT_EQUAL((uint32)0, catalog.Fingerprint());
	}

	void ReadFromFile_TruncatedEntry_KeepsHeaderValues()
	{
		// cut the file a few bytes before its end, inside the only entry
		_CopyTruncated(fGood, fBad, _FileSize(fGood) - 8);

		TestCatalog catalog;
		CPPUNIT_ASSERT(catalog.ReadFromFile(fBad) < B_OK);
		CPPUNIT_ASSERT_EQUAL(BString("requested"),
			BString(catalog.Language()));
		CPPUNIT_ASSERT_EQUAL(BString("x-vnd.test-catalog"),
			BString(catalog.Signature()));
		CPPUNIT_ASSERT_EQUAL((uint32)0, catalog.Fingerprint());
		CPPUNIT_ASSERT_EQUAL((int32)0, catalog.CountItems());
	}

	void ReadFromFile_AfterTruncatedEntry_LoadsOtherCatalog()
	{
		// This is what the DefaultCatalog constructor does when it searches
		// the catalog folders: a broken catalog in one folder must not stop
		// a good one with another fingerprint in the next folder.
		_CopyTruncated(fGood, fBad, _FileSize(fGood) - 8);

		TestCatalog catalog;
		CPPUNIT_ASSERT(catalog.ReadFromFile(fBad) < B_OK);
		CPPUNIT_ASSERT_EQUAL(B_OK, catalog.ReadFromFile(fOther));
		CPPUNIT_ASSERT_EQUAL(BString("yy"), BString(catalog.Language()));
		CPPUNIT_ASSERT_EQUAL(BString("Baum"),
			BString(catalog.GetString("tree", "ctx")));
	}

private:
	void _WriteCatalog(const char* path, const char* language,
		const char* translated, const char* string)
	{
		DefaultCatalog catalog(path, "x-vnd.test-catalog", language);
		CPPUNIT_ASSERT_EQUAL(B_OK,
			catalog.SetString(string, translated, "ctx"));
		CPPUNIT_ASSERT_EQUAL(B_OK, catalog.WriteToFile());
	}

	off_t _FileSize(const char* path)
	{
		BFile file(path, B_READ_ONLY);
		off_t size = 0;
		CPPUNIT_ASSERT_EQUAL(B_OK, file.GetSize(&size));
		return size;
	}

	void _CopyTruncated(const char* from, const char* to, off_t size)
	{
		char buffer[4096];
		CPPUNIT_ASSERT(size > 0 && size < (off_t)sizeof(buffer));

		BFile source(from, B_READ_ONLY);
		CPPUNIT_ASSERT_EQUAL((ssize_t)size, source.Read(buffer, size));
		BFile target(to, B_WRITE_ONLY | B_CREATE_FILE | B_ERASE_FILE);
		CPPUNIT_ASSERT_EQUAL((ssize_t)size, target.Write(buffer, size));
	}

private:
	char	fDir[64];
	char	fGood[96];
	char	fOther[96];
	char	fBad[96];
};


CPPUNIT_TEST_SUITE_NAMED_REGISTRATION(DefaultCatalogTest, getTestSuiteName());
