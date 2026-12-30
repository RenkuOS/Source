/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	Writes all kinds of buffers to /dev/dprintf and checks what write()
	returns: strings with and without a terminating null byte, null bytes
	only, printf() conversions, sizes around the driver's chunk size, a
	large buffer, a buffer that ends at an unmapped page, and addresses
	that cannot be read at all.

	RUN THIS ON A KERNEL WITH THE FIXED DRIVER ONLY. The old driver handed
	a userland pointer to the kernel's debug output for every string that
	came with its null byte, which stops the machine in the kernel
	debugger on a CPU with SMAP. The second check below does just that.

	Everything written ends up in the serial output and the syslog; each
	line starts with "dprintf_device_write_test".
*/


#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include <OS.h>


static const char* const kDevice = "/dev/dprintf";
static const char* const kPrefix = "dprintf_device_write_test: ";

static int sFailures = 0;


static void
check_result(const char* what, ssize_t result, int error, ssize_t expected,
	int expectedError)
{
	bool ok = result == expected && (expected >= 0 || error == expectedError);
	if (!ok)
		sFailures++;

	if (expected >= 0) {
		printf("%-52s %s (returned %ld, expected %ld%s%s)\n", what,
			ok ? "ok" : "FAILED", (long)result, (long)expected,
			result < 0 ? ", " : "", result < 0 ? strerror(error) : "");
	} else {
		printf("%-52s %s (returned %ld, %s; expected -1, %s)\n", what,
			ok ? "ok" : "FAILED", (long)result,
			result < 0 ? strerror(error) : "no error",
			strerror(expectedError));
	}
}


static void
check_write(int fd, const char* what, const void* buffer, size_t length,
	ssize_t expected, int expectedError = 0)
{
	errno = 0;
	ssize_t result = write(fd, buffer, length);
	check_result(what, result, errno, expected, expectedError);
}


/*!	Fills \a buffer with \a length bytes of text: lines that start with the
	prefix, so that they can be told apart in the syslog. Not terminated.
*/
static void
fill_text(char* buffer, size_t length)
{
	size_t prefixLength = strlen(kPrefix);
	for (size_t i = 0; i < length; i++) {
		size_t column = i % 64;
		if (column < prefixLength)
			buffer[i] = kPrefix[column];
		else if (column == 63 || i == length - 1)
			buffer[i] = '\n';
		else
			buffer[i] = 'a' + column % 26;
	}
}


int
main()
{
	int fd = open(kDevice, O_WRONLY);
	if (fd < 0) {
		printf("cannot open %s: %s\n", kDevice, strerror(errno));
		return 1;
	}

	char line[256];

	// plain strings
	snprintf(line, sizeof(line), "%sno null byte\n", kPrefix);
	check_write(fd, "string without its null byte", line, strlen(line),
		strlen(line));

	snprintf(line, sizeof(line), "%swith null byte\n", kPrefix);
	check_write(fd, "string with its null byte", line, strlen(line) + 1,
		strlen(line) + 1);

	// null bytes in all positions
	char zeros[64];
	memset(zeros, 0, sizeof(zeros));
	check_write(fd, "one null byte", zeros, 1, 1);
	check_write(fd, "64 null bytes", zeros, sizeof(zeros), sizeof(zeros));

	snprintf(line, sizeof(line), "%sfirst\n", kPrefix);
	size_t firstLength = strlen(line) + 1;
	snprintf(line + firstLength, sizeof(line) - firstLength, "%ssecond\n",
		kPrefix);
	size_t bothLength = firstLength + strlen(line + firstLength);
	check_write(fd, "two strings, null byte between", line, bothLength,
		bothLength);
	check_write(fd, "two strings, null byte between and after", line,
		bothLength + 1, bothLength + 1);

	line[0] = '\0';
	snprintf(line + 1, sizeof(line) - 1, "%safter a null byte\n", kPrefix);
	check_write(fd, "null byte first", line, strlen(line + 1) + 1,
		strlen(line + 1) + 1);

	// printf() conversions are text like any other
	snprintf(line, sizeof(line), "%s%%s %%s %%n %%x %%p %%1000000d %%\n",
		kPrefix);
	check_write(fd, "conversions, without null byte", line, strlen(line),
		strlen(line));
	check_write(fd, "conversions, with null byte", line, strlen(line) + 1,
		strlen(line) + 1);

	// zero length
	check_write(fd, "zero length", line, 0, 0);

	// sizes around the chunk the driver copies at a time (511 bytes), and
	// a large buffer
	const size_t kLargeSize = 64 * 1024;
	char* large = (char*)malloc(kLargeSize + 1);
	if (large == NULL) {
		printf("out of memory\n");
		return 1;
	}

	static const size_t kSizes[] = {510, 511, 512, 513, 1021, 1022, 1023,
		1024, 1025, 4096, kLargeSize};
	for (size_t i = 0; i < sizeof(kSizes) / sizeof(kSizes[0]); i++) {
		size_t size = kSizes[i];
		char what[64];

		fill_text(large, size);
		snprintf(what, sizeof(what), "%lu bytes without null byte",
			(unsigned long)size);
		check_write(fd, what, large, size, size);

		large[size] = '\0';
		snprintf(what, sizeof(what), "%lu bytes and a null byte",
			(unsigned long)size);
		check_write(fd, what, large, size + 1, size + 1);

		// a null byte at each place where a chunk can end
		for (size_t k = 510; k < size; k += 511)
			large[k] = '\0';
		snprintf(what, sizeof(what), "%lu bytes, null bytes at chunk ends",
			(unsigned long)size);
		check_write(fd, what, large, size, size);
	}

	// a buffer in front of a page that cannot be read
	char* pages = (char*)mmap(NULL, 3 * B_PAGE_SIZE, PROT_READ | PROT_WRITE,
		MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (pages == MAP_FAILED
		|| mprotect(pages + 2 * B_PAGE_SIZE, B_PAGE_SIZE, PROT_NONE) != 0) {
		printf("cannot set up the guard page: %s\n", strerror(errno));
		return 1;
	}
	char* end = pages + 2 * B_PAGE_SIZE;

	snprintf(line, sizeof(line), "%sends at the end of a page\n", kPrefix);
	size_t length = strlen(line);

	memcpy(end - length, line, length);
	check_write(fd, "ends at the page end, without null byte", end - length,
		length, length);

	memcpy(end - length - 1, line, length + 1);
	check_write(fd, "ends at the page end, with null byte",
		end - length - 1, length + 1, length + 1);

	// The old driver looked for the null byte without regard to the
	// length it was given; it must not matter what follows the buffer.
	memcpy(end - length, line, length);
	check_write(fd, "half of the string in front of the page end",
		end - length, length / 2, length / 2);

	// the buffer continues into the unreadable page
	check_write(fd, "short buffer that runs into the unreadable page",
		end - length, length + 16, -1, EFAULT);

	fill_text(end - 4000, 4000);
	errno = 0;
	ssize_t result = write(fd, end - 4000, 4000 + 16);
	bool partial = result > 0 && result <= 4000;
	if (!partial)
		sFailures++;
	printf("%-52s %s (returned %ld%s%s, expected 1 to 4000)\n",
		"long buffer that runs into the unreadable page",
		partial ? "ok" : "FAILED", (long)result, result < 0 ? ", " : "",
		result < 0 ? strerror(errno) : "");

	// addresses that cannot be read at all
	check_write(fd, "unreadable page", end, 64, -1, EFAULT);
	check_write(fd, "unreadable page, one byte", end, 1, -1, EFAULT);
	check_write(fd, "NULL", NULL, 64, -1, EFAULT);
	check_write(fd, "unmapped low address", (void*)16, 64, -1, EFAULT);
	check_write(fd, "address at the top of the address space",
		(void*)(~(addr_t)0 - 2 * B_PAGE_SIZE + 1), 64, -1, EFAULT);
	check_write(fd, "length that wraps the address space", line,
		~(size_t)0 - 8, -1, EFAULT);

	// reading yields nothing
	errno = 0;
	int readFD = open(kDevice, O_RDONLY);
	result = readFD >= 0 ? read(readFD, line, sizeof(line)) : -1;
	check_result("read", result, errno, 0, 0);
	if (readFD >= 0)
		close(readFD);

	// and the device still takes text after all of this
	snprintf(line, sizeof(line), "%sdone, %d failed\n", kPrefix, sFailures);
	check_write(fd, "last line, with null byte", line, strlen(line) + 1,
		strlen(line) + 1);

	close(fd);
	munmap(pages, 3 * B_PAGE_SIZE);
	free(large);

	if (sFailures > 0) {
		printf("FAILED: %d checks\n", sFailures);
		return 1;
	}

	printf("PASSED\n");
	return 0;
}
