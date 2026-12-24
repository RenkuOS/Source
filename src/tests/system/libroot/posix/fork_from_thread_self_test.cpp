/*
 * Copyright 2026, RenkuOS contributors.
 * SPDX-License-Identifier: MIT
 */

/*!	fork() from a thread other than the main thread. POSIX says the child's
	only thread is a replica of the thread that called fork(), so in the child
	pthread_self() must still return that thread's pthread_t, and its
	thread-specific data must still be there. The child got a user_thread
	without a pthread pointer, so pthread_self() fell back to the main
	thread's pthread_t and pthread_getspecific() read the main thread's
	values. CPython keys its threading module on pthread_self(), so after such
	a fork it took the forking thread for the main thread and joining the real
	main thread blocked forever (test_threading's
	test_3_join_in_forked_from_thread).
	Exits with 0 on success.
*/


#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include <OS.h>


static pthread_t sMainThread;
static pthread_key_t sKey;
static int sMainValue;
static int sWorkerValue;


static int
check_child(pthread_t worker)
{
	int failures = 0;
	pthread_t self = pthread_self();

	if (!pthread_equal(self, worker)) {
		printf("FAIL: pthread_self() in the child is %p, the forking thread "
			"was %p\n", (void*)self, (void*)worker);
		failures++;
	}
	if (pthread_equal(self, sMainThread)) {
		printf("FAIL: pthread_self() in the child is the parent's main "
			"thread %p\n", (void*)sMainThread);
		failures++;
	}

	void* value = pthread_getspecific(sKey);
	if (value != &sWorkerValue) {
		printf("FAIL: pthread_getspecific() in the child is %p, expected the "
			"forking thread's %p (main thread's is %p)\n", value,
			(void*)&sWorkerValue, (void*)&sMainValue);
		failures++;
	}

	// The child's pthread_t must describe this thread.
	if (get_pthread_thread_id(self) != find_thread(NULL)) {
		printf("FAIL: get_pthread_thread_id(pthread_self()) is %" B_PRId32
			", find_thread(NULL) is %" B_PRId32 "\n",
			get_pthread_thread_id(self), find_thread(NULL));
		failures++;
	}

	fflush(stdout);
	return failures;
}


static void*
worker(void* arg)
{
	pthread_t self = pthread_self();
	pthread_setspecific(sKey, &sWorkerValue);

	pid_t child = fork();
	if (child < 0) {
		printf("FAIL: fork(): %s\n", strerror(errno));
		return (void*)1;
	}
	if (child == 0)
		_exit(check_child(self) == 0 ? 0 : 1);

	int status;
	if (waitpid(child, &status, 0) != child) {
		printf("FAIL: waitpid(): %s\n", strerror(errno));
		return (void*)1;
	}
	if (!WIFEXITED(status) || WEXITSTATUS(status) != 0)
		return (void*)1;

	// The parent's view must not have changed either.
	if (!pthread_equal(pthread_self(), self)
		|| pthread_getspecific(sKey) != &sWorkerValue) {
		printf("FAIL: the forking thread's identity changed in the parent\n");
		return (void*)1;
	}
	return NULL;
}


int
main()
{
	sMainThread = pthread_self();
	if (pthread_key_create(&sKey, NULL) != 0) {
		printf("FAIL: pthread_key_create()\n");
		return 1;
	}
	pthread_setspecific(sKey, &sMainValue);

	// fork() from the main thread: the child keeps the main thread's identity.
	pid_t child = fork();
	if (child == 0) {
		_exit(pthread_equal(pthread_self(), sMainThread)
			&& pthread_getspecific(sKey) == &sMainValue ? 0 : 1);
	}
	int status;
	if (child < 0 || waitpid(child, &status, 0) != child
		|| !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
		printf("FAIL: fork() from the main thread\n");
		return 1;
	}

	// fork() from another thread.
	pthread_t thread;
	if (pthread_create(&thread, NULL, worker, NULL) != 0) {
		printf("FAIL: pthread_create()\n");
		return 1;
	}
	void* result;
	pthread_join(thread, &result);
	if (result != NULL)
		return 1;

	printf("PASS\n");
	return 0;
}
