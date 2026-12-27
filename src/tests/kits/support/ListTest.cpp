/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


#include <List.h>

#include <TestSuiteAddon.h>
#include <cppunit/TestFixture.h>
#include <cppunit/extensions/HelperMacros.h>


class ListTest : public CppUnit::TestFixture {
	CPPUNIT_TEST_SUITE(ListTest);
	CPPUNIT_TEST(AddList_Self);
	CPPUNIT_TEST(AddList_SelfAtIndex);
	CPPUNIT_TEST(RemoveItems_CountPastEnd_RemovesToEnd);
	CPPUNIT_TEST(RemoveItems_HugeCount_RemovesToEnd);
	CPPUNIT_TEST_SUITE_END();

public:
	// 20 items fill the first block exactly, so the list grows to exactly
	// 40 entries and copying too much writes past the end of the array.
	void AddList_Self()
	{
		BList list;
		for (int32 i = 0; i < 20; i++)
			list.AddItem(_Item(i));

		CPPUNIT_ASSERT(list.AddList(&list));
		CPPUNIT_ASSERT_EQUAL(40, list.CountItems());
		for (int32 i = 0; i < 40; i++)
			CPPUNIT_ASSERT(list.ItemAt(i) == _Item(i % 20));
	}

	void AddList_SelfAtIndex()
	{
		const int32 count = 5;
		for (int32 index = 0; index <= count; index++) {
			BList list;
			for (int32 i = 0; i < count; i++)
				list.AddItem(_Item(i));

			CPPUNIT_ASSERT(list.AddList(&list, index));
			CPPUNIT_ASSERT_EQUAL(2 * count, list.CountItems());
			for (int32 i = 0; i < 2 * count; i++) {
				int32 expected;
				if (i < index)
					expected = i;
				else if (i < index + count)
					expected = i - index;
				else
					expected = i - count;
				CPPUNIT_ASSERT(list.ItemAt(i) == _Item(expected));
			}
		}
	}

	void RemoveItems_CountPastEnd_RemovesToEnd()
	{
		BList list;
		for (int32 i = 0; i < 5; i++)
			list.AddItem(_Item(i));

		CPPUNIT_ASSERT(list.RemoveItems(2, 10));
		CPPUNIT_ASSERT_EQUAL(2, list.CountItems());
		CPPUNIT_ASSERT(list.ItemAt(1) == _Item(1));
	}

	// index + count overflowed, so count was not clamped and the item
	// count became negative.
	void RemoveItems_HugeCount_RemovesToEnd()
	{
		BList list;
		for (int32 i = 0; i < 5; i++)
			list.AddItem(_Item(i));

		CPPUNIT_ASSERT(list.RemoveItems(2, INT32_MAX));
		CPPUNIT_ASSERT_EQUAL(2, list.CountItems());
		CPPUNIT_ASSERT(list.ItemAt(1) == _Item(1));

		CPPUNIT_ASSERT(list.AddItem(_Item(2)));
		CPPUNIT_ASSERT_EQUAL(3, list.CountItems());
	}

private:
	static void* _Item(int32 i)
	{
		return (void*)(addr_t)(i + 1);
	}
};


CPPUNIT_TEST_SUITE_NAMED_REGISTRATION(ListTest, getTestSuiteName());
