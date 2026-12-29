/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */


#include <BlockCache.h>

#include <TestSuiteAddon.h>
#include <cppunit/TestFixture.h>
#include <cppunit/extensions/HelperMacros.h>


class BlockCacheTest : public CppUnit::TestFixture {
	CPPUNIT_TEST_SUITE(BlockCacheTest);
	CPPUNIT_TEST(Save_Null_IsIgnored);
	CPPUNIT_TEST_SUITE_END();

public:
	void Save_Null_IsIgnored()
	{
		// Save(NULL) put NULL on the free list, writing through it.
		BBlockCache cache(2, 64, B_MALLOC_CACHE);
		void* first = cache.Get(64);
		CPPUNIT_ASSERT(first != NULL);

		cache.Save(NULL, 64);

		void* second = cache.Get(64);
		void* third = cache.Get(64);
		CPPUNIT_ASSERT(second != NULL);
		CPPUNIT_ASSERT(third != NULL);
		cache.Save(first, 64);
		cache.Save(second, 64);
		cache.Save(third, 64);
	}
};


CPPUNIT_TEST_SUITE_NAMED_REGISTRATION(BlockCacheTest, getTestSuiteName());
