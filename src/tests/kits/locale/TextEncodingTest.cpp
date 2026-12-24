/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */


#include <String.h>
#include <TextEncoding.h>

#include <TestSuiteAddon.h>
#include <cppunit/TestFixture.h>
#include <cppunit/extensions/HelperMacros.h>


using BPrivate::BTextEncoding;


// "日本語のテキスト"
static const char kShiftJIS[]
	= "\x93\xfa\x96\x7b\x8c\xea\x82\xcc\x83\x65\x83\x4c\x83\x58\x83\x67";
static const char kShiftJISAsUTF8[]
	= "\xe6\x97\xa5\xe6\x9c\xac\xe8\xaa\x9e\xe3\x81\xae\xe3\x83\x86\xe3\x82\xad"
		"\xe3\x82\xb9\xe3\x83\x88";

// "日本abc語"
static const char kISO2022JP[]
	= "\x1b\x24\x42\x46\x7c\x4b\x5c\x1b\x28\x42\x61\x62\x63\x1b\x24\x42\x38\x6c"
		"\x1b\x28\x42";
static const char kISO2022JPAsUTF8[]
	= "\xe6\x97\xa5\xe6\x9c\xac\x61\x62\x63\xe8\xaa\x9e";


class TextEncodingTest : public CppUnit::TestFixture {
	CPPUNIT_TEST_SUITE(TextEncodingTest);
	CPPUNIT_TEST(Decode_ShiftJISSplitInCharacter_SameAsOneCall);
	CPPUNIT_TEST(Decode_ISO2022JPSplitInShiftState_KeepsState);
	CPPUNIT_TEST(Decode_SmallOutputBuffer_LosesNothing);
	CPPUNIT_TEST(Flush_TruncatedCharacter_OutputsSubstitute);
	CPPUNIT_TEST_SUITE_END();

	// Decodes text in two calls, the first one with firstChunk bytes, then
	// flushes. Every chunk must be fully consumed.
	BString _Decode(const char* encoding, const char* text, size_t length,
		size_t firstChunk)
	{
		BTextEncoding codec(encoding);
		BString result;
		char buffer[256];

		size_t chunks[2] = { firstChunk, length - firstChunk };
		for (int i = 0; i < 2; i++) {
			size_t inputLength = chunks[i];
			size_t outputLength = sizeof(buffer);
			CPPUNIT_ASSERT_EQUAL(B_OK,
				codec.Decode(text, inputLength, buffer, outputLength));
			CPPUNIT_ASSERT_EQUAL(chunks[i], inputLength);
			result.Append(buffer, outputLength);
			text += chunks[i];
		}

		size_t outputLength = sizeof(buffer);
		if (codec.Flush(buffer, outputLength) == B_OK)
			result.Append(buffer, outputLength);
		else
			result << "<Flush() failed>";
		return result;
	}

	void Decode_ShiftJISSplitInCharacter_SameAsOneCall()
	{
		size_t length = sizeof(kShiftJIS) - 1;
		// 3 ends in the middle of the second character, 1 after the first
		// byte of the first one
		CPPUNIT_ASSERT_EQUAL(BString(kShiftJISAsUTF8),
			_Decode("Shift_JIS", kShiftJIS, length, 3));
		CPPUNIT_ASSERT_EQUAL(BString(kShiftJISAsUTF8),
			_Decode("Shift_JIS", kShiftJIS, length, 1));
		CPPUNIT_ASSERT_EQUAL(BString(kShiftJISAsUTF8),
			_Decode("Shift_JIS", kShiftJIS, length, length));
	}

	void Decode_ISO2022JPSplitInShiftState_KeepsState()
	{
		size_t length = sizeof(kISO2022JP) - 1;
		// 5 ends after the first character, in the double-byte shift state;
		// 4 in the middle of that character
		CPPUNIT_ASSERT_EQUAL(BString(kISO2022JPAsUTF8),
			_Decode("ISO-2022-JP", kISO2022JP, length, 5));
		CPPUNIT_ASSERT_EQUAL(BString(kISO2022JPAsUTF8),
			_Decode("ISO-2022-JP", kISO2022JP, length, 4));
		CPPUNIT_ASSERT_EQUAL(BString(kISO2022JPAsUTF8),
			_Decode("ISO-2022-JP", kISO2022JP, length, length));
	}

	void Decode_SmallOutputBuffer_LosesNothing()
	{
		BTextEncoding codec("Shift_JIS");
		BString result;
		const char* text = kShiftJIS;
		size_t left = sizeof(kShiftJIS) - 1;
		char buffer[4];

		for (int i = 0; i < 100; i++) {
			size_t inputLength = left;
			size_t outputLength = sizeof(buffer);
			CPPUNIT_ASSERT_EQUAL(B_OK,
				codec.Decode(text, inputLength, buffer, outputLength));
			result.Append(buffer, outputLength);
			text += inputLength;
			left -= inputLength;
			if (left == 0 && outputLength == 0)
				break;
		}

		size_t outputLength = sizeof(buffer);
		CPPUNIT_ASSERT_EQUAL(B_OK, codec.Flush(buffer, outputLength));
		result.Append(buffer, outputLength);
		CPPUNIT_ASSERT_EQUAL(BString(kShiftJISAsUTF8), result);
	}

	void Flush_TruncatedCharacter_OutputsSubstitute()
	{
		BTextEncoding codec("Shift_JIS");
		char buffer[16];

		// the first byte of a double-byte character, then the end
		size_t inputLength = 1;
		size_t outputLength = sizeof(buffer);
		CPPUNIT_ASSERT_EQUAL(B_OK,
			codec.Decode(kShiftJIS, inputLength, buffer, outputLength));
		CPPUNIT_ASSERT_EQUAL((size_t)0, outputLength);

		// ICU substitutes it (U+001A for Shift_JIS) instead of dropping it
		outputLength = sizeof(buffer);
		CPPUNIT_ASSERT_EQUAL(B_OK, codec.Flush(buffer, outputLength));
		CPPUNIT_ASSERT(outputLength > 0);
	}
};


CPPUNIT_TEST_SUITE_NAMED_REGISTRATION(TextEncodingTest, getTestSuiteName());
