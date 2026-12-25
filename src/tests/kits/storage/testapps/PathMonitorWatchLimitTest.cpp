/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */


/*!	Tests how BPathMonitor uses node monitors: which nodes it watches, that a
	failure to watch a node is reported, that a failed re-StartWatching()
	keeps the existing watch, and that a tree with more nodes than the
	default per-team node monitor limit (4096) can be watched.
*/


#include <stdio.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/time.h>

#include <Autolock.h>
#include <Directory.h>
#include <Entry.h>
#include <File.h>
#include <FindDirectory.h>
#include <Looper.h>
#include <NodeMonitor.h>
#include <OS.h>
#include <Path.h>
#include <String.h>

#include <PathMonitor.h>


using BPrivate::BPathMonitor;


// in the resolved temporary directory, since "/tmp" is a symlink, and
// BPathMonitor watches a symlink in the path as a file
static BString sBasePath;
static const int32 kManyFiles = 5000;

static int sFailures = 0;


#define CHECK(condition, ...)							\
	do {												\
		if (!(condition)) {								\
			printf("  FAILED: %s:%d: ", __FILE__, __LINE__);	\
			printf(__VA_ARGS__);						\
			printf("\n");								\
			sFailures++;								\
			return;										\
		}												\
	} while (false)


/*!	Forwards to the real node monitor, counts the nodes it was asked to
	watch, and can be told to fail with B_NO_MEMORY (the error watch_node()
	returns when the team is out of node monitors) after a number of calls.
*/
class CountingWatchingInterface : public BPathMonitor::BWatchingInterface {
public:
	CountingWatchingInterface()
	{
		Reset(-1);
	}

	void Reset(int32 failAfter)
	{
		fFailAfter = failAfter;
		fWatchCalls = 0;
		fFileWatches = 0;
	}

	int32 WatchCalls() const	{ return fWatchCalls; }
	int32 FileWatches() const	{ return fFileWatches; }

	virtual status_t WatchNode(const node_ref* node, uint32 flags,
		const BMessenger& target)
	{
		status_t error = _Count(node, flags);
		if (error != B_OK)
			return error;
		return BWatchingInterface::WatchNode(node, flags, target);
	}

	virtual status_t WatchNode(const node_ref* node, uint32 flags,
		const BHandler* handler, const BLooper* looper)
	{
		status_t error = _Count(node, flags);
		if (error != B_OK)
			return error;
		return BWatchingInterface::WatchNode(node, flags, handler, looper);
	}

private:
	status_t _Count(const node_ref* node, uint32 flags)
	{
		if (flags == B_STOP_WATCHING)
			return B_OK;
		if (fFailAfter >= 0 && fWatchCalls >= fFailAfter)
			return B_NO_MEMORY;

		fWatchCalls++;
		if (BDirectory(node).InitCheck() != B_OK)
			fFileWatches++;
		return B_OK;
	}

private:
	int32	fFailAfter;
	int32	fWatchCalls;
	int32	fFileWatches;
};


class NotificationCounter : public BLooper {
public:
	NotificationCounter()
		:
		BLooper("notification counter")
	{
		Reset();
	}

	void Reset()
	{
		BAutolock _(this);
		fCreated = 0;
		fStatChanged = 0;
	}

	int32 Created()
	{
		BAutolock _(this);
		return fCreated;
	}

	int32 StatChanged()
	{
		BAutolock _(this);
		return fStatChanged;
	}

	virtual void MessageReceived(BMessage* message)
	{
		if (message->what != B_PATH_MONITOR) {
			BLooper::MessageReceived(message);
			return;
		}

		int32 opcode;
		if (message->FindInt32("opcode", &opcode) != B_OK)
			return;
		if (opcode == B_ENTRY_CREATED)
			fCreated++;
		else if (opcode == B_STAT_CHANGED)
			fStatChanged++;
	}

private:
	int32	fCreated;
	int32	fStatChanged;
};


static CountingWatchingInterface sInterface;
static NotificationCounter* sCounter;


static void
remove_recursively(BEntry& entry)
{
	if (entry.IsDirectory()) {
		BDirectory directory(&entry);
		BEntry child;
		while (directory.GetNextEntry(&child) == B_OK)
			remove_recursively(child);
	}
	entry.Remove();
}


static BString
test_path(const char* subPath)
{
	BString path(sBasePath);
	if (subPath != NULL)
		path << '/' << subPath;
	return path;
}


static void
reset_tree()
{
	BEntry entry(sBasePath);
	if (entry.Exists())
		remove_recursively(entry);
	create_directory(sBasePath, 0755);
}


static void
create_file(const char* subPath)
{
	BFile file(test_path(subPath).String(), B_CREATE_FILE | B_READ_WRITE);
}


/*!	base/{dir/{file0..file9},file0..file9}: 2 directories, 20 files */
static void
create_small_tree()
{
	reset_tree();
	create_directory(test_path("base/dir").String(), 0755);
	for (int32 i = 0; i < 10; i++) {
		create_file(BString().SetToFormat("base/file%" B_PRId32, i));
		create_file(BString().SetToFormat("base/dir/file%" B_PRId32, i));
	}
}


static bool
wait_for(int32 (NotificationCounter::*count)(), int32 expected)
{
	for (int32 i = 0; i < 100; i++) {
		if ((sCounter->*count)() >= expected)
			return true;
		snooze(50000);
	}
	return false;
}


static void
test_files_watched_only_for_stat()
{
	printf("files_watched_only_for_stat\n");
	create_small_tree();
	BString base = test_path("base");

	sInterface.Reset(-1);
	status_t error = BPathMonitor::StartWatching(base,
		B_WATCH_RECURSIVELY | B_WATCH_DIRECTORY, sCounter);
	CHECK(error == B_OK, "StartWatching(): %s", strerror(error));
	BPathMonitor::StopWatching(base, sCounter);
	printf("  without B_WATCH_STAT: %" B_PRId32 " watches, %" B_PRId32
		" of files\n", sInterface.WatchCalls(), sInterface.FileWatches());
	CHECK(sInterface.FileWatches() == 0, "files watched without B_WATCH_STAT");

	sInterface.Reset(-1);
	error = BPathMonitor::StartWatching(base,
		B_WATCH_RECURSIVELY | B_WATCH_STAT, sCounter);
	CHECK(error == B_OK, "StartWatching(): %s", strerror(error));
	BPathMonitor::StopWatching(base, sCounter);
	printf("  with B_WATCH_STAT: %" B_PRId32 " watches, %" B_PRId32
		" of files\n", sInterface.WatchCalls(), sInterface.FileWatches());
	CHECK(sInterface.FileWatches() == 20,
		"expected 20 file watches with B_WATCH_STAT");
	printf("  passed\n");
}


static void
test_watch_failure_reported()
{
	printf("watch_failure_reported\n");
	create_small_tree();
	BString base = test_path("base");
	const uint32 flags = B_WATCH_RECURSIVELY | B_WATCH_STAT;

	sInterface.Reset(-1);
	status_t error = BPathMonitor::StartWatching(base, flags, sCounter);
	CHECK(error == B_OK, "StartWatching(): %s", strerror(error));
	BPathMonitor::StopWatching(base, sCounter);
	int32 needed = sInterface.WatchCalls();

	// Every watch can fail, from the first (an ancestor of the path) to the
	// last (a file deep in the tree).
	for (int32 failAfter = 0; failAfter < needed; failAfter++) {
		sInterface.Reset(failAfter);
		error = BPathMonitor::StartWatching(base, flags, sCounter);
		// a failure below the path keeps the rest watched
		BPathMonitor::StopWatching(base, sCounter);
		CHECK(error == B_NO_MEMORY, "%" B_PRId32 " of %" B_PRId32
			" watches succeeded, StartWatching() returned %s", failAfter,
			needed, strerror(error));
	}

	sInterface.Reset(needed);
	error = BPathMonitor::StartWatching(base, flags, sCounter);
	CHECK(error == B_OK, "StartWatching() with all %" B_PRId32
		" watches: %s", needed, strerror(error));
	BPathMonitor::StopWatching(base, sCounter);
	printf("  passed (%" B_PRId32 " watches)\n", needed);
}


static void
test_failed_restart_keeps_watch()
{
	printf("failed_restart_keeps_watch\n");
	create_small_tree();
	BString base = test_path("base");

	sInterface.Reset(-1);
	status_t error = BPathMonitor::StartWatching(base, B_WATCH_DIRECTORY,
		sCounter);
	CHECK(error == B_OK, "StartWatching(): %s", strerror(error));

	// adding B_WATCH_STAT replaces the handler; let that fail
	sInterface.Reset(0);
	error = BPathMonitor::StartWatching(base, B_WATCH_STAT, sCounter);
	CHECK(error != B_OK, "second StartWatching() did not fail");

	sInterface.Reset(-1);
	sCounter->Reset();
	create_file("base/new-file");
	bool notified = wait_for(&NotificationCounter::Created, 1);
	BPathMonitor::StopWatching(sCounter);
	CHECK(notified, "no notification after the failed StartWatching(): "
		"the first watch was dropped");
	printf("  passed\n");
}


static void
test_more_nodes_than_default_limit()
{
	printf("more_nodes_than_default_limit\n");
	reset_tree();
	create_directory(test_path("base").String(), 0755);
	for (int32 i = 0; i < kManyFiles; i++)
		create_file(BString().SetToFormat("base/file%" B_PRId32, i));

	struct rlimit limit;
	getrlimit(RLIMIT_NOVMON, &limit);
	printf("  node monitor limit before: %lu\n", (unsigned long)limit.rlim_cur);

	BString base = test_path("base");
	sInterface.Reset(-1);
	sCounter->Reset();
	status_t error = BPathMonitor::StartWatching(base,
		B_WATCH_RECURSIVELY | B_WATCH_STAT, sCounter);
	getrlimit(RLIMIT_NOVMON, &limit);
	printf("  StartWatching(): %s, node monitor limit after: %lu\n",
		strerror(error), (unsigned long)limit.rlim_cur);
	CHECK(error == B_OK, "StartWatching(): %s", strerror(error));

	for (int32 i = 0; i < kManyFiles; i++) {
		utimes(test_path(BString().SetToFormat("base/file%" B_PRId32, i)),
			NULL);
	}
	wait_for(&NotificationCounter::StatChanged, kManyFiles);
	int32 statChanged = sCounter->StatChanged();
	BPathMonitor::StopWatching(sCounter);
	printf("  stat notifications for %" B_PRId32 " of %" B_PRId32 " files\n",
		statChanged, kManyFiles);
	CHECK(statChanged == kManyFiles, "files without stat notifications");
	printf("  passed\n");
}


int
main(int argc, const char* const* argv)
{
	BPath path;
	if (find_directory(B_SYSTEM_TEMP_DIRECTORY, &path) != B_OK
		|| path.Append("path-monitor-limit-test") != B_OK) {
		printf("no temporary directory\n");
		return 1;
	}
	sBasePath = path.Path();

	BPathMonitor::SetWatchingInterface(&sInterface);

	sCounter = new NotificationCounter;
	sCounter->Run();

	test_files_watched_only_for_stat();
	test_watch_failure_reported();
	test_failed_restart_keeps_watch();
	test_more_nodes_than_default_limit();

	sCounter->Lock();
	sCounter->Quit();

	BEntry entry(sBasePath);
	remove_recursively(entry);

	if (sFailures != 0) {
		printf("%d TEST(S) FAILED\n", sFailures);
		return 1;
	}
	printf("ALL TESTS PASSED\n");
	return 0;
}
