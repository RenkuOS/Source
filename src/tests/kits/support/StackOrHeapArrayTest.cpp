/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */


#include <StackOrHeapArray.h>

#if __GNUC__ > 2
#	include <type_traits>
#endif

#include <TestSuiteAddon.h>
#include <cppunit/TestFixture.h>
#include <cppunit/extensions/HelperMacros.h>


class StackOrHeapArrayTest : public CppUnit::TestFixture {
	CPPUNIT_TEST_SUITE(StackOrHeapArrayTest);
	CPPUNIT_TEST(Construct_SmallAndLarge_IsValid);
#if __GNUC__ > 2
	CPPUNIT_TEST(Copy_IsNotAllowed);
#endif
	CPPUNIT_TEST_SUITE_END();

public:
	void Construct_SmallAndLarge_IsValid()
	{
		BStackOrHeapArray<int, 4> small(2);
		BStackOrHeapArray<int, 4> large(1000);
		CPPUNIT_ASSERT(small.IsValid());
		CPPUNIT_ASSERT(large.IsValid());
		large[999] = 1;
		small[1] = 1;
	}

#if __GNUC__ > 2
	// gcc 2.95 has no <type_traits>
	void Copy_IsNotAllowed()
	{
		// A copy of a heap array deleted the data twice, and a copy of a
		// stack array pointed into the original.
		typedef BStackOrHeapArray<int, 4> Array;
		CPPUNIT_ASSERT(!std::is_copy_constructible<Array>::value);
		CPPUNIT_ASSERT(!std::is_copy_assignable<Array>::value);
	}
#endif
};


CPPUNIT_TEST_SUITE_NAMED_REGISTRATION(StackOrHeapArrayTest, getTestSuiteName());
