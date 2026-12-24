/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */


#include <string.h>

#include <DateFormat.h>
#include <DateTimeFormat.h>
#include <FormattingConventions.h>
#include <Language.h>
#include <TimeFormat.h>

#include <TestSuiteAddon.h>
#include <cppunit/TestFixture.h>
#include <cppunit/extensions/HelperMacros.h>


// Tests for the Format(char* buffer, size_t maxSize, ...) overloads: the
// result must always be NUL-terminated within maxSize, nothing may be
// written past it, and B_BAD_VALUE must be returned when it did not fit.


static const time_t kTestTime = 1767225600;
	// 2026-01-01 00:00:00 UTC
static const char kGuard = '\x7f';
static const size_t kBufferSize = 128;


enum FormatterKind {
	kDateFormatter,
	kTimeFormatter,
	kDateTimeFormatter
};


class FormatBufferTest : public CppUnit::TestFixture {
	CPPUNIT_TEST_SUITE(FormatBufferTest);
	CPPUNIT_TEST(EnUS_DateFormat_RespectsMaxSize);
	CPPUNIT_TEST(EnUS_TimeFormat_RespectsMaxSize);
	CPPUNIT_TEST(EnUS_DateTimeFormat_RespectsMaxSize);
	CPPUNIT_TEST(Ar_DateFormat_RespectsMaxSize);
	CPPUNIT_TEST(Ar_TimeFormat_RespectsMaxSize);
	CPPUNIT_TEST(Ar_DateTimeFormat_RespectsMaxSize);
	CPPUNIT_TEST_SUITE_END();

	ssize_t _Format(FormatterKind kind, const BLanguage& language,
		const BFormattingConventions& conventions, char* buffer,
		size_t maxSize)
	{
		switch (kind) {
			case kDateFormatter:
				return BDateFormat(language, conventions).Format(buffer,
					maxSize, kTestTime, B_MEDIUM_DATE_FORMAT);
			case kTimeFormatter:
				return BTimeFormat(language, conventions).Format(buffer,
					maxSize, kTestTime, B_MEDIUM_TIME_FORMAT);
			case kDateTimeFormatter:
				return BDateTimeFormat(language, conventions).Format(buffer,
					maxSize, kTestTime, B_MEDIUM_DATE_FORMAT,
					B_MEDIUM_TIME_FORMAT);
		}
		return B_ERROR;
	}

	status_t _Format(FormatterKind kind, const BLanguage& language,
		const BFormattingConventions& conventions, BString& string)
	{
		switch (kind) {
			case kDateFormatter:
				return BDateFormat(language, conventions).Format(string,
					kTestTime, B_MEDIUM_DATE_FORMAT);
			case kTimeFormatter:
				return BTimeFormat(language, conventions).Format(string,
					kTestTime, B_MEDIUM_TIME_FORMAT);
			case kDateTimeFormatter:
				return BDateTimeFormat(language, conventions).Format(string,
					kTestTime, B_MEDIUM_DATE_FORMAT, B_MEDIUM_TIME_FORMAT);
		}
		return B_ERROR;
	}

	// Formats into a buffer of maxSize bytes followed by guard bytes and
	// checks the result. Returns what Format() returned.
	ssize_t _FormatChecked(FormatterKind kind, const BLanguage& language,
		const BFormattingConventions& conventions, const BString& expected,
		size_t maxSize)
	{
		char buffer[kBufferSize];
		memset(buffer, kGuard, sizeof(buffer));

		ssize_t result = _Format(kind, language, conventions, buffer, maxSize);

		for (size_t i = maxSize; i < sizeof(buffer); i++)
			CPPUNIT_ASSERT_EQUAL_MESSAGE("wrote past maxSize", kGuard,
				buffer[i]);

		size_t length = strnlen(buffer, maxSize);
		CPPUNIT_ASSERT_MESSAGE("not NUL-terminated within maxSize",
			length < maxSize);

		// What is there is a prefix of the full string that does not end
		// in the middle of a UTF-8 character.
		CPPUNIT_ASSERT(length <= (size_t)expected.Length());
		CPPUNIT_ASSERT_EQUAL(0, memcmp(buffer, expected.String(), length));
		CPPUNIT_ASSERT_MESSAGE("cut a UTF-8 character",
			(expected.String()[length] & 0xc0) != 0x80);

		return result;
	}

	void _Test(FormatterKind kind, const char* lang, const char* conv)
	{
		BLanguage language(lang);
		BFormattingConventions conventions(conv);

		BString expected;
		CPPUNIT_ASSERT_EQUAL(B_OK, _Format(kind, language, conventions,
			expected));
		size_t length = expected.Length();
		CPPUNIT_ASSERT(length + 1 < kBufferSize);

		// Exactly fits with the terminating NUL
		CPPUNIT_ASSERT_EQUAL((ssize_t)length, _FormatChecked(kind, language,
			conventions, expected, length + 1));

		// Every shorter size: from exactly the text with no room for the
		// NUL down to cuts at every byte, some inside a UTF-8 character
		for (size_t maxSize = 1; maxSize <= length; maxSize++) {
			CPPUNIT_ASSERT_EQUAL((ssize_t)B_BAD_VALUE, _FormatChecked(kind,
				language, conventions, expected, maxSize));
		}
	}

public:
	void EnUS_DateFormat_RespectsMaxSize()
	{
		_Test(kDateFormatter, "en", "en_US");
	}

	void EnUS_TimeFormat_RespectsMaxSize()
	{
		_Test(kTimeFormatter, "en", "en_US");
	}

	void EnUS_DateTimeFormat_RespectsMaxSize()
	{
		_Test(kDateTimeFormatter, "en", "en_US");
	}

	void Ar_DateFormat_RespectsMaxSize()
	{
		_Test(kDateFormatter, "ar", "ar");
	}

	void Ar_TimeFormat_RespectsMaxSize()
	{
		_Test(kTimeFormatter, "ar", "ar");
	}

	void Ar_DateTimeFormat_RespectsMaxSize()
	{
		_Test(kDateTimeFormatter, "ar", "ar");
	}
};


CPPUNIT_TEST_SUITE_NAMED_REGISTRATION(FormatBufferTest, getTestSuiteName());
