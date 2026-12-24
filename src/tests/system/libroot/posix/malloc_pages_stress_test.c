/*
 * Copyright 2026, RenkuOS contributors.
 * SPDX-License-Identifier: MIT
 */

/*!	Four threads allocate and free blocks of page sizes (and some small and
	large ones) in random order, keeping up to 2048 blocks each alive, so that
	pages go back and forth between malloc's page caches and the pages
	allocator. Every block is filled with a pattern unique to it and checked
	before it is freed: two live blocks sharing memory, or a block changing
	while alive, fail the test. Some blocks are passed through a shared
	exchange and freed by another thread. calloc()ed blocks are checked to
	be zero.
*/


#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>


#define THREADS		4
#define SLOTS		2048
#define ROUNDS		100000
#define EXCHANGE	256


struct block {
	uint32_t*	data;
	size_t		words;
	uint32_t	tag;
};

static struct block sExchange[EXCHANGE];
static pthread_mutex_t sExchangeLock = PTHREAD_MUTEX_INITIALIZER;
static int sFailures;


static uint32_t
next_random(uint32_t* state)
{
	*state = *state * 1103515245 + 12345;
	return *state >> 8;
}


static size_t
random_size(uint32_t* state)
{
	uint32_t r = next_random(state) % 100;
	if (r < 50)
		return 4096;
	if (r < 70)
		return 4096 * (2 + next_random(state) % 7);
	if (r < 85)
		return 2048 + next_random(state) % 2048;
	if (r < 95)
		return 16 + next_random(state) % 1000;
	if (r < 99)
		return 4096 * (16 + next_random(state) % 100);
	// Larger than the pages allocator's largest shared chunk
	return 4096 * (513 + next_random(state) % 64);
}


static void
fill(struct block* b)
{
	size_t i;
	for (i = 0; i < b->words; i++)
		b->data[i] = b->tag ^ (uint32_t)i;
}


static void
check_and_free(struct block* b, const char* who)
{
	size_t i;
	for (i = 0; i < b->words; i++) {
		if (b->data[i] != (b->tag ^ (uint32_t)i)) {
			fprintf(stderr, "%s: block %p tag %#x word %zu is %#x\n", who,
				b->data, b->tag, i, b->data[i]);
			__atomic_add_fetch(&sFailures, 1, __ATOMIC_RELAXED);
			break;
		}
	}
	free(b->data);
	b->data = NULL;
}


static void
allocate(struct block* b, uint32_t* state, uint32_t tag, const char* who)
{
	size_t size = random_size(state);
	int zeroed = next_random(state) % 4 == 0;
	size_t i;

	b->data = zeroed ? calloc(1, size) : malloc(size);
	if (b->data == NULL) {
		fprintf(stderr, "%s: allocating %zu bytes failed\n", who, size);
		exit(2);
	}
	b->words = size / sizeof(uint32_t);
	b->tag = tag;
	if (zeroed) {
		for (i = 0; i < b->words; i++) {
			if (b->data[i] != 0) {
				fprintf(stderr, "%s: calloc(%zu) word %zu is %#x\n", who,
					size, i, b->data[i]);
				__atomic_add_fetch(&sFailures, 1, __ATOMIC_RELAXED);
				break;
			}
		}
	}
	fill(b);
}


static void*
thread_entry(void* data)
{
	struct block* blocks = calloc(SLOTS, sizeof(struct block));
	int index = (int)(intptr_t)data;
	uint32_t state = 1234 + index;
	char who[16];
	long round;
	int i;

	snprintf(who, sizeof(who), "thread %d", index);
	for (round = 0; round < ROUNDS; round++) {
		struct block* b = &blocks[next_random(&state) % SLOTS];
		uint32_t tag = ((uint32_t)index << 28) | (uint32_t)round;

		if (b->data == NULL) {
			allocate(b, &state, tag, who);
			continue;
		}
		if (next_random(&state) % 4 != 0) {
			check_and_free(b, who);
			continue;
		}

		// Swap the block with a random exchange slot and free what was
		// there, which most often another thread allocated.
		{
			struct block* slot = &sExchange[next_random(&state) % EXCHANGE];
			struct block old;
			pthread_mutex_lock(&sExchangeLock);
			old = *slot;
			*slot = *b;
			pthread_mutex_unlock(&sExchangeLock);
			b->data = NULL;
			if (old.data != NULL)
				check_and_free(&old, who);
		}
	}

	for (i = 0; i < SLOTS; i++) {
		if (blocks[i].data != NULL)
			check_and_free(&blocks[i], who);
	}
	free(blocks);
	return NULL;
}


int
main()
{
	pthread_t threads[THREADS];
	int i;

	for (i = 0; i < THREADS; i++) {
		if (pthread_create(&threads[i], NULL, thread_entry,
				(void*)(intptr_t)i) != 0) {
			fprintf(stderr, "pthread_create failed\n");
			return 2;
		}
	}
	for (i = 0; i < THREADS; i++)
		pthread_join(threads[i], NULL);

	for (i = 0; i < EXCHANGE; i++) {
		if (sExchange[i].data != NULL)
			check_and_free(&sExchange[i], "main");
	}

	if (sFailures != 0) {
		printf("FAIL: %d corrupted blocks\n", sFailures);
		return 1;
	}
	printf("PASS\n");
	return 0;
}
