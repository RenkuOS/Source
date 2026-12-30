/*
 * Copyright 2026, Alan Shearer, sakison@gmail.com.
 * SPDX-License-Identifier: MIT
 */


/*!	Opening a pty follower without O_NOCTTY must succeed for a process that
	is not a session leader; the tty just must not become its controlling
	tty. A session leader opening it acquires it as its controlling tty.
*/


#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>


static int
open_leader(char* followerName, size_t size)
{
	int leader = posix_openpt(O_RDWR | O_NOCTTY);
	if (leader < 0)
		return -1;
	if (grantpt(leader) != 0 || unlockpt(leader) != 0
		|| ptsname_r(leader, followerName, size) != 0) {
		close(leader);
		return -1;
	}
	return leader;
}


/*!	Runs in a child: 0 = pass. */
static int
check_open(bool sessionLeader, int flags, bool expectControlling)
{
	if (sessionLeader && setsid() < 0) {
		printf("  setsid failed: %s\n", strerror(errno));
		return 1;
	}

	char name[64];
	int leader = open_leader(name, sizeof(name));
	if (leader < 0) {
		printf("  opening the leader failed: %s\n", strerror(errno));
		return 1;
	}

	int follower = open(name, O_RDWR | flags);
	if (follower < 0) {
		printf("  open %s failed: %s\n", name, strerror(errno));
		return 1;
	}

	// the pair works
	if (write(follower, "x", 1) != 1) {
		printf("  write to the follower failed: %s\n", strerror(errno));
		return 1;
	}
	char c = 0;
	if (read(leader, &c, 1) != 1 || c != 'x') {
		printf("  read from the leader failed: %s\n", strerror(errno));
		return 1;
	}

	pid_t ttySession = tcgetsid(follower);
	bool controlling = ttySession >= 0 && ttySession == getsid(0);
	if (controlling != expectControlling) {
		printf("  controlling tty: %s, expected %s (tcgetsid %d, session %d)\n",
			controlling ? "yes" : "no", expectControlling ? "yes" : "no",
			(int)ttySession, (int)getsid(0));
		return 1;
	}

	// a second open by the same process works as well
	int again = open(name, O_RDWR | flags);
	if (again < 0) {
		printf("  second open failed: %s\n", strerror(errno));
		return 1;
	}

	close(again);
	close(follower);
	close(leader);
	return 0;
}


static bool
run(const char* name, bool sessionLeader, int flags, bool expectControlling)
{
	fflush(stdout);
	pid_t child = fork();
	if (child < 0)
		return false;
	if (child == 0)
		_exit(check_open(sessionLeader, flags, expectControlling));

	int status;
	bool ok = waitpid(child, &status, 0) == child && WIFEXITED(status)
		&& WEXITSTATUS(status) == 0;
	printf("%s %s\n", ok ? "PASS" : "FAIL", name);
	return ok;
}


/*!	Opens leaders until none is left: that must fail with ENOSPC (as on
	Linux), not with an error that says /dev/ptmx does not exist; after
	closing them, opening one works again.
*/
static bool
check_exhaustion()
{
	int leaders[1024];
	int count = 0;
	int error = 0;
	while (count < 1024) {
		int fd = posix_openpt(O_RDWR | O_NOCTTY);
		if (fd < 0) {
			error = errno;
			break;
		}
		leaders[count++] = fd;
	}
	for (int i = 0; i < count; i++)
		close(leaders[i]);

	int again = posix_openpt(O_RDWR | O_NOCTTY);
	if (again >= 0)
		close(again);

	bool ok = error == ENOSPC && again >= 0;
	printf("%s all ptys in use: %d opened, then %s; after closing them, "
		"open %s\n", ok ? "PASS" : "FAIL", count,
		error != 0 ? strerror(error) : "no failure",
		again >= 0 ? "works" : "fails");
	return ok;
}


int
main()
{
	int failed = 0;
	failed += !run("not a session leader, without O_NOCTTY: opens, "
		"not controlling", false, 0, false);
	failed += !run("not a session leader, O_NOCTTY: opens, not controlling",
		false, O_NOCTTY, false);
	failed += !run("session leader, without O_NOCTTY: opens, controlling",
		true, 0, true);
	failed += !run("session leader, O_NOCTTY: opens, not controlling", true,
		O_NOCTTY, false);
	failed += !check_exhaustion();

	printf("%d failed\n", failed);
	return failed != 0;
}
