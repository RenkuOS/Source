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
	threads that wait for pages. With "threads" 256 threads fault at once, so
	many of the victim's threads need pages to die; after a minute this
	process asks for memory too. With "areas" a small
	team clones and deletes areas all the time while the killer counts, and
	must survive. With "deskbar" Deskbar first loads oom_killer_test_deskbar,
	which makes it the largest team (without swap): the killer must take the
	hog instead.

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
#include <Deskbar.h>
#include <Entry.h>
#include <OS.h>
#include <Path.h>
#include <Roster.h>


static const size_t kChunk = 1024 * 1024;
static const char* kDeskbarSignature = "application/x-vnd.Be-TSKB";
static const char* kDeskbarHogName = "oom killer test: Deskbar hog";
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


static status_t
hog_thread(void*)
{
	hog_memory();
	return B_OK;
}


static void
hog_threads()
{
	for (int i = 0; i < 255; i++)
		resume_thread(spawn_thread(&hog_thread, "hog", B_NORMAL_PRIORITY, NULL));
	hog_memory();
}


static status_t
churn_areas(void*)
{
	while (true) {
		void* address;
		const area_id area = create_area("oom churn", &address, B_ANY_ADDRESS,
			16 * B_PAGE_SIZE, B_NO_LOCK, B_READ_AREA | B_WRITE_AREA);
		if (area < 0) {
			snooze(1000);
			continue;
		}
		memset(address, 1, 16 * B_PAGE_SIZE);
		area_id clones[4];
		for (int i = 0; i < 4; i++) {
			void* cloneAddress;
			clones[i] = clone_area("oom churn clone", &cloneAddress,
				B_ANY_ADDRESS, B_READ_AREA, area);
		}
		for (int i = 0; i < 4; i++)
			delete_area(clones[i]);
		delete_area(area);
	}
	return B_OK;
}


static pid_t sChurn = -1;

// The teams there before the hog, but for the area churn team, which is
// stopped on purpose: the killer must take none of them.
static const int32 kMaxTeams = 256;
static team_info sTeams[kMaxTeams];
static int32 sTeamCount = 0;


static void
remember_teams()
{
	int32 cookie = 0;
	sTeamCount = 0;
	while (sTeamCount < kMaxTeams
		&& get_next_team_info(&cookie, &sTeams[sTeamCount]) == B_OK) {
		if (sTeams[sTeamCount].team != sChurn)
			sTeamCount++;
	}
}


/*!	Whether the syslog says the OOM killer killed \a team. Teams also end on
	their own, like a shell command run while the test does.
*/
static bool
was_killed(team_id team)
{
	FILE* log = fopen("/var/log/syslog", "r");
	if (log == NULL)
		return true;
	char killed[64];
	snprintf(killed, sizeof(killed), "killing team %d (", (int)team);
	char line[512];
	bool found = false;
	while (!found && fgets(line, sizeof(line), log) != NULL)
		found = strstr(line, killed) != NULL;
	fclose(log);
	return found;
}


/*!	Prints the teams there before the hog that the OOM killer killed, and
	returns how many.
*/
static int32
count_lost_teams()
{
	int32 lost = 0;
	for (int32 i = 0; i < sTeamCount; i++) {
		team_info info;
		if (get_team_info(sTeams[i].team, &info) == B_OK
			|| !was_killed(sTeams[i].team)) {
			continue;
		}
		printf("  team %d (%s) was killed\n", (int)sTeams[i].team,
			sTeams[i].args);
		lost++;
	}
	return lost;
}


/*!	Prints what the threads of \a team wait for, to tell why it doesn't die.
	Not with ps: when memory and swap have run out, every page fault of a
	new shell and ps waits behind those of the hog's threads, and starting
	them took over ten minutes in a QEMU run.
*/
static void
print_threads(team_id team)
{
	static const char* kStates[] = { "?", "running", "ready", "receiving",
		"asleep", "suspended", "waiting" };
	thread_info thread;
	int32 cookie = 0;
	while (get_next_thread_info(team, &cookie, &thread) == B_OK) {
		const char* state = thread.state >= 1
			&& thread.state < (int32)B_COUNT_OF(kStates)
				? kStates[thread.state] : "?";
		printf("  thread %d (%s): %s", (int)thread.thread, thread.name, state);
		sem_info sem;
		if (thread.state == B_THREAD_WAITING && thread.sem >= 0
			&& get_sem_info(thread.sem, &sem) == B_OK) {
			printf(" for semaphore %d (%s)", (int)thread.sem, sem.name);
		}
		printf("\n");
	}
}


static void
stop_churn()
{
	if (sChurn > 0) {
		kill(sChurn, SIGKILL);
		waitpid(sChurn, NULL, 0);
		sChurn = -1;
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
		if (strcmp(argv[2], "threads") == 0)
			hog_threads();
		hog_memory();
	}

	const char* mode = argc > 1 ? argv[1] : "memory";
	if (strcmp(mode, "memory") != 0 && strcmp(mode, "bitmaps") != 0
		&& strcmp(mode, "wired") != 0 && strcmp(mode, "threads") != 0
		&& strcmp(mode, "areas") != 0 && strcmp(mode, "deskbar") != 0) {
		fprintf(stderr, "usage: %s [memory|bitmaps|wired|threads|areas|"
			"deskbar]\n", argv[0]);
		return 2;
	}

	image_info info;
	int32 cookie = 0;
	while (get_next_image_info(B_CURRENT_TEAM, &cookie, &info) == B_OK
		&& info.type != B_APP_IMAGE) {
	}

	// In "deskbar" mode, the Deskbar team that must survive the hog.
	team_id deskbar = -1;
	if (strcmp(mode, "deskbar") == 0) {
		deskbar = be_roster->TeamFor(kDeskbarSignature);
		if (deskbar < 0) {
			printf("FAIL: Deskbar isn't running\n");
			return 2;
		}
		BPath addOn(info.name);
		addOn.GetParent(&addOn);
		addOn.Append("oom_killer_test_deskbar");
		entry_ref ref;
		if (get_ref_for_path(addOn.Path(), &ref) != B_OK) {
			printf("FAIL: no %s\n", addOn.Path());
			return 2;
		}
		system_info before;
		get_system_info(&before);
		// Fails on purpose once the add-on has taken its memory, so the
		// area is what tells whether it did.
		BDeskbar().AddItem(&ref);
		area_info hog;
		const area_id hogArea = find_area(kDeskbarHogName);
		if (hogArea < 0 || get_area_info(hogArea, &hog) != B_OK
			|| hog.team != deskbar) {
			printf("FAIL: Deskbar didn't take the memory\n");
			return 2;
		}
		system_info after;
		get_system_info(&after);
		printf("deskbar: loaded %s, free memory %d -> %d MiB\n", addOn.Path(),
			(int)(before.free_memory / kChunk),
			(int)(after.free_memory / kChunk));
	}

	if (strcmp(mode, "areas") == 0) {
		sChurn = fork();
		if (sChurn < 0) {
			fprintf(stderr, "fork: %s\n", strerror(errno));
			return 2;
		}
		if (sChurn == 0) {
			for (int i = 0; i < 3; i++) {
				resume_thread(spawn_thread(&churn_areas, "churn",
					B_NORMAL_PRIORITY, NULL));
			}
			churn_areas(NULL);
		}
		// A failed round must not leave it behind for the next one.
		atexit(&stop_churn);
	}
	char fakeServerPath[B_PATH_NAME_LENGTH];
	snprintf(fakeServerPath, sizeof(fakeServerPath),
		"/boot/system/servers/../../..%s", info.name);

	// What is free before the hog starts must come back once it is killed.
	system_info memory;
	get_system_info(&memory);
	const uint64 freeBefore = memory.free_memory;

	remember_teams();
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
	void* asked[64];
	int askedCount = 0;
	while ((result = waitpid(child, &status, WNOHANG)) == 0
		&& system_time() - start < kTimeout) {
		snooze(100000);
		// With swap, so many threads mostly wait for pages and the hog
		// hardly grows: ask for memory ourselves after a while, as another
		// program would, so that the killer has to act.
		if (strcmp(mode, "threads") == 0 && askedCount < 64
			&& system_time() - start > 60000000) {
			asked[askedCount] = malloc(16 * kChunk);
			if (asked[askedCount] != NULL)
				memset(asked[askedCount++], 0, 16 * kChunk);
		}
	}
	if (askedCount > 0)
		printf("asked for %d MiB while the hog lived\n", askedCount * 16);
	while (askedCount > 0)
		free(asked[--askedCount]);

	if (result == 0) {
		print_threads(child);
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

	// The memory must be usable again: most of what was free before the hog
	// started must be free again. What a server kept for the hog, like
	// app_server its bitmaps, comes back once the server notices. How much
	// that is depends on the machine, and on Deskbar in "deskbar" mode.
	uint64 freeAfter = 0;
	for (int i = 0; i < 100; i++) {
		get_system_info(&memory);
		freeAfter = memory.free_memory;
		if (freeAfter >= freeBefore / 4 * 3)
			break;
		snooze(100000);
	}
	if (freeAfter < freeBefore / 4 * 3) {
		printf("FAIL: %d of %d MiB free again after the %s hog was killed\n",
			(int)(freeAfter / kChunk), (int)(freeBefore / kChunk), mode);
		return 1;
	}
	// Clamped before it becomes a size_t, which is 32 bits on x86_gcc2h.
	uint64 checkBytes = freeAfter / 2 / kChunk * kChunk;
	if (checkBytes > 64 * kChunk)
		checkBytes = 64 * kChunk;
	const size_t checkSize = (size_t)checkBytes;
	void* check = malloc(checkSize);
	if (check == NULL) {
		printf("FAIL: no %d MiB after the %s hog was killed\n",
			(int)(checkSize / kChunk), mode);
		return 1;
	}
	memset(check, 0, checkSize);
	free(check);

	if (sChurn > 0) {
		int churnStatus;
		if (waitpid(sChurn, &churnStatus, WNOHANG) != 0) {
			sChurn = -1;
			printf("FAIL: the area churn team died (status %#x)\n",
				churnStatus);
			return 1;
		}
		stop_churn();
	}

	// If Deskbar had been killed first, the hog would have taken its memory
	// and been killed next, and everything above would look fine.
	team_info deskbarInfo;
	if (deskbar >= 0 && (get_team_info(deskbar, &deskbarInfo) != B_OK
			|| be_roster->TeamFor(kDeskbarSignature) != deskbar)) {
		printf("FAIL: Deskbar (team %d) was killed\n", (int)deskbar);
		return 1;
	}

	// A team killed while the hog's memory was still coming back.
	if (count_lost_teams() > 0) {
		printf("FAIL: other teams were killed with the %s hog\n", mode);
		return 1;
	}

	printf("PASS: the %s hog was killed after %d s (signal %d)\n", mode,
		(int)((system_time() - start) / 1000000), WTERMSIG(status));
	return 0;
}
