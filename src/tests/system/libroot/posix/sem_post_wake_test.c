/*
 * Copyright 2026, RenkuOS contributors.
 * SPDX-License-Identifier: MIT
 */


/*!	Tests that sem_post() on an unnamed semaphore does not write to the
	semaphore after it has woken the waiter. POSIX allows the waiter to
	destroy the semaphore and reuse its memory as soon as sem_wait()
	returns, as libdispatch does with semaphores on the stack.

	The main thread blocks in sem_wait() over and over, and as soon as it
	returns writes -1 to the semaphore's counter, standing in for the next
	user of that memory. Another thread posts, and reports when sem_post()
	has returned. If the counter is no longer -1 by then, sem_post() wrote
	to it after the waiter had run on.

	Usage: sem_post_wake_test [seconds [busy-threads]]
	Busy threads add load, which makes the race more likely. Exits 0 when
	no corruption was seen.
*/


#include <pthread.h>
#include <semaphore.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>


#define DEFAULT_SECONDS		10
#define POST_DELAY_SPINS	4000

static sem_t sSemaphore;
static atomic_long sRound;
static atomic_long sPosted;
static atomic_bool sStop;


static void
spin(long count)
{
	for (volatile long i = 0; i < count; i++)
		;
}


static void*
poster_thread(void* data)
{
	for (long round = 1; !atomic_load(&sStop); round++) {
		while (atomic_load_explicit(&sRound, memory_order_acquire) != round) {
			if (atomic_load(&sStop))
				return NULL;
		}

		// let the waiter block in the kernel
		spin(POST_DELAY_SPINS);
		sem_post(&sSemaphore);
		atomic_store_explicit(&sPosted, round, memory_order_release);
	}
	return NULL;
}


static void*
busy_thread(void* data)
{
	while (!atomic_load(&sStop))
		;
	return NULL;
}


int
main(int argc, char** argv)
{
	int seconds = argc > 1 ? atoi(argv[1]) : DEFAULT_SECONDS;
	int busyThreads = argc > 2 ? atoi(argv[2]) : 0;

	// a hang fails the test
	alarm(seconds + 60);

	pthread_t poster;
	if (pthread_create(&poster, NULL, poster_thread, NULL) != 0) {
		printf("FAIL: pthread_create() failed\n");
		return 1;
	}
	for (int i = 0; i < busyThreads; i++) {
		pthread_t busy;
		if (pthread_create(&busy, NULL, busy_thread, NULL) != 0) {
			printf("FAIL: pthread_create() failed\n");
			return 1;
		}
	}

	volatile int32_t* counter = &sSemaphore.u.unnamed_sem;
	long corrupted = 0;
	long round;
	struct timespec start;
	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &start);

	for (round = 1;; round++) {
		sem_init(&sSemaphore, 0, 0);
		atomic_store_explicit(&sRound, round, memory_order_release);
		sem_wait(&sSemaphore);
		*counter = -1;

		while (atomic_load_explicit(&sPosted, memory_order_acquire) != round)
			;
		if (*counter != -1) {
			corrupted++;
			printf("round %ld: sem_post() changed the counter to %d after "
				"sem_wait() returned\n", round, (int)*counter);
		}

		if ((round % 1024) == 0) {
			clock_gettime(CLOCK_MONOTONIC, &now);
			if (now.tv_sec - start.tv_sec >= seconds)
				break;
		}
	}

	atomic_store(&sStop, true);
	pthread_join(poster, NULL);

	printf("%ld rounds, %ld corrupted\n", round, corrupted);
	printf("%s\n", corrupted == 0 ? "PASS" : "FAIL");
	return corrupted == 0 ? 0 : 1;
}
