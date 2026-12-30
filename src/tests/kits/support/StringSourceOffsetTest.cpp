/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


#include <string.h>

#include <String.h>

#include <TestSuiteAddon.h>
#include <cppunit/TestFixture.h>
#include <cppunit/extensions/HelperMacros.h>


// Offsets into a source string that lie before its start or past its end
// must be clamped, not read from. The source's malloc() block is exactly
// 4096 bytes, so with MALLOC_DEBUG=g (the guarded heap) reading before or
// after it faults.
class StringSourceOffsetTest : public CppUnit::TestFixture {
	CPPUNIT_TEST_SUITE(StringSourceOffsetTest);
	CPPUNIT_TEST(CopyInto_BString_NegativeOffset);
	CPPUNIT_TEST(CopyInto_BString_OffsetPastEnd);
	CPPUNIT_TEST(CopyInto_Buffer_NegativeOffset);
	CPPUNIT_TEST(CompareAt_OffsetPastEnd);
	CPPUNIT_TEST(Insert_CString_NegativeOffset);
	CPPUNIT_TEST(Insert_CString_OffsetPastEnd);
	CPPUNIT_TEST(Insert_BString_NegativeOffset);
	CPPUNIT_TEST(Insert_BString_OffsetPastEnd);
	CPPUNIT_TEST_SUITE_END();

public:
	void CopyInto_BString_NegativeOffset()
	{
		BString source(_Source());
		BString into("old");
		source.CopyInto(into, -20, 25);
		CPPUNIT_ASSERT(into == BString(source.String(), 25));
	}

	void CopyInto_BString_OffsetPastEnd()
	{
		BString source(_Source());
		BString into("old");
		source.CopyInto(into, kLength + 10, 10);
		CPPUNIT_ASSERT_EQUAL(0, into.Length());
	}

	void CopyInto_Buffer_NegativeOffset()
	{
		BString source(_Source());
		char buffer[25];
		source.CopyInto(buffer, -20, sizeof(buffer));
		CPPUNIT_ASSERT_EQUAL(0, memcmp(buffer, source.String(),
			sizeof(buffer)));
	}

	void CompareAt_OffsetPastEnd()
	{
		BString source(_Source());
		CPPUNIT_ASSERT(source.CompareAt(kLength + 10, BString("x"), 1) < 0);
	}

	void Insert_CString_NegativeOffset()
	{
		BString source(_Source());
		BString string("AB");
		string.Insert(source.String(), -20, 25, 1);
		BString expected("A");
		expected << BString(source.String(), 25) << "B";
		CPPUNIT_ASSERT(string == expected);
	}

	void Insert_CString_OffsetPastEnd()
	{
		BString source(_Source());
		BString string("AB");
		string.Insert(source.String(), kLength + 10, 10, 1);
		CPPUNIT_ASSERT(string == "AB");
	}

	void Insert_BString_NegativeOffset()
	{
		BString source(_Source());
		BString string("AB");
		string.Insert(source, -20, 25, 1);
		BString expected("A");
		expected << BString(source.String(), 25) << "B";
		CPPUNIT_ASSERT(string == expected);
	}

	void Insert_BString_OffsetPastEnd()
	{
		BString source(_Source());
		BString string("AB");
		string.Insert(source, kLength + 10, 10, 1);
		CPPUNIT_ASSERT(string == "AB");
	}

private:
	static BString _Source()
	{
		BString string;
		char* buffer = string.LockBuffer(kLength);
		for (int32 i = 0; i < kLength; i++)
			buffer[i] = 'a' + i % 26;
		string.UnlockBuffer(kLength);
		return string;
	}

private:
	static const int32 kLength = 4087;
};


CPPUNIT_TEST_SUITE_NAMED_REGISTRATION(StringSourceOffsetTest,
	getTestSuiteName());
