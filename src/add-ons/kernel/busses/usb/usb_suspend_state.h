/*
 * Copyright 2027, RenkuOS Contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */
#ifndef _USB_SUSPEND_STATE_H_
#define _USB_SUSPEND_STATE_H_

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


struct UsbHcSuspendOps {
	void*	cookie;
	bool	(*has_controller)(void* cookie);
	bool	(*begin_suspend)(void* cookie);
	int		(*halt_controller)(void* cookie);
	void	(*mask_interrupts)(void* cookie);
	void	(*abort_suspend)(void* cookie);
	void	(*commit_suspend)(void* cookie);
	bool	(*begin_resume)(void* cookie);
	int		(*reset_and_reprogram)(void* cookie);
	void	(*notify_ports)(void* cookie);
	void	(*finish_resume)(void* cookie);
};


static inline status_t
usb_hc_suspend_sequence(const struct UsbHcSuspendOps* ops)
{
	if (ops == NULL || ops->begin_suspend == NULL
		|| ops->halt_controller == NULL || ops->mask_interrupts == NULL
		|| ops->abort_suspend == NULL || ops->commit_suspend == NULL) {
		return B_OK;
	}
	if (!ops->begin_suspend(ops->cookie))
		return B_OK;

	if (ops->halt_controller(ops->cookie) != 0) {
		ops->abort_suspend(ops->cookie);
		return B_IO_ERROR;
	}

	ops->mask_interrupts(ops->cookie);
	ops->commit_suspend(ops->cookie);
	return B_OK;
}


static inline status_t
usb_hc_resume_sequence(const struct UsbHcSuspendOps* ops)
{
	status_t status = B_OK;

	if (ops == NULL || ops->has_controller == NULL
		|| ops->begin_resume == NULL || ops->reset_and_reprogram == NULL
		|| ops->notify_ports == NULL || ops->finish_resume == NULL) {
		return B_OK;
	}
	if (!ops->begin_resume(ops->cookie))
		return B_OK;

	if (ops->has_controller(ops->cookie)) {
		if (ops->reset_and_reprogram(ops->cookie) != 0)
			status = B_IO_ERROR;
		else
			ops->notify_ports(ops->cookie);
	}

	if (status == B_OK)
		ops->finish_resume(ops->cookie);
	return status;
}

#endif	/* _USB_SUSPEND_STATE_H_ */
