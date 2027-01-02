/*
 * Copyright 2027, atomozero.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


#include <cstddef>
#include <cstdint>

#include <emmintrin.h>


namespace {


/*!	Compares two values read from memory as if byte by byte. */
template<typename Type>
static inline int
compare(const uint8_t* a, const uint8_t* b)
{
	Type first = *reinterpret_cast<const Type*>(a);
	Type second = *reinterpret_cast<const Type*>(b);
	if (first == second)
		return 0;

	if (sizeof(Type) == 8) {
		first = __builtin_bswap64(first);
		second = __builtin_bswap64(second);
	} else {
		first = __builtin_bswap32(first);
		second = __builtin_bswap32(second);
	}
	return first < second ? -1 : 1;
}


/*!	Each byte of the result is 0xff where the two are equal. */
static inline __m128i
equal_16(const uint8_t* a, const uint8_t* b)
{
	return _mm_cmpeq_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(a)),
		_mm_loadu_si128(reinterpret_cast<const __m128i*>(b)));
}


static inline bool
is_equal_64(const uint8_t* a, const uint8_t* b)
{
	const __m128i equal = _mm_and_si128(
		_mm_and_si128(equal_16(a, b), equal_16(a + 16, b + 16)),
		_mm_and_si128(equal_16(a + 32, b + 32), equal_16(a + 48, b + 48)));
	return _mm_movemask_epi8(equal) == 0xffff;
}


static inline int
compare_16(const uint8_t* a, const uint8_t* b)
{
	const uint32_t different = _mm_movemask_epi8(equal_16(a, b)) ^ 0xffff;
	if (different == 0)
		return 0;

	const int index = __builtin_ctz(different);
	return a[index] - b[index];
}


} // namespace


extern "C" int
memcmp(const void* _a, const void* _b, size_t length)
{
	const uint8_t* a = static_cast<const uint8_t*>(_a);
	const uint8_t* b = static_cast<const uint8_t*>(_b);

	// The last step of each case may overlap bytes that were already found to
	// be equal.
	if (length >= 16) {
		size_t i = 0;
		while (length - i >= 64 && is_equal_64(a + i, b + i))
			i += 64;
		for (; i + 16 <= length; i += 16) {
			const int result = compare_16(a + i, b + i);
			if (result != 0)
				return result;
		}
		if (i == length)
			return 0;
		return compare_16(a + length - 16, b + length - 16);
	}
	if (length >= 8) {
		const int result = compare<uint64_t>(a, b);
		if (result != 0)
			return result;
		return compare<uint64_t>(a + length - 8, b + length - 8);
	}
	if (length >= 4) {
		const int result = compare<uint32_t>(a, b);
		if (result != 0)
			return result;
		return compare<uint32_t>(a + length - 4, b + length - 4);
	}
	for (size_t i = 0; i < length; i++) {
		if (a[i] != b[i])
			return a[i] - b[i];
	}
	return 0;
}
