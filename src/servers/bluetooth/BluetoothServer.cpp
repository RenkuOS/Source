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
#include <File.h>
#include <FindDirectory.h>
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
#include <bluetooth/LinkKeyUtils.h>

#include "BluetoothServer.h"
#include "Debug.h"
#include "DeskbarReplicant.h"
#include "HIDProfile.h"
#include "LocalDeviceImpl.h"
#include "Notifications.h"
#include "SDPServer.h"
#include "SDPClient.h"
#include "SettingsFile.h"


// a bond changed (BondStore::Listener): to the watchers, from the looper
static const uint32 kMsgBondChanged = 'btBX';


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
	fDevicesLock("bluetooth devices"),
	fStoresLock("bluetooth stores"),
	fKeyVault(NULL),
	fBondStores(2),
	fDeviceCaches(2)
{
	BPath directory;
	if (_StateDirectory(directory) == B_OK)
		fKeyVault = new(std::nothrow) FileKeyVault(directory);

	fDeviceManager = new DeviceManager();
	fLocalDevicesList.MakeEmpty();
	fWatchersList.MakeEmpty();

	fEventListener2 = new BluetoothPortListener(BT_USERLAND_PORT_NAME,
		(BluetoothPortListener::port_listener_func)&DispatchEvent);
	fSDPServer = new SDPServer();
}


bool BluetoothServer::QuitRequested(void)
{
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

	// after the controllers, which borrow them
	fStoresLock.Lock();
	fDeviceCaches.MakeEmpty();
	fBondStores.MakeEmpty();
	delete fKeyVault;
	fKeyVault = NULL;
	fStoresLock.Unlock();

	_RemoveDeskbarIcon();

	fSDPServer->Stop();
	delete fSDPServer;

	delete fEventListener2;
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


/*!	The server once stayed with two threads and answered nothing after it
	was started again, and could not be made to do it again. The steps of
	the start are logged when they take long, and a watchdog tells which
	one has not ended after 10 s.
*/
static const char* volatile sStartStep = NULL;


static status_t
start_watchdog(void*)
{
	snooze(10000000);
	const char* step = sStartStep;
	if (step != NULL) {
		syslog(LOG_WARNING, "bluetooth_server: starting, still in %s after "
			"10 s\n", step);
	}
	return B_OK;
}


static void
log_slow_step(const char* step, bigtime_t start)
{
	bigtime_t duration = system_time() - start;
	if (duration > 2000000) {
		syslog(LOG_WARNING, "bluetooth_server: starting, %s took %" B_PRId64
			" ms\n", step, duration / 1000);
	}
}


void BluetoothServer::ReadyToRun(void)
{
	thread_id watchdog = spawn_thread(start_watchdog,
		"bluetooth start watchdog", B_LOW_PRIORITY, NULL);
	if (watchdog >= 0)
		resume_thread(watchdog);

	sStartStep = "watching the devices";
	bigtime_t start = system_time();
	fDeviceManager->StartMonitoringDevice("bluetooth/h2");
	fDeviceManager->StartMonitoringDevice("bluetooth/h3");
	fDeviceManager->StartMonitoringDevice("bluetooth/h4");
	fDeviceManager->StartMonitoringDevice("bluetooth/h5");
	log_slow_step("watching the devices", start);

	sStartStep = "the event listener";
	start = system_time();
	if (fEventListener2->Launch() != B_OK)
		TRACE_BT("General: Bluetooth event listener failed\n");
	else
		TRACE_BT("General: Bluetooth event listener Ready\n");
	log_slow_step("the event listener", start);

	sStartStep = "the Deskbar icon";
	start = system_time();
	_InstallDeskbarIcon();
	log_slow_step("the Deskbar icon", start);

	sStartStep = "the SDP server";
	start = system_time();
	status_t status = fSDPServer->Start();
	if (status != B_OK)
		TRACE_BT("BluetoothServer: Failed launching the SDP server thread\n");
	log_slow_step("the SDP server", start);

	sStartStep = "listening for HID devices";
	start = system_time();
	if (HIDProfile::Listen() != B_OK)
		TRACE_BT("BluetoothServer: Failed listening for HID devices\n");
	log_slow_step("listening for HID devices", start);
	sStartStep = NULL;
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

	if (message->HasSpecifiers() && _HandleScripting(message))
		return;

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

		case BT_MSG_GET_BONDED_DEVICES:
		{
			BMessage reply(BT_MSG_GET_BONDED_DEVICES);
			BAutolock locker(fStoresLock);
			for (int32 i = 0; i < fBondStores.CountItems(); i++) {
				BondStore* bonds = fBondStores.ItemAt(i);
				DeviceCache* devices = DeviceCacheFor(bonds->Adapter());
				BMessage described;
				bonds->Describe(described);
				BMessage bond;
				for (int32 j = 0; described.FindMessage("bond", j, &bond)
						== B_OK; j++) {
					const void* data;
					ssize_t size;
					if (bond.FindData("address", B_RAW_TYPE, &data, &size)
							!= B_OK || size != sizeof(bdaddr_t)) {
						continue;
					}
					DeviceRecord record;
					if (devices != NULL)
						devices->Get(*(const bdaddr_t*)data, record);
					BMessage device;
					device.AddData("address", B_RAW_TYPE, data, size);
					device.AddString("name", record.name);
					device.AddData("class", B_RAW_TYPE, record.deviceClass,
						sizeof(record.deviceClass));
					for (uint8 k = 0; k < record.serviceClassCount; k++) {
						device.AddUInt16("service class",
							record.serviceClasses[k]);
					}
					reply.AddMessage("device", &device);
				}
			}
			message->SendReply(&reply);
			return;
		}

		case kMsgBondChanged:
		{
			BMessage notice(*message);
			notice.what = BT_NOTICE_BONDS_CHANGED;
			SendNotices(BT_NOTICE_BONDS_CHANGED, &notice);
			break;
		}

		case kMsgRescanDevices:
			_RescanDevices();
			break;

		case kMsgPairingConfirmation:
		{
			// the answer of the user to a pairing window
			LocalDeviceImpl* lDeviceImpl = LocateDelegateFromMessage(message);
			const bdaddr_t* address;
			ssize_t size;
			int32 which;
			if (lDeviceImpl != NULL
				&& message->FindData("bdaddr", B_ANY_TYPE,
					(const void**)&address, &size) == B_OK
				&& size == sizeof(bdaddr_t)
				&& message->FindInt32("which", &which) == B_OK) {
				lDeviceImpl->UserConfirmationAnswer(*address, which == 1);
			}
			break;
		}

		case kMsgInitTimeout:
		{
			LocalDeviceImpl* lDeviceImpl = LocateDelegateFromMessage(message);
			if (lDeviceImpl != NULL) {
				lDeviceImpl->InitTimeout(message->GetInt32("step", -1),
					message->GetInt32("tries", -1));
			}
			return;
		}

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
			if (message->FindData("bdaddr", B_ANY_TYPE,
					(const void**)&bdaddr, &addr_size) != B_OK
				|| addr_size != sizeof(bdaddr_t)) {
				break;
			}

			ServerRemoteDevice* rd = lDeviceImpl->RemoteDeviceByAddr(*bdaddr);
			if (rd != NULL)
				lDeviceImpl->RemoveRemoteDevice(rd);
			else if (lDeviceImpl->Bonds() != NULL)
				lDeviceImpl->Bonds()->Remove(*bdaddr);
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
				device.AddBool("trusted", lDeviceImpl->IsBonded(rd->bdaddr));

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
					reply.AddInt32("hci_id", fLocalDevicesList.ItemAt(i)->GetID());
					reply.AddString("name", rd->friendly_name);
					reply.AddData("class_of_device", B_RAW_TYPE,
						rd->classOfDevice, sizeof(rd->classOfDevice));
					reply.AddString("address",
						bdaddrUtils::ToString(rd->bdaddr));
					reply.AddInt32("battery",
						HIDProfile::BatteryLevel(rd->bdaddr));
					bool sink = false;
					for (uint8 k = 0; k < rd->serviceClassCount; k++)
						sink = sink || rd->serviceClasses[k] == 0x110b;
					reply.AddBool("audio sink", sink);
				}
			}
			reply.what = BT_MSG_GET_CONNECTED_DEVICES;
			message->SendReply(&reply);
			return;
		}

		case BT_MSG_GET_DEVICE_INFO:
		{
			const char* address;
			if (message->FindString("address", &address) != B_OK)
				break;
			bdaddr_t bdaddr = bdaddrUtils::FromString(address);
			for (int32 i = 0; i < fLocalDevicesList.CountItems(); i++) {
				LocalDeviceImpl* local = fLocalDevicesList.ItemAt(i);
				ServerRemoteDevice* rd = local->RemoteDeviceByAddr(bdaddr);
				if (rd == NULL)
					continue;
				reply.AddString("name", rd->friendly_name);
				reply.AddString("address", bdaddrUtils::ToString(rd->bdaddr));
				reply.AddData("class_of_device", B_RAW_TYPE,
					rd->classOfDevice, sizeof(rd->classOfDevice));
				reply.AddInt8("connection state", (int8)rd->conn_state);
				reply.AddBool("encrypted", rd->encryption_enabled != 0
					&& rd->conn_state == RemoteDevice::CONNECTED);
				BondRecord bond;
				bool bonded = local->Bonds() != NULL
					&& local->Bonds()->GetBond(rd->bdaddr, bond);
				reply.AddBool("paired", bonded);
				reply.AddUInt8("key type",
					bonded ? bond.keyType : kLinkKeyUnknown);
				for (uint8 k = 0; k < rd->serviceClassCount; k++)
					reply.AddUInt16("service class", rd->serviceClasses[k]);
				reply.AddInt32("battery", HIDProfile::BatteryLevel(rd->bdaddr));
				break;
			}
			reply.what = BT_MSG_GET_DEVICE_INFO;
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
	lDeviceImpl->StartInit();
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


/*!	Reads the services of a device that connected to us, which opens its
	channels itself: what it offers is known all the same. A pair of speakers
	paired when they connected was not known as such (an Audio Sink), and
	the Deskbar offered no audio output for it.
*/
void
BluetoothServer::ReadServices(ServerRemoteDevice* rd)
{
	// the records are read into the same message as in StartServices()
	if (atomic_test_and_set(&rd->services_running, 1, 0) != 0)
		return;

	thread_id thread = spawn_thread(_ReadServicesThread,
		"bluetooth services", B_NORMAL_PRIORITY, rd);
	if (thread >= 0)
		resume_thread(thread);
	else
		atomic_set(&rd->services_running, 0);
}


/*static*/ status_t
BluetoothServer::_ReadServicesThread(void* data)
{
	ServerRemoteDevice* rd = (ServerRemoteDevice*)data;
	((BluetoothServer*)be_app)->DiscoverServices(rd);
	atomic_set(&rd->services_running, 0);
	return B_OK;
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
			_KeepServiceClasses(rd, sdpClient);
			return;
		}
		TRACE_BT("SDP: Error service records could not be loaded\n");
		snooze(500000);
	}

	// rd->services.PrintToStream();
}


/*!	The service classes of the records just read are kept with the paired
	device: the media add-on knows speakers by them (Audio Sink) without
	asking them again.
*/
void
BluetoothServer::_KeepServiceClasses(ServerRemoteDevice* rd,
	SDPClient& client)
{
	uint16 classes[B_COUNT_OF(rd->serviceClasses)];
	int32 count = client.ServiceClasses(classes, B_COUNT_OF(classes));
	if (count == 0)
		return;

	BAutolock locker(fDevicesLock);
	if (count == rd->serviceClassCount
		&& memcmp(classes, rd->serviceClasses, count * sizeof(uint16)) == 0)
		return;
	memcpy(rd->serviceClasses, classes, count * sizeof(uint16));
	rd->serviceClassCount = count;

	for (int32 i = 0; i < fLocalDevicesList.CountItems(); i++) {
		LocalDeviceImpl* local = fLocalDevicesList.ItemAt(i);
		if (local->RemoteDeviceByAddr(rd->bdaddr) == rd) {
			local->ServicesRead(rd);
			break;
		}
	}
}


//	#pragma mark - bonds and known devices


/*!	The bonds of an adapter, read when it is first asked for. The first
	time an adapter has none, those of the file the server kept before
	(Bluetooth_paired_devices) are taken in.
*/
BondStore*
BluetoothServer::BondStoreFor(const bdaddr_t& adapter)
{
	BAutolock locker(fStoresLock);
	for (int32 i = 0; i < fBondStores.CountItems(); i++) {
		BondStore* bonds = fBondStores.ItemAt(i);
		if (bdaddrUtils::Compare(bonds->Adapter(), adapter))
			return bonds;
	}

	BPath directory;
	if (fKeyVault == NULL || _StateDirectory(directory) != B_OK)
		return NULL;
	DeviceCache* devices = DeviceCacheFor(adapter);
	if (devices == NULL)
		return NULL;

	BPath adapterDirectory;
	BPath bondsFile;
	bool firstTime = SettingsFile::AdapterDirectory(directory, adapter,
			adapterDirectory) == B_OK
		&& bondsFile.SetTo(adapterDirectory.Path(), "bonds") == B_OK
		&& !BEntry(bondsFile.Path()).Exists();

	BondStore* bonds = new(std::nothrow) BondStore(directory, adapter,
		fKeyVault);
	if (bonds == NULL || !fBondStores.AddItem(bonds)) {
		delete bonds;
		return NULL;
	}
	bonds->Load();
	if (firstTime)
		_ImportPairedDevicesFile(bonds, devices);
	_RetirePairedDevicesFile();
	bonds->SetListener(this);

	// whoever waits for the bonds of the controllers (the Bluetooth audio
	// add-on, which may have started before us) can ask for them now
	BMessage loaded(kMsgBondChanged);
	loaded.AddData("adapter", B_RAW_TYPE, &adapter, sizeof(bdaddr_t));
	loaded.AddInt32("change", 3);
	PostMessage(&loaded);
	return bonds;
}


DeviceCache*
BluetoothServer::DeviceCacheFor(const bdaddr_t& adapter)
{
	BAutolock locker(fStoresLock);
	BPath directory;
	if (_StateDirectory(directory) != B_OK)
		return NULL;

	for (int32 i = 0; i < fDeviceCaches.CountItems(); i++) {
		DeviceCache* devices = fDeviceCaches.ItemAt(i);
		if (bdaddrUtils::Compare(devices->Adapter(), adapter))
			return devices;
	}

	DeviceCache* devices = new(std::nothrow) DeviceCache(directory, adapter);
	if (devices == NULL || !fDeviceCaches.AddItem(devices)) {
		delete devices;
		return NULL;
	}
	devices->Load();
	return devices;
}


void
BluetoothServer::BondChanged(const bdaddr_t& adapter, const bdaddr_t& remote,
	int32 change)
{
	// any thread may change a bond: the looper tells the watchers
	BMessage message(kMsgBondChanged);
	message.AddData("adapter", B_RAW_TYPE, &adapter, sizeof(bdaddr_t));
	message.AddData("address", B_RAW_TYPE, &remote, sizeof(bdaddr_t));
	message.AddInt32("change", change);
	PostMessage(&message);
}


/*!	Where the server keeps its state: a folder of the system, as the bonds
	belong to the adapters, not to a user.
*/
status_t
BluetoothServer::_StateDirectory(BPath& path)
{
	status_t status = find_directory(B_SYSTEM_SETTINGS_DIRECTORY, &path, true);
	if (status == B_OK)
		status = path.Append("bluetooth");
	if (status == B_OK) {
		status = create_directory(path.Path(), 0755);
		if (status == B_FILE_EXISTS)
			status = B_OK;
	}
	return status;
}


/*!	Takes the paired devices of the file kept before the bond store: the
	keys become bonds of this adapter (the file did not tell which adapter
	they were of), and what is known of every device goes to the cache.
	The server no longer writes the file; it is put aside afterwards (see
	_RetirePairedDevicesFile()).
*/
void
BluetoothServer::_ImportPairedDevicesFile(BondStore* bonds,
	DeviceCache* devices)
{
	BPath path;
	if (find_directory(B_USER_SETTINGS_DIRECTORY, &path) != B_OK
		|| path.Append("Bluetooth_paired_devices") != B_OK) {
		return;
	}
	BFile file(path.Path(), B_READ_ONLY);
	BMessage paired;
	if (file.InitCheck() != B_OK || paired.Unflatten(&file) != B_OK)
		return;

	int32 bonded = 0;
	int32 known = 0;
	BMessage device;
	for (int32 i = 0; paired.FindMessage("remote", i, &device) == B_OK; i++) {
		const void* data;
		ssize_t size;
		if (device.FindData("bdaddr", B_ANY_TYPE, &data, &size) != B_OK
			|| size != sizeof(bdaddr_t)) {
			continue;
		}

		DeviceRecord record;
		record.address = *(const bdaddr_t*)data;
		record.name = device.GetString("name", "");
		if (device.FindData("class_of_device", B_RAW_TYPE, &data, &size)
				== B_OK && size == sizeof(record.deviceClass)) {
			memcpy(record.deviceClass, data, size);
		}
		record.clockOffset = device.GetUInt16("clock_offset", 0);
		record.pageScanRepetitionMode = device.GetUInt8("pscan_rep_mode", 0);
		uint16 serviceClass;
		while (record.serviceClassCount < B_COUNT_OF(record.serviceClasses)
			&& device.FindUInt16("service class", record.serviceClassCount,
				&serviceClass) == B_OK) {
			record.serviceClasses[record.serviceClassCount++] = serviceClass;
		}
		devices->Update(record);
		known++;

		linkkey_t nullKey = LinkKeyUtils::NullKey();
		if (device.FindData("link key", B_ANY_TYPE, &data, &size) == B_OK
			&& size == sizeof(linkkey_t)
			&& !LinkKeyUtils::Compare((linkkey_t*)data, &nullKey)
			&& bonds->Import(record.address, *(const linkkey_t*)data,
				device.GetUInt8("key type", kLinkKeyUnknown)) == B_OK) {
			bonded++;
		}
	}
	devices->Flush();

	syslog(LOG_NOTICE, "bluetooth_server: %" B_PRId32 " bonds and %" B_PRId32
		" devices taken from %s\n", bonded, known, path.Path());
}


/*!	Puts the file of the paired devices kept before the bond store aside,
	once its content was taken in: as "Bluetooth_paired_devices.migrated",
	which only its owner may read, as it holds link keys. Nothing reads it
	any more.
*/
void
BluetoothServer::_RetirePairedDevicesFile()
{
	BPath path;
	if (find_directory(B_USER_SETTINGS_DIRECTORY, &path) != B_OK
		|| path.Append("Bluetooth_paired_devices") != B_OK) {
		return;
	}
	BEntry entry(path.Path());
	if (!entry.Exists())
		return;

	entry.SetPermissions(S_IRUSR | S_IWUSR);
	if (entry.Rename("Bluetooth_paired_devices.migrated", true) == B_OK) {
		syslog(LOG_NOTICE, "bluetooth_server: %s is no longer used, it is "
			"now %s.migrated\n", path.Path(), path.Leaf());
	}
}


void
BluetoothServer::NotifyServices(ServerRemoteDevice* rd)
{
	TRACE_BT("BluetoothServer: Notifying Services for %s\n", rd->friendly_name.String());
	SDPClient sdpClient(rd);

	if (sdpClient.NotifyProfiles() == B_OK)
		TRACE_BT("SDP: Notified the dedicated profile successfully\n");
	else if (HIDProfile::ConnectKnown(rd->bdaddr) == B_OK) {
		// the records could not be read this time, but the device is a known
		// HID one
		TRACE_BT("SDP: Connecting the known HID device\n");
	} else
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


/*!	Whether there is a link to \a address; \a bonded tells whether we have
	the key of the device, \a encrypted whether the link is encrypted, with a
	key known to be long enough. With \a authenticate, the link of a bonded
	device that is not encrypted is authenticated, which turns the
	encryption on.
*/
bool
BluetoothServer::LinkSecurity(const bdaddr_t& address, bool& bonded,
	bool& encrypted, bool authenticate)
{
	BAutolock locker(fDevicesLock);

	bonded = false;
	encrypted = false;
	for (int32 i = 0; i < fLocalDevicesList.CountItems(); i++) {
		LocalDeviceImpl* device = fLocalDevicesList.ItemAt(i);
		ServerRemoteDevice* rd = device->RemoteDeviceByAddr(address);
		if (rd == NULL || rd->conn_state != RemoteDevice::CONNECTED)
			continue;

		bonded = device->Bonds() != NULL
			&& device->Bonds()->IsBonded(address);
		encrypted = rd->encryption_enabled != 0 && rd->keySizeChecked;
		if (authenticate && bonded && rd->encryption_enabled == 0)
			device->Authenticate(rd->handle, true);
		return true;
	}
	return false;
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

	// we are gonna need issue the command ...
	if (lDeviceImpl->ProcessSimpleRequest(DetachCurrentMessage()) == B_OK)
		return B_WOULD_BLOCK;
	else {
		lDeviceImpl->Unregister();
		return B_ERROR;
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

