/*
 * Copyright 2026, The RenkuOS authors.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */


/*!	Several threads add descriptors to an event queue and wait for events, while
	the sockets behind the descriptors are replaced or one-shot events are
	delivered. The kernel used to free events another thread was still working
	with, which ended in a panic within seconds.
*/


#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include <OS.h>

#include <event_queue_defs.h>
#include <syscalls.h>


static const int kThreadPairs = 3;

static int sQueue;
static int sSockets[2];
static bool sReplaceSockets;
static int32 sStop;
static int32 sAdded;
static int32 sDelivered;


static void*
wait_for_events(void*)
{
	while (atomic_get(&sStop) == 0) {
		event_wait_info infos[16];
		ssize_t count = _kern_event_queue_wait(sQueue, infos, 16,
			B_RELATIVE_TIMEOUT, 100000);
		if (count > 0)
			atomic_add(&sDelivered, count);
	}
	return NULL;
}


static void*
add_events(void*)
{
	while (atomic_get(&sStop) == 0) {
		for (int i = 0; i < 2; i++) {
			event_wait_info info;
			info.object = sSockets[i];
			info.type = B_OBJECT_TYPE_FD;
			info.events = B_EVENT_READ | B_EVENT_WRITE;
			info.user_data = NULL;
			if (!sReplaceSockets)
				info.events |= B_EVENT_ONE_SHOT;
			else if (i == 1)
				info.events |= B_EVENT_LEVEL_TRIGGERED;

			// may fail, as the sockets are replaced
			if (_kern_event_queue_select(sQueue, &info, 1) == B_OK)
				atomic_add(&sAdded, 1);

			if (sReplaceSockets && (rand() & 3) == 0) {
				info.events = 0;
				_kern_event_queue_select(sQueue, &info, 1);
			}
		}
	}
	return NULL;
}


/*!	Descriptors from opendir() cannot be selected. The kernel sends their events
	and fails, which must not leave an event behind.
*/
static bool
test_failing_select()
{
	int queue = _kern_event_queue_create(O_CLOEXEC);
	DIR* directory = opendir("/boot");
	if (queue < 0 || directory == NULL) {
		fprintf(stderr, "setup failed: %s\n", strerror(errno));
		return false;
	}

	event_wait_info info;
	bool ok = true;

	for (int i = 0; i < 1000; i++) {
		info.object = dirfd(directory);
		info.type = B_OBJECT_TYPE_FD;
		info.events = B_EVENT_READ;
		info.user_data = NULL;
		ok &= _kern_event_queue_select(queue, &info, 1) != B_OK;
	}

	ssize_t count = _kern_event_queue_wait(queue, &info, 1, B_RELATIVE_TIMEOUT,
		10000);
	ok &= count <= 0;
	closedir(directory);
	close(queue);

	printf("failing select: %s\n", ok ? "ok" : "FAILED");
	return ok;
}


static bool
test_race(bool replaceSockets, bigtime_t duration)
{
	sReplaceSockets = replaceSockets;
	sStop = sAdded = sDelivered = 0;
	sQueue = _kern_event_queue_create(O_CLOEXEC);
	if (sQueue < 0 || socketpair(AF_UNIX, SOCK_STREAM, 0, sSockets) != 0) {
		fprintf(stderr, "setup failed: %s\n", strerror(errno));
		return false;
	}

	pthread_t threads[2 * kThreadPairs];
	for (int i = 0; i < kThreadPairs; i++) {
		if (pthread_create(&threads[2 * i], NULL, wait_for_events, NULL) != 0
			|| pthread_create(&threads[2 * i + 1], NULL, add_events, NULL)
				!= 0) {
			fprintf(stderr, "creating threads failed\n");
			exit(1);
		}
	}

	bigtime_t end = system_time() + duration;
	while (system_time() < end) {
		int sockets[2];
		if (!replaceSockets)
			snooze(1000);
		else if (socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0) {
			for (int i = 0; i < 2; i++) {
				dup2(sockets[i], sSockets[i]);
				close(sockets[i]);
			}
		}
	}

	atomic_set(&sStop, 1);
	for (int i = 0; i < 2 * kThreadPairs; i++)
		pthread_join(threads[i], NULL);
	close(sQueue);
	close(sSockets[0]);
	close(sSockets[1]);

	bool ok = sAdded > 0 && sDelivered > 0;
	printf("%s: %s, %d added, %d delivered\n",
		replaceSockets ? "replaced sockets" : "one-shot events",
		ok ? "ok" : "FAILED", (int)sAdded, (int)sDelivered);
	return ok;
}


int
main(int argc, char** argv)
{
	bigtime_t duration = (argc > 1 ? atoi(argv[1]) : 10) * 1000000LL;

	bool ok = test_failing_select();
	ok &= test_race(true, duration);
	ok &= test_race(false, duration);
	return ok ? 0 : 1;
}
