/*
 * Copyright 2026, Thomas Lindell <tlindell@gmail.com>.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	The two ioctls of ramfs take a pointer from the caller. The file system
	used it as it was: RAMFS_IOCTL_GET_ALLOCATION_INFO added its numbers
	into the caller's memory and RAMFS_IOCTL_DUMP_INDEX read the index name
	from it, without user_memcpy(). On a CPU with SMAP that is a kernel
	panic for any program that can open a file on a ramfs volume, and
	without SMAP the kernel followed any address it was given.

	Usage: ramfs_ioctl_test <file or directory on a ramfs volume>
	/var/shared_memory is one on every system; or make one with
	"mkdir /ramfs_test; mount -t ramfs /ramfs_test".
	Exit status: 0 pass, 1 fail, 2 skipped (not a ramfs volume).
*/


#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <fs_info.h>
#include <OS.h>

#include "ramfs_ioctl.h"


static int sFailures = 0;


static void
check(int condition, const char* what, int error)
{
	printf("%s: %s", condition ? "PASS" : "FAIL", what);
	if (!condition)
		printf(" (%s)", error != 0 ? strerror(error) : "no error");
	printf("\n");
	fflush(stdout);
	if (!condition)
		sFailures++;
}


int
main(int argc, char** argv)
{
	// AllocationInfo is 20 size_t counters; leave room and watch the end
	size_t info[64];
	size_t i;
	size_t changed = 0;
	fs_info fsInfo;
	area_id area;
	void* unmapped;
	int result;
	int fd;

	if (argc != 2) {
		fprintf(stderr, "usage: %s <path on a ramfs volume>\n", argv[0]);
		return 2;
	}
	fd = open(argv[1], O_RDONLY);
	if (fd < 0) {
		printf("SKIP: cannot open %s: %s\n", argv[1], strerror(errno));
		return 2;
	}
	if (fs_stat_dev(dev_for_path(argv[1]), &fsInfo) != 0
		|| strcmp(fsInfo.fsh_name, "ramfs") != 0) {
		printf("SKIP: %s is not on a ramfs volume\n", argv[1]);
		return 2;
	}

	// An address that is in userland, but not mapped
	area = create_area("unmapped", &unmapped, B_ANY_ADDRESS, B_PAGE_SIZE,
		B_NO_LOCK, B_READ_AREA | B_WRITE_AREA);
	if (area >= 0)
		delete_area(area);

	printf("RAMFS_IOCTL_GET_ALLOCATION_INFO\n");
	fflush(stdout);
	memset(info, 0, sizeof(info));
	errno = 0;
	result = ioctl(fd, RAMFS_IOCTL_GET_ALLOCATION_INFO, info, sizeof(info));
	check(result == 0, "allocation info of the volume", errno);
	for (i = 0; i < 64; i++) {
		if (info[i] != 0)
			changed = i + 1;
	}
	check(changed > 0 && changed <= 20,
		"the counters are filled in, and nothing after them", 0);

	if (area >= 0) {
		errno = 0;
		result = ioctl(fd, RAMFS_IOCTL_GET_ALLOCATION_INFO, unmapped, 0);
		check(result != 0 && errno == B_BAD_ADDRESS,
			"an unmapped buffer fails with B_BAD_ADDRESS", errno);
	}

	printf("RAMFS_IOCTL_DUMP_INDEX\n");
	fflush(stdout);
	errno = 0;
	result = ioctl(fd, RAMFS_IOCTL_DUMP_INDEX, "name", 5);
	check(result == 0, "the name index is found", errno);
	errno = 0;
	result = ioctl(fd, RAMFS_IOCTL_DUMP_INDEX, "no:such:index", 14);
	check(result != 0 && errno == B_ENTRY_NOT_FOUND,
		"an index that does not exist fails with B_ENTRY_NOT_FOUND", errno);
	if (area >= 0) {
		errno = 0;
		result = ioctl(fd, RAMFS_IOCTL_DUMP_INDEX, unmapped, 0);
		check(result != 0 && errno == B_BAD_ADDRESS,
			"an unmapped name fails with B_BAD_ADDRESS", errno);
	}

	close(fd);
	if (sFailures != 0) {
		printf("%d check(s) failed\n", sFailures);
		return 1;
	}
	printf("all checks passed\n");
	return 0;
}
