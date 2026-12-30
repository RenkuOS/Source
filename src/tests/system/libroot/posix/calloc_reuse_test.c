/*
 * Copyright 2026, RenkuOS contributors.
 * SPDX-License-Identifier: MIT
 */

/*!	calloc() must return zeroes also when its memory comes back from free().
	Each round mallocs a batch of blocks, dirties them, frees them in random
	order and callocs the batch again. Batches of single pages are larger than
	the heap's page cache, so pages go back to the pages allocator and are
	recycled uncleared. Runs on the main thread first (single-threaded heap),
	then on four threads, each time with a small heap and with a 32 MiB block
	held (so freed pages stay mapped instead of being unmapped and refaulted).
	Also run it with MALLOC_OPTIONS=J (more junking) and MALLOC_OPTIONS=j
	(no junking).
*/


#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>


#define THREADS		4
#define BATCH_BYTES	(16 * 1024 * 1024)
#define MAX_BATCH	1024


static const size_t kSizes[] = {
	1, 16, 100, 2048, 2049, 3000, 4095, 4096, 4097, 8192, 12288, 65536,
	1024 * 1024
};


/*!	Keeps the compiler from assuming anything about the memory at \a p,
	e.g. that calloc()ed memory is zero or that stores before free() are dead.
*/
static inline void
opaque(void* p)
{
	__asm__ __volatile__("" : : "r"(p) : "memory");
}


static uint32_t
next_random(uint32_t* state)
{
	*state = *state * 1103515245 + 12345;
	return *state >> 8;
}


static void
shuffle(void** blocks, size_t count, uint32_t* state)
{
	size_t i;
	for (i = count - 1; i > 0; i--) {
		size_t j = next_random(state) % (i + 1);
		void* tmp = blocks[i];
		blocks[i] = blocks[j];
		blocks[j] = tmp;
	}
}


/*!	Returns the number of calloc()ed blocks that were not all zero. */
static int
run_rounds(const char* label, uint32_t seed)
{
	void* blocks[MAX_BATCH];
	uint32_t state = seed;
	int failures = 0;
	size_t s, i, k;
	int round;

	for (round = 0; round < 3; round++) {
		for (s = 0; s < sizeof(kSizes) / sizeof(kSizes[0]); s++) {
			size_t size = kSizes[s];
			size_t count = BATCH_BYTES / size;
			if (count > MAX_BATCH)
				count = MAX_BATCH;

			for (i = 0; i < count; i++) {
				blocks[i] = malloc(size);
				if (blocks[i] == NULL) {
					fprintf(stderr, "%s: malloc(%zu) failed\n", label, size);
					exit(2);
				}
				memset(blocks[i], 0xa5, size);
				opaque(blocks[i]);
			}
			shuffle(blocks, count, &state);
			for (i = 0; i < count; i++)
				free(blocks[i]);

			for (i = 0; i < count; i++) {
				const unsigned char* bytes;
				blocks[i] = calloc(1, size);
				if (blocks[i] == NULL) {
					fprintf(stderr, "%s: calloc(%zu) failed\n", label, size);
					exit(2);
				}
				opaque(blocks[i]);
				bytes = blocks[i];
				for (k = 0; k < size; k++) {
					if (bytes[k] != 0) {
						if (failures < 10) {
							fprintf(stderr, "%s: round %d: calloc(%zu) "
								"block %zu: byte %zu is 0x%02x\n", label,
								round, size, i, k, bytes[k]);
						}
						failures++;
						break;
					}
				}
			}
			for (i = 0; i < count; i++) {
				memset(blocks[i], 0x5a, size);
				opaque(blocks[i]);
				free(blocks[i]);
			}
		}
	}
	return failures;
}


/*!	Runs the rounds with a small heap, then with a 32 MiB block held. */
static int
run_both_heaps(const char* label, uint32_t seed)
{
	char* big;
	int failures = run_rounds(label, seed);

	big = malloc(32 * 1024 * 1024);
	if (big == NULL) {
		fprintf(stderr, "%s: malloc(32 MiB) failed\n", label);
		exit(2);
	}
	memset(big, 1, 32 * 1024 * 1024);
	opaque(big);
	failures += run_rounds(label, seed + 1);
	free(big);
	return failures;
}


static void*
thread_entry(void* data)
{
	char label[32];
	int index = (int)(intptr_t)data;
	snprintf(label, sizeof(label), "thread %d", index);
	return (void*)(intptr_t)run_both_heaps(label, 1000 + index);
}


int
main()
{
	pthread_t threads[THREADS];
	int failures;
	int i;

	failures = run_both_heaps("main", 1);

	for (i = 0; i < THREADS; i++) {
		if (pthread_create(&threads[i], NULL, thread_entry,
				(void*)(intptr_t)i) != 0) {
			fprintf(stderr, "pthread_create failed\n");
			return 2;
		}
	}
	for (i = 0; i < THREADS; i++) {
		void* result;
		pthread_join(threads[i], &result);
		failures += (int)(intptr_t)result;
	}

	if (failures != 0) {
		printf("FAIL: %d calloc()ed blocks were not zero\n", failures);
		return 1;
	}
	printf("PASS\n");
	return 0;
}
