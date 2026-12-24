/*
 * Copyright 2026, Andrea Bernardi
 * SPDX-License-Identifier: MIT
 */


/*!	Scripting of the Bluetooth server, for hey and the like:

	count Device, get Device <index|name|address>, delete Device <…>
		the known devices, paired or not; delete forgets one
	get Connected
		the names of the connected devices
	get Discoverable, set Discoverable to <bool>
		whether the other devices find this computer when they look
	do Scan
		looks for devices for about ten seconds and lists them
	do Pair <index|name|address>
		pairs a device found by the last scan
	do Connect <…>, do Disconnect <…>
		connects or disconnects a known device

	Looking for, pairing and connecting devices go through the Bluetooth kit,
	which talks to this server: they run in threads of their own, and the
	reply comes when they are done.

	All of them use the first controller; there is no way yet to name another.
*/


#include "BluetoothServer.h"

#include <Autolock.h>
#include <Locker.h>
#include <PropertyInfo.h>
#include <Referenceable.h>
#include <String.h>
#include <StringList.h>

#include <bluetooth/bdaddrUtils.h>
#include <bluetooth/DiscoveryAgent.h>
#include <bluetooth/DiscoveryListener.h>
#include <bluetooth/LocalDevice.h>
#include <bluetooth/RemoteDevice.h>
#include <bluetooth/bluetooth_error.h>

#include "Debug.h"
#include "HIDProfile.h"


using Bluetooth::DeviceClass;
using Bluetooth::DiscoveryAgent;
using Bluetooth::DiscoveryListener;
using Bluetooth::LocalDevice;
using Bluetooth::RemoteDevice;


static property_info sProperties[] = {
	{ "Device", { B_COUNT_PROPERTIES, 0 }, { B_DIRECT_SPECIFIER, 0 },
		"Returns the count of known devices.", 0, { B_INT32_TYPE } },
	{ "Device", { B_GET_PROPERTY, 0 },
		{ B_INDEX_SPECIFIER, B_NAME_SPECIFIER, 0 },
		"Returns the name, address, kind, state and battery of a known "
		"device, by index, name or address.", 0, { B_MESSAGE_TYPE } },
	{ "Device", { B_DELETE_PROPERTY, 0 },
		{ B_INDEX_SPECIFIER, B_NAME_SPECIFIER, 0 },
		"Disconnects and forgets a known device.", 0, {} },
	{ "Connected", { B_GET_PROPERTY, 0 }, { B_DIRECT_SPECIFIER, 0 },
		"Returns the names of the connected devices.", 0, { B_STRING_TYPE } },
	{ "Discoverable", { B_GET_PROPERTY, B_SET_PROPERTY, 0 },
		{ B_DIRECT_SPECIFIER, 0 },
		"Gets or sets whether other devices find this computer.", 0,
		{ B_BOOL_TYPE } },
	{ "Scan", { B_EXECUTE_PROPERTY, 0 }, { B_DIRECT_SPECIFIER, 0 },
		"Looks for devices for about ten seconds and lists them.", 0,
		{ B_STRING_TYPE } },
	{ "Pair", { B_EXECUTE_PROPERTY, 0 },
		{ B_INDEX_SPECIFIER, B_NAME_SPECIFIER, 0 },
		"Pairs a device found by the last scan, by index, name or address.",
		0, {} },
	{ "Connect", { B_EXECUTE_PROPERTY, 0 },
		{ B_INDEX_SPECIFIER, B_NAME_SPECIFIER, 0 },
		"Connects a known device.", 0, {} },
	{ "Disconnect", { B_EXECUTE_PROPERTY, 0 },
		{ B_INDEX_SPECIFIER, B_NAME_SPECIFIER, 0 },
		"Disconnects a known device.", 0, {} },
	{ 0 }
};


namespace {


// The devices found by a scan, for "Pair": a pairing in progress keeps them.
class ScanResult : public BReferenceable {
public:
	ScanResult(hci_id id)
		:
		fID(id)
	{
	}

	hci_id							ID() const { return fID; }
	BObjectList<RemoteDevice, true>&	Devices() { return fDevices; }

	// Connecting a device may ask it for its name again: the looper uses the
	// names from the scan, and only one thread at a time connects.
	BStringList&					Names() { return fNames; }
	BLocker&						ConnectLock() { return fConnectLock; }

private:
	hci_id							fID;
	BObjectList<RemoteDevice, true>	fDevices;
	BStringList						fNames;
	BLocker							fConnectLock;
};


class ScanListener : public DiscoveryListener {
public:
	ScanListener(ScanResult* result)
		:
		fDone(create_sem(0, "bluetooth scan")),
		fStatus(B_TIMED_OUT),
		fResult(result)
	{
	}

	~ScanListener()
	{
		delete_sem(fDone);
	}

	virtual void DeviceDiscovered(RemoteDevice* device, DeviceClass)
	{
		// the kit keeps but never deletes them: the result takes them
		fResult->Devices().AddItem(device);
	}

	virtual void InquiryStarted(status_t status)
	{
		// the HCI status of the inquiry command: no inquiry, no completion
		if (status != BT_OK) {
			fStatus = B_ERROR;
			release_sem(fDone);
		}
	}

	virtual void InquiryResponse(int type)
	{
		if (type == BT_INQUIRY_COMPLETED)
			fStatus = B_OK;
		else if (type == BT_INQUIRY_TERMINATED)
			fStatus = B_CANCELED;
		else
			fStatus = B_ERROR;
		release_sem(fDone);
	}

	status_t Wait(bigtime_t timeout)
	{
		status_t status = acquire_sem_etc(fDone, 1, B_RELATIVE_TIMEOUT,
			timeout);
		return status == B_OK ? fStatus : status;
	}

private:
	sem_id		fDone;
	status_t	fStatus;
	ScanResult*	fResult;
};


BLocker sScanLock("bluetooth scan");
ScanResult* sLastScan = NULL;
bool sScanning = false;


// The kit's LocalDevice and DiscoveryAgent cannot be deleted from here,
// their destructors are private, and the devices found by a scan point to
// the LocalDevice: one of each is kept, and replaced when the controller is.
// The agent remembers the listener of its last inquiry, which is on the stack
// of the thread that scanned: do not call RetrieveDevices(), it uses that.
BLocker sLocalDeviceLock("bluetooth scripting");
LocalDevice* sLocalDevice = NULL;
DiscoveryAgent* sDiscoveryAgent = NULL;


LocalDevice*
ScriptingLocalDevice(hci_id id, DiscoveryAgent** _agent = NULL)
{
	// the kit talks to the server: only from a thread other than its looper
	BAutolock locker(sLocalDeviceLock);
	if (sLocalDevice == NULL || sLocalDevice->ID() != id) {
		LocalDevice* local = LocalDevice::GetLocalDevice(id);
		if (local == NULL)
			return NULL;
		sLocalDevice = local;
		sDiscoveryAgent = NULL;
	}
	if (_agent != NULL) {
		if (sDiscoveryAgent == NULL)
			sDiscoveryAgent = sLocalDevice->GetDiscoveryAgent();
		*_agent = sDiscoveryAgent;
	}
	return sLocalDevice;
}


const char*
DeviceKind(const uint8* deviceClass)
{
	switch (deviceClass[1] & 0x1f) {
		case 1:
			return "computer";
		case 2:
			return "phone";
		case 4:
			return "audio";
		case 5:
		{
			uint8 minor = deviceClass[0] >> 2;
			if ((minor & 0x0f) == 1)
				return "joystick";
			if ((minor & 0x0f) == 2)
				return "gamepad";
			if ((minor & 0x30) == 0x10)
				return "keyboard";
			if ((minor & 0x30) == 0x20)
				return "mouse";
			return "peripheral";
		}
	}
	return "device";
}


bool
MatchesName(const BString& name, const bdaddr_t& address, const char* wanted)
{
	return name.ICompare(wanted) == 0
		|| bdaddrUtils::ToString(address).ICompare(wanted) == 0;
}


void
SendReply(BMessage* message, BMessage& reply, status_t status)
{
	reply.what = B_REPLY;
	reply.AddInt32("error", status);
	if (status != B_OK)
		reply.AddString("message", strerror(status));
	message->SendReply(&reply);
}


struct ScanRequest {
	BMessage*	message;
	hci_id		id;
};


status_t
ScanThread(void* data)
{
	ScanRequest* request = (ScanRequest*)data;
	BMessage reply;
	status_t status = B_DEV_NOT_READY;

	DiscoveryAgent* agent = NULL;
	ScanResult* result = NULL;
	ScanListener* listener = NULL;
	if (ScriptingLocalDevice(request->id, &agent) != NULL && agent != NULL) {
		result = new(std::nothrow) ScanResult(request->id);
		if (result != NULL)
			listener = new(std::nothrow) ScanListener(result);
		status = listener != NULL ? B_OK : B_NO_MEMORY;
	}
	if (status == B_OK) {
		// 8 units of 1.28 s
		status = agent->StartInquiry(BT_GIAC, listener, 8);
	}
	if (status == B_OK) {
		status = listener->Wait(20000000);
		// the controller would refuse the next inquiry while this one runs
		if (status == B_TIMED_OUT)
			agent->CancelInquiry(listener);
	}

	// stop the listener before using the devices it made
	if (listener != NULL && listener->Lock())
		listener->Quit();

	if (status == B_OK) {
		BObjectList<RemoteDevice, true>& devices = result->Devices();
		for (int32 i = 0; i < devices.CountItems(); i++) {
			RemoteDevice* device = devices.ItemAt(i);
			BString address = bdaddrUtils::ToString(
				device->GetBluetoothAddress());
			BString name = device->GetFriendlyName();
			result->Names().Add(name);
			BString line;
			line << i << ": " << (name.IsEmpty() ? address : name)
				<< " (" << address << ")";
			reply.AddString("result", line);
		}

		BAutolock locker(sScanLock);
		if (sLastScan != NULL)
			sLastScan->ReleaseReference();
		sLastScan = result;
	} else if (result != NULL)
		result->ReleaseReference();

	sScanLock.Lock();
	sScanning = false;
	sScanLock.Unlock();

	SendReply(request->message, reply, status);
	delete request->message;
	delete request;
	return B_OK;
}


struct ConnectRequest {
	BMessage*		message;
	hci_id			id;
	RemoteDevice*	device;
	ScanResult*		scan;
		// device is one of its devices; NULL: a paired device, made from
		// description
	BMessage		description;
};


status_t
ConnectThread(void* data)
{
	ConnectRequest* request = (ConnectRequest*)data;
	BMessage reply;
	status_t status = B_DEV_NOT_READY;
	RemoteDevice* device = request->device;
	if (request->scan == NULL) {
		LocalDevice* local = ScriptingLocalDevice(request->id);
		if (local != NULL) {
			device = RemoteDevice::ParseRemoteDevice(local,
				&request->description);
		}
	}
	if (device != NULL) {
		if (request->scan != NULL)
			request->scan->ConnectLock().Lock();
		status = device->Connect();
		if (request->scan != NULL)
			request->scan->ConnectLock().Unlock();
	}
	if (status == B_OK)
		reply.AddString("result", "connecting");

	if (request->scan != NULL)
		request->scan->ReleaseReference();
	else
		delete device;
	SendReply(request->message, reply, status);
	delete request->message;
	delete request;
	return B_OK;
}


status_t
StartConnecting(BMessage* message, hci_id id, ScanResult* scan,
	RemoteDevice* device, const BMessage* description = NULL)
{
	ConnectRequest* request = new(std::nothrow) ConnectRequest;
	if (request == NULL)
		return B_NO_MEMORY;
	request->message = message;
	request->id = id;
	request->device = device;
	request->scan = scan;
	if (description != NULL)
		request->description = *description;

	thread_id thread = spawn_thread(ConnectThread, "bluetooth connect",
		B_NORMAL_PRIORITY, request);
	if (thread < 0) {
		delete request;
		return thread;
	}
	return resume_thread(thread);
}


}	// namespace


BHandler*
BluetoothServer::ResolveSpecifier(BMessage* message, int32 index,
	BMessage* specifier, int32 what, const char* property)
{
	BPropertyInfo propertyInfo(sProperties);
	if (propertyInfo.FindMatch(message, index, specifier, what, property)
			>= 0)
		return this;

	return BApplication::ResolveSpecifier(message, index, specifier, what,
		property);
}


status_t
BluetoothServer::GetSupportedSuites(BMessage* data)
{
	data->AddString("suites", "suite/vnd.Haiku-bluetooth_server");
	BPropertyInfo propertyInfo(sProperties);
	data->AddFlat("messages", &propertyInfo);
	return BApplication::GetSupportedSuites(data);
}


ServerRemoteDevice*
BluetoothServer::_FindDevice(LocalDeviceImpl* local, BMessage* specifier,
	int32 what)
{
	RemoteDevicesList* devices = local->GetRemoteDevicesList();

	if (what == B_INDEX_SPECIFIER) {
		int32 index;
		if (specifier->FindInt32("index", &index) != B_OK)
			return NULL;
		return devices->ItemAt(index);
	}

	const char* name;
	if (what != B_NAME_SPECIFIER
		|| specifier->FindString("name", &name) != B_OK) {
		return NULL;
	}
	for (int32 i = 0; i < devices->CountItems(); i++) {
		ServerRemoteDevice* device = devices->ItemAt(i);
		if (MatchesName(device->friendly_name, device->bdaddr, name))
			return device;
	}
	return NULL;
}


bool
BluetoothServer::_HandleScripting(BMessage* message)
{
	int32 index;
	BMessage specifier;
	int32 what;
	const char* property;
	if (message->GetCurrentSpecifier(&index, &specifier, &what, &property)
			!= B_OK) {
		return false;
	}

	BPropertyInfo propertyInfo(sProperties);
	if (propertyInfo.FindMatch(message, index, &specifier, what, property)
			< 0) {
		return false;
	}

	BMessage reply;
	LocalDeviceImpl* local = fLocalDevicesList.ItemAt(0);
	if (local == NULL) {
		SendReply(message, reply, B_DEV_NOT_READY);
		return true;
	}

	BString name(property);
	status_t status = B_OK;

	if (name == "Device") {
		if (message->what == B_COUNT_PROPERTIES) {
			reply.AddInt32("result",
				local->GetRemoteDevicesList()->CountItems());
		} else {
			ServerRemoteDevice* device = _FindDevice(local, &specifier, what);
			if (device == NULL)
				status = B_NAME_NOT_FOUND;
			else if (message->what == B_DELETE_PROPERTY) {
				BMessage request;
				request.AddData("bdaddr", B_ANY_TYPE, &device->bdaddr,
					sizeof(bdaddr_t));
				request.AddUInt8("reason", BT_REMOTE_USER_ENDED_CONNECTION);
				local->Disconnect(&request);
				local->RemoveRemoteDevice(device);
			} else {
				reply.AddString("name", device->friendly_name);
				reply.AddString("address",
					bdaddrUtils::ToString(device->bdaddr));
				reply.AddString("kind", DeviceKind(device->classOfDevice));
				reply.AddBool("connected",
					device->conn_state == RemoteDevice::CONNECTED);
				int32 battery = HIDProfile::BatteryLevel(device->bdaddr);
				if (battery >= 0)
					reply.AddInt32("battery", battery);
			}
		}
	} else if (name == "Connected") {
		RemoteDevicesList* devices = local->GetRemoteDevicesList();
		for (int32 i = 0; i < devices->CountItems(); i++) {
			ServerRemoteDevice* device = devices->ItemAt(i);
			if (device->conn_state != RemoteDevice::CONNECTED)
				continue;
			reply.AddString("result", device->friendly_name.IsEmpty()
				? bdaddrUtils::ToString(device->bdaddr)
				: device->friendly_name);
		}
	} else if (name == "Discoverable") {
		if (message->what == B_SET_PROPERTY) {
			bool discoverable;
			if (message->FindBool("data", &discoverable) != B_OK)
				status = B_BAD_VALUE;
			else
				local->SetConnectable(discoverable);
		} else
			reply.AddBool("result", local->IsDiscoverable());
	} else if (name == "Scan") {
		// one at a time: the controller does only one inquiry
		BAutolock scanLocker(sScanLock);
		ScanRequest* request = NULL;
		if (!sScanning)
			request = new(std::nothrow) ScanRequest;
		if (request == NULL) {
			SendReply(message, reply, sScanning ? B_BUSY : B_NO_MEMORY);
			return true;
		}
		request->message = DetachCurrentMessage();
		request->id = local->GetID();
		thread_id thread = spawn_thread(ScanThread, "bluetooth scan",
			B_NORMAL_PRIORITY, request);
		if (thread >= 0 && resume_thread(thread) == B_OK) {
			sScanning = true;
			return true;
		}
		SendReply(request->message, reply, thread < 0 ? thread : B_ERROR);
		delete request->message;
		delete request;
		return true;
	} else if (name == "Pair") {
		RemoteDevice* device = NULL;
		ScanResult* scan = NULL;
		{
			BAutolock locker(sScanLock);
			// a scan made with a controller that has gone since is useless
			if (sLastScan != NULL && sLastScan->ID() == local->GetID()) {
				BObjectList<RemoteDevice, true>& devices
					= sLastScan->Devices();
				const char* wanted;
				if (what == B_INDEX_SPECIFIER)
					device = devices.ItemAt(specifier.GetInt32("index", -1));
				else if (specifier.FindString("name", &wanted) == B_OK) {
					for (int32 i = 0; i < devices.CountItems(); i++) {
						RemoteDevice* candidate = devices.ItemAt(i);
						if (MatchesName(sLastScan->Names().StringAt(i),
								candidate->GetBluetoothAddress(), wanted))
							device = candidate;
					}
				}
				if (device != NULL) {
					scan = sLastScan;
					scan->AcquireReference();
				}
			}
		}
		if (device == NULL)
			status = B_NAME_NOT_FOUND;
		else {
			BMessage* detached = DetachCurrentMessage();
			status = StartConnecting(detached, local->GetID(), scan, device);
			if (status == B_OK)
				return true;
			scan->ReleaseReference();
			SendReply(detached, reply, status);
			delete detached;
			return true;
		}
	} else if (name == "Connect" || name == "Disconnect") {
		ServerRemoteDevice* device = _FindDevice(local, &specifier, what);
		if (device == NULL)
			status = B_NAME_NOT_FOUND;
		else if (name == "Disconnect") {
			BMessage request;
			request.AddData("bdaddr", B_ANY_TYPE, &device->bdaddr,
				sizeof(bdaddr_t));
			request.AddUInt8("reason", BT_REMOTE_USER_ENDED_CONNECTION);
			local->Disconnect(&request);
		} else {
			BMessage description;
			description.AddData("bdaddr", B_ANY_TYPE, &device->bdaddr,
				sizeof(bdaddr_t));
			description.AddData("class_of_device", B_ANY_TYPE,
				device->classOfDevice, sizeof(device->classOfDevice));
			description.AddString("name", device->friendly_name);
			BMessage* detached = DetachCurrentMessage();
			status = StartConnecting(detached, local->GetID(), NULL, NULL,
				&description);
			if (status == B_OK)
				return true;
			SendReply(detached, reply, status);
			delete detached;
			return true;
		}
	}

	SendReply(message, reply, status);
	return true;
}
