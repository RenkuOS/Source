/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */


#include <FormattingConventions.h>

#include <TestSuiteAddon.h>
#include <cppunit/TestFixture.h>
#include <cppunit/extensions/HelperMacros.h>


class FormattingConventionsTest : public CppUnit::TestFixture {
	CPPUNIT_TEST_SUITE(FormattingConventionsTest);
	CPPUNIT_TEST(CopyConstructor_KeepsDateTimeFormats);
	CPPUNIT_TEST(Use24HourClock_German_StaysTrue);
	CPPUNIT_TEST(SetExplicitUse24HourClock_ChangesDateTimeFormat);
	CPPUNIT_TEST(SetExplicitTimeFormat_ChangesClock);
	CPPUNIT_TEST_SUITE_END();

public:
	void CopyConstructor_KeepsDateTimeFormats()
	{
		BFormattingConventions original("en_US");
		original.SetExplicitDateTimeFormat(B_SHORT_DATE_FORMAT,
			B_SHORT_TIME_FORMAT, "yyyy-MM-dd HH:mm");

		BFormattingConventions copy(original);

		BString format;
		copy.GetDateTimeFormat(B_SHORT_DATE_FORMAT, B_SHORT_TIME_FORMAT,
			format);
		CPPUNIT_ASSERT_EQUAL(BString("yyyy-MM-dd HH:mm"), format);
	}

	void Use24HourClock_German_StaysTrue()
	{
		BFormattingConventions conventions("de_DE");

		CPPUNIT_ASSERT(conventions.Use24HourClock());
		CPPUNIT_ASSERT(conventions.Use24HourClock());
	}

	void SetExplicitUse24HourClock_ChangesDateTimeFormat()
	{
		BFormattingConventions conventions("en_US");

		BString natural;
		conventions.GetDateTimeFormat(B_SHORT_DATE_FORMAT,
			B_SHORT_TIME_FORMAT, natural);
		CPPUNIT_ASSERT(natural.FindFirst('a') >= 0);

		conventions.SetExplicitUse24HourClock(true);
		BString format;
		conventions.GetDateTimeFormat(B_SHORT_DATE_FORMAT,
			B_SHORT_TIME_FORMAT, format);
		CPPUNIT_ASSERT(format.FindFirst('a') < 0);
		CPPUNIT_ASSERT(format.FindFirst('H') >= 0);

		conventions.UnsetExplicitUse24HourClock();
		conventions.GetDateTimeFormat(B_SHORT_DATE_FORMAT,
			B_SHORT_TIME_FORMAT, format);
		CPPUNIT_ASSERT_EQUAL(natural, format);
	}

	void SetExplicitTimeFormat_ChangesClock()
	{
		BFormattingConventions conventions("de_DE");
		CPPUNIT_ASSERT(conventions.Use24HourClock());
		BString format;
		conventions.GetTimeFormat(B_SHORT_TIME_FORMAT, format);
		CPPUNIT_ASSERT(format.FindFirst('H') >= 0);
		conventions.GetDateTimeFormat(B_SHORT_DATE_FORMAT,
			B_SHORT_TIME_FORMAT, format);
		CPPUNIT_ASSERT(format.FindFirst('H') >= 0);

		// The medium time format decides which clock is used, so all formats
		// have to follow it.
		conventions.SetExplicitTimeFormat(B_MEDIUM_TIME_FORMAT, "h:mm:ss a");
		CPPUNIT_ASSERT(!conventions.Use24HourClock());
		conventions.GetTimeFormat(B_SHORT_TIME_FORMAT, format);
		CPPUNIT_ASSERT(format.FindFirst('a') >= 0);
		conventions.GetDateTimeFormat(B_SHORT_DATE_FORMAT,
			B_SHORT_TIME_FORMAT, format);
		CPPUNIT_ASSERT(format.FindFirst('a') >= 0);
	}
};


CPPUNIT_TEST_SUITE_NAMED_REGISTRATION(FormattingConventionsTest,
	getTestSuiteName());
