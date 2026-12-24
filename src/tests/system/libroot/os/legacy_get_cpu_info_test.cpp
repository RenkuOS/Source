/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 *
 * Binaries built before get_cpu_info() became a macro around
 * _get_cpu_info_etc() call the exported get_cpu_info() symbol with an array
 * of cpuCount (active_time, enabled) entries. libroot's compatibility
 * function fetched all requested CPUs into a single cpu_info on its own
 * stack, overflowing it as soon as more than one CPU was asked for: the
 * caller crashed on return (SystemInfo 2-4, haikuports#13063) and only the
 * first entry was filled in.
 *
 * Calls the exported symbol the way those binaries do, for every CPU, and
 * checks that every entry is filled in and the stack is intact. Needs a
 * machine (or VM) with at least two CPUs to show the bug.
 */


#include <OS.h>

#include <stdio.h>
#include <string.h>


#undef get_cpu_info


typedef struct {
	bigtime_t	active_time;
	bool		enabled;
} beta2_cpu_info;


extern "C" status_t get_cpu_info(uint32 firstCPU, uint32 cpuCount,
	beta2_cpu_info* info);


static const uint32 kMaxCPUs = 64;
static const uint8 kFill = 0xa5;


int
main()
{
	setvbuf(stdout, NULL, _IONBF, 0);

	system_info systemInfo;
	get_system_info(&systemInfo);
	uint32 cpuCount = systemInfo.cpu_count;
	if (cpuCount > kMaxCPUs)
		cpuCount = kMaxCPUs;
	printf("%" B_PRIu32 " CPUs\n", cpuCount);
	if (cpuCount < 2)
		printf("note: only one CPU, the overflow cannot show here\n");

	int failures = 0;
	for (uint32 first = 0; first < cpuCount; first++) {
		uint32 count = cpuCount - first;
		beta2_cpu_info infos[kMaxCPUs + 1];
		memset(infos, kFill, sizeof(infos));

		status_t status = get_cpu_info(first, count, infos);
		if (status != B_OK) {
			printf("FAIL: get_cpu_info(%" B_PRIu32 ", %" B_PRIu32 "): %s\n",
				first, count, strerror(status));
			failures++;
			continue;
		}

		for (uint32 i = 0; i < count; i++) {
			if (!infos[i].enabled || infos[i].active_time < 0
				|| infos[i].active_time > system_time()) {
				printf("FAIL: get_cpu_info(%" B_PRIu32 ", %" B_PRIu32
					"): entry %" B_PRIu32 " not filled in (enabled %d, "
					"active_time %" B_PRIdBIGTIME ")\n", first, count, i,
					(int)infos[i].enabled, infos[i].active_time);
				failures++;
				break;
			}
		}

		// nothing past the requested entries may be touched
		const uint8* guard = (const uint8*)&infos[count];
		for (size_t i = 0; i < sizeof(beta2_cpu_info); i++) {
			if (guard[i] != kFill) {
				printf("FAIL: get_cpu_info(%" B_PRIu32 ", %" B_PRIu32
					"): wrote past the array\n", first, count);
				failures++;
				break;
			}
		}
	}

	// asking for more CPUs than there are is clamped, as by the kernel
	beta2_cpu_info infos[kMaxCPUs + 1];
	if (cpuCount < kMaxCPUs
		&& get_cpu_info(0, cpuCount + 1, infos) != B_OK) {
		printf("FAIL: get_cpu_info(0, %" B_PRIu32 ") not clamped\n",
			cpuCount + 1);
		failures++;
	}
	if (get_cpu_info(cpuCount, 1, infos) == B_OK) {
		printf("FAIL: get_cpu_info(%" B_PRIu32 ", 1) did not fail\n",
			cpuCount);
		failures++;
	}

	if (failures != 0) {
		printf("%d failures\n", failures);
		return 1;
	}
	printf("PASS\n");
	return 0;
}
