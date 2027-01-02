/*
 * Copyright 2026, The RenkuOS authors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	Checks that a team still gets a copy of its memory on fork() after a
	debugger has looked at it with B_DEBUG_MESSAGE_CLONE_AREA, and that the
	debugger continues to see the memory of the debugged team.
*/


#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include <OS.h>
#include <debugger.h>


static int sFailures = 0;


static void
check(bool ok, const char* what)
{
	printf("  %s: %s\n", what, ok ? "ok" : "FAILED");
	fflush(stdout);
	if (!ok)
		sFailures++;
}


static const int kTimeout = 5000;


static bool
wait_for_byte(int fd)
{
	pollfd event = { fd, POLLIN, 0 };
	char byte;
	return poll(&event, 1, kTimeout) == 1 && read(fd, &byte, 1) == 1;
}


/*!	Waits for the team to exit by itself. If it shares its memory with its
	child, it may also stop in the debugger.
*/
static bool
exits_without_error(pid_t team)
{
	int status = -1;
	for (int i = 0; i < kTimeout / 10; i++) {
		if (waitpid(team, &status, WNOHANG) == team)
			return WIFEXITED(status) && WEXITSTATUS(status) == 0;
		snooze(10000);
	}

	kill_team(team);
	return false;
}


/*!	The debugged team. Returns whether its memory was left alone by its child.
*/
static bool
debugged_team(volatile int32* value, int go, int done)
{
	wait_for_byte(go);

	pid_t child = fork();
	if (child == 0) {
		bool sawParentsValue = *value == 1;
		*value = 2;
		_exit(sawParentsValue ? 0 : 1);
	}
	bool ok = exits_without_error(child) && *value == 1;

	*value = 3;
	write(done, "", 1);
	wait_for_byte(go);
	return ok;
}


int
main()
{
	void* address;
	area_id area = create_area("memory", &address, B_ANY_ADDRESS, B_PAGE_SIZE,
		B_NO_LOCK, B_READ_AREA | B_WRITE_AREA);
	volatile int32* value = (volatile int32*)address;
	int go[2];
	int done[2];
	if (area < 0 || pipe(go) != 0 || pipe(done) != 0) {
		printf("setting up failed\n");
		return 1;
	}
	*value = 1;

	pid_t team = fork();
	if (team == 0)
		_exit(debugged_team(value, go[0], done[1]) ? 0 : 1);

	port_id debuggerPort = create_port(10, "debugger");
	port_id replyPort = create_port(1, "debugger reply");
	port_id nubPort = install_team_debugger(team, debuggerPort);
	check(nubPort >= 0, "install the debugger");

	debug_nub_clone_area message;
	message.reply_port = replyPort;
	message.address = (const void*)value;
	debug_nub_clone_area_reply reply;
	reply.area = B_ERROR;
	int32 code;
	if (nubPort >= 0 && write_port(nubPort, B_DEBUG_MESSAGE_CLONE_AREA,
			&message, sizeof(message)) == B_OK) {
		read_port_etc(replyPort, &code, &reply, sizeof(reply),
			B_RELATIVE_TIMEOUT, 5000000);
	}
	check(reply.area >= 0, "clone the area");
	volatile int32* clone
		= reply.area >= 0 ? (volatile int32*)reply.address : NULL;
	check(clone != NULL && *clone == 1, "the clone shows the memory");

	write(go[1], "", 1);
	check(wait_for_byte(done[0]) && clone != NULL && *clone == 3,
		"the clone shows what the team wrote after fork()");
	write(go[1], "", 1);

	check(exits_without_error(team), "fork() copies the memory");

	printf(sFailures == 0 ? "All tests passed.\n" : "%d checks FAILED.\n",
		sFailures);
	return sFailures == 0 ? 0 : 1;
}
