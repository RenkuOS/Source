/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 */


#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <String.h>
#include <StringList.h>
#include <StringPrivate.h>

#include <TestSuiteAddon.h>
#include <cppunit/TestFixture.h>
#include <cppunit/extensions/HelperMacros.h>


static int
CompareWithData(const char* a, const char* b, void* context)
{
	return strcmp(a, b);
}


static int
CompareWithDataBString(const BString& a, const BString& b, void* context)
{
	return a.Compare(b);
}




class StringListTest : public CppUnit::TestFixture {
public:
	CPPUNIT_TEST_SUITE(StringListTest);
	CPPUNIT_TEST(SortItems_IsSorted);
	CPPUNIT_TEST(AddList_Self);
	CPPUNIT_TEST(AddList_SelfAtIndex);
	CPPUNIT_TEST(Replace_LockedString);
	CPPUNIT_TEST(Join_LengthOverflow);
	CPPUNIT_TEST(Join_SeparatorLengthOverflow);
	CPPUNIT_TEST(RemoveList_Self);
	CPPUNIT_TEST_SUITE_END();

	void SortItems_IsSorted();
	void AddList_Self();
	void AddList_SelfAtIndex();
	void Replace_LockedString();
	void Join_LengthOverflow();
	void Join_SeparatorLengthOverflow();
	void RemoveList_Self();

private:
	void Initialize(BStringList& list, int size);
	bool Equals(const BStringList& list1, const BStringList& list2);
	bool IsSorted(const BStringList& list);
};


void
StringListTest::Initialize(BStringList& list, int size)
{
	const char* fruits[] = {"Apple", "Orange", "Banana", "Grapes", "Cherry"};
	for (int32 i = 0; i < size; i++)
		list.Add(BString(fruits[i % 5]));
}


bool
StringListTest::Equals(const BStringList& list1, const BStringList& list2)
{
	const int32 n = list1.CountStrings();
	if (n != list2.CountStrings())
		return false;

	for (int32 i = 0; i < n; i++) {
		BString item1 = list1.StringAt(i);
		BString item2 = list2.StringAt(i);
		if (item1 != item2)
			return false;
	}

	return true;
}


bool
StringListTest::IsSorted(const BStringList& list)
{
	BString previtem = list.StringAt(0);
	for (int32 i = 1; i < list.CountStrings(); i++) {
		BString item = list.StringAt(i);
		if (item.Compare(previtem) < 0)
			return false;
		previtem = item;
	}
	return true;
}


void
StringListTest::SortItems_IsSorted()
{
	for (int i = 10; i <= 20; i++) {
		BStringList list;
		Initialize(list, i);

		BStringList clone(list);
		CPPUNIT_ASSERT(Equals(list, clone));

		list.Sort(CompareWithData, NULL);
		CPPUNIT_ASSERT(IsSorted(list));

		clone.Sort(CompareWithDataBString, NULL);
		CPPUNIT_ASSERT(IsSorted(clone));
		CPPUNIT_ASSERT(Equals(list, clone));
	}
}


static int32
RefCount(const BString& string)
{
	return BString::Private::DataRefCount(BString::Private(string).Data());
}


void
StringListTest::AddList_Self()
{
	BString apple("Apple");
	BStringList list;
	list.Add(apple);
	list.Add(BString("Orange"));

	CPPUNIT_ASSERT(list.Add(list));
	CPPUNIT_ASSERT_EQUAL(4, list.CountStrings());
	CPPUNIT_ASSERT(list.StringAt(0) == "Apple");
	CPPUNIT_ASSERT(list.StringAt(1) == "Orange");
	CPPUNIT_ASSERT(list.StringAt(2) == "Apple");
	CPPUNIT_ASSERT(list.StringAt(3) == "Orange");

	// "apple" and the two list entries
	CPPUNIT_ASSERT_EQUAL(3, RefCount(apple));
}


void
StringListTest::AddList_SelfAtIndex()
{
	BString apple("Apple");
	BStringList list;
	list.Add(apple);
	list.Add(BString("Orange"));
	list.Add(BString("Banana"));

	CPPUNIT_ASSERT(list.Add(list, 1));
	CPPUNIT_ASSERT_EQUAL(6, list.CountStrings());
	const char* expected[] = { "Apple", "Apple", "Orange", "Banana", "Orange",
		"Banana" };
	for (int32 i = 0; i < 6; i++)
		CPPUNIT_ASSERT(list.StringAt(i) == expected[i]);

	CPPUNIT_ASSERT_EQUAL(3, RefCount(apple));
}


void
StringListTest::Replace_LockedString()
{
	BStringList list;
	list.Add(BString("Apple"));

	BString string("Orange");
	char* buffer = string.LockBuffer(0);
	CPPUNIT_ASSERT(list.Replace(0, string));

	// The list must have its own copy, not the locked buffer.
	buffer[0] = 'X';
	string.UnlockBuffer();
	CPPUNIT_ASSERT(list.StringAt(0) == "Orange");
	CPPUNIT_ASSERT(string == "Xrange");
}


static BString
FilledString(int32 length)
{
	BString string;
	char* buffer = string.LockBuffer(length);
	memset(buffer, 'x', length);
	string.UnlockBuffer(length);
	return string;
}


// 4097 entries sharing one 1 MiB string: 2^32 + 2^20 bytes in total,
// which wrapped to 1 MiB in 32 bits.
void
StringListTest::Join_LengthOverflow()
{
	BString string(FilledString(1024 * 1024));
	BStringList list;
	for (int32 i = 0; i < 4097; i++)
		CPPUNIT_ASSERT(list.Add(string));

	BString joined = list.Join("");
	CPPUNIT_ASSERT_EQUAL(0, joined.Length());
}


// 4097 entries of one byte with a 1 MiB separator: 2^32 + 4097 bytes.
void
StringListTest::Join_SeparatorLengthOverflow()
{
	BString separator(FilledString(1024 * 1024));
	BStringList list;
	for (int32 i = 0; i < 4097; i++)
		CPPUNIT_ASSERT(list.Add(BString("a")));

	BString joined = list.Join(separator.String());
	CPPUNIT_ASSERT_EQUAL(0, joined.Length());
}


void
StringListTest::RemoveList_Self()
{
	BStringList list;
	list.Add(BString("Apple"));
	list.Add(BString("Orange"));
	list.Add(BString("Banana"));

	CPPUNIT_ASSERT(list.Remove(list));
	CPPUNIT_ASSERT(list.IsEmpty());
	CPPUNIT_ASSERT(!list.Remove(list));
}


CPPUNIT_TEST_SUITE_NAMED_REGISTRATION(StringListTest, getTestSuiteName());
