/*
 * Copyright 2027, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	Checks what the bcm2711_rng driver makes of the values of the generator's
	registers. Without kernel dependencies, so it can also be built on the host:
	  g++ -fsanitize=address,undefined \
		-I src/add-ons/kernel/busses/random/bcm2711_rng \
		src/tests/add-ons/kernel/busses/random/rng200_test.cpp
*/


#include <stdio.h>

#include "rng200.h"


static int sFailures = 0;


#define CHECK(condition) \
	do { \
		if (!(condition)) { \
			printf("FAIL: line %d: %s\n", __LINE__, #condition); \
			sFailures++; \
		} \
	} while (false)


static void
test_board()
{
	CHECK(rng200_is_bcm2711_board(0xc03115));	// Pi 4, 4 GB
	CHECK(rng200_is_bcm2711_board(0xc03130));	// Pi 400
	CHECK(!rng200_is_bcm2711_board(0xa02082));	// Pi 3
	CHECK(!rng200_is_bcm2711_board(0xc04170));	// Pi 5
	CHECK(!rng200_is_bcm2711_board(0xc0b115));	// all 4 bits count
	CHECK(!rng200_is_bcm2711_board(0x3115));	// not a new-style code
	CHECK(!rng200_is_bcm2711_board(0));
}


static void
test_registers()
{
	CHECK(RNG200_CTRL_ENABLE == 0x7fff);

	CHECK(!rng200_health_failed(0));
	CHECK(!rng200_health_failed(~((1u << 5) | (1u << 31))));
	CHECK(rng200_health_failed(1u << 5));
	CHECK(rng200_health_failed(1u << 31));

	CHECK(rng200_words_ready(0x3ffff, 16, 8) == 0);
	CHECK(rng200_words_ready(0x40000, 16, 8) == 8);
	CHECK(rng200_words_ready(0xffffffff, 16, 8) == 8);
	CHECK(rng200_words_ready(0x40000, 0, 8) == 0);
	CHECK(rng200_words_ready(0x40000, 1, 8) == 0);
	CHECK(rng200_words_ready(0x40000, 2, 8) == 2);
	CHECK(rng200_words_ready(0x40000, 7, 8) == 6);
	CHECK(rng200_words_ready(0x40000, 0xff, 8) == 8);
	// only the low byte is the count
	CHECK(rng200_words_ready(0x40000, 0xffffff00, 8) == 0);
	CHECK(rng200_words_ready(0x40000, 0x104, 8) == 4);
}


static void
test_stuck()
{
	const uint32_t good[] = { 1, 2, 2, 3, 2, 2, 1, 1 };
	const uint32_t zeros[8] = {};
	const uint32_t middle[] = { 1, 7, 7, 7, 2, 3, 4, 5 };
	const uint32_t pair[] = { 9, 9 };
	const uint32_t other[] = { 9, 8 };

	rng200_repeats repeats = {};
	CHECK(!rng200_is_stuck(&repeats, good, 8));
	CHECK(!rng200_is_stuck(&repeats, good, 0));

	repeats = {};
	CHECK(!rng200_is_stuck(&repeats, zeros, 2));
	CHECK(rng200_is_stuck(&repeats, zeros, 1));

	repeats = {};
	CHECK(rng200_is_stuck(&repeats, zeros, 8));
	// for as long as it goes on
	for (int i = 0; i < 100; i++)
		CHECK(rng200_is_stuck(&repeats, zeros, 2));
	// and not longer
	CHECK(!rng200_is_stuck(&repeats, good, 8));

	repeats = {};
	CHECK(rng200_is_stuck(&repeats, middle, 8));

	// across calls
	repeats = {};
	CHECK(!rng200_is_stuck(&repeats, pair, 2));
	CHECK(rng200_is_stuck(&repeats, other, 2));

	// the count neither wraps around nor goes on forever
	repeats.word = 9;
	repeats.count = RNG200_STUCK_WORDS;
	CHECK(rng200_is_stuck(&repeats, pair, 2));
	CHECK(repeats.count == RNG200_STUCK_WORDS);
}


int
main()
{
	test_board();
	test_registers();
	test_stuck();

	if (sFailures == 0)
		printf("PASS\n");
	return sFailures == 0 ? 0 : 1;
}
