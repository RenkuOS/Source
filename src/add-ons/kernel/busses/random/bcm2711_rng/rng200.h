/*
 * Copyright 2027, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */
#ifndef RNG200_H
#define RNG200_H


/*!	Registers of the Broadcom RNG200 random number generator, and the checks
	of what they return. Without kernel dependencies, so that the host test
	(src/tests/add-ons/kernel/busses/random/rng200_test.cpp) runs the same
	code.

	There is no public data sheet. The values are from
	[E] EDK2, edk2-platforms ebbff00c9f: Bcm2838Rng.h and Bcm2838RngDxe.c,
		the driver of the Raspberry Pi 4 UEFI firmware (BSD-2-Clause-Patent)
	[N] NetBSD 307e8f9d65: sys/dev/ic/rng200reg.h, rng200.c (BSD-2-Clause)
*/


#include <stdint.h>


#define RNG200_CTRL					0x00	// [E] [N]
#define RNG200_RNG_RESET			0x04	// [N]
#define RNG200_RBG_RESET			0x08	// [N]
#define RNG200_BIT_COUNT			0x0c	// [E]
#define RNG200_BIT_COUNT_THRESHOLD	0x10	// [E]
#define RNG200_INT_STATUS			0x18	// [E] [N]
#define RNG200_FIFO_DATA			0x20	// [E] [N]
#define RNG200_FIFO_COUNT			0x24	// [E] [N]

#define RNG200_CTRL_ENABLE_MASK		0x1fff	// [E] [N]
// All enable bits and a sample rate divisor of 3, about 1 Mbit/s [E]. The BSDs
// don't agree on which single bit enables the generator.
#define RNG200_CTRL_ENABLE			(RNG200_CTRL_ENABLE_MASK | (3 << 13))
#define RNG200_RESET				0x1		// [N], both reset registers
#define RNG200_STATUS_NIST_FAIL		(1u << 5)	// [N]
#define RNG200_STATUS_MASTER_FAIL	(1u << 31)	// [N]
#define RNG200_FIFO_COUNT_MASK		0xff	// [E] [N]
// The FIFO stays empty until this many bits were generated [E].
#define RNG200_WARMUP_BITS			0x40000

// Equal words in a row that mean the output is stuck. Good output has three
// about once in 2^64 words.
#define RNG200_STUCK_WORDS			3


/*!	The last word read, and how many times in a row it was. */
struct rng200_repeats {
	uint32_t	word;
	uint32_t	count;
};


/*!	Whether the board revision the VideoCore firmware reports is that of a
	BCM2711: bit 23 marks the new-style codes, whose bits 15:12 are the
	processor ("Raspberry Pi revision codes", Raspberry Pi documentation).
*/
static inline bool
rng200_is_bcm2711_board(uint32_t revision)
{
	return (revision & (1u << 23)) != 0 && ((revision >> 12) & 0xf) == 3;
}


/*!	Whether the generator's own health tests failed. */
static inline bool
rng200_health_failed(uint32_t status)
{
	return (status & (RNG200_STATUS_NIST_FAIL | RNG200_STATUS_MASTER_FAIL))
		!= 0;
}


/*!	How many words to read now: what the FIFO has, at most \a max, in pairs
	because the random pool takes 64 bits at a time. None during the warm-up.
*/
static inline uint32_t
rng200_words_ready(uint32_t bitCount, uint32_t fifoCount, uint32_t max)
{
	if (bitCount < RNG200_WARMUP_BITS)
		return 0;

	uint32_t words = fifoCount & RNG200_FIFO_COUNT_MASK;
	return (words < max ? words : max) & ~1u;
}


/*!	Whether the output is stuck after \a count more \a words. \a repeats goes
	on from call to call, and starts out zeroed.
*/
static inline bool
rng200_is_stuck(rng200_repeats* repeats, const uint32_t* words, uint32_t count)
{
	bool stuck = false;
	for (uint32_t i = 0; i < count; i++) {
		if (words[i] != repeats->word) {
			repeats->word = words[i];
			repeats->count = 0;
		}
		// must not wrap around
		if (repeats->count < RNG200_STUCK_WORDS)
			repeats->count++;
		stuck |= repeats->count >= RNG200_STUCK_WORDS;
	}
	return stuck;
}


#endif	// RNG200_H
