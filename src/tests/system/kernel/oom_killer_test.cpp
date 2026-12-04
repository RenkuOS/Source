/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */


/*!	Checks that the kernel kills a team that takes all memory and keeps it.

	A child allocates and touches memory until allocations fail, then holds
	on to it and keeps asking. Without an OOM killer it never ends; with one
	it is killed and this process, which holds little, lives on.

	The child runs this program again through a path into the system
	servers directory ("/boot/system/servers/../../.."), which must not
	pass for a server. With "bitmaps" it takes the memory as BBitmaps,
	which app_server keeps for it, so the killer must blame the client.
	With "wired" it locks the memory in RAM: with swap, the memory figure
	stays high while nothing can free pages, so the killer must notice the
	threads that wait for pages.

	Run it on a test machine only: it drives the whole system out of memory.
*/


#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include <new>

#include <Application.h>
#include <Bitmap.h>
#include <OS.h>


static const size_t kChunk = 1024 * 1024;
// Filling RAM and swap takes time.
static const bigtime_t kTimeout = 300000000;


static void
hog_memory()
{
	const bigtime_t start = system_time();
	size_t total = 0;
	while (true) {
		void* chunk = malloc(kChunk);
		if (chunk == NULL) {
			snooze(10000);
			continue;
		}
		memset(chunk, 0xa5, kChunk);
		total += kChunk;
		if (total % (64 * kChunk) == 0)
			printf("hog: %zu MiB at %d s\n", total / kChunk,
				(int)((system_time() - start) / 1000000));
	}
}


static void
hog_bitmaps()
{
	BApplication app("application/x-vnd.Renku-oom_killer_test");
	size_t total = 0;
	while (true) {
		// 4 MiB each, in memory app_server shares with us
		BBitmap* bitmap = new(std::nothrow) BBitmap(BRect(0, 0, 1023, 1023),
			B_RGBA32);
		if (bitmap == NULL || bitmap->InitCheck() != B_OK) {
			delete bitmap;
			snooze(10000);
			continue;
		}
		memset(bitmap->Bits(), 0xa5, bitmap->BitsLength());
		total += bitmap->BitsLength();
		if (total % (64 * kChunk) == 0)
			printf("hog: %zu MiB of bitmaps\n", total / kChunk);
	}
}


static void
hog_wired()
{
	size_t total = 0;
	while (true) {
		void* address;
		if (create_area("oom wired hog", &address, B_ANY_ADDRESS, kChunk,
				B_FULL_LOCK, B_READ_AREA | B_WRITE_AREA) < 0) {
			snooze(10000);
			continue;
		}
		total += kChunk;
		if (total % (64 * kChunk) == 0)
			printf("hog: %zu MiB wired\n", total / kChunk);
	}
}


int
main(int argc, char** argv)
{
	if (argc == 3 && strcmp(argv[1], "--hog") == 0) {
		// The hog is killed: what it printed must be out by then.
		setvbuf(stdout, NULL, _IOLBF, 0);
		if (strcmp(argv[2], "bitmaps") == 0)
			hog_bitmaps();
		if (strcmp(argv[2], "wired") == 0)
			hog_wired();
		hog_memory();
	}

	const char* mode = argc > 1 ? argv[1] : "memory";
	if (strcmp(mode, "memory") != 0 && strcmp(mode, "bitmaps") != 0
		&& strcmp(mode, "wired") != 0) {
		fprintf(stderr, "usage: %s [memory|bitmaps|wired]\n", argv[0]);
		return 2;
	}

	image_info info;
	int32 cookie = 0;
	while (get_next_image_info(B_CURRENT_TEAM, &cookie, &info) == B_OK
		&& info.type != B_APP_IMAGE) {
	}
	char fakeServerPath[B_PATH_NAME_LENGTH];
	snprintf(fakeServerPath, sizeof(fakeServerPath),
		"/boot/system/servers/../../..%s", info.name);

	fflush(stdout);
	pid_t child = fork();
	if (child < 0) {
		fprintf(stderr, "fork: %s\n", strerror(errno));
		return 2;
	}
	if (child == 0) {
		execl(fakeServerPath, fakeServerPath, "--hog", mode, (char*)NULL);
		fprintf(stderr, "exec %s: %s\n", fakeServerPath, strerror(errno));
		_exit(2);
	}

	const bigtime_t start = system_time();
	int status = 0;
	pid_t result;
	while ((result = waitpid(child, &status, WNOHANG)) == 0
		&& system_time() - start < kTimeout) {
		snooze(100000);
	}

	if (result == 0) {
		// What the hog's threads wait for, to tell why it doesn't die.
		char command[64];
		snprintf(command, sizeof(command), "ps -a %d", (int)child);
		fflush(stdout);
		system(command);
		kill(child, SIGKILL);
		waitpid(child, &status, 0);
		printf("FAIL: the %s hog was still alive after %d s\n", mode,
			(int)(kTimeout / 1000000));
		return 1;
	}

	if (!WIFSIGNALED(status)
		|| (WTERMSIG(status) != SIGKILL && WTERMSIG(status) != SIGKILLTHR)) {
		printf("FAIL: the %s hog ended with status %#x, not killed\n", mode,
			status);
		return 1;
	}

	// The memory must be usable again. What a server kept for the hog, like
	// app_server its bitmaps, comes back once the server notices.
	void* check = NULL;
	for (int i = 0; i < 100 && check == NULL; i++) {
		check = malloc(64 * kChunk);
		if (check == NULL)
			snooze(100000);
	}
	if (check == NULL) {
		printf("FAIL: no memory after the %s hog was killed\n", mode);
		return 1;
	}
	memset(check, 0, 64 * kChunk);
	free(check);

	printf("PASS: the %s hog was killed after %d s (signal %d)\n", mode,
		(int)((system_time() - start) / 1000000), WTERMSIG(status));
	return 0;
}
