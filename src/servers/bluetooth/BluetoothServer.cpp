/*
 * Copyright 2007-2009 Oliver Ruiz Dorantes, oliver.ruiz.dorantes_at_gmail.com
 * Copyright 2008 Mika Lindqvist, monni1995_at_gmail.com
 * All rights reserved. Distributed under the terms of the MIT License.
 */

#include <stdio.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/select.h>

#include <Autolock.h>
#include <Entry.h>
#include <Deskbar.h>
#include <Directory.h>
#include <Message.h>
#include <MessageRunner.h>
#include <Path.h>
#include <Roster.h>
#include <String.h>
#include <Window.h>

#include <TypeConstants.h>
#include <syslog.h>

#include <bluetoothserver_p.h>
#include <bluetooth/HCI/btHCI_command.h>
#include <bluetooth/L2CAP/btL2CAP.h>
#include <bluetooth/bluetooth.h>
#include <bluetooth/bdaddrUtils.h>

#include "BluetoothServer.h"


static const uint32 kMsgResetDevice = 'rsDv';
static const uint32 kMsgResetTimeout = 'rsTo';
static const uint32 kMsgSetConnectable = 'stCn';
static const uint32 kMsgAllowRoleSwitch = 'alRs';
static const uint32 kMsgSetUpController = 'stUp';
static const uint32 kMsgReadBufferSize = 'rdBs';
static const int32 kBufferSizeTries = 5;
// clear of the other commands sent at startup: asked first at +0.5 s,
// retries land between the setup steps and after the reconnect
static const bigtime_t kBufferSizeRetry = 1500000;
static const uint32 kMsgReconnectAudio = 'rcAu';
// longer than the page timeout of the controllers (5.12 s by default)
static const bigtime_t kReconnectInterval = 6000000;
#include "Debug.h"
#include "DeskbarReplicant.h"
#include "LEManager.h"
#include "LocalDeviceImpl.h"
#include "PairingConfirmationWindow.h"
#include "SDPServer.h"
#include "SDPClient.h"


status_t
DispatchEvent(struct hci_event_header* header, int32 code, size_t size)
{
	// we only handle events
	if (GET_PORTCODE_TYPE(code)!= BT_EVENT) {
		TRACE_BT("BluetoothServer: Wrong type frame code\n");
		return B_OK;
	}

	BluetoothServer* server = (BluetoothServer*)be_app;
	BAutolock locker(server->DevicesLock());

	// fetch the LocalDevice who belongs this event
	LocalDeviceImpl* lDeviceImplementation
		= server->LocateLocalDeviceImpl(GET_PORTCODE_HID(code));

	if (lDeviceImplementation == NULL) {
		TRACE_BT("BluetoothServer: LocalDevice could not be fetched\n");
		return B_OK;
	}

	lDeviceImplementation->HandleEvent(header);

	return B_OK;
}


BluetoothServer::BluetoothServer()
	:
	BApplication(BLUETOOTH_SIGNATURE),
	fDevicesLock("bluetooth devices")
{
	fDeviceManager = new DeviceManager();
	fLocalDevicesList.MakeEmpty();
	fWatchersList.MakeEmpty();

	fEventListener2 = new BluetoothPortListener(BT_USERLAND_PORT_NAME,
		(BluetoothPortListener::port_listener_func)&DispatchEvent);
	fSDPServer = new SDPServer();
	fLEManager = NULL;
}


bool BluetoothServer::QuitRequested(void)
{
	// the LE links first: their workers end with them. A worker that
	// does not end keeps the manager (it would use it after deletion).
	if (fLEManager != NULL && !fLEManager->Stop())
		fLEManager = NULL;
	// held program commands will not go any more
	while (fLEWaitingRequests.CountItems() > 0) {
		BMessage* request = fLEWaitingRequests.RemoveItemAt(0);
		BMessage reply;
		reply.AddInt32("status", B_ERROR);
		request->SendReply(&reply);
		delete request;
	}

	// Close the links ourselves: the devices learn at once that we are
	// gone, and the controller is left without any.
	fDevicesLock.Lock();
	for (int32 i = 0; i < fLocalDevicesList.CountItems(); i++)
		fLocalDevicesList.ItemAt(i)->DisconnectAll();
	fDevicesLock.Unlock();

	// the disconnection events come through the event thread
	for (int32 wait = 0; wait < 20; wait++) {
		BAutolock locker(fDevicesLock);
		bool links = false;
		for (int32 i = 0; i < fLocalDevicesList.CountItems(); i++)
			links |= fLocalDevicesList.ItemAt(i)->HasLinks();
		if (!links)
			break;
		locker.Unlock();
		snooze(50000);
	}

	fDevicesLock.Lock();
	while (!fLocalDevicesList.IsEmpty())
		_RemoveLocalDevice(fLocalDevicesList.ItemAt(0));
	fDevicesLock.Unlock();

	_RemoveDeskbarIcon();

	fSDPServer->Stop();
	delete fSDPServer;

	delete fEventListener2;
	delete fLEManager;
	fLEManager = NULL;
	TRACE_BT("Shutting down bluetooth_server.\n");

	return BApplication::QuitRequested();
}


void BluetoothServer::ArgvReceived(int32 argc, char **argv)
{
	if (argc > 1) {
		if (strcmp(argv[1], "--finish") == 0)
			PostMessage(B_QUIT_REQUESTED);
	}
}


void BluetoothServer::ReadyToRun(void)
{
	fDeviceManager->StartMonitoringDevice("bluetooth/h2");
	fDeviceManager->StartMonitoringDevice("bluetooth/h3");
	fDeviceManager->StartMonitoringDevice("bluetooth/h4");
	fDeviceManager->StartMonitoringDevice("bluetooth/h5");

	if (fEventListener2->Launch() != B_OK)
		TRACE_BT("General: Bluetooth event listener failed\n");
	else
		TRACE_BT("General: Bluetooth event listener Ready\n");

	_InstallDeskbarIcon();

	// the LE links: needs the LE fixed channels of the l2cap module
	fLEManager = new LEManager();
	status_t leStatus = fLEManager->Start();
	if (leStatus != B_OK) {
		TRACE_BT("BluetoothServer: no LE manager: %s\n", strerror(leStatus));
		delete fLEManager;
		fLEManager = NULL;
	}

	status_t status = fSDPServer->Start();
	if (status != B_OK)
		TRACE_BT("BluetoothServer: Failed launching the SDP server thread\n");
}


void BluetoothServer::AppActivated(bool act)
{
	printf("Activated %d\n",act);
}


void BluetoothServer::MessageReceived(BMessage* message)
{
	BMessage reply;
	status_t status = B_WOULD_BLOCK; // mark somehow to do not reply anything

	BAutolock locker(fDevicesLock);

	switch (message->what) {
		case BT_MSG_ADD_DEVICE:
		{
			BString path;
			if (message->FindString("name", &path) == B_OK)
				_AddLocalDevice(path.String());
		}
		break;

		case BT_MSG_REMOVE_DEVICE:
		{
			// by the controller ID when the device failed, by its path when
			// it left the bus
			LocalDeviceImpl* lDeviceImpl = LocateDelegateFromMessage(message);
			BString path;
			if (lDeviceImpl == NULL && message->FindString("name", &path) == B_OK)
				lDeviceImpl = _LocalDeviceByPath(path.String());
			if (lDeviceImpl != NULL) {
				_RemoveLocalDevice(lDeviceImpl);

				// A controller that failed often comes back by itself: the
				// USB stack enumerates it again and its driver publishes it
				// under a new name. The node monitor can tell of the new
				// name before the old one is gone, while the controller is
				// not ready yet, or not at all; a few looks over the next
				// seconds take it up in any case.
				BMessage rescan(kMsgRescanDevices);
				BMessageRunner::StartSending(be_app_messenger, &rescan,
					2000000, 5);
			}
		}
		break;

		case kMsgRescanDevices:
			_RescanDevices();
			break;

		case kMsgResetDevice:
		{
			LocalDeviceImpl* lDeviceImpl = LocateDelegateFromMessage(message);
			if (lDeviceImpl == NULL)
				return;
			if (lDeviceImpl->Reset() == B_OK) {
				// Timeout fallback if HCI_Reset Command Complete never arrives.
				BMessage timeout(kMsgResetTimeout);
				timeout.AddInt32("hci_id", lDeviceImpl->GetID());
				BMessageRunner::StartSending(be_app_messenger, &timeout,
					2000000, 1);
			} else {
				// Fallback if issuing HCI_Reset failed: still schedule setup.
				_ScheduleDeviceSetup(lDeviceImpl->GetID());
			}
			return;
		}

		case kMsgResetComplete:
		{
			LocalDeviceImpl* lDeviceImpl = LocateDelegateFromMessage(message);
			if (lDeviceImpl == NULL)
				return;
			_ScheduleDeviceSetup(lDeviceImpl->GetID());
			return;
		}

		case kMsgResetTimeout:
		{
			LocalDeviceImpl* lDeviceImpl = LocateDelegateFromMessage(message);
			if (lDeviceImpl == NULL || !lDeviceImpl->CancelPendingReset())
				return;
			TRACE_BT("BluetoothServer: HCI_Reset timed out for id=%" B_PRId32
				", scheduling device setup\n", lDeviceImpl->GetID());
			_ScheduleDeviceSetup(lDeviceImpl->GetID());
			return;
		}

		case kMsgSetUpController:
		{
			LocalDeviceImpl* lDeviceImpl = LocateDelegateFromMessage(message);
			int32 step;
			if (lDeviceImpl != NULL
				&& message->FindInt32("step", &step) == B_OK)
				lDeviceImpl->SetUpController(step);
			return;
		}

		case kMsgSetUpLowEnergy:
		case kMsgSetUpLowEnergyTimeout:
		{
			// Internal, as kMsgSetConnectable
			if (message->IsSourceRemote())
				return;
			LocalDeviceImpl* lDeviceImpl = LocateDelegateFromMessage(message);
			int32 step;
			int32 attempt;
			if (lDeviceImpl == NULL
				|| message->FindInt32("step", &step) != B_OK
				|| message->FindInt32("attempt", &attempt) != B_OK)
				return;
			if (message->what == kMsgSetUpLowEnergy)
				lDeviceImpl->SetUpLowEnergy(step, attempt);
			else
				lDeviceImpl->LowEnergyStepTimedOut(step, attempt);
			return;
		}

		case kMsgReadBufferSize:
		case kMsgSetConnectable:
		case kMsgAllowRoleSwitch:
		{
			// Internal setup messages: their BMessageRunners deliver them
			// with the server itself as the reply target.
			if (message->IsSourceRemote())
				return;
			LocalDeviceImpl* lDeviceImpl = LocateDelegateFromMessage(message);
			if (lDeviceImpl == NULL)
				return;
			if (message->what == kMsgReadBufferSize) {
				// commands sent soon after the controller is opened can get
				// lost: asked again until it answers
				int32 tries = message->GetInt32("tries", 0);
				if (lDeviceImpl->ReadBufferSize()
					&& tries < kBufferSizeTries) {
					BMessage again(kMsgReadBufferSize);
					again.AddInt32("hci_id", lDeviceImpl->GetID());
					again.AddInt32("tries", tries + 1);
					BMessageRunner::StartSending(be_app_messenger, &again,
						kBufferSizeRetry, 1);
				}
			} else if (message->what == kMsgSetConnectable)
				lDeviceImpl->SetConnectable();
			else
				lDeviceImpl->AllowRoleSwitch();
			return;
		}

		case kMsgReconnectAudio:
		{
			// Internal: sent by the BMessageRunners of the setup, with the
			// server itself as the reply target.
			if (message->IsSourceRemote())
				return;
			LocalDeviceImpl* lDeviceImpl = LocateDelegateFromMessage(message);
			int32 index;
			if (lDeviceImpl == NULL
				|| message->FindInt32("index", &index) != B_OK
				|| !lDeviceImpl->ReconnectAudioDevice(index)) {
				return;
			}

			// the next one once the controller gave up paging this one
			BMessage next(kMsgReconnectAudio);
			next.AddInt32("hci_id", lDeviceImpl->GetID());
			next.AddInt32("index", index);
			BMessageRunner::StartSending(be_app_messenger, &next,
				kReconnectInterval, 1);
			return;
		}

		case kMsgConnectTimeout:
		{
			// Internal, as kMsgReconnectAudio
			if (message->IsSourceRemote())
				return;
			LocalDeviceImpl* lDeviceImpl = LocateDelegateFromMessage(message);
			const bdaddr_t* address;
			ssize_t size;
			uint32 attempt;
			if (lDeviceImpl != NULL && message->FindData("bdaddr", B_ANY_TYPE,
					(const void**)&address, &size) == B_OK
				&& size == sizeof(bdaddr_t)
				&& message->FindUInt32("attempt", &attempt) == B_OK) {
				lDeviceImpl->ConnectTimedOut(*address, attempt);
			}
			return;
		}

		case BT_MSG_CONNECT_PAIRED_DEVICE:
		{
			const bdaddr_t* address;
			ssize_t size;
			if (message->FindData("bdaddr", B_ANY_TYPE, (const void**)&address,
					&size) != B_OK || size != sizeof(bdaddr_t)) {
				return;
			}
			for (int32 i = 0; i < fLocalDevicesList.CountItems(); i++) {
				if (fLocalDevicesList.ItemAt(i)->ConnectPairedDevice(*address))
					break;
			}
			return;
		}

		case kMsgUserConfirmationReply:
		{
			// a question of an LE pairing has an id
			int32 requestID;
			bool answer;
			if (message->FindInt32("request_id", &requestID) == B_OK) {
				if (fLEManager != NULL
					&& message->FindBool("accept", &answer) == B_OK)
					fLEManager->ConfirmationReply(requestID, answer);
				return;
			}

			LocalDeviceImpl* lDeviceImpl = LocateDelegateFromMessage(message);
			const bdaddr_t* address;
			ssize_t size;
			bool accept;
			if (lDeviceImpl != NULL
				&& message->FindData("bdaddr", B_ANY_TYPE,
					(const void**)&address, &size) == B_OK
				&& size == sizeof(bdaddr_t)
				&& message->FindBool("accept", &accept) == B_OK) {
				lDeviceImpl->UserConfirmationReply(*address, accept);
			}
			return;
		}

		case kMsgLEControllerFree:
		{
			// the held program commands may go, unless one waits again
			if (fLEManager == NULL
				|| !fLEManager->ControllerFree(
					message->GetInt32("generation", 0),
					message->GetBool("timed_out", false)))
				return;
			while (fLEWaitingRequests.CountItems() > 0) {
				BMessage* request = fLEWaitingRequests.ItemAt(0);
				const void* data;
				ssize_t dataSize;
				LocalDeviceImpl* lDeviceImpl
					= LocateDelegateFromMessage(request);
				if (!request->GetBool("le checked", false)
					&& lDeviceImpl != NULL
					&& request->FindData("raw command", B_ANY_TYPE, &data,
						&dataSize) == B_OK
					&& fLEManager->BeforeProgramCommand(lDeviceImpl->GetID(),
						(const uint8*)data, dataSize)) {
					// it waits now; the rest after it
					request->AddBool("le checked", true);
					break;
				}
				fLEWaitingRequests.RemoveItemAt(0);
				_IssueProgramCommand(request);
			}
			return;
		}

		case BT_MSG_LE_PAIR:
			if (fLEManager == NULL) {
				reply.AddInt32("status", B_NOT_SUPPORTED);
				message->SendReply(&reply);
				return;
			}
			fLEManager->Pair(DetachCurrentMessage());
			return;

		case BT_MSG_COUNT_LOCAL_DEVICES:
			status = HandleLocalDevicesCount(message, &reply);
			break;

		case BT_MSG_ACQUIRE_LOCAL_DEVICE:
			status = HandleAcquireLocalDevice(message, &reply);
			break;

		case BT_MSG_HANDLE_SIMPLE_REQUEST:
			status = HandleSimpleRequest(message, &reply);
			break;

		case BT_MSG_GET_PROPERTY:
			status = HandleGetProperty(message, &reply);
			break;

		// Handle if the bluetooth preferences is running?
		case B_SOME_APP_LAUNCHED:
		{
			const char* signature;

			if (message->FindString("be:signature", &signature) == B_OK) {
				printf("input_server : %s\n", signature);
				if (strcmp(signature, "application/x-vnd.Be-TSKB") == 0) {

				}
			}
		}
		return;

		case BT_REQ_CREATE_CONN:
		{
			LocalDeviceImpl* lDeviceImpl = LocateDelegateFromMessage(message);
			if (lDeviceImpl == NULL)
				break;

			lDeviceImpl->CreateConnection(message);
			break;
		}

		case BT_REQ_CANCEL_CONN:
		{
			LocalDeviceImpl* lDeviceImpl = LocateDelegateFromMessage(message);
			if (lDeviceImpl == NULL)
				break;

			lDeviceImpl->CancelConnection(message);
		}
		break;

		case BT_REQ_DISCONNECT:
		{
			LocalDeviceImpl* lDeviceImpl = LocateDelegateFromMessage(message);
			if (lDeviceImpl == NULL)
				break;

			lDeviceImpl->Disconnect(message);
		}
		break;

		case BT_REQ_REMOVE_DEVICE:
		{
			LocalDeviceImpl* lDeviceImpl = LocateDelegateFromMessage(message);
			if (lDeviceImpl == NULL)
				break;

			lDeviceImpl->Disconnect(message);

			const bdaddr_t* bdaddr;
			ssize_t addr_size;
			message->FindData("bdaddr", B_ANY_TYPE, (const void**)&bdaddr, &addr_size);

			ServerRemoteDevice* rd = lDeviceImpl->RemoteDeviceByAddr(*bdaddr);
			lDeviceImpl->RemoveRemoteDevice(rd);
		}
		break;

		case BT_START_WATCHING_CONNECTIONS:
		{
			BMessenger* messenger = new BMessenger();
			if (message->FindMessenger("messenger", messenger) == B_OK)
				fWatchersList.AddItem(messenger);
		}
		break;

		case BT_STOP_WATCHING_CONNECTIONS:
		{
			BMessenger* messenger = new BMessenger();
			if (message->FindMessenger("messenger", messenger) == B_OK)
				fWatchersList.RemoveItem(messenger);
		}
		break;

		case BT_START_WATCHING_LE:
		case BT_STOP_WATCHING_LE:
		{
			BMessenger messenger;
			if (message->FindMessenger("messenger", &messenger) != B_OK)
				break;
			// the event thread goes through the list with this lock held
			BAutolock devicesLocker(fDevicesLock);
			for (int32 i = 0; i < fLEWatchersList.CountItems(); i++) {
				if (*fLEWatchersList.ItemAt(i) == messenger) {
					delete fLEWatchersList.RemoveItemAt(i);
					break;
				}
			}
			if (message->what == BT_START_WATCHING_LE)
				fLEWatchersList.AddItem(new BMessenger(messenger));
		}
		break;

		case BT_MSG_GET_REMOTE_DEVICES:
		{
			LocalDeviceImpl* lDeviceImpl = LocateDelegateFromMessage(message);
			if (lDeviceImpl == NULL)
				break;

			RemoteDevicesList* rdList = lDeviceImpl->GetRemoteDevicesList();

			for (int32 i = 0; i < rdList->CountItems(); i++) {
				ServerRemoteDevice* rd = rdList->ItemAt(i);
				BMessage device;
				bdaddr_t bdaddr = rd->bdaddr;
				device.AddData("bdaddr", B_ANY_TYPE, &bdaddr, sizeof(bdaddr_t));
				device.AddString("name", rd->friendly_name);
				device.AddData("class_of_device", B_RAW_TYPE, rd->classOfDevice,
					sizeof(rd->classOfDevice));
				device.AddUInt16("clock_offset", rd->clock_offset);
				device.AddUInt8("pscan_rep_mode", rd->pscan_rep_mode);

				reply.AddMessage("remote", &device);
			}

			message->SendReply(&reply);
		}
		break;

		case BT_MSG_GET_CONNECTED_DEVICES:
		{
			for (int32 i = 0; i < fLocalDevicesList.CountItems(); i++) {
				RemoteDevicesList* devices
					= fLocalDevicesList.ItemAt(i)->GetRemoteDevicesList();
				for (int32 j = 0; j < devices->CountItems(); j++) {
					ServerRemoteDevice* rd = devices->ItemAt(j);
					if (rd->conn_state != RemoteDevice::CONNECTED)
						continue;
					reply.AddString("name", rd->friendly_name);
					reply.AddData("class_of_device", B_RAW_TYPE,
						rd->classOfDevice, sizeof(rd->classOfDevice));
					reply.AddString("address",
						bdaddrUtils::ToString(rd->bdaddr));
				}
			}
			reply.what = BT_MSG_GET_CONNECTED_DEVICES;
			message->SendReply(&reply);
			return;
		}

		case BT_REQ_CONN_STATE:
		{
			LocalDeviceImpl* lDeviceImpl = LocateDelegateFromMessage(message);
			if (lDeviceImpl == NULL)
				break;

			const bdaddr_t* bdaddr = NULL;
			ssize_t addr_size = 0;
			message->FindData("bdaddr", B_ANY_TYPE, (const void**)&bdaddr, &addr_size);

			// a device the server does not know is not connected
			ServerRemoteDevice* rd = NULL;
			if (bdaddr != NULL && addr_size == sizeof(bdaddr_t))
				rd = lDeviceImpl->RemoteDeviceByAddr(*bdaddr);
			reply.AddUInt8("conn state", static_cast<uint8>(rd != NULL
				? rd->conn_state : RemoteDevice::DISCONNECTED));

			message->SendReply(&reply);
		}
		break;

		default:
			BApplication::MessageReceived(message);
			break;
	}

	// Can we reply right now?
	// TODO: review this condition
	if (status != B_WOULD_BLOCK) {
		reply.AddInt32("status", status);
		message->SendReply(&reply);
//		printf("Sending reply message for->\n");
//		message->PrintToStream();
	}
}


void
BluetoothServer::NotifyWatchers(BMessage* notice)
{
	for (int32 i = 0; i < fWatchersList.CountItems(); i++) {
		BMessenger* messenger = fWatchersList.ItemAt(i);
		if (!messenger->IsValid()) {
			fWatchersList.RemoveItemAt(i);
			i--;
			continue;
		}
		messenger->SendMessage(notice);
	}
}


/*!	Sends \a notice to the programs that watch the LE events, without
	waiting: the event thread calls this, and must not wait for a program
	that does not read (advertising reports come by the hundred while a
	scan runs). Called with the devices lock held.
*/
void
BluetoothServer::NotifyLEWatchers(BMessage* notice)
{
	for (int32 i = 0; i < fLEWatchersList.CountItems(); i++) {
		BMessenger* messenger = fLEWatchersList.ItemAt(i);
		if (!messenger->IsValid()) {
			delete fLEWatchersList.RemoveItemAt(i);
			i--;
			continue;
		}
		messenger->SendMessage(notice, (BHandler*)NULL, 0);
	}
}


/*!	Opens the controller at \a path and brings it up. A controller is opened
	once: the device monitor can announce the same node more than once.
*/
void
BluetoothServer::_AddLocalDevice(const char* path)
{
	if (_LocalDeviceByPath(path) != NULL)
		return;

	TRACE_BT("BluetoothServer: Requested LocalDevice %s\n", path);

	BPath devicePath(path);
	LocalDeviceImpl* lDeviceImpl
		= LocalDeviceImpl::CreateTransportAccessor(&devicePath);
	if (lDeviceImpl == NULL)
		return;
	if (lDeviceImpl->GetID() < 0) {
		TRACE_BT("BluetoothServer: Adding LocalDevice hci id invalid\n");
		delete lDeviceImpl;
		return;
	}

	fLocalDevicesList.AddItem(lDeviceImpl);
	TRACE_BT("LocalDevice %s id=%" B_PRId32 " added\n", path,
		lDeviceImpl->GetID());

	/* TODO: This should be by user request only! */
	lDeviceImpl->Launch();

	// Commands sent right after the controller is opened, or right
	// after another one, can get lost: send HCI_Reset after a short delay
	// and start the setup from its Command Complete (or on reset timeout
	// or failure).
	BMessage reset(kMsgResetDevice);
	reset.AddInt32("hci_id", lDeviceImpl->GetID());
	BMessageRunner::StartSending(be_app_messenger, &reset, 200000, 1);
}


void
BluetoothServer::_ScheduleDeviceSetup(hci_id id)
{
	// Steps are sent one at a time, a bit later each. Simple pairing is
	// set up before the controller can be connected to.
	static const int32 kSetUpSteps[] = {
		LocalDeviceImpl::kSetUpReadVersion,
		LocalDeviceImpl::kSetUpEventMask,
		LocalDeviceImpl::kSetUpSimplePairing,
		LocalDeviceImpl::kSetUpClassOfDevice
	};
	bigtime_t delay = 500000;
	BMessage bufferSize(kMsgReadBufferSize);
	bufferSize.AddInt32("hci_id", id);
	BMessageRunner::StartSending(be_app_messenger, &bufferSize, delay, 1);
	delay += 250000;
	for (size_t i = 0; i < B_COUNT_OF(kSetUpSteps); i++) {
		BMessage setUp(kMsgSetUpController);
		setUp.AddInt32("hci_id", id);
		setUp.AddInt32("step", kSetUpSteps[i]);
		BMessageRunner::StartSending(be_app_messenger, &setUp, delay, 1);
		delay += 250000;
	}
	BMessage connectable(kMsgSetConnectable);
	connectable.AddInt32("hci_id", id);
	BMessageRunner::StartSending(be_app_messenger, &connectable,
		delay + 500000, 1);
	BMessage roleSwitch(kMsgAllowRoleSwitch);
	roleSwitch.AddInt32("hci_id", id);
	BMessageRunner::StartSending(be_app_messenger, &roleSwitch,
		delay + 1000000, 1);

	// Bluetooth Low Energy after the rest: each step goes when the
	// controller has answered the one before (LocalDeviceImpl)
	BMessage lowEnergy(kMsgSetUpLowEnergy);
	lowEnergy.AddInt32("hci_id", id);
	lowEnergy.AddInt32("step", LocalDeviceImpl::kSetUpLEFeatures);
	lowEnergy.AddInt32("attempt", 0);
	BMessageRunner::StartSending(be_app_messenger, &lowEnergy,
		delay + 1250000, 1);

	// With the link policy in place, reconnect the paired speakers and
	// headphones, as the last step. With a second controller, each one
	// runs this: both would try the same paired speaker.
	BMessage reconnect(kMsgReconnectAudio);
	reconnect.AddInt32("hci_id", id);
	reconnect.AddInt32("index", 0);
	BMessageRunner::StartSending(be_app_messenger, &reconnect,
		delay + 1500000, 1);
}


/*!	Forgets a controller that failed or left the bus. Its links go with it:
	closing it makes the kernel drop their connections and wake up whoever
	uses their channels.
*/
void
BluetoothServer::_RemoveLocalDevice(LocalDeviceImpl* device)
{
	TRACE_BT("BluetoothServer: Removing LocalDevice %s id=%" B_PRId32 "\n",
		device->Path(), device->GetID());

	if (fLEManager != NULL)
		fLEManager->ControllerGone(device->GetID());
	fLocalDevicesList.RemoveItem(device);
	delete device;
}


/*!	Opens the controllers published under /dev/bluetooth that the server
	does not know: those the node monitor missed.
*/
void
BluetoothServer::_RescanDevices()
{
	const char* transports[] = { "h2", "h3", "h4", "h5" };
	for (size_t i = 0; i < B_COUNT_OF(transports); i++) {
		BPath transportPath("/dev/bluetooth");
		transportPath.Append(transports[i]);
		BDirectory transport(transportPath.Path());
		BEntry driverEntry;
		while (transport.GetNextEntry(&driverEntry) == B_OK) {
			BDirectory driver(&driverEntry);
			if (driver.InitCheck() != B_OK)
				continue;
			BEntry deviceEntry;
			while (driver.GetNextEntry(&deviceEntry) == B_OK) {
				BPath devicePath;
				if (deviceEntry.GetPath(&devicePath) != B_OK
					|| _LocalDeviceByPath(devicePath.Path()) != NULL)
					continue;
				syslog(LOG_NOTICE, "bluetooth_server: found %s again\n",
					devicePath.Path());
				_AddLocalDevice(devicePath.Path());
			}
		}
	}
}


LocalDeviceImpl*
BluetoothServer::_LocalDeviceByPath(const char* path)
{
	for (int32 i = 0; i < fLocalDevicesList.CountItems(); i++) {
		LocalDeviceImpl* device = fLocalDevicesList.ItemAt(i);
		if (strcmp(device->Path(), path) == 0)
			return device;
	}
	return NULL;
}


/*!	Reads the services of \a rd and starts its profile, in a thread of its
	own: reading the records takes seconds, and neither the events of the
	controllers nor the looper may wait for it. The remote devices are never
	deleted, so the thread can keep \a rd.
*/
void
BluetoothServer::StartServices(ServerRemoteDevice* rd)
{
	// One thread at a time per device: encryption goes on again after a
	// pause (a role switch before Bluetooth 2.1 does that), and two threads
	// filled the same services message at once.
	if (atomic_test_and_set(&rd->services_running, 1, 0) != 0)
		return;

	thread_id thread = spawn_thread(_ServicesThread, "bluetooth services",
		B_NORMAL_PRIORITY, rd);
	if (thread >= 0)
		resume_thread(thread);
	else
		atomic_set(&rd->services_running, 0);
}


/*static*/ status_t
BluetoothServer::_ServicesThread(void* data)
{
	ServerRemoteDevice* rd = (ServerRemoteDevice*)data;
	BluetoothServer* server = (BluetoothServer*)be_app;
	server->DiscoverServices(rd);
	server->NotifyServices(rd);
	atomic_set(&rd->services_running, 0);
	return B_OK;
}


void
BluetoothServer::DiscoverServices(ServerRemoteDevice* rd)
{
	TRACE_BT("BluetoothServer: Discovering Services for %s\n", rd->friendly_name.String());
	// The device can be busy reading our own records right after the
	// pairing: try again a few times
	for (int32 attempt = 0; attempt < 3; attempt++) {
		rd->services.MakeEmpty();
		SDPClient sdpClient(rd);
		if (sdpClient.Start() >= 0 && sdpClient.RequestServiceRecords() == B_OK) {
			TRACE_BT("SDP: Service records loaded successfully\n");
			return;
		}
		TRACE_BT("SDP: Error service records could not be loaded\n");
		snooze(500000);
	}

	// rd->services.PrintToStream();
}


void
BluetoothServer::NotifyServices(ServerRemoteDevice* rd)
{
	TRACE_BT("BluetoothServer: Notifying Services for %s\n", rd->friendly_name.String());
	SDPClient sdpClient(rd);

	if (sdpClient.NotifyProfiles() == B_OK)
		TRACE_BT("SDP: Notified the dedicated profile successfully\n");
	else
		TRACE_BT("SDP: Error could not notify the dedicated profile\n");

}


#if 0
#pragma mark -
#endif

LocalDeviceImpl*
BluetoothServer::LocateDelegateFromMessage(BMessage* message)
{
	hci_id hid;

	if (message->FindInt32("hci_id", &hid) != B_OK)
		return NULL;

	return LocateLocalDeviceImpl(hid);
}


LocalDeviceImpl*
BluetoothServer::LocateLocalDeviceImpl(hci_id hid)
{
	// Try to find out when a ID was specified
	int index;

	for (index = 0; index < fLocalDevicesList.CountItems(); index++) {
		LocalDeviceImpl* lDeviceImpl = fLocalDevicesList.ItemAt(index);
		if (lDeviceImpl->GetID() == hid)
			return lDeviceImpl;
	}

	return NULL;
}


#if 0
#pragma - Messages reply
#endif

status_t
BluetoothServer::HandleLocalDevicesCount(BMessage* message, BMessage* reply)
{
	TRACE_BT("BluetoothServer: count requested\n");

	return reply->AddInt32("count", fLocalDevicesList.CountItems());
}


status_t
BluetoothServer::HandleAcquireLocalDevice(BMessage* message, BMessage* reply)
{
	hci_id hid;
	ssize_t size;
	bdaddr_t bdaddr;
	LocalDeviceImpl* lDeviceImpl = NULL;
	static int32 lastIndex = 0;

	if (message->FindInt32("hci_id", &hid) == B_OK)	{
		TRACE_BT("BluetoothServer: GetLocalDevice requested with id\n");
		lDeviceImpl = LocateDelegateFromMessage(message);

	} else if (message->FindData("bdaddr", B_ANY_TYPE,
		(const void**)&bdaddr, &size) == B_OK) {

		// Try to find out when the user specified the address
		TRACE_BT("BluetoothServer: GetLocalDevice requested with bdaddr\n");
		for (lastIndex = 0; lastIndex < fLocalDevicesList.CountItems();
			lastIndex ++) {
			// TODO: Only possible if the property is available
			// bdaddr_t local;
			// lDeviceImpl = fLocalDevicesList.ItemAt(lastIndex);
			// if ((lDeviceImpl->GetAddress(&local, message) == B_OK)
			// 	&& bacmp(&local, &bdaddr)) {
			// 	break;
			// }
		}

	} else {
		// Careless, any device not performing operations will be fine
		TRACE_BT("BluetoothServer: GetLocalDevice plain request\n");
		// from last assigned till end
		for (int index = lastIndex + 1;
			index < fLocalDevicesList.CountItems();	index++) {
			lDeviceImpl= fLocalDevicesList.ItemAt(index);
			if (lDeviceImpl != NULL && lDeviceImpl->Available()) {
				printf("Requested local device %" B_PRId32 "\n",
					lDeviceImpl->GetID());
				TRACE_BT("BluetoothServer: Device available: %" B_PRId32 "\n", lDeviceImpl->GetID());
				lastIndex = index;
				break;
			}
		}

		// from starting till last assigned if not yet found
		if (lDeviceImpl == NULL) {
			for (int index = 0; index <= lastIndex ; index ++) {
				lDeviceImpl = fLocalDevicesList.ItemAt(index);
				if (lDeviceImpl != NULL && lDeviceImpl->Available()) {
					printf("Requested local device %" B_PRId32 "\n",
						lDeviceImpl->GetID());
					TRACE_BT("BluetoothServer: Device available: %" B_PRId32 "\n", lDeviceImpl->GetID());
					lastIndex = index;
					break;
				}
			}
		}
	}

	if (lastIndex <= fLocalDevicesList.CountItems() && lDeviceImpl != NULL
		&& lDeviceImpl->Available()) {

		hid = lDeviceImpl->GetID();
		lDeviceImpl->Acquire();

		TRACE_BT("BluetoothServer: Device acquired %" B_PRId32 "\n", hid);
		return reply->AddInt32("hci_id", hid);
	}

	return B_ERROR;

}


status_t
BluetoothServer::HandleSimpleRequest(BMessage* message, BMessage* reply)
{
	LocalDeviceImpl* lDeviceImpl = LocateDelegateFromMessage(message);
	if (lDeviceImpl == NULL) {
		return B_ERROR;
	}

	const char* propertyRequested;

	// Find out if there is a property being requested,
	if (message->FindString("property", &propertyRequested) == B_OK) {
		// Check if the property has been already retrieved
		if (lDeviceImpl->IsPropertyAvailable(propertyRequested)) {
			// Dump everything
			reply->AddMessage("properties", lDeviceImpl->GetPropertiesMessage());
			return B_OK;
		}
	}

	// A program's raw command: an LE scan or connection of its own waits
	// until the LE manager has the controller free (the reconnection of
	// the bonded devices paused); it is held, not waited for, as the end of
	// that comes on the event thread, which needs the devices lock this
	// looper holds. Held commands go in order.
	const void* data;
	ssize_t dataSize;
	if (fLEManager != NULL
		&& message->FindData("raw command", B_ANY_TYPE, &data, &dataSize)
			== B_OK) {
		BMessage* request = DetachCurrentMessage();
		if (fLEWaitingRequests.CountItems() > 0) {
			fLEWaitingRequests.AddItem(request);
			return B_WOULD_BLOCK;
		}
		if (fLEManager->BeforeProgramCommand(lDeviceImpl->GetID(),
				(const uint8*)data, dataSize)) {
			request->AddBool("le checked", true);
			fLEWaitingRequests.AddItem(request);
			return B_WOULD_BLOCK;
		}
		_IssueProgramCommand(request);
		return B_WOULD_BLOCK;
	}

	// we are gonna need issue the command ...
	status_t status = lDeviceImpl->ProcessSimpleRequest(DetachCurrentMessage());
	if (status == B_OK)
		return B_WOULD_BLOCK;
	else {
		lDeviceImpl->Unregister();
		return B_ERROR;
	}

}


/*!	Issues a program's raw command (\a request, detached: taken) and tells
	the LE manager it went; on failure the program gets the error.
*/
void
BluetoothServer::_IssueProgramCommand(BMessage* request)
{
	uint8 raw[HCI_COMMAND_HDR_SIZE + 255];
	size_t rawSize = 0;
	const void* data;
	ssize_t dataSize;
	if (request->FindData("raw command", B_ANY_TYPE, &data, &dataSize)
			== B_OK
		&& dataSize > 0 && (size_t)dataSize <= sizeof(raw)) {
		// a copy: once issued, the request is the event thread's
		memcpy(raw, data, dataSize);
		rawSize = dataSize;
	}

	LocalDeviceImpl* lDeviceImpl = LocateDelegateFromMessage(request);
	hci_id hid = lDeviceImpl != NULL ? lDeviceImpl->GetID() : -1;
	status_t status = lDeviceImpl != NULL
		? lDeviceImpl->ProcessSimpleRequest(request) : B_ERROR;
	if (rawSize > 0 && fLEManager != NULL)
		fLEManager->AfterProgramCommand(hid, raw, rawSize, status);
	if (status != B_OK) {
		if (lDeviceImpl != NULL)
			lDeviceImpl->Unregister();
		BMessage reply;
		reply.AddInt32("status", B_ERROR);
		request->SendReply(&reply);
		delete request;
	}
}


status_t
BluetoothServer::HandleGetProperty(BMessage* message, BMessage* reply)
{
	// User side will look for the reply in a result field and will
	// not care about status fields, therefore we return OK in all cases

	LocalDeviceImpl* lDeviceImpl = LocateDelegateFromMessage(message);
	if (lDeviceImpl == NULL) {
		return B_ERROR;
	}

	const char* propertyRequested;

	// Find out if there is a property being requested,
	if (message->FindString("property", &propertyRequested) == B_OK) {

		TRACE_BT("BluetoothServer: Searching %s property...\n", propertyRequested);

		// Check if the property has been already retrieved
		if (lDeviceImpl->IsPropertyAvailable(propertyRequested)) {

			// 1 bytes requests
			if (strcmp(propertyRequested, "hci_version") == 0
				|| strcmp(propertyRequested, "lmp_version") == 0
				|| strcmp(propertyRequested, "sco_mtu") == 0) {

				uint8 result = lDeviceImpl->GetPropertiesMessage()->
					FindInt8(propertyRequested);
				reply->AddInt32("result", result);

			// 2 bytes requests
			} else if (strcmp(propertyRequested, "hci_revision") == 0
					|| strcmp(propertyRequested, "lmp_subversion") == 0
					|| strcmp(propertyRequested, "manufacturer") == 0
					|| strcmp(propertyRequested, "acl_mtu") == 0
					|| strcmp(propertyRequested, "acl_max_pkt") == 0
					|| strcmp(propertyRequested, "sco_max_pkt") == 0
					|| strcmp(propertyRequested, "packet_type") == 0 ) {

				uint16 result = lDeviceImpl->GetPropertiesMessage()->
					FindInt16(propertyRequested);
				reply->AddInt32("result", result);

			// 1 bit requests
			} else if (strcmp(propertyRequested, "role_switch_capable") == 0
					|| strcmp(propertyRequested, "encrypt_capable") == 0) {

				bool result = lDeviceImpl->GetPropertiesMessage()->
					FindBool(propertyRequested);

				reply->AddInt32("result", result);



			} else {
				TRACE_BT("BluetoothServer: Property %s could not be satisfied\n", propertyRequested);
			}
		}
	}

	return B_OK;
}


#if 0
#pragma mark -
#endif


void
BluetoothServer::ShowWindow(BWindow* pWindow)
{
	pWindow->Lock();
	if (pWindow->IsHidden())
		pWindow->Show();
	else
		pWindow->Activate();
	pWindow->Unlock();
}


void
BluetoothServer::_InstallDeskbarIcon()
{
	app_info appInfo;
	be_app->GetAppInfo(&appInfo);

	BDeskbar deskbar;

	if (deskbar.HasItem(kDeskbarItemName)) {
		_RemoveDeskbarIcon();
	}

	status_t res = deskbar.AddItem(&appInfo.ref);
	if (res != B_OK)
		TRACE_BT("Failed adding deskbar icon: %" B_PRId32 "\n", res);
}


void
BluetoothServer::_RemoveDeskbarIcon()
{
	BDeskbar deskbar;
	status_t res = deskbar.RemoveItem(kDeskbarItemName);
	if (res != B_OK)
		TRACE_BT("Failed removing Deskbar icon: %" B_PRId32 ": \n", res);
}


#if 0
#pragma mark -
#endif

int
main(int /*argc*/, char** /*argv*/)
{
	BluetoothServer* bluetoothServer = new BluetoothServer;

	bluetoothServer->Run();
	delete bluetoothServer;

	return 0;
}

