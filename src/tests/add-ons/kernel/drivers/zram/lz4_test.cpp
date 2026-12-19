/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */


/*
 * Host test for the zram LZ4 block codec, which was written from the LZ4
 * block format description:
 * https://github.com/lz4/lz4/blob/dev/doc/lz4_Block_format.md
 *
 * Build and run from the top of the source tree on a Linux host:
 *
 *   g++ -std=c++17 -O2 -g -Wall -Wextra -fsanitize=address,undefined \
 *       -fno-sanitize-recover=all \
 *       -Isrc/add-ons/kernel/drivers/disk/virtual/zram \
 *       -Iheaders/os/support \
 *       src/add-ons/kernel/drivers/disk/virtual/zram/Lz4.cpp \
 *       src/tests/add-ons/kernel/drivers/zram/lz4_test.cpp -o lz4_test
 *   ./lz4_test
 *
 * Build without -fsanitize for meaningful speed numbers. Add -m32 to test a
 * 32-bit build. If the lz4 command line tool is installed, the test also
 * checks interoperability through the LZ4 legacy frame format (a 4-byte
 * magic number followed by blocks, each prefixed with its 4-byte size).
 */


#include "Lz4.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <vector>


static int sFailures = 0;

#define CHECK(condition, ...) \
	do { \
		if (!(condition)) { \
			sFailures++; \
			fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, \
				#condition); \
			fprintf(stderr, __VA_ARGS__); \
			fputc('\n', stderr); \
		} \
	} while (0)


typedef std::vector<uint8_t> Buffer;

static const size_t kGuardSize = 64;
static const uint8_t kGuardByte = 0xa5;


struct Random {
	uint64_t state;

	Random(uint64_t seed) : state(seed * 2 + 1) {}

	uint64_t Next()
	{
		state ^= state << 13;
		state ^= state >> 7;
		state ^= state << 17;
		return state;
	}

	uint32_t Below(uint32_t limit) { return (uint32_t)(Next() % limit); }
};


/*!	A buffer with guard bytes on both sides of its usable area. */
struct GuardedBuffer {
	Buffer storage;
	size_t size;

	GuardedBuffer(size_t size)
		:
		storage(size + 2 * kGuardSize, kGuardByte),
		size(size)
	{
	}

	uint8_t* Data() { return storage.data() + kGuardSize; }

	bool GuardsIntact() const
	{
		for (size_t i = 0; i < kGuardSize; i++) {
			if (storage[i] != kGuardByte
				|| storage[kGuardSize + size + i] != kGuardByte) {
				return false;
			}
		}
		return true;
	}
};


// #pragma mark - data generators


static Buffer
make_zeros(size_t size, Random&)
{
	return Buffer(size, 0);
}


static Buffer
make_random(size_t size, Random& random)
{
	Buffer data(size);
	for (size_t i = 0; i < size; i++)
		data[i] = (uint8_t)random.Next();
	return data;
}


static Buffer
make_pattern(size_t size, Random& random)
{
	size_t period = 1 + random.Below(37);
	Buffer pattern = make_random(period, random);
	Buffer data(size);
	for (size_t i = 0; i < size; i++)
		data[i] = pattern[i % period];
	return data;
}


static Buffer
make_text(size_t size, Random& random)
{
	static const char* const kWords[] = {
		"the", "kernel", "page", "swap", "memory", "of", "and", "a",
		"compressed", "device", "is", "to", "block", "driver", "in",
		"thread", "lock", "area", "cache", "file", "system", "with",
		"returns", "error", "buffer", "size", "for", "each", "when"
	};
	const size_t wordCount = sizeof(kWords) / sizeof(kWords[0]);

	Buffer data;
	while (data.size() < size) {
		const char* word = kWords[random.Below(wordCount)];
		data.insert(data.end(), word, word + strlen(word));
		uint32_t r = random.Below(16);
		data.push_back(r == 0 ? '\n' : r == 1 ? ',' : ' ');
	}
	data.resize(size);
	return data;
}


/*!	Looks like a page of a heap: 64-bit pointers into a few regions, small
	integers, and lots of zeros.
*/
static Buffer
make_memory(size_t size, Random& random)
{
	Buffer data(size, 0);
	for (size_t i = 0; i + 8 <= size; i += 8) {
		uint64_t value = 0;
		switch (random.Below(8)) {
			case 0:
				value = 0xffffffff80000000ull + random.Below(1 << 20) * 8;
				break;
			case 1:
				value = 0x00007f0000000000ull + random.Below(1 << 16) * 16;
				break;
			case 2:
				value = random.Below(256);
				break;
			default:
				break;
		}
		memcpy(&data[i], &value, 8);
	}
	return data;
}


struct DataKind {
	const char* name;
	Buffer (*make)(size_t size, Random& random);
};

static const DataKind kKinds[] = {
	{ "zeros", make_zeros },
	{ "random", make_random },
	{ "pattern", make_pattern },
	{ "text", make_text },
	{ "memory", make_memory },
};
static const size_t kKindCount = sizeof(kKinds) / sizeof(kKinds[0]);


// #pragma mark - helpers


/*!	memcmp() that may be given NULL pointers for 0 bytes. */
static bool
same_bytes(const void* a, const void* b, size_t size)
{
	return size == 0 || memcmp(a, b, size) == 0;
}


static uint8_t sWorkMemory[LZ4_WORK_MEMORY_SIZE]
	__attribute__((aligned(16)));


static size_t
max_compressed_size(size_t size)
{
	return size + size / 255 + 16;
}


static Buffer
compress(const Buffer& input)
{
	Buffer output(max_compressed_size(input.size()));
	ssize_t size = lz4_compress(input.data(), input.size(), output.data(),
		output.size(), sWorkMemory);
	CHECK(size > 0, "compress of %zu bytes returned %zd", input.size(), size);
	output.resize(size > 0 ? size : 0);
	return output;
}


/*!	Round trips \a input through guarded buffers. Also checks that
	compressing into one byte less than needed fails cleanly, and that
	decompressing into one byte less than needed fails.
*/
static void
round_trip(const char* name, const Buffer& input)
{
	size_t capacity = max_compressed_size(input.size());
	GuardedBuffer compressed(capacity);
	ssize_t compressedSize = lz4_compress(input.data(), input.size(),
		compressed.Data(), capacity, sWorkMemory);
	CHECK(compressedSize > 0 && (size_t)compressedSize <= capacity,
		"%s/%zu: compress returned %zd", name, input.size(), compressedSize);
	CHECK(compressed.GuardsIntact(), "%s/%zu: compress overran", name,
		input.size());
	if (compressedSize <= 0)
		return;

	// Exactly enough room must work and give the same result.
	GuardedBuffer exact(compressedSize);
	ssize_t exactSize = lz4_compress(input.data(), input.size(), exact.Data(),
		compressedSize, sWorkMemory);
	CHECK(exactSize == compressedSize
			&& same_bytes(exact.Data(), compressed.Data(), compressedSize),
		"%s/%zu: exact capacity gave %zd", name, input.size(), exactSize);
	CHECK(exact.GuardsIntact(), "%s/%zu: exact compress overran", name,
		input.size());

	// One byte too few must fail without writing out of bounds.
	GuardedBuffer small(compressedSize - 1);
	ssize_t smallSize = lz4_compress(input.data(), input.size(), small.Data(),
		compressedSize - 1, sWorkMemory);
	CHECK(smallSize == 0, "%s/%zu: too small capacity gave %zd", name,
		input.size(), smallSize);
	CHECK(small.GuardsIntact(), "%s/%zu: small compress overran", name,
		input.size());

	GuardedBuffer output(input.size());
	ssize_t outputSize = lz4_decompress(compressed.Data(), compressedSize,
		output.Data(), input.size());
	CHECK(outputSize == (ssize_t)input.size()
			&& same_bytes(output.Data(), input.data(), input.size()),
		"%s/%zu: round trip failed (%zd)", name, input.size(), outputSize);
	CHECK(output.GuardsIntact(), "%s/%zu: decompress overran", name,
		input.size());

	if (input.size() > 0) {
		GuardedBuffer shortOutput(input.size() - 1);
		ssize_t shortSize = lz4_decompress(compressed.Data(), compressedSize,
			shortOutput.Data(), input.size() - 1);
		CHECK(shortSize < 0, "%s/%zu: short output gave %zd", name,
			input.size(), shortSize);
		CHECK(shortOutput.GuardsIntact(), "%s/%zu: short decompress overran",
			name, input.size());
	}
}


// #pragma mark - tests


static void
test_round_trips()
{
	static const size_t kSizes[] = { 0, 1, 12, 13, 14, 100, 4096, 65536,
		65537, 200000 };
	Random random(1);

	for (size_t k = 0; k < kKindCount; k++) {
		for (size_t s = 0; s < sizeof(kSizes) / sizeof(kSizes[0]); s++) {
			for (int repeat = 0; repeat < 4; repeat++) {
				Buffer input = kKinds[k].make(kSizes[s], random);
				round_trip(kKinds[k].name, input);
			}
		}
	}

	// Every size around the end-of-block limits, and some random ones.
	for (size_t size = 0; size < 300; size++) {
		for (size_t k = 0; k < kKindCount; k++)
			round_trip(kKinds[k].name, kKinds[k].make(size, random));
	}
	for (int i = 0; i < 2000; i++) {
		size_t k = random.Below(kKindCount);
		round_trip(kKinds[k].name, kKinds[k].make(random.Below(9000), random));
	}

	// Matches far apart: an offset of exactly 65535 and one just beyond.
	for (size_t distance = 65533; distance <= 65537; distance++) {
		Buffer input = make_random(distance + 100, random);
		memcpy(&input[distance], &input[0], 64);
		round_trip("far", input);
	}

	// Long literal and match runs, to exercise many 255 length bytes.
	Buffer mixed = make_random(5000, random);
	Buffer zeros(70000, 0);
	mixed.insert(mixed.end(), zeros.begin(), zeros.end());
	Buffer tail = make_random(3000, random);
	mixed.insert(mixed.end(), tail.begin(), tail.end());
	round_trip("mixed", mixed);
}


static void
test_page_capacity()
{
	// The zram case: a 4 KiB page with dstCapacity below the page size.
	Random random(2);
	Buffer page = make_random(4096, random);
	GuardedBuffer output(4095);
	ssize_t size = lz4_compress(page.data(), page.size(), output.Data(),
		4095, sWorkMemory);
	CHECK(size == 0, "random page into 4095 bytes gave %zd", size);
	CHECK(output.GuardsIntact(), "random page compress overran");

	Buffer zeroPage(4096, 0);
	size = lz4_compress(zeroPage.data(), zeroPage.size(), output.Data(), 4095,
		sWorkMemory);
	CHECK(size > 0 && size < 64, "zero page gave %zd", size);
}


static void
test_handmade_blocks()
{
	uint8_t out[64];

	// Only literals.
	static const uint8_t kLiterals[] = { 0x30, 'a', 'b', 'c' };
	CHECK(lz4_decompress(kLiterals, sizeof(kLiterals), out, sizeof(out)) == 3
		&& same_bytes(out, "abc", 3), "literal block");

	// The empty block is a single zero token.
	static const uint8_t kEmpty[] = { 0x00 };
	CHECK(lz4_decompress(kEmpty, 1, out, sizeof(out)) == 0, "empty block");
	CHECK(lz4_decompress(kEmpty, 0, out, sizeof(out)) < 0, "zero size block");

	// "a" then a match of 9 with offset 1, then 5 literals.
	static const uint8_t kOverlap[] = { 0x15, 'a', 0x01, 0x00, 0x50, 'b',
		'c', 'd', 'e', 'f' };
	CHECK(lz4_decompress(kOverlap, sizeof(kOverlap), out, sizeof(out)) == 15
		&& same_bytes(out, "aaaaaaaaaabcdef", 15), "overlapping match");

	// Offset 0.
	static const uint8_t kZeroOffset[] = { 0x10, 'a', 0x00, 0x00, 0x00 };
	CHECK(lz4_decompress(kZeroOffset, sizeof(kZeroOffset), out, sizeof(out))
		< 0, "offset 0");

	// Offset before the start of the output.
	static const uint8_t kFarOffset[] = { 0x10, 'a', 0x02, 0x00, 0x00 };
	CHECK(lz4_decompress(kFarOffset, sizeof(kFarOffset), out, sizeof(out))
		< 0, "offset before start");

	// Ends right after a match (no last literals sequence).
	static const uint8_t kNoLast[] = { 0x10, 'a', 0x01, 0x00 };
	CHECK(lz4_decompress(kNoLast, sizeof(kNoLast), out, sizeof(out)) < 0,
		"missing last sequence");

	// Truncated offset.
	static const uint8_t kHalfOffset[] = { 0x10, 'a', 0x01 };
	CHECK(lz4_decompress(kHalfOffset, sizeof(kHalfOffset), out, sizeof(out))
		< 0, "truncated offset");

	// Literal length 15 + 255 + 255 + ... that runs off the input.
	static const uint8_t kLongLiterals[] = { 0xf0, 0xff, 0xff, 0xff };
	CHECK(lz4_decompress(kLongLiterals, sizeof(kLongLiterals), out,
		sizeof(out)) < 0, "literal length runs off the input");

	// Literal length claiming more than is present.
	static const uint8_t kShortLiterals[] = { 0xf0, 0x10, 'a', 'b' };
	CHECK(lz4_decompress(kShortLiterals, sizeof(kShortLiterals), out,
		sizeof(out)) < 0, "literals past the input");

	// Match length bytes of 255 that never end.
	static const uint8_t kLongMatch[] = { 0x1f, 'a', 0x01, 0x00, 0xff, 0xff };
	CHECK(lz4_decompress(kLongMatch, sizeof(kLongMatch), out, sizeof(out))
		< 0, "match length runs off the input");

	// A huge match length must be refused, not wrapped.
	Buffer huge;
	huge.push_back(0x1f);
	huge.push_back('a');
	huge.push_back(0x01);
	huge.push_back(0x00);
	huge.insert(huge.end(), 100000, 0xff);
	huge.push_back(0x00);
	huge.push_back(0x00);
	CHECK(lz4_decompress(huge.data(), huge.size(), out, sizeof(out)) < 0,
		"huge match length");
}


static void
test_fuzz()
{
	Random random(3);
	const int kIterations = 200000;
	int accepted = 0;

	for (int i = 0; i < kIterations; i++) {
		size_t k = random.Below(kKindCount);
		size_t size = random.Below(4) == 0 ? random.Below(64)
			: random.Below(4097);
		Buffer input = kKinds[k].make(size, random);
		Buffer block = compress(input);

		switch (random.Below(5)) {
			case 0:
			{
				// Flip a few bits.
				int flips = 1 + random.Below(4);
				for (int f = 0; f < flips && !block.empty(); f++)
					block[random.Below(block.size())] ^= 1 << random.Below(8);
				break;
			}
			case 1:
				// Truncate.
				block.resize(block.empty() ? 0 : random.Below(block.size()));
				break;
			case 2:
				// Overwrite with random bytes.
				for (size_t j = 0; j < block.size(); j++) {
					if (random.Below(8) == 0)
						block[j] = (uint8_t)random.Next();
				}
				break;
			case 3:
				// Pure noise.
				block = make_random(random.Below(256), random);
				break;
			case 4:
				// Set bytes to 0xff (long lengths) or 0 (zero offsets).
				for (int f = 0; f < 3 && !block.empty(); f++) {
					block[random.Below(block.size())]
						= random.Below(2) ? 0xff : 0x00;
				}
				break;
		}

		// The source buffer is exactly sized (heap, so ASan catches
		// over-reads); the destination is guarded.
		uint8_t* source = (uint8_t*)malloc(block.size());
		if (!block.empty())
			memcpy(source, block.data(), block.size());
		size_t capacity = random.Below(2) ? size : random.Below(8192);
		GuardedBuffer output(capacity);
		ssize_t result = lz4_decompress(source, block.size(), output.Data(),
			capacity);
		free(source);

		CHECK(result <= (ssize_t)capacity, "fuzz %d: result %zd > %zu", i,
			result, capacity);
		CHECK(output.GuardsIntact(), "fuzz %d: decompress overran", i);
		if (result >= 0)
			accepted++;
	}

	printf("fuzz: %d corrupted blocks, %d decoded without error, no "
		"overruns found\n", kIterations, accepted);
}


static void
report_ratios()
{
	Random random(4);
	for (size_t k = 0; k < kKindCount; k++) {
		size_t in = 0;
		size_t out = 0;
		for (int i = 0; i < 256; i++) {
			Buffer page = kKinds[k].make(4096, random);
			in += page.size();
			out += compress(page).size();
		}
		printf("ratio %-8s 4 KiB pages: %6.2f%% of input (%.2f:1)\n",
			kKinds[k].name, 100.0 * out / in, (double)in / out);
	}
}


static double
now()
{
	struct timespec time;
	clock_gettime(CLOCK_MONOTONIC, &time);
	return time.tv_sec + time.tv_nsec / 1e9;
}


static void
benchmark()
{
	// A mix of page types, compressed into page-sized slots the way zram
	// would (incompressible pages fail and would be stored raw).
	const size_t kPages = 4096;
	Random random(5);
	Buffer pages;
	for (size_t i = 0; i < kPages; i++) {
		Buffer page = kKinds[i % kKindCount].make(4096, random);
		pages.insert(pages.end(), page.begin(), page.end());
	}

	for (size_t k = 0; k <= kKindCount; k++) {
		const char* name = k < kKindCount ? kKinds[k].name : "mixed";
		Buffer input;
		if (k < kKindCount) {
			for (size_t i = 0; i < kPages; i++) {
				Buffer page = kKinds[k].make(4096, random);
				input.insert(input.end(), page.begin(), page.end());
			}
		} else
			input = pages;

		std::vector<Buffer> blocks(kPages, Buffer(4095));
		std::vector<ssize_t> sizes(kPages);
		const int kRounds = 10;

		double start = now();
		for (int r = 0; r < kRounds; r++) {
			for (size_t i = 0; i < kPages; i++) {
				sizes[i] = lz4_compress(&input[i * 4096], 4096,
					blocks[i].data(), 4095, sWorkMemory);
			}
		}
		double compressTime = now() - start;

		Buffer output(4096);
		size_t decompressedPages = 0;
		start = now();
		for (int r = 0; r < kRounds; r++) {
			for (size_t i = 0; i < kPages; i++) {
				if (sizes[i] <= 0)
					continue;
				ssize_t result = lz4_decompress(blocks[i].data(), sizes[i],
					output.data(), 4096);
				if (result != 4096
					|| !same_bytes(output.data(), &input[i * 4096], 4096)) {
					CHECK(false, "benchmark round trip %zu", i);
				}
				decompressedPages++;
			}
		}
		double decompressTime = now() - start;

		double megabytes = kRounds * kPages * 4096 / 1e6;
		if (decompressedPages > 0) {
			printf("speed %-8s compress %7.0f MB/s, decompress %7.0f MB/s\n",
				name, megabytes / compressTime,
				decompressedPages * 4096 / 1e6 / decompressTime);
		} else {
			printf("speed %-8s compress %7.0f MB/s, decompress n/a (all "
				"pages incompressible)\n", name, megabytes / compressTime);
		}
	}
}


// #pragma mark - interoperability with the lz4 tool


static const uint32_t kLegacyMagic = 0x184c2102;


static bool
write_file(const char* path, const uint8_t* data, size_t size)
{
	FILE* file = fopen(path, "wb");
	if (file == NULL)
		return false;
	bool ok = fwrite(data, 1, size, file) == size;
	return fclose(file) == 0 && ok;
}


static bool
read_file(const char* path, Buffer& data)
{
	FILE* file = fopen(path, "rb");
	if (file == NULL)
		return false;
	data.clear();
	uint8_t chunk[65536];
	size_t got;
	while ((got = fread(chunk, 1, sizeof(chunk), file)) > 0)
		data.insert(data.end(), chunk, chunk + got);
	fclose(file);
	return true;
}


static void
put32(Buffer& buffer, uint32_t value)
{
	for (int i = 0; i < 4; i++)
		buffer.push_back((uint8_t)(value >> (8 * i)));
}


static uint32_t
get32(const uint8_t* p)
{
	return p[0] | (p[1] << 8) | (p[2] << 16) | ((uint32_t)p[3] << 24);
}


static void
test_interop()
{
	if (system("lz4 --version >/dev/null 2>&1") != 0) {
		printf("interop: lz4 tool not found, skipped\n");
		return;
	}

	char directory[] = "/tmp/lz4_test.XXXXXX";
	if (mkdtemp(directory) == NULL) {
		CHECK(false, "mkdtemp failed");
		return;
	}
	char ours[256], theirs[256], raw[256], command[1024];
	snprintf(ours, sizeof(ours), "%s/ours.lz4", directory);
	snprintf(theirs, sizeof(theirs), "%s/theirs.lz4", directory);
	snprintf(raw, sizeof(raw), "%s/raw", directory);

	Random random(6);
	static const size_t kSizes[] = { 1, 12, 13, 100, 4096, 65536, 1000000 };
	int checked = 0;

	for (size_t k = 0; k < kKindCount; k++) {
		for (size_t s = 0; s < sizeof(kSizes) / sizeof(kSizes[0]); s++) {
			Buffer input = kKinds[k].make(kSizes[s], random);

			// Ours -> lz4 -d: one legacy frame block (blocks decompress to
			// at most 8 MiB, so one block holds every test size).
			Buffer frame;
			put32(frame, kLegacyMagic);
			Buffer block = compress(input);
			put32(frame, (uint32_t)block.size());
			frame.insert(frame.end(), block.begin(), block.end());
			write_file(ours, frame.data(), frame.size());
			snprintf(command, sizeof(command), "lz4 -d -f -q %s %s", ours,
				raw);
			Buffer decoded;
			bool ok = system(command) == 0 && read_file(raw, decoded);
			CHECK(ok && decoded == input,
				"interop: lz4 failed to decode our %s/%zu", kKinds[k].name,
				input.size());

			// lz4 -l -> ours.
			write_file(raw, input.data(), input.size());
			snprintf(command, sizeof(command), "lz4 -l -f -q %s %s", raw,
				theirs);
			Buffer theirFrame;
			ok = system(command) == 0 && read_file(theirs, theirFrame)
				&& theirFrame.size() >= 8
				&& get32(theirFrame.data()) == kLegacyMagic;
			CHECK(ok, "interop: lz4 -l failed for %s/%zu", kKinds[k].name,
				input.size());
			if (ok) {
				Buffer result;
				size_t position = 4;
				while (ok && position + 4 <= theirFrame.size()) {
					uint32_t blockSize = get32(&theirFrame[position]);
					position += 4;
					if (blockSize > theirFrame.size() - position) {
						ok = false;
						break;
					}
					Buffer chunk(8 << 20);
					ssize_t got = lz4_decompress(&theirFrame[position],
						blockSize, chunk.data(), chunk.size());
					ok = got >= 0;
					if (ok)
						result.insert(result.end(), chunk.begin(),
							chunk.begin() + got);
					position += blockSize;
				}
				CHECK(ok && result == input,
					"interop: we failed to decode lz4's %s/%zu",
					kKinds[k].name, input.size());
			}
			checked++;
		}
	}

	unlink(ours);
	unlink(theirs);
	unlink(raw);
	rmdir(directory);
	printf("interop: %d inputs, each checked both ways with the lz4 tool\n",
		checked);
}


int
main()
{
	test_handmade_blocks();
	test_round_trips();
	test_page_capacity();
	test_fuzz();
	test_interop();
	report_ratios();
	benchmark();

	if (sFailures != 0) {
		printf("%d check(s) FAILED\n", sFailures);
		return 1;
	}
	printf("all checks passed\n");
	return 0;
}
