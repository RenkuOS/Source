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

	Three more parts, for older defects of the same code:
	- "mapped": a write of two pages, of which the first is new in the
	  file and the second comes from a mapping of the file itself, so that
	  the copy has to be started again. The first page was lost then.
	- "index" (needs root, to create an index): an indexed attribute must
	  be found by a query by what it holds, and only by that, after a
	  write behind its end, after a write that fails half way, and after
	  it was removed. On a kernel without the fixes the index is left with
	  an attribute that is gone; expect anything there.

	Not covered: _SwitchToCacheMode() failing for lack of memory (the
	commit of less than a page of an attribute cannot be made to fail from
	here), and AttributeIndexImpl::Added() with a size of 4 GiB and more:
	it only ever sees an attribute that was just created and is empty.

	Usage: ramfs_size_limit_test [below | limit | attribute | mapped | index]
		[directory on a ramfs volume]
	The directory defaults to /var/shared_memory, which is one on every
	system. With one of the words only that part is run; without,
	everything.
	Exit status: 0 pass, 1 fail, 2 skipped (not a ramfs volume).
*/


#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <sys/mman.h>

#include <fs_attr.h>
#include <fs_index.h>
#include <fs_info.h>
#include <fs_query.h>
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


/*!	The attribute must hold, from \a position on, \a length bytes of what
	check_attribute_write() writes (\a zeros false) or of zeros.
*/
static void
check_attribute_content(int fd, off_t position, size_t length, int zeros,
	const char* what)
{
	static const char* const kAttribute = "ramfs_size_limit_test:data";
	char buffer[128];
	ssize_t result;
	size_t i;

	memset(buffer, 'x', sizeof(buffer));
	errno = 0;
	result = fs_read_attr(fd, kAttribute, B_RAW_TYPE, position, buffer,
		length);
	for (i = 0; result == (ssize_t)length && i < length; i++) {
		if (buffer[i] != (zeros ? 0 : (char)('a' + i % 26)))
			break;
	}
	check(result == (ssize_t)length && i == length, what, errno);
	if (result != (ssize_t)length)
		printf("	%ld bytes were read\n", (long)result);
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
	// the attribute has left its small buffer now, with what was in it
	check_attribute_content(fd, 0, 80, 0,
		"the first 80 bytes are still there");
	check_attribute_content(fd, 80, 20, 1, "with the 20 zeros behind them");
	check_attribute_content(fd, 100, 80, 0, "and the second 80 bytes");
	check_attribute_write(fd, MEGABYTE, 80, 1);
	check_attribute_write(fd, 40, 80, 1);

	// What an attribute grows by is zeros, also where its small buffer
	// held other bytes of it before: 80 bytes, cut down to one (a write at
	// position 0 replaces the attribute), then a write behind that.
	fs_remove_attr(fd, kAttribute);
	check_attribute_write(fd, 0, 80, 1);
	errno = 0;
	check(fs_write_attr(fd, kAttribute, B_RAW_TYPE, 0, block, 1) == 1,
		"replacing the 80 bytes by one works", errno);
	check_attribute_write(fd, 40, 10, 1);
	check_attribute_content(fd, 1, 39, 1,
		"the 39 bytes between are zeros, not the old ones");

	// a new attribute, written just below, across and at 4 GiB at once:
	// the sizes that do not fit into 32 bits
	fs_remove_attr(fd, kAttribute);
	check_attribute_write(fd, ((off_t)1 << 32) - 64, 80, 0);
	fs_remove_attr(fd, kAttribute);
	check_attribute_write(fd, ((off_t)1 << 32) - 4096, 80, 0);
	fs_remove_attr(fd, kAttribute);
	check_attribute_write(fd, (off_t)1 << 32, 80, 0);
	errno = 0;
	if (fs_stat_attr(fd, kAttribute, &info) == 0
		&& info.size == ((off_t)1 << 32) + 80) {
		// reads with 4 GiB and more behind them in the attribute
		check_attribute_content(fd, 0, 100, 1,
			"100 bytes are read at 0, with 4 GiB + 80 bytes left");
		check_attribute_content(fd, 80, 100, 1,
			"100 bytes are read at 80, with exactly 4 GiB left");
		check_attribute_content(fd, ((off_t)1 << 32) - 20, 20, 1,
			"20 bytes are read in front of 4 GiB");
		check_attribute_content(fd, (off_t)1 << 32, 80, 0,
			"80 bytes are read at 4 GiB");
	} else
		printf("SKIP: reads of an attribute of 4 GiB (no memory for one)\n");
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


/*!	A write of two pages to a file that has the second but not the
	first. The first comes from ordinary memory. The second comes from a
	mapping of the second page of the file itself, which has not been
	touched yet: the copy faults there, the page is busy for the write, and
	the write has to be started again. Both pages must be in the file
	afterwards.
*/
static void
test_mapped(const char* directory)
{
	char path[B_PATH_NAME_LENGTH];
	char page[B_PAGE_SIZE];
	char* buffer;
	size_t i;
	ssize_t result;
	int fd;
	int ok;

	printf("write from a mapping of the file\n");

	snprintf(path, sizeof(path), "%s/ramfs_size_limit_test_mapped_%d",
		directory, (int)getpid());
	fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
	if (fd < 0) {
		check(0, "creating the file", errno);
		return;
	}
	unlink(path);

	// the file: two pages, of which only the second is there
	memset(page, 'q', sizeof(page));
	errno = 0;
	check(ftruncate(fd, 2 * B_PAGE_SIZE) == 0
		&& pwrite(fd, page, B_PAGE_SIZE, B_PAGE_SIZE) == B_PAGE_SIZE,
		"a file with its second page only", errno);

	// the buffer: a page of ours, and the second page of the file
	errno = 0;
	buffer = (char*)mmap(NULL, 2 * B_PAGE_SIZE, PROT_READ | PROT_WRITE,
		MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (buffer == MAP_FAILED || mmap(buffer + B_PAGE_SIZE, B_PAGE_SIZE,
			PROT_READ, MAP_SHARED | MAP_FIXED, fd, B_PAGE_SIZE)
				== MAP_FAILED) {
		check(0, "mapping the buffer", errno);
		close(fd);
		return;
	}
	memset(buffer, 'p', B_PAGE_SIZE);

	errno = 0;
	result = pwrite(fd, buffer, 2 * B_PAGE_SIZE, 0);
	check(result == 2 * B_PAGE_SIZE, "the write of both pages works", errno);

	memset(page, 0, sizeof(page));
	errno = 0;
	result = pread(fd, page, B_PAGE_SIZE, 0);
	ok = result == B_PAGE_SIZE;
	for (i = 0; ok && i < B_PAGE_SIZE; i++)
		ok = page[i] == 'p';
	check(ok, "the first page holds what was written", errno);
	if (result == B_PAGE_SIZE && !ok) {
		printf("	byte %lu is 0x%02x\n", (unsigned long)(i - 1),
			(unsigned char)page[i - 1]);
	}

	errno = 0;
	result = pread(fd, page, B_PAGE_SIZE, B_PAGE_SIZE);
	ok = result == B_PAGE_SIZE;
	for (i = 0; ok && i < B_PAGE_SIZE; i++)
		ok = page[i] == 'q';
	check(ok, "the second page is what it was", errno);

	munmap(buffer, 2 * B_PAGE_SIZE);
	close(fd);
}


static const char* const kIndex = "ramfs_size_limit_test:index";


/*!	Returns how often the query finds an entry of the given name, or -1. */
static int
query_finds(dev_t device, int32 value, const char* name)
{
	char query[128];
	struct dirent* entry;
	DIR* dir;
	int found = 0;

	snprintf(query, sizeof(query), "%s==%ld", kIndex, (long)value);
	dir = fs_open_query(device, query, 0);
	if (dir == NULL)
		return -1;
	while ((entry = fs_read_query(dir)) != NULL) {
		if (strcmp(entry->d_name, name) == 0)
			found++;
	}
	fs_close_query(dir);
	return found;
}


static int32
index_value(int fd, off_t* _size)
{
	struct attr_info info;
	int32 value = -1;

	*_size = fs_stat_attr(fd, kIndex, &info) == 0 ? info.size : -1;
	fs_read_attr(fd, kIndex, B_INT32_TYPE, 0, &value, sizeof(value));
	return value;
}


/*!	The index must know the file by the value its attribute has now, if
	the attribute is an int32 at all, and by no other.
*/
static void
check_index(dev_t device, int fd, const char* name, int32 otherValue,
	const char* when)
{
	char what[160];
	off_t size;
	int32 value = index_value(fd, &size);
	int found = query_finds(device, value, name);
	int foundOther = query_finds(device, otherValue, name);

	printf("%s: the attribute has %lld bytes, value %ld\n", when,
		(long long)size, (long)value);
	if (size == (off_t)sizeof(int32)) {
		snprintf(what, sizeof(what), "a query for %ld finds the file once",
			(long)value);
		check(found == 1, what, 0);
	} else {
		snprintf(what, sizeof(what),
			"a query for %ld does not find the file: not an int32",
			(long)value);
		check(found == 0, what, 0);
	}
	if (otherValue != value || size != (off_t)sizeof(int32)) {
		snprintf(what, sizeof(what), "a query for %ld does not find it",
			(long)otherValue);
		check(foundOther == 0, what, 0);
	}
}


static void
test_index(const char* directory)
{
	char path[B_PATH_NAME_LENGTH];
	char name[B_FILE_NAME_LENGTH];
	char data[16];
	dev_t device = dev_for_path(directory);
	char* pages;
	char* end;
	int32 value;
	off_t size;
	ssize_t result;
	int fd;

	printf("indexed attribute\n");

	fs_remove_index(device, kIndex);
	if (fs_create_index(device, kIndex, B_INT32_TYPE, 0) != 0) {
		printf("SKIP: cannot create an index: %s\n", strerror(errno));
		return;
	}

	snprintf(name, sizeof(name), "ramfs_size_limit_test_index_%d",
		(int)getpid());
	snprintf(path, sizeof(path), "%s/%s", directory, name);
	fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
	pages = (char*)mmap(NULL, 2 * B_PAGE_SIZE, PROT_READ | PROT_WRITE,
		MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (fd < 0 || pages == MAP_FAILED
		|| mprotect(pages + B_PAGE_SIZE, B_PAGE_SIZE, PROT_NONE) != 0) {
		check(0, "setting up the file and a buffer", errno);
		fs_remove_index(device, kIndex);
		return;
	}
	end = pages + B_PAGE_SIZE;
		// what follows cannot be read

	value = 5;
	errno = 0;
	check(fs_write_attr(fd, kIndex, B_INT32_TYPE, 0, &value, sizeof(value))
		== (ssize_t)sizeof(value), "writing the attribute", errno);
	check_index(device, fd, name, 6, "new");

	// a write far behind the end: no int32 any more
	memset(data, 'x', sizeof(data));
	errno = 0;
	check(fs_write_attr(fd, kIndex, B_INT32_TYPE, 300, data, 10) == 10,
		"a write at 300 works", errno);
	check_index(device, fd, name, 6, "after the write at 300");

	errno = 0;
	check(fs_write_attr(fd, kIndex, B_INT32_TYPE, 0, &value, sizeof(value))
		== (ssize_t)sizeof(value), "writing the attribute anew", errno);
	check_index(device, fd, name, 6, "written anew");

	// a write of two bytes into the value, of which only the first can be
	// read: it fails, and may have changed the value
	end[-1] = 1;
	errno = 0;
	result = fs_write_attr(fd, kIndex, B_INT32_TYPE, 2, end - 1, 2);
	check(result < 0 && errno == EFAULT,
		"a write with half of its buffer unreadable fails with EFAULT",
		errno);
	check_index(device, fd, name, 5, "after the write that failed half way");

	// a write behind the value from a buffer that cannot be read at all:
	// it fails, and may have enlarged the attribute
	errno = 0;
	result = fs_write_attr(fd, kIndex, B_INT32_TYPE, 4, end, 4);
	check(result < 0 && errno == EFAULT,
		"a write from an unreadable buffer fails with EFAULT", errno);
	check_index(device, fd, name, 5, "after the write that failed");

	// without the attribute, and without the file
	value = index_value(fd, &size);
	errno = 0;
	check(fs_remove_attr(fd, kIndex) == 0, "removing the attribute works",
		errno);
	check(query_finds(device, 5, name) == 0
		&& query_finds(device, value, name) == 0,
		"no query finds the file any more", 0);
	close(fd);
	unlink(path);

	// and the index still works
	fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
	value = 5;
	errno = 0;
	check(fd >= 0 && fs_write_attr(fd, kIndex, B_INT32_TYPE, 0, &value,
			sizeof(value)) == (ssize_t)sizeof(value),
		"a new file with the attribute", errno);
	check_index(device, fd, name, 6, "new file");
	if (fd >= 0)
		close(fd);
	unlink(path);
	check(query_finds(device, 5, name) == 0,
		"and it is not found after it was removed", 0);

	munmap(pages, 2 * B_PAGE_SIZE);
	errno = 0;
	check(fs_remove_index(device, kIndex) == 0, "removing the index works",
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
	int mapped = 1;
	int indexed = 1;
	int smallFD;
	int largeFD;
	off_t largeSize = 16 * (off_t)sizeof(block);
	int i;

	if (argc > 1) {
		int part = -1;
		if (strcmp(argv[1], "below") == 0)
			part = 0;
		else if (strcmp(argv[1], "limit") == 0)
			part = 1;
		else if (strcmp(argv[1], "attribute") == 0)
			part = 2;
		else if (strcmp(argv[1], "mapped") == 0)
			part = 3;
		else if (strcmp(argv[1], "index") == 0)
			part = 4;
		if (part >= 0) {
			below = part == 0;
			limit = part == 1;
			attribute = part == 2;
			mapped = part == 3;
			indexed = part == 4;
			argc--;
			argv++;
		}
	}
	if (argc > 2) {
		fprintf(stderr, "usage: ramfs_size_limit_test [below | limit | "
			"attribute | mapped | index] [directory on a ramfs volume]\n");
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
	if (mapped)
		test_mapped(directory);
	if (indexed)
		test_index(directory);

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
