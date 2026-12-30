/*
 * Copyright 2014, Haiku, Inc.
 * Distributed under the terms of the MIT License.
 */

#include <DateTime.h>

#include <DateFormat.h>
#include <LocaleRoster.h>

#include <TestSuiteAddon.h>
#include <cppunit/TestFixture.h>
#include <cppunit/TestSuite.h>
#include <cppunit/extensions/HelperMacros.h>


class DateTimeTest : public CppUnit::TestFixture {
	CPPUNIT_TEST_SUITE(DateTimeTest);
	CPPUNIT_TEST(NotEqual_DiffersInDateOrTime);
	CPPUNIT_TEST(AddYears_IntoGregorianGap_StaysValid);
	CPPUNIT_TEST(SetToMinusOne_IsValidAndReturnsCorrectProperties);
	CPPUNIT_TEST(LongMonthName_ReturnsFullName);
	CPPUNIT_TEST(LongDayName_ReturnsFullName);
	CPPUNIT_TEST_SUITE_END();

public:
	void NotEqual_DiffersInDateOrTime()
	{
		BDateTime a(BDate(2026, 12, 25), BTime(10, 0, 0));
		BDateTime sameDay(BDate(2026, 12, 25), BTime(11, 0, 0));
		BDateTime sameTime(BDate(2026, 12, 26), BTime(10, 0, 0));
		BDateTime both(BDate(2026, 12, 26), BTime(11, 0, 0));

		CPPUNIT_ASSERT(!(a != a));
		CPPUNIT_ASSERT(a != sameDay);
		CPPUNIT_ASSERT(a != sameTime);
		CPPUNIT_ASSERT(a != both);
		CPPUNIT_ASSERT(!(a == sameDay));
	}

	void AddYears_IntoGregorianGap_StaysValid()
	{
		// 5 to 14 October 1582 do not exist; AddMonths() and AddDays()
		// already step over them
		BDate forward(1581, 10, 10);
		forward.AddYears(1);
		CPPUNIT_ASSERT(forward.IsValid());
		CPPUNIT_ASSERT(forward == BDate(1582, 10, 15));

		BDate backward(1583, 10, 10);
		backward.AddYears(-1);
		CPPUNIT_ASSERT(backward.IsValid());
		CPPUNIT_ASSERT(backward == BDate(1582, 10, 4));
	}

	void SetToMinusOne_IsValidAndReturnsCorrectProperties()
	{
		BDateTime dateTime;

		// Should be just one second before epoch
		dateTime.SetTime_t(-1);

		CPPUNIT_ASSERT(dateTime.IsValid());
		CPPUNIT_ASSERT_EQUAL(59, dateTime.Time().Second());
		CPPUNIT_ASSERT_EQUAL(59, dateTime.Time().Minute());
		CPPUNIT_ASSERT_EQUAL(23, dateTime.Time().Hour());
		CPPUNIT_ASSERT_EQUAL(31, dateTime.Date().Day());
		CPPUNIT_ASSERT_EQUAL(12, dateTime.Date().Month());
		CPPUNIT_ASSERT_EQUAL(1969, dateTime.Date().Year());
	}

	// The long names are the full ones of the default locale, "December"
	// and not "Dec" in English.
	void LongMonthName_ReturnsFullName()
	{
		BDateFormat format(BLocaleRoster::Default()->GetDefaultLocale());
		for (int32 month = 1; month <= 12; month++) {
			BString expected;
			CPPUNIT_ASSERT_EQUAL(B_OK,
				format.GetMonthName(month, expected, B_FULL_DATE_FORMAT));
			CPPUNIT_ASSERT_EQUAL(expected, BDate::LongMonthName(month));
		}
		CPPUNIT_ASSERT_EQUAL(BString(), BDate::LongMonthName(13));
	}

	void LongDayName_ReturnsFullName()
	{
		BDateFormat format(BLocaleRoster::Default()->GetDefaultLocale());
		for (int32 day = 1; day <= 7; day++) {
			BString expected;
			CPPUNIT_ASSERT_EQUAL(B_OK,
				format.GetDayName(day, expected, B_FULL_DATE_FORMAT));
			CPPUNIT_ASSERT_EQUAL(expected, BDate::LongDayName(day));
		}
		CPPUNIT_ASSERT_EQUAL(BString(), BDate::LongDayName(8));
	}
};


CPPUNIT_TEST_SUITE_NAMED_REGISTRATION(DateTimeTest, getTestSuiteName());
