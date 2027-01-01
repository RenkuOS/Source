/*
 * Copyright 2027, RenkuOS Contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */
#ifndef _NVME_SUSPEND_STATE_H_
#define _NVME_SUSPEND_STATE_H_

#ifdef __HAIKU__
#include <SupportDefs.h>
#else
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
typedef int32_t status_t;
#ifndef B_OK
#define B_OK 0
#endif
#ifndef B_IO_ERROR
#define B_IO_ERROR (-2147483647)
#endif
#endif


struct NvmeSuspendOps {
	void*		cookie;
	bool		(*has_controller)(void* cookie);
	bool		(*begin_suspend)(void* cookie);
	void		(*abort_suspend)(void* cookie);
	void		(*commit_suspend)(void* cookie);
	bool		(*begin_resume)(void* cookie);
	void		(*finish_resume)(void* cookie);
	status_t	(*flush_cache)(void* cookie);
	int			(*ctrlr_suspend)(void* cookie);
	int			(*ctrlr_resume)(void* cookie);
	void		(*poll_qpairs)(void* cookie);
	void		(*restore_features)(void* cookie);
};


static inline status_t
nvme_suspend_controller_sequence(const struct NvmeSuspendOps* ops)
{
	status_t status;

	if (ops == NULL || !ops->begin_suspend(ops->cookie))
		return B_OK;

	status = ops->flush_cache(ops->cookie);
	if (status != B_OK) {
		ops->abort_suspend(ops->cookie);
		return status;
	}

	if (ops->ctrlr_suspend(ops->cookie) != 0) {
		if (ops->ctrlr_resume(ops->cookie) == 0) {
			ops->poll_qpairs(ops->cookie);
			ops->restore_features(ops->cookie);
		}
		ops->abort_suspend(ops->cookie);
		return B_IO_ERROR;
	}

	ops->commit_suspend(ops->cookie);
	return B_OK;
}


static inline status_t
nvme_resume_controller_sequence(const struct NvmeSuspendOps* ops)
{
	status_t status = B_OK;

	if (ops == NULL || !ops->begin_resume(ops->cookie))
		return B_OK;

	if (ops->has_controller(ops->cookie)) {
		if (ops->ctrlr_resume(ops->cookie) != 0) {
			status = B_IO_ERROR;
		} else {
			ops->poll_qpairs(ops->cookie);
			ops->restore_features(ops->cookie);
		}
	}

	ops->finish_resume(ops->cookie);
	return status;
}

#endif	/* _NVME_SUSPEND_STATE_H_ */
