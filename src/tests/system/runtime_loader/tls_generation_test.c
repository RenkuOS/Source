/* SPDX-License-Identifier: MIT */
/*
 * Build two independent copies of tls_generation_module.c as shared libraries,
 * then run this test with their paths. All dlclose calls occur after joining
 * the workers; no thread executes code from an unloaded image.
 * With a third argument "add-on", the second library is loaded and unloaded
 * with load_add_on() and unload_add_on() instead of dlopen() and dlclose().
 */
#include <dlfcn.h>
#include <image.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef void* (*store_function)(unsigned long);
typedef unsigned long (*read_function)(void**);

enum { kThreadCount = 8, kRoundCount = 100 };
static store_function sStore;
static read_function sRead;
static pthread_barrier_t sBarrier;
static int sUseAddOn;

struct result {
	unsigned long expected;
	unsigned long actual;
	void* first;
	void* second;
};

static void*
worker(void* cookie)
{
	struct result* result = cookie;
	// This write must be the thread's first access to dynamic TLS. A read
	// first would hide the bug by consuming the erroneous reinitialization.
	result->first = sStore(result->expected);
	pthread_barrier_wait(&sBarrier);
	result->actual = sRead(&result->second);
	return NULL;
}

static void*
open_module(const char* path)
{
	void* image = dlopen(path, RTLD_NOW | RTLD_LOCAL);
	if (image == NULL) {
		fprintf(stderr, "dlopen: %s\n", dlerror());
		exit(2);
	}
	return image;
}

/*!	Loads the library at \a path like open_module(), or as an add-on, and sets
	sStore and sRead to its functions.
*/
static void*
open_tested_module(const char* path)
{
	if (!sUseAddOn) {
		void* image = open_module(path);
		sStore = (store_function)dlsym(image, "store_value");
		sRead = (read_function)dlsym(image, "read_value");
		return image;
	}

	image_id id = load_add_on(path);
	if (id < 0
		|| get_image_symbol(id, "store_value", B_SYMBOL_TYPE_TEXT,
			(void**)&sStore) != B_OK
		|| get_image_symbol(id, "read_value", B_SYMBOL_TYPE_TEXT,
			(void**)&sRead) != B_OK) {
		fprintf(stderr, "load_add_on %s failed\n", path);
		exit(2);
	}
	return (void*)(addr_t)id;
}

static int
close_tested_module(void* image)
{
	if (!sUseAddOn)
		return dlclose(image);
	return unload_add_on((image_id)(addr_t)image) == B_OK ? 0 : -1;
}

int
main(int argc, char** argv)
{
	if (argc != 3 && (argc != 4 || strcmp(argv[3], "add-on") != 0)) {
		fprintf(stderr, "usage: %s liba.so libb.so [add-on]\n", argv[0]);
		return 2;
	}
	sUseAddOn = argc == 4;
	void* a = open_module(argv[1]);
	store_function storeA = (store_function)dlsym(a, "store_value");
	read_function readA = (read_function)dlsym(a, "read_value");
	if (storeA == NULL || readA == NULL)
		return 2;
	void* addressA = storeA(987654);
	void* b = open_tested_module(argv[2]);
	int checks = 0;
	int failures = 0;
	if (pthread_barrier_init(&sBarrier, NULL, kThreadCount) != 0)
		return 2;
	for (int round = 0; round < kRoundCount; round++) {
		// Advance the generation and reuse a DSO slot before first TLS access
		// in each new worker. The main thread keeps its existing vector.
		if (close_tested_module(b) != 0)
			return 2;
		b = open_tested_module(argv[2]);
		if (sStore == NULL || sRead == NULL)
			return 2;
		pthread_t threads[kThreadCount];
		struct result results[kThreadCount];
		for (int i = 0; i < kThreadCount; i++) {
			results[i].expected = 1234567 + round * kThreadCount + i;
			if (pthread_create(&threads[i], NULL, worker, &results[i]) != 0)
				return 2;
		}
		for (int i = 0; i < kThreadCount; i++) {
			if (pthread_join(threads[i], NULL) != 0)
				return 2;
			checks += 2;
			failures += results[i].actual != results[i].expected;
			failures += results[i].first != results[i].second;
		}
		void* address;
		// A retained DSO's contents must survive other images' unloads.
		unsigned long valueA = readA(&address);
		checks += 2;
		failures += valueA != 987654;
		failures += address != addressA;
		// Reusing B's slot must invalidate the main thread's previous value.
		checks++;
		failures += sRead(&address) != 17;
		sStore(7654321);
		checks++;
		failures += sRead(&address) != 7654321;
	}

	pthread_barrier_destroy(&sBarrier);
	close_tested_module(b);
	dlclose(a);
	printf("%s checks=%d failures=%d rounds=%d threads=%d%s\n",
		failures == 0 ? "PASS" : "FAIL", checks, failures, kRoundCount,
		kThreadCount, sUseAddOn ? " add-on" : "");
	return failures != 0;
}
