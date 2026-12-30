/*
 * Copyright 2026, RenkuOS contributors.
 * SPDX-License-Identifier: MIT
 */


/*!	Tests team jails. The jail is irreversible, so the jailed checks run in a
	forked child. Exits 0 when every case passes.

	Run as root (as every Haiku application is).
*/


#include <errno.h>
#include <net/if.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sockio.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <OS.h>

#include <vfs_defs.h>
#include <syscalls.h>


static const char* kHostThreadName = "team_jail_test_host";
static sem_id sHostThreadSem = -1;
static int sFailures;


#define CHECK(condition) \
	do { \
		if (!(condition)) { \
			printf("    FAILED: %s (line %d, errno %s)\n", #condition, \
				__LINE__, strerror(errno)); \
			fflush(stdout); \
			sFailures++; \
		} \
	} while (false)


static status_t
host_thread(void*)
{
	acquire_sem(sHostThreadSem);
	return B_OK;
}


static bool
team_is_enumerated(team_id id)
{
	int32 cookie = 0;
	team_info info;

	while (get_next_team_info(&cookie, &info) == B_OK) {
		if (info.team == id)
			return true;
	}

	return false;
}


static void
jailed_checks(team_id hostTeam, thread_id hostThread, int readyFD, int goFD)
{
	team_info info;
	thread_info threadInfo;
	team_usage_info usageInfo;
	struct fd_info fdInfo;
	uint32 fdCookie;
	int32 cookie;
	char byte;

	// Entering a jail is one-way and only possible once.
	CHECK(enter_team_jail() == B_OK);
	CHECK(enter_team_jail() == B_NOT_ALLOWED);

	// The host team, its threads, and its metadata are invisible.
	CHECK(get_team_info(hostTeam, &info) == B_BAD_TEAM_ID);
	CHECK(!team_is_enumerated(hostTeam));
	CHECK(team_is_enumerated(getpid()));

	cookie = 0;
	CHECK(get_next_thread_info(hostTeam, &cookie, &threadInfo) == B_BAD_VALUE);
	CHECK(get_thread_info(hostTeam, &threadInfo) == B_BAD_THREAD_ID);
	CHECK(get_thread_info(hostThread, &threadInfo) == B_BAD_THREAD_ID);
	CHECK(find_thread(kHostThreadName) == B_NAME_NOT_FOUND);
	CHECK(wait_for_thread(hostThread, NULL) == B_BAD_THREAD_ID);
	CHECK(get_team_usage_info(hostTeam, B_TEAM_USAGE_SELF,
		&usageInfo) == B_BAD_TEAM_ID);
	status_t returnCode;
	CHECK(_kern_wait_for_team(hostTeam, &returnCode) == B_BAD_TEAM_ID);

	// The team itself is still visible.
	CHECK(get_team_info(getpid(), &info) == B_OK);
	cookie = 0;
	CHECK(get_next_thread_info(getpid(), &cookie, &threadInfo) == B_OK);

	// Signals cannot cross the jail. Signal 0 only checks permission.
	errno = 0;
	CHECK(kill(hostTeam, 0) == -1);
	CHECK(errno == EPERM);
	errno = 0;
	CHECK(kill(hostTeam, SIGUSR1) == -1);
	CHECK(errno == EPERM);

	// Process group signals skip host teams and still reach the jailed team.
	sigset_t waitSet;
	sigemptyset(&waitSet);
	sigaddset(&waitSet, SIGUSR1);
	CHECK(sigprocmask(SIG_BLOCK, &waitSet, NULL) == 0);
	CHECK(killpg(getpgrp(), SIGUSR1) == 0);
	int receivedSignal = 0;
	CHECK(sigwait(&waitSet, &receivedSignal) == 0);
	CHECK(receivedSignal == SIGUSR1);

	// Areas cannot be transferred to teams outside the jail.
	void* areaAddress = NULL;
	area_id area = create_area("jail transfer test", &areaAddress,
		B_ANY_ADDRESS, B_PAGE_SIZE, B_NO_LOCK,
		B_READ_AREA | B_WRITE_AREA);
	CHECK(area >= B_OK);
	if (area >= B_OK) {
		void* transferAddress = areaAddress;
		CHECK(_kern_transfer_area(area, &transferAddress, B_ANY_ADDRESS,
			hostTeam) == B_BAD_TEAM_ID);
		delete_area(area);
	}

	// Another team's file descriptor table is not accessible.
	fdCookie = 0;
	CHECK(_kern_get_next_fd_info(hostTeam, &fdCookie, &fdInfo,
		sizeof(fdInfo)) == B_BAD_TEAM_ID);
	fdCookie = 0;
	CHECK(_kern_get_next_fd_info(getpid(), &fdCookie, &fdInfo,
		sizeof(fdInfo)) == B_OK);

	// Host-wide operations are denied before their arguments are inspected.
	CHECK(_kern_mount(NULL, NULL, NULL, 0, NULL, 0) == B_NOT_ALLOWED);
	CHECK(_kern_unmount(NULL, 0) == B_NOT_ALLOWED);
	CHECK(_kern_change_root(NULL) == B_NOT_ALLOWED);
	CHECK(_kern_shutdown(false) == B_NOT_ALLOWED);
	CHECK(_kern_kernel_debugger(NULL) == B_NOT_ALLOWED);
	CHECK(_kern_set_clock(CLOCK_REALTIME, 0) == B_NOT_ALLOWED);

	// Disk device manager syscalls are unavailable in a jail.
	CHECK(_kern_get_next_disk_device_id(NULL, NULL) == B_NOT_ALLOWED);
	CHECK(_kern_initialize_partition(0, NULL, NULL, NULL, NULL)
		== B_NOT_ALLOWED);
	CHECK(_kern_delete_child_partition(0, NULL, 0, 0) == B_NOT_ALLOWED);

	// Filesystem-wide modifications are unavailable in a jail.
	CHECK(_kern_write_fs_info(-1, NULL, 0) == B_NOT_ALLOWED);
	CHECK(_kern_create_index(-1, NULL, 0, 0) == B_NOT_ALLOWED);
	CHECK(_kern_remove_index(-1, NULL) == B_NOT_ALLOWED);

	// Network configuration changes are unavailable in a jail.
	int socketFD = _kern_socket(AF_INET, SOCK_DGRAM, 0);
	CHECK(socketFD >= 0);
	if (socketFD >= 0) {
		struct ifreq request = {};
		CHECK(_kern_ioctl(socketFD, SIOCSIFFLAGS, &request,
			sizeof(request)) == B_NOT_ALLOWED);
		CHECK(_kern_ioctl(socketFD, SIOCADDRT, &request,
			sizeof(request)) == B_NOT_ALLOWED);
		close(socketFD);
	}

	// The CPU-time clocks of host teams and threads are not accessible.
	clockid_t hostTeamClock = (clockid_t)hostTeam;
	clockid_t hostThreadClock
		= (clockid_t)((uint32)hostThread | 0x80000000u);
	CHECK(_kern_set_clock(hostTeamClock, 0) == B_BAD_VALUE);
	CHECK(_kern_set_clock(hostThreadClock, 0) == B_BAD_VALUE);

	// Tell the host we are jailed and wait until it finished its checks.
	byte = 'r';
	if (write(readyFD, &byte, 1) != 1 || read(goFD, &byte, 1) != 1)
		_exit(1);

	// A team created in the jail inherits it.
	pid_t grandchild = fork();
	if (grandchild == 0) {
		CHECK(enter_team_jail() == B_NOT_ALLOWED);
		CHECK(get_team_info(getppid(), &info) == B_OK);
		CHECK(get_team_info(hostTeam, &info) == B_BAD_TEAM_ID);
		_exit(sFailures != 0 ? 1 : 0);
	}

	CHECK(grandchild > 0);
	if (grandchild > 0) {
		CHECK(get_team_info(grandchild, &info) == B_OK);

		int status;
		CHECK(waitpid(grandchild, &status, 0) == grandchild);
		CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
	}

	_exit(sFailures != 0 ? 1 : 0);
}


int
main()
{
	printf("team_jail_test: run as root\n");

	if (geteuid() != 0) {
		printf("team_jail_test: must run as root\n");
		return 1;
	}

	sHostThreadSem = create_sem(0, "team jail test host thread");
	if (sHostThreadSem < B_OK) {
		printf("team_jail_test: cannot create semaphore: %s\n",
			strerror(sHostThreadSem));
		return 1;
	}

	thread_id hostThread = spawn_thread(host_thread, kHostThreadName,
		B_NORMAL_PRIORITY, NULL);
	if (hostThread < B_OK) {
		printf("team_jail_test: cannot spawn thread: %s\n",
			strerror(hostThread));
		delete_sem(sHostThreadSem);
		return 1;
	}
	resume_thread(hostThread);

	int readyPipe[2];
	int goPipe[2];
	if (pipe(readyPipe) != 0 || pipe(goPipe) != 0) {
		printf("team_jail_test: cannot create pipes: %s\n", strerror(errno));
		delete_sem(sHostThreadSem);
		return 1;
	}

	team_id hostTeam = getpid();
	fflush(stdout);
	pid_t child = fork();
	if (child == 0) {
		close(readyPipe[0]);
		close(goPipe[1]);
		jailed_checks(hostTeam, hostThread, readyPipe[1], goPipe[0]);
		_exit(1);
	}

	close(readyPipe[1]);
	close(goPipe[0]);

	if (child < 0) {
		printf("team_jail_test: cannot fork: %s\n", strerror(errno));
		delete_sem(sHostThreadSem);
		return 1;
	}

	bool childReady = false;
	char byte;
	if (read(readyPipe[0], &byte, 1) != 1) {
		printf("team_jail_test: child did not enter the jail\n");
		sFailures++;
	} else {
		childReady = true;

		// The host still sees and can signal the jailed team.
		team_info info;
		thread_info threadInfo;
		CHECK(get_team_info(child, &info) == B_OK);
		CHECK(team_is_enumerated(child));
		CHECK(get_thread_info(child, &threadInfo) == B_OK);
		CHECK(kill(child, 0) == 0);
	}

	if (childReady) {
		byte = 'g';
		write(goPipe[1], &byte, 1);
	}
	close(goPipe[1]);
	close(readyPipe[0]);

	int status;
	if (waitpid(child, &status, 0) != child) {
		printf("team_jail_test: cannot wait for child: %s\n",
			strerror(errno));
		sFailures++;
	} else if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
		sFailures++;
	}

	release_sem(sHostThreadSem);
	wait_for_thread(hostThread, NULL);
	delete_sem(sHostThreadSem);

	printf("team_jail_test: %s\n", sFailures == 0 ? "passed" : "FAILED");
	return sFailures == 0 ? 0 : 1;
}
