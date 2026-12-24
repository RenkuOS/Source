/*
 * Copyright 2026, Alan Shearer, sakison@gmail.com.
 * SPDX-License-Identifier: MIT
 */


/*!	termios basics on a pty pair: tcdrain() succeeds on both ends and leaves
	the pair working, and the default VSTART/VSTOP characters are ^Q/^S.
*/


#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>


static int sFailed;


static void
check(bool ok, const char* what, const char* detail = "")
{
	printf("%s %s%s%s\n", ok ? "PASS" : "FAIL", what, detail[0] ? ": " : "",
		detail);
	if (!ok)
		sFailed++;
}


static bool
transfer(int from, int to)
{
	if (write(from, "ab\n", 3) != 3)
		return false;
	char buffer[16];
	ssize_t got = read(to, buffer, sizeof(buffer));
	return got > 0 && buffer[0] == 'a';
}


/*!	Whether anything can be read from \a fd right now. */
static bool
has_data(int fd)
{
	int flags = fcntl(fd, F_GETFL);
	fcntl(fd, F_SETFL, flags | O_NONBLOCK);
	char buffer[64];
	ssize_t got = read(fd, buffer, sizeof(buffer));
	fcntl(fd, F_SETFL, flags);
	return got > 0;
}


int
main()
{
	int leader = posix_openpt(O_RDWR | O_NOCTTY);
	char name[64];
	if (leader < 0 || grantpt(leader) != 0 || unlockpt(leader) != 0
		|| ptsname_r(leader, name, sizeof(name)) != 0) {
		printf("FAIL opening a pty: %s\n", strerror(errno));
		return 1;
	}
	int follower = open(name, O_RDWR | O_NOCTTY);
	if (follower < 0) {
		printf("FAIL open %s: %s\n", name, strerror(errno));
		return 1;
	}

	char detail[128];
	int result = tcdrain(follower);
	snprintf(detail, sizeof(detail), "returned %d (%s)", result,
		result == 0 ? "ok" : strerror(errno));
	check(result == 0, "tcdrain() on the follower", detail);

	result = tcdrain(leader);
	snprintf(detail, sizeof(detail), "returned %d (%s)", result,
		result == 0 ? "ok" : strerror(errno));
	check(result == 0, "tcdrain() on the leader", detail);

	check(transfer(follower, leader), "follower to leader after tcdrain()");
	check(transfer(leader, follower), "leader to follower after tcdrain()");

	struct termios attributes;
	if (tcgetattr(follower, &attributes) != 0) {
		check(false, "tcgetattr()", strerror(errno));
	} else {
		snprintf(detail, sizeof(detail), "VSTART %#x, VSTOP %#x",
			attributes.c_cc[VSTART], attributes.c_cc[VSTOP]);
		check(attributes.c_cc[VSTART] == 0x11 && attributes.c_cc[VSTOP] == 0x13,
			"default VSTART ^Q, VSTOP ^S", detail);
	}

	// tcflush(): queued data is discarded, and the call succeeds even though
	// the pty driver has no buffers of its own to flush.
	write(leader, "zz\n", 3);
	result = tcflush(follower, TCIFLUSH);
	bool queued = has_data(follower);
	snprintf(detail, sizeof(detail), "returned %d (%s), then %s", result,
		result == 0 ? "ok" : strerror(errno),
		queued ? "data still queued" : "nothing queued");
	check(result == 0 && !queued,
		"tcflush(TCIFLUSH) on the follower", detail);

	tcflush(leader, TCIFLUSH);
		// discard the echo of everything written to the follower so far
	write(follower, "yy\n", 3);
	result = tcflush(follower, TCOFLUSH);
	queued = has_data(leader);
	snprintf(detail, sizeof(detail), "returned %d (%s), then %s", result,
		result == 0 ? "ok" : strerror(errno),
		queued ? "data still queued" : "nothing queued");
	check(result == 0 && !queued,
		"tcflush(TCOFLUSH) on the follower", detail);

	result = tcflush(follower, 0);
	snprintf(detail, sizeof(detail), "returned %d (%s)", result,
		result == 0 ? "ok" : strerror(errno));
	check(result == -1 && errno == EINVAL,
		"tcflush() with an invalid queue selector fails with EINVAL", detail);

	check(transfer(follower, leader), "follower to leader after tcflush()");

	// A pty has no line to send a break on; just report what happens.
	result = tcsendbreak(follower, 0);
	printf("INFO tcsendbreak() on the follower returned %d (%s)\n", result,
		result == 0 ? "ok" : strerror(errno));

	close(follower);
	close(leader);
	printf("%d failed\n", sFailed);
	return sFailed != 0;
}
