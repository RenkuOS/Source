/*
 * Copyright 2013 Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *		Paweł Dziepak, pdziepak@quarnos.org
 */


#include <util/Random.h>

#include <OS.h>

#if defined(_KERNEL_MODE) && (defined(__i386__) || defined(__x86_64__))
#	include <KernelExport.h>
#	include <arch_cpu.h>
#	define HARDWARE_RANDOM_X86
#endif


static uint32	sFastLast	= 0;
static uint32	sLast		= 0;
static uint32	sSecureLast	= 0;
static uint32	sSecurePool[2];
	// entropy from secure_random_add_entropy()


#ifdef HARDWARE_RANDOM_X86


// The instructions are written as bytes: the gcc2 assembler doesn't know them.
// They set the carry flag when the value is valid.

static inline bool
rdrand32(uint32& value)
{
	uint8 ok;
	asm volatile(".byte 0x0f, 0xc7, 0xf0; setc %1"	// rdrand %eax
		: "=a" (value), "=q" (ok) : : "cc");
	return ok != 0;
}


static inline bool
rdseed32(uint32& value)
{
	uint8 ok;
	asm volatile(".byte 0x0f, 0xc7, 0xf8; setc %1"	// rdseed %eax
		: "=a" (value), "=q" (ok) : : "cc");
	return ok != 0;
}


enum {
	kHardwareRandomChecked	= 0x1,
	kRdrandUsable			= 0x2,
	kRdseedUsable			= 0x4
};

static int32 sHardwareRandomState = 0;
	// 0: not checked yet, else kHardwareRandomChecked and the usable ones


static bool
values_change(bool (*read)(uint32&))
{
	uint32 first = 0;
	int valid = 0;
	for (int i = 0; i < 32 && valid < 9; i++) {
		uint32 value;
		if (!read(value))
			continue;
		if (valid++ == 0)
			first = value;
		else if (value != first)
			return true;
	}
	return false;
}


static int32
hardware_random_state()
{
	int32 state = atomic_get(&sHardwareRandomState);
	if (state != 0)
		return state;

	// Some CPUs return the same value and report success: some AMD CPUs all
	// ones after a resume with old firmware, the 32 bit RDSEED of some Zen 5
	// CPUs zero (AMD-SB-7055). Don't use an instruction whose values never
	// change. This runs once, at the first use during boot; it can't see a
	// CPU that only starts doing it later. The callers also drop each zero
	// RDSEED and all-ones result.
	state = kHardwareRandomChecked;
	if (x86_check_feature(IA32_FEATURE_EXT_RDRND, FEATURE_EXT)) {
		if (values_change(rdrand32))
			state |= kRdrandUsable;
		else
			dprintf("random: RDRAND gives no changing values, not using it\n");
	}
	if (x86_check_feature(IA32_FEATURE_RDSEED, FEATURE_7_EBX)) {
		if (values_change(rdseed32))
			state |= kRdseedUsable;
		else
			dprintf("random: RDSEED gives no changing values, not using it\n");
	}

	atomic_set(&sHardwareRandomState, state);
	return state;
}


static bool
hardware_random_works()
{
	return (hardware_random_state() & (kRdrandUsable | kRdseedUsable)) != 0;
}


static bool
hardware_random32(uint32& value, bool seed)
{
	int32 state = hardware_random_state();

	// RDSEED returns values straight from the entropy source, which suits
	// seeding, but fails while that is drained. A zero is dropped: the 32 bit
	// RDSEED of some Zen 5 CPUs returns it with success, and a real one comes
	// once in 2^32 values. RDRAND comes from a generator the source reseeds,
	// and is faster; Intel recommends 10 tries.
	if (seed && (state & kRdseedUsable) != 0) {
		for (int i = 0; i < 4; i++) {
			if (rdseed32(value) && value != 0)
				return true;
		}
	}

	if ((state & kRdrandUsable) != 0) {
		for (int i = 0; i < 10; i++) {
			if (rdrand32(value))
				return true;
		}
	}

	return false;
}


#endif	// HARDWARE_RANDOM_X86


// MD4 helper definitions, based on RFC 1320
#define F(x, y, z)	(((x) & (y)) | (~(x) & (z)))
#define G(x, y, z)	(((x) & (y)) | ((x) & (z)) | ((y) & (z)))
#define H(x, y, z)	((x) ^ (y) ^ (z))

#define STEP(f, a, b, c, d, xk, s)	\
	(a += f((b), (c), (d)) + (xk), a = (a << (s)) | (a >> (32 - (s))))


// MD4 based hash function. Simplified in order to improve performance.
static uint32
hash(uint32* data)
{
		const uint32 kMD4Round2 = 0x5a827999;
		const uint32 kMD4Round3 = 0x6ed9eba1;

		uint32 a = 0x67452301;
		uint32 b = 0xefcdab89;
		uint32 c = 0x98badcfe;
		uint32 d = 0x10325476;

		STEP(F, a, b, c, d, data[0], 3);
		STEP(F, d, a, b, c, data[1], 7);
		STEP(F, c, d, a, b, data[2], 11);
		STEP(F, b, c, d, a, data[3], 19);
		STEP(F, a, b, c, d, data[4], 3);
		STEP(F, d, a, b, c, data[5], 7);
		STEP(F, c, d, a, b, data[6], 11);
		STEP(F, b, c, d, a, data[7], 19);

		STEP(G, a, b, c, d, data[1] + kMD4Round2, 3);
		STEP(G, d, a, b, c, data[5] + kMD4Round2, 5);
		STEP(G, c, d, a, b, data[6] + kMD4Round2, 9);
		STEP(G, b, c, d, a, data[2] + kMD4Round2, 13);
		STEP(G, a, b, c, d, data[3] + kMD4Round2, 3);
		STEP(G, d, a, b, c, data[7] + kMD4Round2, 5);
		STEP(G, c, d, a, b, data[4] + kMD4Round2, 9);
		STEP(G, b, c, d, a, data[0] + kMD4Round2, 13);

		STEP(H, a, b, c, d, data[1] + kMD4Round3, 3);
		STEP(H, d, a, b, c, data[6] + kMD4Round3, 9);
		STEP(H, c, d, a, b, data[5] + kMD4Round3, 11);
		STEP(H, b, c, d, a, data[2] + kMD4Round3, 15);
		STEP(H, a, b, c, d, data[3] + kMD4Round3, 3);
		STEP(H, d, a, b, c, data[4] + kMD4Round3, 9);
		STEP(H, c, d, a, b, data[7] + kMD4Round3, 11);
		STEP(H, b, c, d, a, data[0] + kMD4Round3, 15);

		return b;
}


// In the following functions there are race conditions when many threads
// attempt to update static variable last. However, since such conflicts
// are non-deterministic it is not a big problem.


// A simple linear congruential generator
unsigned int
fast_random_value()
{
	if (sFastLast == 0)
		sFastLast = system_time();

	uint32 random = sFastLast * 1103515245 + 12345;
	sFastLast = random;
	return (random >> 16) & 0x7fff;
}


// Taken from "Random number generators: good ones are hard to find",
// Park and Miller, Communications of the ACM, vol. 31, no. 10,
// October 1988, p. 1195.
unsigned int
random_value()
{
	if (sLast == 0)
		sLast = system_time();

	uint32 hi = sLast / 127773;
	uint32 lo = sLast % 127773;

	int32 random = 16807 * lo - 2836 * hi;
	if (random <= 0)
		random += MAX_RANDOM_VALUE;
	sLast = random;
	return random % (MAX_RANDOM_VALUE + 1);
}


unsigned int
secure_random_value()
{
	static int32 count = 0;

	// The other inputs can be guessed, so mix in the CPU's random number
	// generator (from the first call, which picks the stack protector's
	// value) and what the random driver passed in once it was up. One RDRAND
	// is enough for 32 bits of result, and much cheaper than RDSEED.
	uint32 hardware = 0;
#ifdef HARDWARE_RANDOM_X86
	if (hardware_random_works())
		hardware_random32(hardware, false);
#endif

	uint32 data[8];
	data[0] = atomic_add(&count, 1);
	data[1] = system_time();
	data[2] = find_thread(NULL);
	data[3] = smp_get_current_cpu();
	data[4] = real_time_clock();
	data[5] = sFastLast ^ sSecurePool[0] ^ hardware;
	data[6] = sLast ^ sSecurePool[1];
	data[7] = sSecureLast;

	uint32 random = hash(data);
	sSecureLast = random;
	return random;
}


/*!	Mixes \a value into the state of secure_random_value(). The random driver
	passes values from its generator and from hardware entropy sources.
	Doesn't block or lock: like above, a concurrent update may get lost.
*/
void
secure_random_add_entropy(uint64 value)
{
	uint32 data[8];
	data[0] = sSecurePool[0];
	data[1] = sSecurePool[1];
	data[2] = (uint32)value;
	data[3] = (uint32)(value >> 32);
	data[4] = system_time();
	data[5] = sSecureLast;
	data[6] = 0;
	data[7] = 0;

	uint32 first = hash(data);
	data[7] = 1;
	uint32 second = hash(data);

	sSecurePool[0] = first;
	sSecurePool[1] = second;
}


/*!	Gets 64 bits from the CPU's random number instructions, if it has working
	ones. Never blocks. Meant to be mixed with other sources, not used alone.
*/
bool
hardware_random_value(uint64* _value)
{
#ifdef HARDWARE_RANDOM_X86
	if (!hardware_random_works())
		return false;

	uint32 low, high;
	if (!hardware_random32(low, true) || !hardware_random32(high, true))
		return false;
	if (low == 0xffffffff && high == 0xffffffff)
		return false;

	*_value = (uint64)high << 32 | low;
	return true;
#else
	(void)_value;
	return false;
#endif
}
