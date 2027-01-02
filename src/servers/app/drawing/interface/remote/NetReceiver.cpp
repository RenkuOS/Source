/*
 * Copyright 2009, 2017, Haiku, Inc.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *		Michael Lotz <mmlr@mlotz.ch>
 */

#include "NetReceiver.h"
#include "RemoteMessage.h"

#include "StreamingRingBuffer.h"

#include <NetEndpoint.h>

#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TRACE(x...)			/*debug_printf("NetReceiver: " x)*/
#define TRACE_ERROR(x...)	debug_printf("NetReceiver: " x)


// How long a new connection may take to introduce itself as a client.
static const bigtime_t kInitTimeout = 2000000;


NetReceiver::NetReceiver(BNetEndpoint *listener, StreamingRingBuffer *target,
	NewConnectionCallback newConnectionCallback, void *newConnectionCookie)
	:
	fListener(listener),
	fTarget(target),
	fReceiverThread(-1),
	fStopThread(false),
	fNewConnectionCallback(newConnectionCallback),
	fNewConnectionCookie(newConnectionCookie),
	fEndpoint(newConnectionCallback == NULL ? listener : NULL)
{
	fReceiverThread = spawn_thread(_NetworkReceiverEntry, "network receiver",
		B_NORMAL_PRIORITY, this);
	resume_thread(fReceiverThread);
}


NetReceiver::~NetReceiver()
{
	fStopThread = true;
	fEndpoint.Unset();

	suspend_thread(fReceiverThread);
	resume_thread(fReceiverThread);
}


int32
NetReceiver::_NetworkReceiverEntry(void *data)
{
	NetReceiver *receiver = (NetReceiver *)data;
	if (receiver->fNewConnectionCallback)
		return receiver->_Listen();
	else
		return receiver->_Transfer();
}


status_t
NetReceiver::_Listen()
{
	status_t result = fListener->Listen();
	if (result != B_OK) {
		TRACE_ERROR("failed to listen on port: %s\n", strerror(result));
		return result;
	}

	while (!fStopThread) {
		if (_AcceptClient())
			_Transfer();
	}

	return B_OK;
}


/*!	Waits for a connection, and replaces the current one with it if it starts
	like every client does. Anything else that connects to the port, such as a
	port scan or a browser, is closed and doesn't disturb the current client.
*/
bool
NetReceiver::_AcceptClient()
{
	ObjectDeleter<BNetEndpoint> endpoint(fListener->Accept(5000));
	if (!endpoint.IsSet()) {
		TRACE("got NULL endpoint from accept\n");
		return false;
	}

	uint16 code;
	uint32 length;
	uint8 header[sizeof(code) + sizeof(length)];
	size_t size = 0;
	const bigtime_t end = system_time() + kInitTimeout;
	while (size < sizeof(header)) {
		const bigtime_t left = end - system_time();
		if (left <= 0 || !endpoint->IsDataPending(left))
			return false;

		int32 readSize = endpoint->Receive(header + size,
			sizeof(header) - size);
		if (readSize <= 0)
			return false;
		size += readSize;
	}

	memcpy(&code, header, sizeof(code));
	memcpy(&length, header + sizeof(code), sizeof(length));
	if (code != RP_INIT_CONNECTION || length != sizeof(header)) {
		TRACE_ERROR("closing a connection that is not from a client\n");
		return false;
	}

	fEndpoint.SetTo(endpoint.Detach());
	TRACE("new endpoint connection: %p\n", fEndpoint.Get());

	if (fNewConnectionCallback(fNewConnectionCookie, *fEndpoint.Get())
			!= B_OK) {
		TRACE("connection callback rejected connection\n");
		return false;
	}

	return fTarget->Write(header, sizeof(header)) == B_OK;
}


status_t
NetReceiver::_Transfer()
{
	int32 errorCount = 0;

	while (!fStopThread) {
		if (fNewConnectionCallback != NULL) {
			// If the client's machine has vanished, there is never an error.
			// Therefore, watch for a client that wants to take over, too.
			pollfd fds[2];
			fds[0].fd = fListener->Socket();
			fds[1].fd = fEndpoint->Socket();
			fds[0].events = fds[1].events = POLLIN;
			if (poll(fds, 2, -1) < 0) {
				if (errno == EINTR)
					continue;
				return errno;
			}

			if ((fds[0].revents & POLLIN) != 0) {
				if (_AcceptClient())
					errorCount = 0;
				continue;
			}
			if (fds[1].revents == 0)
				continue;
		}

		uint8 buffer[4096];
		int32 readSize = fEndpoint->Receive(buffer, sizeof(buffer));
		if (readSize < 0) {
			TRACE_ERROR("read failed, closing connection: %s\n",
				strerror(readSize));
			return readSize;
		}

		if (readSize == 0) {
			TRACE("read 0 bytes, retrying\n");
			snooze(100 * 1000);
			errorCount++;
			if (errorCount == 5) {
				TRACE_ERROR("failed to read, assuming disconnect\n");
				return B_ERROR;
			}

			continue;
		}

		errorCount = 0;
		status_t result = fTarget->Write(buffer, readSize);
		if (result != B_OK) {
			TRACE_ERROR("writing to ring buffer failed: %s\n",
				strerror(result));
			return result;
		}
	}

	return B_OK;
}
