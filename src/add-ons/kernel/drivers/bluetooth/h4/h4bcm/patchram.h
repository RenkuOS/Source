/*
 * Copyright 2026, air/OS. All rights reserved.
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */
#ifndef BCM_PATCHRAM_H
#define BCM_PATCHRAM_H


#include <SupportDefs.h>


/*!	Sends an HCI command to the controller being set up and waits for its
	Command Complete event; copies up to \a *_replyLength bytes of the
	return parameters after the status to \a reply, if given. Returns
	B_IO_ERROR when the controller answered with an error status.
	Provided by the transport.
*/
typedef status_t (*bcm_command_function)(uint16 opcode,
	const void* parameters, uint8 length, bigtime_t timeout, uint8* reply,
	size_t* _replyLength);


/*!	Loads the patch file of a Broadcom controller from data/firmware/
	\a directory/<name>.hcd, if there is one, through \a command. Nothing in
	it depends on the transport.
*/
status_t	bcm_patch_controller(bcm_command_function command,
				const char* directory);


#endif	// BCM_PATCHRAM_H
