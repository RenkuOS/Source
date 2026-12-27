/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */


#include <Language.h>
#include <TimeZone.h>

#include <TestSuiteAddon.h>
#include <cppunit/TestFixture.h>
#include <cppunit/extensions/HelperMacros.h>


class TimeZoneTest : public CppUnit::TestFixture {
	CPPUNIT_TEST_SUITE(TimeZoneTest);
	CPPUNIT_TEST(SetLanguage_KeepsID);
	CPPUNIT_TEST(SetLanguage_NameIsTranslated);
	CPPUNIT_TEST(UnknownID_InitCheck_ReturnsNameNotFound);
	CPPUNIT_TEST(SelfAssignment_KeepsZone);
	CPPUNIT_TEST_SUITE_END();

public:
	void SetLanguage_KeepsID()
	{
		BTimeZone timeZone("Europe/Berlin");
		BLanguage german("de");

		CPPUNIT_ASSERT_EQUAL(B_OK, timeZone.SetLanguage(&german));
		CPPUNIT_ASSERT_EQUAL(BString("Europe/Berlin"), timeZone.ID());
		CPPUNIT_ASSERT_EQUAL(B_OK, timeZone.SetLanguage(&german));
		CPPUNIT_ASSERT_EQUAL(BString("Europe/Berlin"), timeZone.ID());
	}

	void SetLanguage_NameIsTranslated()
	{
		BLanguage english("en");
		BLanguage german("de");
		BTimeZone timeZone("Europe/Berlin", &english);
		BTimeZone germanTimeZone("Europe/Berlin", &german);

		BString englishName = timeZone.Name();
		BString englishShortName = timeZone.ShortName();
		CPPUNIT_ASSERT(englishName.Length() > 0);

		timeZone.SetLanguage(&german);
		CPPUNIT_ASSERT_EQUAL(germanTimeZone.Name(), timeZone.Name());
		CPPUNIT_ASSERT_EQUAL(germanTimeZone.ShortName(), timeZone.ShortName());

		timeZone.SetLanguage(&english);
		CPPUNIT_ASSERT_EQUAL(englishName, timeZone.Name());
		CPPUNIT_ASSERT_EQUAL(englishShortName, timeZone.ShortName());
	}

	void UnknownID_InitCheck_ReturnsNameNotFound()
	{
		BTimeZone known("Europe/Berlin");
		CPPUNIT_ASSERT_EQUAL(B_OK, known.InitCheck());

		BTimeZone unknown("Mars/Olympus_Mons");
		CPPUNIT_ASSERT_EQUAL(B_NAME_NOT_FOUND, unknown.InitCheck());
		CPPUNIT_ASSERT_EQUAL(0, unknown.OffsetFromGMT());

		CPPUNIT_ASSERT_EQUAL(B_NAME_NOT_FOUND, known.SetTo("Mars/Olympus_Mons"));
		CPPUNIT_ASSERT_EQUAL(B_OK, known.SetTo("Asia/Tokyo"));
		CPPUNIT_ASSERT_EQUAL(BString("Asia/Tokyo"), known.ID());
	}

	void SelfAssignment_KeepsZone()
	{
		BLanguage english("en");
		BTimeZone timeZone("Asia/Tokyo", &english);
		BString name = timeZone.Name();
		BTimeZone& alias = timeZone;

		timeZone = alias;

		CPPUNIT_ASSERT_EQUAL(BString("Asia/Tokyo"), timeZone.ID());
		CPPUNIT_ASSERT_EQUAL(9 * 3600, timeZone.OffsetFromGMT());
		CPPUNIT_ASSERT_EQUAL(name, timeZone.Name());
		BTimeZone copy("Europe/Berlin", &english);
		copy = timeZone;
		CPPUNIT_ASSERT_EQUAL(BString("Asia/Tokyo"), copy.ID());
		CPPUNIT_ASSERT_EQUAL(name, copy.Name());
	}
};


CPPUNIT_TEST_SUITE_NAMED_REGISTRATION(TimeZoneTest, getTestSuiteName());
