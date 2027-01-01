/*
 * Copyright 2027, atomozero.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


#include <cstddef>
#include <cstdint>

#include <emmintrin.h>


namespace {


/*!	Returns whether 16 bytes can be read there without touching the next page,
	which may not be mapped.
*/
static inline bool
can_read_16(const char* string)
{
	return ((uintptr_t)string & 4095) <= 4096 - 16;
}


/*!	Compares up to \a limit characters. */
static inline int
compare_strings(const char* a, const char* b, size_t limit)
{
	const __m128i zero = _mm_setzero_si128();
	size_t i = 0;

	while (i < limit) {
		if (can_read_16(a + i) && can_read_16(b + i)) {
			const __m128i first
				= _mm_loadu_si128(reinterpret_cast<const __m128i*>(a + i));
			const __m128i second
				= _mm_loadu_si128(reinterpret_cast<const __m128i*>(b + i));
			// a byte of this is 0 where the strings differ or the first ends
			const __m128i same = _mm_min_epu8(_mm_cmpeq_epi8(first, second),
				first);
			const uint32_t mask
				= _mm_movemask_epi8(_mm_cmpeq_epi8(same, zero));
			if (mask != 0) {
				i += __builtin_ctz(mask);
				if (i >= limit)
					return 0;
				return (unsigned char)a[i] - (unsigned char)b[i];
			}
			i += 16;
			continue;
		}

		// step over the end of the page
		for (int count = 0; count < 16 && i < limit; count++, i++) {
			if (a[i] != b[i] || a[i] == '\0')
				return (unsigned char)a[i] - (unsigned char)b[i];
		}
	}

	return 0;
}


} // namespace


extern "C" int
strcmp(const char* a, const char* b)
{
	return compare_strings(a, b, SIZE_MAX);
}


extern "C" int
strncmp(const char* a, const char* b, size_t limit)
{
	return compare_strings(a, b, limit);
}
