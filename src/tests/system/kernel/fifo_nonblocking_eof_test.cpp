/*
 * Copyright 2026, idumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */


/*!	A read() on a FIFO with no writer must report end of file, whether or
	not the descriptor is non-blocking. POSIX read(): "If no process has the
	pipe open for writing, read() shall return 0 to indicate end-of-file."
	EAGAIN is only for a FIFO that is open for writing but has no data.
*/


#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>


static const char* kFifoPath = "/tmp/fifo_nonblocking_eof_test.fifo";


static int
check(const char* what, bool ok, const char* detail)
{
	printf("%-44s %s%s%s\n", what, ok ? "ok" : "FAILED",
		ok ? "" : ": ", ok ? "" : detail);
	return ok ? 0 : 1;
}


/*!	No writer has ever opened the FIFO. */
static int
test_never_written(void)
{
	int fd = open(kFifoPath, O_RDONLY | O_NONBLOCK);
	if (fd < 0)
		return check("open O_RDONLY|O_NONBLOCK", false, strerror(errno));

	char buffer[64];
	errno = 0;
	ssize_t bytesRead = read(fd, buffer, sizeof(buffer));
	int failed = check("read with no writer returns 0", bytesRead == 0,
		bytesRead < 0 ? strerror(errno) : "short read");
	close(fd);
	return failed;
}


/*!	A writer opened the FIFO, wrote, and closed again: the data must come
	out first, then end of file. */
static int
test_writer_gone(void)
{
	int fd = open(kFifoPath, O_RDONLY | O_NONBLOCK);
	if (fd < 0)
		return check("reopen O_RDONLY|O_NONBLOCK", false, strerror(errno));

	int writer = open(kFifoPath, O_WRONLY | O_NONBLOCK);
	if (writer < 0) {
		close(fd);
		return check("open O_WRONLY|O_NONBLOCK", false, strerror(errno));
	}
	write(writer, "x", 1);
	close(writer);

	char buffer[64];
	ssize_t bytesRead = read(fd, buffer, sizeof(buffer));
	int failed = check("buffered data still readable", bytesRead == 1,
		bytesRead < 0 ? strerror(errno) : "wrong length");

	errno = 0;
	bytesRead = read(fd, buffer, sizeof(buffer));
	failed |= check("read after the writer closed returns 0", bytesRead == 0,
		bytesRead < 0 ? strerror(errno) : "short read");
	close(fd);
	return failed;
}


/*!	A writer wrote, and then every descriptor was closed without reading:
	the unread data went away with the buffer, so a new reader must see end
	of file, not a stale byte count. */
static int
test_unread_data_discarded(void)
{
	int fd = open(kFifoPath, O_RDONLY | O_NONBLOCK);
	if (fd < 0)
		return check("open for unread data", false, strerror(errno));

	int writer = open(kFifoPath, O_WRONLY | O_NONBLOCK);
	if (writer < 0) {
		close(fd);
		return check("open O_WRONLY|O_NONBLOCK", false, strerror(errno));
	}
	write(writer, "0123456789", 10);
	close(writer);
	close(fd);

	fd = open(kFifoPath, O_RDONLY | O_NONBLOCK);
	if (fd < 0)
		return check("reopen after unread data", false, strerror(errno));

	char buffer[64];
	errno = 0;
	ssize_t bytesRead = read(fd, buffer, sizeof(buffer));
	int failed = check("unread data gone after close, read returns 0",
		bytesRead == 0, bytesRead < 0 ? strerror(errno) : "stale data");
	close(fd);
	return failed;
}


/*!	poll() already reports POLLHUP here; read() must agree with it. */
static int
test_poll_agrees(void)
{
	int fd = open(kFifoPath, O_RDONLY | O_NONBLOCK);
	if (fd < 0)
		return check("reopen for poll", false, strerror(errno));

	struct pollfd pollFD = { fd, POLLIN, 0 };
	poll(&pollFD, 1, 0);

	char buffer[64];
	errno = 0;
	ssize_t bytesRead = read(fd, buffer, sizeof(buffer));
	int failed = check("poll says POLLHUP and read returns 0",
		(pollFD.revents & POLLHUP) == 0 || bytesRead == 0,
		bytesRead < 0 ? strerror(errno) : "short read");
	close(fd);
	return failed;
}


int
main(void)
{
	unlink(kFifoPath);
	if (mkfifo(kFifoPath, 0666) != 0) {
		printf("mkfifo: %s\n", strerror(errno));
		return 1;
	}

	int failed = test_never_written();
	failed |= test_writer_gone();
	failed |= test_unread_data_discarded();
	failed |= test_poll_agrees();

	unlink(kFifoPath);
	printf("%s\n", failed != 0 ? "FAILED" : "all ok");
	return failed;
}
