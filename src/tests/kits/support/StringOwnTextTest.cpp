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


// A BString given its own text must not read it after resizing or freeing
// its buffer. The strings are long enough that realloc() will usually move
// them; run with MALLOC_DEBUG=g (the guarded heap), which always moves on
// realloc() and protects freed memory, to make any such read fault.
class StringOwnTextTest : public CppUnit::TestFixture {
	CPPUNIT_TEST_SUITE(StringOwnTextTest);
	CPPUNIT_TEST(AppendSelf_Operator);
	CPPUNIT_TEST(AppendSelf_CString);
	CPPUNIT_TEST(AppendSelf_Stream);
	CPPUNIT_TEST(PrependSelf_CString);
	CPPUNIT_TEST(InsertSelf_CString);
	CPPUNIT_TEST(SetTo_OwnTail);
	CPPUNIT_TEST(SetTo_SharedSelfShorter);
	CPPUNIT_TEST(SetToFormat_OwnText);
	CPPUNIT_TEST(CharacterEscape_OwnTail);
	CPPUNIT_TEST(CharacterEscape_InPlaceShared);
	CPPUNIT_TEST(CharacterEscape_OwnSet);
	CPPUNIT_TEST(ReplaceLast_Longer);
	CPPUNIT_TEST(ReplaceLast_Shorter);
	CPPUNIT_TEST(IReplaceLast_Longer);
	CPPUNIT_TEST(IReplaceLast_Shorter);
	CPPUNIT_TEST_SUITE_END();

public:
	void AppendSelf_Operator()
	{
		BString string(_Pattern(kLength));
		string += string;
		CPPUNIT_ASSERT(string == _Pattern(kLength) << _Pattern(kLength));
	}

	void AppendSelf_CString()
	{
		BString string(_Pattern(kLength));
		string.Append(string.String());
		CPPUNIT_ASSERT(string == _Pattern(kLength) << _Pattern(kLength));
	}

	void AppendSelf_Stream()
	{
		BString string(_Pattern(kLength));
		string << string;
		CPPUNIT_ASSERT(string == _Pattern(kLength) << _Pattern(kLength));
	}

	void PrependSelf_CString()
	{
		BString string(_Pattern(kLength));
		string.Prepend(string.String() + 1);
		BString expected(_Pattern(kLength).String() + 1);
		expected << _Pattern(kLength);
		CPPUNIT_ASSERT(string == expected);
	}

	void InsertSelf_CString()
	{
		BString string(_Pattern(kLength));
		string.Insert(string.String() + 10, 100);
		BString expected(_Pattern(kLength));
		expected.Insert(_Pattern(kLength).String() + 10, 100);
		CPPUNIT_ASSERT(string == expected);
	}

	void SetTo_OwnTail()
	{
		BString string(_Pattern(kLength));
		string.SetTo(string.String() + 1);
		CPPUNIT_ASSERT(string == _Pattern(kLength).String() + 1);
	}

	void SetTo_SharedSelfShorter()
	{
		BString string(_Pattern(kLength));
		BString shared(string);
		string.SetTo(string, 3);
		CPPUNIT_ASSERT_EQUAL(0, strcmp(string.String(), "abc"));
		CPPUNIT_ASSERT(shared == _Pattern(kLength));
	}

	void SetToFormat_OwnText()
	{
		BString string(_Pattern(kLength));
		string.SetToFormat("<%s>", string.String());
		BString expected("<");
		expected << _Pattern(kLength) << ">";
		CPPUNIT_ASSERT(string == expected);
	}

	void CharacterEscape_OwnTail()
	{
		BString string(_Pattern(kLength));
		string.CharacterEscape(string.String() + 1, "b", '\\');
		BString expected(_Pattern(kLength).String() + 1);
		expected.ReplaceAll("b", "\\b");
		CPPUNIT_ASSERT(string == expected);
	}

	void CharacterEscape_InPlaceShared()
	{
		BString string(_Pattern(kLength));
		BString shared(string);
		string.CharacterEscape("b", '\\');
		BString expected(_Pattern(kLength));
		expected.ReplaceAll("b", "\\b");
		CPPUNIT_ASSERT(string == expected);
		CPPUNIT_ASSERT(shared == _Pattern(kLength));
	}

	void CharacterEscape_OwnSet()
	{
		// The set is the string's own text, which the new text replaces.
		BString string(_Pattern(kLength));
		string.CharacterEscape("abc!", string.String(), '\\');
		CPPUNIT_ASSERT_EQUAL(0, strcmp(string.String(), "\\a\\b\\c!"));
	}

	void ReplaceLast_Longer()
	{
		BString string(_Pattern(kLength));
		string.ReplaceLast("xyz", string.String());
		CPPUNIT_ASSERT(string == _ExpectedLonger());
	}

	void ReplaceLast_Shorter()
	{
		// the replacement is the last two bytes, "ij"
		BString string(_Pattern(kLength));
		string.ReplaceLast("wxyz", string.String() + kLength - 2);
		CPPUNIT_ASSERT(string == _ExpectedShorter());
	}

	void IReplaceLast_Longer()
	{
		BString string(_Pattern(kLength));
		string.IReplaceLast("XYZ", string.String());
		CPPUNIT_ASSERT(string == _ExpectedLonger());
	}

	void IReplaceLast_Shorter()
	{
		BString string(_Pattern(kLength));
		string.IReplaceLast("WXYZ", string.String() + kLength - 2);
		CPPUNIT_ASSERT(string == _ExpectedShorter());
	}

private:
	// The last "xyz" of _Pattern(kLength) replaced by the whole pattern
	static BString _ExpectedLonger()
	{
		BString pattern(_Pattern(kLength));
		int32 pos = pattern.FindLast("xyz");
		BString expected(pattern.String(), pos);
		expected << pattern << pattern.String() + pos + 3;
		return expected;
	}

	// The last "wxyz" of _Pattern(kLength) replaced by its last two bytes
	static BString _ExpectedShorter()
	{
		BString pattern(_Pattern(kLength));
		int32 pos = pattern.FindLast("wxyz");
		BString expected(pattern.String(), pos);
		expected << pattern.String() + kLength - 2
			<< pattern.String() + pos + 4;
		return expected;
	}

private:
	static BString _Pattern(int32 length)
	{
		BString string;
		char* buffer = string.LockBuffer(length);
		for (int32 i = 0; i < length; i++)
			buffer[i] = 'a' + i % 26;
		string.UnlockBuffer(length);
		return string;
	}

private:
	static const int32 kLength = 3000;
};


CPPUNIT_TEST_SUITE_NAMED_REGISTRATION(StringOwnTextTest, getTestSuiteName());
