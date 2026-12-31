/*
 * Copyright 2026, Renku OS.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */


/*!	Pass 1, 32, 33 and 253 descriptors over AF_UNIX SOCK_STREAM and
	SOCK_DGRAM, check that 254 is rejected, that descriptors in several
	SCM_RIGHTS headers of one message are counted together, and that a
	short receive buffer still reports MSG_CTRUNC.
*/


#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>


#define SCM_MAX_FD_TEST	253

#define REPORT_ERROR(msg, ...) \
	fprintf(stderr, "%s:%d: " msg "\n", __FILE__, __LINE__, ##__VA_ARGS__)


static int sFailures;


static void
fail(const char* msg, ...)
{
	va_list args;
	va_start(args, msg);
	fprintf(stderr, "FAIL: ");
	vfprintf(stderr, msg, args);
	fprintf(stderr, "\n");
	va_end(args);
	sFailures++;
}


static int
raise_fd_limit()
{
	struct rlimit limit;
	if (getrlimit(RLIMIT_NOFILE, &limit) != 0) {
		REPORT_ERROR("getrlimit() failed: %s", strerror(errno));
		return -1;
	}
	if (limit.rlim_cur < 1024) {
		limit.rlim_cur = 1024;
		if (limit.rlim_max < limit.rlim_cur
			&& limit.rlim_max != RLIM_INFINITY) {
			limit.rlim_cur = limit.rlim_max;
		}
		if (setrlimit(RLIMIT_NOFILE, &limit) != 0) {
			REPORT_ERROR("setrlimit() failed: %s", strerror(errno));
			return -1;
		}
	}
	return 0;
}


static int
send_fds(int sock, const int* fds, int count)
{
	char byte = 'x';
	struct iovec iov = { &byte, 1 };
	size_t controlLength = CMSG_SPACE(sizeof(int) * count);
	char* control = (char*)calloc(1, controlLength);
	if (control == NULL)
		return -1;

	struct msghdr msg;
	memset(&msg, 0, sizeof(msg));
	msg.msg_iov = &iov;
	msg.msg_iovlen = 1;
	msg.msg_control = control;
	msg.msg_controllen = controlLength;

	struct cmsghdr* cmsg = CMSG_FIRSTHDR(&msg);
	cmsg->cmsg_level = SOL_SOCKET;
	cmsg->cmsg_type = SCM_RIGHTS;
	cmsg->cmsg_len = CMSG_LEN(sizeof(int) * count);
	memcpy(CMSG_DATA(cmsg), fds, sizeof(int) * count);

	ssize_t sent = sendmsg(sock, &msg, 0);
	int saved = errno;
	free(control);
	errno = saved;
	return sent == 1 ? 0 : -1;
}


static int
receive_fds(int sock, int* fds, int capacity, int* _count, int* _flags,
	size_t controlLength)
{
	char byte = 0;
	struct iovec iov = { &byte, 1 };
	char* control = (char*)calloc(1, controlLength);
	if (control == NULL)
		return -1;

	struct msghdr msg;
	memset(&msg, 0, sizeof(msg));
	msg.msg_iov = &iov;
	msg.msg_iovlen = 1;
	msg.msg_control = control;
	msg.msg_controllen = controlLength;

	ssize_t received = recvmsg(sock, &msg, 0);
	if (received != 1 || byte != 'x') {
		REPORT_ERROR("recvmsg() returned %zd (%s)", received,
			received < 0 ? strerror(errno) : "bad payload");
		free(control);
		return -1;
	}

	int count = 0;
	for (struct cmsghdr* cmsg = CMSG_FIRSTHDR(&msg); cmsg != NULL;
			cmsg = CMSG_NXTHDR(&msg, cmsg)) {
		if (cmsg->cmsg_level != SOL_SOCKET || cmsg->cmsg_type != SCM_RIGHTS)
			continue;
		int n = (cmsg->cmsg_len - CMSG_LEN(0)) / sizeof(int);
		int* got = (int*)CMSG_DATA(cmsg);
		for (int i = 0; i < n && count < capacity; i++)
			fds[count++] = got[i];
		for (int i = capacity; i < n; i++)
			close(got[i]);
	}

	*_count = count;
	*_flags = msg.msg_flags;
	free(control);
	return 0;
}


static int
check_fd_works(int original, int received, int index)
{
	struct stat a, b;
	if (fstat(original, &a) != 0 || fstat(received, &b) != 0) {
		fail("fstat() failed for fd %d: %s", index, strerror(errno));
		return -1;
	}
	if (a.st_dev != b.st_dev || a.st_ino != b.st_ino) {
		fail("received fd %d does not refer to the same file", index);
		return -1;
	}

	char out = (char)('A' + (index % 26));
	if (write(received, &out, 1) != 1) {
		fail("write() to received fd %d failed: %s", index, strerror(errno));
		return -1;
	}
	char in = 0;
	if (read(original, &in, 1) != 1 || in != out) {
		fail("read() from original fd %d failed or mismatched", index);
		return -1;
	}
	return 0;
}


static int
pass_n(int type, int count)
{
	int pair[2];
	if (socketpair(AF_UNIX, type, 0, pair) != 0) {
		fail("socketpair(%d) failed: %s", type, strerror(errno));
		return -1;
	}

	int* pipes = (int*)calloc(count, 2 * sizeof(int));
	int* sendFds = (int*)calloc(count, sizeof(int));
	int* recvFds = (int*)calloc(count, sizeof(int));
	if (pipes == NULL || sendFds == NULL || recvFds == NULL) {
		fail("out of memory");
		free(pipes);
		free(sendFds);
		free(recvFds);
		close(pair[0]);
		close(pair[1]);
		return -1;
	}

	int status = 0;
	for (int i = 0; i < count; i++) {
		if (pipe(pipes + i * 2) != 0) {
			fail("pipe() failed for %d fds: %s", count, strerror(errno));
			status = -1;
			count = i;
			break;
		}
		sendFds[i] = pipes[i * 2 + 1];
	}

	if (status == 0) {
		if (send_fds(pair[0], sendFds, count) != 0) {
			fail("sendmsg() of %d fds on type %d failed: %s", count, type,
				strerror(errno));
			status = -1;
		} else {
			int got = 0;
			int flags = 0;
			size_t controlLength = CMSG_SPACE(sizeof(int) * count);
			if (receive_fds(pair[1], recvFds, count, &got, &flags,
					controlLength) != 0) {
				fail("recvmsg() of %d fds on type %d failed", count, type);
				status = -1;
			} else if (got != count) {
				fail("type %d: received %d fds, expected %d (flags %#x)",
					type, got, count, flags);
				status = -1;
			} else if ((flags & MSG_CTRUNC) != 0) {
				fail("type %d: MSG_CTRUNC set for %d fds with a full buffer",
					type, count);
				status = -1;
			} else {
				for (int i = 0; i < count; i++) {
					if (check_fd_works(pipes[i * 2], recvFds[i], i) != 0)
						status = -1;
				}
			}
			for (int i = 0; i < got; i++)
				close(recvFds[i]);
		}
	}

	for (int i = 0; i < count; i++) {
		close(pipes[i * 2]);
		close(pipes[i * 2 + 1]);
	}
	free(pipes);
	free(sendFds);
	free(recvFds);
	close(pair[0]);
	close(pair[1]);
	return status;
}


static int
send_fds_headers(int sock, const int* fds, int count, int headers)
{
	char byte = 'x';
	struct iovec iov = { &byte, 1 };
	int perHeader = (count + headers - 1) / headers;
	size_t controlLength = headers * CMSG_SPACE(sizeof(int) * perHeader);
	char* control = (char*)calloc(1, controlLength);
	if (control == NULL)
		return -1;

	struct msghdr msg;
	memset(&msg, 0, sizeof(msg));
	msg.msg_iov = &iov;
	msg.msg_iovlen = 1;
	msg.msg_control = control;
	msg.msg_controllen = controlLength;

	struct cmsghdr* cmsg = CMSG_FIRSTHDR(&msg);
	size_t used = 0;
	int sent = 0;
	for (int h = 0; h < headers && cmsg != NULL; h++) {
		int n = count - sent;
		if (n > perHeader)
			n = perHeader;
		cmsg->cmsg_level = SOL_SOCKET;
		cmsg->cmsg_type = SCM_RIGHTS;
		cmsg->cmsg_len = CMSG_LEN(sizeof(int) * n);
		memcpy(CMSG_DATA(cmsg), fds + sent, sizeof(int) * n);
		sent += n;
		used += CMSG_SPACE(sizeof(int) * n);
		cmsg = CMSG_NXTHDR(&msg, cmsg);
	}
	msg.msg_controllen = used;

	ssize_t result = sendmsg(sock, &msg, 0);
	int saved = errno;
	free(control);
	errno = saved;
	return result == 1 ? 0 : -1;
}


static int
check_multi_header(int type, int count, int headers, bool expectSuccess)
{
	int pair[2];
	if (socketpair(AF_UNIX, type, 0, pair) != 0) {
		fail("socketpair(%d) failed: %s", type, strerror(errno));
		return -1;
	}

	int pipes[2];
	if (pipe(pipes) != 0) {
		fail("pipe() failed: %s", strerror(errno));
		close(pair[0]);
		close(pair[1]);
		return -1;
	}
	int* fds = (int*)calloc(count, sizeof(int));
	if (fds == NULL) {
		fail("out of memory");
		close(pipes[0]);
		close(pipes[1]);
		close(pair[0]);
		close(pair[1]);
		return -1;
	}
	for (int i = 0; i < count; i++)
		fds[i] = pipes[1];

	int status = 0;
	int result = send_fds_headers(pair[0], fds, count, headers);
	if (expectSuccess) {
		if (result != 0) {
			fail("type %d: sendmsg() of %d fds in %d headers failed: %s",
				type, count, headers, strerror(errno));
			status = -1;
		} else {
			int* got = (int*)calloc(count, sizeof(int));
			int received = 0;
			int flags = 0;
			if (got == NULL
				|| receive_fds(pair[1], got, count, &received, &flags,
					CMSG_SPACE(sizeof(int) * count)) != 0) {
				fail("type %d: recvmsg() of %d fds in %d headers failed",
					type, count, headers);
				status = -1;
			} else if (received != count) {
				fail("type %d: received %d fds, expected %d from %d headers",
					type, received, count, headers);
				status = -1;
			} else {
				printf("  type %d: %d fds in %d headers: ok\n", type, count,
					headers);
			}
			for (int i = 0; i < received && got != NULL; i++)
				close(got[i]);
			free(got);
		}
	} else if (result == 0) {
		fail("type %d: sendmsg() of %d fds in %d headers succeeded, expected "
			"failure", type, count, headers);
		status = -1;
		int* got = (int*)calloc(count, sizeof(int));
		int received = 0;
		int flags = 0;
		if (got != NULL) {
			receive_fds(pair[1], got, count, &received, &flags,
				CMSG_SPACE(sizeof(int) * count));
			for (int i = 0; i < received; i++)
				close(got[i]);
			free(got);
		}
	} else if (errno != EINVAL) {
		fail("type %d: sendmsg() of %d fds in %d headers failed with %s, "
			"expected EINVAL", type, count, headers, strerror(errno));
		status = -1;
	} else {
		printf("  type %d: %d fds in %d headers rejected with EINVAL\n", type,
			count, headers);
	}

	free(fds);
	close(pipes[0]);
	close(pipes[1]);
	close(pair[0]);
	close(pair[1]);
	return status;
}


static int
check_254(int type)
{
	int pair[2];
	if (socketpair(AF_UNIX, type, 0, pair) != 0) {
		fail("socketpair(%d) failed: %s", type, strerror(errno));
		return -1;
	}

	int fds[254];
	int pipes[2];
	if (pipe(pipes) != 0) {
		fail("pipe() failed: %s", strerror(errno));
		close(pair[0]);
		close(pair[1]);
		return -1;
	}
	for (int i = 0; i < 254; i++)
		fds[i] = pipes[1];

	int status = 0;
	if (send_fds(pair[0], fds, 254) == 0) {
		fail("type %d: sendmsg() of 254 fds succeeded, expected failure",
			type);
		status = -1;
		// drain anything that arrived so the peer is not left hanging
		int got[254];
		int count = 0;
		int flags = 0;
		receive_fds(pair[1], got, 254, &count, &flags,
			CMSG_SPACE(sizeof(int) * 254));
		for (int i = 0; i < count; i++)
			close(got[i]);
	} else if (errno != EINVAL) {
		fail("type %d: sendmsg() of 254 fds failed with %s, expected EINVAL",
			type, strerror(errno));
		status = -1;
	} else {
		printf("  type %d: 254 fds rejected with EINVAL\n", type);
	}

	close(pipes[0]);
	close(pipes[1]);
	close(pair[0]);
	close(pair[1]);
	return status;
}


static int
check_ctrunc(int type)
{
	int pair[2];
	if (socketpair(AF_UNIX, type, 0, pair) != 0) {
		fail("socketpair(%d) failed: %s", type, strerror(errno));
		return -1;
	}

	int pipes[8];
	int sendFds[4];
	for (int i = 0; i < 4; i++) {
		if (pipe(pipes + i * 2) != 0) {
			fail("pipe() failed: %s", strerror(errno));
			close(pair[0]);
			close(pair[1]);
			return -1;
		}
		sendFds[i] = pipes[i * 2 + 1];
	}

	int status = 0;
	if (send_fds(pair[0], sendFds, 4) != 0) {
		fail("sendmsg() of 4 fds failed: %s", strerror(errno));
		status = -1;
	} else {
		int got[4];
		int count = 0;
		int flags = 0;
		if (receive_fds(pair[1], got, 4, &count, &flags,
				CMSG_SPACE(sizeof(int) * 2)) != 0) {
			fail("short-buffer recvmsg() failed");
			status = -1;
		} else {
			if ((flags & MSG_CTRUNC) == 0) {
				fail("type %d: short receive buffer did not set MSG_CTRUNC "
					"(flags %#x, got %d fds)", type, flags, count);
				status = -1;
			}
			if (count != 2) {
				fail("type %d: short receive buffer installed %d fds, "
					"expected 2", type, count);
				status = -1;
			}
			for (int i = 0; i < count; i++)
				close(got[i]);
		}
	}

	for (int i = 0; i < 8; i++)
		close(pipes[i]);
	close(pair[0]);
	close(pair[1]);
	return status;
}


int
main()
{
	if (raise_fd_limit() != 0)
		return 1;

	const int types[] = { SOCK_STREAM, SOCK_DGRAM };
	const char* names[] = { "SOCK_STREAM", "SOCK_DGRAM" };
	const int counts[] = { 1, 32, 33, 253 };

	for (int t = 0; t < 2; t++) {
		printf("%s:\n", names[t]);
		for (int c = 0; c < 4; c++) {
			int before = sFailures;
			pass_n(types[t], counts[c]);
			if (sFailures == before)
				printf("  %d fds: ok\n", counts[c]);
		}
		check_254(types[t]);
		check_multi_header(types[t], 252, 4, true);
		check_multi_header(types[t], 400, 4, false);
		int before = sFailures;
		check_ctrunc(types[t]);
		if (sFailures == before)
			printf("  MSG_CTRUNC with a short buffer: ok\n");
	}

	if (sFailures != 0) {
		printf("unix_scm_rights_max_fd_test: %d failure(s)\n", sFailures);
		return 1;
	}
	printf("unix_scm_rights_max_fd_test: all tests passed\n");
	return 0;
}
