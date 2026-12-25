/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */


#include <Collator.h>
#include <Locale.h>

#include <TestSuiteAddon.h>
#include <cppunit/TestFixture.h>
#include <cppunit/extensions/HelperMacros.h>


class LocaleTest : public CppUnit::TestFixture {
	CPPUNIT_TEST_SUITE(LocaleTest);
	CPPUNIT_TEST(CopyConstructor_KeepsCollator);
	CPPUNIT_TEST(Assignment_KeepsCollator);
	CPPUNIT_TEST(DefaultConstructor_UsesDefaultCollator);
	CPPUNIT_TEST_SUITE_END();

	// Swedish sorts "ö" after "z", English before it. Each test checks both,
	// so that it fails without the fix whatever ICU's default locale is.
	static bool _SortsSwedish(const BLocale& locale)
	{
		return locale.StringCompare("ö", "z") > 0;
	}

	static void _CheckCopyConstructor(const char* collator, bool swedish)
	{
		BLocale original;
		original.SetCollator(BCollator(collator));
		CPPUNIT_ASSERT_EQUAL(swedish, _SortsSwedish(original));

		BLocale copy(original);
		CPPUNIT_ASSERT_EQUAL_MESSAGE(collator, swedish, _SortsSwedish(copy));
	}

	static void _CheckAssignment(const char* collator, const char* other,
		bool swedish)
	{
		BLocale original;
		original.SetCollator(BCollator(collator));
		BLocale copy;
		copy.SetCollator(BCollator(other));
		CPPUNIT_ASSERT_EQUAL(!swedish, _SortsSwedish(copy));

		copy = original;
		CPPUNIT_ASSERT_EQUAL_MESSAGE(collator, swedish, _SortsSwedish(copy));
	}

	static void _CheckDefaultConstructor(const char* collator, bool swedish)
	{
		BLocale* defaultLocale = const_cast<BLocale*>(BLocale::Default());
		BCollator savedCollator;
		defaultLocale->GetCollator(&savedCollator);
		defaultLocale->SetCollator(BCollator(collator));

		BLocale locale;
		bool result = _SortsSwedish(locale);
		defaultLocale->SetCollator(savedCollator);

		CPPUNIT_ASSERT_EQUAL_MESSAGE(collator, swedish, result);
	}

public:
	void CopyConstructor_KeepsCollator()
	{
		_CheckCopyConstructor("sv", true);
		_CheckCopyConstructor("en", false);
	}

	void Assignment_KeepsCollator()
	{
		_CheckAssignment("sv", "en", true);
		_CheckAssignment("en", "sv", false);
	}

	void DefaultConstructor_UsesDefaultCollator()
	{
		_CheckDefaultConstructor("sv", true);
		_CheckDefaultConstructor("en", false);
	}
};


CPPUNIT_TEST_SUITE_NAMED_REGISTRATION(LocaleTest, getTestSuiteName());
