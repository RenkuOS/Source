/*
 * Copyright 2026, Errata contributors.
 *
 * SPDX-License-Identifier: MIT
 */

/*
 * Floating point arithmetic in integer code, for the 32-bit x86 kernel.
 *
 * The kernel does not save the x87 state when it is entered, so the
 * registers still hold what the interrupted thread put there, and the
 * kernel and its add-ons are built without x87, MMX and SSE instructions
 * (see KernelArchitectureSetup in build/jam/ArchitectureRules). The compiler
 * then calls these functions for the little floating point arithmetic there
 * is in kernel code: driver and partition priorities, printf("%f"), strtod(),
 * float and double keys of file system indices.
 *
 * These are the libgcc entry points, with the semantics IEEE 754 gives the
 * operations in the default environment: round to nearest even, no traps,
 * no exception flags. Single precision arithmetic is done in double
 * precision and rounded once more, which gives the correctly rounded result
 * for these four operations, as double precision has more than twice the
 * digits.
 *
 * src/tests/system/kernel/x86_fpu/soft_float_test.c compares every function
 * with the hardware.
 */


#include <stdint.h>


/* the test builds this file under other names, next to the real ones */
#ifndef SOFT_FLOAT_NAME
#	define SOFT_FLOAT_NAME(name)	name
#endif

/* only the compiler calls these functions, no header declares them */
#pragma GCC diagnostic ignored "-Wmissing-prototypes"

#define DOUBLE_FRACTION_BITS	52
#define DOUBLE_EXPONENT_MAX		0x7ff
#define DOUBLE_EXPONENT_BIAS	1023
#define DOUBLE_SIGN				0x8000000000000000ULL
#define DOUBLE_INFINITY			0x7ff0000000000000ULL
#define DOUBLE_QUIET			0x0008000000000000ULL
	/* what x86 hardware makes of an invalid operation */
#define DOUBLE_DEFAULT_NAN		0xfff8000000000000ULL

#define FLOAT_FRACTION_BITS		23
#define FLOAT_EXPONENT_MAX		0xff
#define FLOAT_EXPONENT_BIAS		127
#define FLOAT_SIGN				0x80000000U
#define FLOAT_INFINITY			0x7f800000U
#define FLOAT_QUIET				0x00400000U

/* A number is worked on as sign, exponent and a 64-bit significand whose
   leading one is bit 62: the value is significand / 2^62 * 2^exponent. */
#define LEADING_BIT				62

typedef union {
	double		value;
	uint64_t	bits;
} double_bits;

typedef union {
	float		value;
	uint32_t	bits;
} float_bits;

typedef struct {
	int			sign;
	int			exponent;		/* unbiased */
	uint64_t	significand;	/* 0 for zero */
	int			infinite;
	int			nan;
} unpacked;


static inline uint64_t
double_to_bits(double value)
{
	double_bits both;
	both.value = value;
	return both.bits;
}


static inline double
bits_to_double(uint64_t bits)
{
	double_bits both;
	both.bits = bits;
	return both.value;
}


static inline uint32_t
float_to_bits(float value)
{
	float_bits both;
	both.value = value;
	return both.bits;
}


static inline float
bits_to_float(uint32_t bits)
{
	float_bits both;
	both.bits = bits;
	return both.value;
}


static int
leading_zeros(uint64_t value)
{
	/* value != 0 */
	int count = 0;
	if ((value >> 32) == 0) {
		count += 32;
		value <<= 32;
	}
	if ((value >> 48) == 0) {
		count += 16;
		value <<= 16;
	}
	if ((value >> 56) == 0) {
		count += 8;
		value <<= 8;
	}
	if ((value >> 60) == 0) {
		count += 4;
		value <<= 4;
	}
	if ((value >> 62) == 0) {
		count += 2;
		value <<= 2;
	}
	if ((value >> 63) == 0)
		count += 1;
	return count;
}


/*	Shifts right and keeps in bit 0 whether a one was shifted out. */
static uint64_t
shift_right_sticky(uint64_t value, int count)
{
	if (count <= 0)
		return value;
	if (count >= 64)
		return value != 0;
	return (value >> count) | ((value << (64 - count)) != 0);
}


static void
multiply_64(uint64_t a, uint64_t b, uint64_t* _high, uint64_t* _low)
{
	uint32_t aLow = (uint32_t)a;
	uint32_t aHigh = (uint32_t)(a >> 32);
	uint32_t bLow = (uint32_t)b;
	uint32_t bHigh = (uint32_t)(b >> 32);

	uint64_t low = (uint64_t)aLow * bLow;
	uint64_t middle1 = (uint64_t)aLow * bHigh;
	uint64_t middle2 = (uint64_t)aHigh * bLow;
	uint64_t high = (uint64_t)aHigh * bHigh;

	uint64_t middle = middle1 + middle2;
	if (middle < middle1)
		high += 1ULL << 32;
	high += middle >> 32;
	middle <<= 32;
	low += middle;
	if (low < middle)
		high++;

	*_high = high;
	*_low = low;
}


static void
unpack_bits(uint64_t fraction, int exponent, int sign, int fractionBits,
	int exponentMax, int bias, unpacked* number)
{
	number->sign = sign;
	number->infinite = 0;
	number->nan = 0;

	if (exponent == exponentMax) {
		number->infinite = fraction == 0;
		number->nan = fraction != 0;
		number->exponent = 0;
		/* a NaN keeps its fraction, left aligned below the leading bit */
		number->significand = fraction << (LEADING_BIT - fractionBits);
		return;
	}

	if (exponent == 0) {
		if (fraction == 0) {
			number->exponent = 0;
			number->significand = 0;
			return;
		}
		/* subnormal */
		int shift = leading_zeros(fraction) - (63 - LEADING_BIT);
		number->significand = fraction << shift;
		number->exponent = 1 - bias - fractionBits + LEADING_BIT - shift;
		return;
	}

	number->significand = (fraction | (1ULL << fractionBits))
		<< (LEADING_BIT - fractionBits);
	number->exponent = exponent - bias;
}


static void
unpack_double(double value, unpacked* number)
{
	uint64_t bits = double_to_bits(value);
	unpack_bits(bits & ((1ULL << DOUBLE_FRACTION_BITS) - 1),
		(int)(bits >> DOUBLE_FRACTION_BITS) & DOUBLE_EXPONENT_MAX,
		(int)(bits >> 63), DOUBLE_FRACTION_BITS, DOUBLE_EXPONENT_MAX,
		DOUBLE_EXPONENT_BIAS, number);
}


static void
unpack_float(float value, unpacked* number)
{
	uint32_t bits = float_to_bits(value);
	unpack_bits(bits & ((1U << FLOAT_FRACTION_BITS) - 1),
		(int)(bits >> FLOAT_FRACTION_BITS) & FLOAT_EXPONENT_MAX,
		(int)(bits >> 31), FLOAT_FRACTION_BITS, FLOAT_EXPONENT_MAX,
		FLOAT_EXPONENT_BIAS, number);
}


/*	Rounds sign, exponent and significand (leading one in bit 62, or zero) to
	the format and returns its bits without the sign.
*/
static uint64_t
round_and_pack(int exponent, uint64_t significand, int fractionBits,
	int exponentMax, int bias)
{
	if (significand == 0)
		return 0;

	int extraBits = LEADING_BIT - fractionBits;
	int biased = exponent + bias;
	if (biased >= exponentMax)
		return (uint64_t)exponentMax << fractionBits;
	if (biased <= 0) {
		/* subnormal, or too small for that */
		significand = shift_right_sticky(significand, 1 - biased);
		biased = 0;
	} else {
		/* the leading one of the rounded significand adds the one again */
		biased--;
	}

	uint64_t half = 1ULL << (extraBits - 1);
	uint64_t rest = significand & ((1ULL << extraBits) - 1);
	significand >>= extraBits;
	if (rest > half || (rest == half && (significand & 1) != 0))
		significand++;

	/* A carry out of the significand increments the exponent, up to the
	   infinity, and so does a subnormal number that rounds to the smallest
	   normal one. */
	return ((uint64_t)biased << fractionBits) + significand;
}


static double
pack_double(const unpacked* number)
{
	uint64_t sign = number->sign != 0 ? DOUBLE_SIGN : 0;
	if (number->nan) {
		return bits_to_double(sign | DOUBLE_INFINITY | DOUBLE_QUIET
			| (number->significand >> (LEADING_BIT - DOUBLE_FRACTION_BITS)));
	}
	if (number->infinite)
		return bits_to_double(sign | DOUBLE_INFINITY);
	return bits_to_double(sign | round_and_pack(number->exponent,
		number->significand, DOUBLE_FRACTION_BITS, DOUBLE_EXPONENT_MAX,
		DOUBLE_EXPONENT_BIAS));
}


static float
pack_float(const unpacked* number)
{
	uint32_t sign = number->sign != 0 ? FLOAT_SIGN : 0;
	if (number->nan) {
		return bits_to_float(sign | FLOAT_INFINITY | FLOAT_QUIET
			| (uint32_t)(number->significand
				>> (LEADING_BIT - FLOAT_FRACTION_BITS)));
	}
	if (number->infinite)
		return bits_to_float(sign | FLOAT_INFINITY);
	return bits_to_float(sign | (uint32_t)round_and_pack(number->exponent,
		number->significand, FLOAT_FRACTION_BITS, FLOAT_EXPONENT_MAX,
		FLOAT_EXPONENT_BIAS));
}


/*	Brings the leading one of a significand that is not zero to bit 62. */
static void
normalize(unpacked* number)
{
	int zeros = leading_zeros(number->significand);
	if (zeros == 0) {
		number->significand = shift_right_sticky(number->significand, 1);
		number->exponent++;
	} else {
		number->significand <<= zeros - 1;
		number->exponent -= zeros - 1;
	}
}


// #pragma mark - double precision arithmetic


static double
add_doubles(double left, double right, int negateRight)
{
	unpacked a, b;
	unpack_double(left, &a);
	unpack_double(right, &b);
	b.sign ^= negateRight;

	if (a.nan)
		return pack_double(&a);
	if (b.nan) {
		b.sign ^= negateRight;
		return pack_double(&b);
	}
	if (a.infinite) {
		if (b.infinite && a.sign != b.sign)
			return bits_to_double(DOUBLE_DEFAULT_NAN);
		return pack_double(&a);
	}
	if (b.infinite)
		return pack_double(&b);
	if (b.significand == 0) {
		if (a.significand == 0) {
			/* (+0) + (-0) is +0, (-0) + (-0) is -0 */
			a.sign &= b.sign;
		}
		return pack_double(&a);
	}
	if (a.significand == 0)
		return pack_double(&b);

	/* a is the one with the larger magnitude */
	if (a.exponent < b.exponent || (a.exponent == b.exponent
			&& a.significand < b.significand)) {
		unpacked swap = a;
		a = b;
		b = swap;
	}
	b.significand = shift_right_sticky(b.significand,
		a.exponent - b.exponent);

	if (a.sign == b.sign) {
		a.significand += b.significand;
	} else {
		a.significand -= b.significand;
		if (a.significand == 0) {
			a.sign = 0;
			return pack_double(&a);
		}
	}
	normalize(&a);
	return pack_double(&a);
}


double
SOFT_FLOAT_NAME(__adddf3)(double a, double b)
{
	return add_doubles(a, b, 0);
}


double
SOFT_FLOAT_NAME(__subdf3)(double a, double b)
{
	return add_doubles(a, b, 1);
}


double
SOFT_FLOAT_NAME(__muldf3)(double left, double right)
{
	unpacked a, b;
	unpack_double(left, &a);
	unpack_double(right, &b);

	if (a.nan)
		return pack_double(&a);
	if (b.nan)
		return pack_double(&b);
	a.sign ^= b.sign;
	if (a.infinite || b.infinite) {
		if ((!a.infinite && a.significand == 0)
			|| (!b.infinite && b.significand == 0)) {
			return bits_to_double(DOUBLE_DEFAULT_NAN);
		}
		a.infinite = 1;
		return pack_double(&a);
	}
	if (a.significand == 0 || b.significand == 0) {
		a.significand = 0;
		return pack_double(&a);
	}

	/* the product of two significands in [2^62, 2^63) is in [2^124, 2^126) */
	uint64_t high, low;
	multiply_64(a.significand, b.significand, &high, &low);
	a.significand = (high << 2) | (low >> 62) | ((low << 2) != 0);
	a.exponent += b.exponent;
	normalize(&a);
	return pack_double(&a);
}


double
SOFT_FLOAT_NAME(__divdf3)(double left, double right)
{
	unpacked a, b;
	unpack_double(left, &a);
	unpack_double(right, &b);

	if (a.nan)
		return pack_double(&a);
	if (b.nan)
		return pack_double(&b);
	a.sign ^= b.sign;
	if (a.infinite) {
		if (b.infinite)
			return bits_to_double(DOUBLE_DEFAULT_NAN);
		return pack_double(&a);
	}
	if (b.infinite) {
		a.significand = 0;
		return pack_double(&a);
	}
	if (b.significand == 0) {
		if (a.significand == 0)
			return bits_to_double(DOUBLE_DEFAULT_NAN);
		a.infinite = 1;
		return pack_double(&a);
	}
	if (a.significand == 0)
		return pack_double(&a);

	/* make the quotient of the significands one in [1, 2) */
	uint64_t rest = a.significand;
	a.exponent -= b.exponent;
	if (rest < b.significand) {
		rest <<= 1;
		a.exponent--;
	}

	uint64_t quotient = 0;
	for (int bit = LEADING_BIT; bit >= 0; bit--) {
		if (rest >= b.significand) {
			rest -= b.significand;
			quotient |= 1ULL << bit;
		}
		rest <<= 1;
	}
	a.significand = quotient | (rest != 0);
	return pack_double(&a);
}


// #pragma mark - comparisons


/*	Returns -1, 0 or 1 for less, equal and greater, 2 for unordered. */
static int
compare(const unpacked* a, const unpacked* b)
{
	if (a->nan || b->nan)
		return 2;

	int aZero = !a->infinite && a->significand == 0;
	int bZero = !b->infinite && b->significand == 0;
	if (aZero && bZero)
		return 0;
	if (aZero)
		return b->sign != 0 ? 1 : -1;
	if (bZero)
		return a->sign != 0 ? -1 : 1;
	if (a->sign != b->sign)
		return a->sign != 0 ? -1 : 1;

	int magnitude;
	if (a->infinite || b->infinite) {
		magnitude = a->infinite - b->infinite;
	} else if (a->exponent != b->exponent) {
		magnitude = a->exponent < b->exponent ? -1 : 1;
	} else if (a->significand != b->significand) {
		magnitude = a->significand < b->significand ? -1 : 1;
	} else
		magnitude = 0;

	return a->sign != 0 ? -magnitude : magnitude;
}


static int
compare_doubles(double left, double right)
{
	unpacked a, b;
	unpack_double(left, &a);
	unpack_double(right, &b);
	return compare(&a, &b);
}


static int
compare_floats(float left, float right)
{
	unpacked a, b;
	unpack_float(left, &a);
	unpack_float(right, &b);
	return compare(&a, &b);
}


/*	What libgcc's callers test: a == b is __eqdf2() == 0, a != b is
	__nedf2() != 0, a < b is __ltdf2() < 0, a <= b is __ledf2() <= 0, a > b
	is __gtdf2() > 0 and a >= b is __gedf2() >= 0. With a NaN all of them but
	!= have to be false.
*/
#define COMPARISONS(type, suffix, compareFunction)	\
	int	\
	SOFT_FLOAT_NAME(__eq ## suffix ## 2)(type a, type b)	\
	{	\
		return compareFunction(a, b) != 0;	\
	}	\
	\
	int	\
	SOFT_FLOAT_NAME(__ne ## suffix ## 2)(type a, type b)	\
	{	\
		return compareFunction(a, b) != 0;	\
	}	\
	\
	int	\
	SOFT_FLOAT_NAME(__lt ## suffix ## 2)(type a, type b)	\
	{	\
		int result = compareFunction(a, b);	\
		return result == 2 ? 1 : result;	\
	}	\
	\
	int	\
	SOFT_FLOAT_NAME(__le ## suffix ## 2)(type a, type b)	\
	{	\
		int result = compareFunction(a, b);	\
		return result == 2 ? 1 : result;	\
	}	\
	\
	int	\
	SOFT_FLOAT_NAME(__gt ## suffix ## 2)(type a, type b)	\
	{	\
		int result = compareFunction(a, b);	\
		return result == 2 ? -1 : result;	\
	}	\
	\
	int	\
	SOFT_FLOAT_NAME(__ge ## suffix ## 2)(type a, type b)	\
	{	\
		int result = compareFunction(a, b);	\
		return result == 2 ? -1 : result;	\
	}	\
	\
	int	\
	SOFT_FLOAT_NAME(__unord ## suffix ## 2)(type a, type b)	\
	{	\
		return compareFunction(a, b) == 2;	\
	}

COMPARISONS(double, df, compare_doubles)
COMPARISONS(float, sf, compare_floats)


// #pragma mark - conversions between the formats


double
SOFT_FLOAT_NAME(__extendsfdf2)(float value)
{
	unpacked number;
	unpack_float(value, &number);
	return pack_double(&number);
}


float
SOFT_FLOAT_NAME(__truncdfsf2)(double value)
{
	unpacked number;
	unpack_double(value, &number);
	return pack_float(&number);
}


/*	The x87 extended format, which "long double" still is: 64 bits of
	significand with the leading one explicit, then sign and a 15-bit
	exponent. Nothing in the kernel computes with it; a double is widened to
	it where a "long double" is declared.
*/
typedef union {
	long double		value;
	struct {
		uint64_t	significand;
		uint16_t	signAndExponent;
	} parts;
} extended_bits;


static long double
pack_extended(const unpacked* number)
{
	extended_bits both;
	both.value = 0;
	uint16_t sign = number->sign != 0 ? 0x8000 : 0;
	if (number->nan) {
		both.parts.signAndExponent = sign | 0x7fff;
		both.parts.significand = 0xc000000000000000ULL
			| (number->significand << 1);
	} else if (number->infinite) {
		both.parts.signAndExponent = sign | 0x7fff;
		both.parts.significand = 0x8000000000000000ULL;
	} else if (number->significand == 0) {
		both.parts.signAndExponent = sign;
		both.parts.significand = 0;
	} else {
		/* every float and double is a normal number in this format */
		both.parts.signAndExponent = sign | (uint16_t)(number->exponent + 16383);
		both.parts.significand = number->significand << 1;
	}
	return both.value;
}


long double
SOFT_FLOAT_NAME(__extenddfxf2)(double value)
{
	unpacked number;
	unpack_double(value, &number);
	return pack_extended(&number);
}


long double
SOFT_FLOAT_NAME(__extendsfxf2)(float value)
{
	unpacked number;
	unpack_float(value, &number);
	return pack_extended(&number);
}


static void
unpack_extended(long double value, unpacked* number)
{
	extended_bits both;
	both.value = value;
	uint64_t significand = both.parts.significand;
	int exponent = both.parts.signAndExponent & 0x7fff;

	number->sign = (both.parts.signAndExponent & 0x8000) != 0;
	number->infinite = 0;
	number->nan = 0;
	number->exponent = 0;
	number->significand = 0;

	if (exponent == 0x7fff) {
		number->infinite = (significand << 1) == 0;
		number->nan = !number->infinite;
		number->significand = (significand << 1) >> 2;
		return;
	}
	if (significand == 0)
		return;

	/* the leading one is explicit, and missing in a subnormal number */
	if (exponent == 0)
		exponent = 1;
	int zeros = leading_zeros(significand);
	number->exponent = exponent - 16383 - zeros;
	if (zeros == 0)
		number->significand = shift_right_sticky(significand, 1);
	else
		number->significand = significand << (zeros - 1);
}


double
SOFT_FLOAT_NAME(__truncxfdf2)(long double value)
{
	unpacked number;
	unpack_extended(value, &number);
	return pack_double(&number);
}


float
SOFT_FLOAT_NAME(__truncxfsf2)(long double value)
{
	unpacked number;
	unpack_extended(value, &number);
	return pack_float(&number);
}


// #pragma mark - single precision arithmetic


float
SOFT_FLOAT_NAME(__addsf3)(float a, float b)
{
	return SOFT_FLOAT_NAME(__truncdfsf2)(add_doubles(
		SOFT_FLOAT_NAME(__extendsfdf2)(a), SOFT_FLOAT_NAME(__extendsfdf2)(b),
		0));
}


float
SOFT_FLOAT_NAME(__subsf3)(float a, float b)
{
	return SOFT_FLOAT_NAME(__truncdfsf2)(add_doubles(
		SOFT_FLOAT_NAME(__extendsfdf2)(a), SOFT_FLOAT_NAME(__extendsfdf2)(b),
		1));
}


float
SOFT_FLOAT_NAME(__mulsf3)(float a, float b)
{
	return SOFT_FLOAT_NAME(__truncdfsf2)(SOFT_FLOAT_NAME(__muldf3)(
		SOFT_FLOAT_NAME(__extendsfdf2)(a),
		SOFT_FLOAT_NAME(__extendsfdf2)(b)));
}


float
SOFT_FLOAT_NAME(__divsf3)(float a, float b)
{
	return SOFT_FLOAT_NAME(__truncdfsf2)(SOFT_FLOAT_NAME(__divdf3)(
		SOFT_FLOAT_NAME(__extendsfdf2)(a),
		SOFT_FLOAT_NAME(__extendsfdf2)(b)));
}


// #pragma mark - conversions from integers


static void
unpack_integer(uint64_t magnitude, int sign, unpacked* number)
{
	number->sign = sign;
	number->infinite = 0;
	number->nan = 0;
	number->exponent = LEADING_BIT;
	number->significand = magnitude;
	if (magnitude != 0)
		normalize(number);
}


double
SOFT_FLOAT_NAME(__floatundidf)(uint64_t value)
{
	unpacked number;
	unpack_integer(value, 0, &number);
	return pack_double(&number);
}


double
SOFT_FLOAT_NAME(__floatdidf)(int64_t value)
{
	unpacked number;
	unpack_integer(value < 0 ? -(uint64_t)value : (uint64_t)value, value < 0,
		&number);
	return pack_double(&number);
}


double
SOFT_FLOAT_NAME(__floatunsidf)(uint32_t value)
{
	return SOFT_FLOAT_NAME(__floatundidf)(value);
}


double
SOFT_FLOAT_NAME(__floatsidf)(int32_t value)
{
	return SOFT_FLOAT_NAME(__floatdidf)(value);
}


float
SOFT_FLOAT_NAME(__floatundisf)(uint64_t value)
{
	unpacked number;
	unpack_integer(value, 0, &number);
	return pack_float(&number);
}


float
SOFT_FLOAT_NAME(__floatdisf)(int64_t value)
{
	unpacked number;
	unpack_integer(value < 0 ? -(uint64_t)value : (uint64_t)value, value < 0,
		&number);
	return pack_float(&number);
}


float
SOFT_FLOAT_NAME(__floatunsisf)(uint32_t value)
{
	return SOFT_FLOAT_NAME(__floatundisf)(value);
}


float
SOFT_FLOAT_NAME(__floatsisf)(int32_t value)
{
	return SOFT_FLOAT_NAME(__floatdisf)(value);
}


// #pragma mark - conversions to integers


/*	Truncates towards zero. A value that does not fit, an infinity or a NaN
	gives the nearest end of the range, a NaN that of its sign.
*/
static uint64_t
to_magnitude(const unpacked* number, uint64_t limit)
{
	if (number->nan || number->infinite)
		return limit;
	if (number->significand == 0 || number->exponent < 0)
		return 0;
	if (number->exponent > 63)
		return limit;

	uint64_t magnitude;
	if (number->exponent > LEADING_BIT)
		magnitude = number->significand << (number->exponent - LEADING_BIT);
	else
		magnitude = number->significand >> (LEADING_BIT - number->exponent);
	return magnitude > limit ? limit : magnitude;
}


static int64_t
to_signed(const unpacked* number, uint64_t limit)
{
	/* the negative range is one longer */
	uint64_t magnitude = to_magnitude(number,
		number->sign != 0 ? limit + 1 : limit);
	return (int64_t)(number->sign != 0 ? 0 - magnitude : magnitude);
}


static uint64_t
to_unsigned(const unpacked* number, uint64_t limit)
{
	if (number->sign != 0)
		return 0;
	return to_magnitude(number, limit);
}


int64_t
SOFT_FLOAT_NAME(__fixdfdi)(double value)
{
	unpacked number;
	unpack_double(value, &number);
	return to_signed(&number, INT64_MAX);
}


int32_t
SOFT_FLOAT_NAME(__fixdfsi)(double value)
{
	unpacked number;
	unpack_double(value, &number);
	return (int32_t)to_signed(&number, INT32_MAX);
}


uint64_t
SOFT_FLOAT_NAME(__fixunsdfdi)(double value)
{
	unpacked number;
	unpack_double(value, &number);
	return to_unsigned(&number, UINT64_MAX);
}


uint32_t
SOFT_FLOAT_NAME(__fixunsdfsi)(double value)
{
	unpacked number;
	unpack_double(value, &number);
	return (uint32_t)to_unsigned(&number, UINT32_MAX);
}


int64_t
SOFT_FLOAT_NAME(__fixsfdi)(float value)
{
	unpacked number;
	unpack_float(value, &number);
	return to_signed(&number, INT64_MAX);
}


int32_t
SOFT_FLOAT_NAME(__fixsfsi)(float value)
{
	unpacked number;
	unpack_float(value, &number);
	return (int32_t)to_signed(&number, INT32_MAX);
}


uint64_t
SOFT_FLOAT_NAME(__fixunssfdi)(float value)
{
	unpacked number;
	unpack_float(value, &number);
	return to_unsigned(&number, UINT64_MAX);
}


uint32_t
SOFT_FLOAT_NAME(__fixunssfsi)(float value)
{
	unpacked number;
	unpack_float(value, &number);
	return (uint32_t)to_unsigned(&number, UINT32_MAX);
}
