/*
 * Copyright 2026, Ian Dumych.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	map_zero_size_test: mapping zero bytes of a file is refused, and a
	program with a LOAD segment that has no bytes in the file loads.

	- _kern_map_file() with size 0, or one that wraps to 0 when rounded up
	  to pages, returns B_BAD_VALUE; a kernel with KDEBUG used to panic in
	  vm_map_cache() instead;
	- mmap() with length 0 fails with EINVAL;
	- this program's .bss is aligned to 64 KiB, so the linker gives it a
	  LOAD segment of its own with FileSiz 0. The runtime loader mapped zero
	  bytes of the file for it: the program did not load at all (with KDEBUG,
	  the kernel panicked). If it runs, the test checks that the segment is
	  really there and that the array is zeroed, aligned and writable.

	usage: map_zero_size_test
*/


#include <OS.h>
#include <image.h>
#include <os/kernel/elf.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>


extern area_id _kern_map_file(const char* name, void** address,
	uint32 addressSpec, size_t size, uint32 protection, uint32 mapping,
	bool unmapAddressRange, int fd, off_t offset);

#define REGION_PRIVATE_MAP	1


static int sFailures;
static char sBuffer[8192] __attribute__((aligned(65536)));


static void
check(int ok, const char* what)
{
	printf("%s: %s\n", ok ? "ok" : "FAIL", what);
	if (!ok)
		sFailures++;
}


/*!	Returns whether the program's own file has a LOAD segment with no bytes
	in the file.
*/
static int
has_bss_only_segment(void)
{
	image_info info;
	int32 cookie = 0;
	ElfW(Ehdr) header;
	int fd, i, found = 0;

	while (get_next_image_info(B_CURRENT_TEAM, &cookie, &info) == B_OK) {
		if (info.type == B_APP_IMAGE)
			break;
	}
	if (info.type != B_APP_IMAGE)
		return 0;

	fd = open(info.name, O_RDONLY);
	if (fd < 0)
		return 0;
	if (pread(fd, &header, sizeof(header), 0) == sizeof(header)) {
		for (i = 0; i < header.e_phnum; i++) {
			Elf_Phdr segment;
			if (pread(fd, &segment, sizeof(segment),
					header.e_phoff + i * header.e_phentsize)
					!= sizeof(segment))
				break;
			if (segment.p_type == PT_LOAD && segment.p_filesz == 0
				&& segment.p_memsz > 0)
				found = 1;
		}
	}
	close(fd);
	return found;
}


int
main(void)
{
	void* address = NULL;
	char* volatile buffer;
	area_id area;
	int fd, ok, i;

	fd = open("/boot/system/lib/libroot.so", O_RDONLY);
	area = _kern_map_file("map zero bytes", &address, B_ANY_ADDRESS, 0,
		B_READ_AREA, REGION_PRIVATE_MAP, false, fd, 0);
	check(area == B_BAD_VALUE, "_kern_map_file() of 0 bytes is B_BAD_VALUE");
	if (area >= 0)
		delete_area(area);

	// A size that wraps to 0 when rounded up to pages, without B_READ_AREA
	// so that no pages are reserved for it first
	address = NULL;
	area = _kern_map_file("map wrapping size", &address, B_ANY_ADDRESS,
		(size_t)-1, 0, REGION_PRIVATE_MAP, false, fd, 0);
	check(area == B_BAD_VALUE,
		"_kern_map_file() of a size that wraps is B_BAD_VALUE");
	if (area >= 0)
		delete_area(area);

	errno = 0;
	address = mmap(NULL, 0, PROT_READ, MAP_PRIVATE, fd, 0);
	check(address == MAP_FAILED && errno == EINVAL,
		"mmap() of 0 bytes fails with EINVAL");
	close(fd);

	check(has_bss_only_segment(),
		"this program has a LOAD segment with FileSiz 0");

	// read the address at run time: the compiler knows sBuffer is aligned,
	// and would leave the check out
	buffer = sBuffer;
	ok = ((addr_t)buffer & 0xffff) == 0;
	for (i = 0; i < (int)sizeof(sBuffer); i++) {
		if (((volatile char*)sBuffer)[i] != 0)
			ok = 0;
	}
	memset(sBuffer, 0x5a, sizeof(sBuffer));
	ok = ok && ((volatile char*)sBuffer)[sizeof(sBuffer) - 1] == 0x5a;
	check(ok, "its 64 KiB aligned .bss is zeroed and writable");

	printf("%s\n", sFailures == 0 ? "PASS" : "FAILED");
	return sFailures == 0 ? 0 : 1;
}
