/*
 * Copyright 2026, air/OS. All rights reserved.
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */
#ifndef H4BCM_H
#define H4BCM_H


#include <KernelExport.h>


#define ERROR(x...)	dprintf("h4bcm: " x)
#define INFO(x...)	dprintf("h4bcm: " x)


/*!	Sends an HCI command while the controller is being set up, and waits for
	its Command Complete event. Copies up to \a *_replyLength bytes of the
	return parameters that follow the status to \a reply, if given.
	Returns B_IO_ERROR when the controller answered with an error status.
*/
status_t	h4bcm_command(uint16 opcode, const void* parameters, uint8 length,
				bigtime_t timeout, uint8* reply = NULL,
				size_t* _replyLength = NULL);


#endif	// H4BCM_H
