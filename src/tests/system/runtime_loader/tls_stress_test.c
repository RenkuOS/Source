/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*	Stress test for dynamic TLS: tls_stress_test <tls_stress_module.so>

	The module is copied to 9 files in a temporary directory, so that it can
	be loaded as 9 images: 8 in use and a spare.

	1. Churn: waves of short-lived threads, each visiting the variables of all
	   modules, starting at a different module, for several rounds. Each must
	   see initial values first, and then only its own values. Every thread's
	   first access makes runtime_loader allocate its dynamic thread vector
	   and blocks while other threads hold theirs.
	2. Generation: long-lived threads keep visiting the modules while the main
	   thread, between two barriers, unloads one module and loads the spare
	   (or the original again) into its place. That image reuses the unloaded
	   module's TLS slot, so a thread that kept the old block sees stale
	   values instead of the initial ones.

	Prints PASS and exits with 0 if every thread saw only the right values and
	always got a TLS block (runtime_loader returns NULL when it can't allocate
	one). test_tls_stress.sh builds and runs it.
*/


#include <dlfcn.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>


enum {
	kModules = 8,
	kWaves = 200,
	kWaveThreads = 8,
	kRounds = 4,
	kLongThreads = 4,
	kSwaps = 60
};

// what the module's stress_visit() returns for a NULL TLS block
static const long kNullBlock = 1000000;

typedef long (*visit_function)(long tag, int round);
typedef void (*set_module_function)(long module);

static char sPaths[kModules + 1][128];
	// sPaths[kModules] is the spare
static void* sHandles[kModules];
static visit_function sVisit[kModules];
static int sSpareSlot = -1;

static pthread_mutex_t sLock = PTHREAD_MUTEX_INITIALIZER;
static long sNextTag = 1;
static long sErrors;
static long sNullBlocks;

static pthread_barrier_t sSwapStart;
static pthread_barrier_t sSwapDone;
static int sSwappedSlot;


static long
next_tag()
{
	pthread_mutex_lock(&sLock);
	long tag = sNextTag++;
	pthread_mutex_unlock(&sLock);
	return tag;
}


static void
visit(int slot, long tag, int round, long* errors, long* nullBlocks)
{
	long result = sVisit[slot](tag, round);
	if (result >= kNullBlock)
		(*nullBlocks)++;
	else
		*errors += result;
}


static void
add_errors(long errors, long nullBlocks)
{
	pthread_mutex_lock(&sLock);
	sErrors += errors;
	sNullBlocks += nullBlocks;
	pthread_mutex_unlock(&sLock);
}


static int
copy_file(const char* from, const char* to)
{
	int in = open(from, O_RDONLY);
	if (in < 0) {
		perror(from);
		return -1;
	}
	int out = open(to, O_WRONLY | O_CREAT | O_TRUNC, 0755);
	if (out < 0) {
		perror(to);
		close(in);
		return -1;
	}

	char buffer[16384];
	ssize_t bytes;
	int result = 0;
	while ((bytes = read(in, buffer, sizeof(buffer))) > 0) {
		if (write(out, buffer, bytes) != bytes) {
			perror(to);
			result = -1;
			break;
		}
	}
	if (bytes < 0) {
		perror(from);
		result = -1;
	}
	close(in);
	close(out);
	return result;
}


static int
load(int slot, int file)
{
	void* handle = dlopen(sPaths[file], RTLD_NOW | RTLD_LOCAL);
	if (handle == NULL) {
		printf("dlopen %s: %s\n", sPaths[file], dlerror());
		return -1;
	}
	set_module_function setModule
		= (set_module_function)dlsym(handle, "stress_set_module");
	sVisit[slot] = (visit_function)dlsym(handle, "stress_visit");
	if (setModule == NULL || sVisit[slot] == NULL) {
		printf("dlsym in %s: %s\n", sPaths[file], dlerror());
		return -1;
	}
	setModule(file + 1);
	sHandles[slot] = handle;
	return 0;
}


static void*
churn_thread(void* arg)
{
	long first = (long)arg;
	long tag = next_tag();
	long errors = 0;
	long nullBlocks = 0;
	for (int round = 0; round < kRounds; round++) {
		for (int i = 0; i < kModules; i++)
			visit((first + i) % kModules, tag, round, &errors, &nullBlocks);
	}
	add_errors(errors, nullBlocks);
	return NULL;
}


static void*
long_thread(void* cookie)
{
	long tag = next_tag();
	int rounds[kModules] = {0};
	long errors = 0;
	long nullBlocks = 0;
	for (int swap = 0; swap <= kSwaps; swap++) {
		for (int repeat = 0; repeat < 2; repeat++) {
			for (int i = 0; i < kModules; i++)
				visit(i, tag, rounds[i]++, &errors, &nullBlocks);
		}
		if (swap == kSwaps)
			break;
		pthread_barrier_wait(&sSwapStart);
		pthread_barrier_wait(&sSwapDone);
		rounds[sSwappedSlot] = 0;
	}
	add_errors(errors, nullBlocks);
	return cookie;
}


/*!	Replaces one module by the spare, or the spare by its original. */
static int
swap_module(int swap)
{
	int slot;
	int file;
	int closedFile;
	if (sSpareSlot >= 0) {
		slot = sSpareSlot;
		file = slot;
		closedFile = kModules;
		sSpareSlot = -1;
	} else {
		slot = (swap / 2) % kModules;
		file = kModules;
		closedFile = slot;
		sSpareSlot = slot;
	}

	if (dlclose(sHandles[slot]) != 0) {
		printf("dlclose: %s\n", dlerror());
		return -1;
	}
	if (dlopen(sPaths[closedFile], RTLD_NOW | RTLD_NOLOAD) != NULL) {
		puts("dlclose() did not unload the module");
		return -1;
	}
	sSwappedSlot = slot;
	return load(slot, file);
}


static int
run_test()
{
	for (int i = 0; i < kModules; i++) {
		if (load(i, i) != 0)
			return 2;
	}

	// 1. Churn
	for (int wave = 0; wave < kWaves; wave++) {
		pthread_t threads[kWaveThreads];
		for (long i = 0; i < kWaveThreads; i++) {
			if (pthread_create(&threads[i], NULL, churn_thread,
					(void*)(wave + i)) != 0) {
				puts("pthread_create failed");
				return 2;
			}
		}
		for (int i = 0; i < kWaveThreads; i++)
			pthread_join(threads[i], NULL);
	}
	printf("churn: %d threads, %d modules: %ld errors, %ld without TLS "
		"block\n", kWaves * kWaveThreads, kModules, sErrors, sNullBlocks);
	long churnErrors = sErrors;
	long churnNullBlocks = sNullBlocks;

	// 2. Generation
	pthread_barrier_init(&sSwapStart, NULL, kLongThreads + 1);
	pthread_barrier_init(&sSwapDone, NULL, kLongThreads + 1);
	pthread_t threads[kLongThreads];
	for (int i = 0; i < kLongThreads; i++) {
		if (pthread_create(&threads[i], NULL, long_thread, NULL) != 0) {
			puts("pthread_create failed");
			return 2;
		}
	}
	for (int swap = 0; swap < kSwaps; swap++) {
		pthread_barrier_wait(&sSwapStart);
		if (swap_module(swap) != 0)
			return 2;
		pthread_barrier_wait(&sSwapDone);
	}
	for (int i = 0; i < kLongThreads; i++)
		pthread_join(threads[i], NULL);
	printf("generation: %d swaps, %d threads: %ld errors, %ld without TLS "
		"block\n", kSwaps, kLongThreads, sErrors - churnErrors,
		sNullBlocks - churnNullBlocks);

	int failed = sErrors != 0 || sNullBlocks != 0;
	puts(failed ? "FAIL" : "PASS");
	return failed ? 1 : 0;
}


int
main(int argc, char** argv)
{
	if (argc != 2) {
		printf("usage: %s <tls_stress_module.so>\n", argv[0]);
		return 2;
	}

	char directory[] = "/tmp/tls_stress_XXXXXX";
	if (mkdtemp(directory) == NULL) {
		perror("mkdtemp");
		return 2;
	}
	int result = 0;
	for (int i = 0; i <= kModules && result == 0; i++) {
		snprintf(sPaths[i], sizeof(sPaths[i]), "%s/module%d.so", directory, i);
		if (copy_file(argv[1], sPaths[i]) != 0)
			result = 2;
	}

	if (result == 0)
		result = run_test();

	for (int i = 0; i <= kModules; i++)
		unlink(sPaths[i]);
	rmdir(directory);
	return result;
}
