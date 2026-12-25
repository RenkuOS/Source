/*
 * Copyright 2026, The RenkuOS authors.
 * SPDX-License-Identifier: MIT
 */


#include "LEManagerPrivate.h"

#include <errno.h>
#include <new>
#include <stdio.h>
#include <sys/socket.h>

#include <Application.h>
#include <Autolock.h>
#include <MessageRunner.h>

#include <bluetooth/bdaddrUtils.h>
#include <bluetooth/bluetooth_error.h>
#include <bluetooth/HCI/btHCI_command.h>

#include "BluetoothServer.h"
#include "LESMPChannel.h"
#include "LocalDeviceImpl.h"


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
	fQuitting(false),
	fStopped(false),
	fConnectingHid(-1),
	fConnected(-1),
	fConnectedLink(NULL),
	fConnectStatus(kNoStatus),
	fConnectIssued(false),
	fInitiating(false),
	fAutoConnecting(false),
	fRestartAutoConnect(false),
	fAutoConnectPauses(0),
	fProgramScanning(false),
	fProgramConnecting(false),
	fProgramWaiting(false),
	fProgramWaitingHid(-1),
	fProgramWaitGeneration(0),
	fControllers(2),
	fQuestions(2),
	fNextQuestion(1)
{
	fWakeUp[0] = fWakeUp[1] = -1;
	memset(&fConnectingAddress, 0, sizeof(fConnectingAddress));
	sDefault = this;
}


LEManager::~LEManager()
{
	Stop();
	sDefault = NULL;
	for (int32 i = 0; i < fControllers.CountItems(); i++)
		delete fControllers.ItemAt(i);
}


LEManager*
LEManager::Default()
{
	return sDefault;
}


status_t
LEManager::Start()
{
	fBonds.Load();

	fConnected = create_sem(0, "le connection");
	if (fConnected < 0 || pipe(fWakeUp) != 0)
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


/*!	Ends the links and waits for the threads that serve them. Returns
	false when one did not end in time: the manager must then stay.
*/
bool
LEManager::Stop()
{
	if (fStopped)
		return true;

	// the devices learn at once that the links are gone
	struct { hci_id hid; uint16 handle; } links[16];
	int32 count = 0;
	fLock.Lock();
	for (int32 i = 0; i < fLinks.CountItems() && count < 16; i++) {
		LELink* link = fLinks.ItemAt(i);
		if (!link->gone && !fQuitting) {
			links[count].hid = link->hid;
			links[count++].handle = link->handle;
		}
	}
	fLock.Unlock();
	for (int32 i = 0; i < count; i++) {
		uint8 disconnect[3] = { (uint8)links[i].handle,
			(uint8)(links[i].handle >> 8), kRemoteUserTerminated };
		_Command(links[i].hid, PACK_OPCODE(OGF_LINK_CONTROL, OCF_DISCONNECT),
			disconnect, sizeof(disconnect));
	}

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

	// the workers end with their links: their sockets see the other end
	// close, a connection attempt and a question to the user end at once
	fLock.Lock();
	for (int32 i = 0; i < fLinks.CountItems(); i++) {
		CloseEnd(fLinks.ItemAt(i)->smp[1]);
		CloseEnd(fLinks.ItemAt(i)->att[1]);
	}
	for (int32 i = 0; i < fQuestions.CountItems(); i++)
		release_sem(fQuestions.ItemAt(i)->answered);
	if (fConnected >= 0)
		release_sem(fConnected);
	fLock.Unlock();

	// what they wait for is bounded (the SMP timeout, the encryption
	// timeout, a message with a timeout): wait for them, with a limit
	bigtime_t deadline = system_time() + kStopTimeout;
	bool ended = true;
	while (true) {
		fLock.Lock();
		thread_id thread = fWorkers.CountItems() > 0
			? (thread_id)(addr_t)fWorkers.ItemAt(0) : -1;
		fLock.Unlock();
		if (thread < 0)
			break;
		status_t result;
		if (wait_for_thread_etc(thread, B_ABSOLUTE_TIMEOUT, deadline, &result)
				== B_TIMED_OUT) {
			ended = false;
			break;
		}
		// gone: it may not have taken itself out yet
		fLock.Lock();
		fWorkers.RemoveItem((void*)(addr_t)thread);
		fLock.Unlock();
	}
	if (!ended) {
		fLock.Lock();
		LOG(LE_LOG_ERROR, "%" B_PRId32 " LE workers did not end",
			fWorkers.CountItems());
		fLock.Unlock();
		return false;
	}

	CloseEnd(fATTSocket);
	CloseEnd(fSMPSocket);
	CloseEnd(fWakeUp[0]);
	CloseEnd(fWakeUp[1]);
	if (fConnected >= 0)
		delete_sem(fConnected);
	fConnected = -1;
	fStopped = true;
	return true;
}


// #pragma mark - events


/*!	The LE set-up of the controller \a hid is done: its address, which SMP
	needs, is asked for, and the bonded devices are waited for.
*/
void
LEManager::ControllerReady(hci_id hid)
{
	{
		BAutolock locker(fLock);
		bool known = false;
		for (int32 i = 0; i < fControllers.CountItems(); i++)
			known |= fControllers.ItemAt(i)->hid == hid;
		if (!known) {
			Controller* controller = new(std::nothrow) Controller;
			if (controller == NULL)
				return;
			controller->hid = hid;
			controller->addressKnown = false;
			fControllers.AddItem(controller);
		}
		// set up again (after HCI_Reset): nothing is pending
		fInitiating = false;
		fAutoConnecting = false;
		fRestartAutoConnect = false;
		_ForgetPrograms();
	}
	// the answer comes as a Command Complete (HandleEvent())
	_Command(hid, PACK_OPCODE(OGF_INFORMATIONAL_PARAM, OCF_READ_BD_ADDR),
		NULL, 0);
	_StartAutoConnect(hid);
}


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
	for (int32 i = 0; i < fControllers.CountItems(); i++) {
		if (fControllers.ItemAt(i)->hid == hid)
			delete fControllers.RemoveItemAt(i--);
	}
	fInitiating = false;
	fAutoConnecting = false;
	fRestartAutoConnect = false;
	_ForgetPrograms();
	_WakeUp();
}


void
LEManager::HandleEvent(hci_id hid, const struct hci_event_header* event)
{
	const uint8* data = (const uint8*)(event + 1);
	const uint8 length = event->elen;

	switch (event->ecode) {
		case HCI_EVENT_CMD_COMPLETE:
		{
			// commands, opcode, status, return parameters
			if (length < 4)
				break;
			uint16 opcode = data[1] | data[2] << 8;
			if (opcode == PACK_OPCODE(OGF_LE_CONTROL, OCF_LE_CREATE_CONN_CANCEL)
				&& data[3] != BT_OK) {
				// nothing was pending (Command Disallowed)
				fLock.Lock();
				LOG(LE_LOG_INFO, "LE Create Connection Cancel: 0x%02x, "
					"nothing pending", data[3]);
				fInitiating = false;
				fAutoConnecting = false;
				_InitiatingEnded();
				bool restart = fRestartAutoConnect;
				fRestartAutoConnect = false;
				fLock.Unlock();
				if (restart)
					_StartAutoConnect(hid);
			}
			if ((opcode == PACK_OPCODE(OGF_LE_CONTROL,
						OCF_LE_CLEAR_ACCEPT_LIST)
					|| opcode == PACK_OPCODE(OGF_LE_CONTROL,
						OCF_LE_ADD_TO_ACCEPT_LIST))
				&& data[3] != BT_OK) {
				LOG(LE_LOG_ERROR, "%s the accept list: 0x%02x",
					opcode == PACK_OPCODE(OGF_LE_CONTROL,
						OCF_LE_CLEAR_ACCEPT_LIST) ? "clearing" : "adding to",
					data[3]);
			}
			if (opcode == PACK_OPCODE(OGF_INFORMATIONAL_PARAM, OCF_READ_BD_ADDR)
				&& length >= 4 + sizeof(bdaddr_t) && data[3] == BT_OK) {
				BAutolock locker(fLock);
				for (int32 i = 0; i < fControllers.CountItems(); i++) {
					Controller* controller = fControllers.ItemAt(i);
					if (controller->hid == hid) {
						memcpy(&controller->address, data + 4,
							sizeof(bdaddr_t));
						controller->addressKnown = true;
					}
				}
			}
			break;
		}

		case HCI_EVENT_CMD_STATUS:
		{
			// status, commands, opcode: an LE Create Connection taken up,
			// or a refused command, as the event that would have followed
			// does not come
			if (length < 4)
				break;
			uint16 opcode = data[2] | data[3] << 8;
			BAutolock locker(fLock);
			if (opcode == PACK_OPCODE(OGF_LE_CONTROL, OCF_LE_CREATE_CONN)) {
				if (data[0] == BT_OK) {
					fInitiating = true;
					LOG(LE_LOG_INFO, "LE Create Connection pending (%s)",
						fAutoConnecting ? "the bonded devices"
							: fProgramConnecting ? "a program" : "a pairing");
					break;
				}
				LOG(LE_LOG_INFO, "LE Create Connection refused: 0x%02x",
					data[0]);
				fInitiating = false;
				fAutoConnecting = false;
				_InitiatingEnded();
				if (fConnectIssued && fConnectingHid == hid
					&& fConnectedLink == NULL) {
					// the pairing's own
					fConnectStatus = data[0];
					release_sem(fConnected);
				} else if (fProgramConnecting) {
					fProgramConnecting = false;
					locker.Unlock();
					_ResumeAutoConnect(hid);
				}
			} else if (data[0] != BT_OK && opcode
					== PACK_OPCODE(OGF_LE_CONTROL, OCF_LE_START_ENCRYPTION)) {
				for (int32 i = 0; i < fLinks.CountItems(); i++) {
					LELink* link = fLinks.ItemAt(i);
					if (link->hid == hid && link->encrypting) {
						link->encrypting = false;
						link->encryptStatus = data[0];
						release_sem(link->changed);
					}
				}
			}
			break;
		}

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

		case HCI_EVENT_ENCRYPT_CHANGE:
		case HCI_EVENT_ENCRYPTION_KEY_REFRESH_COMPLETE:
		{
			// status, handle (, enabled)
			if (length < 3)
				break;
			uint16 handle = (data[1] | data[2] << 8) & 0x0fff;
			BAutolock locker(fLock);
			LELink* link = _FindLink(hid, handle);
			if (link == NULL)
				break;
			link->encrypting = false;
			link->encryptStatus = data[0];
			if (data[0] == BT_OK) {
				link->encrypted = event->ecode
						== HCI_EVENT_ENCRYPTION_KEY_REFRESH_COMPLETE
					|| (length >= 4 && data[3] != 0);
			}
			release_sem(link->changed);
			break;
		}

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
	bool ours = fConnectIssued && fConnectingHid == hid
		&& fConnectedLink == NULL
		&& bdaddrUtils::Compare(fConnectingAddress, event->peer_address);
	// the end of an LE Create Connection, whatever it was (a peripheral
	// link would not be, but this side does not advertise)
	bool wasAutoConnecting = fAutoConnecting;
	fInitiating = false;
	fAutoConnecting = false;
	_InitiatingEnded();
	bool restart = fRestartAutoConnect
		|| (wasAutoConnecting && event->status == BT_OK);
		// the other bonded devices may still come back
	fRestartAutoConnect = false;
	bool resume = fProgramConnecting;
	fProgramConnecting = false;

	if (event->status != BT_OK) {
		LOG(LE_LOG_INFO, "LE connection %s: status 0x%02x%s", address,
			event->status, event->status == kUnknownConnection
				? " (cancelled)" : "");
		if (fConnectIssued && fConnectingHid == hid && fConnectedLink == NULL
			&& (ours || event->status == kUnknownConnection)) {
			// the pairing's own attempt ended
			fConnectStatus = event->status;
			release_sem(fConnected);
		}
		locker.Unlock();
		if (resume)
			_ResumeAutoConnect(hid);
		else if (restart)
			_StartAutoConnect(hid);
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

	if (ours) {
		// the pairing's; it resumes the bonded devices' connection
		link->references++;
		fConnectedLink = link;
		fConnectStatus = BT_OK;
		release_sem(fConnected);
		return;
	}

	LEBond bond;
	if (link->role == 0 && fBonds.Find(link->address, link->addressType, bond)
		&& !fQuitting) {
		// a bonded device came back: encrypt with its key, serve it
		link->asked = true;
		_StartWorker(link, false, "le reconnection");
	}
	SMPClearSecret(bond.ltk, sizeof(bond.ltk));
	(void)enhanced;

	locker.Unlock();
	if (resume)
		_ResumeAutoConnect(hid);
	else if (restart)
		_StartAutoConnect(hid);
}


void
LEManager::_LinkDown(hci_id hid, uint16 handle, uint8 reason)
{
	bool restart = false;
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
		LEBond bond;
		restart = fBonds.Find(link->address, link->addressType, bond);
		SMPClearSecret(bond.ltk, sizeof(bond.ltk));
	}
	_WakeUp();
	if (restart)
		_RefreshAutoConnect(hid);
}


// #pragma mark - links


/*!	Gives the link its socket pairs: from now on, what the device sends on
	its fixed channels goes to the worker.
*/
status_t
LEManager::_Attach(LELink* link)
{
	int smp[2];
	int att[2];
	if (socketpair(AF_UNIX, SOCK_SEQPACKET, 0, smp) != 0)
		return errno;
	if (socketpair(AF_UNIX, SOCK_SEQPACKET, 0, att) != 0) {
		status_t error = errno;
		close(smp[0]);
		close(smp[1]);
		return error;
	}

	BAutolock locker(fLock);
	if (link->gone || link->served) {
		close(smp[0]);
		close(smp[1]);
		close(att[0]);
		close(att[1]);
		return link->gone ? B_DEV_NOT_READY : B_BUSY;
	}
	link->smp[0] = smp[0];
	link->smp[1] = smp[1];
	link->att[0] = att[0];
	link->att[1] = att[1];
	link->served = true;
	_WakeUp();
	return B_OK;
}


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


// #pragma mark - reconnection


/*!	The bonded devices that are not connected reconnect through the
	controller's accept list: LE Create Connection with the accept list
	policy takes the first of them that advertises (a mouse that wakes up),
	until it is cancelled. Not while something else needs the controller
	(fAutoConnectPauses), nor when they are all connected.
*/
void
LEManager::_StartAutoConnect(hci_id hid)
{
	BObjectList<LEBond, true> waiting(4);
	{
		BAutolock locker(fLock);
		if (fAutoConnecting || fInitiating || fAutoConnectPauses > 0
			|| fConnectingHid >= 0 || fQuitting)
			return;
		for (int32 i = 0; i < fBonds.Count(); i++) {
			LEBond* bond = new(std::nothrow) LEBond;
			if (bond == NULL || !fBonds.BondAt(i, *bond)) {
				delete bond;
				continue;
			}
			SMPClearSecret(bond->ltk, sizeof(bond->ltk));
			SMPClearSecret(bond->irk, sizeof(bond->irk));
			bool connected = false;
			for (int32 j = 0; j < fLinks.CountItems() && !connected; j++) {
				LELink* link = fLinks.ItemAt(j);
				LEBond linked;
				connected = !link->gone && link->hid == hid
					&& fBonds.Find(link->address, link->addressType, linked)
					&& bdaddrUtils::Compare(linked.address, bond->address);
				SMPClearSecret(linked.ltk, sizeof(linked.ltk));
			}
			if (connected)
				delete bond;
			else
				waiting.AddItem(bond);
		}
		if (waiting.CountItems() == 0)
			return;
		fAutoConnecting = true;
		fInitiating = true;
			// until its Command Status says otherwise
	}

	_Command(hid, PACK_OPCODE(OGF_LE_CONTROL, OCF_LE_CLEAR_ACCEPT_LIST),
		NULL, 0);
	for (int32 i = 0; i < waiting.CountItems(); i++) {
		// a device that gave its identity is known by it (it may connect
		// with a resolvable private address, which needs the controller's
		// resolving list: not used), the others by the address they
		// paired with; HCI address types: public 0, random 1
		const LEBond* bond = waiting.ItemAt(i);
		hci_cp_le_add_to_accept_list entry;
		entry.address_type = bond->hasIdentity
			? bond->identityType : bond->addressType;
		entry.address = bond->hasIdentity ? bond->identity : bond->address;
		char address[18];
		LOG(LE_LOG_DEBUG, "accept list: %s (%s, %s)",
			LEAddressString(entry.address.b, address),
			entry.address_type != 0 ? "random" : "public",
			bond->hasIdentity ? "identity address" : "paired address");
		_Command(hid, PACK_OPCODE(OGF_LE_CONTROL, OCF_LE_ADD_TO_ACCEPT_LIST),
			&entry, sizeof(entry));
	}

	hci_cp_le_create_conn create;
	memset(&create, 0, sizeof(create));
	create.scan_interval = B_HOST_TO_LENDIAN_INT16(kAutoScanInterval);
	create.scan_window = B_HOST_TO_LENDIAN_INT16(kAutoScanWindow);
	create.filter_policy = 1;
		// the accept list
	create.own_address_type = 0;
	create.interval_min = B_HOST_TO_LENDIAN_INT16(kIntervalMin);
	create.interval_max = B_HOST_TO_LENDIAN_INT16(kIntervalMax);
	create.supervision_timeout = B_HOST_TO_LENDIAN_INT16(kSupervisionTimeout);
	LOG(LE_LOG_DEBUG, "LE Create Connection, filter policy: the accept list");
	if (_Command(hid, PACK_OPCODE(OGF_LE_CONTROL, OCF_LE_CREATE_CONN),
			&create, sizeof(create)) != B_OK) {
		BAutolock locker(fLock);
		fAutoConnecting = false;
		fInitiating = false;
		return;
	}
	LOG(LE_LOG_INFO, "waiting for %" B_PRId32 " bonded LE devices",
		waiting.CountItems());
}


/*!	Starts the accept list connection again with the bonds and links as
	they are now. Never waits: also called from the event thread.
*/
void
LEManager::_RefreshAutoConnect(hci_id hid)
{
	{
		BAutolock locker(fLock);
		if (fAutoConnecting) {
			// the accept list cannot change while it is used: cancel, and
			// start again at the end of the cancelled attempt (_LinkUp())
			fRestartAutoConnect = true;
			locker.Unlock();
			_Command(hid, PACK_OPCODE(OGF_LE_CONTROL,
				OCF_LE_CREATE_CONN_CANCEL), NULL, 0);
			return;
		}
	}
	_StartAutoConnect(hid);
}


/*!	Something needs the controller without the accept list connection: it
	is cancelled, and this waits until the controller has ended it. Until
	as many _ResumeAutoConnect() calls, it is not started again. Waits for
	an event: only from a thread that holds neither fLock nor the server's
	devices lock, which the looper holds for every message and the event
	thread needs for every event (a worker, such as a pairing).
*/
void
LEManager::_PauseAutoConnect(hci_id hid)
{
	bool cancel;
	{
		BAutolock locker(fLock);
		fAutoConnectPauses++;
		fRestartAutoConnect = false;
		cancel = fAutoConnecting;
	}
	if (cancel)
		_CancelInitiating(hid);
}


void
LEManager::_ResumeAutoConnect(hci_id hid)
{
	{
		BAutolock locker(fLock);
		if (fAutoConnectPauses > 0)
			fAutoConnectPauses--;
		if (fAutoConnectPauses > 0)
			return;
	}
	_StartAutoConnect(hid);
}


/*!	LE Create Connection Cancel, then waits (2 s at most) for the end of
	the attempt: LE Connection Complete 0x02, or the cancel's refusal when
	nothing was pending.
*/
void
LEManager::_CancelInitiating(hci_id hid)
{
	LOG(LE_LOG_INFO, "cancelling the pending LE Create Connection");
	_Command(hid, PACK_OPCODE(OGF_LE_CONTROL, OCF_LE_CREATE_CONN_CANCEL),
		NULL, 0);
	for (int32 i = 0; i < 40; i++) {
		{
			BAutolock locker(fLock);
			if (!fInitiating)
				return;
		}
		snooze(50000);
	}
	BAutolock locker(fLock);
	LOG(LE_LOG_ERROR, "the pending LE Create Connection did not end in 2 s");
	fInitiating = false;
	fAutoConnecting = false;
}


/*!	A program's scan or connection that a reset or the controller's going
	away ended; a command that waited may go. Called with fLock held.
*/
void
LEManager::_ForgetPrograms()
{
	if (fProgramScanning && fAutoConnectPauses > 0)
		fAutoConnectPauses--;
	if (fProgramConnecting && fAutoConnectPauses > 0)
		fAutoConnectPauses--;
	fProgramScanning = false;
	fProgramConnecting = false;
	_InitiatingEnded();
}


/*!	The controller ended an LE Create Connection: a program's command that
	waited for it goes, from the looper (it holds the devices lock, which
	this thread, the event thread, holds now). Called with fLock held;
	never waits.
*/
void
LEManager::_InitiatingEnded()
{
	if (!fProgramWaiting)
		return;
	fProgramWaiting = false;
	BMessage free(kMsgLEControllerFree);
	free.AddInt32("hci_id", fProgramWaitingHid);
	free.AddInt32("generation", fProgramWaitGeneration);
	free.AddBool("timed_out", false);
	be_app_messenger.SendMessage(&free, (BHandler*)NULL, 0);
		// lost when the looper's port is full: the timeout comes anyway
}


/*!	A program sends \a command (raw, header first): a scan it enables, or
	a connection it creates, needs the controller without the accept list
	connection (the RTL8852BU, for one, gives no advertising reports while
	it is pending, though it accepts the scan). When that is pending, it is
	cancelled and true returned: the command must wait for
	kMsgLEControllerFree, which comes when the controller has ended it, or
	after kProgramWaitTimeout. Called on the looper, with the devices lock
	held: waiting here would keep the event thread, and so the end of the
	attempt, out.
*/
bool
LEManager::BeforeProgramCommand(hci_id hid, const uint8* command,
	size_t size)
{
	if (size < HCI_COMMAND_HDR_SIZE)
		return false;
	uint16 opcode = command[0] | command[1] << 8;
	const uint8* parameters = command + HCI_COMMAND_HDR_SIZE;
	size_t length = size - HCI_COMMAND_HDR_SIZE;

	bool pause = false;
	bool wait = false;
	int32 generation = 0;
	{
		BAutolock locker(fLock);
		if (opcode == PACK_OPCODE(OGF_LE_CONTROL, OCF_LE_SET_SCAN_ENABLE)
			&& length >= 1 && parameters[0] != 0 && !fProgramScanning) {
			fProgramScanning = true;
			pause = true;
		} else if (opcode == PACK_OPCODE(OGF_LE_CONTROL, OCF_LE_CREATE_CONN)
			&& !fProgramConnecting) {
			fProgramConnecting = true;
			pause = true;
		}
		if (pause) {
			fAutoConnectPauses++;
			fRestartAutoConnect = false;
			if (fAutoConnecting && fInitiating) {
				wait = true;
				fProgramWaiting = true;
				fProgramWaitingHid = hid;
				generation = ++fProgramWaitGeneration;
			}
		}
	}
	if (!pause)
		return false;

	LOG(LE_LOG_INFO, "a program %s: the bonded devices wait",
		opcode == PACK_OPCODE(OGF_LE_CONTROL, OCF_LE_CREATE_CONN)
			? "connects" : "scans");
	if (!wait)
		return false;

	LOG(LE_LOG_INFO, "cancelling the pending LE Create Connection; the "
		"program's command waits for its end");
	_Command(hid, PACK_OPCODE(OGF_LE_CONTROL, OCF_LE_CREATE_CONN_CANCEL),
		NULL, 0);
	BMessage timeout(kMsgLEControllerFree);
	timeout.AddInt32("hci_id", hid);
	timeout.AddInt32("generation", generation);
	timeout.AddBool("timed_out", true);
	BMessageRunner::StartSending(be_app_messenger, &timeout,
		kProgramWaitTimeout, 1);
	return true;
}


/*!	After a program's \a command went out (\a sent): its scan ended, or
	its command could not be sent. Its connection ends with LE Connection
	Complete (_LinkUp()).
*/
void
LEManager::AfterProgramCommand(hci_id hid, const uint8* command, size_t size,
	status_t sent)
{
	if (size < HCI_COMMAND_HDR_SIZE)
		return;
	uint16 opcode = command[0] | command[1] << 8;
	const uint8* parameters = command + HCI_COMMAND_HDR_SIZE;
	size_t length = size - HCI_COMMAND_HDR_SIZE;

	bool resume = false;
	{
		BAutolock locker(fLock);
		if (opcode == PACK_OPCODE(OGF_LE_CONTROL, OCF_LE_SET_SCAN_ENABLE)
			&& length >= 1 && fProgramScanning
			&& (parameters[0] == 0 || sent != B_OK)) {
			fProgramScanning = false;
			resume = true;
		} else if (opcode == PACK_OPCODE(OGF_LE_CONTROL, OCF_LE_CREATE_CONN)
			&& fProgramConnecting && sent != B_OK) {
			fProgramConnecting = false;
			resume = true;
		}
	}
	if (resume)
		_ResumeAutoConnect(hid);
}


/*!	kMsgLEControllerFree came (on the looper): whether the program's
	commands that wait may go. A timeout of a wait that already ended, or
	of an earlier one, changes nothing.
*/
bool
LEManager::ControllerFree(int32 generation, bool timedOut)
{
	BAutolock locker(fLock);
	if (timedOut && fProgramWaiting
		&& generation == fProgramWaitGeneration) {
		LOG(LE_LOG_ERROR, "the pending LE Create Connection did not end in "
			"%d s; the program's command goes anyway",
			(int)(kProgramWaitTimeout / 1000000));
		fProgramWaiting = false;
		fInitiating = false;
		fAutoConnecting = false;
	}
	return !fProgramWaiting;
}


// #pragma mark - commands


status_t
LEManager::_Command(hci_id hid, uint16 opcode, const void* parameters,
	uint8 length)
{
	uint8 command[HCI_COMMAND_HDR_SIZE + 255];
	command[0] = opcode & 0xff;
	command[1] = opcode >> 8;
	command[2] = length;
	if (length > 0)
		memcpy(command + HCI_COMMAND_HDR_SIZE, parameters, length);

	// never with fLock held: the event thread holds the devices lock
	// while it takes fLock
	BluetoothServer* server = (BluetoothServer*)be_app;
	BAutolock locker(server->DevicesLock());
	LocalDeviceImpl* device = server->LocateLocalDeviceImpl(hid);
	status_t status = device != NULL
		? device->IssueRawCommand(command, HCI_COMMAND_HDR_SIZE + length)
		: B_DEV_NOT_READY;
	SMPClearSecret(command, sizeof(command));
	return status;
}


bool
LEManager::_LocalAddress(hci_id hid, bdaddr_t& _address)
{
	BAutolock locker(fLock);
	for (int32 i = 0; i < fControllers.CountItems(); i++) {
		Controller* controller = fControllers.ItemAt(i);
		if (controller->hid == hid && controller->addressKnown) {
			_address = controller->address;
			return true;
		}
	}
	return false;
}
