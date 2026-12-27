/*
 * Copyright 2021 Haiku, Inc.
 * Distributed under the terms of the MIT License.
 */


#include <Locale.h>
#include <NumberFormat.h>

#include <TestSuiteAddon.h>
#include <cppunit/TestFixture.h>
#include <cppunit/extensions/HelperMacros.h>


class NumberFormatTest : public CppUnit::TestFixture {
	CPPUNIT_TEST_SUITE(NumberFormatTest);
	CPPUNIT_TEST(TurkishLocale_FormatPercent_ReturnsExpected);
	CPPUNIT_TEST(EnglishLocale_FormatPercent_ReturnsExpected);
	CPPUNIT_TEST(GermanLocale_FormatPercent_ReturnsExpected);
	CPPUNIT_TEST(EnglishLocale_Format_ReturnsExpected);
	CPPUNIT_TEST(EnglishLocale_FormatIntoBuffer_ReturnsExpected);
	CPPUNIT_TEST(EnglishLocale_SetPrecision_AppliesToAllFormats);
	CPPUNIT_TEST(EnglishLocale_ParseAndSeparators_ReturnExpected);
	CPPUNIT_TEST_SUITE_END();

	void _TestGeneralPercent(const char* languageCode, const char* expected)
	{
		BLanguage language(languageCode);
		BFormattingConventions formattingConventions(languageCode);
		BLocale locale(&language, &formattingConventions);
		BNumberFormat numberFormat(&locale);
		BString output;
		double input = 0.025;

		CPPUNIT_ASSERT_EQUAL(B_OK, numberFormat.FormatPercent(output, input));
		CPPUNIT_ASSERT_EQUAL(BString(expected), output);
	}

public:
	void TurkishLocale_FormatPercent_ReturnsExpected() { _TestGeneralPercent("tr", "%2"); }

	void EnglishLocale_FormatPercent_ReturnsExpected() { _TestGeneralPercent("en_US", "2%"); }

	void GermanLocale_FormatPercent_ReturnsExpected()
	{
		_TestGeneralPercent("de", "2\xc2\xa0%");
		// 2<non-breaking-space>%
	}

	void EnglishLocale_Format_ReturnsExpected()
	{
		BLanguage language("en");
		BFormattingConventions conventions("en_US");
		BLocale locale(&language, &conventions);
		BNumberFormat format(&locale);
		BString output;

		CPPUNIT_ASSERT_EQUAL(B_OK, format.Format(output, 1234.5));
		CPPUNIT_ASSERT_EQUAL(BString("1,234.5"), output);
		CPPUNIT_ASSERT_EQUAL(B_OK, format.Format(output, (int32)-1234567));
		CPPUNIT_ASSERT_EQUAL(BString("-1,234,567"), output);
		CPPUNIT_ASSERT_EQUAL(B_OK, format.FormatMonetary(output, 1234.5));
		CPPUNIT_ASSERT_EQUAL(BString("$1,234.50"), output);
	}

	void EnglishLocale_FormatIntoBuffer_ReturnsExpected()
	{
		BLanguage language("en");
		BFormattingConventions conventions("en_US");
		BLocale locale(&language, &conventions);
		BNumberFormat format(&locale);
		char buffer[32];

		CPPUNIT_ASSERT_EQUAL((ssize_t)7,
			format.Format(buffer, sizeof(buffer), 1234.5));
		CPPUNIT_ASSERT_EQUAL(BString("1,234.5"), BString(buffer));
		CPPUNIT_ASSERT_EQUAL((ssize_t)7,
			format.Format(buffer, sizeof(buffer), (int32)123456));
		CPPUNIT_ASSERT_EQUAL(BString("123,456"), BString(buffer));
		CPPUNIT_ASSERT_EQUAL((ssize_t)9,
			format.FormatMonetary(buffer, sizeof(buffer), 1234.5));
		CPPUNIT_ASSERT_EQUAL(BString("$1,234.50"), BString(buffer));
		CPPUNIT_ASSERT_EQUAL((ssize_t)2,
			format.FormatPercent(buffer, sizeof(buffer), 0.025));
		CPPUNIT_ASSERT_EQUAL(BString("2%"), BString(buffer));
	}

	void EnglishLocale_SetPrecision_AppliesToAllFormats()
	{
		BLanguage language("en");
		BFormattingConventions conventions("en_US");
		BLocale locale(&language, &conventions);
		BNumberFormat format(&locale);
		BString output;

		CPPUNIT_ASSERT_EQUAL(B_OK, format.SetPrecision(3));
		CPPUNIT_ASSERT_EQUAL(B_OK, format.Format(output, 1.5));
		CPPUNIT_ASSERT_EQUAL(BString("1.500"), output);
		CPPUNIT_ASSERT_EQUAL(B_OK, format.FormatMonetary(output, 1.5));
		CPPUNIT_ASSERT_EQUAL(BString("$1.500"), output);
		CPPUNIT_ASSERT_EQUAL(B_OK, format.FormatPercent(output, 0.025));
		CPPUNIT_ASSERT_EQUAL(BString("2.500%"), output);
		CPPUNIT_ASSERT_EQUAL(B_OK, format.Format(output, (int32)2));
		CPPUNIT_ASSERT_EQUAL(BString("2"), output);
	}

	void EnglishLocale_ParseAndSeparators_ReturnExpected()
	{
		BLanguage language("en");
		BFormattingConventions conventions("en_US");
		BLocale locale(&language, &conventions);
		BNumberFormat format(&locale);

		double value = 0;
		CPPUNIT_ASSERT_EQUAL(B_OK, format.Parse("1,234.5", value));
		CPPUNIT_ASSERT_EQUAL(1234.5, value);
		CPPUNIT_ASSERT_EQUAL(BString("."),
			format.GetSeparator(B_DECIMAL_SEPARATOR));
		CPPUNIT_ASSERT_EQUAL(BString(","),
			format.GetSeparator(B_GROUPING_SEPARATOR));
	}
};


CPPUNIT_TEST_SUITE_NAMED_REGISTRATION(NumberFormatTest, getTestSuiteName());
