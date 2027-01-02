/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 RenkuOS Contributors.
 */

#include "nvmm_dma_recovery.h"

#include <stdio.h>
#include <stdlib.h>

#define CHECK(condition) do { \
	if (!(condition)) { \
		fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition); \
		exit(1); \
	} \
} while (0)

struct fake_domain {
	int completion[2];
	unsigned requests;
	unsigned pins;
	bool reserved;
	bool table;
	bool owner;
	bool quarantined;
};


static int
revoke(void *cookie)
{
	struct fake_domain *domain = (struct fake_domain *)cookie;
	for (unsigned i = 0; i < 2; i++) {
		domain->requests++;
		if (domain->completion[i] != 0)
			return domain->completion[i];
	}
	return 0;
}


static void
release(void *cookie)
{
	struct fake_domain *domain = (struct fake_domain *)cookie;
	CHECK(domain->pins > 0 && domain->table && domain->reserved);
	domain->pins = 0;
	domain->table = false;
	domain->reserved = false;
}


static int
close_owner(struct fake_domain *domain)
{
	int error = nvmm_dma_retire(domain->quarantined, domain, revoke, release);
	domain->owner = false;
	if (error != 0)
		domain->quarantined = true;
	return error;
}


int
main(void)
{
	struct fake_domain timeout = { .completion = {0, ETIMEDOUT},
		.pins = 512, .reserved = true, .table = true, .owner = true };
	CHECK(close_owner(&timeout) == ETIMEDOUT);
	CHECK(!timeout.owner && timeout.quarantined);
	CHECK(timeout.requests == 2);
	CHECK(timeout.pins == 512 && timeout.table && timeout.reserved);

	// Completion after the original deadline is not authority to free.
	timeout.completion[1] = 0;
	CHECK(close_owner(&timeout) == EIO);
	CHECK(timeout.requests == 2);
	CHECK(timeout.pins == 512 && timeout.table && timeout.reserved);

	struct fake_domain immediate = { .completion = {EIO, 0},
		.pins = 1, .reserved = true, .table = true, .owner = true };
	CHECK(close_owner(&immediate) == EIO);
	CHECK(immediate.requests == 1 && immediate.quarantined);
	CHECK(immediate.pins == 1 && immediate.table && immediate.reserved);

	struct fake_domain complete = { .pins = 512, .reserved = true,
		.table = true, .owner = true };
	CHECK(close_owner(&complete) == 0);
	CHECK(complete.requests == 2 && !complete.owner && !complete.quarantined);
	CHECK(complete.pins == 0 && !complete.table && !complete.reserved);
	puts("PASS: only confirmed revocation releases DMA backing");
	return 0;
}
