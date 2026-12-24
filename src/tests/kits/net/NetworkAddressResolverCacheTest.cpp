/*
 * Copyright 2026, RenkuOS.
 * Distributed under the terms of the MIT License.
 *
 * Deterministic regression test for BNetworkAddressResolver cache entry
 * expiry. The implementation file is compiled into this test binary so
 * that the cache internals can be manipulated directly; this makes the
 * expiry behavior testable without waiting for the real lifetime to
 * elapse and without requiring network access.
 */

#include <stdio.h>
#include <string.h>

#define private public
#include <NetworkAddressResolver.h>
#undef private

#include "../../../kits/network/libnetapi/NetworkAddressResolver.cpp"


static int sFailures = 0;


#define CHECK(cond, ...) \
	do { \
		if (!(cond)) { \
			fprintf(stderr, "FAIL: " __VA_ARGS__); \
			fputc('\n', stderr); \
			sFailures++; \
		} else { \
			printf("ok: " __VA_ARGS__); \
			fputc('\n', stdout); \
		} \
	} while (0)


// Numeric addresses resolve without any network access, so the test is
// deterministic and offline.
static const char* kNumericAddress = "127.0.0.1";
static const char* kService = "80";


int
main()
{
	// First resolution: cache miss, creates the entry.
	BReference<const BNetworkAddressResolver> first
		= BNetworkAddressResolver::Resolve(AF_INET, kNumericAddress,
			kService, 0);
	CHECK(first.Get() != NULL, "initial resolution succeeds");
	if (first.Get() == NULL)
		return 1;

	// Second resolution: cache hit must return the identical object.
	BReference<const BNetworkAddressResolver> second
		= BNetworkAddressResolver::Resolve(AF_INET, kNumericAddress,
			kService, 0);
	CHECK(second.Get() == first.Get(),
		"unexpired cache hit returns the same resolver object");

	// Artificially expire the entry.
	bool found = false;
	{
		BAutolock locker(&BNetworkAddressResolver::sCacheLock);
		for (int i = 0; i < BNetworkAddressResolver::sCacheMap.CountItems(); i++) {
			BNetworkAddressResolver::CacheEntry* entry
				= BNetworkAddressResolver::sCacheMap.ItemAt(i);
			if (entry->Matches(AF_INET, kNumericAddress, kService, 0)) {
				entry->fExpiresAfter = system_time() - 1;
				found = true;
				break;
			}
		}
	}
	CHECK(found, "cache entry is present before expiry");

	// Resolution must now discard the expired entry and create a new
	// resolver object instead of returning the stale one.
	BReference<const BNetworkAddressResolver> third
		= BNetworkAddressResolver::Resolve(AF_INET, kNumericAddress,
			kService, 0);
	CHECK(third.Get() != NULL, "resolution after expiry succeeds");
	CHECK(third.Get() != first.Get(),
		"expired entry is not reused, a fresh resolver is created");

	// The fresh resolution must have re-populated the cache.
	BReference<const BNetworkAddressResolver> fourth
		= BNetworkAddressResolver::Resolve(AF_INET, kNumericAddress,
			kService, 0);
	CHECK(fourth.Get() == third.Get(),
		"fresh entry is cached again after expiry re-resolution");

	if (sFailures != 0) {
		printf("resolver-cache-expiry-test: FAIL (%d failures)\n",
			sFailures);
		return 1;
	}
	printf("resolver-cache-expiry-test: PASS\n");
	return 0;
}
