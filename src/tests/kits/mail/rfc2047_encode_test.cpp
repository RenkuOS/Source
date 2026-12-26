/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 *
 * Checks utf8_to_rfc2047(), which encodes header words for outgoing mail.
 * A short word used to get too small a buffer for its base64 encoding; run
 * with the guarded heap (LD_PRELOAD=libroot_debug.so MALLOC_DEBUG=ga1) to see
 * an overflow.
 */


#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <UTF8.h>

#include <mail_encoding.h>
#include <mail_util.h>


struct TestCase {
	const char*	input;
	uint32		charset;
	char		encoding;
	const char*	expected;
};


static const TestCase kTestCases[] = {
	// one byte in ISO-8859-1: 4 bytes of base64
	{ "\xc3\xa9", B_ISO1_CONVERSION, base64, "=?iso-8859-1?b?6Q==?=" },
	// two and four bytes
	{ "\xc3\xa9\xc3\xa9", B_ISO1_CONVERSION, base64, "=?iso-8859-1?b?6ek=?=" },
	{ "\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9", B_ISO1_CONVERSION, base64,
		"=?iso-8859-1?b?6enp6Q==?=" },
	{ "Caf\xc3\xa9 ok", B_ISO1_CONVERSION, base64,
		"=?iso-8859-1?b?Q2Fm6Q==?= ok" },
	{ "\xc3\xa9", B_ISO1_CONVERSION, quoted_printable,
		"=?iso-8859-1?q?=E9?=" },
};


int
main()
{
	int failures = 0;

	for (size_t i = 0; i < sizeof(kTestCases) / sizeof(kTestCases[0]); i++) {
		const TestCase& test = kTestCases[i];
		char* buffer = strdup(test.input);
		ssize_t length = utf8_to_rfc2047(&buffer, strlen(buffer),
			test.charset, test.encoding);

		bool ok = length == (ssize_t)strlen(test.expected)
			&& strcasecmp(buffer, test.expected) == 0;
		printf("%s: \"%s\" -> \"%s\"\n", ok ? "PASS" : "FAIL", test.input,
			length >= 0 ? buffer : "(error)");
		if (!ok)
			failures++;
		free(buffer);
	}

	printf("%d failures\n", failures);
	return failures != 0;
}
