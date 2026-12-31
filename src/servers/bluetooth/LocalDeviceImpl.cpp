/*
 * Copyright 2008 Oliver Ruiz Dorantes, oliver.ruiz.dorantes_at_gmail.com
 * Copyright 2008 Mika Lindqvist, monni1995_at_gmail.com
 * All rights reserved. Distributed under the terms of the MIT License.
 *
 */

#include "BluetoothServer.h"

#include "CommandManager.h"
#include "Debug.h"
#include "LocalDeviceImpl.h"
#include "Notifications.h"
#include "bluetooth/HCI/btHCI_command.h"

#include <bluetooth/bdaddrUtils.h>
#include <bluetooth/DeviceClass.h>
#include <bluetooth/bluetooth_error.h>
#include <bluetooth/LinkKeyUtils.h>
#include <bluetooth/HCI/btHCI_event.h>

#include <PincodeWindow.h>

#include "PairingConfirmationWindow.h"

#include "BondStore.h"
#include "HogpDriver.h"

#include <Autolock.h>
#include <Directory.h>
#include <Entry.h>
#include <File.h>
#include <FindDirectory.h>
#include <MessageRunner.h>
#include <stdio.h>
#include <syslog.h>
#include <new>


#if 0
#pragma mark - Class methods -
#endif


// the size of one response in an inquiry result event, with or without RSSI
static const size_t kInquiryResponseSize = 14;

// HOGP workers in a row that may give a device up before the reconnect
// watch stops trying it (see ServerRemoteDevice::hogp_failures)
static const int32 kHogpGiveUp = 3;


// Factory methods
LocalDeviceImpl*
LocalDeviceImpl::CreateControllerAccessor(BPath* path)
{
	HCIDelegate* delegate = new(std::nothrow) HCIControllerAccessor(path);
	if (delegate == NULL)
		return NULL;

	LocalDeviceImpl* device = new(std::nothrow) LocalDeviceImpl(delegate);
	if (device == NULL) {
		delete delegate;
		return NULL;
	}

	return device;
}


LocalDeviceImpl*
LocalDeviceImpl::CreateTransportAccessor(BPath* path)
{
	HCIDelegate* delegate = new(std::nothrow) HCITransportAccessor(path);
	if (delegate == NULL)
		return NULL;

	LocalDeviceImpl* device = new(std::nothrow) LocalDeviceImpl(delegate);
	if (device == NULL) {
		delete delegate;
		return NULL;
	}

	return device;
}


LocalDeviceImpl::LocalDeviceImpl(HCIDelegate* hd)
	:
	LocalDeviceHandler(hd),
	fRemoteDevicesLock("bluetooth remote devices"),
	fDiscoverable(false),
	fResetPending(0),
	fLEScanActive(false),
	fBondStore(NULL),
	fSmpPairing(NULL),
	fLEConnectAttempt(0),
	fLEConnectPending(false),
	fRunningWorkers(0),
	fWorkersAborted(0),
	fReconnectWatch(kWatchOff)
{
	fLEConnectPeer = bdaddrUtils::NullAddress();
	LoadRemoteDevices();
}


LocalDeviceImpl::~LocalDeviceImpl()
{
	// The HOGP workers hold raw pointers to fSmpPairing and, through it, to
	// this object: call them back out of their blocking waits and let them
	// run out before anything they use goes away. They poll the flag
	// between short receive slices, so this is a short wait.
	atomic_set(&fWorkersAborted, 1);
	if (fSmpPairing != NULL)
		fSmpPairing->Abort();
	while (atomic_get(&fRunningWorkers) > 0)
		snooze(10000);

	// the links of a controller that goes away are gone with it
	for (int32 i = 0; i < fRemoteDevicesList.CountItems(); i++) {
		ServerRemoteDevice* rd = fRemoteDevicesList.ItemAt(i);
		if (rd->conn_state != RemoteDevice::DISCONNECTED)
			_LinkDown(rd);
	}

	SaveRemoteDevices();

	delete fSmpPairing;
	BondStore::Release(fBondStore);
}


void
LocalDeviceImpl::Unregister()
{
	BMessage* msg =	new	BMessage(BT_MSG_REMOVE_DEVICE);

	msg->AddInt32("hci_id", fHCIDelegate->Id());

	TRACE_BT("LocalDeviceImpl: Unregistering %" B_PRId32 "\n",
		fHCIDelegate->Id());

	be_app_messenger.SendMessage(msg);
}


void
LocalDeviceImpl::SaveRemoteDevices()
{
	BMessage devices;
	{
		BAutolock locker(fRemoteDevicesLock);
		for (int32 i = 0; i < fRemoteDevicesList.CountItems(); i++) {
			ServerRemoteDevice* rd = fRemoteDevicesList.ItemAt(i);
			BMessage device;
			bdaddr_t bdaddr = rd->bdaddr;
			linkkey_t link_key = rd->link_key;
			device.AddData("bdaddr", B_ANY_TYPE, &bdaddr, sizeof(bdaddr_t));
			device.AddString("name", rd->friendly_name);
			device.AddUInt16("clock_offset", rd->clock_offset);
			device.AddUInt8("pscan_rep_mode", rd->pscan_rep_mode);
			device.AddData("class_of_device", B_RAW_TYPE, rd->classOfDevice,
				sizeof(rd->classOfDevice));
			device.AddData("link key", B_ANY_TYPE, &link_key,
				sizeof(linkkey_t));
			device.AddUInt8("link type", rd->link_type);
			// of an LE device only, like the messages that carry it: without
			// it a reloaded LE device would be paged classic
			if (rd->address_type != kNoAddressType)
				device.AddUInt8("address_type", rd->address_type);

			devices.AddMessage("remote", &device);
		}
	}

	// written aside and then put in place: the keys survive a crash in the
	// middle
	BPath path;
	if (find_directory(B_USER_SETTINGS_DIRECTORY, &path) == B_OK) {
		path.Append("Bluetooth_paired_devices");
		BString temporary(path.Path());
		temporary << ".new";
		BFile file(temporary.String(),
			B_WRITE_ONLY | B_CREATE_FILE | B_ERASE_FILE);
		if (file.InitCheck() == B_OK && devices.Flatten(&file) == B_OK
			&& file.Sync() == B_OK) {
			BEntry entry(temporary.String());
			entry.Rename(path.Leaf(), true);
		}
	}
}


void
LocalDeviceImpl::LoadRemoteDevices()
{
	BPath path;
	BMessage devices;
	if (find_directory(B_USER_SETTINGS_DIRECTORY, &path) == B_OK) {
		path.Append("Bluetooth_paired_devices");
		BFile file(path.Path(), B_READ_ONLY);
		if (file.InitCheck()==B_OK)
			devices.Unflatten(&file);
	}

	BMessage device;
	for (int32 i = 0; devices.FindMessage("remote", i, &device) == B_OK; i++) {
		ssize_t size;
		bdaddr_t* bdaddr;
		if (device.FindData("bdaddr", B_ANY_TYPE, (const void**)&bdaddr, &size)
				!= B_OK || RemoteDeviceByAddr(*bdaddr) != NULL) {
			// older files can list a device more than once
			continue;
		}
		ServerRemoteDevice* rd = new ServerRemoteDevice();
		rd->bdaddr = *bdaddr;
		device.FindString("name", &rd->friendly_name);
		device.FindUInt16("clock_offset", &rd->clock_offset);
		device.FindUInt8("pscan_rep_mode", &rd->pscan_rep_mode);
		const void* data;
		if (device.FindData("class_of_device", B_RAW_TYPE, &data, &size) == B_OK
			&& size == sizeof(rd->classOfDevice)) {
			memcpy(rd->classOfDevice, data, sizeof(rd->classOfDevice));
		}
		// FindData() gives a pointer to the key, not the key
		rd->link_key = LinkKeyUtils::NullKey();
		if (device.FindData("link key", B_ANY_TYPE, &data, &size) == B_OK
			&& size == sizeof(linkkey_t)) {
			memcpy(&rd->link_key, data, sizeof(linkkey_t));
		}
		device.FindUInt8("link type", &rd->link_type);
		// older files carry no address type; FindUInt8() zeroes its result
		// when the field is absent, and 0 means "public"
		if (device.FindUInt8("address_type", &rd->address_type) != B_OK)
			rd->address_type = kNoAddressType;
		rd->conn_state = RemoteDevice::DISCONNECTED;

		BAutolock locker(fRemoteDevicesLock);
		fRemoteDevicesList.AddItem(rd);
	}
}


ServerRemoteDevice*
LocalDeviceImpl::RemoteDeviceByAddr(bdaddr_t bdaddr)
{
	BAutolock locker(fRemoteDevicesLock);
	for (int32 i = 0; i < fRemoteDevicesList.CountItems(); i++) {
		ServerRemoteDevice* rd = fRemoteDevicesList.ItemAt(i);
		if (bdaddrUtils::Compare(rd->bdaddr, bdaddr))
			return rd;
	}
	return NULL;
}


ServerRemoteDevice*
LocalDeviceImpl::RemoteDeviceByHandle(uint16 handle)
{
	BAutolock locker(fRemoteDevicesLock);
	for (int32 i = 0; i < fRemoteDevicesList.CountItems(); i++) {
		ServerRemoteDevice* rd = fRemoteDevicesList.ItemAt(i);
		// the controller hands the handle of a closed link to the next one
		if (rd->conn_state == RemoteDevice::CONNECTED && rd->handle == handle)
			return rd;
	}
	return NULL;
}


/*!	The handle of the open Low Energy link to \a peer, or B_ERROR when
	there is none (closed, classic, or never seen).
*/
status_t
LocalDeviceImpl::LEConnectionOf(const bdaddr_t& peer, uint16& _handle)
{
	BAutolock locker(fRemoteDevicesLock);
	ServerRemoteDevice* rd = RemoteDeviceByAddr(peer);
	if (rd == NULL || !rd->is_le
		|| rd->conn_state != RemoteDevice::CONNECTED)
		return B_ERROR;

	_handle = rd->handle;
	return B_OK;
}


void
LocalDeviceImpl::AddRemoteDevice(ServerRemoteDevice* rd)
{
	BAutolock locker(fRemoteDevicesLock);
	// a device that connects again is in the list already
	if (!fRemoteDevicesList.HasItem(rd))
		fRemoteDevicesList.AddItem(rd);
}


void
LocalDeviceImpl::RemoveRemoteDevice(ServerRemoteDevice* rd)
{
	{
		BAutolock locker(fRemoteDevicesLock);
		while (fRemoteDevicesList.RemoveItem(rd))
			;
	}
	SaveRemoteDevices();
}


RemoteDevicesList*
LocalDeviceImpl::GetRemoteDevicesList()
{
	return &fRemoteDevicesList;
}


/*!	A link to \a rd is up, with \a handle for its packets.
	The connection state of a remote device changes only here and in
	_LinkDown(): DISCONNECTED -> CONNECTING (we or the device asked) ->
	CONNECTED -> DISCONNECTED. Its handle is valid only while it is CONNECTED.
*/
void
LocalDeviceImpl::_LinkUp(ServerRemoteDevice* rd, uint16 handle)
{
	rd->handle = handle;
	rd->conn_state = RemoteDevice::CONNECTED;
	Notifications::Connected(rd);
}


/*!	The link to \a rd is gone, or it never came up. The watchers and the user
	hear about it only when it had been up.
*/
void
LocalDeviceImpl::_LinkDown(ServerRemoteDevice* rd)
{
	bool wasConnected = rd->conn_state == RemoteDevice::CONNECTED;

	rd->conn_state = RemoteDevice::DISCONNECTED;
	rd->handle = kInvalidHandle;
	rd->encryption_enabled = 0;
	rd->is_le = false;
	rd->outgoing = false;

	if (!wasConnected)
		return;

	Notifications::Disconnected(rd);

	BMessage notice(BT_MSG_DISCONN_COMPLETED);
	notice.AddUInt8("status", BT_OK);
	notice.AddData("bdaddr", B_ANY_TYPE, &rd->bdaddr, sizeof(bdaddr_t));
	((BluetoothServer*)be_app)->NotifyWatchers(&notice);
}


/*!	Closes every link, so that the devices know at once that we are going
	away instead of finding out after their supervision timeout.
*/
void
LocalDeviceImpl::DisconnectAll()
{
	for (int32 i = 0; i < fRemoteDevicesList.CountItems(); i++) {
		ServerRemoteDevice* rd = fRemoteDevicesList.ItemAt(i);
		if (rd->conn_state != RemoteDevice::CONNECTED)
			continue;

		BluetoothCommand<typed_command(hci_disconnect)> command(
			OGF_LINK_CONTROL, OCF_DISCONNECT);
		command->handle = rd->handle;
		command->reason = BT_REMOTE_POWER_OFF;
		fHCIDelegate->IssueCommand(command.Data(), command.Size());
	}
}


bool
LocalDeviceImpl::HasLinks()
{
	for (int32 i = 0; i < fRemoteDevicesList.CountItems(); i++) {
		if (fRemoteDevicesList.ItemAt(i)->conn_state == RemoteDevice::CONNECTED)
			return true;
	}
	return false;
}


#if 0
#pragma mark - Event handling methods -
#endif

template<typename T, typename Header>
inline T*
JumpEventHeader(Header* event)
{
	return (T*)(event + 1);
}


void
LocalDeviceImpl::HandleUnexpectedEvent(struct hci_event_header* event)
{
	// Events here might have not been initated by us
	// TODO: ML mark as handled pass a reply by parameter and reply in common
	switch (event->ecode) {
		case HCI_EVENT_HARDWARE_ERROR:
			HardwareError(
				JumpEventHeader<struct hci_ev_hardware_error>(event));
			break;

		case HCI_EVENT_CONN_REQUEST:
			ConnectionRequest(
				JumpEventHeader<struct hci_ev_conn_request>(event), NULL);
			break;

		case HCI_EVENT_NUM_COMP_PKTS:
			NumberOfCompletedPackets(
				JumpEventHeader<struct hci_ev_num_comp_pkts>(event));
			break;

		case HCI_EVENT_DISCONNECTION_COMPLETE:
			DisconnectionComplete(
				JumpEventHeader<struct hci_ev_disconnection_complete_reply>(event));
			break;

		case HCI_EVENT_CONN_COMPLETE:
			ConnectionComplete(JumpEventHeader<struct hci_ev_conn_complete>(event));
			break;

		case HCI_EVENT_ENCRYPT_CHANGE:
			EncryptChange(JumpEventHeader<struct hci_ev_encrypt_change>(event));
			break;

		// The controller asks for these whenever a device pairs or
		// authenticates, also when it is the device that started it: they
		// need an answer, or the device gives up and drops the link, also
		// when no request of ours is waiting for them.
		case HCI_EVENT_LINK_KEY_REQ:
			LinkKeyRequested(
				JumpEventHeader<struct hci_ev_link_key_req>(event), NULL);
			break;

		case HCI_EVENT_LINK_KEY_NOTIFY:
			LinkKeyNotify(
				JumpEventHeader<struct hci_ev_link_key_notify>(event), NULL);
			break;

		case HCI_EVENT_PIN_CODE_REQ:
			PinCodeRequest(
				JumpEventHeader<struct hci_ev_pin_code_req>(event), NULL);
			break;

		case HCI_EVENT_IO_CAPABILITY_REQUEST:
			IOCapabilityRequest(
				JumpEventHeader<struct hci_ev_io_capability_request>(event),
				NULL);
			break;

		case HCI_EVENT_IO_CAPABILITY_RESPONSE:
			IOCapabilityResponse(
				JumpEventHeader<struct hci_ev_io_capability_response>(event),
				NULL);
			break;

		case HCI_EVENT_USER_CONFIRMATION_REQUEST:
			UserConfirmationRequest(
				JumpEventHeader<struct hci_ev_user_confirmation_request>(event),
				NULL);
			break;

		case HCI_EVENT_SIMPLE_PAIRING_COMPLETE:
			SimplePairingComplete(
				JumpEventHeader<struct hci_ev_simple_pairing_complete>(event),
				NULL);
			break;

		case HCI_EVENT_AUTH_COMPLETE:
			AuthComplete(JumpEventHeader<struct hci_ev_auth_complete>(event),
				NULL);
			break;

		case HCI_EVENT_USER_PASSKEY_REQUEST:
			PairingDataRequest(event->ecode,
				JumpEventHeader<struct hci_ev_user_passkey_request>(event)->bdaddr,
				NULL);
			break;

		case HCI_EVENT_OOB_DATA_REQUEST:
			PairingDataRequest(event->ecode,
				JumpEventHeader<struct hci_ev_oob_data_request>(event)->bdaddr,
				NULL);
			break;

		default:
			TRACE_BT("Couldn't handle the unexpected event with code: %x", event->ecode);
			break;
	}
}


void
LocalDeviceImpl::HandleExpectedRequest(struct hci_event_header* event,
	BMessage* request)
{
	// we are waiting for a reply
	switch (event->ecode) {
		case HCI_EVENT_INQUIRY_COMPLETE:
			InquiryComplete(JumpEventHeader<uint8>(event), request);
			break;

		case HCI_EVENT_INQUIRY_RESULT:
			InquiryResult(JumpEventHeader<uint8>(event), event->elen, request);
			break;

		case HCI_EVENT_AUTH_COMPLETE:
			AuthComplete(JumpEventHeader<struct hci_ev_auth_complete>(event), request);
			break;

		case HCI_EVENT_REMOTE_NAME_REQUEST_COMPLETE:
			RemoteNameRequestComplete(
				JumpEventHeader
					<struct hci_ev_remote_name_request_complete_reply>
				(event), request);
			break;

		case HCI_EVENT_CHANGE_CONN_LINK_KEY_COMPLETE:
			break;

		case HCI_EVENT_MASTER_LINK_KEY_COMPL:
			break;

		case HCI_EVENT_RMT_FEATURES:
			break;

		case HCI_EVENT_RMT_VERSION:
			break;

		case HCI_EVENT_QOS_SETUP_COMPLETE:
			break;

		case HCI_EVENT_FLUSH_OCCUR:
			break;

		case HCI_EVENT_ROLE_CHANGE:
			RoleChange(
				JumpEventHeader<struct hci_ev_role_change>(event), request);
			break;

		case HCI_EVENT_MODE_CHANGE:
			break;

		case HCI_EVENT_RETURN_LINK_KEYS:
			ReturnLinkKeys(
				JumpEventHeader<struct hci_ev_return_link_keys>(event));
			break;

		case HCI_EVENT_LINK_KEY_REQ:
			LinkKeyRequested(
				JumpEventHeader<struct hci_ev_link_key_req>(event), request);
			break;

		case HCI_EVENT_LINK_KEY_NOTIFY:
			LinkKeyNotify(
				JumpEventHeader<struct hci_ev_link_key_notify>(event), request);
			break;

		case HCI_EVENT_LOOPBACK_COMMAND:
			break;

		case HCI_EVENT_DATA_BUFFER_OVERFLOW:
			break;

		case HCI_EVENT_MAX_SLOT_CHANGE:
			MaxSlotChange(JumpEventHeader<struct hci_ev_max_slot_change>(event),
			request);
			break;

		case HCI_EVENT_READ_CLOCK_OFFSET_COMPL:
			break;

		case HCI_EVENT_CON_PKT_TYPE_CHANGED:
			break;

		case HCI_EVENT_QOS_VIOLATION:
			break;

		case HCI_EVENT_PAGE_SCAN_REP_MODE_CHANGE:
			PageScanRepetitionModeChange(
				JumpEventHeader<struct hci_ev_page_scan_rep_mode_change>(event),
				request);
			break;

		case HCI_EVENT_FLOW_SPECIFICATION:
			break;

		case HCI_EVENT_INQUIRY_RESULT_WITH_RSSI:
			InquiryResultWithRSSI(JumpEventHeader<uint8>(event), event->elen,
				request);
			break;
		case HCI_EVENT_EXTENDED_INQUIRY_RESULT:
			ExtendedInquiryResult(JumpEventHeader<uint8>(event), event->elen,
				request);
			break;

		case HCI_EVENT_REMOTE_EXTENDED_FEATURES:
			break;

		case HCI_EVENT_SYNCHRONOUS_CONNECTION_COMPLETED:
			break;

		case HCI_EVENT_SYNCHRONOUS_CONNECTION_CHANGED:
			break;

		case HCI_EVENT_IO_CAPABILITY_REQUEST:
			IOCapabilityRequest(JumpEventHeader<struct hci_ev_io_capability_request>(event),
				request);
			break;

		case HCI_EVENT_IO_CAPABILITY_RESPONSE:
			IOCapabilityResponse(JumpEventHeader<struct hci_ev_io_capability_response>(event),
				request);
			break;

		case HCI_EVENT_USER_CONFIRMATION_REQUEST:
			UserConfirmationRequest(JumpEventHeader<struct hci_ev_user_confirmation_request>(event),
				request);
			break;

		case HCI_EVENT_SIMPLE_PAIRING_COMPLETE:
			SimplePairingComplete(JumpEventHeader<struct hci_ev_simple_pairing_complete>(event),
				request);
			break;

		case HCI_EVENT_PIN_CODE_REQ:
			PinCodeRequest(JumpEventHeader<struct hci_ev_pin_code_req>(event), NULL);
			break;

		case HCI_EVENT_USER_PASSKEY_REQUEST:
			PairingDataRequest(event->ecode,
				JumpEventHeader<struct hci_ev_user_passkey_request>(event)->bdaddr,
				request);
			break;

		case HCI_EVENT_OOB_DATA_REQUEST:
			PairingDataRequest(event->ecode,
				JumpEventHeader<struct hci_ev_oob_data_request>(event)->bdaddr,
				request);
			break;
	}
}


void
LocalDeviceImpl::HandleEvent(struct hci_event_header* event)
{
/*
	printf("### Incoming event: len = %d\n", event->elen);
	for (int16 index = 0; index < event->elen + 2; index++) {
		printf("%x:", ((uint8*)event)[index]);
	}
	printf("### \n");
*/
	BMessage* request = NULL;
	int32 eventIndexLocation;

	// Some links report a change of the slots used in every few packets:
	// nothing to do about it, but do not flood the log
	if (event->ecode == HCI_EVENT_MAX_SLOT_CHANGE)
		return;

	// Check if it is a requested one
	switch (event->ecode) {
		case HCI_EVENT_CMD_COMPLETE:
		{
			struct hci_ev_cmd_complete* commandComplete
				= JumpEventHeader<struct hci_ev_cmd_complete>(event);

			TRACE_BT("LocalDeviceImpl: Incoming CommandComplete(%d) for %s\n", commandComplete->ncmd,
				BluetoothCommandOpcode(commandComplete->opcode));

			if (commandComplete->opcode
					== PACK_OPCODE(OGF_CONTROL_BASEBAND, OCF_RESET)
				&& atomic_test_and_set(&fResetPending, 0, 1) == 1) {
				FailPendingRequests();
				BMessage done(kMsgResetComplete);
				done.AddInt32("hci_id", GetID());
				be_app_messenger.SendMessage(&done);
			}

			// The watch scan is fire and forget (no petition): a controller
			// that refuses the Scan Enable (say, while it initiates a
			// connection) must not leave the watch believing it listens.
			if (commandComplete->opcode
					== PACK_OPCODE(OGF_LE_CONTROLLER, OCF_LE_SET_SCAN_ENABLE)
				&& event->elen >= sizeof(struct hci_ev_cmd_complete) + 1
				&& *(uint8*)(commandComplete + 1) != BT_OK
				&& fReconnectWatch == kWatchArmed) {
				TRACE_BT("LocalDeviceImpl: the watch scan was refused "
					"(%#x)\n", *(uint8*)(commandComplete + 1));
				fLEScanActive = false;
				fReconnectWatch = kWatchPaused;
					// re-armed on the next change of its inputs
			}

			request = FindPetition(event->ecode, commandComplete->opcode,
				&eventIndexLocation);

			if (request != NULL)
				CommandComplete(commandComplete, request, eventIndexLocation);

			break;
		}
		case HCI_EVENT_CMD_STATUS:
		{
			struct hci_ev_cmd_status* commandStatus
				= JumpEventHeader<struct hci_ev_cmd_status>(event);

			TRACE_BT("LocalDeviceImpl: Incoming CommandStatus(%d)(%s) for %s\n", commandStatus->ncmd,
				BluetoothError(commandStatus->status),
				BluetoothCommandOpcode(commandStatus->opcode));

			request = FindPetition(event->ecode, commandStatus->opcode,
				&eventIndexLocation);
			if (request != NULL) {
				CommandStatus(commandStatus, request, eventIndexLocation);
				break;
			}

			// A controller that will not run a command at all refuses it
			// here, and then says nothing further about it - there will be
			// no Command Complete. Whoever asked for one is waiting for an
			// answer that is never coming, so hand them the refusal and let
			// the request go. Not every controller implements every command,
			// and one that does not should not be able to wedge its caller.
			if (commandStatus->status != BT_OK) {
				request = FindPetition(HCI_EVENT_CMD_COMPLETE,
					commandStatus->opcode, &eventIndexLocation);

				if (request != NULL) {
					TRACE_BT("LocalDeviceImpl: %s refused, failing the"
						" request waiting on it\n",
						BluetoothCommandOpcode(commandStatus->opcode));

					BMessage refusal;
					refusal.AddUInt8("status", commandStatus->status);
					request->SendReply(&refusal);

					// answered: the request is not used any more, as after
					// a Command Complete
					ClearWantedEvent(request);
				}
			}

			break;
		}
		case HCI_EVENT_LE_META:
		{
			// Every LE Meta event comes with the same event code: the
			// subevent code picks the handler. Advertising reports answer
			// the petition of the running inquiry, so an LE device turns
			// up in the same search as the classic ones; without an
			// inquiry they are dropped.
			LEMetaEvent(event, FindPetition(HCI_EVENT_INQUIRY_RESULT));
			return;
		}

		default:
			TRACE_BT("LocalDeviceImpl: Incoming %s event\n", BluetoothEvent(event->ecode));

			request = FindPetition(event->ecode);
			if (request != NULL)
				HandleExpectedRequest(event, request);

			break;
	}

	if (request == NULL) {
		TRACE_BT("LocalDeviceImpl: Event %s could not be understood or delivered\n",
			BluetoothEvent(event->ecode));
		HandleUnexpectedEvent(event);
	}
}


#if 0
#pragma mark -
#endif


void
LocalDeviceImpl::CommandComplete(struct hci_ev_cmd_complete* event,
	BMessage* request, int32 index)
{
	int16 opcodeExpected;
	BMessage reply;
	status_t status;

	// Handle command complete information
	request->FindInt16("opcodeExpected", index, &opcodeExpected);

	if (request->IsSourceWaiting() == false) {
		TRACE_BT("LocalDeviceImpl: Nobody waiting for the event\n");
	}

	switch ((uint16)opcodeExpected) {

		case PACK_OPCODE(OGF_INFORMATIONAL_PARAM, OCF_READ_LOCAL_VERSION):
		{
			struct hci_rp_read_loc_version* version
				= JumpEventHeader<struct hci_rp_read_loc_version,
				struct hci_ev_cmd_complete>(event);


			if (version->status == BT_OK) {

				if (!IsPropertyAvailable("hci_version"))
					fProperties->AddInt8("hci_version", version->hci_version);

				if (!IsPropertyAvailable("hci_revision")) {
					fProperties->AddInt16("hci_revision",
						version->hci_revision);
				}

				if (!IsPropertyAvailable("lmp_version"))
					fProperties->AddInt8("lmp_version", version->lmp_version);

				if (!IsPropertyAvailable("lmp_subversion")) {
					fProperties->AddInt16("lmp_subversion",
						version->lmp_subversion);
				}

				if (!IsPropertyAvailable("manufacturer")) {
					fProperties->AddInt16("manufacturer",
						version->manufacturer);
				}
			}

			TRACE_BT("LocalDeviceImpl: Reply for Local Version %x\n", version->status);

			reply.AddUInt8("status", version->status);
			status = request->SendReply(&reply);
			//printf("Sending reply... %ld\n", status);
			// debug reply.PrintToStream();

			// This request is not gonna be used anymore
			ClearWantedEvent(request);
			break;
		}

		case  PACK_OPCODE(OGF_CONTROL_BASEBAND, OCF_READ_PG_TIMEOUT):
		{
			struct hci_rp_read_page_timeout* pageTimeout
				= JumpEventHeader<struct hci_rp_read_page_timeout,
				struct hci_ev_cmd_complete>(event);

			if (pageTimeout->status == BT_OK) {
				fProperties->AddInt16("page_timeout",
					pageTimeout->page_timeout);

				TRACE_BT("LocalDeviceImpl: Page Timeout=%x\n", pageTimeout->page_timeout);
			}

			reply.AddUInt8("status", pageTimeout->status);
			reply.AddInt32("result", pageTimeout->page_timeout);
			status = request->SendReply(&reply);
			//printf("Sending reply... %ld\n", status);
			// debug reply.PrintToStream();

			// This request is not gonna be used anymore
			ClearWantedEvent(request);
			break;
		}

		case PACK_OPCODE(OGF_INFORMATIONAL_PARAM, OCF_READ_LOCAL_FEATURES):
		{
			struct hci_rp_read_loc_features* features
				= JumpEventHeader<struct hci_rp_read_loc_features,
				struct hci_ev_cmd_complete>(event);

			if (features->status == BT_OK) {

				if (!IsPropertyAvailable("features")) {
					fProperties->AddData("features", B_ANY_TYPE,
						&features->features, 8);

					uint16 packetType = HCI_DM1 | HCI_DH1 | HCI_HV1;

					bool roleSwitch
						= (features->features[0] & LMP_RSWITCH) != 0;
					bool encryptCapable
						= (features->features[0] & LMP_ENCRYPT) != 0;

					if (features->features[0] & LMP_3SLOT)
						packetType |= (HCI_DM3 | HCI_DH3);

					if (features->features[0] & LMP_5SLOT)
						packetType |= (HCI_DM5 | HCI_DH5);

					if (features->features[1] & LMP_HV2)
						packetType |= (HCI_HV2);

					if (features->features[1] & LMP_HV3)
						packetType |= (HCI_HV3);

					fProperties->AddInt16("packet_type", packetType);
					fProperties->AddBool("role_switch_capable", roleSwitch);
					fProperties->AddBool("encrypt_capable", encryptCapable);

					TRACE_BT("LocalDeviceImpl: Packet type %x role switch %d encrypt %d\n",
						packetType, roleSwitch, encryptCapable);
				}

			}

			TRACE_BT("LocalDeviceImpl: Reply for Local Features %x\n", features->status);

			reply.AddUInt8("status", features->status);
			status = request->SendReply(&reply);
			//printf("Sending reply... %ld\n", status);
			// debug reply.PrintToStream();

			// This request is not gonna be used anymore
			ClearWantedEvent(request);
			break;
		}

		case PACK_OPCODE(OGF_INFORMATIONAL_PARAM, OCF_READ_BUFFER_SIZE):
		{
			struct hci_rp_read_buffer_size* buffer
				= JumpEventHeader<struct hci_rp_read_buffer_size,
				struct hci_ev_cmd_complete>(event);

			if (buffer->status == BT_OK) {

				if (!IsPropertyAvailable("acl_mtu"))
					fProperties->AddInt16("acl_mtu", buffer->acl_mtu);

				if (!IsPropertyAvailable("sco_mtu"))
					fProperties->AddInt8("sco_mtu", buffer->sco_mtu);

				if (!IsPropertyAvailable("acl_max_pkt"))
					fProperties->AddInt16("acl_max_pkt", buffer->acl_max_pkt);

				if (!IsPropertyAvailable("sco_max_pkt"))
					fProperties->AddInt16("sco_max_pkt", buffer->sco_max_pkt);

			}

			TRACE_BT("LocalDeviceImpl: Reply for Read Buffer Size %x\n", buffer->status);


			reply.AddUInt8("status", buffer->status);
			status = request->SendReply(&reply);
			//printf("Sending reply... %ld\n", status);
			// debug reply.PrintToStream();

			// This request is not gonna be used anymore
			ClearWantedEvent(request);
			break;
		}

		case PACK_OPCODE(OGF_INFORMATIONAL_PARAM, OCF_READ_LOCAL_SUPPORTED_COMMANDS):
		{
			struct hci_rp_read_loc_supported_cmd* supported_commands
				= JumpEventHeader<struct hci_rp_read_loc_supported_cmd,
				struct hci_ev_cmd_complete>(event);

			if (supported_commands->status == BT_OK) {

				if (!IsPropertyAvailable("supported_commands"))
					fProperties->AddData("supported_commands", B_ANY_TYPE,
						&supported_commands->supported_commands, 64);

			}

			TRACE_BT("LocalDeviceImpl: Reply for Supported Commands %x\n",
				supported_commands->status);

			reply.AddUInt8("status", supported_commands->status);
			status = request->SendReply(&reply);
			// printf("Sending reply... %d\n", status);
			// debug reply.PrintToStream();

			// This request is not gonna be used anymore
			ClearWantedEvent(request);
			break;
		}

		case PACK_OPCODE(OGF_INFORMATIONAL_PARAM, OCF_READ_BD_ADDR):
		{
			struct hci_rp_read_bd_addr* readbdaddr
				= JumpEventHeader<struct hci_rp_read_bd_addr,
				struct hci_ev_cmd_complete>(event);

			if (readbdaddr->status == BT_OK) {
				reply.AddData("bdaddr", B_ANY_TYPE, &readbdaddr->bdaddr,
					sizeof(bdaddr_t));

				// the address the bonds belong to is known now: take their
				// store and make the LE pairing that fills it (once; the
				// server reads the address of a controller only while
				// setting up). The registry hands out the store already
				// serving the address when the same controller came back
				// on the bus before its old node was gone.
				if (fSmpPairing == NULL) {
					BPath path;
					if (find_directory(B_USER_SETTINGS_DIRECTORY, &path)
							== B_OK
						&& path.Append("bluetooth") == B_OK) {
						create_directory(path.Path(), 0700);
						fBondStore = BondStore::Acquire(path,
							readbdaddr->bdaddr);
						if (fBondStore != NULL) {
							fSmpPairing = new(std::nothrow) SmpPairing(
								fBondStore, this, readbdaddr->bdaddr,
								HCI_LE_ADDR_TYPE_PUBLIC);
						}
					}
				}
			}

			TRACE_BT("LocalDeviceImpl: Read bdaddr status = %x\n", readbdaddr->status);

			reply.AddUInt8("status", readbdaddr->status);
			status = request->SendReply(&reply);
			//printf("Sending reply... %ld\n", status);
			// debug reply.PrintToStream();

			// This request is not gonna be used anymore
			ClearWantedEvent(request);
			break;
		}

		case PACK_OPCODE(OGF_CONTROL_BASEBAND, OCF_READ_CLASS_OF_DEV):
		{
			struct hci_read_dev_class_reply* classDev
				= JumpEventHeader<struct hci_read_dev_class_reply,
				struct hci_ev_cmd_complete>(event);

			if (classDev->status == BT_OK) {
				reply.AddData("devclass", B_ANY_TYPE, &classDev->dev_class,
					sizeof(classDev->dev_class));
			}

			TRACE_BT("LocalDeviceImpl: Read DeviceClass status = %x DeviceClass = [%x][%x][%x]\n",
				classDev->status, classDev->dev_class[0],
				classDev->dev_class[1], classDev->dev_class[2]);


			reply.AddUInt8("status", classDev->status);
			status = request->SendReply(&reply);
			//printf("Sending reply... %ld\n", status);
			// debug reply.PrintToStream();

			// This request is not gonna be used anymore
			ClearWantedEvent(request);
			break;
		}

		case PACK_OPCODE(OGF_CONTROL_BASEBAND, OCF_READ_LOCAL_NAME):
		{
			struct hci_rp_read_local_name* readLocalName
				= JumpEventHeader<struct hci_rp_read_local_name,
				struct hci_ev_cmd_complete>(event);


			if (readLocalName->status == BT_OK) {
				reply.AddString("friendlyname",
					(const char*)readLocalName->local_name);
			}

			TRACE_BT("LocalDeviceImpl: Friendly name status %x\n", readLocalName->status);

			reply.AddUInt8("status", readLocalName->status);
			status = request->SendReply(&reply);
			//printf("Sending reply... %ld\n", status);
			// debug reply.PrintToStream();

			// This request is not gonna be used anymore
			ClearWantedEvent(request);
			break;
		}

		case PACK_OPCODE(OGF_LINK_CONTROL, OCF_PIN_CODE_REPLY):
		{
			uint8* statusReply = (uint8*)(event + 1);

			// TODO: This reply has to match the BDADDR of the outgoing message
			TRACE_BT("LocalDeviceImpl: pincode accept status %x\n", *statusReply);

			reply.AddUInt8("status", *statusReply);
			status = request->SendReply(&reply);
			//printf("Sending reply... %ld\n", status);
			// debug reply.PrintToStream();

			// This request is not gonna be used anymore
			//ClearWantedEvent(request, HCI_EVENT_CMD_COMPLETE, opcodeExpected);
			ClearWantedEvent(request);
			break;
		}

		case PACK_OPCODE(OGF_LINK_CONTROL, OCF_PIN_CODE_NEG_REPLY):
		{
			uint8* statusReply = (uint8*)(event + 1);

			// TODO: This reply might match the BDADDR of the outgoing message
			// => FindPetition should be expanded....
			TRACE_BT("LocalDeviceImpl: pincode reject status %x\n", *statusReply);

			reply.AddUInt8("status", *statusReply);
			status = request->SendReply(&reply);
			//printf("Sending reply... %ld\n", status);
			// debug reply.PrintToStream();

			// This request is not gonna be used anymore
			ClearWantedEvent(request, HCI_EVENT_CMD_COMPLETE, opcodeExpected);
			break;
		}

		case PACK_OPCODE(OGF_CONTROL_BASEBAND, OCF_READ_STORED_LINK_KEY):
		{
			struct hci_read_stored_link_key_reply* linkKeyRetrieval
				= JumpEventHeader<struct hci_read_stored_link_key_reply,
				struct hci_ev_cmd_complete>(event);

			TRACE_BT("LocalDeviceImpl: Status %s MaxKeys=%d, KeysRead=%d\n",
				BluetoothError(linkKeyRetrieval->status),
				linkKeyRetrieval->max_num_keys,
				linkKeyRetrieval->num_keys_read);

			reply.AddUInt8("status", linkKeyRetrieval->status);
			status = request->SendReply(&reply);
			//printf("Sending reply... %ld\n", status);
			// debug reply.PrintToStream();

			ClearWantedEvent(request);
			break;
		}

		case PACK_OPCODE(OGF_LINK_CONTROL, OCF_LINK_KEY_NEG_REPLY):
		case PACK_OPCODE(OGF_LINK_CONTROL, OCF_LINK_KEY_REPLY):
		{
			struct hci_cp_link_key_reply_reply* linkKeyReply
				= JumpEventHeader<struct hci_cp_link_key_reply_reply,
				struct hci_ev_cmd_complete>(event);

			TRACE_BT("LocalDeviceImpl: Status %s addresss=%s\n", BluetoothError(linkKeyReply->status),
				bdaddrUtils::ToString(linkKeyReply->bdaddr).String());

			ClearWantedEvent(request, HCI_EVENT_CMD_COMPLETE, opcodeExpected);
			break;
		}

		case  PACK_OPCODE(OGF_CONTROL_BASEBAND, OCF_READ_SCAN_ENABLE):
		{
			struct hci_read_scan_enable* scanEnable
				= JumpEventHeader<struct hci_read_scan_enable,
				struct hci_ev_cmd_complete>(event);

			if (scanEnable->status == BT_OK) {
				fProperties->AddInt8("scan_enable", scanEnable->enable);

				TRACE_BT("LocalDeviceImpl: enable = %x\n", scanEnable->enable);
			}

			reply.AddUInt8("status", scanEnable->status);
			reply.AddInt8("scan_enable", scanEnable->enable);
			status = request->SendReply(&reply);
			printf("Sending reply. scan_enable = %d\n", scanEnable->enable);
			// debug reply.PrintToStream();

			// This request is not gonna be used anymore
			ClearWantedEvent(request);
			break;
		}

		// without clearing all events, no reply
		case PACK_OPCODE(OGF_LINK_CONTROL, OCF_IO_CAPABILITY_REQUEST_REPLY):
		case PACK_OPCODE(OGF_LINK_CONTROL, OCF_USER_CONFIRM_REPLY):
		case PACK_OPCODE(OGF_LINK_CONTROL, OCF_USER_CONFIRM_NEG_REPLY):
		{
			TRACE_BT("LocalDeviceImpl: %s for %s status %x\n", __FUNCTION__,
				BluetoothCommandOpcode(opcodeExpected), *(uint8*)(event + 1));
			ClearWantedEvent(request, HCI_EVENT_CMD_COMPLETE, opcodeExpected);
			break;
		}

		case PACK_OPCODE(OGF_LINK_CONTROL, OCF_INQUIRY_CANCEL):
		{
			reply.AddUInt8("status", *(uint8*)(event + 1));

			TRACE_BT("LocalDeviceImpl: %s for %s status %x\n", __FUNCTION__,
				BluetoothCommandOpcode(opcodeExpected), *(uint8*)(event + 1));

			status = request->SendReply(&reply);
			printf("%s: Sending reply write...\n", __func__);
			if (status < B_OK)
				printf("%s: Error sending reply write!\n", __func__);

			BMessage* inquiry_request = FindPetition(HCI_EVENT_INQUIRY_COMPLETE);
			if (inquiry_request != NULL)
				ClearWantedEvent(inquiry_request);

			ClearWantedEvent(request);
			break;
		}

		// place here all CC that just replies a uint8 status
		case PACK_OPCODE(OGF_LINK_CONTROL, OCF_SET_CONN_ENCRYPT):
		case PACK_OPCODE(OGF_LINK_CONTROL, OCF_CREATE_CONN_CANCEL):
		case PACK_OPCODE(OGF_LE_CONTROLLER, OCF_LE_CREATE_CONN_CANCEL):
		case PACK_OPCODE(OGF_LINK_CONTROL, OCF_USER_PASSKEY_NEG_REPLY):
		case PACK_OPCODE(OGF_LINK_CONTROL, OCF_REMOTE_OOB_DATA_NEG_REPLY):
		case PACK_OPCODE(OGF_CONTROL_BASEBAND, OCF_RESET):
		case PACK_OPCODE(OGF_CONTROL_BASEBAND, OCF_SET_EVENT_MASK):
		case PACK_OPCODE(OGF_CONTROL_BASEBAND, OCF_WRITE_SIMPLE_PAIRING_MODE):
		case PACK_OPCODE(OGF_CONTROL_BASEBAND, OCF_WRITE_SCAN_ENABLE):
		case PACK_OPCODE(OGF_CONTROL_BASEBAND, OCF_WRITE_CLASS_OF_DEV):
		case PACK_OPCODE(OGF_CONTROL_BASEBAND, OCF_WRITE_PG_TIMEOUT):
		case PACK_OPCODE(OGF_CONTROL_BASEBAND, OCF_WRITE_CA_TIMEOUT):
		case PACK_OPCODE(OGF_CONTROL_BASEBAND, OCF_WRITE_AUTH_ENABLE):
		case PACK_OPCODE(OGF_CONTROL_BASEBAND, OCF_WRITE_LOCAL_NAME):
		case PACK_OPCODE(OGF_VENDOR_CMD, OCF_WRITE_BCM2035_BDADDR):
		{
			reply.AddUInt8("status", *(uint8*)(event + 1));

			TRACE_BT("LocalDeviceImpl: %s for %s status %x\n", __FUNCTION__,
				BluetoothCommandOpcode(opcodeExpected), *(uint8*)(event + 1));

			status = request->SendReply(&reply);
			printf("%s: Sending reply write...\n", __func__);
			if (status < B_OK)
				printf("%s: Error sending reply write!\n", __func__);

			ClearWantedEvent(request);
			break;
		}

		default:
			TRACE_BT("LocalDeviceImpl: Command Complete not handled\n");
			break;
	}
}


void
LocalDeviceImpl::CommandStatus(struct hci_ev_cmd_status* event,
	BMessage* request, int32 index)
{
	int16 opcodeExpected;
	BMessage reply;

	// Handle command complete information
	request->FindInt16("opcodeExpected", index, &opcodeExpected);

	if (request->IsSourceWaiting() == false) {
		TRACE_BT("LocalDeviceImpl: Nobody waiting for the event\n");
	}

	switch (opcodeExpected) {

		case PACK_OPCODE(OGF_LINK_CONTROL, OCF_INQUIRY):
		{
			reply.what = BT_MSG_INQUIRY_STARTED;

			TRACE_BT("LocalDeviceImpl: Inquiry status %x\n", event->status);

			// a refused inquiry gets no Inquiry Complete: the LE scan
			// that rode along with it must not keep running
			if (event->status != BT_OK)
				_StopLEScan();

			reply.AddUInt8("status", event->status);
			request->SendReply(&reply);
			//printf("Sending reply... %ld\n", status);
			// debug reply.PrintToStream();

			ClearWantedEvent(request, HCI_EVENT_CMD_STATUS,
				PACK_OPCODE(OGF_LINK_CONTROL, OCF_INQUIRY));
		}
		break;

		case PACK_OPCODE(OGF_LINK_CONTROL, OCF_REMOTE_NAME_REQUEST):
		{
			TRACE_BT("LocalDeviceImpl: Command Status for remote friendly name %x\n",
				event->status);

			if (event->status != BT_OK) {
				reply.AddInt8("status", event->status);
				request->SendReply(&reply);
			}
			// printf("Sending reply... %ld\n", status);
			//  debug reply.PrintToStream();

			ClearWantedEvent(request, HCI_EVENT_CMD_STATUS, opcodeExpected);

		}
		break;
		case PACK_OPCODE(OGF_LINK_CONTROL, OCF_CREATE_CONN):
		{
			TRACE_BT("LocalDeviceImpl: Command Status for create connection %x\n", event->status);

			switch (event->status) {
				case BT_OK:
					ClearWantedEvent(request, HCI_EVENT_CMD_STATUS, opcodeExpected);
					break;

				case BT_ACL_CONNECTION_EXISTS:
					reply.what = BT_MSG_CONN_COMPLETED;
					reply.AddUInt8("status", BT_OK);
					request->SendReply(&reply);

					ClearWantedEvent(request);
					break;

				default:
				{
					// the controller refused to try: no connection complete
					// event will come
					const bdaddr_t* bdaddr;
					ssize_t size;
					if (request->FindData("bdaddr", B_ANY_TYPE,
							(const void**)&bdaddr, &size) == B_OK) {
						ServerRemoteDevice* rd = RemoteDeviceByAddr(*bdaddr);
						if (rd != NULL && rd->conn_state == RemoteDevice::CONNECTING)
							_LinkDown(rd);
					}

					reply.what = BT_MSG_CONN_FAILED;
					reply.AddUInt8("status", event->status);
					request->SendReply(&reply);

					ClearWantedEvent(request);
					break;
				}
			}
		}
		break;

		case PACK_OPCODE(OGF_LE_CONTROLLER, OCF_LE_CREATE_CONN):
		{
			TRACE_BT("LocalDeviceImpl: Command Status for LE create connection"
				" %x\n", event->status);

			if (event->status != BT_OK) {
				// the controller refused to try: no LE Connection Complete
				// will come
				fLEConnectPending = false;
				const bdaddr_t* bdaddr;
				ssize_t size;
				if (request->FindData("bdaddr", B_ANY_TYPE,
						(const void**)&bdaddr, &size) == B_OK) {
					ServerRemoteDevice* rd = RemoteDeviceByAddr(*bdaddr);
					if (rd != NULL
						&& rd->conn_state == RemoteDevice::CONNECTING)
						_LinkDown(rd);
					reply.AddData("bdaddr", B_ANY_TYPE, bdaddr,
						sizeof(bdaddr_t));
				}
				_UpdateReconnectWatch();

				reply.what = BT_MSG_CONN_FAILED;
				reply.AddUInt8("status", event->status);
				((BluetoothServer*)be_app)->NotifyWatchers(&reply);

				ClearWantedEvent(request);
				break;
			}

			// underway; the petition expects nothing else, the completion
			// is an LE Meta event matched by address
			ClearWantedEvent(request);
		}
		break;

		case PACK_OPCODE(OGF_LINK_CONTROL, OCF_DISCONNECT):
		{
			TRACE_BT("LocalDeviceImpl: Command Status for disconnect %x\n", event->status);

			ClearWantedEvent(request, HCI_EVENT_CMD_STATUS, opcodeExpected);
			if (event->status == BT_NO_CONNECTION) {
				reply.what = BT_MSG_DISCONN_COMPLETED;

				reply.AddUInt8("status", event->status);
				((BluetoothServer*)be_app)->NotifyWatchers(&reply);

				ClearWantedEvent(request);
			}
		}
		break;


		case PACK_OPCODE(OGF_LINK_CONTROL, OCF_ACCEPT_CONN_REQ):
		{
			TRACE_BT("LocalDeviceImpl: Command Status for accept connection request %x\n",
				event->status);
			ClearWantedEvent(request, HCI_EVENT_CMD_STATUS, opcodeExpected);
		}
		break;

		case PACK_OPCODE(OGF_LINK_CONTROL, OCF_REJECT_CONN_REQ):
		{
			TRACE_BT("LocalDeviceImpl: Command Status for reject connection request %x\n",
				event->status);
			ClearWantedEvent(request, HCI_EVENT_CMD_STATUS, opcodeExpected);
		} break;

		case PACK_OPCODE(OGF_LINK_CONTROL, OCF_AUTH_REQUESTED):
		{
			TRACE_BT("LocalDeviceImpl: Command Status for auth requested %x\n", event->status);
			ClearWantedEvent(request, HCI_EVENT_CMD_STATUS, opcodeExpected);
		} break;

		default:
			TRACE_BT("LocalDeviceImpl: Command Status not handled\n");
		break;
	}
}


void
LocalDeviceImpl::InquiryResult(uint8* numberOfResponses, size_t length,
	BMessage* request)
{
	uint8 count = *numberOfResponses;
	TRACE_BT("LocalDeviceImpl: %s #responses=%d\n", __FUNCTION__, count);
	if (count == 0 || request == NULL)
		return;

	// the count comes from the air: the responses must fit in the event
	if (length < 1 || count > (length - 1) / kInquiryResponseSize) {
		syslog(LOG_WARNING, "bluetooth_server: inquiry result with %d "
			"responses in %d bytes\n", count, (int)length);
		return;
	}

	uint8* base_ptr = numberOfResponses + 1;

	// get pointers ready for the arrays
	bdaddr_t* bdaddr_array = (bdaddr_t*)base_ptr;
	uint8* page_repetition_mode_array = (uint8*)(bdaddr_array + count);
	uint8* scan_period_mode_array = page_repetition_mode_array + count;
	uint8* scan_mode_array = scan_period_mode_array + count;
	uint8* dev_class_array = scan_mode_array + count;
	uint16* clock_offset_array = (uint16*)(dev_class_array + (count * 3));

	BMessage reply(BT_MSG_INQUIRY_DEVICE);
	reply.AddUInt8("count", count);

	for (uint8 i = 0; i < count; i++) {
		TRACE_BT("LocalDeviceImpl: page_rep=%d scan_period=%d, scan=%d clock=%d\n",
			page_repetition_mode_array[i], scan_period_mode_array[i], scan_mode_array[i],
			clock_offset_array[i]);

		reply.AddData("bdaddr", B_ANY_TYPE, &bdaddr_array[i], sizeof(bdaddr_t));
		reply.AddData("dev_class", B_ANY_TYPE, &dev_class_array[i * 3], 3);
		reply.AddUInt8("page_repetition_mode", page_repetition_mode_array[i]);
		reply.AddUInt8("scan_period_mode", scan_period_mode_array[i]);
		reply.AddUInt8("scan_mode", scan_mode_array[i]);
		reply.AddUInt16("clock_offset", clock_offset_array[i]);
	}

	printf("%s: Sending reply...\n", __func__);
	status_t status = request->SendReply(&reply);
	if (status < B_OK)
		printf("%s: Error sending reply!\n", __func__);
}


void
LocalDeviceImpl::InquiryResultWithRSSI(uint8* numberOfResponses,
	size_t length, BMessage* request)
{
	uint8 count = *numberOfResponses;
	TRACE_BT("LocalDeviceImpl: %s #responses=%d\n", __FUNCTION__, count);
	if (count == 0 || request == NULL)
		return;

	if (length < 1 || count > (length - 1) / kInquiryResponseSize) {
		syslog(LOG_WARNING, "bluetooth_server: inquiry result with %d "
			"responses in %d bytes\n", count, (int)length);
		return;
	}

	uint8* base_ptr = numberOfResponses + 1;

	// get pointers ready for the parallel arrays
	bdaddr_t* bdaddr_array = (bdaddr_t*)base_ptr;
	uint8* page_repetition_mode_array = (uint8*)(bdaddr_array + count);
	uint8* scan_period_mode_array = page_repetition_mode_array + count;
	uint8* dev_class_array = scan_period_mode_array + count;
	uint16* clock_offset_array = (uint16*)(dev_class_array + (count * 3));
	int8* rssi_array = (int8*)(clock_offset_array + count);

	BMessage reply(BT_MSG_INQUIRY_DEVICE);
	reply.AddUInt8("count", count);

	for (uint8 i = 0; i < count; i++) {
		TRACE_BT("LocalDeviceImpl: page_rep=%d scan_period=%d clock=%d rssi=%d\n",
			page_repetition_mode_array[i], scan_period_mode_array[i], clock_offset_array[i],
			rssi_array[i]);

		reply.AddData("bdaddr", B_ANY_TYPE, &bdaddr_array[i], sizeof(bdaddr_t));
		reply.AddData("dev_class", B_ANY_TYPE, &dev_class_array[i * 3], 3);
		reply.AddUInt8("page_repetition_mode", page_repetition_mode_array[i]);
		reply.AddUInt8("scan_period_mode", scan_period_mode_array[i]);
		reply.AddUInt16("clock_offset", clock_offset_array[i]);
		reply.AddInt8("rssi", rssi_array[i]);
	}

	printf("%s: Sending reply...\n", __func__);
	status_t status = request->SendReply(&reply);
	if (status < B_OK)
		printf("%s: Error sending reply!\n", __func__);
}


void
LocalDeviceImpl::ExtendedInquiryResult(uint8* numberOfResponses,
	size_t length, BMessage* request)
{
	uint8 count = *numberOfResponses;
	TRACE_BT("LocalDeviceImpl: %s #responses=%d\n", __FUNCTION__, count);

	// the spec says count always equals 1
	if (count != 1 || request == NULL
		|| length < 1 + sizeof(hci_ev_extended_inquiry_info))
		return;

	hci_ev_extended_inquiry_info* info = (hci_ev_extended_inquiry_info*)(numberOfResponses + 1);

	BMessage reply(BT_MSG_INQUIRY_DEVICE);
	reply.AddUInt8("count", count);

	TRACE_BT("LocalDeviceImpl: page_rep=%d scan_period=%d clock=%d rssi=%d\n",
		info->page_repetition_mode, info->scan_period_mode, info->clock_offset, info->rssi);

	reply.AddData("bdaddr", B_ANY_TYPE, &info->bdaddr, sizeof(bdaddr_t));
	reply.AddData("dev_class", B_ANY_TYPE, info->dev_class, 3);
	reply.AddUInt8("page_repetition_mode", info->page_repetition_mode);
	reply.AddUInt8("scan_period_mode", info->scan_period_mode);
	reply.AddUInt16("clock_offset", info->clock_offset);
	reply.AddInt8("rssi", info->rssi);

	ParseEIR(info->eir, reply);

	printf("%s: Sending reply...\n", __func__);
	status_t status = request->SendReply(&reply);
	if (status < B_OK)
		printf("%s: Error sending reply!\n", __func__);
}


void
LocalDeviceImpl::ParseEIR(const uint8* eir, BMessage& reply)
{
	if (eir == NULL)
		return;

	int offset = 0;
	BString completeName;
	BString shortName;

	while (offset < HCI_MAX_EIR_LENGTH) {
		uint8 length = eir[offset];
		// break either when finished reading buffer or when next data value is zero
		if (length == 0 || offset + length >= HCI_MAX_EIR_LENGTH)
			break;
		uint8 type = eir[offset + 1];
		const uint8* data = &eir[offset + 2];
		uint8 dataLen = length - 1;
		switch (type) {
			case EIR_FLAGS:
				if (dataLen >= 1) {
					reply.AddUInt8("eir_flags", data[0]);
					TRACE_BT("LocalDeviceImpl: Parsed EIR Flags: 0x%02X\n", data[0]);
				}
				break;
			case EIR_UUID16_INCOMPLETE:
				reply.AddBool("uuid16_complete", false);
			case EIR_UUID16_COMPLETE:
				for (uint8 i = 0; i + 1 < dataLen; i += 2) {
					uint16 uuid = B_LENDIAN_TO_HOST_INT16(*(const uint16*)(data + i));
					reply.AddUInt16("uuid16", uuid);
					TRACE_BT("LocalDeviceImpl: Parsed EIR UUID16: 0x%04X\n", uuid);
				}
				break;
			case EIR_UUID32_INCOMPLETE:
				reply.AddBool("uuid32_complete", false);
			case EIR_UUID32_COMPLETE:
				for (uint8 i = 0; i + 3 < dataLen; i += 4) {
					uint32 uuid = B_LENDIAN_TO_HOST_INT32(*(const uint32*)(data + i));
					reply.AddUInt32("uuid32", uuid);
					TRACE_BT("LocalDeviceImpl: Parsed EIR of UUID32: 0x%08" B_PRIx32 "\n", uuid);
				}
				break;
			case EIR_UUID128_INCOMPLETE:
				reply.AddBool("uuid128_complete", false);
			case EIR_UUID128_COMPLETE:
				for (uint8 i = 0; i + 15 < dataLen; i += 16) {
					// UUID128 is stored as 16 bytes in little-endian format
					reply.AddData("uuid128", B_ANY_TYPE, data + i, 16);
					TRACE_BT("LocalDeviceImpl: Parsed EIR UUID128 \n");
				}
				break;
			case EIR_NAME_SHORT:
				if (shortName.Length() == 0) {
					shortName.SetTo((const char*)data, dataLen);
					TRACE_BT("LocalDeviceImpl: Parsed EIR Short Name: '%s'\n", shortName.String());
				}
				break;
			case EIR_NAME_COMPLETE:
				if (completeName.Length() == 0) {
					completeName.SetTo((const char*)data, dataLen);
					TRACE_BT("LocalDeviceImpl: Parsed EIR Complete Name: '%s'\n",
						completeName.String());
				}
				break;
			case EIR_TX_POWER:
				if (dataLen >= 1) {
					reply.AddInt8("tx_power", (int8)data[0]);
					TRACE_BT("LocalDeviceImpl: Parsed EIR TX Power: %d dBm\n", (int8)data[0]);
				}
				break;
			case EIR_CLASS_OF_DEVICE:
				if (dataLen >= 3) {
					reply.AddData("dev_class", B_ANY_TYPE, data, 3);
					TRACE_BT("LocalDeviceImpl: Parsed EIR Class of Device: "
							 "0x%02X 0x%02X 0x%02X\n",
						data[0], data[1], data[2]);
				}
				break;
			case EIR_APPEARANCE:
				// an advertising data type: an LE device tells what it is
				if (dataLen >= 2) {
					uint16 appearance
						= B_LENDIAN_TO_HOST_INT16(*(const uint16*)data);
					reply.AddUInt16("appearance", appearance);
					TRACE_BT("LocalDeviceImpl: Parsed AD Appearance: 0x%04X\n",
						appearance);
				}
				break;
			case EIR_MANUFACTURER_DATA:
				if (dataLen >= 2) {
					reply.AddData("manufacturer_data", B_ANY_TYPE, data, dataLen);
					uint16 company = data[0] | (data[1] << 8);
					TRACE_BT("LocalDeviceImpl: Parsed EIR Manufacturer Data: "
							 "company=0x%04X len=%d\n",
						company, dataLen);
				}
				break;
			default:
				TRACE_BT("LocalDeviceImpl: Ignored EIR Type: 0x%02X (Length: %d)\n", type, dataLen);
				break;
		}

		offset += length + 1;
	}

	if (completeName.Length() > 0) {
		reply.AddString("friendly_name", completeName.String());
		reply.AddBool("friendly_name_is_complete", true);
	} else if (shortName.Length() > 0) {
		reply.AddString("friendly_name", shortName.String());
		reply.AddBool("friendly_name_is_complete", false);
	}
}


void
LocalDeviceImpl::InquiryComplete(uint8* status, BMessage* request)
{
	_StopLEScan();
	_UpdateReconnectWatch();

	BMessage reply(BT_MSG_INQUIRY_COMPLETED);

	reply.AddUInt8("status", *status);

	printf("%s: Sending reply...\n", __func__);
	status_t stat = request->SendReply(&reply);
	if (stat < B_OK)
		printf("%s: Error sending reply!\n", __func__);

	ClearWantedEvent(request);
}


/*!	Tells whether the controller supports Bluetooth Low Energy, from the
	local features read when it was set up (byte 4 bit 6, LE Supported
	(Controller)).
*/
bool
LocalDeviceImpl::_IsLESupported()
{
	const uint8* features;
	ssize_t size;
	if (fProperties->FindData("features", B_ANY_TYPE,
			(const void**)&features, &size) != B_OK || size < 5)
		return false;

	return (features[4] & LMP_LE) != 0;
}


/*!	Starts a passive LE scan next to the inquiry that just started: an
	inquiry finds only classic devices, and a device that is LE-only (most
	mice and keyboards of today) never answers one. The advertising
	reports go out through the petition of the inquiry. Both commands are
	fire and forget: a controller that refuses them leaves the classic
	inquiry untouched.
*/
void
LocalDeviceImpl::_StartLEScan()
{
	if (!_IsLESupported())
		return;

	// the inquiry owns the radio now: a running watch scan makes way (its
	// long idle stretches would miss most of the discovery), until
	// InquiryComplete() re-arms it
	if (fReconnectWatch == kWatchArmed) {
		_StopLEScan();
		fReconnectWatch = kWatchPaused;
	}
	if (fLEScanActive)
		return;

	fLEReportedDevices.MakeEmpty();
	_StartLEScanWith(0x0060, 0x0030);	// 30 ms of every 60 ms
	if (fLEScanActive)
		TRACE_BT("LocalDeviceImpl: LE scan started\n");
}


/*!	Asks the controller for a passive LE scan of \a window every
	\a interval (both in 0.625 ms units). Both commands are fire and
	forget: a controller that refuses them leaves everything else
	untouched, and fLEScanActive stays as it was.
*/
void
LocalDeviceImpl::_StartLEScanWith(uint16 interval, uint16 window)
{
	BluetoothCommand<typed_command(hci_cp_le_set_scan_parameters)>
		parameters(OGF_LE_CONTROLLER, OCF_LE_SET_SCAN_PARAMETERS);
	parameters->le_scan_type = 0x00;	// passive
	parameters->le_scan_interval = B_HOST_TO_LENDIAN_INT16(interval);
	parameters->le_scan_window = B_HOST_TO_LENDIAN_INT16(window);
	parameters->own_address_type = 0x00;	// public
	parameters->scanning_filter_policy = 0x00;	// accept all
	if (fHCIDelegate->IssueCommand(parameters.Data(), parameters.Size())
			== B_ERROR) {
		TRACE_BT("LocalDeviceImpl: Command issued error for LE scan "
			"parameters\n");
		return;
	}

	BluetoothCommand<typed_command(hci_cp_le_set_scan_enable)>
		enable(OGF_LE_CONTROLLER, OCF_LE_SET_SCAN_ENABLE);
	enable->le_scan_enable = 0x01;
	enable->filter_duplicates = 0x01;
	if (fHCIDelegate->IssueCommand(enable.Data(), enable.Size()) == B_ERROR) {
		TRACE_BT("LocalDeviceImpl: Command issued error for LE scan enable\n");
		return;
	}

	fLEScanActive = true;
}


void
LocalDeviceImpl::_StopLEScan()
{
	if (!fLEScanActive)
		return;
	fLEScanActive = false;

	BluetoothCommand<typed_command(hci_cp_le_set_scan_enable)>
		enable(OGF_LE_CONTROLLER, OCF_LE_SET_SCAN_ENABLE);
	enable->le_scan_enable = 0x00;
	enable->filter_duplicates = 0x00;
	if (fHCIDelegate->IssueCommand(enable.Data(), enable.Size()) == B_ERROR) {
		TRACE_BT("LocalDeviceImpl: Command issued error for LE scan "
			"disable\n");
	} else
		TRACE_BT("LocalDeviceImpl: LE scan stopped\n");
}


/*!	Whether the reconnect watch waits for \a address: a bonded LE device
	(the bond store remembers them across restarts) whose link is down. A
	bonded device that never spoke HID is watched too: reconnecting it is
	harmless, the HOGP worker finds no HID service and lets it go again.
*/
bool
LocalDeviceImpl::_WantsReconnect(const bdaddr_t& address)
{
	if (fSmpPairing == NULL || !fSmpPairing->IsBonded(address))
		return false;

	ServerRemoteDevice* rd = RemoteDeviceByAddr(address);
	if (rd == NULL)
		return true;
	return rd->conn_state == RemoteDevice::DISCONNECTED
		&& rd->hogp_failures < kHogpGiveUp;
}


bool
LocalDeviceImpl::_HasWatchedLEDevices()
{
	if (fBondStore == NULL)
		return false;

	BObjectList<bdaddr_t, true> bonded(4);
	fBondStore->LeBondedAddresses(bonded);
	for (int32 i = 0; i < bonded.CountItems(); i++) {
		if (_WantsReconnect(*bonded.ItemAt(i)))
			return true;
	}
	return false;
}


/*!	The one decision point of the reconnect watch, called wherever its
	inputs change: a link went up or down, an inquiry or an LE connection
	attempt began or ended, the controller finished its setup. The watch
	never fights whoever else uses the radio: while an inquiry scans or an
	LE Create Connection is pending it stays paused - whoever took the
	radio stopped the watch scan - and the ends of those
	(InquiryComplete(), HandleLEConnectionComplete(), the refusals in
	CommandStatus()) come here to re-arm it.
*/
void
LocalDeviceImpl::_UpdateReconnectWatch()
{
	if (!_IsLESupported())
		return;

	if (!_HasWatchedLEDevices()) {
		if (fReconnectWatch == kWatchArmed)
			_StopLEScan();
		fReconnectWatch = kWatchOff;
		return;
	}

	// an inquiry's LE scan (any scan the watch does not own) or a pending
	// LE connect holds the controller
	if (fLEConnectPending
		|| (fLEScanActive && fReconnectWatch != kWatchArmed)) {
		fReconnectWatch = kWatchPaused;
		return;
	}

	if (fReconnectWatch == kWatchArmed)
		return;

	// A low-duty passive scan: 11.25 ms of every 1.28 s (the background
	// scanning the spec suggests, under 1% of the radio) costs the running
	// links nothing, and a woken mouse advertises every few tens of ms for
	// seconds - caught within a few intervals. Duplicates are filtered:
	// one report ends the watch anyway, and every re-arm (a fresh Scan
	// Enable) resets the controller's filter.
	_StartLEScanWith(0x0800, 0x0012);
	if (fLEScanActive) {
		fReconnectWatch = kWatchArmed;
		TRACE_BT("LocalDeviceImpl: the reconnect watch is armed\n");
	} else {
		// the controller refused the scan: tried again on the next change
		fReconnectWatch = kWatchPaused;
	}
}


void
LocalDeviceImpl::LEMetaEvent(struct hci_event_header* event, BMessage* request)
{
	if (event->elen < 1)
		return;

	uint8* subevent = JumpEventHeader<uint8>(event);
	switch (*subevent) {
		case HCI_SUBEVENT_LE_ADVERTISING_REPORT:
			LEAdvertisingReport(subevent + 1, event->elen - 1, request);
			break;

		case HCI_SUBEVENT_LE_CONNECTION_COMPLETE:
			if (event->elen
					>= 1 + sizeof(struct hci_ev_le_connection_complete)) {
				HandleLEConnectionComplete(
					(struct hci_ev_le_connection_complete*)(subevent + 1));
			}
			break;

		case HCI_SUBEVENT_LE_CONNECTION_UPDATE_COMPLETE:
			if (event->elen >= 1
					+ sizeof(struct hci_ev_le_connection_update_complete)) {
				struct hci_ev_le_connection_update_complete* update
					= (struct hci_ev_le_connection_update_complete*)
						(subevent + 1);
				TRACE_BT("LocalDeviceImpl: LE connection update of handle %#x:"
					" %s, interval=%d latency=%d timeout=%d\n", update->handle,
					BluetoothError(update->status), update->conn_interval,
					update->conn_latency, update->supervision_timeout);
			}
			break;

		case HCI_SUBEVENT_LE_LONG_TERM_KEY_REQUEST:
			if (fSmpPairing != NULL && event->elen
					>= 1 + sizeof(struct hci_ev_le_long_term_key_request)) {
				struct hci_ev_le_long_term_key_request* ltkRequest
					= (struct hci_ev_le_long_term_key_request*)(subevent + 1);
				ServerRemoteDevice* rd
					= RemoteDeviceByHandle(ltkRequest->handle);
				if (rd != NULL) {
					fSmpPairing->HandleLongTermKeyRequest(rd->bdaddr,
						ltkRequest->handle, ltkRequest->rand,
						ltkRequest->ediv);
				}
			}
			break;

		default:
			TRACE_BT("LocalDeviceImpl: unhandled LE subevent %#x\n",
				*subevent);
			break;
	}
}


/*!	Answers each report of an LE Advertising Report subevent through the
	petition of the running inquiry, as a BT_MSG_INQUIRY_DEVICE like a
	classic inquiry result; without an inquiry (\a request NULL, the watch
	scan) only the reconnect watch looks at the reports. All the lengths
	come from the air and are checked before use; a malformed batch is
	dropped from the bad report on.
*/
void
LocalDeviceImpl::LEAdvertisingReport(uint8* data, size_t length,
	BMessage* request)
{
	if (length < 1)
		return;

	uint8 numReports = data[0];
	size_t offset = 1;

	for (uint8 i = 0; i < numReports; i++) {
		if (offset + sizeof(struct hci_le_advertising_info) > length) {
			TRACE_BT("LocalDeviceImpl: truncated LE advertising report\n");
			return;
		}
		struct hci_le_advertising_info* info
			= (struct hci_le_advertising_info*)(data + offset);
		// the data, and the byte of RSSI after it, must fit in the event
		if (offset + sizeof(*info) + info->data_length + 1 > length) {
			TRACE_BT("LocalDeviceImpl: truncated LE advertising report\n");
			return;
		}
		int8 rssi = (int8)info->data[info->data_length];
		offset += sizeof(*info) + info->data_length + 1;

		// A bonded LE input device advertising again wants its link back:
		// connect and drive it. Before the petition check below - the
		// watch scan runs with no inquiry, there is no petition then. Only
		// connectable advertising (ADV_IND, ADV_DIRECT_IND) is acted on: an
		// initiator can never reach a beacon, the attempt would only time
		// out and repeat.
		if (fReconnectWatch == kWatchArmed && info->event_type <= 0x01
			&& _WantsReconnect(info->bdaddr)) {
			TRACE_BT("LocalDeviceImpl: %s advertises again, reconnecting\n",
				bdaddrUtils::ToString(info->bdaddr).String());

			BMessage connect(BT_REQ_CREATE_CONN);
			connect.AddData("bdaddr", B_ANY_TYPE, &info->bdaddr,
				sizeof(bdaddr_t));
			connect.AddUInt8("address_type", info->address_type);
			LECreateConnection(&connect);
				// stops the watch scan and pauses the watch;
				// HandleLEConnectionComplete() re-arms it when it must
			continue;
		}

		if (request == NULL)
			continue;

		// Only undirected connectable advertising (ADV_IND) is a device to
		// offer: directed advertising names a former peer (the old address
		// of a re-paired device came back as a phantom entry), and a beacon
		// cannot be connected to.
		if (info->event_type != 0x00)
			continue;

		// one answer per device per scan; the controller filters
		// duplicates too, but does not have to
		bool known = false;
		for (int32 j = 0; j < fLEReportedDevices.CountItems(); j++) {
			if (bdaddrUtils::Compare(*fLEReportedDevices.ItemAt(j),
					info->bdaddr)) {
				known = true;
				break;
			}
		}
		if (known)
			continue;
		fLEReportedDevices.AddItem(new bdaddr_t(info->bdaddr));

		BMessage reply(BT_MSG_INQUIRY_DEVICE);
		reply.AddUInt8("count", 1);
		reply.AddData("bdaddr", B_ANY_TYPE, &info->bdaddr, sizeof(bdaddr_t));
		// a (static) random address is not a public bdaddr: connecting to
		// the device must know which kind it saw
		reply.AddUInt8("address_type", info->address_type);
		reply.AddInt8("rssi", rssi);

		// the advertising data uses the format of the EIR, only shorter:
		// zero-padded it parses the same (name, appearance, UUIDs)
		uint8 eir[HCI_MAX_EIR_LENGTH];
		memset(eir, 0, sizeof(eir));
		memcpy(eir, info->data,
			min_c((size_t)info->data_length, sizeof(eir)));
		ParseEIR(eir, reply);

		// An LE advertiser carries no class of device, and the kit drops
		// a result without one. Peripheral/pointing unless the appearance
		// says keyboard: the scan is there for the input devices, for now.
		uint32 record = 0x000580;
		uint16 appearance;
		if (reply.FindUInt16("appearance", &appearance) == B_OK
			&& appearance == 0x03c1) {
			record = 0x000540;	// peripheral/keyboard
		}
		uint8 devClass[3] = { (uint8)(record & 0xff),
			(uint8)((record >> 8) & 0xff), (uint8)((record >> 16) & 0xff) };
		reply.AddData("dev_class", B_ANY_TYPE, devClass, 3);

		TRACE_BT("LocalDeviceImpl: LE advertiser %s event_type=%d "
			"addr_type=%d rssi=%d\n",
			bdaddrUtils::ToString(info->bdaddr).String(), info->event_type,
			info->address_type, rssi);

		if (request->SendReply(&reply) < B_OK)
			TRACE_BT("LocalDeviceImpl: error replying an LE report\n");
	}
}


void
LocalDeviceImpl::RemoteNameRequestComplete(
	struct hci_ev_remote_name_request_complete_reply* remotename,
	BMessage* request)
{
	BMessage reply;

	if (remotename->status == BT_OK) {
		// the 248 byte name is not NUL terminated when it fills the field
		BString name((const char*)remotename->remote_name,
			sizeof(remotename->remote_name));
		reply.AddString("friendlyname", name);

		// keep it, for the list of the paired devices
		ServerRemoteDevice* rd = RemoteDeviceByAddr(remotename->bdaddr);
		if (rd != NULL) {
			if (name != rd->friendly_name) {
				rd->friendly_name = name;
				SaveRemoteDevices();
			}
		}
	}

	reply.AddUInt8("status", remotename->status);

	TRACE_BT("LocalDeviceImpl: %s for %s with status %s\n",
		BluetoothEvent(HCI_EVENT_REMOTE_NAME_REQUEST_COMPLETE),
		bdaddrUtils::ToString(remotename->bdaddr).String(),
		BluetoothError(remotename->status));

	// RequestRemoteName() asks for it to keep the name, nobody waits
	if (request->IsSourceWaiting()) {
		status_t status = request->SendReply(&reply);
		if (status < B_OK)
			printf("%s: Error sending reply to BMessage request: %s!\n",
				__func__, strerror(status));
	}

	// This request is not gonna be used anymore
	ClearWantedEvent(request);
}


void
LocalDeviceImpl::ConnectionRequest(struct hci_ev_conn_request* event,
	BMessage* request)
{
	size_t size;
	void* command;

	TRACE_BT("LocalDeviceImpl: Connection Incoming type %x from %s...\n",
		event->link_type, bdaddrUtils::ToString(event->bdaddr).String());

	// TODO: add a possible request in the queue
	if (true) { // Check Preferences if we are to accept this connection

		ServerRemoteDevice* serverRd;
		serverRd = RemoteDeviceByAddr(event->bdaddr);

		if (serverRd == NULL) {
			serverRd = new ServerRemoteDevice();
			serverRd->bdaddr = event->bdaddr;
			serverRd->link_key = LinkKeyUtils::NullKey();
		}

		// A SCO or eSCO link rides on the ACL link of the device, which
		// stays as it is.
		if (event->link_type == HCI_ACL_CONN) {
			// A dual-mode peer pages classic while our LE link to it is up:
			// the one record keeps one handle, so accepting would orphan the
			// running LE session. One transport at a time per device, as on
			// the outgoing side: refuse the page and keep the LE link.
			if (serverRd->conn_state == RemoteDevice::CONNECTED
				&& serverRd->is_le) {
				TRACE_BT("LocalDeviceImpl: %s: %s has an LE link up, "
					"rejecting\n", __FUNCTION__,
					bdaddrUtils::ToString(event->bdaddr).String());

				BluetoothCommand<typed_command(hci_cp_reject_conn_req)>
					reject(OGF_LINK_CONTROL, OCF_REJECT_CONN_REQ);
				reject->bdaddr = event->bdaddr;
				reject->reason = BT_REJECTED_LIMITED_RESOURCES;

				BMessage* rejectRequest = new BMessage;
				rejectRequest->AddInt16("eventExpected",
					HCI_EVENT_CMD_STATUS);
				rejectRequest->AddInt16("opcodeExpected",
					PACK_OPCODE(OGF_LINK_CONTROL, OCF_REJECT_CONN_REQ));
				AddWantedEvent(rejectRequest);

				if (fHCIDelegate->IssueCommand(reject.Data(), reject.Size())
						== B_ERROR) {
					TRACE_BT("LocalDeviceImpl: Command issued error for "
						"rejecting connection\n");
					ClearWantedEvent(rejectRequest);
				}
				return;
			}

			// the controller does not ask for an ACL link to a device it
			// still has one with: that link went away without our hearing
			// of it
			if (serverRd->conn_state == RemoteDevice::CONNECTED)
				_LinkDown(serverRd);

			serverRd->link_type = event->link_type;
			serverRd->conn_state = RemoteDevice::CONNECTING;
			serverRd->outgoing = false;
		}
		memcpy(serverRd->classOfDevice, event->dev_class, 3 * sizeof(uint8));

		BMessage notice(BT_MSG_NEW_REMOTE_DEVICE);
		notice.AddData("bdaddr", B_ANY_TYPE, &serverRd->bdaddr, sizeof(bdaddr_t));
		notice.AddData("class_of_device", B_RAW_TYPE, serverRd->classOfDevice,
			sizeof(serverRd->classOfDevice));
		// of an LE device only; connecting to one must know the kind of
		// address it saw
		if (serverRd->address_type != kNoAddressType)
			notice.AddUInt8("address_type", serverRd->address_type);

		((BluetoothServer*)be_app)->NotifyWatchers(&notice);
		AddRemoteDevice(serverRd);

		// Keep ourselves as slave
		command = buildAcceptConnectionRequest(event->bdaddr, 0x01 , &size);

		BMessage* newrequest = new BMessage;
		newrequest->AddInt16("eventExpected", HCI_EVENT_CMD_STATUS);
		newrequest->AddInt16("opcodeExpected", PACK_OPCODE(OGF_LINK_CONTROL,
			OCF_ACCEPT_CONN_REQ));

		newrequest->AddInt16("eventExpected", HCI_EVENT_PAGE_SCAN_REP_MODE_CHANGE);

		newrequest->AddInt16("eventExpected", HCI_EVENT_LINK_KEY_REQ);
		newrequest->AddInt16("eventExpected", HCI_EVENT_ROLE_CHANGE);

#if 0
		newrequest->AddInt16("eventExpected", HCI_EVENT_MAX_SLOT_CHANGE);
		newrequest->AddInt16("eventExpected", HCI_EVENT_DISCONNECTION_COMPLETE);
#endif

		AddWantedEvent(newrequest);

		if ((fHCIDelegate)->IssueCommand(command, size) == B_ERROR) {
			TRACE_BT("LocalDeviceImpl: Command issued error for Accepting connection\n");
				// remove the request?
		} else {
			TRACE_BT("LocalDeviceImpl: Command issued for Accepting connection\n");
		}
	}
}


void
LocalDeviceImpl::CreateConnection(BMessage* message)
{
	// A BT_REQ_CREATE_CONN with an "address_type" field asks for a Low
	// Energy link (the scan results of LE devices carry their address
	// type); without one it is a classic connection, as always.
	uint8 addressType;
	if (message->FindUInt8("address_type", &addressType) == B_OK) {
		LECreateConnection(message);
		return;
	}

	const bdaddr_t* bdaddr;
	ssize_t addr_size;
	message->FindData("bdaddr", B_ANY_TYPE, (const void**)&bdaddr, &addr_size);

	TRACE_BT("LocalDeviceImpl: Create Connection to %s...\n",
		bdaddrUtils::ToString(*bdaddr).String());

	ServerRemoteDevice* rdConn;
	rdConn = RemoteDeviceByAddr(*bdaddr);

	if (rdConn == NULL) {
		rdConn = new ServerRemoteDevice();
		rdConn->bdaddr = *bdaddr;
		rdConn->link_key = LinkKeyUtils::NullKey();
	}

	rdConn->outgoing = true;
	message->FindString("name", &rdConn->friendly_name);
	message->FindUInt8("pscan_rep_mode", &rdConn->pscan_rep_mode);
	message->FindUInt16("clock_offset", &rdConn->clock_offset);

	uint32 record;
	message->FindUInt32("record", &record);
	rdConn->classOfDevice[0] = (record & 0x000000FF);
	rdConn->classOfDevice[1] = (record & 0x0000FF00) >> 8;
	rdConn->classOfDevice[2] = (record & 0x00FF0000) >> 16;

	// Asked to connect a device that is connected already (it connected by
	// itself): the controller answers that the link exists, and the link
	// must stay up with its handle.
	if (rdConn->conn_state != RemoteDevice::CONNECTED) {
		rdConn->conn_state = RemoteDevice::CONNECTING;
		rdConn->link_type = HCI_ACL_CONN;
	}

	AddRemoteDevice(rdConn);

	BluetoothCommand<typed_command(hci_cp_create_conn)>
		command(OGF_LINK_CONTROL, OCF_CREATE_CONN);

	command->bdaddr = *bdaddr;
	message->FindUInt16("packet type", &command->pkt_type);
	command->pkt_type &= ACL_PTYPE_MASK;
	command->pscan_rep_mode = rdConn->pscan_rep_mode;
	message->FindUInt8("pscan_mode", &command->pscan_mode); // Reserved in spec 2.1
	// bit 15 is set by the client only when an inquiry gave the offset
	command->clock_offset = B_HOST_TO_LENDIAN_INT16(rdConn->clock_offset);
	message->FindUInt8("role_switch", &command->role_switch);


	if (fHCIDelegate->IssueCommand(command.Data(), command.Size()) == B_ERROR) {
		TRACE_BT("LocalDeviceImpl: Command issued error for %s\n", __FUNCTION__);
		return;
	} else {
		TRACE_BT("LocalDeviceImpl: Command issued for %s\n", __FUNCTION__);
	}

	BMessage* newRequest = new BMessage;

	newRequest->AddInt32("hci_id", fHCIDelegate->Id());

	newRequest->AddData("bdaddr", B_ANY_TYPE, bdaddr, sizeof(bdaddr_t));
	newRequest->AddInt16("eventExpected",  HCI_EVENT_CMD_STATUS);
	newRequest->AddInt16("opcodeExpected", PACK_OPCODE(OGF_LINK_CONTROL, OCF_CREATE_CONN));

	newRequest->AddInt16("eventExpected", HCI_EVENT_LINK_KEY_REQ);
	newRequest->AddInt16("eventExpected", HCI_EVENT_ROLE_CHANGE);

	AddWantedEvent(newRequest);
}


void
LocalDeviceImpl::CancelConnection(BMessage* message)
{
	const bdaddr_t* bdaddr;
	ssize_t addr_size;
	message->FindData("bdaddr", B_ANY_TYPE, (const void**)&bdaddr, &addr_size);

	TRACE_BT("LocalDeviceImpl: Cancel Connection to %s...\n",
		bdaddrUtils::ToString(*bdaddr).String());

	// a pending LE attempt has a cancel command of its own; its outcome
	// comes as an LE Connection Complete with a failure status
	if (fLEConnectPending && bdaddrUtils::Compare(*bdaddr, fLEConnectPeer)) {
		BluetoothCommand<> leCancel(OGF_LE_CONTROLLER,
			OCF_LE_CREATE_CONN_CANCEL);

		if (fHCIDelegate->IssueCommand(leCancel.Data(), leCancel.Size())
				== B_ERROR) {
			TRACE_BT("LocalDeviceImpl: Command issued error for %s\n",
				__FUNCTION__);
			return;
		}

		BMessage* leRequest = new BMessage(BT_MSG_HANDLE_SIMPLE_REQUEST);
		leRequest->AddInt32("hci_id", fHCIDelegate->Id());
		leRequest->AddInt16("eventExpected", HCI_EVENT_CMD_COMPLETE);
		leRequest->AddInt16("opcodeExpected",
			PACK_OPCODE(OGF_LE_CONTROLLER, OCF_LE_CREATE_CONN_CANCEL));
		AddWantedEvent(leRequest);
		return;
	}

	BluetoothCommand<typed_command(hci_cp_create_conn_cancel)> command(OGF_LINK_CONTROL,
		OCF_CREATE_CONN_CANCEL);

	command->bdaddr = *bdaddr;

	if (fHCIDelegate->IssueCommand(command.Data(), command.Size()) == B_ERROR) {
		TRACE_BT("LocalDeviceImpl: Command issued error for %s\n", __FUNCTION__);
		return;
	} else {
		TRACE_BT("LocalDeviceImpl: Command issued for %s\n", __FUNCTION__);
	}

	BMessage* newRequest = new BMessage(BT_MSG_HANDLE_SIMPLE_REQUEST);

	newRequest->AddInt32("hci_id", fHCIDelegate->Id());
	newRequest->AddInt16("eventExpected", HCI_EVENT_CMD_COMPLETE);
	newRequest->AddInt16("opcodeExpected", PACK_OPCODE(OGF_LINK_CONTROL, OCF_CREATE_CONN_CANCEL));

	AddWantedEvent(newRequest);
}


/*!	Starts a Low Energy connection to the device of \a message: "bdaddr"
	(bdaddr_t) and "address_type" (uint8, 0 public, 1 random - random is
	what most LE peripherals use). The outcome arrives as the LE Connection
	Complete subevent, in HandleLEConnectionComplete(); the controller runs
	only one LE Create Connection at a time and refuses a second one.
*/
void
LocalDeviceImpl::LECreateConnection(BMessage* message)
{
	const bdaddr_t* bdaddr;
	ssize_t addrSize;
	uint8 addressType;
	if (message->FindData("bdaddr", B_ANY_TYPE, (const void**)&bdaddr,
			&addrSize) != B_OK || addrSize != (ssize_t)sizeof(bdaddr_t)
		|| message->FindUInt8("address_type", &addressType) != B_OK)
		return;

	TRACE_BT("LocalDeviceImpl: LE Create Connection to %s (type %d)...\n",
		bdaddrUtils::ToString(*bdaddr).String(), addressType);

	ServerRemoteDevice* rdConn = RemoteDeviceByAddr(*bdaddr);

	// An LE link to the device is up already: the controller would refuse a
	// second one (ACL Connection Exists). The link is as good as a new one:
	// answer as a completed connection and drive the device over it.
	if (rdConn != NULL && rdConn->conn_state == RemoteDevice::CONNECTED
		&& rdConn->is_le) {
		TRACE_BT("LocalDeviceImpl: %s: already connected, reusing the link\n",
			__FUNCTION__);
		if (rdConn->outgoing)
			_SpawnHogpWorker(rdConn);
				// at most one worker runs; an older one keeps the device

		BMessage reply(BT_MSG_CONN_COMPLETED);
		reply.AddUInt8("status", BT_OK);
		reply.AddUInt8("address_type", rdConn->address_type);
		reply.AddData("bdaddr", B_ANY_TYPE, &rdConn->bdaddr,
			sizeof(bdaddr_t));
		((BluetoothServer*)be_app)->NotifyWatchers(&reply);
		return;
	}

	// A classic (BR/EDR) link to the device is up: the one record keeps one
	// handle, so an LE link would clobber it and strand the classic session.
	// One transport at a time per device.
	if (rdConn != NULL && rdConn->conn_state == RemoteDevice::CONNECTED) {
		TRACE_BT("LocalDeviceImpl: %s: %s has a classic link up, refused\n",
			__FUNCTION__, bdaddrUtils::ToString(*bdaddr).String());
		BMessage reply(BT_MSG_CONN_FAILED);
		reply.AddUInt8("status", BT_ACL_CONNECTION_EXISTS);
		reply.AddUInt8("address_type", addressType);
		reply.AddData("bdaddr", B_ANY_TYPE, bdaddr, sizeof(bdaddr_t));
		((BluetoothServer*)be_app)->NotifyWatchers(&reply);
		return;
	}

	// The controller runs one LE Create Connection at a time and refuses a
	// second one with Command Disallowed, which would also disarm the
	// timeout of the attempt underway: refuse here instead, leaving that
	// attempt as it is.
	if (fLEConnectPending) {
		TRACE_BT("LocalDeviceImpl: %s: an LE connection attempt is already "
			"pending\n", __FUNCTION__);
		BMessage reply(BT_MSG_CONN_FAILED);
		reply.AddUInt8("status", BT_COMMAND_DISALLOWED);
		reply.AddUInt8("address_type", addressType);
		reply.AddData("bdaddr", B_ANY_TYPE, bdaddr, sizeof(bdaddr_t));
		((BluetoothServer*)be_app)->NotifyWatchers(&reply);
		return;
	}

	if (rdConn == NULL) {
		rdConn = new ServerRemoteDevice();
		rdConn->bdaddr = *bdaddr;
		rdConn->link_key = LinkKeyUtils::NullKey();
	}

	rdConn->outgoing = true;
	rdConn->address_type = addressType;
	message->FindString("name", &rdConn->friendly_name);
	rdConn->conn_state = RemoteDevice::CONNECTING;
	AddRemoteDevice(rdConn);

	// A running LE scan holds the controller: it answers an LE Create
	// Connection with Command Disallowed. Whoever scanned got their
	// reports; a reconnect watch is re-armed when this attempt ends.
	if (fLEScanActive) {
		TRACE_BT("LocalDeviceImpl: %s: stopping the LE scan first\n",
			__FUNCTION__);
		_StopLEScan();
	}
	if (fReconnectWatch == kWatchArmed)
		fReconnectWatch = kWatchPaused;

	BluetoothCommand<typed_command(hci_cp_le_create_conn)>
		command(OGF_LE_CONTROLLER, OCF_LE_CREATE_CONN);

	command->scan_interval = B_HOST_TO_LENDIAN_INT16(0x0060);	// 60 ms
	command->scan_window = B_HOST_TO_LENDIAN_INT16(0x0030);		// 30 ms
	command->filter_policy = 0;		// the peer address given here
	command->peer_address_type = addressType;
	command->peer_address = *bdaddr;
	command->own_address_type = HCI_LE_ADDR_TYPE_PUBLIC;
	command->conn_interval_min = B_HOST_TO_LENDIAN_INT16(0x0018);	// 30 ms
	command->conn_interval_max = B_HOST_TO_LENDIAN_INT16(0x0028);	// 50 ms
	command->conn_latency = 0;
	// 6 s: room over the 5 s of before, until the HOGP setup grants the
	// device the latency it prefers (a parameter-less device sleeps
	// against this timeout alone)
	command->supervision_timeout = B_HOST_TO_LENDIAN_INT16(0x0258);
	command->min_ce_length = 0;
	command->max_ce_length = 0;

	if (fHCIDelegate->IssueCommand(command.Data(), command.Size())
			== B_ERROR) {
		TRACE_BT("LocalDeviceImpl: Command issued error for %s\n",
			__FUNCTION__);
		// the device must not stay CONNECTING, nothing is coming for it
		if (rdConn->conn_state == RemoteDevice::CONNECTING)
			_LinkDown(rdConn);
		_UpdateReconnectWatch();
		return;
	}
	fLEConnectPending = true;

	// Only the Command Status is a petition: the completion is an LE Meta
	// event, whose event code the scan results hold, and petitions are
	// keyed on the event code alone. HandleLEConnectionComplete() matches
	// the attempt by the peer address in the subevent instead.
	BMessage* newRequest = new BMessage;
	newRequest->AddInt32("hci_id", fHCIDelegate->Id());
	newRequest->AddData("bdaddr", B_ANY_TYPE, bdaddr, sizeof(bdaddr_t));
	newRequest->AddInt16("eventExpected", HCI_EVENT_CMD_STATUS);
	newRequest->AddInt16("opcodeExpected",
		PACK_OPCODE(OGF_LE_CONTROLLER, OCF_LE_CREATE_CONN));
	AddWantedEvent(newRequest);

	// No event comes at all while the device does not advertise: give the
	// attempt a deadline, the classic page timeout has no LE counterpart.
	fLEConnectAttempt++;
	fLEConnectPeer = *bdaddr;
	fLEConnectPending = true;
	BMessage timeout(kMsgLEConnectTimeout);
	timeout.AddInt32("hci_id", fHCIDelegate->Id());
	timeout.AddInt32("attempt", fLEConnectAttempt);
	BMessageRunner::StartSending(be_app_messenger, &timeout,
		kLEConnectTimeout, 1);
}


/*!	The LE Create Connection of \a message got no LE Connection Complete
	within kLEConnectTimeout: ask the controller to let go. The cancel is
	answered by an LE Connection Complete with a failure status, which ends
	the attempt in HandleLEConnectionComplete().
*/
void
LocalDeviceImpl::LEConnectTimedOut(BMessage* message)
{
	int32 attempt;
	if (message->FindInt32("attempt", &attempt) != B_OK
		|| attempt != fLEConnectAttempt)
		return;		// the timeout of an earlier attempt, a later one runs

	ServerRemoteDevice* rd = RemoteDeviceByAddr(fLEConnectPeer);
	if ((rd == NULL || rd->conn_state != RemoteDevice::CONNECTING)
		&& !fLEConnectPending) {
		// the attempt ended in time, one way or the other. The pending
		// flag catches a peer that was not CONNECTING to begin with (its
		// classic link was up): without the cancel the controller would
		// initiate, and the reconnect watch pause, forever.
		return;
	}

	// The controller stays in its initiator state until the cancel's LE
	// Connection Complete (status 0x02), which clears fLEConnectPending:
	// clearing it here would let a new LE Create Connection in while the
	// controller still initiates, and hand that attempt the cancel's
	// completion.
	TRACE_BT("LocalDeviceImpl: LE connection to %s timed out, cancelling\n",
		bdaddrUtils::ToString(fLEConnectPeer).String());

	BluetoothCommand<> command(OGF_LE_CONTROLLER, OCF_LE_CREATE_CONN_CANCEL);

	BMessage* newRequest = new BMessage;
	newRequest->AddInt32("hci_id", fHCIDelegate->Id());
	newRequest->AddInt16("eventExpected", HCI_EVENT_CMD_COMPLETE);
	newRequest->AddInt16("opcodeExpected",
		PACK_OPCODE(OGF_LE_CONTROLLER, OCF_LE_CREATE_CONN_CANCEL));
	AddWantedEvent(newRequest);

	if (fHCIDelegate->IssueCommand(command.Data(), command.Size())
			== B_ERROR) {
		TRACE_BT("LocalDeviceImpl: Command issued error for %s\n",
			__FUNCTION__);
		ClearWantedEvent(newRequest);
	}
}


void
LocalDeviceImpl::Disconnect(BMessage* message)
{
	TRACE_BT("LocalDeviceImpl: %s...\n", __FUNCTION__);

	BluetoothCommand<typed_command(hci_disconnect)> command(OGF_LINK_CONTROL,
		OCF_DISCONNECT);

	const bdaddr_t* bdaddr;
	ssize_t addr_size;
	message->FindData("bdaddr", B_ANY_TYPE, (const void**)&bdaddr, &addr_size);

	ServerRemoteDevice* rd = NULL;
	if (bdaddr != NULL)
		rd = RemoteDeviceByAddr(*bdaddr);
	if (rd == NULL || rd->conn_state == RemoteDevice::DISCONNECTED) {
		// a connection that failed or ended already: nothing to disconnect
		TRACE_BT("LocalDeviceImpl: %s: not connected\n", __FUNCTION__);
		return;
	}
	command->handle = rd->handle;
	message->FindUInt8("reason", &command->reason);

	if (fHCIDelegate->IssueCommand(command.Data(), command.Size()) == B_ERROR) {
		TRACE_BT("LocalDeviceImpl: Command issued error for %s\n", __FUNCTION__);
		return;
	} else {
		TRACE_BT("LocalDeviceImpl: Command issued for %s\n", __FUNCTION__);
	}
	BMessage* newRequest = new BMessage(BT_MSG_HANDLE_SIMPLE_REQUEST);

	newRequest->AddInt32("hci_id", fHCIDelegate->Id());

	newRequest->AddInt16("eventExpected", HCI_EVENT_CMD_STATUS);
	newRequest->AddInt16("opcodeExpected", PACK_OPCODE(OGF_LINK_CONTROL, OCF_DISCONNECT));

	AddWantedEvent(newRequest);
}


void
LocalDeviceImpl::RequestRemoteName(ServerRemoteDevice* rd)
{
	size_t size;
	void* command = buildRemoteNameRequest(rd->bdaddr, rd->pscan_rep_mode,
		0, &size);
	if (command == NULL)
		return;

	// the answer only updates the device (and nobody waits for the reply)
	BMessage* request = new BMessage;
	request->AddInt16("eventExpected", HCI_EVENT_CMD_STATUS);
	request->AddInt16("opcodeExpected",
		PACK_OPCODE(OGF_LINK_CONTROL, OCF_REMOTE_NAME_REQUEST));
	request->AddInt16("eventExpected", HCI_EVENT_REMOTE_NAME_REQUEST_COMPLETE);
	AddWantedEvent(request);

	if (fHCIDelegate->IssueCommand(command, size) == B_ERROR) {
		TRACE_BT("LocalDeviceImpl: Command issued error for %s\n", __FUNCTION__);
		ClearWantedEvent(request);
	}
	free(command);
}


status_t
LocalDeviceImpl::Reset()
{
	// Reset the controller into clean HCI state (required by Bluetooth Core
	// Spec and exits Apple EFI HID-proxy mode on Broadcom Mac controllers).
	BluetoothCommand<> reset(OGF_CONTROL_BASEBAND, OCF_RESET);
	fLEScanActive = false;
	fReconnectWatch = kWatchOff;
	fLEConnectPending = false;
		// the reset turns any scan, and the initiator state, off with
		// everything else
	atomic_set(&fResetPending, 1);
	status_t status = fHCIDelegate->IssueCommand(reset.Data(), reset.Size());
	if (status != B_OK) {
		atomic_set(&fResetPending, 0);
		TRACE_BT("LocalDeviceImpl: Command issued error for %s\n",
			__FUNCTION__);
	}
	return status;
}


bool
LocalDeviceImpl::CancelPendingReset()
{
	if (atomic_test_and_set(&fResetPending, 0, 1) != 1)
		return false;

	FailPendingRequests();
	return true;
}


void
LocalDeviceImpl::SetConnectable(bool discoverable)
{
	// page scan: the devices paired before can connect to us; inquiry scan:
	// the others can find us
	fDiscoverable = discoverable;
	size_t size;
	void* command = buildWriteScan(discoverable
		? HCI_SCAN_INQUIRY_PAGE : HCI_SCAN_PAGE, &size);
	if (command == NULL)
		return;

	if (fHCIDelegate->IssueCommand(command, size) == B_ERROR)
		TRACE_BT("LocalDeviceImpl: Command issued error for %s\n", __FUNCTION__);
	free(command);
}


/*!	One step of the set-up of the controller. Secure Simple Pairing came
	with Bluetooth 2.1 (LMP version 4), and its events have to be added to
	the default event mask. libbluetooth's LocalDevice does the same when an
	application uses the controller, but the controller refuses to turn on
	simple pairing once a device is connected (Command Disallowed): it is
	done here before the controller can be connected to.
*/
void
LocalDeviceImpl::SetUpController(int32 step)
{
	if (step == kSetUpClassOfDevice) {
		_WriteClassOfDevice();
		// the last step: the bond store (kSetUpLocalAddress) and the LE
		// event mask (kSetUpEventMask) are in place, the watch over the
		// bonded LE input devices can start
		_UpdateReconnectWatch();
		return;
	}

	if (step == kSetUpReadVersion) {
		size_t size;
		void* command = buildReadLocalVersionInformation(&size);
		if (command == NULL)
			return;

		BMessage* request = new BMessage;
		request->AddInt16("eventExpected", HCI_EVENT_CMD_COMPLETE);
		request->AddInt16("opcodeExpected",
			PACK_OPCODE(OGF_INFORMATIONAL_PARAM, OCF_READ_LOCAL_VERSION));
		AddWantedEvent(request);
		if (fHCIDelegate->IssueCommand(command, size) == B_ERROR)
			ClearWantedEvent(request);
		free(command);

		// the features say whether the controller does Low Energy, which
		// the event mask step must know; only the kit asked for them before
		BluetoothCommand<> features(OGF_INFORMATIONAL_PARAM,
			OCF_READ_LOCAL_FEATURES);
		request = new BMessage;
		request->AddInt16("eventExpected", HCI_EVENT_CMD_COMPLETE);
		request->AddInt16("opcodeExpected",
			PACK_OPCODE(OGF_INFORMATIONAL_PARAM, OCF_READ_LOCAL_FEATURES));
		AddWantedEvent(request);
		if (fHCIDelegate->IssueCommand(features.Data(), features.Size())
				== B_ERROR) {
			ClearWantedEvent(request);
		}
		return;
	}

	if (step == kSetUpLocalAddress) {
		// the Command Complete of Read BD_ADDR makes the bond store and the
		// SMP pairing: they must not wait for an application to ask for the
		// address, a mouse can be connected before any does
		size_t size;
		void* command = buildReadBdAddr(&size);
		if (command == NULL)
			return;

		BMessage* request = new BMessage;
		request->AddInt16("eventExpected", HCI_EVENT_CMD_COMPLETE);
		request->AddInt16("opcodeExpected",
			PACK_OPCODE(OGF_INFORMATIONAL_PARAM, OCF_READ_BD_ADDR));
		AddWantedEvent(request);
		if (fHCIDelegate->IssueCommand(command, size) == B_ERROR)
			ClearWantedEvent(request);
		free(command);
		return;
	}

	int8 lmpVersion;
	if (fProperties->FindInt8("lmp_version", &lmpVersion) != B_OK
		|| lmpVersion < 4) {
		TRACE_BT("LocalDeviceImpl: %s: no simple pairing\n", __FUNCTION__);
		return;
	}

	BMessage* request = new BMessage;
	request->AddInt16("eventExpected", HCI_EVENT_CMD_COMPLETE);

	status_t status;
	if (step == kSetUpEventMask) {
		// the default of the version 2.0, and the IO capability request and
		// response, user confirmation, passkey request, remote OOB data,
		// pairing complete, extended inquiry result, passkey notification,
		// keypress notification and remote host features events
		BluetoothCommand<typed_command(hci_cp_set_event_mask)>
			command(OGF_CONTROL_BASEBAND, OCF_SET_EVENT_MASK);
		uint64 mask = 0x1c7f1fffffffffffULL;
		// and bit 61, the LE Meta event, on a controller that does LE
		if (_IsLESupported())
			mask |= 0x2000000000000000ULL;
		command->mask = B_HOST_TO_LENDIAN_INT64(mask);
		request->AddInt16("opcodeExpected",
			PACK_OPCODE(OGF_CONTROL_BASEBAND, OCF_SET_EVENT_MASK));
		AddWantedEvent(request);
		status = fHCIDelegate->IssueCommand(command.Data(), command.Size());

		if (_IsLESupported()) {
			// the default LE event mask: the LE advertising report
			// subevent, among others. Nothing waits for the answer; a
			// controller that refuses it costs nothing classic.
			BluetoothCommand<typed_command(hci_cp_le_set_event_mask)>
				leMask(OGF_LE_CONTROLLER, OCF_LE_SET_EVENT_MASK);
			leMask->mask = B_HOST_TO_LENDIAN_INT64(0x000000000000001fULL);
			if (fHCIDelegate->IssueCommand(leMask.Data(), leMask.Size())
					== B_ERROR) {
				TRACE_BT("LocalDeviceImpl: Command issued error for LE "
					"event mask\n");
			}

			// tell the peers that the host does LE too: the extended
			// features of the controller say LE Supported (Host) = 0
			// otherwise, and a dual-mode peer refuses LE connections to
			// such a host
			BluetoothCommand<typed_command(hci_cp_write_le_host_support)>
				leHost(OGF_CONTROL_BASEBAND, OCF_WRITE_LE_HOST_SUPPORT);
			leHost->le_supported_host = 1;
			leHost->simultaneous_le_host = 0;
			if (fHCIDelegate->IssueCommand(leHost.Data(), leHost.Size())
					== B_ERROR) {
				TRACE_BT("LocalDeviceImpl: Command issued error for LE "
					"host support\n");
			}
		}
	} else {
		BluetoothCommand<typed_command(hci_cp_write_simple_pairing_mode)>
			command(OGF_CONTROL_BASEBAND, OCF_WRITE_SIMPLE_PAIRING_MODE);
		command->mode = 1;
		request->AddInt16("opcodeExpected",
			PACK_OPCODE(OGF_CONTROL_BASEBAND, OCF_WRITE_SIMPLE_PAIRING_MODE));
		AddWantedEvent(request);
		status = fHCIDelegate->IssueCommand(command.Data(), command.Size());
	}

	if (status == B_ERROR) {
		TRACE_BT("LocalDeviceImpl: Command issued error for %s\n", __FUNCTION__);
		ClearWantedEvent(request);
	}
}


/*!	Tells what we are: the class chosen in the Bluetooth preferences, or a
	laptop computer. The controller starts as an unknown device, which
	devices show as such.
*/
void
LocalDeviceImpl::_WriteClassOfDevice()
{
	// major class Computer, minor class Laptop, no service classes
	uint32 record = 0x00010c;

	BPath path;
	BMessage settings;
	if (find_directory(B_USER_SETTINGS_DIRECTORY, &path) == B_OK
		&& path.Append("Bluetooth_settings") == B_OK) {
		BFile file(path.Path(), B_READ_ONLY);
		const DeviceClass* stored;
		ssize_t size;
		if (file.InitCheck() == B_OK && settings.Unflatten(&file) == B_OK
			&& settings.FindData("DeviceClass", B_RAW_TYPE,
				(const void**)&stored, &size) == B_OK
			&& size == sizeof(DeviceClass)) {
			DeviceClass deviceClass = *stored;
			if (!deviceClass.IsUnknownDeviceClass())
				record = deviceClass.Record();
		}
	}

	BluetoothCommand<typed_command(hci_write_dev_class)>
		command(OGF_CONTROL_BASEBAND, OCF_WRITE_CLASS_OF_DEV);
	command->dev_class[0] = record & 0xff;
	command->dev_class[1] = (record >> 8) & 0xff;
	command->dev_class[2] = (record >> 16) & 0xff;

	BMessage* request = new BMessage;
	request->AddInt16("eventExpected", HCI_EVENT_CMD_COMPLETE);
	request->AddInt16("opcodeExpected",
		PACK_OPCODE(OGF_CONTROL_BASEBAND, OCF_WRITE_CLASS_OF_DEV));
	AddWantedEvent(request);

	TRACE_BT("LocalDeviceImpl: class of device %06" B_PRIx32 "\n", record);
	if (fHCIDelegate->IssueCommand(command.Data(), command.Size()) == B_ERROR) {
		TRACE_BT("LocalDeviceImpl: Command issued error for %s\n", __FUNCTION__);
		ClearWantedEvent(request);
	}
}


void
LocalDeviceImpl::AllowRoleSwitch()
{
	// Allow role switches on the links: the controller starts with none
	BluetoothCommand<typed_command(hci_cp_write_default_link_policy)>
		policy(OGF_LINK_POLICY, OCF_WRITE_DEFAULT_LINK_POLICY);
	policy->policy = B_HOST_TO_LENDIAN_INT16(HCI_LINK_POLICY_ROLE_SWITCH);
	if (fHCIDelegate->IssueCommand(policy.Data(), policy.Size()) == B_ERROR)
		TRACE_BT("LocalDeviceImpl: Command issued error for link policy\n");
}


void
LocalDeviceImpl::SetConnEncryption(uint16 handle, bool encryption_enabled)
{
	TRACE_BT("LocalDeviceImpl: %s...\n", __FUNCTION__);

	BluetoothCommand<typed_command(hci_cp_set_conn_encrypt)> command(OGF_LINK_CONTROL,
		OCF_SET_CONN_ENCRYPT);

	command->handle = handle;
	command->encrypt = encryption_enabled;

	if (fHCIDelegate->IssueCommand(command.Data(), command.Size()) == B_ERROR) {
		TRACE_BT("LocalDeviceImpl: Command issued error for %s\n", __FUNCTION__);
		return;
	}
	TRACE_BT("LocalDeviceImpl: Command issued for %s\n", __FUNCTION__);

	BMessage* newRequest = new BMessage(BT_MSG_HANDLE_SIMPLE_REQUEST);

	newRequest->AddInt32("hci_id", fHCIDelegate->Id());

	newRequest->AddInt16("eventExpected", HCI_EVENT_CMD_STATUS);
	newRequest->AddInt16("opcodeExpected", PACK_OPCODE(OGF_LINK_CONTROL, OCF_SET_CONN_ENCRYPT));

	AddWantedEvent(newRequest);
}


void
LocalDeviceImpl::Authenticate(uint16 handle)
{
	TRACE_BT("LocalDeviceImpl: %s...\n", __FUNCTION__);

	BluetoothCommand<typed_command(hci_cp_auth_requested)> command(OGF_LINK_CONTROL,
		OCF_AUTH_REQUESTED);

	command->handle = handle;


	if (fHCIDelegate->IssueCommand(command.Data(), command.Size()) == B_ERROR) {
		TRACE_BT("LocalDeviceImpl: Command issued error for %s\n", __FUNCTION__);
		return;
	} else {
		TRACE_BT("LocalDeviceImpl: Command issued for %s\n", __FUNCTION__);
	}
	BMessage* newRequest = new BMessage();

	newRequest->AddInt32("hci_id", fHCIDelegate->Id());

	newRequest->AddInt16("eventExpected", HCI_EVENT_CMD_STATUS);
	newRequest->AddInt16("opcodeExpected", PACK_OPCODE(OGF_LINK_CONTROL, OCF_AUTH_REQUESTED));

	newRequest->AddInt16("eventExpected", HCI_EVENT_AUTH_COMPLETE);

	AddWantedEvent(newRequest);
}


void
LocalDeviceImpl::ConnectionComplete(struct hci_ev_conn_complete* event)
{
	BMessage reply;

	// SCO and eSCO links ride on the ACL link of the device: its state and
	// handle are those of the ACL link.
	if (event->link_type != HCI_ACL_CONN) {
		TRACE_BT("LocalDeviceImpl: %s: link type %d to %s, status %#x\n",
			__FUNCTION__, event->link_type,
			bdaddrUtils::ToString(event->bdaddr).String(), event->status);
		return;
	}

	ServerRemoteDevice* rd = RemoteDeviceByAddr(event->bdaddr);
	if (rd != NULL)
		reply.AddData("bdaddr", B_ANY_TYPE, &event->bdaddr, sizeof(bdaddr_t));

	reply.AddUInt8("status", event->status);
	if (event->status == BT_OK) {
		if (rd != NULL) {
			rd->link_type = event->link_type;
			rd->encryption_enabled = event->encrypt_mode;
			_LinkUp(rd, event->handle);
		}

		TRACE_BT("LocalDeviceImpl: %s: Address %s handle=%#x type=%d encrypt=%d\n", __FUNCTION__,
				bdaddrUtils::ToString(event->bdaddr).String(), event->handle,
				event->link_type, event->encrypt_mode);

		BMessage* newrequest = new BMessage;
		newrequest->AddInt16("eventExpected", HCI_EVENT_IO_CAPABILITY_REQUEST);
		newrequest->AddInt16("eventExpected", HCI_EVENT_IO_CAPABILITY_RESPONSE);

		// this implies PAIRING complete
		newrequest->AddInt16("eventExpected", HCI_EVENT_LINK_KEY_NOTIFY);
		AddWantedEvent(newrequest);

		// Input devices can be polled badly when we are the master of the
		// link: with a CSR BC4 controller an Xbox controller sends about 5
		// reports per second instead of 130. Leave the role to them, as when
		// they connect to us.
		if (rd != NULL && rd->outgoing
			&& (rd->classOfDevice[1] & 0x1f) == 0x05) {
			BluetoothCommand<typed_command(hci_cp_switch_role)>
				switchRole(OGF_LINK_POLICY, OCF_SWITCH_ROLE);
			bdaddrUtils::Copy(switchRole->bdaddr, event->bdaddr);
			switchRole->role = 0x01;
			if (fHCIDelegate->IssueCommand(switchRole.Data(), switchRole.Size())
					== B_ERROR) {
				TRACE_BT("LocalDeviceImpl: Command issued error for role switch\n");
			} else
				TRACE_BT("LocalDeviceImpl: asked to become slave of %s\n",
					bdaddrUtils::ToString(event->bdaddr).String());
		}

		// a device that connects to us asks for the security it needs
		if (rd == NULL || rd->outgoing)
			Authenticate(event->handle);

		// a device that connected by itself has not told its name yet
		if (rd != NULL && rd->friendly_name.IsEmpty())
			RequestRemoteName(rd);

		reply.what = BT_MSG_CONN_COMPLETED;
	} else {
		linkkey_t nullLinkKey = LinkKeyUtils::NullKey();
		if (rd == NULL)
			;
		else if (event->status == BT_ACL_CONNECTION_EXISTS) {
			// the link we asked for is there already, and stays
		} else if (LinkKeyUtils::Compare(&rd->link_key, &nullLinkKey))
			RemoveRemoteDevice(rd);
		else
			_LinkDown(rd);

		TRACE_BT("LocalDeviceImpl: %s: failed with error %s\n", __FUNCTION__,
			BluetoothError(event->status));

		reply.what = BT_MSG_CONN_FAILED;
	}

	((BluetoothServer*)be_app)->NotifyWatchers(&reply);
}


// What the HID-over-GATT worker gets: run_hogp_device() blocks for the
// life of the device, so it runs on a thread of its own.
struct hogp_worker_data {
	bdaddr_t	peer;
	uint8		addressType;
	uint16		handle;
	SmpPairing*	pairing;
	hci_id		hciId;
	int32*		running;
	int32*		runningWorkers;
	int32*		aborted;
	int32*		failures;
};


static status_t
hogp_worker(void* data)
{
	hogp_worker_data* workerData = (hogp_worker_data*)data;
	status_t status = run_hogp_device(workerData->peer,
		workerData->addressType, workerData->pairing, workerData->aborted);

	// what the reconnect watch judges the device by: a worker that served
	// the device out clears the strikes of earlier failures; a called-back
	// worker judges nothing
	if (atomic_get(workerData->aborted) == 0) {
		if (status != B_OK)
			atomic_add(workerData->failures, 1);
		else
			atomic_set(workerData->failures, 0);
	}

	if (status != B_OK && status != kHogpNotHidDevice
		&& atomic_get(workerData->aborted) == 0) {
		// The LE link was only there to drive the device: left up, it would
		// make the controller refuse the next connection to the same peer
		// (ACL Connection Exists). Asked of the app thread, like any client;
		// HogpFailed() skips the disconnect when the handle serves a newer
		// link by then, and only then lets a new worker take the device -
		// clearing hogp_running here would let a replacement worker start
		// on a link this stale disconnect still closes.
		BMessage failed(kMsgHogpFailed);
		failed.AddInt32("hci_id", workerData->hciId);
		failed.AddData("bdaddr", B_ANY_TYPE, &workerData->peer,
			sizeof(bdaddr_t));
		failed.AddUInt16("handle", workerData->handle);
		be_app_messenger.SendMessage(&failed);
	} else {
		// a device without the HID service keeps its link: it was not
		// paired with, and the link belongs to whoever asked for it; after
		// B_OK the device itself ended the connection; a called-back worker
		// leaves everything as it is
		atomic_set(workerData->running, 0);
	}

	// after the count drops the owner may be gone (its destructor waits on
	// it): nothing of it may be touched from here on
	int32* runningWorkers = workerData->runningWorkers;
	delete workerData;
	atomic_add(runningWorkers, -1);
	return B_OK;
}


/*!	Hands the connected LE device of \a rd to the HID-over-GATT driver, on
	a worker of its own (run_hogp_device() blocks for the life of the
	device; a device without the HID service ends it at once). At most one
	worker drives a device at a time.
*/
void
LocalDeviceImpl::_SpawnHogpWorker(ServerRemoteDevice* rd)
{
	if (atomic_get(&fWorkersAborted) != 0)
		return;
	if (atomic_get_and_set(&rd->hogp_running, 1) != 0)
		return;

	if (fSmpPairing == NULL) {
		// the kSetUpLocalAddress step has not come around (or failed): the
		// worker then can only try the device in the clear
		TRACE_BT("LocalDeviceImpl: %s: no SMP pairing yet\n", __FUNCTION__);
	}

	hogp_worker_data* data = new(std::nothrow) hogp_worker_data;
	if (data == NULL) {
		atomic_set(&rd->hogp_running, 0);
		return;
	}
	data->peer = rd->bdaddr;
	data->addressType = rd->address_type;
	data->handle = rd->handle;
	data->pairing = fSmpPairing;
	data->hciId = fHCIDelegate->Id();
	data->running = &rd->hogp_running;
	data->failures = &rd->hogp_failures;
		// outlive the worker: remote devices are never deleted
	data->runningWorkers = &fRunningWorkers;
	data->aborted = &fWorkersAborted;

	atomic_add(&fRunningWorkers, 1);
	thread_id worker = spawn_thread(hogp_worker, "hogp device",
		B_NORMAL_PRIORITY, data);
	if (worker >= 0)
		resume_thread(worker);
	else {
		atomic_add(&fRunningWorkers, -1);
		atomic_set(&rd->hogp_running, 0);
		delete data;
	}
}


/*!	A HOGP worker gave up on its device, telling the handle of the link it
	drove: take that link down - left up, it would make the controller
	refuse the next connection to the same peer - unless the handle serves
	a newer link by now, and only then let a new worker take the device.
*/
void
LocalDeviceImpl::HogpFailed(BMessage* message)
{
	const bdaddr_t* bdaddr;
	ssize_t size;
	uint16 handle;
	if (message->FindData("bdaddr", B_ANY_TYPE, (const void**)&bdaddr, &size)
			!= B_OK || size != (ssize_t)sizeof(bdaddr_t)
		|| message->FindUInt16("handle", &handle) != B_OK)
		return;

	ServerRemoteDevice* rd = RemoteDeviceByAddr(*bdaddr);
	if (rd == NULL)
		return;

	if (rd->conn_state == RemoteDevice::CONNECTED && rd->handle == handle) {
		BMessage disconnect;
		disconnect.AddData("bdaddr", B_ANY_TYPE, bdaddr, sizeof(bdaddr_t));
		disconnect.AddUInt8("reason", BT_REMOTE_USER_ENDED_CONNECTION);
		Disconnect(&disconnect);
	}
	atomic_set(&rd->hogp_running, 0);
}


/*!	LE Meta subevent 0x01: the end of an LE Create Connection, or of its
	cancel. Wired into HandleLEMetaEvent's subevent switch on stacking.
	Petitions are keyed on the event code alone and the LE Meta code is
	taken by the scan requests, so the attempt is matched here by the peer
	address of the subevent; a successful cancel reports no address (status
	0x02, unknown connection identifier), then the pending attempt's peer
	is the one meant.
*/
void
LocalDeviceImpl::HandleLEConnectionComplete(
	struct hci_ev_le_connection_complete* event)
{
	// the attempt ended, well or not; a connection a peer made to us
	// (as the slave) ends nothing
	if (event->status != BT_OK || event->role == 0)
		fLEConnectPending = false;

	ServerRemoteDevice* rd = RemoteDeviceByAddr(event->peer_address);
	if (rd == NULL && event->status != BT_OK)
		rd = RemoteDeviceByAddr(fLEConnectPeer);

	BMessage reply;
	reply.AddUInt8("status", event->status);
	reply.AddUInt8("address_type", event->peer_address_type);
	if (rd != NULL)
		reply.AddData("bdaddr", B_ANY_TYPE, &rd->bdaddr, sizeof(bdaddr_t));

	if (event->status == BT_OK) {
		TRACE_BT("LocalDeviceImpl: %s: Address %s (type %d) handle=%#x "
			"role=%d interval=%d\n", __FUNCTION__,
			bdaddrUtils::ToString(event->peer_address).String(),
			event->peer_address_type, event->handle, event->role,
			event->conn_interval);

		if (rd != NULL) {
			rd->link_type = HCI_ACL_CONN;
				// LE data rides in ACL packets
			rd->is_le = true;
			rd->address_type = event->peer_address_type;
			_LinkUp(rd, event->handle);

			// A connection we made as the central is there to drive the
			// device: hand it to the HID-over-GATT driver.
			if (rd->outgoing && event->role == 0)
				_SpawnHogpWorker(rd);
		}

		reply.what = BT_MSG_CONN_COMPLETED;
	} else {
		TRACE_BT("LocalDeviceImpl: %s: failed with error %s\n", __FUNCTION__,
			BluetoothError(event->status));

		if (rd != NULL && rd->conn_state == RemoteDevice::CONNECTING) {
			_LinkDown(rd);

			// Like the classic path: a failed attempt leaves no record
			// behind unless a key holds it, or the saved device list grows
			// a ghost entry for every address once tried.
			linkkey_t nullLinkKey = LinkKeyUtils::NullKey();
			if (LinkKeyUtils::Compare(&rd->link_key, &nullLinkKey)
				&& (fBondStore == NULL || !fBondStore->IsBonded(rd->bdaddr)))
				RemoveRemoteDevice(rd);
		}

		reply.what = BT_MSG_CONN_FAILED;
	}

	// the attempt is over, however it went: a reconnect watch paused for
	// it can scan again (and a connected device is watched no more)
	_UpdateReconnectWatch();

	((BluetoothServer*)be_app)->NotifyWatchers(&reply);
}


void
LocalDeviceImpl::DisconnectionComplete(hci_ev_disconnection_complete_reply* event)
{
	TRACE_BT("LocalDeviceImpl: %s: Handle=%#x, reason=%s status=%x\n", __FUNCTION__, event->handle,
		BluetoothError(event->reason), event->status);

	ServerRemoteDevice* rd = RemoteDeviceByHandle(event->handle);
	bool linkGone = event->status == BT_OK || event->status == BT_NO_CONNECTION;
	if (rd != NULL && linkGone) {
		bool wasLE = rd->is_le;
			// _LinkDown() clears it
		_LinkDown(rd);
		// a bonded LE input device that dropped its link (it sleeps, or
		// went out of range) is waited for from now on. A scan already
		// running (armed for another device) is cycled: only a fresh Scan
		// Enable resets the controller's duplicate filter, and this device
		// may have advertised during the current scan session already.
		if (wasLE) {
			if (fReconnectWatch == kWatchArmed) {
				_StopLEScan();
				fReconnectWatch = kWatchPaused;
			}
			_UpdateReconnectWatch();
		}
		return;
	}

	// the link is still up, or was not ours: the watchers hear the outcome
	BMessage notice(BT_MSG_DISCONN_COMPLETED);
	notice.AddUInt8("status", event->status);
	if (rd != NULL)
		notice.AddData("bdaddr", B_ANY_TYPE, &rd->bdaddr, sizeof(bdaddr_t));
	((BluetoothServer*)be_app)->NotifyWatchers(&notice);
}


void
LocalDeviceImpl::PinCodeRequest(struct hci_ev_pin_code_req* event,
	BMessage* request)
{
	TRACE_BT("LocalDeviceImpl: Opening PincodeWindow...");
	PincodeWindow* iPincode = new PincodeWindow(event->bdaddr, GetID());
	iPincode->Show();
}


void
LocalDeviceImpl::RoleChange(hci_ev_role_change* event, BMessage* request)
{
	// TODO: we shall update the RemoteDevice
	TRACE_BT("LocalDeviceImpl: %s: Address %s role=%d status=%d\n", __FUNCTION__,
		bdaddrUtils::ToString(event->bdaddr).String(), event->role, event->status);
}


void
LocalDeviceImpl::PageScanRepetitionModeChange(
	struct hci_ev_page_scan_rep_mode_change* event, BMessage* request)
{
	// TODO: we shall update the RemoteDevice
	TRACE_BT("LocalDeviceImpl: %s: Address %s type=%d\n",	__FUNCTION__,
		bdaddrUtils::ToString(event->bdaddr).String(), event->page_scan_rep_mode);
}


void
LocalDeviceImpl::LinkKeyNotify(hci_ev_link_key_notify* event,
	BMessage* request)
{
	TRACE_BT("LocalDeviceImpl: %s: Address %s, key=%s, type=%d\n", __FUNCTION__,
		bdaddrUtils::ToString(event->bdaddr).String(),
		LinkKeyUtils::ToString(event->link_key).String(), event->key_type);

	if (request != NULL)
		ClearWantedEvent(request);

	ServerRemoteDevice* rd = RemoteDeviceByAddr(event->bdaddr);
	if (rd == NULL)
		return;

	rd->link_key = event->link_key;
	rd->link_type = event->key_type;

	// keep the key at once: the device needs it to connect again
	SaveRemoteDevices();
}


void
LocalDeviceImpl::LinkKeyRequested(struct hci_ev_link_key_req* keyRequested,
	BMessage* request)
{
	TRACE_BT("LocalDeviceImpl: %s: Address %s\n", __FUNCTION__,
		bdaddrUtils::ToString(keyRequested->bdaddr).String());

	ServerRemoteDevice* rd = RemoteDeviceByAddr(keyRequested->bdaddr);
	linkkey_t nullLinkKey = LinkKeyUtils::NullKey();
	if (rd == NULL || LinkKeyUtils::Compare(&rd->link_key, &nullLinkKey)) {
		BluetoothCommand<typed_command(hci_cp_link_key_neg_reply)>
			linkKeyNegativeReply(OGF_LINK_CONTROL, OCF_LINK_KEY_NEG_REPLY);

		BMessage* newrequest = new BMessage;
		newrequest->AddInt16("eventExpected", HCI_EVENT_CMD_COMPLETE);
		newrequest->AddInt16("opcodeExpected",
			PACK_OPCODE(OGF_LINK_CONTROL, OCF_LINK_KEY_NEG_REPLY));
		// on neg reply we expect this
		newrequest->AddInt16("eventExpected", HCI_EVENT_PIN_CODE_REQ);
		AddWantedEvent(newrequest);
		bdaddrUtils::Copy(linkKeyNegativeReply->bdaddr, keyRequested->bdaddr);

		if ((fHCIDelegate)->IssueCommand(linkKeyNegativeReply.Data(),
			linkKeyNegativeReply.Size()) == B_ERROR) {
			TRACE_BT("LocalDeviceImpl: Command issued error for neg reply %s\n", __FUNCTION__);
		} else {
			TRACE_BT("LocalDeviceImpl: Command issued in neg reply of  %s\n", __FUNCTION__);
		}
	} else {

		BluetoothCommand<typed_command(hci_cp_link_key_reply)>
			linkKeyReply(OGF_LINK_CONTROL, OCF_LINK_KEY_REPLY);

		BMessage* newrequest = new BMessage;
		newrequest->AddInt16("eventExpected", HCI_EVENT_CMD_COMPLETE);
		newrequest->AddInt16("opcodeExpected", PACK_OPCODE(OGF_LINK_CONTROL, OCF_LINK_KEY_REPLY));
		// on neg reply we expect this
		newrequest->AddInt16("eventExpected", HCI_EVENT_PIN_CODE_REQ);
		AddWantedEvent(newrequest);

		bdaddrUtils::Copy(linkKeyReply->bdaddr, keyRequested->bdaddr);
		linkKeyReply->link_key = rd->link_key;

		if ((fHCIDelegate)->IssueCommand(linkKeyReply.Data(), linkKeyReply.Size()) == B_ERROR) {
			TRACE_BT("LocalDeviceImpl: Command issued error for reply %s\n", __FUNCTION__);
		} else {
			TRACE_BT("LocalDeviceImpl: Command issued in reply of  %s\n", __FUNCTION__);
		}
	}
	if (request != NULL)
		ClearWantedEvent(request, HCI_EVENT_LINK_KEY_REQ);

}


void
LocalDeviceImpl::ReturnLinkKeys(struct hci_ev_return_link_keys* returnedKeys)
{
	TRACE_BT("LocalDeviceImpl: %s: #keys=%d\n",
		__FUNCTION__, returnedKeys->num_keys);

	uint8 numKeys = returnedKeys->num_keys;

	struct link_key_info* linkKeys = &returnedKeys->link_keys;

	while (numKeys > 0) {

		TRACE_BT("LocalDeviceImpl: Address=%s key=%s\n",
			bdaddrUtils::ToString(linkKeys->bdaddr).String(),
			LinkKeyUtils::ToString(linkKeys->link_key).String());

		linkKeys++;
		numKeys--;
	}
}


void
LocalDeviceImpl::MaxSlotChange(struct hci_ev_max_slot_change* event,
	BMessage* request)
{
	TRACE_BT("LocalDeviceImpl: %s: Handle=%#x, max slots=%d\n", __FUNCTION__,
		event->handle, event->lmp_max_slots);
}


void
LocalDeviceImpl::HardwareError(struct hci_ev_hardware_error* event)
{
	TRACE_BT("LocalDeviceImpl: %s: hardware code=%#x\n",	__FUNCTION__, event->hardware_code);
}


void
LocalDeviceImpl::NumberOfCompletedPackets(struct hci_ev_num_comp_pkts* event)
{
	TRACE_BT("LocalDeviceImpl: %s: #Handles=%d\n", __FUNCTION__, event->num_hndl);

	struct handle_and_number* numberPackets
		= JumpEventHeader<handle_and_number, hci_ev_num_comp_pkts>(event);

	for (uint8 i = 0; i < event->num_hndl; i++) {

		TRACE_BT("LocalDeviceImpl: %s: Handle=%d #packets=%d\n", __FUNCTION__, numberPackets->handle,
			numberPackets->num_completed);

			numberPackets++;
	}
}


void
LocalDeviceImpl::IOCapabilityRequest(struct hci_ev_io_capability_request* event, BMessage* request)
{
	size_t size;
	void* command;

	TRACE_BT("LocalDeviceImpl: IO Capability Request from %s...\n",
		bdaddrUtils::ToString(event->bdaddr).String());

	// TODO: this should be temporary, need to change this to HCI_IO_CAP_DISPLAY_YES_NO
	command = buildIOCapabilityRequestReply(event->bdaddr, HCI_IO_CAP_DISPLAY_YES_NO,
		HCI_OOB_DATA_NOT_PRESENT, HCI_AUTH_REQ_MITM_GENERAL_BOND, &size);

	BMessage* newrequest = new BMessage;

	newrequest->AddInt16("eventExpected", HCI_EVENT_CMD_COMPLETE);
	newrequest->AddInt16("opcodeExpected",
		PACK_OPCODE(OGF_LINK_CONTROL, OCF_IO_CAPABILITY_REQUEST_REPLY));

	// TODO:Check if there are more events we need to look for
	newrequest->AddInt16("eventExpected", HCI_EVENT_USER_CONFIRMATION_REQUEST);
	newrequest->AddInt16("eventExpected", HCI_EVENT_USER_PASSKEY_REQUEST);
	newrequest->AddInt16("eventExpected", HCI_EVENT_SIMPLE_PAIRING_COMPLETE);

	AddWantedEvent(newrequest);

	if ((fHCIDelegate)->IssueCommand(command, size) == B_ERROR)
		TRACE_BT("LocalDeviceImpl: Command issued error for reply %s\n", __FUNCTION__);
	else
		TRACE_BT("LocalDeviceImpl: Command issued in reply of  %s\n", __FUNCTION__);
}


void
LocalDeviceImpl::IOCapabilityResponse(struct hci_ev_io_capability_response* event,
	BMessage* request)
{
	TRACE_BT("LocalDeviceImpl: %s for %s - Capability: 0x%02x, OOB: 0x%02x, Auth: 0x%02x\n",
		__FUNCTION__, bdaddrUtils::ToString(event->bdaddr).String(), event->capability,
		event->oob_data, event->authentication);

	// it decides how the pairing is confirmed
	ServerRemoteDevice* rd = RemoteDeviceByAddr(event->bdaddr);
	if (rd != NULL)
		rd->peer_io_capability = event->capability;
}


void
LocalDeviceImpl::UserConfirmationRequest(struct hci_ev_user_confirmation_request* event,
	BMessage* request)
{
	uint32 passkey = B_LENDIAN_TO_HOST_INT32(event->passkey);
	TRACE_BT("LocalDeviceImpl: User Confirmation Request for %s (Passkey: %06" B_PRIu32 ")\n",
		bdaddrUtils::ToString(event->bdaddr).String(), passkey);

	// We tell DisplayYesNo. With a device that has neither display nor
	// input, the association model is Just Works: there is no code to
	// compare (Core specification, Vol 3, Part C, 5.2.2.6). It is accepted
	// without asking only when we connected to the device, from the
	// Bluetooth preferences or for its services: any device in range can
	// claim to have no input and no display to pair with us unnoticed.
	// Otherwise the user compares the codes, or for Just Works is asked.
	ServerRemoteDevice* rd = RemoteDeviceByAddr(event->bdaddr);
	uint8 peerCapability = rd != NULL
		? rd->peer_io_capability : kUnknownIOCapability;
	bool justWorks = peerCapability == HCI_IO_CAP_NO_INPUT_NO_OUTPUT;
	if (justWorks && rd != NULL && rd->outgoing) {
		TRACE_BT("LocalDeviceImpl: Just Works pairing with %s, accepted\n",
			bdaddrUtils::ToString(event->bdaddr).String());
		UserConfirmationReply(event->bdaddr, true);
		return;
	}

	PairingConfirmationWindow* window = new PairingConfirmationWindow(GetID(),
		event->bdaddr, passkey,
		rd != NULL ? rd->friendly_name.String() : NULL, !justWorks);
	window->Show();
}


/*!	Tells the controller whether the user accepted the pairing with the
	device at \a address.
*/
void
LocalDeviceImpl::UserConfirmationReply(bdaddr_t address, bool accept)
{
	uint16 ocf = accept ? OCF_USER_CONFIRM_REPLY : OCF_USER_CONFIRM_NEG_REPLY;
	BluetoothCommand<typed_command(hci_cp_user_confirm_reply)>
		command(OGF_LINK_CONTROL, ocf);
	bdaddrUtils::Copy(command->bdaddr, address);

	BMessage* newrequest = new BMessage;
	newrequest->AddInt16("eventExpected", HCI_EVENT_CMD_COMPLETE);
	newrequest->AddInt16("opcodeExpected", PACK_OPCODE(OGF_LINK_CONTROL, ocf));
	AddWantedEvent(newrequest);

	if ((fHCIDelegate)->IssueCommand(command.Data(), command.Size()) == B_ERROR) {
		TRACE_BT("LocalDeviceImpl: Command issued error for %s\n", __FUNCTION__);
		ClearWantedEvent(newrequest);
	} else {
		TRACE_BT("LocalDeviceImpl: %s pairing with %s\n",
			accept ? "Accepted" : "Rejected",
			bdaddrUtils::ToString(address).String());
	}
}


/*!	A passkey to type in, or out of band data: we tell neither keyboard
	(DisplayYesNo) nor OOB data in our IO capability, so we have none. The
	negative reply ends the pairing at once instead of letting it time out.
*/
void
LocalDeviceImpl::PairingDataRequest(uint8 eventCode, bdaddr_t address,
	BMessage* request)
{
	bool passkey = eventCode == HCI_EVENT_USER_PASSKEY_REQUEST;
	TRACE_BT("LocalDeviceImpl: %s request from %s: refused\n",
		passkey ? "Passkey" : "OOB data",
		bdaddrUtils::ToString(address).String());

	uint16 ocf = passkey ? OCF_USER_PASSKEY_NEG_REPLY
		: OCF_REMOTE_OOB_DATA_NEG_REPLY;
	BluetoothCommand<typed_command(hci_cp_user_passkey_neg_reply)>
		command(OGF_LINK_CONTROL, ocf);
	bdaddrUtils::Copy(command->bdaddr, address);

	BMessage* newrequest = new BMessage;
	newrequest->AddInt16("eventExpected", HCI_EVENT_CMD_COMPLETE);
	newrequest->AddInt16("opcodeExpected", PACK_OPCODE(OGF_LINK_CONTROL, ocf));
	AddWantedEvent(newrequest);

	if ((fHCIDelegate)->IssueCommand(command.Data(), command.Size()) == B_ERROR) {
		TRACE_BT("LocalDeviceImpl: Command issued error for %s\n", __FUNCTION__);
		ClearWantedEvent(newrequest);
	}

	if (request != NULL)
		ClearWantedEvent(request, eventCode);
}


void
LocalDeviceImpl::SimplePairingComplete(struct hci_ev_simple_pairing_complete* event,
	BMessage* request)
{
	if (event->status == BT_OK) {
		TRACE_BT("LocalDeviceImpl: %s successfull for %s!\n", __FUNCTION__,
			bdaddrUtils::ToString(event->bdaddr).String());

	} else {
		TRACE_BT("LocalDeviceImpl: %s failed for %s with error %s\n", __FUNCTION__,
			bdaddrUtils::ToString(event->bdaddr).String(), BluetoothError(event->status));
	}
	Notifications::Paired(RemoteDeviceByAddr(event->bdaddr),
		event->status == BT_OK);
	if (request != NULL)
		ClearWantedEvent(request);
}


void
LocalDeviceImpl::AuthComplete(struct hci_ev_auth_complete* eventData, BMessage* request)
{
	uint16 handle = B_LENDIAN_TO_HOST_INT16(eventData->handle);
	uint8 status = eventData->status;

	if (status == BT_OK) {
		TRACE_BT("LocalDeviceImpl: Authentication Successful for handle %d\n", handle);
		// the services are read once the link is encrypted: data sent while
		// the controller starts the encryption can get refused
		SetConnEncryption(handle, true);
	} else {
		TRACE_BT("LocalDeviceImpl: Authentication Failed for handle %d with status 0x%02x\n",
			handle, status);

		ServerRemoteDevice* rd = RemoteDeviceByHandle(eventData->handle);
		if (rd != NULL && rd->outgoing) {
			rd->link_key = LinkKeyUtils::NullKey();
			BMessage disconnReq;
			bdaddr_t bdaddr = rd->bdaddr;
			disconnReq.AddData("bdaddr", B_ANY_TYPE, &bdaddr, sizeof(bdaddr_t));
			disconnReq.AddUInt8("reason", BT_AUTHENTICATION_FAILURE);
			Disconnect(&disconnReq);
		}
	}

	if (request != NULL) {
		BMessage reply;
		reply.AddUInt8("status", status);
		reply.AddUInt16("handle", handle);

		request->SendReply(&reply);

		ClearWantedEvent(request);
	} else {
		TRACE_BT("LocalDeviceImpl: Auth Complete received but no local request was waiting.\n");
	}
}


status_t
LocalDeviceImpl::IssueCommand(void* command, size_t size)
{
	return fHCIDelegate->IssueCommand(command, size);
}


void
LocalDeviceImpl::EncryptChange(struct hci_ev_encrypt_change* event)
{
	TRACE_BT("LocalDeviceImpl: %s: Handle=%#x, encrypt=%x, status=%x\n",
		__FUNCTION__, event->handle, event->encrypt, event->status);

	// the pairing waits for the outcome of its LE Start Encryption
	if (fSmpPairing != NULL) {
		fSmpPairing->HandleEncryptionChange(event->handle, event->status,
			event->encrypt);
	}

	ServerRemoteDevice* rd = RemoteDeviceByHandle(event->handle);
	if (rd == NULL)
		return;

	rd->encryption_enabled = event->encrypt;
	if (event->status == BT_OK && rd->encryption_enabled != 0 && !rd->is_le) {
		// SDP service discovery speaks classic L2CAP; an LE link got
		// encrypted by the SMP pairing, whose caller goes on by itself
		if (rd->outgoing)
			((BluetoothServer*)be_app)->StartServices(rd);
		else {
			// a device that connects to us opens its channels itself
			TRACE_BT("LocalDeviceImpl: %s connected to us\n",
				bdaddrUtils::ToString(rd->bdaddr).String());
		}
	}
}


#if 0
#pragma mark - Request Methods -
#endif

status_t
LocalDeviceImpl::ProcessSimpleRequest(BMessage* request)
{
	ssize_t size;
	void* command = NULL;

	if (request->FindData("raw command", B_ANY_TYPE, 0,
		(const void **)&command, &size) == B_OK) {

		// Give the chance of just issuing the command
		int16 eventFound;
		if (request->FindInt16("eventExpected", &eventFound) == B_OK)
			AddWantedEvent(request);
		// LEAK: is command buffer freed within the Message?
		if (((HCITransportAccessor*)fHCIDelegate)->IssueCommand(command, size)
			== B_ERROR) {
			// TODO:
			// Reply the request with error!
			// Remove the just added request
			TRACE_BT("LocalDeviceImpl: ## ERROR Command issue, REMOVING!\n");
			ClearWantedEvent(request);

		} else {
			// an inquiry finds classic devices only: scan for the LE ones
			// alongside, into the same petition
			if (size >= (ssize_t)sizeof(struct hci_command_header)) {
				uint16 opcode = B_LENDIAN_TO_HOST_INT16(
					((struct hci_command_header*)command)->opcode);
				if (opcode == PACK_OPCODE(OGF_LINK_CONTROL, OCF_INQUIRY))
					_StartLEScan();
				else if (opcode
						== PACK_OPCODE(OGF_LINK_CONTROL, OCF_INQUIRY_CANCEL)) {
					// no Inquiry Complete comes for a cancelled inquiry:
					// the watch is re-armed here
					_StopLEScan();
					_UpdateReconnectWatch();
				}
			}
			return B_OK;
		}
	} else {
		TRACE_BT("LocalDeviceImpl: No command specified for simple request\n");
	}

	return B_ERROR;
}