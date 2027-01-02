/*
 * Copyright 2026, atomozero.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


#include <cstddef>
#include <cstdint>
#include <cstring>

#include <emmintrin.h>


namespace {


static inline __m128i
load(const uint8_t* source)
{
	return _mm_loadu_si128(reinterpret_cast<const __m128i*>(source));
}


static inline void
store(uint8_t* destination, __m128i value)
{
	_mm_storeu_si128(reinterpret_cast<__m128i*>(destination), value);
}


// All of these read everything before they write anything, so it doesn't matter
// how source and destination overlap.


/*!	Moves between sizeof(Type) and 2 * sizeof(Type) bytes. */
template<typename Type>
static inline void
move_ends(uint8_t* destination, const uint8_t* source, size_t length)
{
	const size_t last = length - sizeof(Type);
	const Type head = *reinterpret_cast<const Type*>(source);
	const Type tail = *reinterpret_cast<const Type*>(source + last);
	*reinterpret_cast<Type*>(destination) = head;
	*reinterpret_cast<Type*>(destination + last) = tail;
}


/*!	Moves up to 64 bytes. */
static inline void
move_small(uint8_t* destination, const uint8_t* source, size_t length)
{
	if (length > 32) {
		const __m128i first = load(source);
		const __m128i second = load(source + 16);
		const __m128i third = load(source + length - 32);
		const __m128i fourth = load(source + length - 16);
		store(destination, first);
		store(destination + 16, second);
		store(destination + length - 32, third);
		store(destination + length - 16, fourth);
	} else if (length >= 16) {
		const __m128i head = load(source);
		const __m128i tail = load(source + length - 16);
		store(destination, head);
		store(destination + length - 16, tail);
	} else if (length >= 8)
		move_ends<uint64_t>(destination, source, length);
	else if (length >= 4)
		move_ends<uint32_t>(destination, source, length);
	else if (length >= 2)
		move_ends<uint16_t>(destination, source, length);
	else if (length == 1)
		*destination = *source;
}


static inline void
move_64(uint8_t* destination, const uint8_t* source)
{
	const __m128i first = load(source);
	const __m128i second = load(source + 16);
	const __m128i third = load(source + 32);
	const __m128i fourth = load(source + 48);
	store(destination, first);
	store(destination + 16, second);
	store(destination + 32, third);
	store(destination + 48, fourth);
}


/*!	Moves more than 64 bytes to a lower address. */
static inline void
move_down(uint8_t* destination, const uint8_t* source, size_t length)
{
	// The last 16 bytes may be overwritten before the loops get there.
	const __m128i tail = load(source + length - 16);
	uint8_t* const tailDestination = destination + length - 16;

	while (length > 64) {
		move_64(destination, source);
		destination += 64;
		source += 64;
		length -= 64;
	}
	while (length > 16) {
		store(destination, load(source));
		destination += 16;
		source += 16;
		length -= 16;
	}
	store(tailDestination, tail);
}


/*!	Moves more than 64 bytes to a higher address. */
static inline void
move_up(uint8_t* destination, const uint8_t* source, size_t length)
{
	// The first 16 bytes may be overwritten before the loops get there.
	const __m128i head = load(source);

	while (length > 64) {
		length -= 64;
		move_64(destination + length, source + length);
	}
	while (length > 16) {
		length -= 16;
		store(destination + length, load(source + length));
	}
	store(destination, head);
}


} // namespace


extern "C" void*
memmove(void* _destination, const void* _source, size_t length)
{
	uint8_t* destination = static_cast<uint8_t*>(_destination);
	const uint8_t* source = static_cast<const uint8_t*>(_source);

	if (length <= 64) {
		move_small(destination, source, length);
		return _destination;
	}

	// The differences wrap around, so each test covers one direction only.
	const uintptr_t up = (uintptr_t)destination - (uintptr_t)source;
	const uintptr_t down = (uintptr_t)source - (uintptr_t)destination;
	if (up >= length && down >= length)
		return memcpy(_destination, _source, length);

	if (up == 0)
		return _destination;
	if (up < length)
		move_up(destination, source, length);
	else
		move_down(destination, source, length);

	return _destination;
}
