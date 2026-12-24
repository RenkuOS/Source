/*
 * Copyright 2026, The RenkuOS authors.
 * SPDX-License-Identifier: MIT
 */


/*!	The fixed channels of the LE links (part of the LE manager): the
	kernel's ATT and SMP sockets, the socket pairs of the links being
	served, and the answers for the links nobody serves.
*/


#include "LEManagerPrivate.h"

#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <sys/socket.h>

#include <Autolock.h>

#include "LEEncryption.h"
#include "LESMPChannel.h"


using namespace Bluetooth;


// #pragma mark - fixed channels


status_t
LEManager::_DispatcherThread(void* data)
{
	((LEManager*)data)->_Dispatch();
	return B_OK;
}


/*!	Moves the PDUs of the fixed channels between the kernel's sockets and
	the socket pairs of the links being served, and answers for the links
	nobody serves.
*/
void
LEManager::_Dispatch()
{
	while (true) {
		struct pollfd fds[3 + 2 * 16];
		LELink* owners[3 + 2 * 16];
		uint16 channels[3 + 2 * 16];
		int count = 0;
		{
			BAutolock locker(fLock);
			if (fQuitting)
				break;
			// the links that went away: their ends close, the dispatcher's
			// reference goes
			for (int32 i = fLinks.CountItems() - 1; i >= 0; i--) {
				LELink* link = fLinks.ItemAt(i);
				if (!link->gone)
					continue;
				CloseEnd(link->smp[1]);
				CloseEnd(link->att[1]);
				fLinks.RemoveItemAt(i);
				_Release(link);
			}

			fds[0].fd = fWakeUp[0];
			fds[1].fd = fSMPSocket;
			fds[2].fd = fATTSocket;
			count = 3;
			for (int32 i = 0; i < fLinks.CountItems() && count + 2
					<= (int)(sizeof(fds) / sizeof(fds[0])); i++) {
				LELink* link = fLinks.ItemAt(i);
				if (link->smp[1] >= 0) {
					fds[count].fd = link->smp[1];
					owners[count] = link;
					channels[count++] = L2CAP_CID_SMP;
				}
				if (link->att[1] >= 0) {
					fds[count].fd = link->att[1];
					owners[count] = link;
					channels[count++] = L2CAP_CID_ATT;
				}
			}
		}
		for (int i = 0; i < count; i++) {
			fds[i].events = POLLIN;
			fds[i].revents = 0;
		}

		int ready = poll(fds, count, -1);
		if (ready < 0 && errno != EINTR) {
			LOG(LE_LOG_ERROR, "poll: %s", strerror(errno));
			snooze(100000);
			continue;
		}
		if (ready <= 0)
			continue;

		if ((fds[0].revents & POLLIN) != 0) {
			char buffer[16];
			read(fWakeUp[0], buffer, sizeof(buffer));
		}
		if ((fds[1].revents & POLLIN) != 0)
			_ReadFixed(fSMPSocket, L2CAP_CID_SMP);
		if ((fds[2].revents & POLLIN) != 0)
			_ReadFixed(fATTSocket, L2CAP_CID_ATT);

		// what the workers send
		for (int i = 3; i < count; i++) {
			if ((fds[i].revents & (POLLIN | POLLHUP | POLLERR)) == 0)
				continue;
			uint8 pdu[kMaximumPDU];
			ssize_t size = recv(fds[i].fd, pdu, sizeof(pdu), MSG_DONTWAIT);
			if (size <= 0)
				continue;
			BAutolock locker(fLock);
			LELink* link = owners[i];
			if (fLinks.HasItem(link) && !link->gone) {
				sockaddr_l2cap_le peer;
				FillPeer(peer, link->address, link->addressType,
					channels[i]);
				if (sendto(channels[i] == L2CAP_CID_SMP
							? fSMPSocket : fATTSocket,
						pdu, size, 0, (sockaddr*)&peer, sizeof(peer)) < 0) {
					// the worker finds out by its timeout, or by the link
					// going, which is the usual reason
					LOG(LE_LOG_ERROR, "link %#x: a PDU on channel %u was "
						"not sent: %s", link->handle, channels[i],
						strerror(errno));
				}
			}
		}
	}
}


void
LEManager::_ReadFixed(int descriptor, uint16 cid)
{
	uint8 pdu[kMaximumPDU];
	sockaddr_l2cap_le from;
	memset(&from, 0, sizeof(from));
	socklen_t fromLength = sizeof(from);
	ssize_t size = recvfrom(descriptor, pdu, sizeof(pdu), MSG_DONTWAIT,
		(sockaddr*)&from, &fromLength);
	if (size <= 0)
		return;

	BAutolock locker(fLock);
	LELink* link = _FindLink(from.l2cap_bdaddr);
	int end = -1;
	if (link != NULL)
		end = cid == L2CAP_CID_SMP ? link->smp[1] : link->att[1];
	if (end >= 0) {
		if (LEPassesToLink(cid, pdu, size,
				(from.l2cap_mode & L2CAP_FIXED_ENCRYPTED) != 0)) {
			send(end, pdu, size, MSG_DONTWAIT);
			return;
		}
		LOG(LE_LOG_INFO, "link %#x is not encrypted: PDU %#x on channel %u "
			"not taken", link->handle, pdu[0], cid);
	}
	_Unserved(link, cid, pdu, size);
	(void)fromLength;
}


/*!	A PDU for a link nobody serves: what the kernel would have answered
	(ATT requests are not supported, indications confirmed, a pairing not
	supported). A Security Request of a device starts serving it:
	encrypted with its bond, or, as the device and not the user asked,
	paired after the user agrees.
*/
void
LEManager::_Unserved(LELink* link, uint16 cid, const uint8* pdu,
	size_t length)
{
	if (link == NULL || length < 1)
		return;

	uint8 answer[5];
	size_t answerLength = 0;
	if (cid == L2CAP_CID_ATT) {
		if (pdu[0] == 0x1d) {
			answer[0] = 0x1e;
			answerLength = 1;
		} else if ((pdu[0] & 0x41) == 0 && pdu[0] != 0x1e) {
			answer[0] = 0x01;
			answer[1] = pdu[0];
			answer[2] = answer[3] = 0;
			answer[4] = 0x06;
				// Request Not Supported
			answerLength = 5;
		}
	} else if (pdu[0] == LE_SMP_PAIRING_REQUEST) {
		// this side pairs as the central only
		answer[0] = LE_SMP_PAIRING_FAILED;
		answer[1] = 0x05;
			// Pairing Not Supported
		answerLength = 2;
	} else if (pdu[0] == LE_SMP_SECURITY_REQUEST && !link->asked
		&& !fQuitting) {
		char address[18];
		LEAddressString(link->address.b, address);
		LEBond bond;
		bool bonded = fBonds.Find(link->address, link->addressType, bond);
		SMPClearSecret(bond.ltk, sizeof(bond.ltk));
		LOG(LE_LOG_INFO, "Security Request from %s (AuthReq 0x%02x)%s",
			address, length > 1 ? pdu[1] : 0,
			bonded ? "" : ": not bonded, asking the user");
		link->asked = true;
		_StartWorker(link, true, "le security request");
	}

	if (answerLength > 0) {
		sockaddr_l2cap_le peer;
		FillPeer(peer, link->address, link->addressType, cid);
		sendto(cid == L2CAP_CID_SMP ? fSMPSocket : fATTSocket, answer,
			answerLength, 0, (sockaddr*)&peer, sizeof(peer));
	}
}


void
LEManager::_WakeUp()
{
	if (fWakeUp[1] >= 0)
		write(fWakeUp[1], "w", 1);
}
