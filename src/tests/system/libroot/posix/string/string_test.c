/*
 * Copyright 2026, Dru Satori, dru@druware.com.
 * All rights reserved. Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	Checks strlen(), strnlen(), memchr(), memrchr(), strchr(), strchrnul(),
	strrchr(), strcpy(), stpcpy(), strcmp(), strncmp() and memcmp(), plus
	the exported aliases index(), rindex(), __memrchr() and bcmp(), against
	byte-wise reference implementations.

	Every length from 0 to kMaxLength is tested at every start alignment
	modulo kAlign (a few larger lengths at two), once starting that many
	bytes after a PROT_NONE page and once ending that many bytes before
	one. At offset 0 the string touches the guard page, so any read outside
	the string's pages faults and kills the test.
	A fixed-seed random run covers mixed contents. Exits 0 when every check
	passes.
*/


// For memrchr() and strchrnul().
#define _DEFAULT_SOURCE

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/mman.h>
#include <unistd.h>


#define kMaxLength		1024
#define kAlign			64
#define kPairAlign		16
#define kAllPairLength	64
#define kDataSize		(80 * 1024)
#define kRandomCases	100000

#undef bcmp
extern int bcmp(const void* a, const void* b, size_t length);
extern void* __memrchr(const void* source, int value, size_t length);

static const size_t kLongLengths[] = { 4095, 4096, 4097, 65539 };

// Called through volatile pointers so the compiler cannot inline them.
static size_t (*volatile sStrlen)(const char*) = strlen;
static size_t (*volatile sStrnlen)(const char*, size_t) = strnlen;
static void* (*volatile sMemchr)(const void*, int, size_t) = memchr;
static void* (*volatile sMemrchr)(const void*, int, size_t) = memrchr;
static void* (*volatile s__memrchr)(const void*, int, size_t) = __memrchr;
static char* (*volatile sStrchr)(const char*, int) = strchr;
static char* (*volatile sIndex)(const char*, int) = index;
static char* (*volatile sStrchrnul)(const char*, int) = strchrnul;
static char* (*volatile sStrrchr)(const char*, int) = strrchr;
static char* (*volatile sRindex)(const char*, int) = rindex;
static char* (*volatile sStrcpy)(char*, const char*) = strcpy;
static char* (*volatile sStpcpy)(char*, const char*) = stpcpy;
static int (*volatile sStrcmp)(const char*, const char*) = strcmp;
static int (*volatile sStrncmp)(const char*, const char*, size_t) = strncmp;
static int (*volatile sMemcmp)(const void*, const void*, size_t) = memcmp;
static int (*volatile sBcmp)(const void*, const void*, size_t) = bcmp;

//! Data areas of sDataSize bytes, each between two PROT_NONE pages.
static unsigned char* sArea[2];
static size_t sDataSize;
static unsigned sFailures;


static void
fail(const char* function, size_t length, size_t a, size_t b, size_t detail)
{
	if (sFailures++ < 20) {
		printf("FAIL %s length %zu align %zu/%zu detail %zu\n", function,
			length, a, b, detail);
	}
}


// #pragma mark - reference implementations


// The volatile keeps the compiler from turning the loops into library calls.

static size_t
ref_strnlen(const char* string, size_t count)
{
	const volatile char* s = string;
	size_t length = 0;
	while (length < count && s[length] != '\0')
		length++;
	return length;
}


static const char*
ref_memchr(const void* source, int value, size_t length)
{
	const volatile unsigned char* s = source;
	for (size_t i = 0; i < length; i++) {
		if (s[i] == (unsigned char)value)
			return (const char*)source + i;
	}
	return NULL;
}


static const char*
ref_memrchr(const void* source, int value, size_t length)
{
	const volatile unsigned char* s = source;
	while (length-- > 0) {
		if (s[length] == (unsigned char)value)
			return (const char*)source + length;
	}
	return NULL;
}


static int
ref_strncmp(const char* a, const char* b, size_t count)
{
	const volatile unsigned char* x = (const unsigned char*)a;
	const volatile unsigned char* y = (const unsigned char*)b;
	for (size_t i = 0; i < count; i++) {
		if (x[i] != y[i])
			return x[i] < y[i] ? -1 : 1;
		if (x[i] == '\0')
			break;
	}
	return 0;
}


static int
ref_memcmp(const void* a, const void* b, size_t length)
{
	const volatile unsigned char* x = a;
	const volatile unsigned char* y = b;
	for (size_t i = 0; i < length; i++) {
		if (x[i] != y[i])
			return x[i] < y[i] ? -1 : 1;
	}
	return 0;
}


static int
sign(int value)
{
	return (value > 0) - (value < 0);
}


// #pragma mark - test data


static unsigned char*
create_area_between_guards(void)
{
	size_t pageSize = (size_t)sysconf(_SC_PAGESIZE);
	sDataSize = (kDataSize + pageSize - 1) / pageSize * pageSize;
	unsigned char* base = mmap(NULL, sDataSize + 2 * pageSize,
		PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (base == MAP_FAILED
		|| mprotect(base, pageSize, PROT_NONE) != 0
		|| mprotect(base + pageSize + sDataSize, pageSize, PROT_NONE) != 0) {
		return NULL;
	}
	return base + pageSize;
}


//! Returns where \a size bytes start: at \a align, or ending at the guard.
static char*
place(int area, size_t size, size_t align, int atEnd)
{
	if (atEnd)
		return (char*)sArea[area] + sDataSize - size - align;
	return (char*)sArea[area] + align;
}


/*!	Fills \a length non-NUL bytes and a terminator. Body bytes never equal
	'X' or 0xa5, the values the search tests look for.
*/
static void
fill_string(char* string, size_t length, uint32_t seed)
{
	for (size_t i = 0; i < length; i++) {
		uint32_t x = ((uint32_t)i + seed) * 2654435761u;
		unsigned char c = (unsigned char)(x >> 24) | 1;
		if (c == 'X' || c == 0xa5)
			c = 'a';
		string[i] = (char)c;
	}
	string[length] = '\0';
}


// #pragma mark - tests


//! Checks the search functions for \a value in the string at \a s.
static void
check_search(const char* s, size_t length, int value, size_t align)
{
	size_t size = ref_strnlen(s, SIZE_MAX) + 1;
	const char* first = ref_memchr(s, value, size);
	const char* last = ref_memrchr(s, value, size);
	const char* nul = s + size - 1;
	size_t half = length / 2;

	if (sMemchr(s, value, size) != first)
		fail("memchr", length, align, (size_t)value, 0);
	if (sMemchr(s, value, half) != ref_memchr(s, value, half))
		fail("memchr", length, align, (size_t)value, half);
	if (sMemrchr(s, value, size) != last
		|| s__memrchr(s, value, size) != last)
		fail("memrchr", length, align, (size_t)value, 0);
	if (sMemrchr(s, value, half) != ref_memrchr(s, value, half))
		fail("memrchr", length, align, (size_t)value, half);
	if (sStrchr(s, value) != first || sIndex(s, value) != first)
		fail("strchr", length, align, (size_t)value, 0);
	if (sStrchrnul(s, value) != (first != NULL ? first : nul))
		fail("strchrnul", length, align, (size_t)value, 0);
	if (sStrrchr(s, value) != last || sRindex(s, value) != last)
		fail("strrchr", length, align, (size_t)value, 0);
}


//! Tests the single string functions on a string at \a s.
static void
test_string(char* s, size_t length, size_t align)
{
	fill_string(s, length, (uint32_t)(length + align));
	if (sStrlen(s) != length)
		fail("strlen", length, align, 0, sStrlen(s));
	size_t counts[] = { 0, length / 2, length, length + 1, SIZE_MAX };
	for (size_t i = 0; i < sizeof(counts) / sizeof(counts[0]); i++) {
		if (sStrnlen(s, counts[i]) != ref_strnlen(s, counts[i]))
			fail("strnlen", length, align, 0, counts[i]);
	}
	// 'X' is not in the string, then only at the last byte; 0xa5 (passed
	// with a high bit set in the int) at the first byte and in the middle,
	// so that its first and last match differ.
	check_search(s, length, 0, align);
	check_search(s, length, 'X', align);
	if (length > 0) {
		s[length - 1] = 'X';
		s[0] = s[length / 2] = (char)0xa5;
		check_search(s, length, 'X', align);
		check_search(s, length, 0x100 | 0xa5, align);
		fill_string(s, length, (uint32_t)(length + align));
	}

	// Without a terminator, the length + 1 bytes reach up to the guard when
	// the string is placed at the end.
	s[length] = 'Y';
	if (sStrnlen(s, length + 1) != length + 1
		|| sMemchr(s, 0, length + 1) != NULL
		|| sMemrchr(s, 0, length + 1) != NULL)
		fail("unterminated", length, align, 0, 0);
	s[length] = '\0';
}


static void
test_copy(const char* source, char* dest, size_t length, size_t a, size_t b)
{
	static const size_t kGuard = 16;
	memset(dest - kGuard, 0x5a, length + 1 + 2 * kGuard);
	if (sStrcpy(dest, source) != dest)
		fail("strcpy return", length, a, b, 0);
	if (ref_memcmp(dest, source, length + 1) != 0)
		fail("strcpy", length, a, b, 0);
	memset(dest, 0x5a, length + 1);
	if (sStpcpy(dest, source) != dest + length)
		fail("stpcpy return", length, a, b, 0);
	if (ref_memcmp(dest, source, length + 1) != 0)
		fail("stpcpy", length, a, b, 0);
	for (size_t i = 0; i < kGuard; i++) {
		if ((unsigned char)dest[-1 - (ssize_t)i] != 0x5a
			|| (unsigned char)dest[length + 1 + i] != 0x5a)
			fail("strcpy/stpcpy guard", length, a, b, i);
	}
}


//! Compares \a x and \a y with every function and every count in \a counts.
static void
check_compare(const char* x, const char* y, size_t length, size_t a, size_t b,
	const size_t* counts, size_t countCount)
{
	if (sign(sStrcmp(x, y)) != ref_strncmp(x, y, SIZE_MAX))
		fail("strcmp", length, a, b, 0);
	for (size_t i = 0; i < countCount; i++) {
		size_t n = counts[i];
		if (sign(sStrncmp(x, y, n)) != ref_strncmp(x, y, n))
			fail("strncmp", length, a, b, n);
		if (n > length + 1)
			continue;
		int expected = ref_memcmp(x, y, n);
		if (sign(sMemcmp(x, y, n)) != expected)
			fail("memcmp", length, a, b, n);
		if ((sBcmp(x, y, n) != 0) != (expected != 0))
			fail("bcmp", length, a, b, n);
	}
}


/*!	Compares two equal strings, then strings that differ at \a position
	(with bytes on both sides of 0x80), in both argument orders.
*/
static void
test_compare(char* x, char* y, size_t length, size_t a, size_t b,
	size_t position)
{
	fill_string(x, length, 7);
	fill_string(y, length, 7);
	size_t counts[] = { 0, position, position + 1, length, length + 1,
		length + 9, SIZE_MAX };
	size_t countCount = sizeof(counts) / sizeof(counts[0]);
	check_compare(x, y, length, a, b, counts, countCount);

	if (position < length) {
		x[position] = (char)0x81;
		y[position] = 0x7f;
	} else {
		// y is the longer string: its terminator becomes a 0x81.
		y[length] = (char)0x81;
		y[length + 1] = '\0';
	}
	check_compare(x, y, length, a, b, counts, countCount);
	check_compare(y, x, length, b, a, counts, countCount);
}


//! Runs the two-string tests for one pair of alignments.
static void
test_pair(size_t length, size_t a, size_t b, int atEnd, int everyPosition)
{
	// Room for the longer string of test_compare() and for the copy guards.
	char* x = place(0, length + 2, a, atEnd);
	char* y = place(1, length + 2, b, atEnd);

	if (everyPosition) {
		for (size_t position = 0; position <= length; position++)
			test_compare(x, y, length, a, b, position);
	} else {
		test_compare(x, y, length, a, b, 0);
		test_compare(x, y, length, a, b, length / 2);
		test_compare(x, y, length, a, b, length);
	}

	// The source ends at the guard page when placed at the end.
	if (atEnd)
		x++;
	fill_string(x, length, 11);
	test_copy(x, place(1, length + 17, b, atEnd) + (atEnd ? 0 : 16), length,
		a, b);
}


/*!	Lengths up to kMaxLength are tested at every alignment, the longer ones
	at alignment 0 and at one more. To keep the run time down, only short
	strings are compared and copied at every pair of alignments, longer ones
	at one pair that changes with the length.
*/
static void
test_length(size_t length)
{
	for (int atEnd = 0; atEnd < 2; atEnd++) {
		for (size_t align = 0; align < kAlign; align++) {
			if (length <= kMaxLength || align == 0
				|| align == length % kAlign) {
				test_string(place(0, length + 1, align, atEnd), length,
					align);
			}
		}
		for (size_t a = 0; a < kPairAlign; a++) {
			for (size_t b = 0; b < kPairAlign; b++) {
				if (length <= kAllPairLength
					|| (a == length % kPairAlign
						&& b == length / kPairAlign % kPairAlign)) {
					test_pair(length, a, b, atEnd, length <= 16);
				}
			}
		}
	}
}


/*!	Random strings over a small alphabet, so that matches, differences
	and early terminators are frequent.
*/
static void
test_random(void)
{
	static const char kAlphabet[] = { 'a', 'X', (char)0xa5, (char)0x80, 1, 0 };
	srand(1);
	for (int i = 0; i < kRandomCases; i++) {
		size_t length = (size_t)rand() % 300;
		size_t a = (size_t)rand() % kAlign;
		size_t b = (size_t)rand() % kAlign;
		char* x = place(0, length + 1, a, rand() & 1);
		char* y = place(1, length + 1, b, rand() & 1);
		for (size_t j = 0; j < length; j++) {
			x[j] = kAlphabet[rand() % sizeof(kAlphabet)];
			y[j] = rand() % 4 == 0 ? kAlphabet[rand() % sizeof(kAlphabet)]
				: x[j];
		}
		x[length] = y[length] = '\0';

		int value = kAlphabet[rand() % sizeof(kAlphabet)];
		size_t n = (size_t)rand() % (length + 1);
		if (sStrlen(x) != ref_strnlen(x, SIZE_MAX)
			|| sStrnlen(x, n) != ref_strnlen(x, n))
			fail("random strlen/strnlen", length, a, b, (size_t)i);
		if (sMemchr(x, value, n) != ref_memchr(x, value, n)
			|| sMemrchr(x, value, n) != ref_memrchr(x, value, n))
			fail("random memchr/memrchr", length, a, b, (size_t)i);
		size_t size = ref_strnlen(x, SIZE_MAX) + 1;
		const char* first = ref_memchr(x, value, size);
		if (sStrchr(x, value) != first
			|| sStrchrnul(x, value) != (first != NULL ? first : x + size - 1)
			|| sStrrchr(x, value) != ref_memrchr(x, value, size))
			fail("random strchr/strchrnul/strrchr", length, a, b, (size_t)i);
		if (sign(sStrcmp(x, y)) != ref_strncmp(x, y, SIZE_MAX)
			|| sign(sStrncmp(x, y, n)) != ref_strncmp(x, y, n)
			|| sign(sMemcmp(x, y, n)) != ref_memcmp(x, y, n))
			fail("random strcmp/strncmp/memcmp", length, a, b, (size_t)i);
	}
}


int
main()
{
	sArea[0] = create_area_between_guards();
	sArea[1] = create_area_between_guards();
	if (sArea[0] == NULL || sArea[1] == NULL) {
		printf("could not create the guarded areas\n");
		return 1;
	}

	for (size_t length = 0; length <= kMaxLength; length++)
		test_length(length);
	for (size_t i = 0; i < sizeof(kLongLengths) / sizeof(kLongLengths[0]); i++)
		test_length(kLongLengths[i]);
	test_random();

	if (sFailures != 0) {
		printf("%u failures\n", sFailures);
		return 1;
	}
	printf("string functions: all tests passed\n");
	return 0;
}
