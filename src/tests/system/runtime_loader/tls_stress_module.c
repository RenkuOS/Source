/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*	The TLS module for tls_stress_test.c, which loads it under several names.
	The variables are global, so each access goes through its own
	general-dynamic TLS access (__tls_get_addr(), or a TLS descriptor call).
*/


#include <stddef.h>


#define VARIABLES(V) \
	V(0) V(1) V(2) V(3) V(4) V(5) V(6) V(7) \
	V(8) V(9) V(10) V(11) V(12) V(13) V(14) V(15)

#define INITIAL(i)	(1000L + (i))
#define VALUE(tag, round, i) \
	((((tag) * 10000L + (round) * 16L + (i)) << 4) + sModule)

// returned by stress_visit() if runtime_loader had no TLS block for the
// thread
#define NULL_BLOCK	1000000L

static long sModule;

// looked up with dlsym() by tls_stress_test.c
void stress_set_module(long module);
long stress_visit(long tag, int round);

#define DEFINE(i)	__thread long stress_v##i = INITIAL(i);
VARIABLES(DEFINE)

__thread unsigned char stress_zero[8192];


/*!	Sets the number this copy of the module mixes into the values it stores,
	so that another module's block can't pass for this one's.
*/
void
stress_set_module(long module)
{
	sModule = module;
}


/*!	Checks this thread's copy of the variables against what round \a round - 1
	of the thread tagged \a tag left there (or the initial values for round
	0), then stores the values for \a round. Returns the number of mismatches,
	or NULL_BLOCK if the variables have no address.
*/
long
stress_visit(long tag, int round)
{
	long errors = 0;

	// volatile: C lets the compiler assume an object's address isn't NULL
	long* volatile address = &stress_v0;
	if (address == NULL)
		return NULL_BLOCK;

#define CHECK(i) \
	if (stress_v##i != (round == 0 ? INITIAL(i) : VALUE(tag, round - 1, i))) \
		errors++; \
	stress_v##i = VALUE(tag, round, i);
	VARIABLES(CHECK)

	if (round == 0) {
		for (unsigned i = 0; i < sizeof(stress_zero); i++)
			errors += stress_zero[i] != 0;
	} else if (stress_zero[0] != (unsigned char)(tag + round - 1))
		errors++;
	stress_zero[0] = (unsigned char)(tag + round);

	return errors;
}
