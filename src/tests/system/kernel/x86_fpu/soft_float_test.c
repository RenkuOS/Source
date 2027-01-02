/*
 * Copyright 2026, Errata contributors.
 *
 * SPDX-License-Identifier: MIT
 */

/*
 * soft_float_test [millions of random operands per function]
 *
 * The 32-bit x86 kernel computes floating point numbers in integer code
 * (src/system/kernel/lib/arch/x86/soft_float.c). This builds that file
 * under other names and compares each function with the hardware: on
 * operands made of every pair of a list of special values, and on random
 * ones of three kinds (any bits, exponents close to each other, operands
 * close to each other). NaNs are compared as NaNs, not by their payload,
 * and conversions to integers only where the result fits.
 *
 * Has to be built so that "double" arithmetic is IEEE 754 double precision:
 * with SSE2 (-msse2 -mfpmath=sse on 32-bit x86), the x87 registers would
 * round twice. It also runs on other systems:
 *   cc -O2 -msse2 -mfpmath=sse -ffp-contract=off \
 *     -Isrc/system/kernel/lib/arch/x86 soft_float_test.c -lm
 */


#define SOFT_FLOAT_NAME(name)	test ## name
#include "soft_float.c"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>


static uint64_t sRandom = 0x9e3779b97f4a7c15ULL;
static unsigned long long sChecked;
static int sFailures;


static uint64_t
next_random(void)
{
	/* xorshift64* */
	sRandom ^= sRandom >> 12;
	sRandom ^= sRandom << 25;
	sRandom ^= sRandom >> 27;
	return sRandom * 0x2545f4914f6cdd1dULL;
}


static const uint64_t kSpecialDoubles[] = {
	0x0000000000000000ULL, 0x8000000000000000ULL,	/* zeros */
	0x0000000000000001ULL, 0x8000000000000001ULL,	/* smallest subnormals */
	0x000fffffffffffffULL, 0x0008000000000000ULL,	/* subnormals */
	0x0010000000000000ULL, 0x8010000000000000ULL,	/* smallest normals */
	0x0010000000000001ULL, 0x001fffffffffffffULL,
	0x3ff0000000000000ULL, 0xbff0000000000000ULL,	/* 1, -1 */
	0x3ff0000000000001ULL, 0x3fefffffffffffffULL,
	0x3fe0000000000000ULL, 0x4000000000000000ULL,	/* 0.5, 2 */
	0x4008000000000000ULL, 0x3fd5555555555555ULL,	/* 3, 1/3 */
	0x3fb999999999999aULL, 0x4024000000000000ULL,	/* 0.1, 10 */
	0x41dfffffffc00000ULL, 0x41e0000000000000ULL,	/* 2^31 - 1, 2^31 */
	0xc1e0000000000000ULL, 0x41efffffffe00000ULL,	/* -2^31, 2^32 - 1 */
	0x43e0000000000000ULL, 0xc3e0000000000000ULL,	/* 2^63, -2^63 */
	0x43f0000000000000ULL, 0x433fffffffffffffULL,	/* 2^64, 2^53 - 1 */
	0x4340000000000001ULL, 0x47efffffe0000000ULL,	/* FLT_MAX */
	0x47efffffefffffffULL, 0x47effffff0000000ULL,	/* around it */
	0x36a0000000000000ULL, 0x3690000000000000ULL,	/* float subnormals */
	0x3690000000000001ULL, 0x380fffffffffffffULL,
	0x7fefffffffffffffULL, 0xffefffffffffffffULL,	/* largest */
	0x7fe0000000000000ULL, 0x7fd0000000000000ULL,
	0x7ff0000000000000ULL, 0xfff0000000000000ULL,	/* infinities */
	0x7ff8000000000000ULL, 0xfff8000000000001ULL,	/* quiet NaNs */
	0x7ff0000000000001ULL,							/* signaling NaN */
};
#define SPECIAL_COUNT	(sizeof(kSpecialDoubles) / sizeof(kSpecialDoubles[0]))


static uint64_t
random_double_bits(int kind, uint64_t other)
{
	uint64_t bits = next_random();
	switch (kind) {
		case 0:
			/* anything */
			return bits;
		case 1:
		{
			/* an exponent within 70 of the other one's */
			int exponent = (int)((other >> 52) & 0x7ff)
				+ (int)(next_random() % 141) - 70;
			if (exponent < 0)
				exponent = 0;
			if (exponent > 0x7fe)
				exponent = 0x7fe;
			return (bits & 0x800fffffffffffffULL) | ((uint64_t)exponent << 52);
		}
		default:
			/* the other one, with a few low bits changed */
			return other ^ (bits & 0x80000000000000ffULL);
	}
}


static int
same_double(double a, double b)
{
	if (isnan(a) || isnan(b))
		return isnan(a) && isnan(b);
	return double_to_bits(a) == double_to_bits(b);
}


static int
same_float(float a, float b)
{
	if (isnan(a) || isnan(b))
		return isnan(a) && isnan(b);
	return float_to_bits(a) == float_to_bits(b);
}


static void
failed(const char* what, uint64_t a, uint64_t b, uint64_t found,
	uint64_t expected)
{
	if (sFailures++ < 40) {
		printf("%s: operands %016llx %016llx: found %016llx, expected "
			"%016llx\n", what, (unsigned long long)a, (unsigned long long)b,
			(unsigned long long)found, (unsigned long long)expected);
	}
}


#define CHECK_DOUBLE(name, found, expected)	\
	do {	\
		double f = (found), e = (expected);	\
		if (!same_double(f, e)) {	\
			failed(name, aBits, bBits, double_to_bits(f),	\
				double_to_bits(e));	\
		}	\
	} while (0)

#define CHECK_FLOAT(name, found, expected)	\
	do {	\
		float f = (found), e = (expected);	\
		if (!same_float(f, e))	\
			failed(name, aBits, bBits, float_to_bits(f), float_to_bits(e));	\
	} while (0)

#define CHECK_INT(name, found, expected)	\
	do {	\
		int64_t f = (int64_t)(found), e = (int64_t)(expected);	\
		if (f != e)	\
			failed(name, aBits, bBits, (uint64_t)f, (uint64_t)e);	\
	} while (0)

#define CHECK_TRUTH(name, found, expected)	\
	do {	\
		int f = (found) ? 1 : 0, e = (expected) ? 1 : 0;	\
		if (f != e)	\
			failed(name, aBits, bBits, (uint64_t)f, (uint64_t)e);	\
	} while (0)


static void
check_doubles(uint64_t aBits, uint64_t bBits)
{
	/* volatile: the compiler must not fold or contract what the hardware is
	   to compute */
	volatile double a = bits_to_double(aBits);
	volatile double b = bits_to_double(bBits);

	CHECK_DOUBLE("__adddf3", test__adddf3(a, b), a + b);
	CHECK_DOUBLE("__subdf3", test__subdf3(a, b), a - b);
	CHECK_DOUBLE("__muldf3", test__muldf3(a, b), a * b);
	CHECK_DOUBLE("__divdf3", test__divdf3(a, b), a / b);

	CHECK_TRUTH("__eqdf2", test__eqdf2(a, b) == 0, a == b);
	CHECK_TRUTH("__nedf2", test__nedf2(a, b) != 0, a != b);
	CHECK_TRUTH("__ltdf2", test__ltdf2(a, b) < 0, a < b);
	CHECK_TRUTH("__ledf2", test__ledf2(a, b) <= 0, a <= b);
	CHECK_TRUTH("__gtdf2", test__gtdf2(a, b) > 0, a > b);
	CHECK_TRUTH("__gedf2", test__gedf2(a, b) >= 0, a >= b);
	CHECK_TRUTH("__unorddf2", test__unorddf2(a, b) != 0,
		isnan(a) || isnan(b));

	CHECK_FLOAT("__truncdfsf2", test__truncdfsf2(a), (float)a);
	CHECK_DOUBLE("__extenddfxf2, __truncxfdf2",
		test__truncxfdf2(test__extenddfxf2(a)), a);
	{
		/* what the hardware makes of the same number */
		volatile long double extended = a;
		long double found = test__extenddfxf2(a);
		if (!isnan(a) && memcmp(&found, (void*)&extended, 10) != 0)
			failed("__extenddfxf2", aBits, bBits, 0, 0);
		CHECK_DOUBLE("__truncxfdf2", test__truncxfdf2(extended * 3 / 7),
			(double)(extended * 3 / 7));
		CHECK_FLOAT("__truncxfsf2", test__truncxfsf2(extended * 3 / 7),
			(float)(extended * 3 / 7));
	}

	if (a > -2147483649.0 && a < 2147483648.0)
		CHECK_INT("__fixdfsi", test__fixdfsi(a), (int32_t)a);
	if (a > -1.0 && a < 4294967296.0)
		CHECK_INT("__fixunsdfsi", test__fixunsdfsi(a), (uint32_t)a);
	if (a >= -9223372036854775808.0 && a < 9223372036854775808.0)
		CHECK_INT("__fixdfdi", test__fixdfdi(a), (int64_t)a);
	if (a > -1.0 && a < 18446744073709551616.0)
		CHECK_INT("__fixunsdfdi", test__fixunsdfdi(a), (uint64_t)a);

	/* the same bits as integers */
	CHECK_DOUBLE("__floatdidf", test__floatdidf((int64_t)aBits),
		(double)(int64_t)aBits);
	CHECK_DOUBLE("__floatundidf", test__floatundidf(aBits), (double)aBits);
	CHECK_DOUBLE("__floatsidf", test__floatsidf((int32_t)aBits),
		(double)(int32_t)aBits);
	CHECK_DOUBLE("__floatunsidf", test__floatunsidf((uint32_t)aBits),
		(double)(uint32_t)aBits);
	CHECK_FLOAT("__floatdisf", test__floatdisf((int64_t)aBits),
		(float)(int64_t)aBits);
	CHECK_FLOAT("__floatundisf", test__floatundisf(aBits), (float)aBits);
	CHECK_FLOAT("__floatsisf", test__floatsisf((int32_t)aBits),
		(float)(int32_t)aBits);
	CHECK_FLOAT("__floatunsisf", test__floatunsisf((uint32_t)aBits),
		(float)(uint32_t)aBits);
	/* and shifted, so that the rounding position moves */
	{
		int shift = (int)(bBits & 63);
		CHECK_DOUBLE("__floatdidf (shifted)",
			test__floatdidf((int64_t)aBits >> shift),
			(double)((int64_t)aBits >> shift));
		CHECK_DOUBLE("__floatundidf (shifted)",
			test__floatundidf(aBits >> shift), (double)(aBits >> shift));
		CHECK_FLOAT("__floatdisf (shifted)",
			test__floatdisf((int64_t)aBits >> shift),
			(float)((int64_t)aBits >> shift));
		CHECK_FLOAT("__floatundisf (shifted)",
			test__floatundisf(aBits >> shift), (float)(aBits >> shift));
	}

	sChecked++;
}


static void
check_floats(uint64_t aBits, uint64_t bBits)
{
	volatile float a = bits_to_float((uint32_t)aBits);
	volatile float b = bits_to_float((uint32_t)bBits);

	CHECK_FLOAT("__addsf3", test__addsf3(a, b), a + b);
	CHECK_FLOAT("__subsf3", test__subsf3(a, b), a - b);
	CHECK_FLOAT("__mulsf3", test__mulsf3(a, b), a * b);
	CHECK_FLOAT("__divsf3", test__divsf3(a, b), a / b);

	CHECK_TRUTH("__eqsf2", test__eqsf2(a, b) == 0, a == b);
	CHECK_TRUTH("__nesf2", test__nesf2(a, b) != 0, a != b);
	CHECK_TRUTH("__ltsf2", test__ltsf2(a, b) < 0, a < b);
	CHECK_TRUTH("__lesf2", test__lesf2(a, b) <= 0, a <= b);
	CHECK_TRUTH("__gtsf2", test__gtsf2(a, b) > 0, a > b);
	CHECK_TRUTH("__gesf2", test__gesf2(a, b) >= 0, a >= b);
	CHECK_TRUTH("__unordsf2", test__unordsf2(a, b) != 0,
		isnan(a) || isnan(b));

	CHECK_DOUBLE("__extendsfdf2", test__extendsfdf2(a), (double)a);
	CHECK_FLOAT("__extendsfxf2, __truncxfsf2",
		test__truncxfsf2(test__extendsfxf2(a)), a);

	if (a > -2147483904.0f && a < 2147483648.0f)
		CHECK_INT("__fixsfsi", test__fixsfsi(a), (int32_t)a);
	if (a > -1.0f && a < 4294967296.0f)
		CHECK_INT("__fixunssfsi", test__fixunssfsi(a), (uint32_t)a);
	if (a >= -9223372036854775808.0f && a < 9223372036854775808.0f)
		CHECK_INT("__fixsfdi", test__fixsfdi(a), (int64_t)a);
	if (a > -1.0f && a < 18446744073709551616.0f)
		CHECK_INT("__fixunssfdi", test__fixunssfdi(a), (uint64_t)a);

	sChecked++;
}


static uint32_t
double_bits_as_float(uint64_t bits)
{
	/* the same kind of number in single precision */
	int exponent = (int)((bits >> 52) & 0x7ff);
	int floatExponent;
	if (exponent == 0 || exponent == 0x7ff)
		floatExponent = exponent == 0 ? 0 : 0xff;
	else {
		floatExponent = exponent - 1023 + 127;
		if (floatExponent < 1)
			floatExponent = 1;
		if (floatExponent > 0xfe)
			floatExponent = 0xfe;
	}
	return (uint32_t)((bits >> 63) << 31) | ((uint32_t)floatExponent << 23)
		| (uint32_t)((bits >> 29) & 0x7fffff);
}


int
main(int argc, char** argv)
{
	unsigned long long millions = argc > 1 ? strtoull(argv[1], NULL, 0) : 2;

	for (size_t i = 0; i < SPECIAL_COUNT; i++) {
		for (size_t j = 0; j < SPECIAL_COUNT; j++) {
			check_doubles(kSpecialDoubles[i], kSpecialDoubles[j]);
			check_floats(double_bits_as_float(kSpecialDoubles[i]),
				double_bits_as_float(kSpecialDoubles[j]));
		}
	}

	for (unsigned long long i = 0; i < millions * 1000000; i++) {
		int kind = (int)(i % 3);
		uint64_t a = random_double_bits(0, 0);
		if (i % 7 == 0)
			a = kSpecialDoubles[next_random() % SPECIAL_COUNT];
		uint64_t b = random_double_bits(kind, a);
		check_doubles(a, b);

		uint32_t floatA = (uint32_t)next_random();
		if (i % 7 == 0)
			floatA = double_bits_as_float(a);
		uint32_t floatB = (uint32_t)next_random();
		if (kind == 1) {
			int exponent = (int)((floatA >> 23) & 0xff)
				+ (int)(next_random() % 61) - 30;
			if (exponent < 0)
				exponent = 0;
			if (exponent > 0xfe)
				exponent = 0xfe;
			floatB = (floatB & 0x807fffff) | ((uint32_t)exponent << 23);
		} else if (kind == 2)
			floatB = floatA ^ (floatB & 0x8000001f);
		check_floats(floatA, floatB);
	}

	if (sFailures != 0) {
		printf("FAIL: %d results differ from the hardware's (%llu operand "
			"pairs)\n", sFailures, sChecked);
		return 1;
	}

	printf("PASS: every function agrees with the hardware on %llu operand "
		"pairs\n", sChecked);
	return 0;
}
