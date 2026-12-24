/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	A ramfs file keeps its data in a VMCache, which rounds the file size
	up to whole pages. A size within a page of the largest off_t did not
	survive that: the kernel stopped with a failed assertion in
	VMAnonymousNoSwapCache::Commit(). Any program that may write to a ramfs
	volume could do that, with ftruncate() or with a write that ends there.

	The test checks that such sizes are refused with EFBIG and leave the
	file as it was, and that the sizes below them behave as before: what
	fits is done, what does not fit into memory fails with ENOMEM.

	Attributes are kept the same way, but start in a small buffer, and on
	a kernel where size_t has 32 bits an attribute of 4 GiB and a few bytes
	was taken for one of a few bytes: a write at a position just below
	4 GiB went to the kernel heap in front of that buffer. The attribute
	part writes at such positions and checks that the data can be read back
	from where it was written, or that the write fails for lack of memory
	and leaves the attribute alone. DO NOT RUN THAT PART ON A 32-BIT KERNEL
	WITHOUT THE FIX: there it overwrites kernel memory.

	Usage: ramfs_size_limit_test [below | limit | attribute]
		[directory on a ramfs volume]
	The directory defaults to /var/shared_memory, which is one on every
	system. With "below", only the sizes below the limit are tried, with
	"limit" only those at the limit, with "attribute" only the attribute.
	Without, everything.
	Exit status: 0 pass, 1 fail, 2 skipped (not a ramfs volume).
*/


#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <fs_attr.h>
#include <fs_info.h>
#include <TypeConstants.h>
#include <OS.h>


#define MAX_OFFSET	((off_t)0x7fffffffffffffffLL)
	// the largest value an off_t can hold
#define MAX_SIZE	(MAX_OFFSET - B_PAGE_SIZE)
	// the largest size ramfs accepts: more may not survive being rounded
	// up to whole pages
#define MEGABYTE	((off_t)1024 * 1024)


static int sFailures = 0;
static const char kText[] = "hello";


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


/*!	The file must have the given size and start with kText. */
static void
check_file(int fd, off_t size, const char* what)
{
	struct stat st;
	char buffer[sizeof(kText)];
	ssize_t bytesRead;

	memset(buffer, 0, sizeof(buffer));
	errno = 0;
	if (fstat(fd, &st) != 0) {
		check(0, what, errno);
		return;
	}
	bytesRead = pread(fd, buffer, strlen(kText), 0);
	check(st.st_size == size && bytesRead == (ssize_t)strlen(kText)
		&& memcmp(buffer, kText, strlen(kText)) == 0, what, errno);
	if (st.st_size != size) {
		printf("	the size is %lld, expected %lld\n", (long long)st.st_size,
			(long long)size);
	}
}


static void
check_truncate(int fd, off_t size, int expectedError, int alsoAllowed,
	const char* what)
{
	int result;

	// said first: an unfixed kernel does not return from some of these
	printf("ftruncate() to %lld\n", (long long)size);
	fflush(stdout);
	errno = 0;
	result = ftruncate(fd, size);
	if (expectedError == 0) {
		check(result == 0, what, errno);
	} else {
		check(result != 0 && (errno == expectedError
			|| (alsoAllowed != 0 && errno == alsoAllowed)), what, errno);
	}
}


/*!	Writes \a length bytes at \a offset, which must fail. */
static void
check_write(int fd, off_t offset, size_t length, int expectedError,
	const char* what)
{
	char buffer[256];
	ssize_t result;

	memset(buffer, 'x', sizeof(buffer));
	printf("write of %lu bytes at %lld\n", (unsigned long)length,
		(long long)offset);
	fflush(stdout);
	errno = 0;
	result = pwrite(fd, buffer, length, offset);
	check(result < 0 && errno == expectedError, what, errno);
	if (result >= 0)
		printf("	%ld bytes were written\n", (long)result);
}


static void
test_below(int fd, off_t size, const char* mode)
{
	char buffer[16];
	char what[128];
	ssize_t bytesRead;

	printf("sizes below the limit, %s file\n", mode);

	// a size that fits
	check_truncate(fd, size + MEGABYTE, 0, 0, "growing by 1 MiB works");
	check_file(fd, size + MEGABYTE, "the file has that size and its data");
	memset(buffer, 'x', sizeof(buffer));
	errno = 0;
	bytesRead = pread(fd, buffer, sizeof(buffer),
		size + MEGABYTE - sizeof(buffer));
	check(bytesRead == (ssize_t)sizeof(buffer) && buffer[0] == 0
		&& buffer[sizeof(buffer) - 1] == 0, "the new end reads as zeros",
		errno);
	check_truncate(fd, size, 0, 0, "shrinking again works");
	check_file(fd, size, "the file has its old size and its data");

	// sizes that are accepted, but are more than there is memory
	check_truncate(fd, (off_t)1 << 62, ENOMEM, 0,
		"2^62 bytes fail with ENOMEM");
	check_truncate(fd, MAX_SIZE, ENOMEM, 0,
		"the largest size ramfs accepts fails with ENOMEM");
	check_write(fd, MAX_SIZE - 100, 100, ENOMEM,
		"a write that ends at that size fails with ENOMEM");
	snprintf(what, sizeof(what), "the %s file is unchanged", mode);
	check_file(fd, size, what);
}


static void
test_limit(int fd, off_t size, const char* mode)
{
	char what[128];

	printf("sizes at the limit, %s file\n", mode);

	check_truncate(fd, MAX_SIZE + 1, EFBIG, 0,
		"one byte more than ramfs accepts fails with EFBIG");
	check_truncate(fd, MAX_OFFSET, EFBIG, 0,
		"the largest off_t fails with EFBIG");
	check_write(fd, MAX_SIZE - 99, 100, EFBIG,
		"a write that ends one byte beyond what ramfs accepts fails with "
			"EFBIG");
	check_write(fd, MAX_OFFSET - 100, 100, EFBIG,
		"a write that ends at the largest off_t fails with EFBIG");
	snprintf(what, sizeof(what), "the %s file is unchanged", mode);
	check_file(fd, size, what);

	// the VFS may refuse a negative size before the file system sees it
	check_truncate(fd, -(off_t)B_PAGE_SIZE, EFBIG, EINVAL,
		"a negative size fails with EFBIG or EINVAL");

	// the end of these is beyond the largest off_t
	check_write(fd, MAX_OFFSET - 99, 100, EFBIG,
		"a write that ends one byte beyond the largest off_t fails with "
			"EFBIG");
	check_write(fd, MAX_OFFSET - 7, 100, EFBIG,
		"a write that starts 8 bytes in front of the largest off_t fails "
			"with EFBIG");
	check_write(fd, MAX_OFFSET, 1, EFBIG,
		"a write of one byte at the largest off_t fails with EFBIG");
	check_file(fd, size, what);
}


/*!	Writes \a length bytes to the attribute at \a position. If that
	works, the bytes must be there, with zeros in front of them, and the
	attribute must end behind them. If memory does not suffice for an
	attribute of that size, it must be as it was.
*/
static void
check_attribute_write(int fd, off_t position, size_t length, int mustWork)
{
	static const char* const kAttribute = "ramfs_size_limit_test:data";
	char data[128];
	char buffer[128];
	char what[128];
	struct attr_info info;
	off_t oldSize;
	ssize_t result;
	size_t i;

	for (i = 0; i < sizeof(data); i++)
		data[i] = 'a' + i % 26;

	// -1: there is no such attribute yet. fs_write_attr() at position 0
	// replaces the attribute, which comes to the same.
	oldSize = position != 0 && fs_stat_attr(fd, kAttribute, &info) == 0
		? info.size : -1;

	printf("attribute write of %lu bytes at %lld\n", (unsigned long)length,
		(long long)position);
	fflush(stdout);
	errno = 0;
	result = fs_write_attr(fd, kAttribute, B_RAW_TYPE, position, data,
		length);

	if (result < 0) {
		snprintf(what, sizeof(what), "it fails with ENOMEM%s",
			mustWork ? ", but must work" : "");
		check(errno == ENOMEM && !mustWork, what, errno);
		errno = 0;
		if (oldSize < 0) {
			check(fs_stat_attr(fd, kAttribute, &info) != 0
				|| info.size == 0, "and has not made the attribute larger",
				0);
		} else {
			check(fs_stat_attr(fd, kAttribute, &info) == 0
				&& info.size == oldSize, "and has left the attribute alone",
				errno);
		}
		return;
	}

	check(result == (ssize_t)length, "it writes all of the bytes", errno);
	errno = 0;
	check(fs_stat_attr(fd, kAttribute, &info) == 0
		&& info.size == (position + (off_t)length > oldSize
			? position + (off_t)length : oldSize),
		"the attribute ends behind them, or where it ended", errno);

	memset(buffer, 'x', sizeof(buffer));
	errno = 0;
	result = fs_read_attr(fd, kAttribute, B_RAW_TYPE, position, buffer,
		length);
	check(result == (ssize_t)length && memcmp(buffer, data, length) == 0,
		"the bytes are read back from there", errno);

	// the 16 bytes in front, if they are new as well
	if (position - 16 >= (oldSize < 0 ? 0 : oldSize)) {
		memset(buffer, 'x', sizeof(buffer));
		errno = 0;
		result = fs_read_attr(fd, kAttribute, B_RAW_TYPE, position - 16,
			buffer, 16);
		for (i = 0; i < 16 && buffer[i] == 0; i++)
			;
		check(result == 16 && i == 16, "with zeros in front of them", errno);
	}
}


static void
test_attribute(int fd)
{
	static const char* const kAttribute = "ramfs_size_limit_test:data";
	struct attr_info info;
	char block[128];
	off_t size;

	memset(block, 'x', sizeof(block));
	printf("attribute\n");
	fs_remove_attr(fd, kAttribute);

	// in the small buffer, and beyond what a small buffer holds
	check_attribute_write(fd, 0, 80, 1);
	check_attribute_write(fd, 100, 80, 1);
	check_attribute_write(fd, 2000, 80, 1);
	check_attribute_write(fd, MEGABYTE, 80, 1);
	check_attribute_write(fd, 40, 80, 1);

	// a new attribute, written just below, across and at 4 GiB at once:
	// the sizes that do not fit into 32 bits
	fs_remove_attr(fd, kAttribute);
	check_attribute_write(fd, ((off_t)1 << 32) - 64, 80, 0);
	fs_remove_attr(fd, kAttribute);
	check_attribute_write(fd, ((off_t)1 << 32) - 4096, 80, 0);
	fs_remove_attr(fd, kAttribute);
	check_attribute_write(fd, (off_t)1 << 32, 80, 0);
	fs_remove_attr(fd, kAttribute);
	check_attribute_write(fd, ((off_t)1 << 32) - 64, 64, 0);

	// and the same on an attribute that has data in its small buffer
	fs_remove_attr(fd, kAttribute);
	check_attribute_write(fd, 0, 80, 1);
	check_attribute_write(fd, ((off_t)1 << 32) - 64, 80, 0);
	check_attribute_write(fd, ((off_t)1 << 40) - 16, 100, 0);
	check_attribute_write(fd, 0, 80, 1);

	// the limits of the file sizes hold for attributes as well
	errno = 0;
	size = fs_stat_attr(fd, kAttribute, &info) == 0 ? info.size : -1;
	check(fs_write_attr(fd, kAttribute, B_RAW_TYPE, MAX_OFFSET - 99, block, 100)
			< 0 && errno == EFBIG,
		"an attribute write that ends beyond the largest off_t fails with "
			"EFBIG", errno);
	errno = 0;
	check(fs_write_attr(fd, kAttribute, B_RAW_TYPE, MAX_SIZE - 99, block, 100)
			< 0 && errno == EFBIG,
		"an attribute write that ends beyond what ramfs accepts fails with "
			"EFBIG", errno);
	errno = 0;
	check(fs_stat_attr(fd, kAttribute, &info) == 0 && info.size == size,
		"the attribute is unchanged", errno);

	errno = 0;
	check(fs_remove_attr(fd, kAttribute) == 0, "removing the attribute works",
		errno);
}


int
main(int argc, char** argv)
{
	const char* directory = "/var/shared_memory";
	char path[B_PATH_NAME_LENGTH];
	char block[4096];
	fs_info fsInfo;
	int below = 1;
	int limit = 1;
	int attribute = 1;
	int smallFD;
	int largeFD;
	off_t largeSize = 16 * (off_t)sizeof(block);
	int i;

	if (argc > 1 && strcmp(argv[1], "below") == 0) {
		limit = 0;
		attribute = 0;
		argc--;
		argv++;
	} else if (argc > 1 && strcmp(argv[1], "limit") == 0) {
		below = 0;
		attribute = 0;
		argc--;
		argv++;
	} else if (argc > 1 && strcmp(argv[1], "attribute") == 0) {
		below = 0;
		limit = 0;
		argc--;
		argv++;
	}
	if (argc > 2) {
		fprintf(stderr, "usage: ramfs_size_limit_test [below | limit | "
			"attribute] [directory on a ramfs volume]\n");
		return 2;
	}
	if (argc == 2)
		directory = argv[1];

	if (fs_stat_dev(dev_for_path(directory), &fsInfo) != 0
		|| strcmp(fsInfo.fsh_name, "ramfs") != 0) {
		printf("SKIP: %s is not on a ramfs volume\n", directory);
		return 2;
	}

	// ramfs keeps a small file in a buffer and a larger one in a cache:
	// one of each
	snprintf(path, sizeof(path), "%s/ramfs_size_limit_test_small_%d",
		directory, (int)getpid());
	smallFD = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
	if (smallFD < 0) {
		printf("FAIL: cannot create %s: %s\n", path, strerror(errno));
		return 1;
	}
	unlink(path);
	snprintf(path, sizeof(path), "%s/ramfs_size_limit_test_large_%d",
		directory, (int)getpid());
	largeFD = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
	if (largeFD < 0) {
		printf("FAIL: cannot create %s: %s\n", path, strerror(errno));
		return 1;
	}
	unlink(path);

	errno = 0;
	check(write(smallFD, kText, strlen(kText)) == (ssize_t)strlen(kText),
		"writing the small file", errno);
	memset(block, 'y', sizeof(block));
	memcpy(block, kText, strlen(kText));
	for (i = 0; i < 16; i++) {
		errno = 0;
		if (write(largeFD, block, sizeof(block)) != (ssize_t)sizeof(block)) {
			check(0, "writing the large file", errno);
			return 1;
		}
	}
	check_file(largeFD, largeSize, "writing the large file");

	if (below) {
		test_below(smallFD, strlen(kText), "small");
		test_below(largeFD, largeSize, "large");
	}

	if (limit) {
		test_limit(smallFD, strlen(kText), "small");
		test_limit(largeFD, largeSize, "large");
	}

	if (attribute)
		test_attribute(smallFD);

	if (below && limit) {
		// and everything still works
		test_below(smallFD, strlen(kText), "small");
		test_below(largeFD, largeSize, "large");
	}
	check_truncate(smallFD, 0, 0, 0, "emptying the small file works");
	check_truncate(largeFD, 0, 0, 0, "emptying the large file works");

	close(smallFD);
	close(largeFD);

	if (sFailures != 0) {
		printf("%d check(s) failed\n", sFailures);
		return 1;
	}
	printf("all checks passed\n");
	return 0;
}
