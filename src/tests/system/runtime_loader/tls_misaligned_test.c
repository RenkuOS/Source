/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*	A thread's first access to a library's TLS through __tls_get_addr(), called
	with a misaligned stack, must not fault. tls_misaligned_module.so must be
	next to the program, or its path given as the first argument.
*/


#include <dlfcn.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>


typedef int (*read_function)(void);

static read_function sRead;


static void*
reader(void* data)
{
	*(int*)data = sRead();
	return NULL;
}


int
main(int argc, char** argv)
{
	char path[1024];
	const char* slash = strrchr(argv[0], '/');
	if (argc > 1)
		snprintf(path, sizeof(path), "%s", argv[1]);
	else if (slash != NULL)
		snprintf(path, sizeof(path), "%.*s/tls_misaligned_module.so",
			(int)(slash - argv[0]), argv[0]);
	else
		snprintf(path, sizeof(path), "./tls_misaligned_module.so");

	void* module = dlopen(path, RTLD_NOW);
	if (module == NULL) {
		fprintf(stderr, "tls_misaligned_test: %s\n", dlerror());
		return 2;
	}
	sRead = (read_function)dlsym(module, "read_misaligned");
	if (sRead == NULL) {
		fprintf(stderr, "tls_misaligned_test: %s\n", dlerror());
		return 2;
	}

	// Each new thread has no TLS block for the module yet, so its first
	// access allocates one.
	for (int i = 0; i < 20; i++) {
		pthread_t thread;
		int value = 0;
		if (pthread_create(&thread, NULL, reader, &value) != 0
			|| pthread_join(thread, NULL) != 0) {
			fprintf(stderr, "tls_misaligned_test: no thread\n");
			return 2;
		}
		if (value != 42) {
			printf("FAIL: thread %d read %d, not 42\n", i, value);
			return 1;
		}
	}
	printf("PASS: 20 threads read their TLS with a misaligned stack\n");
	return 0;
}
