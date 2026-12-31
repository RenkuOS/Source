/*
 * Copyright 2026, Alan Shearer, sakison@gmail.com.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	Attributes that are written in pieces.

	BFS keeps a small attribute in the inode of its file, and a large one in a
	file of its own. fs_write_attr() at position 0 replaces the attribute, at
	any other position it changes a part of it, and all the rest has to stay
	as it was, also when the attribute moves from the one place to the other.

	Usage: bfs_attr_partial_write_test [directory [rounds [seed]]]
	The directory has to be on a BFS volume.
*/


#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <fs_attr.h>
#include <Looper.h>
#include <Messenger.h>
#include <Node.h>
#include <NodeMonitor.h>
#include <OS.h>
#include <TypeConstants.h>


static const int kMaxSize = 20000;
static const int kAttributes = 6;


struct Model {
	bool			exists;
	int				size;
	unsigned char	data[kMaxSize];
};


static Model sModel[kAttributes];
static unsigned char sBuffer[kMaxSize + 1];
static char sPath[1024];
static int sFailures;
static int sFile = -1;


static void
attribute_name(int index, char* name)
{
	sprintf(name, "test:attribute%d", index);
}


static void
start_file()
{
	if (sFile >= 0)
		close(sFile);
	unlink(sPath);
	sFile = open(sPath, O_CREAT | O_RDWR, 0644);
	if (sFile < 0) {
		fprintf(stderr, "could not create %s: %s\n", sPath, strerror(errno));
		exit(2);
	}
	memset(sModel, 0, sizeof(sModel));
}


//!	Writes to the attribute, and does the same to the model.
static void
write_attribute(int index, int pos, int length)
{
	char name[B_ATTR_NAME_LENGTH];
	attribute_name(index, name);

	for (int i = 0; i < length; i++)
		sBuffer[i] = 1 + rand() % 255;

	ssize_t written = fs_write_attr(sFile, name, B_RAW_TYPE, pos, sBuffer,
		length);
	if (written != length) {
		fprintf(stderr, "writing %d bytes at %d returned %ld: %s\n", length,
			pos, (long)written, strerror(errno));
		exit(2);
	}

	Model& model = sModel[index];
	if (pos == 0 || !model.exists) {
		memset(model.data, 0, sizeof(model.data));
		model.size = 0;
	}
	memcpy(model.data + pos, sBuffer, length);
	if (model.size < pos + length)
		model.size = pos + length;
	model.exists = true;
}


static void
remove_attribute(int index)
{
	char name[B_ATTR_NAME_LENGTH];
	attribute_name(index, name);

	if (fs_remove_attr(sFile, name) != 0) {
		fprintf(stderr, "removing an attribute: %s\n", strerror(errno));
		exit(2);
	}
	sModel[index].exists = false;
}


//!	Compares all attributes with the model, returns whether they match.
static bool
check(const char* what)
{
	for (int i = 0; i < kAttributes; i++) {
		const Model& model = sModel[i];
		char name[B_ATTR_NAME_LENGTH];
		attribute_name(i, name);

		attr_info info;
		bool exists = fs_stat_attr(sFile, name, &info) == 0;
		if (exists != model.exists) {
			printf("FAILED: %s: attribute %d %s\n", what, i,
				exists ? "exists" : "is gone");
			sFailures++;
			return false;
		}
		if (!exists)
			continue;

		if (info.size != model.size) {
			printf("FAILED: %s: attribute %d has %ld bytes instead of %d\n",
				what, i, (long)info.size, model.size);
			sFailures++;
			return false;
		}

		ssize_t bytes = fs_read_attr(sFile, name, B_RAW_TYPE, 0, sBuffer,
			sizeof(sBuffer));
		if (bytes != model.size) {
			printf("FAILED: %s: read %ld of %d bytes of attribute %d\n", what,
				(long)bytes, model.size, i);
			sFailures++;
			return false;
		}
		for (int k = 0; k < model.size; k++) {
			if (sBuffer[k] != model.data[k]) {
				printf("FAILED: %s: attribute %d of %d bytes differs at %d: "
					"0x%02x instead of 0x%02x\n", what, i, model.size, k,
					sBuffer[k], model.data[k]);
				sFailures++;
				return false;
			}
		}
	}
	return true;
}


static void
test_cases()
{
	static const int kFirst[] = { 1, 100, 1000, 1500, 4000 };
	for (size_t i = 0; i < sizeof(kFirst) / sizeof(kFirst[0]); i++) {
		start_file();
		write_attribute(0, 0, kFirst[i]);
		write_attribute(0, kFirst[i], 8192 - kFirst[i]);
		char what[64];
		sprintf(what, "%d bytes, and then the rest", kFirst[i]);
		if (check(what))
			printf("ok: %s\n", what);
	}

	start_file();
	write_attribute(0, 0, 8192);
	write_attribute(0, 100, 10);
	if (check("a part of a large attribute"))
		printf("ok: a part of a large attribute\n");

	start_file();
	write_attribute(0, 0, 100);
	write_attribute(1, 0, 50);
	write_attribute(0, 20, 10);
	if (check("a part of a small attribute"))
		printf("ok: a part of a small attribute\n");

	start_file();
	write_attribute(0, 0, 50);
	write_attribute(1, 30, 10);
	write_attribute(2, 0, 50);
	if (check("a new attribute that starts with a gap"))
		printf("ok: a new attribute that starts with a gap\n");

	start_file();
	write_attribute(0, 0, 100);
	write_attribute(0, 5000, 10);
	if (check("a gap that moves the attribute"))
		printf("ok: a gap that moves the attribute\n");

	start_file();
	write_attribute(0, 0, 8192);
	write_attribute(0, 0, 10);
	write_attribute(1, 0, 100);
	write_attribute(1, 0, 10);
	if (check("replaced by a shorter one"))
		printf("ok: replaced by a shorter one\n");
}


static void
test_random(int rounds)
{
	int failures = sFailures;
	int done = 0;
	for (int round = 0; round < rounds; round++) {
		start_file();
		for (int step = 0; step < 40; step++) {
			int index = rand() % kAttributes;
			const Model& model = sModel[index];
			int kind = rand() % 10;
			// mostly around the size that fits into the inode
			int range = rand() % 4 == 0 ? kMaxSize / 2 : 900;
			int length = 1 + rand() % range;
			int pos = 0;

			if (kind == 0 && model.exists) {
				remove_attribute(index);
				length = 0;
			} else {
				if (kind >= 4 && model.exists)
					pos = rand() % (model.size + 1);
				else if (kind == 3)
					pos = rand() % range;
				if (pos + length > kMaxSize)
					length = kMaxSize - pos;
				if (length > 0)
					write_attribute(index, pos, length);
			}

			char what[128];
			sprintf(what, "round %d, step %d, attribute %d, %d bytes at %d",
				round, step, index, length, pos);
			if (!check(what))
				break;
			done++;
		}
	}
	printf("%s: %d random changes in %d rounds, %d rounds failed\n",
		sFailures == failures ? "ok" : "FAILED", done, rounds,
		sFailures - failures);
}


class Watcher : public BLooper {
public:
	Watcher()
		:
		BLooper("watcher"),
		arrived(create_sem(0, "attribute notifications")),
		created(0),
		changed(0)
	{
	}

	virtual ~Watcher()
	{
		delete_sem(arrived);
	}

	virtual void MessageReceived(BMessage* message)
	{
		int32 cause;
		if (message->what != B_NODE_MONITOR
			|| message->FindInt32("cause", &cause) != B_OK)
			return;
		if (cause == B_ATTR_CREATED)
			created++;
		else if (cause == B_ATTR_CHANGED)
			changed++;
		else
			return;
		release_sem(arrived);
	}

	sem_id	arrived;
	int32	created;
	int32	changed;
};


//!	An attribute that moves into a file has changed, it was not created.
static void
test_notification()
{
	start_file();

	BNode node(sPath);
	node_ref ref;
	node.GetNodeRef(&ref);
	Watcher* watcher = new Watcher;
	watcher->Run();
	status_t status = watch_node(&ref, B_WATCH_ATTR, BMessenger(watcher));
	if (status != B_OK) {
		fprintf(stderr, "watch_node: %s\n", strerror(status));
		exit(2);
	}

	write_attribute(0, 0, 100);
	write_attribute(0, 100, 5000);

	// one notification for each write
	acquire_sem_etc(watcher->arrived, 2, B_RELATIVE_TIMEOUT, 10000000);

	watcher->Lock();
	bool good = watcher->created == 1 && watcher->changed == 1;
	printf("%s: notifications: created %d times, changed %d times\n",
		good ? "ok" : "FAILED", (int)watcher->created, (int)watcher->changed);
	if (!good)
		sFailures++;
	stop_watching(BMessenger(watcher));
	watcher->Quit();
}


int
main(int argc, char** argv)
{
	const char* directory = argc > 1 ? argv[1] : "/tmp";
	int rounds = argc > 2 ? atoi(argv[2]) : 200;
	srand(argc > 3 ? atoi(argv[3]) : 1);
	snprintf(sPath, sizeof(sPath), "%s/bfs_attr_partial_write_test-%d",
		directory, (int)getpid());
	setvbuf(stdout, NULL, _IOLBF, 0);

	test_cases();
	test_notification();
	test_random(rounds);

	close(sFile);
	unlink(sPath);
	printf("%d failures\n", sFailures);
	return sFailures == 0 ? 0 : 1;
}
