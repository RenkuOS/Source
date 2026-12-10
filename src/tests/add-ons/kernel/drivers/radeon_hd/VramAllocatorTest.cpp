/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */

/*
 * Host unit test for the radeon_hd VramAllocator. Build and run on Linux
 * from the top of the tree:
 *
 *   D=src/add-ons/kernel/drivers/graphics/radeon_hd
 *   g++ -std=c++17 -O2 -Wall -Wextra -Werror -I$D \
 *     src/tests/add-ons/kernel/drivers/radeon_hd/VramAllocatorTest.cpp \
 *     $D/VramAllocator.cpp -o /tmp/VramAllocatorTest && /tmp/VramAllocatorTest
 *
 * Every operation is checked against a reference model: one owner id per
 * page plus a map of live allocations. The model also computes the
 * expected first-fit result, so placement is checked exactly.
 */


#include "VramAllocator.h"

#include <stdio.h>
#include <stdlib.h>

#include <map>
#include <random>
#include <vector>


static const uint64 kPage = 4096;
static int sFailures = 0;
static int sChecks = 0;


#define CHECK(cond) \
	do { \
		sChecks++; \
		if (!(cond)) { \
			fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, \
				#cond); \
			if (++sFailures > 20) \
				exit(1); \
		} \
	} while (0)


struct Model {
	uint64					base;
	uint64					pages;
	std::vector<uint32>		owner;		// 0 = free
	std::map<uint64, uint64> live;		// offset -> rounded size
	uint32					nextId = 1;

	Model(uint64 _base, uint64 size)
		:
		base(_base),
		pages(size / kPage),
		owner(size / kPage, 0)
	{
	}

	uint64 FreeBytes() const
	{
		uint64 count = 0;
		for (uint32 o : owner)
			count += o == 0;
		return count * kPage;
	}

	uint64 LargestFree() const
	{
		uint64 best = 0, run = 0;
		for (uint32 o : owner) {
			run = o == 0 ? run + 1 : 0;
			if (run > best)
				best = run;
		}
		return best * kPage;
	}

	// Expected first-fit result; false if nothing fits.
	bool FirstFit(uint64 size, uint64 alignment, uint64& offset) const
	{
		uint64 count = (size + kPage - 1) / kPage;
		if (alignment < kPage)
			alignment = kPage;
		uint64 page = 0;
		while (page < pages) {
			uint64 address = base + page * kPage;
			if (address % alignment != 0) {
				uint64 aligned = (address / alignment + 1) * alignment;
				page = (aligned - base) / kPage;
				continue;
			}
			if (count > pages - page)
				return false;
			uint64 i = 0;
			while (i < count && owner[page + i] == 0)
				i++;
			if (i == count) {
				offset = address;
				return true;
			}
			page += i + 1;
		}
		return false;
	}

	void Take(uint64 offset, uint64 rounded)
	{
		CHECK(offset >= base && offset % kPage == 0);
		uint64 first = (offset - base) / kPage;
		CHECK(first + rounded / kPage <= pages);
		uint32 id = nextId++;
		for (uint64 p = first; p < first + rounded / kPage; p++) {
			CHECK(owner[p] == 0);	// overlap
			owner[p] = id;
		}
		live[offset] = rounded;
	}

	bool IsAllocation(uint64 offset, uint64 size) const
	{
		if (size == 0)
			return false;
		auto it = live.find(offset);
		return it != live.end()
			&& it->second == (size + kPage - 1) / kPage * kPage;
	}

	void Release(uint64 offset)
	{
		uint64 rounded = live[offset];
		uint64 first = (offset - base) / kPage;
		for (uint64 p = first; p < first + rounded / kPage; p++)
			owner[p] = 0;
		live.erase(offset);
	}
};


static void
CheckState(VramAllocator& allocator, Model& model)
{
	CHECK(allocator.FreeBytes() == model.FreeBytes());
	CHECK(allocator.LargestFree() == model.LargestFree());
	CHECK(allocator.Size() == model.pages * kPage);
}


// Allocates through both and compares. Returns the status.
static status_t
Alloc(VramAllocator& allocator, Model& model, uint64 size, uint64 alignment,
	uint64* _offset = NULL)
{
	uint64 expected = 0;
	bool fits = model.FirstFit(size, alignment, expected);
	uint64 offset = ~(uint64)0;
	status_t status = allocator.Allocate(size, alignment, offset);
	CHECK(fits == (status == B_OK));
	if (fits && status != B_OK)
		fprintf(stderr, "  size %llu align %llu expected %#llx, got %#x\n",
			(unsigned long long)size, (unsigned long long)alignment,
			(unsigned long long)expected, (unsigned)status);
	if (!fits)
		CHECK(status == B_NO_MEMORY);
	if (status == B_OK) {
		CHECK(offset == expected);
		uint64 align = alignment < kPage ? kPage : alignment;
		CHECK(offset % align == 0);
		model.Take(offset, (size + kPage - 1) / kPage * kPage);
		if (_offset != NULL)
			*_offset = offset;
	}
	return status;
}


// Frees through both (or attempts a bad free) and compares.
static status_t
FreeChecked(VramAllocator& allocator, Model& model, uint64 offset, uint64 size)
{
	bool valid = model.IsAllocation(offset, size);
	status_t status = allocator.Free(offset, size);
	CHECK(valid == (status == B_OK));
	if (!valid)
		CHECK(status == B_BAD_VALUE);
	if (valid && status == B_OK)
		model.Release(offset);
	return status;
}


static void
TestInit()
{
	VramAllocator allocator;
	uint64 offset;
	CHECK(allocator.Allocate(kPage, 0, offset) == B_NO_INIT);
	CHECK(allocator.Free(0, kPage) == B_NO_INIT);
	CHECK(allocator.Init(0x1000, 0) == B_BAD_VALUE);
	CHECK(allocator.Init(0x1001, 0x10000) == B_BAD_VALUE);
	CHECK(allocator.Init(0x1000, 0x10001) == B_BAD_VALUE);
	CHECK(allocator.Init(~(uint64)0 - 0xfff, 0x2000) == B_BAD_VALUE);
	CHECK(allocator.Init(0x2000000, 96 << 20) == B_OK);
	CHECK(allocator.Size() == 96 << 20);
	CHECK(allocator.FreeBytes() == 96 << 20);
	CHECK(allocator.LargestFree() == 96 << 20);

	// Re-init discards the old state.
	CHECK(allocator.Allocate(kPage, 0, offset) == B_OK);
	CHECK(allocator.Init(0x1000, 5 * kPage) == B_OK);
	CHECK(allocator.FreeBytes() == 5 * kPage);
}


static void
TestRoundingAndArguments()
{
	VramAllocator allocator;
	CHECK(allocator.Init(0x2000000, 1 << 20) == B_OK);
	Model model(0x2000000, 1 << 20);

	uint64 offset;
	CHECK(allocator.Allocate(0, 0, offset) == B_BAD_VALUE);
	CHECK(allocator.Allocate(kPage, 3, offset) == B_BAD_VALUE);
	CHECK(allocator.Allocate(kPage, 0x3000, offset) == B_BAD_VALUE);
	CHECK(allocator.Allocate(kPage, ~(uint64)0, offset) == B_BAD_VALUE);
	CheckState(allocator, model);

	uint64 a, b, c;
	CHECK(Alloc(allocator, model, 1, 0, &a) == B_OK);
	CHECK(a == 0x2000000);
	CHECK(allocator.FreeBytes() == (1 << 20) - kPage);
	CHECK(Alloc(allocator, model, kPage + 1, 1, &b) == B_OK);
	CHECK(b == a + kPage);
	CHECK(Alloc(allocator, model, 3 * kPage, 2048, &c) == B_OK);
	CHECK(c == b + 2 * kPage);
	CheckState(allocator, model);

	// Free with any size that rounds to the allocated one.
	CHECK(FreeChecked(allocator, model, b, 2 * kPage) == B_OK);
	CHECK(Alloc(allocator, model, 2 * kPage, 0, &b) == B_OK);
	CHECK(FreeChecked(allocator, model, b, kPage + 7) == B_OK);
	CHECK(FreeChecked(allocator, model, a, kPage) == B_OK);
	CHECK(FreeChecked(allocator, model, c, 3 * kPage - 100) == B_OK);
	CheckState(allocator, model);
	CHECK(allocator.FreeBytes() == 1 << 20);

	// Bigger than the whole range; huge sizes must not overflow.
	CHECK(allocator.Allocate((1 << 20) + 1, 0, offset) == B_NO_MEMORY);
	CHECK(allocator.Allocate(~(uint64)0, 0, offset) == B_NO_MEMORY);
	CHECK(allocator.Allocate(kPage, (uint64)1 << 63, offset) == B_NO_MEMORY);
	CHECK(Alloc(allocator, model, 1 << 20, 0, &a) == B_OK);
	CHECK(allocator.FreeBytes() == 0 && allocator.LargestFree() == 0);
	CHECK(FreeChecked(allocator, model, a, 1 << 20) == B_OK);
}


static void
TestAlignment()
{
	// A base that is only page aligned: alignment is of the absolute offset.
	const uint64 base = 0x3000;
	const uint64 size = 8 << 20;
	VramAllocator allocator;
	CHECK(allocator.Init(base, size) == B_OK);
	Model model(base, size);

	uint64 offset;
	CHECK(Alloc(allocator, model, kPage, 1 << 20, &offset) == B_OK);
	CHECK(offset == 1 << 20);
	CHECK(Alloc(allocator, model, kPage, 0, &offset) == B_OK);
	CHECK(offset == base);
	CHECK(Alloc(allocator, model, kPage, 0x4000, &offset) == B_OK);
	CHECK(offset == 0x4000);
	CHECK(Alloc(allocator, model, 128 << 10, 128 << 10, &offset) == B_OK);
	CHECK(offset == 128 << 10);
	// 4 MB aligned: first candidate is 4 MB.
	CHECK(Alloc(allocator, model, 1 << 20, 4 << 20, &offset) == B_OK);
	CHECK(offset == 4 << 20);
	// 8 MB aligned: only 0x800000 lies in [0x3000, 0x803000); 16 MB none.
	CHECK(Alloc(allocator, model, kPage, 8 << 20, &offset) == B_OK);
	CHECK(offset == 8 << 20);
	CHECK(Alloc(allocator, model, kPage, 16 << 20) == B_NO_MEMORY);
	// The hole [5 MB, 8 MB) fits exactly 3 MB; 8 KB fits in an earlier hole.
	CHECK(Alloc(allocator, model, 3 << 20, 0, &offset) == B_OK);
	CHECK(offset == 5 << 20);
	CHECK(Alloc(allocator, model, 0x2000, 0) == B_OK);
	CheckState(allocator, model);

	// Every alignment from 4 KB to 4 MB on a fresh allocator.
	for (uint64 align = kPage; align <= (4 << 20); align <<= 1) {
		VramAllocator fresh;
		CHECK(fresh.Init(base, size) == B_OK);
		Model freshModel(base, size);
		for (int i = 0; i < 4; i++)
			Alloc(fresh, freshModel, 5000, align);
		CheckState(fresh, freshModel);
	}
}


static void
TestExhaustionAndRecovery()
{
	const uint64 base = 0x2000000;
	const uint64 size = 4 << 20;
	VramAllocator allocator;
	CHECK(allocator.Init(base, size) == B_OK);
	Model model(base, size);

	std::vector<uint64> offsets;
	uint64 offset;
	while (Alloc(allocator, model, 3 * kPage, 0, &offset) == B_OK)
		offsets.push_back(offset);
	CHECK(offsets.size() == size / (3 * kPage));
	CHECK(allocator.FreeBytes() == size % (3 * kPage));
	CHECK(Alloc(allocator, model, size % (3 * kPage), 0) == B_OK);
	CHECK(allocator.FreeBytes() == 0);
	CHECK(Alloc(allocator, model, 1, 0) == B_NO_MEMORY);
	CheckState(allocator, model);

	// Free one in the middle: exactly that hole is reused.
	uint64 hole = offsets[offsets.size() / 2];
	CHECK(FreeChecked(allocator, model, hole, 3 * kPage) == B_OK);
	CHECK(Alloc(allocator, model, 4 * kPage, 0) == B_NO_MEMORY);
	CHECK(Alloc(allocator, model, 3 * kPage, 0, &offset) == B_OK);
	CHECK(offset == hole);

	// Free everything; the whole range is available again.
	for (auto it = model.live.begin(); it != model.live.end();) {
		uint64 o = it->first, s = it->second;
		++it;
		CHECK(FreeChecked(allocator, model, o, s) == B_OK);
	}
	CheckState(allocator, model);
	CHECK(allocator.LargestFree() == size);
	CHECK(Alloc(allocator, model, size, 0) == B_OK);
}


static void
TestBadFrees()
{
	const uint64 base = 0x2000000;
	const uint64 size = 1 << 20;
	VramAllocator allocator;
	CHECK(allocator.Init(base, size) == B_OK);
	Model model(base, size);

	uint64 a, b, c;
	CHECK(Alloc(allocator, model, 4 * kPage, 0, &a) == B_OK);
	CHECK(Alloc(allocator, model, 2 * kPage, 0, &b) == B_OK);
	CHECK(Alloc(allocator, model, 4 * kPage, 0, &c) == B_OK);

	// Wrong size: shorter, longer into the next allocation, longer into
	// free space, zero.
	CHECK(allocator.Free(a, 3 * kPage) == B_BAD_VALUE);
	CHECK(allocator.Free(a, 6 * kPage) == B_BAD_VALUE);
	CHECK(allocator.Free(c, 5 * kPage) == B_BAD_VALUE);
	CHECK(allocator.Free(a, 0) == B_BAD_VALUE);
	// Middle of an allocation, with and without a matching tail size.
	CHECK(allocator.Free(a + kPage, 3 * kPage) == B_BAD_VALUE);
	CHECK(allocator.Free(a + kPage, kPage) == B_BAD_VALUE);
	// Two neighbouring allocations at once.
	CHECK(allocator.Free(a, 6 * kPage) == B_BAD_VALUE);
	CHECK(allocator.Free(b, 6 * kPage) == B_BAD_VALUE);
	// Unaligned, out of range, free space.
	CHECK(allocator.Free(a + 1, 4 * kPage) == B_BAD_VALUE);
	CHECK(allocator.Free(base - kPage, kPage) == B_BAD_VALUE);
	CHECK(allocator.Free(0, kPage) == B_BAD_VALUE);
	CHECK(allocator.Free(base + size, kPage) == B_BAD_VALUE);
	CHECK(allocator.Free(base + size - kPage, 2 * kPage) == B_BAD_VALUE);
	CHECK(allocator.Free(~(uint64)0 & ~(kPage - 1), kPage) == B_BAD_VALUE);
	CHECK(allocator.Free(a, ~(uint64)0) == B_BAD_VALUE);
	CHECK(allocator.Free(c + 4 * kPage, kPage) == B_BAD_VALUE);
	CheckState(allocator, model);

	// Double free, also after the range was handed out again differently.
	CHECK(FreeChecked(allocator, model, b, 2 * kPage) == B_OK);
	CHECK(allocator.Free(b, 2 * kPage) == B_BAD_VALUE);
	CHECK(Alloc(allocator, model, kPage, 0) == B_OK);	// takes b's 1st page
	CHECK(allocator.Free(b, 2 * kPage) == B_BAD_VALUE);
	CHECK(allocator.Free(b + kPage, kPage) == B_BAD_VALUE);
	CHECK(FreeChecked(allocator, model, b, kPage) == B_OK);
	CHECK(allocator.Free(b, kPage) == B_BAD_VALUE);
	CheckState(allocator, model);
}


static void
TestFragmentation()
{
	const uint64 base = 0x2000000;
	const uint64 size = 16 << 20;
	VramAllocator allocator;
	CHECK(allocator.Init(base, size) == B_OK);
	Model model(base, size);

	// Fill with 64 KB blocks, free every other one: half the memory is free
	// but no run is larger than 64 KB.
	std::vector<uint64> offsets;
	uint64 offset;
	while (Alloc(allocator, model, 64 << 10, 0, &offset) == B_OK)
		offsets.push_back(offset);
	for (size_t i = 0; i < offsets.size(); i += 2)
		CHECK(FreeChecked(allocator, model, offsets[i], 64 << 10) == B_OK);
	CheckState(allocator, model);
	CHECK(allocator.FreeBytes() == size / 2);
	CHECK(allocator.LargestFree() == 64 << 10);
	CHECK(Alloc(allocator, model, (64 << 10) + 1, 0) == B_NO_MEMORY);
	// 64 KB aligned to 128 KB only fits in holes at even 128 KB slots.
	CHECK(Alloc(allocator, model, 64 << 10, 128 << 10, &offset) == B_OK);
	CHECK(offset == base);
	CHECK(Alloc(allocator, model, 64 << 10, 128 << 10, &offset) == B_OK);
	CHECK(offset == base + (128 << 10));

	// Freeing an odd block merges three holes into one 192 KB run.
	CHECK(FreeChecked(allocator, model, offsets[5], 64 << 10) == B_OK);
	CHECK(allocator.LargestFree() == 192 << 10);
	CHECK(Alloc(allocator, model, 192 << 10, 0, &offset) == B_OK);
	CHECK(offset == offsets[4]);
	CheckState(allocator, model);
}


static void
Stress(uint64 base, uint64 size, int operations, int fullCheckEvery,
	uint32 seed)
{
	VramAllocator allocator;
	CHECK(allocator.Init(base, size) == B_OK);
	Model model(base, size);
	std::mt19937_64 rng(seed);

	auto pick = [&](uint64 n) { return (uint64)(rng() % n); };
	int allocations = 0, frees = 0, failedAllocs = 0, badFrees = 0;

	for (int op = 0; op < operations; op++) {
		uint64 r = pick(100);
		if (r < 50) {
			// Mixed sizes: mostly small, some medium, a few large.
			uint64 kind = pick(100), bytes;
			if (kind < 60)
				bytes = 1 + pick(64 << 10);
			else if (kind < 90)
				bytes = 1 + pick(1 << 20);
			else
				bytes = 1 + pick(size / 8);
			uint64 alignment = 0;
			uint64 alignKind = pick(10);
			if (alignKind >= 6)
				alignment = (uint64)1 << pick(23);	// 1 B .. 4 MB
			if (Alloc(allocator, model, bytes, alignment) == B_OK)
				allocations++;
			else
				failedAllocs++;
		} else if (r < 92 && !model.live.empty()) {
			// Free a random live allocation.
			auto it = model.live.begin();
			std::advance(it, pick(model.live.size()));
			uint64 rounded = it->second;
			uint64 bytes = rounded - pick(kPage);
			if (FreeChecked(allocator, model, it->first, bytes) == B_OK)
				frees++;
		} else {
			// A random, mostly bad free, judged by the model.
			uint64 offset, bytes;
			if (!model.live.empty() && pick(2) == 0) {
				auto it = model.live.begin();
				std::advance(it, pick(model.live.size()));
				int64_t delta = ((int64_t)pick(5) - 2) * (int64_t)kPage;
				offset = it->first + delta;
				bytes = it->second + ((int64_t)pick(5) - 2) * (int64_t)kPage;
				if (pick(4) == 0)
					offset += pick(kPage);
			} else {
				offset = base - kPage + pick(size + 2 * kPage);
				bytes = pick(256 << 10);
			}
			if (FreeChecked(allocator, model, offset, bytes) == B_OK)
				frees++;
			else
				badFrees++;
		}

		CHECK(allocator.FreeBytes() == model.FreeBytes());
		if (op % fullCheckEvery == 0)
			CheckState(allocator, model);
		if (sFailures != 0) {
			fprintf(stderr, "  stress failed at op %d\n", op);
			return;
		}
	}
	CheckState(allocator, model);

	printf("stress base %#llx size %llu MB: %d ops, %d allocs (%d failed), "
		"%d frees, %d rejected bad frees, %zu live at end\n",
		(unsigned long long)base, (unsigned long long)(size >> 20),
		operations, allocations, failedAllocs, frees, badFrees,
		model.live.size());
}


int
main()
{
	TestInit();
	TestRoundingAndArguments();
	TestAlignment();
	TestExhaustionAndRecovery();
	TestBadFrees();
	TestFragmentation();
	// The real layout: 96 MB above a 32 MB scanout reservation.
	Stress(0x2000000, 96 << 20, 100000, 16, 1);
	// Small range and odd base: more exhaustion and alignment pressure.
	Stress(0x5000, 8 << 20, 100000, 1, 2);

	if (sFailures != 0) {
		printf("FAILED: %d of %d checks\n", sFailures, sChecks);
		return 1;
	}
	printf("PASSED: %d checks\n", sChecks);
	return 0;
}
