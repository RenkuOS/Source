/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 RenkuOS Contributors.
 */
#ifndef _NVMM_DMA_RECOVERY_H_
#define _NVMM_DMA_RECOVERY_H_

#include <errno.h>
#include <stdbool.h>

/* A quarantined domain is sticky until reset. A late completion must not
 * trigger cleanup outside the original, checked revocation transaction. */
static inline int
nvmm_dma_retire(bool quarantined, void *cookie, int (*revoke)(void *),
	void (*release)(void *))
{
	if (quarantined)
		return EIO;
	int error = revoke(cookie);
	if (error == 0)
		release(cookie);
	return error;
}

#endif /* _NVMM_DMA_RECOVERY_H_ */
