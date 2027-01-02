/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	Tests the lifetime of the time source objects of libmedia. A team has one
	object per time source, which all its users share and count references to.

	"share": many threads get the object of a time source and release it, so
	that its reference count drops to 0 all the time while other threads ask
	for it. An object whose deletion has begun must not be handed out: that
	shows as a crash, or as an object with the wrong ID or without a time.

	"switch": one thread switches the time source of a node in this team,
	while others call the node's TimeSource(). That must never return NULL,
	and no reference may be left over: once the node is gone, so must be the
	clone of the time source's area that the object owns. The threads do not
	use the object they get, as TimeSource() does not acquire a reference
	for its caller.

	Usage: TimeSourceObjectTest share|switch [threads [seconds]]
	Needs the media services running. Exits with 0 on success.
*/


#include <Application.h>
#include <MediaEventLooper.h>
#include <MediaRoster.h>
#include <OS.h>
#include <TimeSource.h>

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>


class TestNode : public BMediaEventLooper {
public:
	TestNode()
		:
		BMediaNode("time source test node"),
		BMediaEventLooper()
	{
	}

	virtual ~TestNode()
	{
		Quit();
	}

	virtual BMediaAddOn* AddOn(int32* _id) const
	{
		return NULL;
	}

protected:
	virtual void NodeRegistered()
	{
		Run();
	}

	virtual void HandleEvent(const media_timed_event* event,
		bigtime_t lateness, bool realTimeEvent)
	{
	}
};


static bigtime_t sDeadline;
static int32 sRounds = 0;
static int32 sFailures = 0;
static media_node sTimeSource;


static void
Crashed(int signal)
{
	// only async-signal-safe calls here
	static const char kMessage[] = "FAIL: caught a fatal signal\n";
	write(STDOUT_FILENO, kMessage, sizeof(kMessage) - 1);
	_exit(1);
}


static status_t
ShareThread(void* data)
{
	BMediaRoster* roster = BMediaRoster::Roster();

	while (system_time() < sDeadline) {
		// A time source is its own time source, so this is its object.
		BTimeSource* source = roster->MakeTimeSourceFor(sTimeSource);
		if (source == NULL) {
			printf("no time source object\n");
			atomic_add(&sFailures, 1);
			continue;
		}

		bigtime_t performanceTime;
		bigtime_t realTime;
		float drift;
		if (source->ID() != sTimeSource.node
			|| source->GetTime(&performanceTime, &realTime, &drift) != B_OK) {
			printf("bad time source object, ID %" B_PRId32 "\n", source->ID());
			atomic_add(&sFailures, 1);
		}

		source->Release();
		atomic_add(&sRounds, 1);
	}
	return B_OK;
}


static status_t
ReadThread(void* data)
{
	TestNode* node = (TestNode*)data;

	while (system_time() < sDeadline) {
		if (node->TimeSource() == NULL)
			atomic_add(&sFailures, 1);
	}
	return B_OK;
}


static status_t
SwitchThread(void* data)
{
	TestNode* node = (TestNode*)data;
	BMediaRoster* roster = BMediaRoster::Roster();

	media_node systemTimeSource;
	if (roster->GetSystemTimeSource(&systemTimeSource) != B_OK) {
		atomic_add(&sFailures, 1);
		return B_ERROR;
	}

	while (system_time() < sDeadline) {
		roster->SetTimeSourceFor(node->ID(), sTimeSource.node);
		roster->SetTimeSourceFor(node->ID(), systemTimeSource.node);
		atomic_add(&sRounds, 1);
	}
	return B_OK;
}


//! Counts the clones of the time source's area this team has.
static int
CountClones()
{
	char name[B_OS_NAME_LENGTH];
	snprintf(name, sizeof(name), "__cloned_timesource_buf_%" B_PRId32,
		sTimeSource.node);

	int count = 0;
	area_info info;
	ssize_t cookie = 0;
	while (get_next_area_info(B_CURRENT_TEAM, &cookie, &info) == B_OK) {
		if (strcmp(info.name, name) == 0)
			count++;
	}
	return count;
}


int
main(int argc, char** argv)
{
	bool share = argc > 1 && strcmp(argv[1], "share") == 0;
	int threadCount = argc > 2 ? atoi(argv[2]) : 8;
	int seconds = argc > 3 ? atoi(argv[3]) : 20;
	if (argc < 2 || (!share && strcmp(argv[1], "switch") != 0)
		|| threadCount < 1 || seconds < 1) {
		fprintf(stderr, "usage: %s share|switch [threads [seconds]]\n",
			argv[0]);
		return 2;
	}

	setvbuf(stdout, NULL, _IOLBF, 0);
	signal(SIGSEGV, Crashed);
	signal(SIGBUS, Crashed);
	signal(SIGILL, Crashed);
	signal(SIGABRT, Crashed);
	disable_debugger(1);
		// debugger() calls end in SIGABRT

	BApplication app("application/x-vnd.RenkuOS-TimeSourceObjectTest");

	BMediaRoster* roster = BMediaRoster::Roster();
	if (roster == NULL || roster->GetTimeSource(&sTimeSource) != B_OK) {
		fprintf(stderr, "the media services are not running\n");
		return 2;
	}
	printf("%s: %d threads, %d s, time source %" B_PRId32 "\n", argv[1],
		threadCount, seconds, sTimeSource.node);

	TestNode* node = NULL;
	if (!share) {
		node = new TestNode;
		if (roster->RegisterNode(node) != B_OK) {
			fprintf(stderr, "cannot register the node\n");
			return 2;
		}
	}

	sDeadline = system_time() + (bigtime_t)seconds * 1000000;
	thread_id* threads = new thread_id[threadCount + 1];
	int count = 0;
	for (; count < threadCount; count++) {
		threads[count] = spawn_thread(share ? ShareThread : ReadThread,
			"time source user", B_NORMAL_PRIORITY, node);
	}
	if (!share) {
		threads[count++] = spawn_thread(SwitchThread, "time source switcher",
			B_NORMAL_PRIORITY, node);
	}
	for (int i = 0; i < count; i++)
		resume_thread(threads[i]);
	for (int i = 0; i < count; i++) {
		status_t result;
		wait_for_thread(threads[i], &result);
	}
	delete[] threads;

	if (node != NULL)
		node->Release();

	int clones = CountClones();
	if (clones != 0) {
		printf("%d time source object(s) left over\n", clones);
		sFailures++;
	}

	printf("%" B_PRId32 " rounds, %" B_PRId32 " failures\n%s\n", sRounds,
		sFailures, sFailures == 0 ? "PASS" : "FAIL");
	return sFailures == 0 ? 0 : 1;
}
