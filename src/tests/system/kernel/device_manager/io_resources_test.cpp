/*
 * SPDX-License-Identifier: MIT
 * RenkuOS device manager, io_resources_test.cpp
 * Exercise reservation conflicts in a private copy of the resource lists.
 * No resources are requested from the running kernel.
 */

#include <stdio.h>
#include <new>

#include "io_resources.h"


static status_t
reserve(io_resource_private& owner, uint32 type, uint32 base, uint32 length)
{
	io_resource range = {type, base, length};
	return owner.Acquire(range);
}


int
main()
{
	io_resource_private first;
	io_resource_private second;
	if (reserve(first, B_IO_MEMORY, 100, 10) != B_OK)
		return 1;

	// Include both partial overlaps, strict containment in both directions
	// and adjacent intervals. A failed acquisition must leave no entry.
	for (uint32 base = 80; base <= 120; base++) {
		for (uint32 length = 1; length <= 32; length++) {
			// Check each byte independently of the driver's range arithmetic.
			bool overlap = false;
			for (uint32 i = base; i < base + length; i++) {
				if (i >= 100 && i <= 109)
					overlap = true;
			}
			status_t status = reserve(second, B_IO_MEMORY, base, length);
			if (status != (overlap ? B_RESOURCE_UNAVAILABLE : B_OK)) {
				fprintf(stderr, "unexpected result at %u, length %u\n",
					(unsigned)base, (unsigned)length);
				return 1;
			}
			second.Release();
		}
	}

	if (reserve(second, B_IO_PORT, 100, 10) != B_OK)
		return 1;
	second.Release();
	first.Release();

	// The same two port windows must conflict in either registration order.
	// A failed claim must leave the first owner and its neighbours alone.
	for (uint32 port = 0x300; port <= 0x308; port += 8) {
		uint32 other = port == 0x300 ? 0x308 : 0x300;
		if (reserve(first, B_IO_PORT, port, 16) != B_OK
			|| reserve(first, B_IO_PORT, other, 16) != B_BUSY
			|| reserve(second, B_IO_PORT, other, 16) != B_RESOURCE_UNAVAILABLE
			|| reserve(second, B_IO_PORT, port + 16, 1) != B_OK) {
			return 1;
		}
		second.Release();
		first.Release();
		if (reserve(second, B_IO_PORT, other, 16) != B_OK)
			return 1;
		second.Release();
	}

	// ISA DMA reserves one channel regardless of the requested length.
	if (reserve(first, B_ISA_DMA_CHANNEL, 2, 0) != B_OK
		|| reserve(second, B_ISA_DMA_CHANNEL, 2, 1) != B_RESOURCE_UNAVAILABLE
		|| reserve(second, B_ISA_DMA_CHANNEL, 3, 1) != B_OK) {
		return 1;
	}
	second.Release();
	first.Release();

	if (reserve(first, B_IO_MEMORY, UINT32_MAX, 1) != B_OK
		|| reserve(second, B_IO_MEMORY, UINT32_MAX - 1, 2)
			!= B_RESOURCE_UNAVAILABLE
		|| reserve(second, B_IO_MEMORY, UINT32_MAX, 2) != B_BAD_VALUE
		|| reserve(second, B_IO_MEMORY, 0, 0) != B_BAD_VALUE
		|| reserve(second, B_IO_PORT, 65535, 2) != B_BAD_VALUE
		|| reserve(second, B_IO_PORT, 65535, 1) != B_OK) {
		return 1;
	}
	return 0;
}

/* end of io_resources_test.cpp */
