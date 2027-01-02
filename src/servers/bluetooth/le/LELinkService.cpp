/*
 * Copyright 2026, The RenkuOS authors.
 * SPDX-License-Identifier: MIT
 */


#include "LEManagerPrivate.h"

#include <poll.h>
#include <sys/socket.h>

#include <Autolock.h>


using namespace Bluetooth;


/*!	What runs on a secured link until it goes away, or is no longer
	encrypted: then it is ended.
*/
void
LEManager::_RunLink(LELink* link, const BMessenger* listener,
	bigtime_t reportUntil, BMessage* result)
{
	if (result != NULL && listener != NULL)
		listener->SendMessage(result, (BHandler*)NULL, kListenerTimeout);
	(void)reportUntil;

	// until the link goes: ATT requests of the device are answered as the
	// kernel would, the rest is dropped
	while (true) {
		struct pollfd fds[2];
		fds[0].fd = link->att[0];
		fds[0].events = POLLIN;
		fds[1].fd = link->smp[0];
		fds[1].events = POLLIN;
		int ready = poll(fds, 2, 1000);
		fLock.Lock();
		bool secured = !link->gone && link->encrypted;
		fLock.Unlock();
		if (!secured)
			break;
		if (ready <= 0)
			continue;
		if (((fds[0].revents | fds[1].revents) & (POLLHUP | POLLERR)) != 0)
			break;
		uint8 pdu[kMaximumPDU];
		if ((fds[1].revents & POLLIN) != 0)
			recv(link->smp[0], pdu, sizeof(pdu), MSG_DONTWAIT);
		if ((fds[0].revents & POLLIN) == 0)
			continue;
		ssize_t size = recv(link->att[0], pdu, sizeof(pdu), MSG_DONTWAIT);
		if (size < 1)
			continue;
		uint8 answer[5];
		size_t answerLength = 0;
		if (pdu[0] == 0x1d) {
			answer[0] = 0x1e;
			answerLength = 1;
		} else if ((pdu[0] & 0x41) == 0 && pdu[0] != 0x1e) {
			answer[0] = 0x01;
			answer[1] = pdu[0];
			answer[2] = answer[3] = 0;
			answer[4] = 0x06;
			answerLength = 5;
		}
		if (answerLength > 0)
			send(link->att[0], answer, answerLength, 0);
	}

	if (!link->encrypted)
		_Disconnect(link);
}
