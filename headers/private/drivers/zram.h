/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */
#ifndef _PRIVATE_DRIVERS_ZRAM_H
#define _PRIVATE_DRIVERS_ZRAM_H


#include <Drivers.h>


#define ZRAM_DEVICE_PATH	"/dev/disk/virtual/zram/0/raw"

enum {
	ZRAM_GET_INFO = B_DEVICE_OP_CODES_END + 1
};


// What the device keeps: pages filled with one value cost nothing but
// their table entry, compressed pages cost stored_bytes in all.
struct zram_info {
	uint64	size;
	uint64	filled_pages;
	uint64	compressed_pages;
	uint64	stored_bytes;
	uint64	refused_writes;		// pages that didn't compress
	uint64	failed_writes;		// no memory to keep them
};


#endif	/* _PRIVATE_DRIVERS_ZRAM_H */
