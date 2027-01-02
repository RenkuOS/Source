/*
 * Copyright 2026-2027, RenkuOS contributors.
 * SPDX-License-Identifier: MIT
 */


/*!	Tests _user_set_port_owner() authorization, jail visibility, and
	synchronous BMessage reply-port reclaim as a non-root user.
	Exits 0 on pass.
*/


#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include <Message.h>
#include <Messenger.h>
#include <OS.h>

#include <MessengerPrivate.h>
#include <syscalls.h>


static int sFailures = 0;

#define CHECK(condition) \
	do { \
		if (!(condition)) { \
			fprintf(stderr, "FAIL %s:%d: %s (errno=%d)\n", __FILE__, __LINE__, \
				#condition, errno); \
			sFailures++; \
		} \
	} while (false)


static int32
count_team_ports(team_id team)
{
	int32 cookie = 0;
	int32 count = 0;
	port_info info;
	while (get_next_port_info(team, &cookie, &info) == B_OK)
		count++;
	return count;
}


static void
run_server(int readyWriteFD, int stopReadFD)
{
	if (setgid(1000) != 0 || setuid(1000) != 0)
		_exit(10);

	port_id serverPort = create_port(64, "port_owner_test_srv");
	if (serverPort < 0)
		_exit(11);

	team_id myTeam = getpid();
	if (write(readyWriteFD, &myTeam, sizeof(myTeam)) != sizeof(myTeam)
		|| write(readyWriteFD, &serverPort, sizeof(serverPort))
			!= sizeof(serverPort)) {
		_exit(12);
	}
	close(readyWriteFD);

	char buffer[4096];
	for (;;) {
		int32 code = 0;
		ssize_t bytesRead = read_port_etc(serverPort, &code, buffer,
			sizeof(buffer), B_RELATIVE_TIMEOUT, 10000000);
		if (bytesRead == B_TIMED_OUT) {
			char dummy;
			if (read(stopReadFD, &dummy, 1) >= 0)
				break;
			continue;
		}
		if (bytesRead < 0)
			break;
		if (code == 'QUIT')
			break;

		BMessage request;
		if (request.Unflatten(buffer) == B_OK) {
			BMessage reply('PONG');
			reply.AddInt32("ok", 1);
			request.SendReply(&reply);
		}
	}

	delete_port(serverPort);
	_exit(0);
}


static void
run_nonroot_client_checks(team_id serverTeam, port_id serverPort,
	team_id parentTeam)
{
	CHECK(setgid(1000) == 0);
	CHECK(setuid(1000) == 0);

	team_id clientTeam = getpid();
	BMessenger target;
	BMessenger::Private(target).SetTo(serverTeam, serverPort,
		B_PREFERRED_TOKEN);

	// Warm up libbe's cached reply port once before sampling baseline counts.
	BMessage warmup('PING');
	BMessage warmupReply;
	CHECK(target.SendMessage(&warmup, &warmupReply, 5000000, 5000000) == B_OK);
	CHECK(warmupReply.what == 'PONG');

	int32 serverPortsBefore = count_team_ports(serverTeam);
	int32 clientPortsBefore = count_team_ports(clientTeam);

	for (int i = 0; i < 64; i++) {
		BMessage req('PING');
		BMessage rep;
		status_t status = target.SendMessage(&req, &rep, 5000000, 5000000);
		if (status != B_OK || rep.what != 'PONG') {
			fprintf(stderr, "FAIL iter %d: status=%s\n", i, strerror(status));
			sFailures++;
			break;
		}
	}

	int32 serverPortsAfter = count_team_ports(serverTeam);
	int32 clientPortsAfter = count_team_ports(clientTeam);
	CHECK(serverPortsAfter == serverPortsBefore);
	CHECK(clientPortsAfter == clientPortsBefore);

	// Unprivileged team cannot steal serverPort or move ports to kernel team.
	CHECK(set_port_owner(serverPort, clientTeam) == B_NOT_ALLOWED);

	// Returning a transferred port to its previous_owner must clear
	// previous_owner so the returning team cannot reclaim it later.
	{
		int peerCmdPipe[2];
		int peerResPipe[2];
		CHECK(pipe(peerCmdPipe) == 0);
		CHECK(pipe(peerResPipe) == 0);

		pid_t peerPid = fork();
		CHECK(peerPid >= 0);
		if (peerPid == 0) {
			close(peerCmdPipe[1]);
			close(peerResPipe[0]);
			port_id transferredPort = -1;
			if (read(peerCmdPipe[0], &transferredPort, sizeof(transferredPort))
					== sizeof(transferredPort)) {
				team_id peerTeam = getpid();
				status_t returnStatus
					= set_port_owner(transferredPort, clientTeam);
				status_t stealStatus
					= set_port_owner(transferredPort, peerTeam);
				status_t results[2] = { returnStatus, stealStatus };
				ssize_t w = write(peerResPipe[1], results, sizeof(results));
				(void)w;
			}
			close(peerCmdPipe[0]);
			close(peerResPipe[1]);
			_exit(0);
		}
		close(peerCmdPipe[0]);
		close(peerResPipe[1]);

		port_id returnTestPort = create_port(4, "port_owner_return_clear");
		CHECK(returnTestPort >= 0);
		if (returnTestPort >= 0) {
			CHECK(set_port_owner(returnTestPort, peerPid) == B_OK);
			CHECK(write(peerCmdPipe[1], &returnTestPort,
				sizeof(returnTestPort)) == sizeof(returnTestPort));

			status_t results[2] = { B_ERROR, B_OK };
			CHECK(read(peerResPipe[0], results, sizeof(results))
				== sizeof(results));
			CHECK(results[0] == B_OK);
			CHECK(results[1] == B_NOT_ALLOWED);
			delete_port(returnTestPort);
		}
		close(peerCmdPipe[1]);
		close(peerResPipe[0]);

		int peerStatus = 0;
		CHECK(waitpid(peerPid, &peerStatus, 0) == peerPid);
	}

	port_id ownPort = create_port(4, "port_owner_reclaim");
	CHECK(ownPort >= 0);
	if (ownPort >= 0) {
		CHECK(set_port_owner(ownPort, B_SYSTEM_TEAM) == B_NOT_ALLOWED);
		CHECK(set_port_owner(ownPort, serverTeam) == B_OK);
		// Cannot reassign server-owned port to a third team.
		CHECK(set_port_owner(ownPort, parentTeam) == B_NOT_ALLOWED);
		// Can reclaim our own previously transferred reply port.
		CHECK(set_port_owner(ownPort, clientTeam) == B_OK);
		// Calling set_port_owner to self again clears previous_owner cleanly.
		CHECK(set_port_owner(ownPort, clientTeam) == B_OK);
		delete_port(ownPort);
	}

	// Tell server to exit cleanly.
	write_port(serverPort, 'QUIT', NULL, 0);
}


static void
run_jail_checks(team_id outsideTeam)
{
	CHECK(_kern_enter_team_jail() == B_OK);
	port_id jailedPort = create_port(4, "jailed_port");
	CHECK(jailedPort >= 0);
	if (jailedPort >= 0) {
		// Outside-jail teams are invisible across the jail boundary.
		CHECK(set_port_owner(jailedPort, outsideTeam) == B_BAD_TEAM_ID);
		CHECK(set_port_owner(jailedPort, getpid()) == B_OK);
		delete_port(jailedPort);
	}
}


int
main()
{
	int readyPipe[2];
	int stopPipe[2];
	CHECK(pipe(readyPipe) == 0);
	CHECK(pipe(stopPipe) == 0);

	pid_t serverPid = fork();
	CHECK(serverPid >= 0);
	if (serverPid == 0) {
		close(readyPipe[0]);
		close(stopPipe[1]);
		run_server(readyPipe[1], stopPipe[0]);
	}
	close(readyPipe[1]);
	close(stopPipe[0]);

	team_id serverTeam = -1;
	port_id serverPort = -1;
	CHECK(read(readyPipe[0], &serverTeam, sizeof(serverTeam))
		== sizeof(serverTeam));
	CHECK(read(readyPipe[0], &serverPort, sizeof(serverPort))
		== sizeof(serverPort));
	close(readyPipe[0]);

	pid_t clientPid = fork();
	CHECK(clientPid >= 0);
	if (clientPid == 0) {
		sFailures = 0;
		run_nonroot_client_checks(serverTeam, serverPort, getppid());
		_exit(sFailures == 0 ? 0 : 1);
	}

	int status = 0;
	CHECK(waitpid(clientPid, &status, 0) == clientPid);
	CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);

	close(stopPipe[1]);
	int srvStatus = 0;
	CHECK(waitpid(serverPid, &srvStatus, 0) == serverPid);
	CHECK(WIFEXITED(srvStatus) && WEXITSTATUS(srvStatus) == 0);

	pid_t jailPid = fork();
	CHECK(jailPid >= 0);
	if (jailPid == 0) {
		sFailures = 0;
		run_jail_checks(getppid());
		_exit(sFailures == 0 ? 0 : 2);
	}
	int jailStatus = 0;
	CHECK(waitpid(jailPid, &jailStatus, 0) == jailPid);
	CHECK(WIFEXITED(jailStatus) && WEXITSTATUS(jailStatus) == 0);

	if (sFailures != 0)
		return 1;

	printf("PASS: port_owner_test\n");
	return 0;
}
