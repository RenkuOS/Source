/*
 * Copyright 2026, RenkuOS contributors.
 * SPDX-License-Identifier: MIT
 */


/*!	Tests that the runtime loader writes no more of an error message to
	stderr than fits into its 1024 byte buffer. The message is caused by
	exec'ing a missing program with a path of almost B_PATH_NAME_LENGTH
	characters, so that it is truncated.

	Exits 0 when stderr holds exactly the first 1023 bytes of the message.
*/


#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include <OS.h>

#include <syscalls.h>


// The size of the buffer the runtime loader formats its messages in.
static const size_t kLoaderBufferSize = 1024;
static const char kLoaderPrefix[] = "runtime_loader";
static const char kMessageStart[] = ": Cannot open file ";
static const size_t kPathLength = 1000;
static const bigtime_t kTimeout = 10000000;
static const int kExecReturned = 10;


/*!	Runs in the forked child: makes \a fd its stderr and execs the missing
	program \a path.
*/
static void
exec_missing_program(int fd, const char* path)
{
	if (dup2(fd, STDERR_FILENO) < 0)
		_exit(kExecReturned + 1);

	// Bypass libroot's checks, so that the kernel starts the exec. It only
	// fails in the new image's runtime loader, which reports it on stderr.
	struct {
		const char*	args[3];
		char		path[kPathLength + 1];
	} flatArgs;
	flatArgs.args[0] = flatArgs.path;
	flatArgs.args[1] = NULL;
	flatArgs.args[2] = NULL;
	strlcpy(flatArgs.path, path, sizeof(flatArgs.path));

	_kern_exec(path, flatArgs.args, sizeof(flatArgs), 1, 0, 022);
	_exit(kExecReturned);
}


/*!	Waits up to kTimeout for \a pid to exit. Returns whether it exited
	normally from the runtime loader's error, after printing why not otherwise.
*/
static bool
wait_for_child(pid_t pid)
{
	int status;
	bigtime_t end = system_time() + kTimeout;
	pid_t result;
	while ((result = waitpid(pid, &status, WNOHANG)) == 0
		&& system_time() < end) {
		snooze(1000);
	}

	if (result == 0) {
		kill(pid, SIGKILL);
		waitpid(pid, &status, 0);
		printf("FAIL: child timed out\n");
		return false;
	}

	if (result != pid || !WIFEXITED(status)
		|| WEXITSTATUS(status) == kExecReturned
		|| WEXITSTATUS(status) == kExecReturned + 1) {
		printf("FAIL: waitpid() = %d, status %#x\n", (int)result, status);
		return false;
	}
	return true;
}


int
main()
{
	// don't let the child inherit buffered output
	setvbuf(stdout, NULL, _IONBF, 0);

	// a missing path of kPathLength characters, in components of 100
	char path[kPathLength + 1];
	strlcpy(path, "/runtime_loader_printf_test", sizeof(path));
	for (size_t i = strlen(path); i < kPathLength; i++)
		path[i] = i % 100 == 0 ? '/' : 'x';
	path[kPathLength] = '\0';

	char filePath[] = "/tmp/runtime_loader_printf_test.XXXXXX";
	int fd = mkstemp(filePath);
	if (fd < 0) {
		printf("FAIL: mkstemp: %s\n", strerror(errno));
		return 1;
	}
	// the file stays open until we close it, and is gone in every case
	unlink(filePath);

	pid_t pid = fork();
	if (pid == 0)
		exec_missing_program(fd, path);
	if (pid < 0) {
		printf("FAIL: fork: %s\n", strerror(errno));
		return 1;
	}
	bool ok = wait_for_child(pid);

	char buffer[2 * kLoaderBufferSize];
	ssize_t length = pread(fd, buffer, sizeof(buffer), 0);
	close(fd);
	if (length < 0) {
		printf("FAIL: pread: %s\n", strerror(errno));
		return 1;
	}

	// The message is "runtime_loader: Cannot open file <path> ...", of which
	// only the first kLoaderBufferSize - 1 bytes fit into the buffer.
	const char* start = (const char*)memmem(buffer, length, kMessageStart,
		strlen(kMessageStart));
	if (start == NULL || strncmp(buffer, kLoaderPrefix,
			strlen(kLoaderPrefix)) != 0) {
		printf("FAIL: no runtime_loader message, read %zd bytes\n", length);
		return 1;
	}

	const size_t expectedLength = kLoaderBufferSize - 1;
	size_t prefixLength = start + strlen(kMessageStart) - buffer;
	if ((size_t)length != expectedLength) {
		printf("FAIL: read %zd bytes, expected %zu\n", length,
			expectedLength);
		ok = false;
	}
	size_t checkLength = min_c((size_t)length, expectedLength) - prefixLength;
	if (memcmp(buffer + prefixLength, path, checkLength) != 0) {
		printf("FAIL: the message does not continue with the path\n");
		ok = false;
	}
	if ((size_t)length > expectedLength) {
		size_t nulls = 0;
		for (ssize_t i = expectedLength; i < length; i++)
			nulls += buffer[i] == '\0';
		printf("FAIL: %zd bytes from beyond the message (%zu NUL bytes)\n",
			length - (ssize_t)expectedLength, nulls);
	}

	printf("%s\n", ok ? "PASS" : "FAIL");
	return ok ? 0 : 1;
}
