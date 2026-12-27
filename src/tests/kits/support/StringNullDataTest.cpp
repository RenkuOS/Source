/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


#include <string.h>

#if __cplusplus >= 201103L
#include <utility>
#endif

#include <String.h>

#include <TestSuiteAddon.h>
#include <cppunit/TestFixture.h>
#include <cppunit/extensions/HelperMacros.h>


#if __cplusplus >= 201103L
// BStringRef as binaries built for old BString headers use it: libbe still
// exports its methods for them.
class BStringRef {
public:
								BStringRef(BString& string, int32 position);

								operator char() const;
			BStringRef&			operator=(char c);
			BStringRef&			operator=(const BStringRef& other);

private:
			BString&			fString;
			int32				fPosition;
};
#endif


// A moved-from BString has no data at all (String() returns ""); the
// methods must not hand that NULL buffer to libc. Only C++11 can move a
// BString (and only gcc > 3 libbe exports BStringRef), so gcc2 builds an
// empty suite.
class StringNullDataTest : public CppUnit::TestFixture {
	CPPUNIT_TEST_SUITE(StringNullDataTest);
#if __cplusplus >= 201103L
	CPPUNIT_TEST(ScanWithFormat_MovedFrom);
	CPPUNIT_TEST(ReplaceSet_MovedFrom);
	CPPUNIT_TEST(CharAt_MovedFrom);
	CPPUNIT_TEST(StringRefAssign_MovedFrom);
#endif
	CPPUNIT_TEST_SUITE_END();

public:
#if __cplusplus >= 201103L
	void ScanWithFormat_MovedFrom()
	{
		BString string("42");
		BString other(std::move(string));
		int value = 0;
		CPPUNIT_ASSERT(string.ScanWithFormat("%d", &value) <= 0);
		CPPUNIT_ASSERT_EQUAL(0, value);
	}

	void ReplaceSet_MovedFrom()
	{
		BString string("abc");
		BString other(std::move(string));
		string.ReplaceSet("a", 'x');
		string.ReplaceSet("a", "xy");
		CPPUNIT_ASSERT_EQUAL(0, string.Length());
	}

	void CharAt_MovedFrom()
	{
		BString string("abc");
		BString other(std::move(string));
		int32 bytes = -1;
		const char* charAt = string.CharAt(0, &bytes);
		CPPUNIT_ASSERT(charAt != NULL);
		CPPUNIT_ASSERT_EQUAL(0, (int)strlen(charAt));
		CPPUNIT_ASSERT_EQUAL(0, bytes);
	}

	void StringRefAssign_MovedFrom()
	{
		BString string("abc");
		BString other(std::move(string));
		BStringRef ref(string, 0);
		ref = 'x';
		CPPUNIT_ASSERT_EQUAL(0, string.Length());

		BString target("abc");
		BStringRef targetRef(target, 0);
		targetRef = ref;
		CPPUNIT_ASSERT_EQUAL(0, strcmp(target.String(), ""));
	}
#endif
};


CPPUNIT_TEST_SUITE_NAMED_REGISTRATION(StringNullDataTest, getTestSuiteName());
