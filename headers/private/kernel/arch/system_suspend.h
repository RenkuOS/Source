/*
 * Copyright 2027, RenkuOS Contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */
#ifndef _KERNEL_ARCH_SYSTEM_SUSPEND_H
#define _KERNEL_ARCH_SYSTEM_SUSPEND_H

#include <Errors.h>
#include <SupportDefs.h>

#ifdef __cplusplus
extern "C" {
#endif

struct kernel_args;

#if defined(__x86_64__)
void arch_s3_init(struct kernel_args* args);
status_t arch_system_suspend_s3(uint32 timeoutSeconds, uint32 flags,
	bool* _rtcWoke, bool* _apOnline);
#else
static inline void
arch_s3_init(struct kernel_args* args)
{
	(void)args;
}

static inline status_t
arch_system_suspend_s3(uint32 timeoutSeconds, uint32 flags, bool* _rtcWoke,
	bool* _apOnline)
{
	(void)timeoutSeconds;
	(void)flags;
	(void)_rtcWoke;
	(void)_apOnline;
	return B_NOT_SUPPORTED;
}
#endif

#ifdef __cplusplus
}
#endif

#endif	/* _KERNEL_ARCH_SYSTEM_SUSPEND_H */
