/*
 * Copyright 2009, Haiku, Inc.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *		Michael Lotz <mmlr@mlotz.ch>
 */

#include "NetSender.h"

#include "StreamingRingBuffer.h"

#include <NetEndpoint.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TRACE(x...)			/*debug_printf("NetSender: " x)*/
#define TRACE_ERROR(x...)	debug_printf("NetSender: " x)


NetSender::NetSender(BNetEndpoint *endpoint, StreamingRingBuffer *source)
	:
	fEndpoint(endpoint),
	fSource(source),
	fSenderThread(-1),
	fStopThread(false)
{
	fSenderThread = spawn_thread(_NetworkSenderEntry, "network sender",
		B_NORMAL_PRIORITY, this);
	resume_thread(fSenderThread);
}


NetSender::~NetSender()
{
	fStopThread = true;

	suspend_thread(fSenderThread);
	resume_thread(fSenderThread);
}


/*!	Empties the source, and waits until the thread doesn't use it and the
	endpoint anymore. The destructor can't do this, as the client deletes the
	source first.
*/
void
NetSender::Stop()
{
	fStopThread = true;

	// The thread may be about to wait for data or for the network when it is
	// interrupted, so once may not be enough.
	status_t result;
	do {
		fSource->MakeEmpty();
		suspend_thread(fSenderThread);
		resume_thread(fSenderThread);
		result = wait_for_thread_etc(fSenderThread, B_RELATIVE_TIMEOUT, 20000,
			NULL);
	} while (result == B_TIMED_OUT || result == B_INTERRUPTED);

	fSenderThread = -1;
}


int32
NetSender::_NetworkSenderEntry(void *data)
{
	return ((NetSender *)data)->_NetworkSender();
}


status_t
NetSender::_NetworkSender()
{
	while (!fStopThread) {
		uint8 buffer[4096];
		int32 readSize = fSource->Read(buffer, sizeof(buffer), true);
		if (readSize == B_CANCELED) {
			// The buffer was emptied, either for Stop() or before we started.
			continue;
		}
		if (readSize < 0) {
			TRACE_ERROR("read failed, stopping sender thread: %s\n",
				strerror(readSize));
			return readSize;
		}

		while (readSize > 0) {
			int32 sendSize = fEndpoint->Send(buffer, readSize);
			if (sendSize < 0) {
				TRACE_ERROR("sending data failed: %s\n", strerror(sendSize));
#ifndef CLIENT_COMPILE
				// Don't let programs wait until there is a new client. (The
				// client may have deleted the source already.)
				fSource->SetWritable(false);
#endif
				return sendSize;
			}

			readSize -= sendSize;
		}
	}

	return B_OK;
}
