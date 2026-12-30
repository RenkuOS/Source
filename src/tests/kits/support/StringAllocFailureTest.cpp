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


// Each test either succeeds completely or, if an allocation fails, must
// leave the string as it was. Normally they just succeed; to exercise the
// failure paths, run them once with malloc() and once with realloc()
// failing above about 1.5 MB (for example through an LD_PRELOAD library).
// The tests that need a source larger than that skip when it can't be
// built.
class StringAllocFailureTest : public CppUnit::TestFixture {
	CPPUNIT_TEST_SUITE(StringAllocFailureTest);
	CPPUNIT_TEST(SetToFormat_LargeResult);
	CPPUNIT_TEST(ReplaceAll_ManyMatches);
	CPPUNIT_TEST(CharacterEscape_ManyEscapes);
	CPPUNIT_TEST(CharacterDeescape_ManyEscapes);
	CPPUNIT_TEST(ReplaceAll_SharedString);
	CPPUNIT_TEST_SUITE_END();

public:
	void SetToFormat_LargeResult()
	{
		BString string("unchanged");
		string.SetToFormat("%*s", 2000000, "x");
		CPPUNIT_ASSERT(string == "unchanged" || string.Length() == 2000000);
	}

	void ReplaceAll_ManyMatches()
	{
		BString string(_Filled('a', kLength));
		string.ReplaceAll("a", "b");
		CPPUNIT_ASSERT_EQUAL((int32)kLength, string.Length());
		CPPUNIT_ASSERT(string.FindFirst('a') < 0 || string.FindFirst('b') < 0);
	}

	void CharacterEscape_ManyEscapes()
	{
		BString string("unchanged");
		string.CharacterEscape(_Filled('a', kLength).String(), "a", '\\');
		CPPUNIT_ASSERT(string == "unchanged"
			|| string.Length() == 2 * kLength);
	}

	void CharacterDeescape_ManyEscapes()
	{
		// The smaller source makes the old position list fail, the larger
		// one the new buffer.
		_CheckDeescape(kLength);
		_CheckDeescape(4 * kLength);
	}

	void ReplaceAll_SharedString()
	{
		BString original(_Filled('a', 2 * kLength));
		if (original.Length() != 2 * kLength)
			return;

		// "string" shares the buffer with "original" and has to copy it.
		BString string(original);
		string.ReplaceAll("a", "b");
		CPPUNIT_ASSERT_EQUAL(2 * kLength, string.Length());
		CPPUNIT_ASSERT(string == original || string.FindFirst('a') < 0);
	}

private:
	static void _CheckDeescape(int32 length)
	{
		// "\\a" repeated: the result is half as long and all 'a'.
		BString source;
		char* buffer = source.LockBuffer(length);
		if (buffer == NULL)
			return;
		for (int32 i = 0; i < length; i += 2) {
			buffer[i] = '\\';
			buffer[i + 1] = 'a';
		}
		source.UnlockBuffer(length);

		BString string("unchanged");
		string.CharacterDeescape(source.String(), '\\');
		CPPUNIT_ASSERT(string == "unchanged"
			|| (string.Length() == length / 2
				&& string.FindFirst('\\') < 0));
	}

	static BString _Filled(char c, int32 length)
	{
		BString string;
		char* buffer = string.LockBuffer(length);
		if (buffer == NULL)
			return string;
		memset(buffer, c, length);
		string.UnlockBuffer(length);
		return string;
	}

private:
	static const int32 kLength = 1024 * 1024;
};


CPPUNIT_TEST_SUITE_NAMED_REGISTRATION(StringAllocFailureTest,
	getTestSuiteName());
