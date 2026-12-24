/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	Watches a folder tree with BPathMonitor the way TextSearch does
	(B_WATCH_NAME | B_WATCH_STAT | B_WATCH_RECURSIVELY | B_WATCH_FILES_ONLY)
	while files and folders inside it are created, renamed over each other,
	moved around and removed. BPathMonitor used to crash in
	PathHandler::_NodePath() on such changes (ticket #10802).

	Usage: PathMonitorMoveTest [<rounds>] [<pattern>]
	pattern is a comma separated list of "lock" (git style: write a .lock
	file and rename it over the real one), "rename" (rename a file away and
	back) and "dir" (create a folder, rename it, remove it), or "all" (the
	default).
	Exits 0 when the process survived and file changes were reported.
*/


#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <Looper.h>
#include <NodeMonitor.h>
#include <Path.h>
#include <String.h>

#include <PathMonitor.h>


using BPrivate::BPathMonitor;


static const char* kBasePath = "/tmp/path-monitor-move-test";
static const int kDirectories = 10;


class Counter : public BLooper {
public:
	Counter()
		:
		BLooper("counter"),
		fCount(0)
	{
	}

	virtual void MessageReceived(BMessage* message)
	{
		if (message->what == B_PATH_MONITOR) {
			atomic_add(&fCount, 1);
			return;
		}
		BLooper::MessageReceived(message);
	}

	int32 Count()
	{
		return atomic_get(&fCount);
	}

private:
	int32	fCount;
};


static void
write_file(const char* path, const char* text)
{
	FILE* file = fopen(path, "w");
	if (file == NULL) {
		fprintf(stderr, "can't create %s: %s\n", path, strerror(errno));
		exit(2);
	}
	fputs(text, file);
	fclose(file);
}


static void
check(int result, const char* what, const char* path)
{
	if (result != 0) {
		fprintf(stderr, "%s %s failed: %s\n", what, path, strerror(errno));
		exit(2);
	}
}


static void
round_lock(int directory)
{
	BString lock, head;
	lock.SetToFormat("%s/d%d/HEAD.lock", kBasePath, directory);
	head.SetToFormat("%s/d%d/HEAD", kBasePath, directory);
	write_file(lock, "ref: refs/heads/master\n");
	check(rename(lock, head), "rename", lock);
}


static void
round_rename(int directory)
{
	BString file, temp;
	file.SetToFormat("%s/d%d/f1.c", kBasePath, directory);
	temp.SetToFormat("%s/d%d/f1.tmp", kBasePath, directory);
	check(rename(file, temp), "rename", file);
	check(rename(temp, file), "rename", temp);
}


static void
round_dir(int round)
{
	BString created, moved, file;
	created.SetToFormat("%s/new%d", kBasePath, round);
	moved.SetToFormat("%s/gone%d", kBasePath, round);
	check(mkdir(created, 0755), "mkdir", created);
	file.SetToFormat("%s/a.c", created.String());
	write_file(file, "text\n");
	check(rename(created, moved), "rename", created);
	file.SetToFormat("%s/a.c", moved.String());
	check(unlink(file), "unlink", file);
	check(rmdir(moved), "rmdir", moved);
}


int
main(int argc, char** argv)
{
	int rounds = argc > 1 ? atoi(argv[1]) : 30;
	const char* pattern = argc > 2 ? argv[2] : "all";
	bool all = strcmp(pattern, "all") == 0;

	BString command;
	command.SetToFormat("rm -rf %s", kBasePath);
	system(command);
	check(mkdir(kBasePath, 0755), "mkdir", kBasePath);
	for (int i = 0; i < kDirectories; i++) {
		BString path;
		path.SetToFormat("%s/d%d", kBasePath, i);
		check(mkdir(path, 0755), "mkdir", path);
		for (int j = 0; j < 5; j++) {
			BString file;
			file.SetToFormat("%s/f%d.c", path.String(), j);
			write_file(file, "text\n");
		}
		path << "/HEAD";
		write_file(path, "ref: refs/heads/master\n");
	}

	Counter* counter = new Counter;
	counter->Run();

	status_t error = BPathMonitor::StartWatching(kBasePath,
		B_WATCH_NAME | B_WATCH_STAT | B_WATCH_RECURSIVELY | B_WATCH_FILES_ONLY,
		BMessenger(counter));
	if (error != B_OK) {
		fprintf(stderr, "StartWatching() failed: %s\n", strerror(error));
		return 2;
	}
	snooze(200000);

	for (int round = 0; round < rounds; round++) {
		for (int i = 0; i < kDirectories; i++) {
			if (all || strstr(pattern, "lock") != NULL)
				round_lock(i);
			if (all || strstr(pattern, "rename") != NULL)
				round_rename(i);
		}
		if (all || strstr(pattern, "dir") != NULL)
			round_dir(round);
	}

	// give the monitor time to work through the notifications
	int32 count = -1;
	for (int i = 0; i < 50; i++) {
		snooze(100000);
		int32 newCount = counter->Count();
		if (newCount == count)
			break;
		count = newCount;
	}

	BPathMonitor::StopWatching(kBasePath, BMessenger(counter));
	counter->Lock();
	counter->Quit();
	system(command);

	printf("pattern %s, %d rounds: %" B_PRId32 " notifications\n", pattern,
		rounds, count);
	// Folders that are gone again before their notifications are handled
	// may not be reported at all, but files renamed in a watched folder are.
	bool filesChanged = all || strstr(pattern, "lock") != NULL
		|| strstr(pattern, "rename") != NULL;
	if (filesChanged && count <= 0) {
		printf("FAIL: no notifications\n");
		return 1;
	}
	printf("PASS\n");
	return 0;
}
