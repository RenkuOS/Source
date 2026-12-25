/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */


#include <string.h>

#include <Bitmap.h>
#include <Language.h>
#include <LocaleRoster.h>

#include <TestSuiteAddon.h>
#include <cppunit/TestFixture.h>
#include <cppunit/extensions/HelperMacros.h>


class LanguageIconTest : public CppUnit::TestFixture {
	CPPUNIT_TEST_SUITE(LanguageIconTest);
	CPPUNIT_TEST(Swedish_GetIcon_ReturnsFlagOfSweden);
	CPPUNIT_TEST(Belarusian_GetIcon_ReturnsFlagOfBelarus);
	CPPUNIT_TEST(Esperanto_GetIcon_ReturnsLanguageFlag);
	CPPUNIT_TEST(Slovenian_GetIcon_ReturnsFlagOfSlovenia);
	CPPUNIT_TEST(Turkish_GetIcon_ReturnsFlagOfTurkey);
	CPPUNIT_TEST(Filipino_GetIcon_ReturnsFlagOfPhilippines);
	CPPUNIT_TEST(BrazilianPortuguese_GetIcon_ReturnsFlagOfBrazil);
	CPPUNIT_TEST_SUITE_END();

	static bool _SameIcon(const BBitmap& a, const BBitmap& b)
	{
		return a.BitsLength() == b.BitsLength()
			&& memcmp(a.Bits(), b.Bits(), a.BitsLength()) == 0;
	}

	void _CheckLanguageFlag(const char* languageCode, const char* country,
		const char* wrongCountry)
	{
		BRect rect(0, 0, 15, 15);
		BBitmap icon(rect, B_BITMAP_NO_SERVER_LINK, B_RGBA32);
		BBitmap expected(rect, B_BITMAP_NO_SERVER_LINK, B_RGBA32);
		BBitmap wrong(rect, B_BITMAP_NO_SERVER_LINK, B_RGBA32);

		CPPUNIT_ASSERT_EQUAL(B_OK, BLanguage(languageCode).GetIcon(&icon));
		CPPUNIT_ASSERT_EQUAL(B_OK,
			BLocaleRoster::Default()->GetFlagIconForCountry(&expected, country));
		CPPUNIT_ASSERT_EQUAL(B_OK,
			BLocaleRoster::Default()->GetFlagIconForCountry(&wrong,
				wrongCountry));

		CPPUNIT_ASSERT(!_SameIcon(expected, wrong));
		CPPUNIT_ASSERT_MESSAGE(country, _SameIcon(expected, icon));
	}

public:
	void Swedish_GetIcon_ReturnsFlagOfSweden()
	{
		// not El Salvador ("SV")
		_CheckLanguageFlag("sv", "SE", "SV");
	}

	void Belarusian_GetIcon_ReturnsFlagOfBelarus()
	{
		// not Belgium ("BE")
		_CheckLanguageFlag("be", "BY", "BE");
	}

	void Esperanto_GetIcon_ReturnsLanguageFlag()
	{
		BBitmap icon(BRect(0, 0, 15, 15), B_BITMAP_NO_SERVER_LINK, B_RGBA32);
		CPPUNIT_ASSERT_EQUAL(B_OK, BLanguage("eo").GetIcon(&icon));
	}

	void Slovenian_GetIcon_ReturnsFlagOfSlovenia()
	{
		// not Sierra Leone ("SL"); not in country_code_for_language()
		_CheckLanguageFlag("sl", "SI", "SL");
	}

	void Turkish_GetIcon_ReturnsFlagOfTurkey()
	{
		// not in country_code_for_language()
		_CheckLanguageFlag("tr", "TR", "SE");
	}

	void Filipino_GetIcon_ReturnsFlagOfPhilippines()
	{
		// not Israel ("IL", the last letters of "fil"): three-letter codes
		// skip the two-letter list and get ICU's likely country
		_CheckLanguageFlag("fil", "PH", "IL");
	}

	void BrazilianPortuguese_GetIcon_ReturnsFlagOfBrazil()
	{
		// not Portugal ("PT"): the country in the ID wins
		_CheckLanguageFlag("pt_BR", "BR", "PT");
	}
};


CPPUNIT_TEST_SUITE_NAMED_REGISTRATION(LanguageIconTest, getTestSuiteName());
