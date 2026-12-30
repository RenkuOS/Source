/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */
#ifndef _KERNEL_VM_SWAP_DISCARD_H
#define _KERNEL_VM_SWAP_DISCARD_H


#include <Errors.h>
#include <SupportDefs.h>


/*!	A device that keeps swapped pages in memory (zram) wants to know when a
	swap slot is freed, so it can drop what it keeps for it. The swap code
	asks for this hook with ioctl() when it adds the device, from the kernel
	only, and calls it with its swap file list lock held, often with a cache
	locked too: it must not wait for memory or for anything that could.
*/
#define B_GET_SWAP_DISCARD_HOOK	'swdh'

// What a swap device returns for a page it won't keep, like a page zram
// can't compress: the page stays in RAM, which is not worth a log line.
// Not B_DEVICE_FULL, so that a real swap disk filling up still shows.
#define B_SWAP_PAGE_REFUSED	(B_GENERAL_ERROR_BASE + 0xf00)

struct swap_discard_hook {
	void	(*discard)(void* cookie, off_t offset, off_t length);
	void*	cookie;
};


#endif	/* _KERNEL_VM_SWAP_DISCARD_H */
