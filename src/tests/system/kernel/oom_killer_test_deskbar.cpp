/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */


/*!	Deskbar add-on for oom_killer_test's "deskbar" mode: makes Deskbar the
	largest team by taking 60 % of the free memory, which it keeps. Adds no
	item.
*/


#include <string.h>

#include <OS.h>
#include <View.h>


extern "C" _EXPORT BView*
instantiate_deskbar_item(float, float)
{
	system_info info;
	get_system_info(&info);
	// In uint64: a 32-bit team can't map 60 % of a few GiB, and size_t
	// would wrap. oom_killer_test finds the area by its name.
	uint64 size = info.free_memory / 10 * 6 / B_PAGE_SIZE * B_PAGE_SIZE;
	if (sizeof(void*) == 4 && size > 1024 * 1024 * 1024)
		size = 1024 * 1024 * 1024;

	void* address;
	if (create_area("oom killer test: Deskbar hog", &address, B_ANY_ADDRESS,
			(size_t)size, B_NO_LOCK, B_READ_AREA | B_WRITE_AREA) >= 0) {
		memset(address, 0xa5, (size_t)size);
	}
	return NULL;
}
