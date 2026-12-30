/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */


/*
 * LZ4 block format compressor and decompressor, written from the LZ4 block
 * format description only:
 * https://github.com/lz4/lz4/blob/dev/doc/lz4_Block_format.md
 *
 * A block is a series of sequences. Each sequence is a token byte (literal
 * length in the high nibble, match length minus 4 in the low nibble), extra
 * literal length bytes when the nibble is 15, the literals, a 2-byte
 * little-endian offset, and extra match length bytes when the nibble is 15.
 * The last sequence has literals only. The last 5 bytes of a block are
 * literals and the last match starts at least 12 bytes before the end.
 *
 * The compressor is a greedy matcher with one hash table of positions.
 */


#include <util/Lz4.h>

#include <stdint.h>
#include <string.h>

#include <Errors.h>


static const size_t kMinMatch = 4;
static const size_t kLastLiterals = 5;
static const size_t kMatchStartDistance = 12;
static const size_t kMinCompressibleSize = 13;
static const size_t kMaxOffset = 65535;
static const size_t kMaxInputSize = 0x7fffffff;

static const uint32_t kHashBits = 12;
static const uint32_t kHashEntries = 1 << kHashBits;

static_assert(kHashEntries * sizeof(uint32_t) <= LZ4_WORK_MEMORY_SIZE,
	"hash table does not fit the work memory");


static inline uint32_t
read32(const uint8_t* p)
{
	uint32_t value;
	memcpy(&value, p, sizeof(value));
	return value;
}


static inline uint64_t
read64(const uint8_t* p)
{
	uint64_t value;
	memcpy(&value, p, sizeof(value));
	return value;
}


static inline uint32_t
hash_sequence(uint32_t sequence)
{
	return (sequence * 2654435761u) >> (32 - kHashBits);
}


/*!	Returns how many bytes starting at \a p equal those at \a q, without
	looking at \a limit or beyond. \a q must be below \a p.
*/
static inline size_t
common_length(const uint8_t* p, const uint8_t* q, const uint8_t* limit)
{
	const uint8_t* start = p;

#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
	while (limit - p >= 8) {
		uint64_t diff = read64(p) ^ read64(q);
		if (diff != 0)
			return p - start + (__builtin_ctzll(diff) >> 3);
		p += 8;
		q += 8;
	}
#endif

	while (p < limit && *p == *q) {
		p++;
		q++;
	}
	return p - start;
}


/*!	Number of extra length bytes for a length whose nibble is 15. */
static inline size_t
extra_length_bytes(size_t length)
{
	return length >= 15 ? (length - 15) / 255 + 1 : 0;
}


static inline uint8_t*
write_extra_length(uint8_t* op, size_t length)
{
	length -= 15;
	while (length >= 255) {
		*op++ = 255;
		length -= 255;
	}
	*op++ = (uint8_t)length;
	return op;
}


/*!	Writes a sequence of \a literalLength literals followed, if
	\a matchLength is not 0, by a match. Returns NULL if it does not fit.
*/
static inline uint8_t*
write_sequence(uint8_t* op, uint8_t* opEnd, const uint8_t* literals,
	size_t literalLength, size_t offset, size_t matchLength)
{
	size_t needed = 1 + extra_length_bytes(literalLength) + literalLength;
	size_t matchCode = 0;
	if (matchLength != 0) {
		matchCode = matchLength - kMinMatch;
		needed += 2 + extra_length_bytes(matchCode);
	}
	if ((size_t)(opEnd - op) < needed)
		return NULL;

	uint8_t token = (uint8_t)((literalLength >= 15 ? 15 : literalLength) << 4);
	if (matchLength != 0)
		token |= (uint8_t)(matchCode >= 15 ? 15 : matchCode);
	*op++ = token;

	if (literalLength >= 15)
		op = write_extra_length(op, literalLength);
	if (literalLength != 0) {
		// memcpy() must not see a NULL pointer, even for 0 bytes.
		memcpy(op, literals, literalLength);
		op += literalLength;
	}

	if (matchLength != 0) {
		*op++ = (uint8_t)offset;
		*op++ = (uint8_t)(offset >> 8);
		if (matchCode >= 15)
			op = write_extra_length(op, matchCode);
	}
	return op;
}


ssize_t
lz4_compress(const void* _src, size_t srcSize, void* _dst, size_t dstCapacity,
	void* workMemory)
{
	if ((_src == NULL && srcSize != 0) || (_dst == NULL && dstCapacity != 0)
		|| workMemory == NULL || srcSize > kMaxInputSize) {
		return B_BAD_VALUE;
	}

	const uint8_t* base = (const uint8_t*)_src;
	const uint8_t* end = base + srcSize;
	const uint8_t* anchor = base;
	uint8_t* op = (uint8_t*)_dst;
	uint8_t* opEnd = op + dstCapacity;

	if (srcSize >= kMinCompressibleSize) {
		uint32_t* table = (uint32_t*)workMemory;
		memset(table, 0, kHashEntries * sizeof(uint32_t));

		// A match must start at or before matchStartLimit and end at or
		// before matchEndLimit.
		const uint8_t* matchStartLimit = end - kMatchStartDistance;
		const uint8_t* matchEndLimit = end - kLastLiterals;

		// Position 0 is already in the table: it is the zero entry.
		const uint8_t* ip = base + 1;
		uint32_t misses = 0;

		while (ip <= matchStartLimit) {
			uint32_t sequence = read32(ip);
			uint32_t hash = hash_sequence(sequence);
			const uint8_t* candidate = base + table[hash];
			table[hash] = (uint32_t)(ip - base);

			// Every table entry is an earlier position, so candidate < ip.
			if ((size_t)(ip - candidate) > kMaxOffset
				|| read32(candidate) != sequence) {
				// Step faster through data that does not compress.
				ip += 1 + (misses++ >> 6);
				continue;
			}
			misses = 0;

			while (ip > anchor && candidate > base && ip[-1] == candidate[-1]) {
				ip--;
				candidate--;
			}

			size_t matchLength = kMinMatch + common_length(ip + kMinMatch,
				candidate + kMinMatch, matchEndLimit);

			op = write_sequence(op, opEnd, anchor, ip - anchor,
				ip - candidate, matchLength);
			if (op == NULL)
				return 0;

			ip += matchLength;
			anchor = ip;

			if (ip <= matchStartLimit) {
				const uint8_t* previous = ip - 2;
				table[hash_sequence(read32(previous))]
					= (uint32_t)(previous - base);
			}
		}
	}

	op = write_sequence(op, opEnd, anchor, end - anchor, 0, 0);
	if (op == NULL)
		return 0;

	return op - (uint8_t*)_dst;
}


/*!	Adds the extra length bytes to \a length. Returns B_BAD_DATA if the input
	ends inside the length, \a tooLongError if the length exceeds
	\a maxLength, and B_OK otherwise.
*/
static inline ssize_t
read_extra_length(const uint8_t*& ip, const uint8_t* ipEnd, size_t& length,
	size_t maxLength, ssize_t tooLongError)
{
	uint8_t byte;
	do {
		if (ip >= ipEnd)
			return B_BAD_DATA;
		byte = *ip++;
		length += byte;
		// Checking every step keeps length from overflowing.
		if (length > maxLength)
			return tooLongError;
	} while (byte == 255);
	return B_OK;
}


ssize_t
lz4_decompress(const void* _src, size_t srcSize, void* _dst,
	size_t dstCapacity)
{
	if ((_src == NULL && srcSize != 0) || (_dst == NULL && dstCapacity != 0)
		|| dstCapacity > kMaxInputSize) {
		return B_BAD_VALUE;
	}

	const uint8_t* ip = (const uint8_t*)_src;
	const uint8_t* ipEnd = ip + srcSize;
	uint8_t* const dst = (uint8_t*)_dst;
	uint8_t* op = dst;
	uint8_t* const opEnd = dst + dstCapacity;

	while (true) {
		if (ip >= ipEnd) {
			// The block must end with a literals-only sequence.
			return B_BAD_DATA;
		}

		uint8_t token = *ip++;

		size_t literalLength = token >> 4;
		if (literalLength == 15) {
			// Literals can never be longer than the rest of the input.
			ssize_t status = read_extra_length(ip, ipEnd, literalLength,
				srcSize, B_BAD_DATA);
			if (status != B_OK)
				return status;
		}
		if (literalLength > (size_t)(ipEnd - ip))
			return B_BAD_DATA;
		if (literalLength > (size_t)(opEnd - op))
			return B_BUFFER_OVERFLOW;

		if (literalLength != 0) {
			memcpy(op, ip, literalLength);
			ip += literalLength;
			op += literalLength;
		}

		// The last sequence ends after its literals; its match length nibble
		// is ignored.
		if (ip == ipEnd)
			return op - dst;

		if (ipEnd - ip < 2)
			return B_BAD_DATA;
		size_t offset = ip[0] | ((size_t)ip[1] << 8);
		ip += 2;
		if (offset == 0 || offset > (size_t)(op - dst))
			return B_BAD_DATA;

		size_t matchLength = token & 15;
		if (matchLength == 15) {
			ssize_t status = read_extra_length(ip, ipEnd, matchLength,
				dstCapacity, B_BUFFER_OVERFLOW);
			if (status != B_OK)
				return status;
		}
		matchLength += kMinMatch;
		if (matchLength > (size_t)(opEnd - op))
			return B_BUFFER_OVERFLOW;

		const uint8_t* match = op - offset;
		if (offset >= matchLength) {
			memcpy(op, match, matchLength);
			op += matchLength;
		} else {
			// Overlapping match: the output repeats with period offset, so
			// copy from match in chunks no longer than the distance between
			// match and op, which doubles every time.
			while (matchLength > 0) {
				size_t chunk = op - match;
				if (chunk > matchLength)
					chunk = matchLength;
				memcpy(op, match, chunk);
				op += chunk;
				matchLength -= chunk;
			}
		}
	}
}
