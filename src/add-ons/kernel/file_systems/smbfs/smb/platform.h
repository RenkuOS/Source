/*
 * Copyright 2026, RenkuOS project. All rights reserved.
 * SPDX-License-Identifier: MIT
 * Distributed under the terms of the MIT license.
 *
 * Small platform abstraction so the SMB client core compiles both in
 * the kernel (the smbfs module) and in host-side test binaries.
 */
#ifndef SMB_PLATFORM_H
#define SMB_PLATFORM_H

#include <SupportDefs.h>


/*!	Current time in Windows NT format: 100 ns ticks since 1601-01-01. */
uint64	smb_nt_time();

/*!	Fills buffer with cryptographically secure random bytes. */
void	smb_random_bytes(void* buffer, size_t size);


#endif	// SMB_PLATFORM_H
