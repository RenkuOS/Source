/*
 * Copyright 2026, Errata contributors.
 *
 * SPDX-License-Identifier: MIT
 */

/*
 * atomic64_builtins_test [seconds]
 *
 * The 32-bit x86 kernel has its own 64-bit __atomic_*() library functions
 * (src/system/kernel/lib/arch/x86/atomic64_builtins.S), as it is built
 * without the x87 and SSE instructions the compiler would use. This links
 * that file and checks every function: the values, with carries between the
 * two halves, and that they are atomic while threads on other CPUs change
 * the same variable.
 */


#include <OS.h>

#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>


/* By their symbols: under these names the compiler knows built-in functions,
   which it would expand inline. */
#define ATOMIC64(name)	__asm__("__atomic_" #name "_8")

extern uint64_t library_load(const volatile void* pointer, int order)
	ATOMIC64(load);
extern void library_store(volatile void* pointer, uint64_t value, int order)
	ATOMIC64(store);
extern uint64_t library_exchange(volatile void* pointer, uint64_t value,
	int order) ATOMIC64(exchange);
extern bool library_compare_exchange(volatile void* pointer, void* expected,
	uint64_t desired, int successOrder, int failureOrder)
	ATOMIC64(compare_exchange);

#define DECLARE_OPERATION(name)	\
	extern uint64_t library_ ## name(volatile void* pointer, uint64_t value,	\
		int order) ATOMIC64(name);
DECLARE_OPERATION(fetch_add)
DECLARE_OPERATION(fetch_sub)
DECLARE_OPERATION(fetch_and)
DECLARE_OPERATION(fetch_or)
DECLARE_OPERATION(fetch_xor)
DECLARE_OPERATION(fetch_nand)
DECLARE_OPERATION(add_fetch)
DECLARE_OPERATION(sub_fetch)
DECLARE_OPERATION(and_fetch)
DECLARE_OPERATION(or_fetch)
DECLARE_OPERATION(xor_fetch)
DECLARE_OPERATION(nand_fetch)


static int sFailures;


static void
expect(const char* what, uint64_t found, uint64_t expected)
{
	if (found == expected)
		return;
	printf("%s: found 0x%016llx, expected 0x%016llx\n", what,
		(unsigned long long)found, (unsigned long long)expected);
	sFailures++;
}


// #pragma mark - values


typedef uint64_t (*operation_function)(volatile void* pointer, uint64_t value,
	int order);

static uint64_t compute_add(uint64_t a, uint64_t b) { return a + b; }
static uint64_t compute_sub(uint64_t a, uint64_t b) { return a - b; }
static uint64_t compute_and(uint64_t a, uint64_t b) { return a & b; }
static uint64_t compute_or(uint64_t a, uint64_t b) { return a | b; }
static uint64_t compute_xor(uint64_t a, uint64_t b) { return a ^ b; }
static uint64_t compute_nand(uint64_t a, uint64_t b) { return ~(a & b); }

static const struct {
	const char*			name;
	operation_function	fetchFirst;
	operation_function	fetchAfter;
	uint64_t			(*compute)(uint64_t a, uint64_t b);
} kOperations[] = {
	{ "add", library_fetch_add, library_add_fetch, compute_add },
	{ "sub", library_fetch_sub, library_sub_fetch, compute_sub },
	{ "and", library_fetch_and, library_and_fetch, compute_and },
	{ "or", library_fetch_or, library_or_fetch, compute_or },
	{ "xor", library_fetch_xor, library_xor_fetch, compute_xor },
	{ "nand", library_fetch_nand, library_nand_fetch, compute_nand },
};

static const uint64_t kValues[] = {
	0, 1, 0xffffffffULL, 0x100000000ULL, 0x1ffffffffULL,
	0xffffffff00000000ULL, 0x7fffffffffffffffULL, 0x8000000000000000ULL,
	0xffffffffffffffffULL, 0x0123456789abcdefULL, 0xfedcba9876543210ULL,
	0x00000001ffffffffULL, 0xfffffffeffffffffULL,
};
#define VALUE_COUNT	(sizeof(kValues) / sizeof(kValues[0]))


static void
check_values(void)
{
	char what[64];
	for (size_t i = 0; i < VALUE_COUNT; i++) {
		for (size_t j = 0; j < VALUE_COUNT; j++) {
			uint64_t a = kValues[i];
			uint64_t b = kValues[j];
			/* the variable between two others that must not change */
			volatile uint64_t memory[3] = { ~a, a, ~b };

			expect("load", library_load(&memory[1], 0), a);
			expect("load, variable", memory[1], a);

			library_store(&memory[1], b, 0);
			expect("store", memory[1], b);

			expect("exchange", library_exchange(&memory[1], a, 0), b);
			expect("exchange, variable", memory[1], a);

			uint64_t expected = a;
			expect("compare_exchange, equal",
				library_compare_exchange(&memory[1], &expected, b, 0, 0), 1);
			expect("compare_exchange, equal, variable", memory[1], b);
			expect("compare_exchange, equal, expected", expected, a);
			if (a != b) {
				expected = a;
				expect("compare_exchange, different",
					library_compare_exchange(&memory[1], &expected, ~a, 0, 0),
					0);
				expect("compare_exchange, different, variable", memory[1], b);
				expect("compare_exchange, different, expected", expected, b);
			}

			for (size_t k = 0;
					k < sizeof(kOperations) / sizeof(kOperations[0]); k++) {
				uint64_t result = kOperations[k].compute(a, b);

				memory[1] = a;
				snprintf(what, sizeof(what), "fetch_%s", kOperations[k].name);
				expect(what, kOperations[k].fetchFirst(&memory[1], b, 0), a);
				snprintf(what, sizeof(what), "fetch_%s, variable",
					kOperations[k].name);
				expect(what, memory[1], result);

				memory[1] = a;
				snprintf(what, sizeof(what), "%s_fetch", kOperations[k].name);
				expect(what, kOperations[k].fetchAfter(&memory[1], b, 0),
					result);
				snprintf(what, sizeof(what), "%s_fetch, variable",
					kOperations[k].name);
				expect(what, memory[1], result);
			}

			expect("the variable before", memory[0], ~a);
			expect("the variable after", memory[2], ~b);
		}
	}
}


// #pragma mark - atomicity


#define THREAD_COUNT	8

/* a carry into the upper half with every addition */
static const uint64_t kIncrement = 0x00000000ffffffffULL;
/* the two halves of each differ, and so do the two values in both halves */
static const uint64_t kPatternA = 0x0123456789abcdefULL;
static const uint64_t kPatternB = 0xfedcba9876543210ULL;

static volatile uint64_t sCounter;
static volatile uint64_t sToggled = 0x0123456789abcdefULL;
static volatile uint64_t sExchanged;
static volatile bool sStop;


static void*
atomicity_thread(void* data)
{
	long index = (long)data;
	uint64_t additions = 0;
	uint64_t torn = 0;

	while (!sStop) {
		for (int i = 0; i < 1000; i++) {
			/* half of the threads add, the others take the same away with
			   a compare and exchange loop: the sum of all is known */
			if (index % 2 == 0) {
				if (i % 2 == 0)
					library_fetch_add(&sCounter, kIncrement, 0);
				else
					library_add_fetch(&sCounter, kIncrement, 0);
				additions++;
			} else {
				uint64_t old = library_load(&sCounter, 0);
				while (!library_compare_exchange(&sCounter, &old,
						old + 3 * kIncrement, 0, 0)) {
				}
				library_fetch_sub(&sCounter, 2 * kIncrement, 0);
				additions++;
			}

			/* a variable that only ever holds one of two values */
			uint64_t value;
			if (index % 4 == 0)
				library_store(&sToggled, i % 2 == 0 ? kPatternA : kPatternB, 0);
			else if (index % 4 == 1)
				library_fetch_xor(&sToggled, kPatternA ^ kPatternB, 0);
			value = library_load(&sToggled, 0);
			if (value != kPatternA && value != kPatternB)
				torn++;

			/* every thread puts its own value in, all of them leave again */
			value = library_exchange(&sExchanged,
				((uint64_t)(index + 1) << 32) | (uint32_t)(index + 1), 0);
			if ((value >> 32) != (uint32_t)value)
				torn++;
		}
	}

	if (torn != 0) {
		printf("thread %ld: %llu values were torn\n", index,
			(unsigned long long)torn);
		__sync_fetch_and_add(&sFailures, 1);
	}

	return (void*)(addr_t)additions;
}


static void
check_atomicity(int seconds)
{
	pthread_t threads[THREAD_COUNT];
	for (long i = 0; i < THREAD_COUNT; i++)
		pthread_create(&threads[i], NULL, atomicity_thread, (void*)i);

	snooze(seconds * 1000000LL);
	sStop = true;

	uint64_t additions = 0;
	for (int i = 0; i < THREAD_COUNT; i++) {
		void* result;
		pthread_join(threads[i], &result);
		additions += (addr_t)result;
	}

	expect("counter, the sum of all additions", sCounter,
		additions * kIncrement);
	printf("%llu additions by %d threads\n", (unsigned long long)additions,
		THREAD_COUNT);
}


int
main(int argc, char** argv)
{
	int seconds = argc > 1 ? atoi(argv[1]) : 5;

	check_values();
	check_atomicity(seconds);

	if (sFailures != 0) {
		printf("FAIL: %d checks failed\n", sFailures);
		return 1;
	}

	printf("PASS: the 64-bit atomic library functions compute the right "
		"values and are atomic\n");
	return 0;
}
