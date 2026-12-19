/* SPDX-License-Identifier: MIT */
/*
 * Loads that fail must not leave TLS blocks behind that a later module reuses.
 * Usage: tls_failed_load_test pre.so bad.so good.so
 *
 * bad.so needs a symbol that nothing defines, and depends on a library whose
 * initializer uses its own TLS. Loading bad.so fails, and runtime_loader
 * unloads both itself, without dlclose(), freeing their TLS module indices.
 * good.so, loaded afterwards, can reuse them: every thread must see its
 * initial value there. No initializer of the failed load may have run (else
 * the calling thread would hold a block for a freed module index). Nothing
 * is unloaded with dlclose() before the checks.
 */
#include <dlfcn.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>

typedef long (*read_function)(void);
typedef void (*write_function)(long);

enum { kFailedLoads = 20, kThreadCount = 4 };

static read_function sGoodRead;
static write_function sGoodWrite;
static int sFailures;
static pthread_mutex_t sLock = PTHREAD_MUTEX_INITIALIZER;

static void
check(const char* what, long actual, long expected)
{
	if (actual == expected)
		return;
	printf("%s: %ld, expected %ld\n", what, actual, expected);
	pthread_mutex_lock(&sLock);
	sFailures++;
	pthread_mutex_unlock(&sLock);
}

static void*
worker(void* cookie)
{
	long tag = (long)cookie;
	check("worker initial value", sGoodRead(), 17);
	sGoodWrite(tag);
	check("worker value", sGoodRead(), tag);
	return NULL;
}

static int
fail_loads(const char* path)
{
	for (int i = 0; i < kFailedLoads; i++) {
		if (dlopen(path, RTLD_NOW | RTLD_LOCAL) != NULL) {
			fprintf(stderr, "dlopen %s succeeded\n", path);
			return -1;
		}
	}
	return 0;
}

int
main(int argc, char** argv)
{
	if (argc != 4) {
		fprintf(stderr, "usage: %s pre.so bad.so good.so\n", argv[0]);
		return 2;
	}

	// The main thread gets a dynamic thread vector and a block first.
	void* pre = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
	if (pre == NULL) {
		fprintf(stderr, "dlopen: %s\n", dlerror());
		return 2;
	}
	read_function preRead = (read_function)dlsym(pre, "tls_failed_load_read");
	write_function preWrite
		= (write_function)dlsym(pre, "tls_failed_load_write");
	if (preRead == NULL || preWrite == NULL)
		return 2;
	preWrite(5);

	if (fail_loads(argv[2]) != 0)
		return 2;
	check("initializers run by failed loads", getenv("TLS_FAILED_LOAD_INIT_RAN")
		!= NULL, 0);

	void* good = dlopen(argv[3], RTLD_NOW | RTLD_LOCAL);
	if (good == NULL) {
		fprintf(stderr, "dlopen: %s\n", dlerror());
		return 2;
	}
	sGoodRead = (read_function)dlsym(good, "tls_failed_load_read");
	sGoodWrite = (write_function)dlsym(good, "tls_failed_load_write");
	if (sGoodRead == NULL || sGoodWrite == NULL)
		return 2;

	check("main initial value", sGoodRead(), 17);
	sGoodWrite(7654321);
	pthread_t threads[kThreadCount];
	for (long i = 0; i < kThreadCount; i++) {
		if (pthread_create(&threads[i], NULL, worker, (void*)(1000 + i)) != 0)
			return 2;
	}
	for (int i = 0; i < kThreadCount; i++)
		pthread_join(threads[i], NULL);

	// More failed loads while good.so holds its index.
	if (fail_loads(argv[2]) != 0)
		return 2;
	check("main value", sGoodRead(), 7654321);
	check("main value in pre.so", preRead(), 5);

	printf("%s failures=%d\n", sFailures == 0 ? "PASS" : "FAIL", sFailures);
	return sFailures != 0;
}
