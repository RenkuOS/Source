/*
 * Copyright 2001-2009, Haiku.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *		Pahtz <pahtz@yahoo.com.au>
 *		Axel Dörfler, axeld@pinc-software.de
 */


/*!	Class for low-overhead port-based messaging */


#include <ServerLink.h>

#include <stdlib.h>
#include <string.h>
#include <new>

#include <ServerProtocol.h>

#include "link_message.h"


namespace BPrivate {


ServerLink::ServerLink()
{
}


ServerLink::~ServerLink()
{
}


void
ServerLink::SetTo(port_id sender, port_id receiver)
{
	fSender->SetPort(sender);
	fReceiver->SetPort(receiver);
}


status_t
ServerLink::FlushWithReply(int32& code)
{
	status_t status = Flush(B_INFINITE_TIMEOUT, true);
	if (status >= B_OK) {
		// The reply port belongs to us, so we are not woken up if the server
		// dies before it replies.
		do {
			status = GetNextMessage(code, kLinkCheckInterval);
		} while (status == B_TIMED_OUT
			&& !is_link_target_gone(SenderPort(), TargetTeam()));

		if (status == B_TIMED_OUT) {
			// It may still have replied before it died.
			status = GetNextMessage(code, 0);
			if (status == B_WOULD_BLOCK)
				status = B_BAD_PORT_ID;
		}
	}

	// Many callers only look at the code.
	if (status < B_OK)
		code = status;
	return status;
}


}	// namespace BPrivate
