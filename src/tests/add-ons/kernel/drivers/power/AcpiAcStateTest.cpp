/*
 * Copyright 2026 RenkuOS Contributors
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#include "acpi_ac_state.h"


static int sFailures = 0;


#define CHECK_EQ(actual, expected) \
	do { \
		uint64_t _a = (uint64_t)(actual); \
		uint64_t _e = (uint64_t)(expected); \
		if (_a != _e) { \
			fprintf(stderr, "FAIL %s:%d: %s == %llu, expected %llu\n", \
				__FILE__, __LINE__, #actual, \
				(unsigned long long)_a, (unsigned long long)_e); \
			sFailures++; \
		} \
	} while (0)


#define CHECK_TRUE(cond) \
	do { \
		if (!(cond)) { \
			fprintf(stderr, "FAIL %s:%d: expected true: %s\n", \
				__FILE__, __LINE__, #cond); \
			sFailures++; \
		} \
	} while (0)


static void
TestNormalizeStatus()
{
	CHECK_EQ(acpi_ac_normalize_status(0), 0);
	CHECK_EQ(acpi_ac_normalize_status(1), 1);
	CHECK_EQ(acpi_ac_normalize_status(2), 1);
	// High bits set with low byte zero must still normalize to 1 (not 0).
	CHECK_EQ(acpi_ac_normalize_status(0x100), 1);
	CHECK_EQ(acpi_ac_normalize_status(UINT64_MAX), 1);
}


static void
TestInitialStateAndEarlyNotify()
{
	acpi_ac_state state;
	uint8_t snapStatus = 0;
	uint64_t snapGen = 0;
	acpi_ac_state_init_unknown(&state);
	CHECK_TRUE(!state.has_status);
	CHECK_TRUE(!acpi_ac_state_snapshot(&state, &snapStatus, &snapGen));
	CHECK_EQ(state.generation, 0);

	// Initial _PSR read populates last_status without bumping generation.
	acpi_ac_state_set_initial_if_unmodified(&state, 1);
	CHECK_TRUE(state.has_status);
	CHECK_TRUE(acpi_ac_state_snapshot(&state, &snapStatus, &snapGen));
	CHECK_EQ(snapStatus, 1);
	CHECK_EQ(snapGen, 0);

	// Newly opened reader sees no spurious pending event.
	acpi_ac_reader_state reader;
	acpi_ac_reader_init(&reader, &state);
	CHECK_TRUE(!acpi_ac_reader_has_update(&reader, &state));

	// If an early notify arrived before initial _PSR completed,
	// set_initial_if_unmodified must not clobber the newer notify value.
	acpi_ac_state_init_unknown(&state);
	acpi_ac_state_update(&state, 0);
	CHECK_TRUE(state.has_status);
	CHECK_EQ(state.generation, 1);
	acpi_ac_state_set_initial_if_unmodified(&state, 1);
	CHECK_EQ(state.last_status, 0);
	CHECK_EQ(state.generation, 1);
}


static void
TestPerOpenIsolationPreventsDos()
{
	acpi_ac_state state;
	acpi_ac_state_init(&state, 1);

	acpi_ac_reader_state daemonReader;
	acpi_ac_reader_state unprivilegedReader;
	acpi_ac_reader_init(&daemonReader, &state);
	acpi_ac_reader_init(&unprivilegedReader, &state);

	// ACPI notifies AC unplug.
	acpi_ac_state_update(&state, 0);
	CHECK_TRUE(acpi_ac_reader_has_update(&daemonReader, &state));
	CHECK_TRUE(acpi_ac_reader_has_update(&unprivilegedReader, &state));

	// Unprivileged reader drains its fd first.
	uint64_t unprivGen = 0;
	uint8_t unprivStatus = 0;
	CHECK_TRUE(acpi_ac_state_snapshot(&state, &unprivStatus, &unprivGen));
	CHECK_EQ(unprivStatus, 0);
	acpi_ac_reader_acknowledge(&unprivilegedReader, unprivGen);
	CHECK_TRUE(!acpi_ac_reader_has_update(&unprivilegedReader, &state));

	// Daemon reader must still see the pending update.
	CHECK_TRUE(acpi_ac_reader_has_update(&daemonReader, &state));

	uint64_t daemonGen = 0;
	uint8_t daemonStatus = 0;
	CHECK_TRUE(acpi_ac_state_snapshot(&state, &daemonStatus, &daemonGen));
	CHECK_EQ(daemonStatus, 0);
	acpi_ac_reader_acknowledge(&daemonReader, daemonGen);
	CHECK_TRUE(!acpi_ac_reader_has_update(&daemonReader, &state));
}


static void
TestConcurrentNotifyDuringReadNotLost()
{
	acpi_ac_state state;
	acpi_ac_state_init(&state, 1);

	acpi_ac_reader_state reader;
	acpi_ac_reader_init(&reader, &state);

	// First notify: unplug (gen 1).
	acpi_ac_state_update(&state, 0);
	uint64_t snapGen = 0;
	uint8_t snapStatus = 0;
	CHECK_TRUE(acpi_ac_state_snapshot(&state, &snapStatus, &snapGen));
	CHECK_EQ(snapStatus, 0);
	CHECK_EQ(snapGen, 1);

	// Second notify arrives while user_memcpy is in flight: replug (gen 2).
	acpi_ac_state_update(&state, 1);
	CHECK_EQ(state.generation, 2);

	// Reader acknowledges gen 1 after user_memcpy succeeds.
	acpi_ac_reader_acknowledge(&reader, snapGen);

	// Reader must still report an update for gen 2.
	CHECK_TRUE(acpi_ac_reader_has_update(&reader, &state));

	// Acknowledging an older generation must not rewind last_generation.
	acpi_ac_reader_acknowledge(&reader, 2);
	CHECK_TRUE(!acpi_ac_reader_has_update(&reader, &state));
	acpi_ac_reader_acknowledge(&reader, 1);
	CHECK_TRUE(!acpi_ac_reader_has_update(&reader, &state));
}


static void
TestFailedCopyDoesNotAcknowledge()
{
	acpi_ac_state state;
	acpi_ac_state_init(&state, 0);

	acpi_ac_reader_state reader;
	acpi_ac_reader_init(&reader, &state);

	acpi_ac_state_update(&state, 1);
	uint64_t snapGen = 0;
	uint8_t snapStatus = 0;
	CHECK_TRUE(acpi_ac_state_snapshot(&state, &snapStatus, &snapGen));

	// Simulate user_memcpy failure: do not call acknowledge.
	CHECK_TRUE(acpi_ac_reader_has_update(&reader, &state));
}


int
main()
{
	TestNormalizeStatus();
	TestInitialStateAndEarlyNotify();
	TestPerOpenIsolationPreventsDos();
	TestConcurrentNotifyDuringReadNotLost();
	TestFailedCopyDoesNotAcknowledge();

	if (sFailures != 0) {
		fprintf(stderr, "AcpiAcStateTest: %d failure(s)\n", sFailures);
		return 1;
	}

	printf("AcpiAcStateTest: all tests passed\n");
	return 0;
}
