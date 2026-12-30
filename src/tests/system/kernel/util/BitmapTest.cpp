/*
 * Copyright 2022-2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 */


#include <cppunit/TestFixture.h>
#include <cppunit/extensions/HelperMacros.h>

#include <TestSuiteAddon.h>

#include "Bitmap.h"


class BitmapTest : public CppUnit::TestFixture {
	CPPUNIT_TEST_SUITE(BitmapTest);
	CPPUNIT_TEST(Shift_CorrectBitSet);
	CPPUNIT_TEST(Multielement_Shift_CorrectBitSet);
	CPPUNIT_TEST(Resize_CorrectBitSet);
	CPPUNIT_TEST(GetHighestSet_Empty);
	CPPUNIT_TEST(GetHighestSet_AllCleared);
	CPPUNIT_TEST(GetHighestSet_Multielement);
	CPPUNIT_TEST_SUITE_END();

public:
	void GetHighestSet_Empty()
	{
		BKernel::Bitmap bitmap(20);
		CPPUNIT_ASSERT_EQUAL((ssize_t)-1, bitmap.GetHighestSet());

		BKernel::Bitmap large(1000);
		CPPUNIT_ASSERT_EQUAL((ssize_t)-1, large.GetHighestSet());
	}

	void GetHighestSet_AllCleared()
	{
		// as VMAnonymousCache::SetCanSwapPages() does on munlock()
		BKernel::Bitmap bitmap(300);
		bitmap.Set(5);
		bitmap.Set(250);
		CPPUNIT_ASSERT_EQUAL((ssize_t)250, bitmap.GetHighestSet());

		bitmap.Clear(250);
		CPPUNIT_ASSERT_EQUAL((ssize_t)5, bitmap.GetHighestSet());

		bitmap.Clear(5);
		CPPUNIT_ASSERT_EQUAL((ssize_t)-1, bitmap.GetHighestSet());
	}

	void GetHighestSet_Multielement()
	{
		BKernel::Bitmap bitmap(200);
		bitmap.Set(0);
		CPPUNIT_ASSERT_EQUAL((ssize_t)0, bitmap.GetHighestSet());

		bitmap.Set(31);
		CPPUNIT_ASSERT_EQUAL((ssize_t)31, bitmap.GetHighestSet());

		bitmap.Set(32);
		CPPUNIT_ASSERT_EQUAL((ssize_t)32, bitmap.GetHighestSet());

		bitmap.Set(63);
		CPPUNIT_ASSERT_EQUAL((ssize_t)63, bitmap.GetHighestSet());

		bitmap.Set(64);
		CPPUNIT_ASSERT_EQUAL((ssize_t)64, bitmap.GetHighestSet());

		bitmap.Set(199);
		CPPUNIT_ASSERT_EQUAL((ssize_t)199, bitmap.GetHighestSet());
	}

	void Shift_CorrectBitSet()
	{
		BKernel::Bitmap bitmap(20);
		bitmap.Set(6);

		CPPUNIT_ASSERT(bitmap.Get(6));
		CPPUNIT_ASSERT(!bitmap.Get(5));
		CPPUNIT_ASSERT(!bitmap.Get(7));

		bitmap.Shift(10);

		CPPUNIT_ASSERT(bitmap.Get(16));
		CPPUNIT_ASSERT(!bitmap.Get(15));
		CPPUNIT_ASSERT(!bitmap.Get(17));
		CPPUNIT_ASSERT(!bitmap.Get(6));

		bitmap.Shift(-9);

		CPPUNIT_ASSERT(bitmap.Get(7));
		CPPUNIT_ASSERT(!bitmap.Get(6));
		CPPUNIT_ASSERT(!bitmap.Get(8));
		CPPUNIT_ASSERT(!bitmap.Get(16));
	}

	void Multielement_Shift_CorrectBitSet() {
		BKernel::Bitmap bitmap(200);
		bitmap.Set(7);

		CPPUNIT_ASSERT(bitmap.Get(7));
		CPPUNIT_ASSERT(!bitmap.Get(6));

		bitmap.Shift(100);

		CPPUNIT_ASSERT(!bitmap.Get(7));
		CPPUNIT_ASSERT(bitmap.Get(107));
		CPPUNIT_ASSERT(!bitmap.Get(106));

		bitmap.Shift(-100);

		CPPUNIT_ASSERT(bitmap.Get(7));
		CPPUNIT_ASSERT(!bitmap.Get(107));
		CPPUNIT_ASSERT(!bitmap.Get(6));
	}

	void Resize_CorrectBitSet()
	{
		BKernel::Bitmap bitmap(10);
		bitmap.Set(6);

		CPPUNIT_ASSERT(bitmap.Get(6));
		CPPUNIT_ASSERT(!bitmap.Get(5));
		CPPUNIT_ASSERT(!bitmap.Get(7));

		bitmap.Resize(20);

		CPPUNIT_ASSERT(bitmap.Get(6));
		CPPUNIT_ASSERT(!bitmap.Get(7));
		CPPUNIT_ASSERT(!bitmap.Get(19));

		bitmap.Resize(200);
		bitmap.Set(199);

		CPPUNIT_ASSERT(bitmap.Get(6));
		CPPUNIT_ASSERT(!bitmap.Get(7));
		CPPUNIT_ASSERT(!bitmap.Get(19));
		CPPUNIT_ASSERT(bitmap.Get(199));
		CPPUNIT_ASSERT(!bitmap.Get(198));
	}
};


CPPUNIT_TEST_SUITE_NAMED_REGISTRATION(BitmapTest, getTestSuiteName());
