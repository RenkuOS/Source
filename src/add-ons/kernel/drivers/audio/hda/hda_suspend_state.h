/*
 * Copyright 2027, RenkuOS Contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */
#ifndef _HDA_SUSPEND_STATE_H_
#define _HDA_SUSPEND_STATE_H_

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


struct HdaSuspendOps {
	void*	cookie;
	bool	(*has_hw)(void* cookie);
	bool	(*begin_suspend)(void* cookie);
	void	(*stop_streams_and_codecs)(void* cookie);
	void	(*quiesce_controller)(void* cookie);
	void	(*commit_suspend)(void* cookie);
	bool	(*begin_resume)(void* cookie);
	int		(*restore_pci_and_reset)(void* cookie);
	int		(*program_corb_rirb)(void* cookie);
	void	(*restore_codecs)(void* cookie);
	void	(*restart_streams)(void* cookie);
	void	(*finish_resume)(void* cookie);
};


static inline status_t
hda_suspend_sequence(const struct HdaSuspendOps* ops)
{
	if (ops == NULL || ops->begin_suspend == NULL
		|| ops->stop_streams_and_codecs == NULL
		|| ops->quiesce_controller == NULL || ops->commit_suspend == NULL) {
		return B_OK;
	}
	if (!ops->begin_suspend(ops->cookie))
		return B_OK;

	ops->stop_streams_and_codecs(ops->cookie);
	ops->quiesce_controller(ops->cookie);
	ops->commit_suspend(ops->cookie);
	return B_OK;
}


static inline status_t
hda_resume_sequence(const struct HdaSuspendOps* ops)
{
	status_t status = B_OK;

	if (ops == NULL || ops->has_hw == NULL || ops->begin_resume == NULL
		|| ops->restore_pci_and_reset == NULL || ops->program_corb_rirb == NULL
		|| ops->restore_codecs == NULL || ops->restart_streams == NULL
		|| ops->finish_resume == NULL) {
		return B_OK;
	}
	if (!ops->begin_resume(ops->cookie))
		return B_OK;

	if (ops->has_hw(ops->cookie)) {
		if (ops->restore_pci_and_reset(ops->cookie) != 0)
			status = B_IO_ERROR;
		else if (ops->program_corb_rirb(ops->cookie) != 0)
			status = B_IO_ERROR;
		else {
			ops->restore_codecs(ops->cookie);
			ops->restart_streams(ops->cookie);
		}
	}

	if (status == B_OK)
		ops->finish_resume(ops->cookie);
	return status;
}

#endif	/* _HDA_SUSPEND_STATE_H_ */
