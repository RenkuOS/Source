/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


#include <mail_encoding.h>

#include <TestSuiteAddon.h>
#include <cppunit/TestFixture.h>
#include <cppunit/extensions/HelperMacros.h>

#include <string.h>


class Base64Test : public CppUnit::TestFixture {
	CPPUNIT_TEST_SUITE(Base64Test);
	CPPUNIT_TEST(Encode_Padding_StaysInOutput);
	CPPUNIT_TEST(Encode_Decode_RoundTrip);
	CPPUNIT_TEST(Decode_BadCharacter_SkipsOnlyThatLine);
	CPPUNIT_TEST(Decode_BadCharacterInMiddleLine_KeepsOthers);
	CPPUNIT_TEST_SUITE_END();

public:
	void Encode_Padding_StaysInOutput()
	{
		struct {
			const char* input;
			const char* output;
		} tests[] = {
			{ "A", "QQ==" },
			{ "AB", "QUI=" },
			{ "ABC", "QUJD" },
			{ "ABCD", "QUJDRA==" },
		};

		for (size_t i = 0; i < sizeof(tests) / sizeof(tests[0]); i++) {
			char out[16];
			memset(out, '#', sizeof(out));
			size_t length = strlen(tests[i].input);
			ssize_t outLength = encode_base64(out, tests[i].input, length,
				true);
			size_t expectedLength = strlen(tests[i].output);
			CPPUNIT_ASSERT_EQUAL((ssize_t)expectedLength, outLength);
			CPPUNIT_ASSERT(memcmp(out, tests[i].output, expectedLength) == 0);
			// nothing written behind the encoded text
			CPPUNIT_ASSERT_EQUAL('#', out[expectedLength]);
		}
	}

	void Encode_Decode_RoundTrip()
	{
		char data[256];
		for (int i = 0; i < 256; i++)
			data[i] = (char)i;

		for (size_t length = 0; length <= sizeof(data); length++) {
			char encoded[512];
			ssize_t encodedLength = encode_base64(encoded, data, length,
				false);
			CPPUNIT_ASSERT(encodedLength >= 0);
			CPPUNIT_ASSERT((size_t)encodedLength <= sizeof(encoded));

			char decoded[256];
			ssize_t decodedLength = decode_base64(decoded, encoded,
				encodedLength);
			CPPUNIT_ASSERT_EQUAL((ssize_t)length, decodedLength);
			CPPUNIT_ASSERT(memcmp(decoded, data, length) == 0);
		}
	}

	void Decode_BadCharacter_SkipsOnlyThatLine()
	{
		const char* input = "QU-D\nQUJD";
		char out[16];
		ssize_t length = decode_base64(out, input, strlen(input));
		CPPUNIT_ASSERT_EQUAL((ssize_t)3, length);
		CPPUNIT_ASSERT(memcmp(out, "ABC", 3) == 0);
	}

	void Decode_BadCharacterInMiddleLine_KeepsOthers()
	{
		const char* input = "QUJD\r\nRE-G\r\nREVG";
		char out[16];
		ssize_t length = decode_base64(out, input, strlen(input));
		CPPUNIT_ASSERT_EQUAL((ssize_t)6, length);
		CPPUNIT_ASSERT(memcmp(out, "ABCDEF", 6) == 0);
	}
};


CPPUNIT_TEST_SUITE_NAMED_REGISTRATION(Base64Test, getTestSuiteName());
