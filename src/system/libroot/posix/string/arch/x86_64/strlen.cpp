/*
 * Copyright 2027, atomozero.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


#include <cstddef>
#include <cstdint>

#include <emmintrin.h>


extern "C" size_t
strlen(const char* string)
{
	// Aligned reads never cross into the next page, so reading past the end of
	// the string is safe.
	const uintptr_t offset = (uintptr_t)string & 15;
	const __m128i* block
		= reinterpret_cast<const __m128i*>((uintptr_t)string - offset);
	const __m128i zero = _mm_setzero_si128();

	uint32_t mask = _mm_movemask_epi8(_mm_cmpeq_epi8(_mm_load_si128(block),
		zero)) >> offset;
	if (mask != 0)
		return __builtin_ctz(mask);

	do {
		block++;
		mask = _mm_movemask_epi8(_mm_cmpeq_epi8(_mm_load_si128(block), zero));
	} while (mask == 0);

	return reinterpret_cast<const char*>(block) - string + __builtin_ctz(mask);
}
