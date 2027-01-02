/*
 * Copyright 2026, The RenkuOS authors.
 * SPDX-License-Identifier: MIT
 */


#include "LEManagerPrivate.h"

#include <errno.h>
#include <new>
#include <stdio.h>
#include <sys/socket.h>

#include <Autolock.h>

#include <bluetooth/bdaddrUtils.h>
#include <bluetooth/bluetooth_error.h>
#include <bluetooth/HCI/btHCI_command.h>


using namespace Bluetooth;


static LEManager* sDefault = NULL;


static int
BindFixedChannel(uint16 cid)
{
	int descriptor = socket(AF_BLUETOOTH, SOCK_SEQPACKET,
		BLUETOOTH_PROTO_L2CAP);
	if (descriptor < 0)
		return -errno;
	sockaddr_l2cap_le local;
	memset(&local, 0, sizeof(local));
	local.l2cap_len = sizeof(local);
	local.l2cap_family = AF_BLUETOOTH;
	local.l2cap_bdaddr = BDADDR_ANY;
	local.l2cap_cid = cid;
	if (bind(descriptor, (sockaddr*)&local, sizeof(local)) != 0) {
		status_t error = errno;
		close(descriptor);
		return error < 0 ? error : -error;
	}
	return descriptor;
}


// #pragma mark - LEManager


LEManager::LEManager()
	:
	fLock("le manager"),
	fLinks(4),
	fATTSocket(-1),
	fSMPSocket(-1),
	fDispatcher(-1),
	fQuitting(false)
{
	fWakeUp[0] = fWakeUp[1] = -1;
	sDefault = this;
}


LEManager::~LEManager()
{
	Stop();
	sDefault = NULL;
}


LEManager*
LEManager::Default()
{
	return sDefault;
}


status_t
LEManager::Start()
{
	if (pipe(fWakeUp) != 0)
		return B_NO_MEMORY;

	fATTSocket = BindFixedChannel(L2CAP_CID_ATT);
	fSMPSocket = BindFixedChannel(L2CAP_CID_SMP);
	if (fATTSocket < 0 || fSMPSocket < 0) {
		LOG(LE_LOG_ERROR, "no LE fixed channels (ATT %s, SMP %s): an l2cap "
			"module without them, or another program holds them",
			fATTSocket < 0 ? strerror(fATTSocket) : "ok",
			fSMPSocket < 0 ? strerror(fSMPSocket) : "ok");
		return B_NOT_SUPPORTED;
	}

	fDispatcher = spawn_thread(_DispatcherThread, "le dispatcher",
		B_URGENT_DISPLAY_PRIORITY, this);
	if (fDispatcher < 0)
		return fDispatcher;
	resume_thread(fDispatcher);
	LOG(LE_LOG_INFO, "holding the LE fixed channels ATT and SMP");
	return B_OK;
}


void
LEManager::Stop()
{
	fLock.Lock();
	fQuitting = true;
	for (int32 i = 0; i < fLinks.CountItems(); i++) {
		fLinks.ItemAt(i)->gone = true;
		release_sem(fLinks.ItemAt(i)->changed);
	}
	fLock.Unlock();
	_WakeUp();

	if (fDispatcher >= 0) {
		status_t status;
		wait_for_thread(fDispatcher, &status);
		fDispatcher = -1;
	}

	CloseEnd(fATTSocket);
	CloseEnd(fSMPSocket);
	CloseEnd(fWakeUp[0]);
	CloseEnd(fWakeUp[1]);
}


// #pragma mark - events


void
LEManager::ControllerGone(hci_id hid)
{
	BAutolock locker(fLock);
	for (int32 i = 0; i < fLinks.CountItems(); i++) {
		LELink* link = fLinks.ItemAt(i);
		if (link->hid == hid) {
			link->gone = true;
			release_sem(link->changed);
		}
	}
	_WakeUp();
}


void
LEManager::HandleEvent(hci_id hid, const struct hci_event_header* event)
{
	const uint8* data = (const uint8*)(event + 1);
	const uint8 length = event->elen;

	switch (event->ecode) {
		case HCI_EVENT_LE_META:
			if (length < 1)
				break;
			if (data[0] == HCI_LE_SUBEVENT_CONN_COMPLETE
				|| data[0] == HCI_LE_SUBEVENT_ENHANCED_CONN_COMPLETE) {
				if (length >= 1 + sizeof(hci_ev_le_conn_complete)) {
					_LinkUp(hid, data + 1,
						data[0] == HCI_LE_SUBEVENT_ENHANCED_CONN_COMPLETE);
				}
			} else if (data[0] == 0x03 && length >= 10) {
				// LE Connection Update Complete: what the device asked for
				// shares the air with Wi-Fi (coexistence)
				LOG(LE_LOG_INFO, "link %#x: interval %.2f ms, latency %u, "
					"supervision timeout %u ms (status 0x%02x)",
					(data[2] | data[3] << 8) & 0x0fff,
					(data[4] | data[5] << 8) * 1.25, data[6] | data[7] << 8,
					(data[8] | data[9] << 8) * 10, data[1]);
			}
			break;

		case HCI_EVENT_DISCONNECTION_COMPLETE:
			// status, handle, reason
			if (length >= 4 && data[0] == BT_OK)
				_LinkDown(hid, (data[1] | data[2] << 8) & 0x0fff, data[3]);
			break;
	}
}


/*!	LE Connection Complete or its enhanced form: both start with status,
	handle, role, address type and address.
*/
void
LEManager::_LinkUp(hci_id hid, const uint8* complete, bool enhanced)
{
	const hci_ev_le_conn_complete* event
		= (const hci_ev_le_conn_complete*)complete;
	uint16 handle = B_LENDIAN_TO_HOST_INT16(event->handle) & 0x0fff;
	char address[18];
	LEAddressString(event->peer_address.b, address);

	BAutolock locker(fLock);
	if (event->status != BT_OK) {
		LOG(LE_LOG_INFO, "LE connection %s: status 0x%02x", address,
			event->status);
		return;
	}

	LELink* link = new(std::nothrow) LELink;
	if (link == NULL)
		return;
	link->hid = hid;
	link->handle = handle;
	link->address = event->peer_address;
	link->addressType = event->peer_address_type & 1;
	link->role = event->role;
	link->changed = create_sem(0, "le link");
	fLinks.AddItem(link);
	LOG(LE_LOG_INFO, "LE link %#x to %s (%s), interval %.2f ms", handle,
		address, link->addressType != 0 ? "random" : "public",
		B_LENDIAN_TO_HOST_INT16(event->interval) * 1.25);
	(void)enhanced;
}


void
LEManager::_LinkDown(hci_id hid, uint16 handle, uint8 reason)
{
	{
		BAutolock locker(fLock);
		LELink* link = _FindLink(hid, handle);
		if (link == NULL)
			return;
		char address[18];
		LOG(LE_LOG_INFO, "LE link %#x to %s gone: reason 0x%02x", handle,
			LEAddressString(link->address.b, address), reason);
		link->gone = true;
		link->reason = reason;
		release_sem(link->changed);
	}
	_WakeUp();
}


// #pragma mark - links


/*!	Drops a reference to \a link: the last one closes the worker's ends and
	deletes it.
*/
void
LEManager::_Release(LELink* link)
{
	BAutolock locker(fLock);
	if (--link->references > 0)
		return;
	CloseEnd(link->smp[0]);
	CloseEnd(link->att[0]);
	CloseEnd(link->smp[1]);
	CloseEnd(link->att[1]);
	if (link->changed >= 0)
		delete_sem(link->changed);
	delete link;
}


LELink*
LEManager::_FindLink(hci_id hid, uint16 handle)
{
	for (int32 i = 0; i < fLinks.CountItems(); i++) {
		LELink* link = fLinks.ItemAt(i);
		if (link->hid == hid && link->handle == handle && !link->gone)
			return link;
	}
	return NULL;
}


LELink*
LEManager::_FindLink(const bdaddr_t& address)
{
	for (int32 i = 0; i < fLinks.CountItems(); i++) {
		LELink* link = fLinks.ItemAt(i);
		if (bdaddrUtils::Compare(link->address, address) && !link->gone)
			return link;
	}
	return NULL;
}
