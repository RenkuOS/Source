// SPDX-License-Identifier: MIT
/*
 * Regression test for the getsockopt() value-result length parameter.
 * POSIX requires the kernel to update the length to the size actually
 * stored in the caller's buffer. The kernel used to leave the length
 * untouched, so callers could not tell how many bytes were returned.
 */
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>

static int gFailures = 0;

static void
check(const char* name, socklen_t actual, socklen_t expected)
{
	if (actual == expected) {
		printf("ok: %s len=%u\n", name, (unsigned)actual);
	} else {
		printf("FAIL: %s len=%u expected=%u\n", name, (unsigned)actual,
			(unsigned)expected);
		gFailures++;
	}
}

int
main()
{
	int fd = socket(AF_INET, SOCK_STREAM, 0);
	if (fd < 0) {
		printf("FAIL: socket() failed\n");
		return 1;
	}

	int value = 0;

	// oversized buffer: length must come back as the real option size
	socklen_t len = 64;
	if (getsockopt(fd, SOL_SOCKET, SO_TYPE, &value, &len) != 0) {
		printf("FAIL: getsockopt(SO_TYPE) failed\n");
		return 1;
	}
	check("oversized-buffer", len, sizeof(int));
	if (value != SOCK_STREAM) {
		printf("FAIL: SO_TYPE value %d, expected %d\n", value, SOCK_STREAM);
		gFailures++;
	}

	// exact-size buffer
	len = sizeof(int);
	if (getsockopt(fd, SOL_SOCKET, SO_TYPE, &value, &len) != 0) {
		printf("FAIL: getsockopt(SO_TYPE exact) failed\n");
		return 1;
	}
	check("exact-buffer", len, sizeof(int));

	// truncated buffer: only part of the option fits, so the length must
	// be clamped to what was actually copied
	char tiny[1] = {0};
	len = sizeof(tiny);
	if (getsockopt(fd, SOL_SOCKET, SO_TYPE, tiny, &len) != 0) {
		printf("FAIL: getsockopt(SO_TYPE tiny) failed\n");
		return 1;
	}
	check("truncated-buffer", len, sizeof(tiny));
	if (tiny[0] != (char)(SOCK_STREAM & 0xff)) {
		printf("FAIL: truncated value byte 0x%02x, expected 0x%02x\n",
			(unsigned char)tiny[0], SOCK_STREAM & 0xff);
		gFailures++;
	}

	if (gFailures == 0)
		printf("getsockopt-length-test: PASS\n");
	else
		printf("getsockopt-length-test: FAIL (%d)\n", gFailures);
	return gFailures == 0 ? 0 : 1;
}
